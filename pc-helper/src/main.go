// STREDS Helper: runs on a PC on the same network as the 3DS.
//
// The 3DS asks it to play a source (a direct link or a torrent magnet link).
// The helper downloads it (torrents through anacrolix/torrent, in playback
// order), converts it with FFmpeg to something the 3DS plays easily
// (400x240 H.264 baseline + AAC stereo, Matroska), and streams that to the
// 3DS. Seeking restarts the conversion at the new time.
//
// Protocol (all HTTP on port 11477, JSON replies; discovery on UDP 11478):
//
//	UDP "S3DS-HELPER?"        -> "S3DS-HELPER 11477 <pc name>"
//	GET /hello                -> {"app":"STREDS Helper","version":1}
//	GET /prepare?src=<url>    -> {"id":"..."}           (starts work, returns at once)
//	GET /status?id=           -> {"state":"preparing|ready|error","text":"...","duration":s,"error":"..."}
//	                             + "audio":[{"lang","title","codec","channels"}], "subs":[{"lang","title","codec"}]
//	GET /stream?id=&t=<s>&a=<n> -> video/x-matroska from second t (timestamps = movie time),
//	                             audio track n, all text subtitle tracks as SRT
//
// The same protocol can be served by a phone app later.
package main

import (
	"bufio"
	"context"
	"crypto/sha1"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log"
	"log/slog"
	"net"
	"net/http"
	"net/url"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"strconv"
	"strings"
	"sync"
	"time"

	"github.com/anacrolix/torrent"
	"github.com/anacrolix/torrent/metainfo"
)

const (
	httpPort      = 11477
	discoveryPort = 11478
	version       = 1
	idleDrop      = 15 * time.Minute // forget a source unused this long
	torrentRAM    = 512 << 20        // torrent data kept in memory at most (soft limit; 2 consoles far apart need room)
)

var (
	logOut io.Writer = os.Stdout

	ffmpegPath  string
	ffprobePath string
	ytdlpPath   string // optional: yt-dlp.exe plays YouTube trailers ("ytdl:<id>" sources)
	dataDir     string
	client      *torrent.Client
	clientErr   error
	clientOnce  sync.Once

	mu       sync.Mutex
	sessions = map[string]*session{}
)

// One audio or subtitle track of the source.
type track struct {
	Index    int    `json:"-"` // FFmpeg stream index in the source
	Lang     string `json:"lang"`
	Title    string `json:"title"`
	Codec    string `json:"codec"`
	Channels int    `json:"channels,omitempty"`
}

// Subtitle formats FFmpeg can turn into SRT text (pictures like PGS can't be).
var textSubs = map[string]bool{"subrip": true, "srt": true, "ass": true, "ssa": true, "webvtt": true,
	"mov_text": true, "text": true, "microdvd": true, "subviewer": true}

type session struct {
	id       string
	src      string
	state    string // preparing, ready, error
	errText  string
	duration float64
	width    int // the video's picture (for 2D to 3D)
	height   int
	sar      string // sample aspect, "1:1"
	rate     string // frame rate, "24000/1001"
	vcodec   string // the picture's codec ("h264", "hevc", "av1"...)
	input    string // what FFmpeg reads
	audioIn  string // a separate sound link (YouTube serves picture and sound apart), "" = in input
	crop     string // "crop=w:h:x:y," cutting black bars baked into the picture (trailers), "" = none
	lastUsed time.Time
	audio    []track // audio tracks of the source, in order
	subs     []track // text subtitle tracks (sent along as SRT)

	tor      *torrent.Torrent
	file     *torrent.File
	ctx      context.Context
	cancel   context.CancelFunc
	lastRead int64
	lastAt   time.Time
	speedKBs int64
}

// ------------------------------------------------------------------ main --

func main() {
	log.SetFlags(log.Ltime)
	exe, _ := os.Executable()
	dir := filepath.Dir(exe)
	// Messages go to the window only: no log file on the PC.
	stdin = bufio.NewReader(os.Stdin)
	toolDir = dir
	loadToolAnswers()
	ffmpegPath = findTool(dir, "ffmpeg")
	ffprobePath = findTool(dir, "ffprobe")
	if ffmpegPath == "" || ffprobePath == "" {
		ffmpegPath, ffprobePath = "", "" // both or neither
	}
	ytdlpPath = findTool(dir, "yt-dlp")
	init3d(dir)
	// Missing tools: asked before anything starts (tools.go)
	if !toolsAtStart() {
		fmt.Println("OK: the helper won't run. The 3DS app works on its own without it.")
		fmt.Println("Press Enter to close.")
		readLine()
		return
	}
	dataDir = filepath.Join(os.TempDir(), appName+"Helper")
	os.RemoveAll(dataDir) // leftovers from last time
	os.MkdirAll(dataDir, 0o755)
	host, _ := os.Hostname()
	go discovery(host)
	go cleanup()

	mux := http.NewServeMux()
	mux.HandleFunc("/hello", handleHello)
	mux.HandleFunc("/prepare", handlePrepare)
	mux.HandleFunc("/status", handleStatus)
	mux.HandleFunc("/stream", handleStream)
	mux.HandleFunc("/src/", handleSource)
	mux.HandleFunc("/setup3d", handleSetup3d)
	mux.HandleFunc("/depth3d", handleDepth3d)
	mux.HandleFunc("/get", handleProxyGet) // loading through the PC (proxy.go)
	mux.HandleFunc("/img", handleProxyImg)
	mux.HandleFunc("/relay", handleRelay)                // https for the MobiClip encoder (proxy.go)
	mux.HandleFunc("/yt", handleYtRelay)                 // the 3DS's YouTube videos through this PC (proxy.go)
	mux.HandleFunc("/offline/start", handleOfflineStart) // offline downloads (offline.go)
	mux.HandleFunc("/offline/status", handleOfflineStatus)
	mux.HandleFunc("/offline/file", handleOfflineFile)
	mux.HandleFunc("/offline/delete", handleOfflineDelete)
	go offlineCleanup()

	fmt.Println(appName + " Helper")
	fmt.Println("=================")
	fmt.Printf("Running on %s, port %d. Leave this window open while you watch.\n", host, httpPort)
	for _, ip := range localIPs() {
		fmt.Printf("  This PC's address: %s\n", ip)
	}
	fmt.Println("If Windows asks whether to allow network access, allow it on private networks,")
	fmt.Println("otherwise the 3DS can't find this helper.")
	fmt.Println("Type T and press Enter to see the tools it uses (FFmpeg, yt-dlp, the MobiClip encoder, 2D to 3D).")
	fmt.Println("Type L and press Enter for the licences of what the helper is made of.")
	fmt.Println()
	go func() { // the window's keyboard: T shows the tools
		for {
			switch readLine() {
			case "t":
				toolsCommand()
			case "l":
				noticesCommand()
			}
		}
	}()
	srv := &http.Server{Addr: fmt.Sprintf(":%d", httpPort), Handler: homeOnly(mux)}
	if err := srv.ListenAndServe(); err != nil {
		fmt.Println("Couldn't start:", err)
		fmt.Println("(Is the helper already running?) Close this window.")
		select {} // (the keyboard goroutine reads Enter; the user closes the window)
	}
}

