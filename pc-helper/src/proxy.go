package main

// Loading through the PC (the 3DS's "Load through the PC helper"): addon data and pictures are fetched on the
// PC's fast connection and kept in a cache; pictures are shrunk to the size the 3DS shows them (it then gets a
// small JPEG over plain HTTP instead of a big WebP/JPEG over HTTPS, which its CPU is slow at).
//
//	GET /get?u=<url>                  the response of url (cached 10 minutes)
//	GET /img?u=<url>&w=W&h=H[&a=1]    the picture fitted inside WxH (never enlarged); a=1 keeps transparency (PNG)
//	GET /relay?u=<https url>          that link passed through, for programs on this PC (relayURL)

import (
	"bufio"
	"bytes"
	"compress/gzip"
	"context"
	"fmt"
	"image"
	"image/color"
	_ "image/gif"
	"image/jpeg"
	"image/png"
	"io"
	"log"
	"net"
	"net/http"
	"net/url"
	"os/exec"
	"path"
	"regexp"
	"runtime"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"time"
)

const (
	proxyDataTTL = 10 * time.Minute
	proxyImgTTL  = 24 * time.Hour
	proxyMaxBody = 16 << 20 // one response
	proxyMaxKept = 96 << 20 // the whole cache
)

var proxyClient = &http.Client{Timeout: 25 * time.Second}

type proxyEntry struct {
	status int
	ctype  string
	body   []byte
	at     time.Time
}

var proxyCache = struct {
	sync.Mutex
	m     map[string]*proxyEntry
	order []string // oldest first
	size  int
}{m: map[string]*proxyEntry{}}

// one fetch per URL at a time (a page asks for the same picture from two places at once)
var proxyFlight = struct {
	sync.Mutex
	m map[string]*sync.Mutex
}{m: map[string]*sync.Mutex{}}

func flightLock(key string) func() {
	proxyFlight.Lock()
	l := proxyFlight.m[key]
	if l == nil {
		l = &sync.Mutex{}
		proxyFlight.m[key] = l
	}
	proxyFlight.Unlock()
	l.Lock()
	return func() {
		l.Unlock()
		proxyFlight.Lock()
		delete(proxyFlight.m, key)
		proxyFlight.Unlock()
	}
}

var imgSlots = make(chan struct{}, max(2, runtime.NumCPU()/2)) // FFmpeg picture conversions at once

func cacheGet(key string, ttl time.Duration) *proxyEntry {
	proxyCache.Lock()
	defer proxyCache.Unlock()
	e := proxyCache.m[key]
	if e == nil || time.Since(e.at) > ttl {
		return nil
	}
	return e
}

func cachePut(key string, e *proxyEntry) {
	proxyCache.Lock()
	defer proxyCache.Unlock()
	if old := proxyCache.m[key]; old != nil {
		proxyCache.size -= len(old.body)
	} else {
		proxyCache.order = append(proxyCache.order, key)
	}
	proxyCache.m[key] = e
	proxyCache.size += len(e.body)
	for proxyCache.size > proxyMaxKept && len(proxyCache.order) > 0 {
		k := proxyCache.order[0]
		proxyCache.order = proxyCache.order[1:]
		if o := proxyCache.m[k]; o != nil {
			proxyCache.size -= len(o.body)
			delete(proxyCache.m, k)
		}
	}
}

// proxyAllowed: web addresses only; on this PC itself only Stremio's own local server (port 11470, where the
// "Local Files" addon lives), so the helper isn't a door into other programs on the PC.
func proxyAllowed(raw string) bool {
	u, err := url.Parse(raw)
	if err != nil || (u.Scheme != "http" && u.Scheme != "https") || u.Host == "" {
		return false
	}
	host := u.Hostname()
	if host == "localhost" {
		host = "127.0.0.1"
	}
	if ip := net.ParseIP(host); ip != nil && ip.IsLoopback() {
		return u.Port() == "11470"
	}
	return true
}

