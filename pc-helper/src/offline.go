package main

// Offline downloads: the whole video converted for the 3DS into a file on this PC, which the 3DS then downloads
// (with resume: Range requests) and keeps on its SD card to play without a network.
//
//	GET /offline/start?id=&a=&old=&kbps=[&sbs=1] -> {"key":"..."}  starts (or finds) the conversion of session id
//	                                         (sbs=1: converted to 3D, as /stream?sbs=1; /hello says "offline3d")
//	GET /offline/status?key=             -> {"state":"converting|ready|error","done":s,"duration":s,"size":bytes,"error":"..."}
//	GET /offline/file?key=               -> the converted file (when ready; Range requests work)
//	GET /offline/delete?key=             -> stops the conversion and deletes the PC's copy (the 3DS has it)

import (
	"bufio"
	"context"
	"io"
	"log"
	"net/http"
	"net/url"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"time"
)

type offlineJob struct {
	key      string
	path     string
	state    string // converting, ready, error
	errText  string
	done     float64 // seconds converted
	duration float64
	cancel   context.CancelFunc
	lastAsk  time.Time
}

var (
	offMu   sync.Mutex
	offJobs = map[string]*offlineJob{}
)

func offlineDir() string {
	d := filepath.Join(os.TempDir(), appName+"Helper-offline")
	os.MkdirAll(d, 0o755)
	return d
}

