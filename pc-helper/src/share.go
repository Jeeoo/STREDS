package main

// Shared streams.
//
// A /stream request no longer converts for itself alone: the conversion (FFmpeg, and the 2D-to-3D engine) runs once
// per video and format, and every console asking for that same video, format and about the same time reads it:
//   - the conversion writes into a broadcast: its Matroska output, split at its clusters (each starts at a key frame,
//     with its time), with the header (EBML, Info, Tracks) kept apart;
//   - a console joining later gets the header, then the stream from the cluster at (or just before) the time it asked
//     for, if that is still held (about the last 24 MB) or coming soon; else it gets a conversion of its own;
//   - every sound track goes along (`aa=1`) and every subtitle track already did, so each console picks its own;
//   - the conversion keeps at most 12 MB ahead of the slowest console, and stops when the last one leaves.
// `noshare=1` asks for the old behaviour (a conversion of its own).

import (
	"context"
	"encoding/binary"
	"log"
	"net/http"
	"net/url"
	"sort"
	"strconv"
	"strings"
	"sync"
	"time"
)

const (
	shareAhead   = 12 << 20 // the conversion waits when this far ahead of the slowest console
	shareHistory = 24 << 20 // kept behind the slowest console, for consoles joining later
	shareLate    = 20.0     // seconds past the newest cluster a console may ask for and still wait for it
)

type shareCluster struct {
	off int64   // where it starts in the stream
	t   float64 // its time (seconds)
}

type broadcast struct {
	key    string
	mu     sync.Mutex
	cond   *sync.Cond
	hdr    http.Header
	status int
	header []byte // up to the first cluster
	base   int64  // stream offset of data[0]
	data   []byte
	total  int64 // bytes written so far
	next   int64 // where the next top-level element starts (-1: not parsing any more)
	inSeg  bool
	clus   []shareCluster
	plain  bool // not joinable (the stream couldn't be followed): one console only, as before
	done   bool
	reads  map[*int64]bool // each console's position in the stream
	cancel context.CancelFunc
	t0     float64
}

var (
	sharesMu sync.Mutex
	shares   = map[string]*broadcast{}
)

// shareKey: everything that makes the stream what it is, but the time and the sound track.
func shareKey(q url.Values) string {
	keys := make([]string, 0, len(q))
	for k := range q {
		if k != "t" && k != "a" && k != "aa" && k != "noshare" {
			keys = append(keys, k)
		}
	}
	sort.Strings(keys)
	var b strings.Builder
	for _, k := range keys {
		b.WriteString(k + "=" + strings.Join(q[k], ",") + "&")
	}
	if q.Get("lite") == "1" { // (an Old 3DS's stream carries one sound track: its own)
		b.WriteString("a=" + q.Get("a"))
	}
	return b.String()
}

func handleStream(w http.ResponseWriter, r *http.Request) {
	q := r.URL.Query()
	if q.Get("noshare") == "1" {
		handleStreamDirect(w, r)
		return
	}
	t, _ := strconv.ParseFloat(q.Get("t"), 64)
	key := shareKey(q)
	sharesMu.Lock()
	b := shares[key]
	var at int64 = -1
	if b != nil {
		at = b.joinAt(t)
	}
	pos := int64(0)
	if at < 0 { // a conversion of its own (shared with whoever comes later)
		inner := url.Values{}
		for k, v := range q {
			inner[k] = v
		}
		if q.Get("lite") != "1" {
			inner.Set("aa", "1")
		}
		ctx, cancel := context.WithCancel(context.Background())
		b = &broadcast{key: key, hdr: http.Header{}, reads: map[*int64]bool{}, cancel: cancel, t0: t}
		b.cond = sync.NewCond(&b.mu)
		r2 := r.Clone(ctx)
		r2.URL.RawQuery = inner.Encode()
		shares[key] = b
		at = 0
		b.reads[&pos] = true // (before the conversion writes anything)
		go func() {
			handleStreamDirect(b, r2)
			b.finish()
		}()
	} else {
		log.Printf("[share] a console joins a stream already converting (from %s)", clock(t))
	}
	pos = at
	b.mu.Lock()
	b.reads[&pos] = true
	b.mu.Unlock()
	sharesMu.Unlock()
	b.serve(w, r, &pos, at == 0)
}