func fetchForProxy(ctx context.Context, raw string) (*proxyEntry, error) {
	req, err := http.NewRequestWithContext(ctx, "GET", raw, nil)
	if err != nil {
		return nil, err
	}
	req.Header.Set("User-Agent", appName+"-Helper/"+strconv.Itoa(version))
	resp, err := proxyClient.Do(req)
	if err != nil {
		return nil, err
	}
	defer resp.Body.Close()
	body, err := io.ReadAll(io.LimitReader(resp.Body, proxyMaxBody))
	if err != nil {
		return nil, err
	}
	return &proxyEntry{status: resp.StatusCode, ctype: resp.Header.Get("Content-Type"), body: body, at: time.Now()}, nil
}

func writeEntry(w http.ResponseWriter, r *http.Request, e *proxyEntry, hit bool) {
	if e.ctype != "" {
		w.Header().Set("Content-Type", e.ctype)
	}
	if hit {
		w.Header().Set("X-Cache", "hit")
	}
	// text (addon JSON) goes compressed, as the addons themselves send it: several times less over the Wi-Fi
	if len(e.body) > 1024 && !strings.HasPrefix(e.ctype, "image/") && strings.Contains(r.Header.Get("Accept-Encoding"), "gzip") {
		var z bytes.Buffer
		zw, _ := gzip.NewWriterLevel(&z, gzip.BestSpeed)
		zw.Write(e.body)
		zw.Close()
		w.Header().Set("Content-Encoding", "gzip")
		w.Header().Set("Content-Length", strconv.Itoa(z.Len()))
		w.WriteHeader(e.status)
		w.Write(z.Bytes())
		return
	}
	w.Header().Set("Content-Length", strconv.Itoa(len(e.body)))
	w.WriteHeader(e.status)
	w.Write(e.body)
}

func handleProxyGet(w http.ResponseWriter, r *http.Request) {
	raw := r.URL.Query().Get("u")
	if !proxyAllowed(raw) {
		http.Error(w, "bad url", http.StatusBadRequest)
		return
	}
	key := "g:" + raw
	if e := cacheGet(key, proxyDataTTL); e != nil {
		writeEntry(w, r, e, true)
		return
	}
	defer flightLock(key)()
	if e := cacheGet(key, proxyDataTTL); e != nil {
		writeEntry(w, r, e, true)
		return
	}
	e, err := fetchForProxy(r.Context(), raw)
	if err != nil {
		http.Error(w, "PC couldn't reach it: "+lastLine(err.Error()), http.StatusBadGateway)
		return
	}
	if e.status >= 200 && e.status < 300 {
		cachePut(key, e)
	}
	writeEntry(w, r, e, false)
}

func handleProxyImg(w http.ResponseWriter, r *http.Request) {
	q := r.URL.Query()
	raw := q.Get("u")
	bw, _ := strconv.Atoi(q.Get("w"))
	bh, _ := strconv.Atoi(q.Get("h"))
	alpha := q.Get("a") == "1"
	if !proxyAllowed(raw) || bw <= 0 || bh <= 0 || bw > 2048 || bh > 2048 {
		http.Error(w, "bad request", http.StatusBadRequest)
		return
	}
	key := fmt.Sprintf("i:%d:%d:%v:%s", bw, bh, alpha, raw)
	if e := cacheGet(key, proxyImgTTL); e != nil {
		writeEntry(w, r, e, true)
		return
	}
	defer flightLock(key)()
	if e := cacheGet(key, proxyImgTTL); e != nil {
		writeEntry(w, r, e, true)
		return
	}
	src, err := fetchForProxy(r.Context(), raw)
	if err != nil {
		http.Error(w, "PC couldn't reach it: "+lastLine(err.Error()), http.StatusBadGateway)
		return
	}
	if src.status < 200 || src.status >= 300 {
		writeEntry(w, r, src, false)
		return
	}
	out := shrinkPicture(r.Context(), src.body, bw, bh, alpha)
	if out == nil { // FFmpeg couldn't: the original (the 3DS decodes it itself)
		out = src
	}
	cachePut(key, out)
	writeEntry(w, r, out, false)
}