// homeOnly: answers devices on this PC's own network and programs on the PC itself, nobody further away; and no web
// pages: one open in a browser here could otherwise ask the helper for things behind the user's back (browsers mark
// what a page asks for; an address typed in by hand is "none").
func homeOnly(next http.Handler) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		site := r.Header.Get("Sec-Fetch-Site")
		if r.Header.Get("Origin") != "" || (site != "" && site != "none") {
			http.Error(w, "not for web pages", http.StatusForbidden)
			return
		}
		host, _, _ := net.SplitHostPort(r.RemoteAddr)
		if i := strings.IndexByte(host, '%'); i >= 0 { // (IPv6's "%zone")
			host = host[:i]
		}
		if ip := net.ParseIP(host); ip == nil || !nearby(ip) {
			http.Error(w, "only on the home network", http.StatusForbidden)
			return
		}
		next.ServeHTTP(w, r)
	})
}

// nearby: this PC, a private address, or one on a network this PC is on (some networks give out public addresses).
func nearby(ip net.IP) bool {
	if ip.IsLoopback() || ip.IsPrivate() || ip.IsLinkLocalUnicast() {
		return true
	}
	addrs, _ := net.InterfaceAddrs()
	for _, a := range addrs {
		if n, ok := a.(*net.IPNet); ok && n.Contains(ip) {
			return true
		}
	}
	return false
}

func findTool(dir, name string) string {
	for _, p := range []string{filepath.Join(dir, name+".exe"), filepath.Join(dir, "ffmpeg", "bin", name+".exe"), filepath.Join(dir, name)} {
		if st, err := os.Stat(p); err == nil && !st.IsDir() {
			return p
		}
	}
	if p, err := exec.LookPath(name); err == nil {
		return p
	}
	return ""
}

func localIPs() []string {
	var out []string
	addrs, _ := net.InterfaceAddrs()
	for _, a := range addrs {
		// Skip loopback and link-local (169.254.x.x: adapters with no network).
		if n, ok := a.(*net.IPNet); ok && n.IP.To4() != nil && !n.IP.IsLoopback() && !n.IP.IsLinkLocalUnicast() {
			out = append(out, n.IP.String())
		}
	}
	return out
}

// ------------------------------------------------------------- discovery --

func discovery(host string) {
	conn, err := net.ListenUDP("udp4", &net.UDPAddr{Port: discoveryPort})
	if err != nil {
		log.Println("discovery disabled:", err)
		return
	}
	buf := make([]byte, 256)
	for {
		n, from, err := conn.ReadFromUDP(buf)
		if err != nil {
			continue
		}
		if strings.TrimSpace(string(buf[:n])) == "S3DS-HELPER?" {
			reply := fmt.Sprintf("S3DS-HELPER %d %s", httpPort, host)
			conn.WriteToUDP([]byte(reply), from)
		}
	}
}

// ---------------------------------------------------------------- handlers --

func writeJSON(w http.ResponseWriter, v any) {
	w.Header().Set("Content-Type", "application/json")
	json.NewEncoder(w).Encode(v)
}

func handleHello(w http.ResponseWriter, r *http.Request) {
	// the drive its temporary files go on: free space
	free, total, drive := diskSpace(dataDir)
	writeJSON(w, map[string]any{"app": appName + " Helper", "version": version, "trailers": ytdlpPath != "", "ffmpeg": ffmpegPath != "",
		"sbs": engine3d.Ready(), "sbs3d": status3d(), "proxy": true, "ytRelay": true, "offline": true, "offline3d": true,
		"diskFreeMB": free >> 20, "diskTotalMB": total >> 20, "diskDrive": drive})
}

func handlePrepare(w http.ResponseWriter, r *http.Request) {
	src := r.URL.Query().Get("src")
	if !strings.HasPrefix(src, "http://") && !strings.HasPrefix(src, "https://") && !strings.HasPrefix(src, "magnet:") &&
		!strings.HasPrefix(src, "ytdl:") {
		http.Error(w, "bad src", http.StatusBadRequest)
		return
	}
	sum := sha1.Sum([]byte(src))
	id := hex.EncodeToString(sum[:8])
	mu.Lock()
	s, ok := sessions[id]
	if ok && s.state == "error" {
		s.cancel()
		delete(sessions, id)
		ok = false
	}
	if !ok {
		ctx, cancel := context.WithCancel(context.Background())
		s = &session{id: id, src: src, state: "preparing", ctx: ctx, cancel: cancel}
		sessions[id] = s
		go prepare(s)
	}
	s.lastUsed = time.Now()
	mu.Unlock()
	log.Printf("[%s] prepare %s", id, src)
	writeJSON(w, map[string]any{"id": id})
}

func handleStatus(w http.ResponseWriter, r *http.Request) {
	mu.Lock()
	s := sessions[r.URL.Query().Get("id")]
	if s == nil {
		mu.Unlock()
		writeJSON(w, map[string]any{"state": "error", "error": "the helper forgot this video (restarted?)"})
		return
	}
	s.lastUsed = time.Now()
	reply := map[string]any{"state": s.state, "text": statusText(s), "duration": s.duration, "error": s.errText,
		"audio": s.audio, "subs": s.subs}
	if s.state == "ready" {
		if s.width > 0 && s.height > 0 { // the picture's shape (the 3DS keeps vertical videos 2D unless asked)
			fw, fh := fitPicture(s.width, s.height, s.sar)
			reply["width"], reply["height"] = fw, fh
		}
		// Old 3DS MobiClip: the picture inside the bars of each eye (2D: the bars baked into the source cut first;
		// 3D: the whole source, see stream3D). YouTube in 3D fills the eye: no bars, nothing to say.
		reply["pic2d"] = moflexPicture(s.width, s.height, s.sar, s.crop)
		if !strings.HasPrefix(s.src, "ytdl:") {
			reply["pic3d"] = moflexPicture(s.width, s.height, s.sar, "")
		}
	}
	mu.Unlock()
	writeJSON(w, reply)
}

// youtubeProgress: how much of a YouTube video the PC has downloaded so far (yt-dlp writes the picture and the
// sound as <id>.f<format>.* files, then joins them into <id>.mkv). Caller holds mu.
func youtubeProgress(s *session) string {
	var n int64
	for _, yt := range strings.Split(strings.TrimPrefix(s.src, "ytdl:"), ",") {
		yt = strings.TrimSpace(yt)
		if at := strings.IndexByte(yt, '@'); at >= 0 { // "<id>@<height>": saved as <id>_<height>
			if yt[at+1:] == "480" {
				yt = yt[:at]
			} else {
				yt = yt[:at] + "_" + yt[at+1:]
			}
		}
		if yt == "" || strings.ContainsAny(yt, `/\.*?[`) {
			continue
		}
		files, _ := filepath.Glob(filepath.Join(dataDir, "trailers", yt+".*"))
		for _, f := range files {
			if fi, err := os.Stat(f); err == nil {
				n += fi.Size()
			}
		}
	}
	if n < 1<<20 {
		return "PC: getting the video from YouTube..."
	}
	return fmt.Sprintf("PC: downloading from YouTube (%d MB)...", n>>20)
}