// joinAt: where a console asking for time t starts in this stream (after the header), or -1 if it can't join.
// Called with sharesMu held.
func (b *broadcast) joinAt(t float64) int64 {
	b.mu.Lock()
	defer b.mu.Unlock()
	if b.plain || b.done || b.status >= 400 || len(b.clus) == 0 {
		return -1
	}
	if t < b.clus[0].t-1 || t > b.clus[len(b.clus)-1].t+shareLate {
		return -1
	}
	i := sort.Search(len(b.clus), func(i int) bool { return b.clus[i].t > t+0.5 }) - 1
	if i < 0 {
		i = 0
	}
	if b.clus[i].off < b.base {
		return -1
	}
	return b.clus[i].off
}

// The conversion's side: an http.ResponseWriter.
func (b *broadcast) Header() http.Header { return b.hdr }
func (b *broadcast) WriteHeader(code int) {
	b.mu.Lock()
	if b.status == 0 {
		b.status = code
	}
	b.mu.Unlock()
	b.cond.Broadcast()
}
func (b *broadcast) Write(p []byte) (int, error) {
	b.mu.Lock()
	defer b.mu.Unlock()
	if b.status == 0 {
		b.status = http.StatusOK
	}
	for len(b.reads) > 0 && b.total-b.slowest() > shareAhead { // far enough ahead: wait for the consoles
		b.cond.Wait()
	}
	if len(b.reads) == 0 && b.total > 0 {
		return 0, context.Canceled
	}
	b.data = append(b.data, p...)
	b.total += int64(len(p))
	if b.status == http.StatusOK && !b.plain {
		b.parse()
	}
	// what nobody needs any more (all but the history behind the slowest console)
	if cut := b.slowest() - shareHistory; !b.plain && cut > b.base && len(b.clus) > 0 {
		k := 0
		for k < len(b.clus) && b.clus[k].off < cut {
			k++
		}
		if k > 0 {
			k-- // (keep the cluster the cut falls in)
		}
		if off := b.clus[k].off; off > b.base {
			b.data = append([]byte(nil), b.data[off-b.base:]...)
			b.base = off
			b.clus = b.clus[k:]
		}
	}
	b.cond.Broadcast()
	return len(p), nil
}

func (b *broadcast) slowest() int64 {
	m := b.total
	for p := range b.reads {
		if *p < m {
			m = *p
		}
	}
	return m
}

func (b *broadcast) finish() {
	b.mu.Lock()
	b.done = true
	if b.status == 0 {
		b.status = http.StatusBadGateway
	}
	b.mu.Unlock()
	b.cond.Broadcast()
	sharesMu.Lock()
	if shares[b.key] == b {
		delete(shares, b.key)
	}
	sharesMu.Unlock()
}

// parse follows the Matroska stream's top-level elements: the header until the first cluster, then each cluster's
// start and time. Anything it can't follow makes the stream plain (no one joins it).
func (b *broadcast) parse() {
	for b.next >= 0 && b.next < b.total {
		rel := b.next - b.base
		buf := b.data[rel:]
		id, idLen := ebmlID(buf)
		if idLen == 0 {
			return // (more bytes needed)
		}
		size, sLen, unknown := ebmlSize(buf[idLen:])
		if sLen == 0 {
			return
		}
		hl := int64(idLen + sLen)
		switch {
		case !b.inSeg && id == 0x18538067: // the Segment: its children follow
			b.inSeg = true
			b.next += hl
		case !b.inSeg:
			if unknown {
				b.plain = true
				return
			}
			b.next += hl + size
		case id == 0x1F43B675: // a Cluster
			if unknown {
				b.plain = true
				return
			}
			// its time: the first child, Timestamp (0xE7), after a CRC-32 (0xBF) if FFmpeg wrote one
			at := hl
			var cid uint32
			var vs int64
			var cl, vl int
			for k := 0; k < 2; k++ {
				if int64(len(buf)) < at+2 {
					return
				}
				cid, cl = ebmlID(buf[at:])
				if cl == 0 {
					return
				}
				vs, vl, _ = ebmlSize(buf[at+int64(cl):])
				if vl == 0 || int64(len(buf)) < at+int64(cl+vl)+vs {
					return
				}
				if cid != 0xBF {
					break
				}
				at += int64(cl+vl) + vs
			}
			if cid != 0xE7 || vs > 8 {
				b.plain = true
				return
			}
			var v [8]byte
			copy(v[8-vs:], buf[at+int64(cl+vl):at+int64(cl+vl)+vs])
			if len(b.clus) == 0 {
				b.header = append([]byte(nil), b.data[:rel]...) // (the base is 0 until the first cluster)
			}
			b.clus = append(b.clus, shareCluster{off: b.next, t: float64(binary.BigEndian.Uint64(v[:])) / 1000})
			b.next += hl + size
		default: // SeekHead, Info, Tracks, Tags, Cues, Void...
			if unknown {
				b.plain = true
				return
			}
			b.next += hl + size
		}
		if b.next > b.total {
			return // (its end hasn't come yet: the next element after it, when it has)
		}
	}
}