// shrinkPicture: the picture fitted inside bw x bh (never enlarged), as JPEG (PNG with transparency for alpha).
// JPEG/PNG/GIF are done here (milliseconds); anything else (WebP...) by FFmpeg.
func shrinkPicture(ctx context.Context, data []byte, bw, bh int, alpha bool) *proxyEntry {
	if e := shrinkNative(data, bw, bh, alpha); e != nil {
		return e
	}
	return shrinkFFmpeg(ctx, data, bw, bh, alpha)
}

func shrinkNative(data []byte, bw, bh int, alpha bool) *proxyEntry {
	src, _, err := image.Decode(bytes.NewReader(data))
	if err != nil {
		return nil
	}
	b := src.Bounds()
	sw, sh := b.Dx(), b.Dy()
	if sw <= 0 || sh <= 0 {
		return nil
	}
	s := min(1.0, min(float64(bw)/float64(sw), float64(bh)/float64(sh)))
	w, h := max(1, int(float64(sw)*s)), max(1, int(float64(sh)*s))
	dst := image.NewNRGBA(image.Rect(0, 0, w, h))
	// area average: each output pixel is the mean of the source pixels it covers (as the 3DS's own scaler)
	for y := 0; y < h; y++ {
		y0, y1 := y*sh/h, max(y*sh/h+1, (y+1)*sh/h)
		for x := 0; x < w; x++ {
			x0, x1 := x*sw/w, max(x*sw/w+1, (x+1)*sw/w)
			var r, g, bl, a, n uint64
			for yy := y0; yy < y1; yy++ {
				for xx := x0; xx < x1; xx++ {
					c := color.NRGBAModel.Convert(src.At(b.Min.X+xx, b.Min.Y+yy)).(color.NRGBA)
					r += uint64(c.R) * uint64(c.A)
					g += uint64(c.G) * uint64(c.A)
					bl += uint64(c.B) * uint64(c.A)
					a += uint64(c.A)
					n++
				}
			}
			if a > 0 {
				dst.SetNRGBA(x, y, color.NRGBA{uint8(r / a), uint8(g / a), uint8(bl / a), uint8(a / n)})
			}
		}
	}
	var out bytes.Buffer
	if alpha {
		if png.Encode(&out, dst) != nil {
			return nil
		}
		return &proxyEntry{status: 200, ctype: "image/png", body: out.Bytes(), at: time.Now()}
	}
	if jpeg.Encode(&out, dst, &jpeg.Options{Quality: 92}) != nil {
		return nil
	}
	return &proxyEntry{status: 200, ctype: "image/jpeg", body: out.Bytes(), at: time.Now()}
}

func shrinkFFmpeg(ctx context.Context, data []byte, bw, bh int, alpha bool) *proxyEntry {
	imgSlots <- struct{}{}
	defer func() { <-imgSlots }()
	ctx, cancel := context.WithTimeout(ctx, 20*time.Second)
	defer cancel()
	vf := fmt.Sprintf("scale='min(iw,%d)':'min(ih,%d)':force_original_aspect_ratio=decrease:flags=lanczos", bw, bh)
	args := []string{"-hide_banner", "-loglevel", "error", "-nostdin", "-i", "pipe:0", "-frames:v", "1", "-vf", vf}
	ctype := "image/jpeg"
	if alpha {
		args = append(args, "-c:v", "png", "-pix_fmt", "rgba")
		ctype = "image/png"
	} else { // 4:4:4: sharp colour edges, and any width (the 3DS decodes it)
		args = append(args, "-c:v", "mjpeg", "-q:v", "2", "-pix_fmt", "yuvj444p")
	}
	args = append(args, "-f", "image2pipe", "pipe:1")
	cmd := exec.CommandContext(ctx, ffmpegPath, args...)
	cmd.Stdin = bytes.NewReader(data)
	var out, errOut bytes.Buffer
	cmd.Stdout = &out
	cmd.Stderr = &limitedWriter{w: &errOut, left: 2048}
	if err := cmd.Run(); err != nil || out.Len() == 0 {
		log.Printf("picture: FFmpeg couldn't shrink it: %v %s", err, strings.TrimSpace(errOut.String()))
		return nil
	}
	return &proxyEntry{status: 200, ctype: ctype, body: out.Bytes(), at: time.Now()}
}