// statusText: one short line for the 3DS screen. Caller holds mu.
func statusText(s *session) string {
	if s.tor == nil {
		if s.state == "preparing" {
			if strings.HasPrefix(s.src, "ytdl:") {
				return youtubeProgress(s)
			}
			return "PC: opening the video..."
		}
		return "PC: converting"
	}
	if s.tor.Info() == nil {
		st := s.tor.Stats()
		return fmt.Sprintf("PC: getting the torrent's file list (%d peers)...", st.ActivePeers)
	}
	st := s.tor.Stats()
	read := st.BytesReadUsefulData.Int64()
	now := time.Now()
	if !s.lastAt.IsZero() && now.Sub(s.lastAt) > 500*time.Millisecond {
		s.speedKBs = (read - s.lastRead) * 1000 / now.Sub(s.lastAt).Milliseconds() / 1024
	}
	if s.lastAt.IsZero() || now.Sub(s.lastAt) > 500*time.Millisecond {
		s.lastRead, s.lastAt = read, now
	}
	return fmt.Sprintf("PC: torrent %d peers, %d KB/s", st.ActivePeers, s.speedKBs)
}

func shortSrc(src string) string {
	if len(src) > 70 {
		return src[:70] + "..."
	}
	return src
}

// ------------------------------------------------------------ preparation --

func getClient() (*torrent.Client, error) {
	clientOnce.Do(func() {
		cfg := torrent.NewDefaultClientConfig()
		cfg.DataDir = dataDir
		// Torrent data stays in RAM (see memstore.go): nothing is written to
		// disk, so a full disk can't break playback.
		store := newMemStore(torrentRAM)
		store.onEvict = func(ih metainfo.Hash, index int) {
			if client == nil {
				return
			}
			if t, ok := client.Torrent(ih); ok {
				t.Piece(index).UpdateCompletion()
			}
		}
		cfg.DefaultStorage = store
		cfg.Seed = false
		cfg.ListenPort = 0
		// The torrent library's own warnings and errors go to the log too.
		cfg.Slogger = slog.New(slog.NewTextHandler(logOut, &slog.HandlerOptions{Level: slog.LevelWarn}))
		client, clientErr = torrent.NewClient(cfg)
	})
	return client, clientErr
}

func fail(s *session, msg string) {
	mu.Lock()
	s.state = "error"
	s.errText = msg
	mu.Unlock()
	log.Printf("[%s] failed: %s", s.id, msg)
}

func prepare(s *session) {
	if ffmpegPath == "" {
		fail(s, "FFmpeg isn't on the PC yet: type T in the helper's window to add it")
		return
	}
	input := s.src
	audioLink := ""
	if strings.HasPrefix(s.src, "ytdl:") {
		// A YouTube video (trailers, channel videos). Up to 10 minutes: yt-dlp downloads it whole first (480p: a
		// trailer is a few MB in seconds), then it streams from the file. Longer: streamed from YouTube's links through
		// /relay in ranges (a 2 h 15 min video is 512 MB at 480p: more than this PC's disk had free, and a 24-minute
		// one took 30 s to download). Not FFmpeg reading YouTube's link itself: one long read gets ~2x the video's
		// rate (measured 123 KB/s), which stuttered; 1 MB ranges come at ~3.9 MB/s.
		// no-certifi: Windows' own certificates (antivirus HTTPS scanning adds its root there only).
		if ytdlpPath == "" {
			fail(s, "yt-dlp.exe isn't next to the helper (needed for trailers)")
			return
		}
		dir := filepath.Join(dataDir, "trailers")
		os.MkdirAll(dir, 0o755)
		file, lastErr := "", ""
		for _, yt := range strings.Split(strings.TrimPrefix(s.src, "ytdl:"), ",") { // the next one when one is blocked here
			yt = strings.TrimSpace(yt)
			height := 480 // "<id>@<height>": a height the 3DS listed (it shows every one YouTube has)
			if at := strings.IndexByte(yt, '@'); at >= 0 {
				if h, err := strconv.Atoi(yt[at+1:]); err == nil && h >= 144 && h <= 4320 {
					height = h
				}
				yt = yt[:at]
			}
			if yt == "" || strings.ContainsAny(yt, `/\.@`) {
				continue
			}
			name := yt
			if height != 480 {
				name = fmt.Sprintf("%s_%d", yt, height)
			}
			var short []string // a short video's links
			if _, err := os.Stat(filepath.Join(dir, name+".mkv")); err != nil && !strings.Contains(s.src, ",") {
				// one video (not a trailer list, not downloaded already): long ones are streamed
				secs, links, err := youtubeLinks(s, yt, height)
				if err == "" && secs > 600 && len(links) >= 1 {
					input = relayURL(links[0])
					if len(links) >= 2 {
						audioLink = relayURL(links[1])
					}
					log.Printf("[%s] YouTube %s: %d min, streamed from YouTube", s.id, yt, secs/60)
					break
				}
				if err != "" {
					lastErr = err
					if s.ctx.Err() != nil {
						return
					}
					continue
				}
				short = links
			}
			f, err := fetchLinks(s, dir, name, short)
			if err != "" && len(short) > 0 && s.ctx.Err() == nil { // (the second try worked at once each time it was seen)
				f, err = fetchLinks(s, dir, name, short)
			}
			if err != "" && s.ctx.Err() == nil {
				f, err = fetchTrailer(s, dir, yt, name, height)
			}
			if err == "" {
				file = f
				break
			}
			lastErr = err
			if s.ctx.Err() != nil {
				return
			}
		}
		if file == "" && audioLink == "" && !strings.HasPrefix(input, "http") {
			fail(s, "yt-dlp couldn't get the video: "+lastErr)
			return
		}
		if file != "" {
			input = file
		}
		// Bars are cut from trailers only. The 3DS asks for YouTube videos with "@height" and for trailers without.
		if file != "" && !strings.Contains(s.src, "@") { // (streamed: no bar search, it would read 40 s of video first)
			if c := detectBars(s, file); c != "" {
				mu.Lock()
				s.crop = c + ","
				mu.Unlock()
			}
		}
	}
	if strings.HasPrefix(s.src, "magnet:") {
		cl, err := getClient()
		if err != nil {
			fail(s, "torrent engine: "+err.Error())
			return
		}
		t, err := cl.AddMagnet(s.src)
		if err != nil {
			fail(s, "bad torrent link: "+err.Error())
			return
		}
		mu.Lock()
		s.tor = t
		mu.Unlock()
		select {
		case <-t.GotInfo():
		case <-s.ctx.Done():
			return
		case <-time.After(3 * time.Minute):
			fail(s, "couldn't get the torrent's file list from peers")
			return
		}
		f := pickFile(t, s.src)
		if f == nil {
			fail(s, "no video file in this torrent")
			return
		}
		mu.Lock()
		s.file = f
		mu.Unlock()
		input = fmt.Sprintf("http://127.0.0.1:%d/src/%s", httpPort, s.id)
		log.Printf("[%s] torrent file: %s (%d MB)", s.id, f.DisplayPath(), f.Length()>>20)
	}

	// Length of the video (also proves FFmpeg can read it).
	ctx, cancel := context.WithTimeout(s.ctx, 4*time.Minute)
	defer cancel()
	probeArgs := append(httpInputArgs(input), "-v", "error",
		"-show_entries", "format=duration,format_name:stream=index,codec_type,codec_name,channels,width,height,sample_aspect_ratio,avg_frame_rate:stream_tags=language,title",
		"-of", "json", input)
	cmd := exec.CommandContext(ctx, ffprobePath, probeArgs...)
	var probeErr strings.Builder
	cmd.Stderr = &limitedWriter{w: &probeErr, left: 4096}
	out, err := cmd.Output()
	if err != nil {
		if s.ctx.Err() != nil {
			return
		}
		why := lastLine(probeErr.String())
		log.Printf("[%s] FFprobe failed on %s: %v\n%s", s.id, shortSrc(input), err, strings.TrimSpace(probeErr.String()))
		if ctx.Err() != nil {
			why = "timed out"
		}
		if why == "" {
			why = err.Error()
		}
		fail(s, "FFmpeg couldn't read the video: "+why)
		return
	}
	var probe struct {
		Format struct {
			Duration   string `json:"duration"`
			FormatName string `json:"format_name"`
		} `json:"format"`
		Streams []struct {
			Index     int               `json:"index"`
			CodecType string            `json:"codec_type"`
			CodecName string            `json:"codec_name"`
			Channels  int               `json:"channels"`
			Width     int               `json:"width"`
			Height    int               `json:"height"`
			SAR       string            `json:"sample_aspect_ratio"`
			Rate      string            `json:"avg_frame_rate"`
			Tags      map[string]string `json:"tags"`
		} `json:"streams"`
	}
	if err := json.Unmarshal(out, &probe); err != nil {
		fail(s, "FFmpeg couldn't read the video: unexpected probe output")
		return
	}
	if strings.Contains(probe.Format.FormatName, "hls") {
		hlsInputs.Store(input, true)
	}
	dur, _ := strconv.ParseFloat(probe.Format.Duration, 64)
	var audio, subs []track
	var vw, vh int
	var sar, rate, vcodec string
	for _, st := range probe.Streams {
		if st.CodecType == "video" && vw == 0 && st.Width > 0 && st.CodecName != "mjpeg" && st.CodecName != "png" {
			vw, vh, sar, rate, vcodec = st.Width, st.Height, st.SAR, st.Rate, st.CodecName
		}
		t := track{Index: st.Index, Lang: st.Tags["language"], Title: st.Tags["title"], Codec: st.CodecName, Channels: st.Channels}
		if t.Lang == "" {
			t.Lang = st.Tags["LANGUAGE"]
		}
		if t.Lang == "und" {
			t.Lang = ""
		}
		switch {
		case st.CodecType == "audio":
			audio = append(audio, t)
		case st.CodecType == "subtitle" && textSubs[st.CodecName] && len(subs) < 12:
			subs = append(subs, t)
		}
	}
	mu.Lock()
	s.audio = audio
	s.subs = subs
	s.duration = dur
	s.width, s.height, s.sar, s.rate, s.vcodec = vw, vh, sar, rate, vcodec
	s.input = input
	s.audioIn = audioLink
	s.state = "ready"
	mu.Unlock()
	log.Printf("[%s] ready, %.0f min, %d audio tracks, %d text subtitle tracks", s.id, dur/60, len(audio), len(subs))
}