func handleOfflineStart(w http.ResponseWriter, r *http.Request) {
	q := r.URL.Query()
	id := q.Get("id")
	mu.Lock()
	s := sessions[id]
	var input, audioIn, crop, srcRate, vcodec string
	var audio, subs []track
	var duration float64
	if s != nil && s.state == "ready" {
		input, audioIn, crop, srcRate, vcodec = s.input, s.audioIn, s.crop, s.rate, s.vcodec
		audio, subs, duration = s.audio, s.subs, s.duration
		s.lastUsed = time.Now()
	}
	mu.Unlock()
	if input == "" {
		http.Error(w, "not ready", http.StatusConflict)
		return
	}
	audioMap := "0:a:0?"
	if a, err := strconv.Atoi(q.Get("a")); err == nil && a >= 0 && a < len(audio) {
		audioMap = "0:" + strconv.Itoa(audio[a].Index)
	}
	want3D := q.Get("sbs") == "1"
	if want3D && !engine3d.Ready() {
		http.Error(w, "2D to 3D isn't set up on this PC", http.StatusConflict)
		return
	}
	key := id + "-" + q.Get("a") + "-" + oldFormat(q) + "-" + q.Get("kbps")
	if want3D {
		key += "-3d"
	}
	key = strings.Map(func(c rune) rune {
		if c >= 'a' && c <= 'z' || c >= 'A' && c <= 'Z' || c >= '0' && c <= '9' || c == '-' {
			return c
		}
		return '_'
	}, key)

	offMu.Lock()
	if j := offJobs[key]; j != nil && j.state != "error" {
		j.lastAsk = time.Now()
		offMu.Unlock()
		writeJSON(w, map[string]any{"key": key})
		return
	}
	offMu.Unlock()

	ext := ".mkv"
	if oldFormat(q) == "mobiclip" {
		ext = ".moflex"
	}
	path := filepath.Join(offlineDir(), key+ext)
	os.Remove(path)
	if want3D {
		startOffline3D(w, q, id, key, path, audioIn, input, audioMap, subs, duration)
		return
	}
	prog, args, _, dec, old, kbps := convertCommand(q, input, audioIn, crop, srcRate, vcodec, "0", audioMap, subs, path)
	toFile := prog == ffmpegPath
	if toFile { // a real file: FFmpeg can go back and write the index (seeking on the 3DS), and reports progress
		args = append([]string{"-y", "-progress", "pipe:2", "-stats_period", "1"}, args...)
	}
	ctx, cancel := context.WithCancel(context.Background())
	j := &offlineJob{key: key, path: path, state: "converting", duration: duration, cancel: cancel, lastAsk: time.Now()}
	offMu.Lock()
	offJobs[key] = j
	offMu.Unlock()

	go func() {
		defer cancel()
		fail := func(e string) {
			offMu.Lock()
			j.state, j.errText = "error", e
			offMu.Unlock()
			log.Printf("[%s] offline conversion failed: %s", id, e)
		}
		cmd := exec.CommandContext(ctx, prog, args...)
		if old == "mobiclip" {
			cmd.Env = moflexEnv(false, kbps)
		}
		var dcmd *exec.Cmd
		if dec != nil {
			dcmd = exec.CommandContext(ctx, ffmpegPath, dec...)
			dout, err := dcmd.StdoutPipe()
			if err != nil {
				fail(err.Error())
				return
			}
			cmd.Stdin = dout
			if err := dcmd.Start(); err != nil {
				fail(err.Error())
				return
			}
			defer dcmd.Wait()
		}
		var outFile *os.File
		if !toFile { // MobiClip: its standard output into the file
			f, err := os.Create(path)
			if err != nil {
				fail(err.Error())
				return
			}
			outFile = f
			cmd.Stdout = f
		}
		stderr, err := cmd.StderrPipe()
		if err != nil {
			fail(err.Error())
			return
		}
		log.Printf("[%s] converting for offline into %s", id, path)
		if err := cmd.Start(); err != nil {
			fail(err.Error())
			return
		}
		var lastErr string
		sc := bufio.NewScanner(stderr)
		touched := time.Now()
		for sc.Scan() {
			line := sc.Text()
			if v, ok := strings.CutPrefix(line, "out_time_us="); ok {
				if us, err := strconv.ParseFloat(v, 64); err == nil && us > 0 {
					offMu.Lock()
					j.done = us / 1e6
					offMu.Unlock()
				}
			} else if !strings.Contains(line, "=") && strings.TrimSpace(line) != "" {
				lastErr = line
			}
			if time.Since(touched) > 30*time.Second { // keep the session (and its torrent) from being dropped
				touched = time.Now()
				mu.Lock()
				if s := sessions[id]; s != nil {
					s.lastUsed = time.Now()
				}
				mu.Unlock()
			}
		}
		werr := cmd.Wait()
		if outFile != nil {
			outFile.Close()
		}
		if ctx.Err() != nil {
			return // deleted
		}
		if werr != nil {
			if lastErr == "" {
				lastErr = werr.Error()
			}
			fail(lastErr)
			return
		}
		st, err := os.Stat(path)
		if err != nil || st.Size() == 0 {
			fail("the conversion made no file")
			return
		}
		offMu.Lock()
		j.state = "ready"
		if j.duration > 0 {
			j.done = j.duration
		}
		offMu.Unlock()
		log.Printf("[%s] offline file ready (%d MB)", id, st.Size()>>20)
	}()
	writeJSON(w, map[string]any{"key": key})
}