// relayURL: an https link as a plain http one on this PC (/relay), for the MobiClip encoder: Big Top's
// moflex-ffmpeg.exe is built without TLS ("Protocol not found" for https://), so direct https sources gave the Old
// 3DS an empty stream while torrents (/src) and trailers (downloaded files) worked. Other links stay as they are.
// An HLS playlist's own links are often https wherever it is itself: always through here.
func relayURL(u string) string {
	if !strings.HasPrefix(u, "https://") && !(strings.HasPrefix(u, "http://") && isHLS(u)) {
		return u
	}
	return fmt.Sprintf("http://127.0.0.1:%d/relay?u=%s", httpPort, url.QueryEscape(u))
}

var playlistURI = regexp.MustCompile(`URI="([^"]*)"`)

// relayPlaylist: an HLS playlist whose links (versions, pieces, sound tracks, keys) go through /relay too. Without it
// an Old 3DS had no sound with an https HLS stream in 3D, and nothing at all in 2D. as=: FFmpeg goes by a link's ending.
func relayPlaylist(text string, base *url.URL) string {
	link := func(ref, ending string) string {
		u, err := base.Parse(strings.TrimSpace(ref))
		if err != nil || (u.Scheme != "https" && u.Scheme != "http") {
			return ref
		}
		if e := strings.ToLower(path.Ext(u.Path)); len(e) > 1 && len(e) <= 7 {
			ending = e
		}
		return fmt.Sprintf("http://127.0.0.1:%d/relay?u=%s&as=%s", httpPort, url.QueryEscape(u.String()), ending)
	}
	lines := strings.Split(text, "\n")
	for i, l := range lines {
		l = strings.TrimRight(l, "\r")
		if strings.HasPrefix(l, "#") {
			l = playlistURI.ReplaceAllStringFunc(l, func(m string) string { return `URI="` + link(m[5:len(m)-1], "") + `"` })
		} else if strings.TrimSpace(l) != "" {
			ending := ".ts"
			if i > 0 && strings.HasPrefix(lines[i-1], "#EXT-X-STREAM-INF") {
				ending = ".m3u8"
			}
			l = link(l, ending)
		}
		lines[i] = l
	}
	return strings.Join(lines, "\n")
}