var videoExt = map[string]bool{".mp4": true, ".m4v": true, ".mkv": true, ".avi": true, ".webm": true, ".mov": true,
	".ts": true, ".m2ts": true, ".wmv": true, ".flv": true, ".mpg": true, ".mpeg": true, ".moflex": true}

func pickFile(t *torrent.Torrent, magnet string) *torrent.File {
	files := t.Files()
	if u, err := url.Parse(magnet); err == nil {
		if so := u.Query().Get("so"); so != "" {
			if n, err := strconv.Atoi(strings.SplitN(strings.SplitN(so, ",", 2)[0], "-", 2)[0]); err == nil && n >= 0 && n < len(files) {
				return files[n]
			}
		}
	}
	var best *torrent.File
	for _, f := range files {
		if !videoExt[strings.ToLower(filepath.Ext(f.Path()))] {
			continue
		}
		if best == nil || f.Length() > best.Length() {
			best = f
		}
	}
	return best
}

// /src/<id>: the torrent's video file as a seekable HTTP resource for FFmpeg.
// Reads pull the needed pieces first (anacrolix/torrent reader priorities).
func handleSource(w http.ResponseWriter, r *http.Request) {
	id := strings.TrimPrefix(r.URL.Path, "/src/")
	host, _, _ := net.SplitHostPort(r.RemoteAddr)
	if host != "127.0.0.1" && host != "::1" {
		http.Error(w, "local only", http.StatusForbidden)
		return
	}
	mu.Lock()
	s := sessions[id]
	var f *torrent.File
	if s != nil {
		f = s.file
		s.lastUsed = time.Now()
	}
	mu.Unlock()
	if f == nil {
		http.NotFound(w, r)
		return
	}
	rd := f.NewReader()
	defer rd.Close()
	rd.SetContext(r.Context())
	rd.SetResponsive()
	rd.SetReadahead(16 << 20)
	http.ServeContent(w, r, filepath.Base(f.Path()), time.Time{}, &loggingReader{Reader: rd, id: id})
}

// ---------------------------------------------------------------- streaming --

