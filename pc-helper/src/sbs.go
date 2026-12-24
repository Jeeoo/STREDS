// 2D to 3D: a 2D video streamed as side-by-side 3D (800x240, left eye first) for the 3DS's
// stereo screen. Each picture's depth is estimated as it plays by a depth model on the PC's
// graphics card (package depth3d, from Clownsec Big Top: ONNX Runtime + its depth models,
// downloaded on request).
//
// Depth models (Big Top's): MiDaS v2.1 small (lightest, "0") and Distill-Any-Depth small at input
// widths 322, 392 and 448 (bigger = finer depth, slower). "auto" uses the one the speed test picked.
//
//	GET /setup3d               -> downloads the runtime + the chosen model (progress in /hello's "sbs3d")
//	GET /depth3d?model=auto|0|322|392|448 -> picks the model (downloads it if needed)
//	GET /depth3d?test=1        -> downloads every model, times each, picks the best one this PC keeps up with
//	GET /stream?...&sbs=1      -> the same stream in 3D, when /hello says "sbs": true
package main

import (
	"bufio"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log"
	"net/http"
	"net/url"
	"os"
	"os/exec"
	"path/filepath"
	"sort"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"time"

	"streds-helper/depth3d"
)

var depthTiers = []int{448, 392, 322, 0} // best first; 0 = MiDaS

// choice3d: what the user picked and what the test found (saved in depth3d/choice.json)
type choice3d struct {
	Auto  bool            `json:"auto"`  // use the test's pick
	Model int             `json:"model"` // the model picked by hand
	Best  int             `json:"best"`  // the test's pick (-1 = no test yet)
	Fps   map[int]float64 `json:"fps"`   // the test's results
}

var (
	engine3d  *depth3d.Engine
	setup3d   sync.Mutex // one download / test at a time
	choiceMu  sync.Mutex
	choice    = choice3d{Auto: true, Model: 392, Best: -1}
	testing3d string // what the test is doing ("" = not running)
	dir3d     string
)

func modelName(t int) string {
	if t == 0 {
		return "MiDaS"
	}
	return "Distill " + strconv.Itoa(t)
}

// wanted: the model to use now
func wanted() int {
	choiceMu.Lock()
	defer choiceMu.Unlock()
	if choice.Auto {
		if choice.Best >= 0 {
			return choice.Best
		}
		return 392
	}
	return choice.Model
}

func saveChoice() {
	choiceMu.Lock()
	b, _ := json.MarshalIndent(choice, "", "  ")
	choiceMu.Unlock()
	os.MkdirAll(filepath.Join(dir3d, "depth3d"), 0o755)
	os.WriteFile(filepath.Join(dir3d, "depth3d", "choice.json"), b, 0o644)
}

func installed(t int) bool {
	st := engine3d.Pk.Status()
	if !st.Installed {
		return false
	}
	if t == 0 {
		return st.MiDaS
	}
	return hasTier(st.Models, t)
}

// apply: use the wanted model when it is here
func apply() {
	t := wanted()
	if installed(t) {
		engine3d.SetTier(t)
		engine3d.Preload()
	} else {
		engine3d.SetTier(-1)
	}
}

func init3d(dir string) {
	dir3d = dir
	engine3d = depth3d.NewEngine(depth3d.NewPackages(dir))
	if b, err := os.ReadFile(filepath.Join(dir, "depth3d", "choice.json")); err == nil {
		json.Unmarshal(b, &choice)
	}
	apply()
	if engine3d.Ready() {
		log.Printf("2D to 3D: ready, %s", modelName(wanted()))
	}
}

func hasTier(s []int, v int) bool {
	for _, x := range s {
		if x == v {
			return true
		}
	}
	return false
}

// install: downloads the runtime and the given models (blocking)
func install(tiers []int) error {
	var distill []int
	midas := false
	for _, t := range tiers {
		if t == 0 {
			midas = true
		} else {
			distill = append(distill, t)
		}
	}
	return engine3d.Pk.Install(distill, midas)
}