// /relay?u=<url>: that link's response passed through as it comes (Range too, so FFmpeg can seek; an HLS playlist: see
// relayPlaylist), for programs on this PC only.
func handleRelay(w http.ResponseWriter, r *http.Request) {
	host, _, _ := net.SplitHostPort(r.RemoteAddr)
	if host != "127.0.0.1" && host != "::1" {
		http.Error(w, "local only", http.StatusForbidden)
		return
	}
	u := r.URL.Query().Get("u")
	if !strings.HasPrefix(u, "https://") && !strings.HasPrefix(u, "http://") {
		http.Error(w, "bad url", http.StatusBadRequest)
		return
	}
	if pu, err := url.Parse(u); err == nil && r.Method == http.MethodGet && strings.HasSuffix(pu.Hostname(), ".googlevideo.com") {
		relayInRanges(w, r, u)
		return
	}
	req, err := http.NewRequestWithContext(r.Context(), r.Method, u, nil)
	if err != nil {
		http.Error(w, "bad url", http.StatusBadRequest)
		return
	}
	for _, h := range []string{"Range", "If-Range"} {
		if v := r.Header.Get(h); v != "" {
			req.Header.Set(h, v)
		}
	}
	req.Header.Set("User-Agent", "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/130.0 Safari/537.36")
	req.Header.Set("Accept-Encoding", "identity") // the bytes as stored: lengths and ranges stay right
	resp, err := http.DefaultClient.Do(req)
	if err != nil {
		http.Error(w, "PC couldn't reach it: "+lastLine(err.Error()), http.StatusBadGateway)
		return
	}
	defer resp.Body.Close()
	body := bufio.NewReader(resp.Body)
	if rg := r.Header.Get("Range"); resp.StatusCode/100 == 2 && r.Method == http.MethodGet && (rg == "" || rg == "bytes=0-") {
		if b, _ := body.Peek(10); bytes.HasPrefix(bytes.TrimPrefix(b, []byte("\xef\xbb\xbf")), []byte("#EXTM3U")) {
			b, err := io.ReadAll(io.LimitReader(body, 16<<20))
			if err != nil {
				http.Error(w, "PC couldn't read it: "+lastLine(err.Error()), http.StatusBadGateway)
				return
			}
			w.Header().Set("Content-Type", "application/vnd.apple.mpegurl")
			io.WriteString(w, relayPlaylist(string(b), resp.Request.URL)) // (its address after redirects)
			return
		}
	}
	for _, h := range []string{"Content-Type", "Content-Length", "Content-Range", "Accept-Ranges", "Last-Modified", "ETag"} {
		if v := resp.Header.Get(h); v != "" {
			w.Header().Set(h, v)
		}
	}
	w.WriteHeader(resp.StatusCode)
	if r.Method != http.MethodHead {
		io.Copy(w, body)
	}
}

// handleYtRelay: the 3DS's YouTube videos, through this PC. Only YouTube's video servers; read as /relay does (4 MB
// ranges), with a stalled range started again.
func handleYtRelay(w http.ResponseWriter, r *http.Request) {
	u := r.URL.Query().Get("u")
	pu, err := url.Parse(u)
	if err != nil || pu.Scheme != "https" || !strings.HasSuffix(pu.Hostname(), ".googlevideo.com") || r.Method != http.MethodGet {
		http.Error(w, "only YouTube's video links", http.StatusBadRequest)
		return
	}
	relayInRanges(w, r, u)
}

// stallCopy copies body to w; when nothing arrives for stall, cancel() is called (the read then fails).
func stallCopy(w io.Writer, body io.Reader, stall time.Duration, cancel func()) (int64, bool, error) {
	var stalled atomic.Bool
	t := time.AfterFunc(stall, func() { stalled.Store(true); cancel() })
	defer t.Stop()
	buf := make([]byte, 64<<10)
	var n int64
	for {
		k, err := body.Read(buf)
		if k > 0 {
			t.Reset(stall)
			if _, werr := w.Write(buf[:k]); werr != nil {
				return n, false, werr
			}
			n += int64(k)
		}
		if err == io.EOF {
			return n, false, nil
		}
		if err != nil {
			return n, stalled.Load(), err
		}
	}
}