// handleStreamDirect: one conversion, written to w (share.go's handleStream shares it between consoles).
func handleStreamDirect(w http.ResponseWriter, r *http.Request) {
	q := r.URL.Query()
	mu.Lock()
	s := sessions[q.Get("id")]
	var input, audioIn, crop, srcRate, vcodec string
	var audio, subs []track
	if s != nil && s.state == "ready" {
		vcodec = s.vcodec
		input = s.input
		audioIn = s.audioIn
		crop = s.crop
		srcRate = s.rate
		audio, subs = s.audio, s.subs
		s.lastUsed = time.Now()
	}
	mu.Unlock()
	if input == "" {
		http.Error(w, "not ready", http.StatusConflict)
		return
	}
	t, _ := strconv.ParseFloat(q.Get("t"), 64)
	if t < 0 {
		t = 0
	}
	ts := strconv.FormatFloat(t, 'f', 3, 64)
	// Audio track: number a among the source's audio tracks.
	audioMap := "0:a:0?"
	if a, err := strconv.Atoi(q.Get("a")); err == nil && a >= 0 && a < len(audio) {
		audioMap = "0:" + strconv.Itoa(audio[a].Index)
	}
	if q.Get("aa") == "1" && len(audio) > 1 { // every sound track (a shared stream: each console picks its own)
		audioMap = "0:a?"
	}

	if q.Get("sbs") == "1" && engine3d.Ready() {
		stream3D(w, r, s, input, audioIn, ts, audioMap, subs)
		return
	}

	prog, args, ctype, dec, old, kbps := convertCommand(q, input, audioIn, crop, srcRate, vcodec, ts, audioMap, subs, "pipe:1")
	cmd := exec.CommandContext(r.Context(), prog, args...)
	if old == "mobiclip" {
		cmd.Env = moflexEnv(false, kbps)
	}
	var stderr strings.Builder
	var dcmd *exec.Cmd
	if dec != nil {
		dcmd = exec.CommandContext(r.Context(), ffmpegPath, dec...)
		dout, err := dcmd.StdoutPipe()
		if err != nil {
			http.Error(w, err.Error(), http.StatusInternalServerError)
			return
		}
		cmd.Stdin = dout
		dcmd.Stderr = &limitedWriter{w: &stderr, left: 2048}
		if err := dcmd.Start(); err != nil {
			http.Error(w, err.Error(), http.StatusInternalServerError)
			return
		}
		defer dcmd.Wait()
	}
	stdout, err := cmd.StdoutPipe()
	if err != nil {
		http.Error(w, err.Error(), http.StatusInternalServerError)
		return
	}
	cmd.Stderr = &limitedWriter{w: &stderr, left: 4096}
	if err := cmd.Start(); err != nil {
		http.Error(w, err.Error(), http.StatusInternalServerError)
		return
	}
	log.Printf("[%s] streaming from %s%s", s.id, clock(t), map[string]string{"": "", "mpeg2": " (Old 3DS: MPEG-2)",
		"mobiclip": " (Old 3DS: MobiClip)"}[old])
	// The first bytes before answering: a converter that fails (or makes nothing for 75 s) is answered with its
	// error, which the 3DS shows, instead of an empty answer it would wait on for ever.
	first := make([]byte, 64<<10)
	type got struct {
		n   int
		err error
	}
	ch := make(chan got, 1)
	go func() {
		k, e := io.ReadAtLeast(stdout, first, 1)
		ch <- got{k, e}
	}()
	var g got
	select {
	case g = <-ch:
	case <-time.After(75 * time.Second):
		if cmd.Process != nil {
			cmd.Process.Kill()
		}
		if dcmd != nil && dcmd.Process != nil {
			dcmd.Process.Kill()
		}
		g = <-ch
		g.err = errors.New("timeout")
	}
	if g.n == 0 {
		cmd.Wait()
		msg := strings.TrimSpace(stderr.String())
		if g.err != nil && g.err.Error() == "timeout" {
			msg = "the conversion made nothing in 75 s" + map[bool]string{true: ": " + msg, false: ""}[msg != ""]
		} else if msg == "" {
			msg = "the conversion stopped before making anything"
		}
		if len(msg) > 300 {
			msg = msg[len(msg)-300:]
		}
		log.Printf("[%s] conversion failed: %s", s.id, msg)
		http.Error(w, "PC helper: "+msg, http.StatusBadGateway)
		return
	}
	w.Header().Set("Content-Type", ctype)
	w.Header().Set("Cache-Control", "no-store")
	w.Write(first[:g.n])
	n, copyErr := io.Copy(w, stdout)
	n += int64(g.n)
	cmd.Wait()
	switch {
	case r.Context().Err() != nil:
		log.Printf("[%s] 3DS stopped (%d MB sent)", s.id, n>>20)
	case copyErr != nil && !errors.Is(copyErr, io.EOF):
		log.Printf("[%s] send error: %v", s.id, copyErr)
	case stderr.Len() > 0:
		log.Printf("[%s] FFmpeg: %s", s.id, strings.TrimSpace(stderr.String()))
	default:
		log.Printf("[%s] finished (%d MB sent)", s.id, n>>20)
	}
}

// convertCommand: the command converting a session's source for the 3DS from ts seconds (out: "pipe:1" to send it
// as it's made, or a file path for offline downloads; MobiClip always writes to its standard output). dec: a
// decoder to run in front of the MobiClip encoder (see moflexPipeArgs), nil if none.
func convertCommand(q url.Values, input, audioIn, crop, srcRate, vcodec, ts, audioMap string, subs []track,
	out string) (prog string, args []string, ctype string, dec []string, old string, kbps int) {
	args = []string{"-hide_banner", "-loglevel", "error", "-nostdin"}
	args = append(args, httpInputArgs(input)...)
	args = append(args, reconnectArgs(input)...)
	args = append(args, hwDecodeArgs(vcodec)...)
	args = append(args,
		"-ss", ts, "-i", input)
	if audioIn != "" {
		args = append(args, httpInputArgs(audioIn)...)
		args = append(args, reconnectArgs(audioIn)...) // (it had none: YouTube's sound ended mid-video)
		args = append(args, "-ss", ts, "-i", audioIn)
		audioMap = "1:a:0"
	}
	args = append(args, "-map", "0:v:0", "-map", audioMap)
	// Text subtitles go along as SRT tracks (the 3DS shows the one picked).
	for _, st := range subs {
		args = append(args, "-map", "0:"+strconv.Itoa(st.Index))
	}
	// Old 3DS: MPEG-2 or MobiClip instead of H.264 (see oldstream.go)
	old = oldFormat(q)
	kbps = askedKbps(q)
	video := h264Video(orKbps(kbps, 1000, false), "3.0", "medium") // (Auto: 1000 kbit/s; was 700, soft)
	if old == "mpeg2" {
		video = mpeg2Video(orKbps(kbps, 1000, false))
	}
	args = append(args, "-dn",
		// Fit the 3DS top screen keeping the shape; both sizes multiples of
		// 16 (whole macroblocks: the 3DS hardware decoder needs no cropping).
		// The scale filter keeps the display aspect in the sample aspect.
		// then a light sharpening: a 480p picture shrunk to 400x224 goes soft, more so after encoding
		"-vf", crop+"scale=w='max(16,trunc(min(400,240*dar)/16)*16)':h='max(16,trunc(min(240,400/dar)/16)*16)',"+
			"unsharp=5:5:0.6:5:5:0.0,format=yuv420p",
		"-fpsmax", "30",
		// Sharper colour edges (reds smear most at low rates): better scaling, more bits.
		"-sws_flags", "lanczos+accurate_rnd+full_chroma_int+full_chroma_inp")
	args = append(args, video...)
	args = append(args, audioArgs(old != "")...)
	args = append(args,
		"-c:s", "srt",
		// Subtitles are sparse: don't hold video back waiting for them.
		"-max_interleave_delta", "500000",
		// Timestamps continue from t, so the 3DS shows the real position.
		"-output_ts_offset", ts,
		"-f", "matroska", out)
	prog, ctype = ffmpegPath, "video/x-matroska"
	if old == "mobiclip" { // the MobiClip encoder reads the source itself
		prog, ctype = moflexEncoder(), "video/x-moflex"
		args = moflex2DArgs(input, audioIn, ts, audioMap, crop, frameRate(srcRate))
		if moflexCantDecode(vcodec) {
			dec, args = moflexPipeArgs(input, audioIn, ts, audioMap, crop, frameRate(srcRate), vcodec)
		}
	}
	return
}