// startOffline3D: the whole video converted to 3D (two eyes side by side; MobiClip: the eyes as frames of their own)
// into path, as stream3D streams it, with the depth converter running on the graphics card.
func startOffline3D(w http.ResponseWriter, q url.Values, id, key, path, audioIn, input, audioMap string, subs []track,
	duration float64) {
	mu.Lock()
	s := sessions[id]
	mu.Unlock()
	if s == nil {
		http.Error(w, "not ready", http.StatusConflict)
		return
	}
	out := path
	toFile := oldFormat(q) != "mobiclip" // (MobiClip writes to its standard output)
	if !toFile {
		out = "pipe:1"
	}
	p, err := build3D(q, s, input, audioIn, "0", audioMap, subs, out)
	if err != nil {
		http.Error(w, err.Error(), http.StatusInternalServerError)
		return
	}
	if toFile { // a real file: FFmpeg writes the index at the end (seeking on the 3DS) and reports progress
		p.enc = append([]string{"-y", "-progress", "pipe:2", "-stats_period", "1"}, p.enc...)
	}
	ctx, cancel := context.WithCancel(context.Background())
	j := &offlineJob{key: key, path: path, state: "converting", duration: duration, cancel: cancel, lastAsk: time.Now()}
	offMu.Lock()
	offJobs[key] = j
	offMu.Unlock()
	go func() {
		defer cancel()
		fail := func(e string) {
			offMu.Lock()
			j.state, j.errText = "error", e
			offMu.Unlock()
			log.Printf("[%s] offline 3D conversion failed: %s", id, e)
		}
		var outFile *os.File
		if !toFile {
			f, err := os.Create(path)
			if err != nil {
				fail(err.Error())
				return
			}
			outFile = f
		}
		// keep the session (and its torrent) from being dropped while it converts
		stopTouch := make(chan struct{})
		go func() {
			t := time.NewTicker(30 * time.Second)
			defer t.Stop()
			for {
				select {
				case <-stopTouch:
					return
				case <-t.C:
					mu.Lock()
					if s := sessions[id]; s != nil {
						s.lastUsed = time.Now()
					}
					mu.Unlock()
				}
			}
		}()
		log.Printf("[%s] converting to 3D for offline into %s (depth on %s)", id, path, engine3d.Device())
		var w io.Writer
		if outFile != nil {
			w = outFile
		}
		var progress func(float64)
		if toFile {
			progress = func(sec float64) {
				offMu.Lock()
				j.done = sec
				offMu.Unlock()
			}
		}
		_, problem := run3D(ctx, p, id, w, progress)
		close(stopTouch)
		if outFile != nil {
			outFile.Close()
		}
		if ctx.Err() != nil {
			return // deleted
		}
		if problem != "" {
			fail(problem)
			return
		}
		st, err := os.Stat(path)
		if err != nil || st.Size() == 0 {
			fail("the conversion made no file")
			return
		}
		offMu.Lock()
		j.state = "ready"
		if j.duration > 0 {
			j.done = j.duration
		}
		offMu.Unlock()
		log.Printf("[%s] offline 3D file ready (%d MB)", id, st.Size()>>20)
	}()
	writeJSON(w, map[string]any{"key": key})
}

func offlineJobFor(r *http.Request) *offlineJob {
	offMu.Lock()
	defer offMu.Unlock()
	j := offJobs[r.URL.Query().Get("key")]
	if j != nil {
		j.lastAsk = time.Now()
	}
	return j
}

func handleOfflineStatus(w http.ResponseWriter, r *http.Request) {
	j := offlineJobFor(r)
	if j == nil {
		http.Error(w, "no such download", http.StatusNotFound)
		return
	}
	var size int64
	if st, err := os.Stat(j.path); err == nil {
		size = st.Size()
	}
	offMu.Lock()
	reply := map[string]any{"state": j.state, "done": j.done, "duration": j.duration, "size": size, "error": j.errText}
	offMu.Unlock()
	writeJSON(w, reply)
}

func handleOfflineFile(w http.ResponseWriter, r *http.Request) {
	j := offlineJobFor(r)
	if j == nil || j.state != "ready" {
		http.Error(w, "not ready", http.StatusConflict)
		return
	}
	w.Header().Set("Cache-Control", "no-store")
	http.ServeFile(w, r, j.path)
}

func handleOfflineDelete(w http.ResponseWriter, r *http.Request) {
	key := r.URL.Query().Get("key")
	offMu.Lock()
	j := offJobs[key]
	delete(offJobs, key)
	offMu.Unlock()
	if j != nil {
		j.cancel()
		time.AfterFunc(2*time.Second, func() { os.Remove(j.path) })
	}
	writeJSON(w, map[string]any{"ok": true})
}

// Downloads nobody asked about for a day are dropped (a 3DS that went away for good).
func offlineCleanup() {
	for range time.Tick(time.Hour) {
		offMu.Lock()
		for k, j := range offJobs {
			if time.Since(j.lastAsk) > 24*time.Hour {
				j.cancel()
				os.Remove(j.path)
				delete(offJobs, k)
			}
		}
		offMu.Unlock()
	}
}