// status3d: for /hello
func status3d() map[string]any {
	st := engine3d.Pk.Status()
	m := map[string]any{"supported": st.Supported, "ready": engine3d.Ready(), "state": st.State, "error": st.Error}
	if st.Total > 0 {
		m["progress"] = float64(st.Done) / float64(st.Total)
	}
	if d := engine3d.Device(); d != "" {
		m["device"] = d
	}
	choiceMu.Lock()
	m["auto"] = choice.Auto
	m["model"] = choice.Model
	m["best"] = choice.Best
	var res []string
	for _, t := range depthTiers {
		if f, ok := choice.Fps[t]; ok {
			res = append(res, fmt.Sprintf("%s %.0f fps", modelName(t), f))
		}
	}
	m["results"] = strings.Join(res, ", ")
	m["testing"] = testing3d
	choiceMu.Unlock()
	m["using"] = wanted()
	var have []int
	for _, t := range depthTiers {
		if installed(t) {
			have = append(have, t)
		}
	}
	m["installed"] = have
	return m
}

// background: runs f as the one download / test (false: one is running already)
func background(f func()) bool {
	if !setup3d.TryLock() {
		return false
	}
	go func() {
		defer setup3d.Unlock()
		f()
	}()
	return true
}

func handleSetup3d(w http.ResponseWriter, r *http.Request) {
	t := wanted()
	if !installed(t) && !allowed3D() {
		log.Printf("2D to 3D: the 3DS asked for it, but its download isn't allowed on this PC: type T here to allow it")
		writeJSON(w, map[string]any{"ok": false, "error": "not allowed on the PC: type T in the helper's window"})
		return
	}
	if !installed(t) {
		background(func() {
			log.Printf("2D to 3D: downloading ONNX Runtime and %s...", modelName(t))
			if err := install([]int{t}); err != nil {
				log.Printf("2D to 3D: download failed: %v", err)
				return
			}
			apply()
			log.Printf("2D to 3D: installed")
		})
	}
	writeJSON(w, map[string]any{"ok": true})
}

func handleDepth3d(w http.ResponseWriter, r *http.Request) {
	q := r.URL.Query()
	if m := q.Get("model"); m != "" {
		choiceMu.Lock()
		if m == "auto" {
			choice.Auto = true
		} else if t, err := strconv.Atoi(m); err == nil && (t == 0 || t == 322 || t == 392 || t == 448) {
			choice.Auto = false
			choice.Model = t
		}
		choiceMu.Unlock()
		saveChoice()
		t := wanted()
		log.Printf("2D to 3D: model %s (%s)", modelName(t), map[bool]string{true: "auto", false: "picked"}[choice.Auto])
		if installed(t) {
			apply()
		} else {
			background(func() {
				log.Printf("2D to 3D: downloading %s...", modelName(t))
				if err := install([]int{t}); err != nil {
					log.Printf("2D to 3D: download failed: %v", err)
					return
				}
				apply()
			})
		}
	}
	if q.Get("test") == "1" {
		background(runTest)
	}
	writeJSON(w, status3d())
}

// runTest: every model, timed on this PC; the best one that keeps up (depth3d.NeedFps) is picked.
func runTest() {
	setTesting := func(s string) {
		choiceMu.Lock()
		testing3d = s
		choiceMu.Unlock()
	}
	defer setTesting("")
	setTesting("downloading the models")
	log.Printf("2D to 3D test: downloading every model...")
	if err := install(depthTiers); err != nil {
		log.Printf("2D to 3D test: download failed: %v", err)
		return
	}
	res := map[int]float64{}
	for _, t := range depthTiers {
		setTesting("timing " + modelName(t))
		fps, dev, err := engine3d.Bench(t, 60)
		if err != nil {
			log.Printf("2D to 3D test: %s: %v", modelName(t), err)
			continue
		}
		res[t] = fps
		log.Printf("2D to 3D test: %s %.0f fps on %s", modelName(t), fps, dev)
	}
	best := 0
	ts := append([]int(nil), depthTiers...)
	sort.Sort(sort.Reverse(sort.IntSlice(ts)))
	for _, t := range ts {
		if res[t] >= depth3d.NeedFps {
			best = t
			break
		}
	}
	choiceMu.Lock()
	choice.Fps = res
	choice.Best = best
	choiceMu.Unlock()
	saveChoice()
	log.Printf("2D to 3D test: best for this PC: %s", modelName(best))
	apply()
}