type limitedWriter struct {
	w    io.Writer
	left int
}

func (l *limitedWriter) Write(p []byte) (int, error) {
	if l.left > 0 {
		k := len(p)
		if k > l.left {
			k = l.left
		}
		l.w.Write(p[:k])
		l.left -= k
	}
	return len(p), nil
}

// loggingReader records the first read error of a torrent file served to FFmpeg.
type loggingReader struct {
	torrent.Reader
	id     string
	pos    int64
	logged bool
}

func (l *loggingReader) Read(p []byte) (int, error) {
	n, err := l.Reader.Read(p)
	// A piece dropped from RAM just before it was read (two consoles far apart in one torrent, "Stream ends prematurely
 // at 0"): the library learns it's gone and downloads it again; wait for that rather than fail.
	for tries := 0; n == 0 && err != nil && strings.Contains(err.Error(), errPieceGone.Error()) && tries < 120; tries++ {
		if tries == 0 {
			log.Printf("[%s] a piece at %d MB was dropped from memory: getting it again", l.id, l.pos>>20)
		}
		time.Sleep(250 * time.Millisecond)
		n, err = l.Reader.Read(p)
	}
	l.pos += int64(n)
	if err != nil && err != io.EOF && !errors.Is(err, context.Canceled) && !l.logged {
		l.logged = true
		log.Printf("[%s] torrent read error at %d MB: %v", l.id, l.pos>>20, err)
	}
	return n, err
}

func (l *loggingReader) Seek(off int64, whence int) (int64, error) {
	p, err := l.Reader.Seek(off, whence)
	if err == nil {
		l.pos = p
	}
	return p, err
}

// Input options for web sources: a browser User-Agent (some servers refuse
// unknown programs). Not for the helper's own torrent server.
// hlsInputs: links FFprobe found to be HLS playlists (some have no ".m3u8" in them).
var hlsInputs sync.Map

// reconnectArgs: FFmpeg's reconnect options for a web link, except for HLS playlists: there FFmpeg takes each
// piece's normal end for a dropped connection and reconnects for ever without making a picture (an AV1 720p playlist
// stuck "Receiving the converted video..." in 2D to 3D).
func reconnectArgs(input string) []string {
	if !strings.HasPrefix(input, "http") {
		return nil
	}
	if isHLS(input) {
		return nil
	}
	return []string{"-reconnect", "1", "-reconnect_streamed", "1", "-reconnect_delay_max", "5"}
}

// isHLS: a link found to be an HLS playlist, or named like one
func isHLS(input string) bool {
	if _, ok := hlsInputs.Load(input); ok {
		return true
	}
	u, err := url.Parse(input)
	return err == nil && strings.HasSuffix(strings.ToLower(u.Path), ".m3u8")
}

func httpInputArgs(input string) []string {
	if (strings.HasPrefix(input, "http://") || strings.HasPrefix(input, "https://")) && !strings.HasPrefix(input, "http://127.0.0.1:") {
		return []string{"-user_agent", "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/130.0 Safari/537.36"}
	}
	return nil
}

func lastLine(s string) string {
	lines := strings.Split(strings.TrimSpace(s), "\n")
	l := strings.TrimSpace(lines[len(lines)-1])
	// Drop FFmpeg's "[component @ 0x...] " prefix.
	if i := strings.Index(l, "] "); strings.HasPrefix(l, "[") && i > 0 {
		l = l[i+2:]
	}
	if len(l) > 120 {
		l = l[:120]
	}
	return l
}

func clock(t float64) string {
	s := int(t)
	return fmt.Sprintf("%d:%02d:%02d", s/3600, s/60%60, s%60)
}

// ----------------------------------------------------------------- cleanup --

func cleanup() {
	for range time.Tick(time.Minute) {
		var drop []*session
		mu.Lock()
		var files []string // downloaded YouTube videos of the dropped sessions
		for id, s := range sessions {
			if time.Since(s.lastUsed) > idleDrop {
				drop = append(drop, s)
				delete(sessions, id)
				if strings.HasPrefix(s.input, filepath.Join(dataDir, "trailers")+string(filepath.Separator)) {
					files = append(files, s.input)
				}
			}
		}
		mu.Unlock()
		for _, f := range files {
			os.Remove(f)
		}
		for _, s := range drop {
			s.cancel()
			if s.tor != nil {
				name := s.tor.Name()
				s.tor.Drop()
				if name != "" {
					os.RemoveAll(filepath.Join(dataDir, name))
				}
			}
			log.Printf("[%s] closed (unused)", s.id)
		}
	}
}

// youtubeFormat: yt-dlp's choice of version up to height (H.264 first, the sound as M4A).
func youtubeFormat(height int) string {
	h := strconv.Itoa(height)
	return "bv*[height<=" + h + "][vcodec^=avc1]+ba[ext=m4a]/bv*[height<=" + h + "]+ba/b[height<=" + h + "]"
}

// youtubeLinks: YouTube video yt's length (seconds) and links (picture up to height, then sound; or one link with
// both), or why it failed.
func youtubeLinks(s *session, yt string, height int) (int, []string, string) {
	why := ""
	for i, client := range ytClients {
		secs, links, err := youtubeLinksAs(s, yt, height, client)
		if s.ctx.Err() != nil {
			return 0, nil, "canceled"
		}
		if err != "" {
			why = err
			if i == 0 && strings.Contains(err, "Private video") {
				break
			}
			continue
		}
		if ytLinksWhole(s.ctx, links) {
			return secs, links, ""
		}
		log.Printf("[%s] YouTube %s: these links stop partway (403), asking for new ones", s.id, yt)
		why = "YouTube's links stop partway (403)"
		ytForgetVisitor()
	}
	return 0, nil, why
}

// ytClients: the apps yt-dlp asks YouTube as, in order ("" = its own choice). Some of the links YouTube gives stop
// after the first few MB (403 for the rest), for as long as they live: 4 of 10 with yt-dlp's own choice, fewer as
// VISIONOS alone, 0 of 20 as VISIONOS with a visitor id got the way the 3DS app gets it (ytVisitor; measured two
// videos). Links are checked all the same (ytLinksWhole) and asked for again.
var ytClients = []string{"visionos", "", "visionos", "", "visionos", ""}

func ytClientArgs(client string) []string {
	if client == "" {
		return nil
	}
	a := "youtube:player_client=" + client
	if v := ytVisitor(); v != "" {
		a += ";visitor_data=" + v
	}
	return []string{"--extractor-args", a}
}

