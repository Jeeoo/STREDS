package main

import (
	"net/http"
	"os/exec"
	"sync"
	"testing"
)

// A real piped Matroska stream (as a conversion writes it): the header and every cluster with rising times.
func TestShareParse(t *testing.T) {
	cmd := exec.Command("../tools/ffmpeg/bin/ffmpeg.exe", "-v", "error", "-f", "lavfi", "-i", "testsrc=s=320x240:r=24:d=12",
		"-f", "lavfi", "-i", "sine=d=12", "-f", "lavfi", "-i", "sine=f=880:d=12",
		"-map", "0", "-map", "1", "-map", "2", "-c:v", "libx264", "-g", "48", "-c:a", "aac", "-output_ts_offset", "30", "-f", "matroska", "pipe:1")
	out, err := cmd.Output()
	if err != nil {
		t.Fatal(err)
	}
	b := &broadcast{hdr: http.Header{}, reads: map[*int64]bool{}, status: 200}
	b.cond = sync.NewCond(&b.mu)
	var pos int64
	b.reads[&pos] = true
	for i := 0; i < len(out); i += 1000 { // in pieces, as a pipe gives them
		e := i + 1000
		if e > len(out) {
			e = len(out)
		}
		b.Write(out[i:e])
	}
	t.Logf("total %d, next %d, clusters %v", b.total, b.next, b.clus)
	if b.plain || len(b.clus) < 3 || len(b.header) == 0 {
		t.Fatalf("plain=%v clusters=%d header=%d", b.plain, len(b.clus), len(b.header))
	}
	for i, c := range b.clus {
		t.Logf("cluster %d at %d: %.3f s (byte 0x%x)", i, c.off, c.t, out[c.off])
		if out[c.off] != 0x1F {
			t.Fatalf("cluster %d doesn't start with its id", i)
		}
	}
	at := b.joinAt(37)
	t.Logf("joining at 37 s: byte %d", at)
	if at != 164850 && at != b.clus[8].off { // (the cluster at 36.85 s: the last one starting by 37.5)
		t.Fatalf("joined at %d", at)
	}
	if b.joinAt(10) != -1 || b.joinAt(90) != -1 {
		t.Fatal("joined a time it doesn't hold")
	}
	if at <= 0 {
		t.Fatal("can't join")
	}
}