// fitPicture: the picture's size inside one eye (400x240), keeping its shape; even sides.
func fitPicture(w, h int, sar string) (int, int) {
	if w <= 0 || h <= 0 {
		return 400, 224
	}
	dw := float64(w)
	if a, b, ok := strings.Cut(sar, ":"); ok {
		n, _ := strconv.ParseFloat(a, 64)
		d, _ := strconv.ParseFloat(b, 64)
		if n > 0 && d > 0 {
			dw = dw * n / d
		}
	}
	return depth3d.Fit(int(dw+0.5), h)
}

// audioArgs: AAC, or for an Old 3DS MP3, which its FFmpeg decodes in fixed point (AAC is floating point: ~25% of
// its CPU).
func audioArgs(lite bool) []string {
	if lite {
		return []string{"-af", oldAudioFilter, "-c:a", "libmp3lame", "-ac", "2", "-ar", "32000", "-b:a", "112k"}
	}
	// The same normaliser as the Old 3DS's.
	return []string{"-af", oldAudioFilter, "-c:a", "aac", "-ac", "2", "-ar", "48000", "-b:a", "96k"}
}

// frameRate: the stream's rate as "num/den", at most 30 (50/60 fps are halved).
func frameRate(r string) string {
	n, d := 24000.0, 1001.0
	if a, b, ok := strings.Cut(r, "/"); ok {
		x, _ := strconv.ParseFloat(a, 64)
		y, _ := strconv.ParseFloat(b, 64)
		if x > 0 && y > 0 {
			n, d = x, y
		}
	}
	for n/d > 30.5 {
		d *= 2
	}
	return strconv.FormatFloat(n, 'f', -1, 64) + "/" + strconv.FormatFloat(d, 'f', -1, 64)
}

// pipeline3D: the commands of a 3D conversion: a decoder (pictures out), the depth converter, an encoder (the
// converter's side-by-side pictures in, plus the source's sound and subtitles).
type pipeline3D struct {
	dec, enc       []string
	encProg, ctype string
	old            string
	kbps           int
	conv           *depth3d.Converter
	pw, ph         int
	rate           string
}