// ytHTTP: for YouTube. One of its video servers at a time can take no new connections for ~40 s (measured over IPv4
// and IPv6 alike, while the others answered in 20 ms): it looked like links that stop partway, and videos failed.
// Every link names a second server that has the same file: asked when the first doesn't take the connection, and
// asked first for a minute after that (the 3DS app does the same, source/netstream.cpp).
var ytHTTP = &http.Client{Transport: &ytTransport{base: &http.Transport{
	Proxy:               http.ProxyFromEnvironment,
	DialContext:         (&net.Dialer{Timeout: 2500 * time.Millisecond}).DialContext,
	TLSHandshakeTimeout: 4 * time.Second,
	MaxIdleConnsPerHost: 4,
	IdleConnTimeout:     time.Minute,
}, badAt: map[string]time.Time{}}}

type ytTransport struct {
	base  http.RoundTripper
	mu    sync.Mutex
	badAt map[string]time.Time // servers that didn't answer, and when
}

// ytSecond: the second server a video link names (mn=<first>,<second>, fvip: its number there), "" if none.
func ytSecond(u *url.URL) string {
	if !strings.HasSuffix(u.Hostname(), ".googlevideo.com") {
		return ""
	}
	q := u.Query()
	mn := strings.Split(q.Get("mn"), ",")
	n, err := strconv.Atoi(q.Get("fvip"))
	if len(mn) < 2 || err != nil || n < 1 || n > 99 || !ytServer.MatchString(mn[1]) {
		return ""
	}
	return fmt.Sprintf("rr%d---%s.googlevideo.com", n, mn[1])
}

var ytServer = regexp.MustCompile(`^sn-[a-z0-9-]+$`)

func (t *ytTransport) RoundTrip(req *http.Request) (*http.Response, error) {
	second := ytSecond(req.URL)
	if second == "" || second == req.URL.Host {
		return t.base.RoundTrip(req)
	}
	hosts := []string{req.URL.Host, second}
	t.mu.Lock()
	if time.Since(t.badAt[hosts[0]]) < time.Minute && time.Since(t.badAt[second]) >= time.Minute {
		hosts[0], hosts[1] = hosts[1], hosts[0]
	}
	t.mu.Unlock()
	var err error
	for _, h := range hosts {
		r := req.Clone(req.Context())
		r.URL.Host, r.Host = h, h
		var resp *http.Response
		t0 := time.Now()
		if resp, err = t.base.RoundTrip(r); err == nil {
			return resp, nil
		}
		gone := req.Context().Err() != nil
		if gone && time.Since(t0) < 2*time.Second {
			break // (the 3DS left: says nothing about the server)
		}
		t.mu.Lock()
		t.badAt[h] = time.Now() // (also when the caller gave up waiting for it: its next try starts with the other one)
		t.mu.Unlock()
		if gone {
			break
		}
		log.Printf("YouTube's server %s doesn't answer: asking its other one", strings.TrimSuffix(h, ".googlevideo.com"))
	}
	return nil, err
}

var ytVis struct {
	sync.Mutex
	id string
	at time.Time
}

// ytVisitor: a visitor id from YouTube (as source/youtube.cpp visitorData), kept for 6 hours; "" when it gave none.
func ytVisitor() string {
	ytVis.Lock()
	defer ytVis.Unlock()
	if ytVis.id != "" && time.Since(ytVis.at) < 6*time.Hour {
		return ytVis.id
	}
	ctx, cancel := context.WithTimeout(context.Background(), 6*time.Second)
	defer cancel()
	req, err := http.NewRequestWithContext(ctx, http.MethodGet, "https://www.youtube.com/sw.js_data", nil)
	if err != nil {
		return ""
	}
	req.Header.Set("Origin", "https://www.youtube.com")
	req.Header.Set("Referer", "https://www.youtube.com/")
	resp, err := ytHTTP.Do(req)
	if err != nil {
		return ""
	}
	defer resp.Body.Close()
	body, _ := io.ReadAll(io.LimitReader(resp.Body, 1<<20))
	var j any
	if json.Unmarshal([]byte(strings.TrimPrefix(string(body), ")]}'\n")), &j) != nil {
		return ""
	}
	for _, i := range []int{0, 2, 0, 0, 13} {
		l, ok := j.([]any)
		if !ok || i >= len(l) {
			return ""
		}
		j = l[i]
	}
	id, _ := j.(string)
	if strings.ContainsAny(id, ";, ") { // (would end yt-dlp's argument)
		return ""
	}
	ytVis.id, ytVis.at = id, time.Now()
	return id
}

func ytForgetVisitor() {
	ytVis.Lock()
	ytVis.id = ""
	ytVis.Unlock()
}

// ytLinksWhole: every link can be read in its middle too, not just its first MBs. Asked twice: the first
// connection to a YouTube server sometimes gets no answer at all.
func ytLinksWhole(parent context.Context, links []string) bool {
	for _, l := range links {
		u, err := url.Parse(l)
		if err != nil {
			continue
		}
		size, _ := strconv.ParseInt(u.Query().Get("clen"), 10, 64)
		if size < 128<<10 {
			continue
		}
		ok := false
		for try := 0; try < 2 && !ok; try++ {
			status, err := ytProbe(parent, l, size/2)
			if err == nil && status != http.StatusPartialContent {
				return false
			}
			ok = err == nil
		}
		if !ok {
			return false
		}
	}
	return true
}

// ytProbe: YouTube's answer for 1 KB of link at pos.
func ytProbe(parent context.Context, link string, pos int64) (int, error) {
	ctx, cancel := context.WithTimeout(parent, 5*time.Second)
	defer cancel()
	req, err := http.NewRequestWithContext(ctx, http.MethodGet, link, nil)
	if err != nil {
		return 0, err
	}
	req.Header.Set("Range", fmt.Sprintf("bytes=%d-%d", pos, pos+1023))
	req.Header.Set("Accept-Encoding", "identity")
	resp, err := ytHTTP.Do(req)
	if err != nil {
		return 0, err
	}
	resp.Body.Close()
	return resp.StatusCode, nil
}

func youtubeLinksAs(s *session, yt string, height int, client string) (int, []string, string) {
	ctx, cancel := context.WithTimeout(s.ctx, time.Minute)
	defer cancel()
	var errOut strings.Builder
	cmd := exec.CommandContext(ctx, ytdlpPath, append(ytClientArgs(client), "--compat-options", "no-certifi", "--no-playlist", "-q", "--no-warnings",
		"-O", "duration", "-O", "urls",
		"-f", youtubeFormat(height),
		"https://www.youtube.com/watch?v="+yt)...)
	cmd.Stderr = &limitedWriter{w: &errOut, left: 4096}
	out, err := cmd.Output()
	lines := strings.Fields(string(out))
	if err != nil || len(lines) < 2 {
		msg := strings.TrimSpace(errOut.String())
		log.Printf("[%s] yt-dlp %s: %v %s", s.id, yt, err, msg)
		if i := strings.Index(msg, "ERROR: "); i >= 0 {
			msg = msg[i+7:]
		}
		if msg == "" {
			msg = "no links"
		}
		return 0, nil, lastLine(msg)
	}
	secs, _ := strconv.ParseFloat(lines[0], 64)
	return int(secs), lines[1:], ""
}