// relayInRanges: a YouTube video link read in 4 MB ranges, one after the other, sent on as one response (with the
// asked range). YouTube sends one long read at only ~2x the video's rate (measured 123 KB/s); ranges come at
// ~3.9 MB/s, as yt-dlp gets them.
func relayInRanges(w http.ResponseWriter, r *http.Request, u string) {
	const chunk = 4 << 20
	start, end, ranged := int64(0), int64(-1), false
	if rg := r.Header.Get("Range"); strings.HasPrefix(rg, "bytes=") {
		parts := strings.SplitN(strings.TrimPrefix(rg, "bytes="), "-", 2)
		if a, err := strconv.ParseInt(parts[0], 10, 64); err == nil {
			start, ranged = a, true
			if len(parts) == 2 && parts[1] != "" {
				if b, err := strconv.ParseInt(parts[1], 10, 64); err == nil && b >= a {
					end = b
				}
			}
		}
	}
	pos, first, tries := start, true, 0
	for {
		last := pos + chunk - 1
		if end >= 0 && last > end {
			last = end
		}
		ctx, cancel := context.WithCancel(r.Context())
		req, err := http.NewRequestWithContext(ctx, http.MethodGet, u, nil)
		if err != nil {
			cancel()
			http.Error(w, "bad url", http.StatusBadRequest)
			return
		}
		req.Header.Set("Range", fmt.Sprintf("bytes=%d-%d", pos, last))
		req.Header.Set("User-Agent", "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/130.0 Safari/537.36")
		req.Header.Set("Accept-Encoding", "identity")
		quiet := time.AfterFunc(8*time.Second, cancel) // (no answer at all, from both servers: ytHTTP)
		resp, err := ytHTTP.Do(req)
		quiet.Stop()
		if err != nil {
			cancel()
			if r.Context().Err() == nil && (tries < 2 || !first && tries < 5) { // (again from where it got to)
				tries++
				log.Printf("YouTube relay: range at %d MB failed (%s), again", pos>>20, lastLine(err.Error()))
				time.Sleep(time.Duration(tries) * 300 * time.Millisecond)
				continue
			}
			if first {
				http.Error(w, "PC couldn't reach it: "+lastLine(err.Error()), http.StatusBadGateway)
			}
			return
		}
		if resp.StatusCode != http.StatusPartialContent {
			cancel()
			log.Printf("YouTube relay: HTTP %d at %d MB from %s", resp.StatusCode, pos>>20, strings.TrimSuffix(resp.Request.URL.Host, ".googlevideo.com"))
			if first { // (past the end: 416, an expired link: 403...) passed on
				w.WriteHeader(resp.StatusCode)
				io.Copy(w, resp.Body)
			}
			resp.Body.Close()
			return
		}
		if first {
			cr := resp.Header.Get("Content-Range") // bytes a-b/total
			total, err := strconv.ParseInt(cr[strings.LastIndex(cr, "/")+1:], 10, 64)
			if err != nil || total <= start {
				resp.Body.Close()
				http.Error(w, "unexpected reply from YouTube", http.StatusBadGateway)
				return
			}
			if end < 0 || end >= total {
				end = total - 1
			}
			if v := resp.Header.Get("Content-Type"); v != "" {
				w.Header().Set("Content-Type", v)
			}
			w.Header().Set("Accept-Ranges", "bytes")
			w.Header().Set("Content-Length", strconv.FormatInt(end-start+1, 10))
			if ranged {
				w.Header().Set("Content-Range", fmt.Sprintf("bytes %d-%d/%d", start, end, total))
				w.WriteHeader(http.StatusPartialContent)
			} else {
				w.WriteHeader(http.StatusOK)
			}
			first = false
		}
		n, stalled, err := stallCopy(w, resp.Body, 4*time.Second, cancel)
		resp.Body.Close()
		cancel()
		pos += n
		if n > 0 {
			tries = 0
		}
		if stalled && pos <= end && r.Context().Err() == nil && tries < 5 { // YouTube went quiet: the rest again
			tries++
			log.Printf("YouTube relay: stalled at %d MB, asking again", pos>>20)
			continue
		}
		if pos <= end && r.Context().Err() == nil && (err != nil || n == 0) && tries < 5 { // (broke off: the rest again)
			tries++
			log.Printf("YouTube relay: broke off at %d MB (%v), asking again", pos>>20, err)
			time.Sleep(time.Duration(tries) * 200 * time.Millisecond)
			continue
		}
		if err != nil || n == 0 || pos > end || r.Context().Err() != nil {
			return
		}
	}
}