// build3D: the 3D conversion of a session's source from ts seconds into out ("pipe:1" to stream it as it's made,
// or a file path for offline downloads; MobiClip always writes to its standard output).
func build3D(q url.Values, s *session, input, audioIn, ts, audioMap string, subs []track, out string) (*pipeline3D, error) {
	p := &pipeline3D{}
	mu.Lock()
	// Each eye is the whole 400x240, the picture stretched into it; the stream says the picture's real shape
	// (-aspect), so the 3DS's picture modes (Fit / Fill / Stretch / Original) and ambient light work as in 2D.
	p.pw, p.ph = 400, 240
	dar := 16.0 / 9
	if fw, fh := fitPicture(s.width, s.height, s.sar); s.width > 0 && s.height > 0 {
		dar = float64(fw) / float64(fh)
	}
	p.old = oldFormat(q)
	p.rate = frameRate(s.rate)
	rate := p.rate
	// Trailers (the title page's background) fill each eye: black bars baked into the video cut off (s.crop), then
 // scaled to cover 400x240 and the overflow trimmed from the middle (no stretch, no bars).
	fill := strings.HasPrefix(s.src, "ytdl:") && !strings.Contains(s.src, "@")
	crop := s.crop
	vcodec := s.vcodec
	mu.Unlock()
	picture := "scale=400:240:flags=lanczos+accurate_rnd+full_chroma_int,setsar=1"
	if p.old == "mobiclip" && !fill { // moflex has no aspect field: each eye fitted with bars instead of stretched
		picture = moflexEye + ",format=rgb24"
	}
	if fill {
		dar = 400.0 / 240
		picture = crop + "scale=400:240:force_original_aspect_ratio=increase:flags=lanczos+accurate_rnd+full_chroma_int," +
			"crop=400:240,setsar=1"
	}
	conv, err := engine3d.Converter(p.pw, p.ph, 800, 240)
	if err != nil {
		return nil, err
	}
	p.conv = conv
	in := httpInputArgs(input)
	in = append(in, reconnectArgs(input)...)
	dec := []string{"-hide_banner", "-loglevel", "error", "-nostdin"}
	dec = append(dec, in...)
	dec = append(dec, hwDecodeArgs(vcodec)...)
	dec = append(dec, "-ss", ts, "-i", input, "-map", "0:v:0", "-an", "-sn", "-dn",
		"-vf", "fps="+rate+","+picture,
		"-f", "rawvideo", "-pix_fmt", "rgb24", "pipe:1")
	enc := []string{"-hide_banner", "-loglevel", "error", "-nostdin",
		"-f", "rawvideo", "-pix_fmt", "rgb24", "-s", "800x240", "-r", rate, "-i", "pipe:0"}
	enc = append(enc, in...)
	enc = append(enc, "-ss", ts, "-i", input)
	if audioIn != "" { // the sound is a link of its own (YouTube)
		enc = append(enc, httpInputArgs(audioIn)...)
		enc = append(enc, reconnectArgs(audioIn)...) // (it had none: the 3D stream lost its sound every few minutes)
		enc = append(enc, "-ss", ts, "-i", audioIn, "-map", "0:v:0", "-map", "2:a:0")
	} else {
		enc = append(enc, "-map", "0:v:0", "-map", "1"+strings.TrimPrefix(audioMap, "0"))
	}
	for _, st := range subs {
		enc = append(enc, "-map", "1:"+strconv.Itoa(st.Index))
	}
	// ~1.1 Mbit/s with the sound: a weak 3DS Wi-Fi carries 1-2.5, and playback needs room to get ahead
	p.kbps = askedKbps(q)
	video := h264Video(orKbps(p.kbps, 1000, true), "3.1", "veryfast")
	if p.old == "mpeg2" { // Old 3DS: 800x240 MPEG-2 (as Topos plays on an Old 3DS)
		video = mpeg2Video(orKbps(p.kbps, 1600, true))
	}
	enc = append(enc, "-dn", "-aspect", strconv.FormatFloat(2*dar, 'f', 4, 64), // two eyes side by side
		"-vf", "format=yuv420p",
		"-sws_flags", "lanczos+accurate_rnd+full_chroma_int+full_chroma_inp")
	enc = append(enc, video...)
	enc = append(enc, audioArgs(p.old != "")...)
	enc = append(enc,
		"-c:s", "srt",
		"-max_interleave_delta", "500000",
		"-output_ts_offset", ts,
		"-f", "matroska", out)
	p.encProg, p.ctype = ffmpegPath, "video/x-matroska"
	if p.old == "mobiclip" {
		// MobiClip: the eyes as frames of their own, left then right at twice the rate (the moflex 3D layout);
		// the same inputs as above (the converter's pictures, the source's sound), no subtitle tracks
		p.encProg, p.ctype = moflexEncoder(), "video/x-moflex"
		enc = []string{"-hide_banner", "-loglevel", "error", "-nostdin",
			"-f", "rawvideo", "-pix_fmt", "rgb24", "-s", "800x240", "-r", rate, "-i", "pipe:0"}
		enc = append(enc, in...)
		enc = append(enc, "-ss", ts, "-i", relayURL(input)) // (it has no https: relayURL)
		amap := "1" + strings.TrimPrefix(audioMap, "0")
		if audioIn != "" {
			enc = append(enc, httpInputArgs(audioIn)...)
			enc = append(enc, reconnectArgs(relayURL(audioIn))...)
			enc = append(enc, "-ss", ts, "-i", relayURL(audioIn))
			amap = "2:a:0"
		}
		n, d := 24000, 1001
		fmt.Sscanf(rate, "%d/%d", &n, &d)
		tb := fmt.Sprintf("settb=expr=1/(2*(%s))", rate)
		enc = append(enc, "-filter_complex",
			fmt.Sprintf("[0:v]split=2[l0][r0];[l0]crop=400:240:0:0,format=yuv420p,%s,setpts=2*N[l];"+
				"[r0]crop=400:240:400:0,format=yuv420p,%s,setpts=2*N+1[r];[l][r]interleave=nb_inputs=2[v]", tb, tb),
			"-map", "[v]", "-map", amap, "-r", fmt.Sprintf("%d/%d", 2*n, d),
			"-mo_layout", "0", "-mo_interleave_input_double_rate", "1")
		enc = append(enc, moflexVideoAudio()...)
	}
	p.dec, p.enc = dec, enc
	return p, nil
}