// fetchLinks downloads a video from its links (picture, sound) into dir as name.mkv, through /relay: fast ranges, and
// YouTube's second server when the first doesn't answer. (yt-dlp stays with the first: 64 s for a 4-minute video.)
func fetchLinks(s *session, dir, name string, links []string) (string, string) {
	file := filepath.Join(dir, name+".mkv")
	if _, err := os.Stat(file); err == nil {
		return file, ""
	}
	if len(links) == 0 {
		return "", "no links"
	}
	ctx, cancel := context.WithTimeout(s.ctx, 2*time.Minute)
	defer cancel()
	args := []string{"-hide_banner", "-nostdin", "-v", "error", "-y"}
	for i := 0; i < len(links) && i < 2; i++ {
		args = append(args, "-i", relayURL(links[i]))
	}
	if len(links) > 1 {
		args = append(args, "-map", "0:v:0", "-map", "1:a:0")
	}
	var errOut strings.Builder
	cmd := exec.CommandContext(ctx, ffmpegPath, append(args, "-c", "copy", file+".part.mkv")...)
	cmd.Stderr = &limitedWriter{w: &errOut, left: 4096}
	t0 := time.Now()
	err := cmd.Run()
	if err == nil && strings.TrimSpace(errOut.String()) != "" {
		err = errors.New("incomplete") // (FFmpeg ends well enough when a read breaks off)
	}
	if err == nil {
		err = os.Rename(file+".part.mkv", file)
	}
	if err != nil {
		os.Remove(file + ".part.mkv")
		log.Printf("[%s] YouTube %s: not through the relay (%v %s)", s.id, name, err, strings.Join(strings.Fields(errOut.String()), " "))
		return "", "the download broke off"
	}
	log.Printf("[%s] YouTube %s downloaded in %v", s.id, name, time.Since(t0).Round(100*time.Millisecond))
	return file, ""
}

// fetchTrailer downloads YouTube video yt (up to height) into dir as name.mkv; returns the file, or why it failed.
func fetchTrailer(s *session, dir, yt, name string, height int) (string, string) {
	why := ""
	for _, client := range ytClients {
		file, err := fetchTrailerAs(s, dir, yt, name, height, client)
		if err == "" || s.ctx.Err() != nil {
			return file, err
		}
		why = err
		ytForgetVisitor()
		if client == "" && !strings.Contains(err, "403") {
			break
		}
	}
	return "", why
}

func fetchTrailerAs(s *session, dir, yt, name string, height int, client string) (string, string) {
	file := filepath.Join(dir, name+".mkv")
	if _, err := os.Stat(file); err == nil {
		return file, ""
	}
	ctx, cancel := context.WithTimeout(s.ctx, 5*time.Minute) // (the 3DS waits 6 minutes for a video to get ready)
	defer cancel()
	var errOut strings.Builder
	cmd := exec.CommandContext(ctx, ytdlpPath, append(ytClientArgs(client), "--compat-options", "no-certifi", "--no-playlist", "-q", "--no-warnings",
		"--no-part", "--ffmpeg-location", filepath.Dir(ffmpegPath),
		"-f", youtubeFormat(height),
		"--merge-output-format", "mkv", "-o", file,
		"https://www.youtube.com/watch?v="+yt)...)
	cmd.Stderr = &limitedWriter{w: &errOut, left: 4096}
	t0 := time.Now()
	err := cmd.Run()
	if _, serr := os.Stat(file); err != nil || serr != nil {
		os.Remove(file)
		msg := strings.TrimSpace(errOut.String())
		log.Printf("[%s] yt-dlp %s: %v %s", s.id, yt, err, msg)
		if i := strings.Index(msg, "ERROR: "); i >= 0 {
			msg = msg[i+7:]
		}
		return "", lastLine(msg)
	}
	log.Printf("[%s] trailer %s downloaded in %v", s.id, yt, time.Since(t0).Round(100*time.Millisecond))
	return file, ""
}

// detectBars finds black bars baked into a (downloaded) video, so the 3DS can fill its screen with the picture
// itself: FFmpeg's cropdetect over a stretch of it; the box holding every frame's picture (dark scenes alone
// would cut too much). Returns "crop=w:h:x:y", or "" when there are no bars worth cutting.
func detectBars(s *session, file string) string {
	ctx, cancel := context.WithTimeout(s.ctx, 20*time.Second)
	defer cancel()
	var out strings.Builder
	cmd := exec.CommandContext(ctx, ffmpegPath, "-hide_banner", "-nostdin", "-ss", "8", "-i", file, "-t", "40",
		"-map", "0:v:0", "-vf", "fps=2,cropdetect=limit=24:round=2:reset=1", "-an", "-sn", "-f", "null", "-")
	cmd.Stderr = &out
	cmd.Run()
	x0, y0, x1, y1 := 1<<30, 1<<30, -1, -1
	for _, line := range strings.Split(out.String(), "\n") {
		i := strings.Index(line, "crop=")
		if i < 0 {
			continue
		}
		var w, h, x, y int
		if n, _ := fmt.Sscanf(line[i:], "crop=%d:%d:%d:%d", &w, &h, &x, &y); n != 4 || w <= 0 || h <= 0 {
			continue // an all-black frame
		}
		x0, y0 = min(x0, x), min(y0, y)
		x1, y1 = max(x1, x+w), max(y1, y+h)
	}
	if x1 < 0 {
		return ""
	}
	W, H := probeSize(file) // the whole frame
	if W <= 0 || H <= 0 {
		return ""
	}
	w, h := (x1-x0)&^1, (y1-y0)&^1
	if w*100 >= W*97 && h*100 >= H*97 { // no bars (or hardly any)
		return ""
	}
	if w < W/3 || h < H/3 { // something odd: leave it
		return ""
	}
	// real bars sit evenly on both sides (a dark corner or scene doesn't): else leave it
	if d := x0 - (W - x0 - w); d > W/50 || -d > W/50 {
		return ""
	}
	if d := y0 - (H - y0 - h); d > H/50 || -d > H/50 {
		return ""
	}
	log.Printf("[%s] black bars: picture %dx%d of %dx%d", s.id, w, h, W, H)
	return fmt.Sprintf("crop=%d:%d:%d:%d", w, h, x0, y0)
}

// probeSize: a video file's picture size.
func probeSize(file string) (int, int) {
	out, err := exec.Command(ffprobePath, "-v", "error", "-select_streams", "v:0", "-show_entries", "stream=width,height",
		"-of", "csv=p=0", file).Output()
	if err != nil {
		return 0, 0
	}
	var w, h int
	fmt.Sscanf(strings.TrimSpace(string(out)), "%d,%d", &w, &h)
	return w, h
}