func ebmlID(b []byte) (uint32, int) {
	if len(b) == 0 || b[0] == 0 {
		return 0, 0
	}
	n := 1
	for m := byte(0x80); b[0]&m == 0; m >>= 1 {
		n++
	}
	if n > 4 || len(b) < n {
		return 0, 0
	}
	var v uint32
	for i := 0; i < n; i++ {
		v = v<<8 | uint32(b[i])
	}
	return v, n
}

func ebmlSize(b []byte) (int64, int, bool) {
	if len(b) == 0 || b[0] == 0 {
		return 0, 0, false
	}
	n := 1
	for m := byte(0x80); b[0]&m == 0; m >>= 1 {
		n++
	}
	if n > 8 || len(b) < n {
		return 0, 0, false
	}
	v := uint64(b[0] & (0xFF >> n))
	all := v == uint64(0xFF>>n)
	for i := 1; i < n; i++ {
		v = v<<8 | uint64(b[i])
		all = all && b[i] == 0xFF
	}
	return int64(v), n, all
}

// serve: one console's side. first: it is the one that started the conversion (it reads from the very start).
func (b *broadcast) serve(w http.ResponseWriter, r *http.Request, pos *int64, first bool) {
	defer func() {
		b.mu.Lock()
		delete(b.reads, pos)
		left := len(b.reads)
		b.mu.Unlock()
		b.cond.Broadcast()
		if left == 0 {
			b.cancel() // nobody watches: the conversion stops
			sharesMu.Lock()
			if shares[b.key] == b {
				delete(shares, b.key)
			}
			sharesMu.Unlock()
		}
	}()
	stop := context.AfterFunc(r.Context(), func() { b.cond.Broadcast() })
	defer stop()
	b.mu.Lock()
	for b.status == 0 && r.Context().Err() == nil {
		b.cond.Wait()
	}
	if r.Context().Err() != nil {
		b.mu.Unlock()
		return
	}
	for k, v := range b.hdr {
		w.Header()[k] = v
	}
	status := b.status
	if !first { // a console joining: the header first, then its cluster
		hdr := append([]byte(nil), b.header...)
		b.mu.Unlock()
		w.WriteHeader(status)
		if _, err := w.Write(hdr); err != nil {
			return
		}
		b.mu.Lock()
	} else {
		b.mu.Unlock()
		if status != http.StatusOK {
			w.WriteHeader(status)
		}
		b.mu.Lock()
	}
	sent := int64(0)
	start := time.Now()
	for {
		for *pos >= b.total && !b.done && r.Context().Err() == nil {
			b.cond.Wait()
		}
		if r.Context().Err() != nil || (*pos >= b.total && b.done) {
			b.mu.Unlock()
			if !first {
				log.Printf("[share] a console left (%d MB in %s)", sent>>20, time.Since(start).Round(time.Second))
			}
			return
		}
		if *pos < b.base { // (cut away under it: can't happen while it reads, but just in case)
			b.mu.Unlock()
			return
		}
		chunk := b.data[*pos-b.base : b.total-b.base]
		if len(chunk) > 256<<10 {
			chunk = chunk[:256<<10]
		}
		out := append([]byte(nil), chunk...)
		b.mu.Unlock()
		n, err := w.Write(out)
		b.mu.Lock()
		*pos += int64(n)
		sent += int64(n)
		b.cond.Broadcast()
		if err != nil {
			b.mu.Unlock()
			return
		}
	}
}