type countWriter struct {
	w io.Writer
	n int64
}

func (c *countWriter) Write(b []byte) (int, error) {
	n, err := c.w.Write(b)
	c.n += int64(n)
	return n, err
}

// run3D runs a 3D conversion: decoder -> depth -> encoder. out: where the encoder's standard output goes (nil when
// it writes a file itself). progress: called with the seconds encoded so far (FFmpeg's -progress, already in its
// arguments) or nil. Returns the bytes written to out and what went wrong ("" if nothing).
func run3D(ctx context.Context, p *pipeline3D, id string, out io.Writer, progress func(float64)) (int64, string) {
	dcmd := exec.CommandContext(ctx, ffmpegPath, p.dec...)
	ecmd := exec.CommandContext(ctx, p.encProg, p.enc...)
	if p.old == "mobiclip" {
		ecmd.Env = moflexEnv(true, p.kbps)
	}
	dout, err := dcmd.StdoutPipe()
	if err != nil {
		return 0, err.Error()
	}
	ein, err := ecmd.StdinPipe()
	if err != nil {
		return 0, err.Error()
	}
	cw := &countWriter{w: io.Discard}
	if out != nil {
		cw.w = out
		ecmd.Stdout = cw
	}
	var derr, eerr strings.Builder
	dcmd.Stderr = &limitedWriter{w: &derr, left: 4096}
	var scanDone chan struct{}
	if progress != nil {
		epipe, err := ecmd.StderrPipe()
		if err != nil {
			return 0, err.Error()
		}
		scanDone = make(chan struct{})
		go func() {
			defer close(scanDone)
			sc := bufio.NewScanner(epipe)
			for sc.Scan() {
				line := sc.Text()
				if v, ok := strings.CutPrefix(line, "out_time_us="); ok {
					if us, err := strconv.ParseFloat(v, 64); err == nil && us > 0 {
						progress(us / 1e6)
					}
				} else if !strings.Contains(line, "=") && strings.TrimSpace(line) != "" && eerr.Len() < 4096 {
					eerr.WriteString(line + " ")
				}
			}
		}()
	} else {
		ecmd.Stderr = &limitedWriter{w: &eerr, left: 4096}
	}
	if err := dcmd.Start(); err != nil {
		return 0, err.Error()
	}
	if err := ecmd.Start(); err != nil {
		dcmd.Process.Kill()
		dcmd.Wait()
		return 0, err.Error()
	}

	convErr := make(chan error, 1)
	go func() {
		defer ein.Close()
		img := make([]byte, p.pw*p.ph*3)
		sbs := make([]byte, 800*240*3) // the bars stay black
		frames := 0
		var tRead, tConv, tWrite time.Duration // where the time goes (logged for the first 600 pictures)
		mark := time.Now()
		for {
			t0 := time.Now()
			if _, err := io.ReadFull(dout, img); err != nil {
				if errors.Is(err, io.EOF) || errors.Is(err, io.ErrUnexpectedEOF) {
					err = nil
				}
				convErr <- err
				return
			}
			t1 := time.Now()
			if err := p.conv.Frame(img, sbs); err != nil {
				convErr <- err
				return
			}
			t2 := time.Now()
			if _, err := ein.Write(sbs); err != nil {
				convErr <- nil // the encoder stopped (the 3DS went away)
				return
			}
			t3 := time.Now()
			tRead, tConv, tWrite = tRead+t1.Sub(t0), tConv+t2.Sub(t1), tWrite+t3.Sub(t2)
			frames++
			if frames%120 == 0 && frames <= 600 {
				el := time.Since(mark)
				log.Printf("[%s] 3D: %d frames in %v (%.0f fps): decoder %v, depth %v, encoder %v", id, 120,
					el.Round(time.Millisecond), 120/el.Seconds(), tRead.Round(time.Millisecond), tConv.Round(time.Millisecond),
					tWrite.Round(time.Millisecond))
				tRead, tConv, tWrite, mark = 0, 0, 0, time.Now()
			}
		}
	}()

	if scanDone != nil {
		<-scanDone
	}
	werr := ecmd.Wait()
	dcmd.Process.Kill()
	dcmd.Wait()
	cerr := <-convErr
	switch {
	case ctx.Err() != nil:
		return cw.n, ""
	case cerr != nil:
		return cw.n, "2D to 3D failed: " + cerr.Error()
	case derr.Len()+eerr.Len() > 0:
		return cw.n, "FFmpeg: " + strings.TrimSpace(derr.String()+" "+eerr.String())
	case werr != nil:
		return cw.n, werr.Error()
	}
	return cw.n, ""
}

// stream3D: like handleStream's FFmpeg, with the depth converter between a decoder and the encoder.
func stream3D(w http.ResponseWriter, r *http.Request, s *session, input, audioIn, ts, audioMap string, subs []track) {
	p, err := build3D(r.URL.Query(), s, input, audioIn, ts, audioMap, subs, "pipe:1")
	if err != nil {
		http.Error(w, err.Error(), http.StatusInternalServerError)
		return
	}
	log.Printf("[%s] streaming in 3D from %s (%dx%d per eye, %s fps, depth on %s%s)", s.id, clock(mustFloat(ts)), p.pw, p.ph,
		p.rate, engine3d.Device(), map[string]string{"": "", "mpeg2": ", Old 3DS: MPEG-2", "mobiclip": ", Old 3DS: MobiClip"}[p.old])
	// The answer starts with the first converted bytes: if nothing comes in 75 s (a decoder that never gives a
	// picture) or the conversion fails first, the 3DS gets the error instead of waiting on an empty answer.
	ctx, cancel := context.WithCancel(r.Context())
	defer cancel()
	fw := &firstWriter{w: w, ctype: p.ctype}
	stall := time.AfterFunc(75*time.Second, func() {
		if fw.started() == 0 {
			fw.timedOut.Store(true)
			cancel()
		}
	})
	n, problem := run3D(ctx, p, s.id, fw, nil)
	stall.Stop()
	if fw.started() == 0 && r.Context().Err() == nil {
		msg := problem
		if fw.timedOut.Load() {
			msg = "the 3D conversion made nothing in 75 s"
		} else if msg == "" {
			msg = "the 3D conversion stopped before making anything"
		}
		if len(msg) > 300 {
			msg = msg[len(msg)-300:]
		}
		log.Printf("[%s] %s", s.id, msg)
		http.Error(w, "PC helper: "+msg, http.StatusBadGateway)
		return
	}
	switch {
	case r.Context().Err() != nil:
		log.Printf("[%s] 3DS stopped (%d MB sent)", s.id, n>>20)
	case problem != "":
		log.Printf("[%s] %s", s.id, problem)
	default:
		log.Printf("[%s] finished (%d MB sent)", s.id, n>>20)
	}
}

// firstWriter: an answer whose headers go out with its first bytes (until then an error answer can still be sent).
type firstWriter struct {
	w        http.ResponseWriter
	ctype    string
	n        atomic.Int64
	timedOut atomic.Bool
}

func (f *firstWriter) started() int64 { return f.n.Load() }

func (f *firstWriter) Write(b []byte) (int, error) {
	if f.n.Load() == 0 && len(b) > 0 {
		f.w.Header().Set("Content-Type", f.ctype)
		f.w.Header().Set("Cache-Control", "no-store")
	}
	k, err := f.w.Write(b)
	f.n.Add(int64(k))
	return k, err
}

func mustFloat(s string) float64 {
	f, _ := strconv.ParseFloat(s, 64)
	return f
}
