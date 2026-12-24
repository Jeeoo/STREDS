package main

import (
	"archive/zip"
	"bytes"
	"crypto/sha256"
	"encoding/hex"
	"fmt"
	"net/http"
	"net/http/httptest"
	"net/url"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func TestSumFor(t *testing.T) {
	h := "4ecf269cf8d492df9a1e5c8b52658a2b531bb18cb7739045229707fa3d8c76b6"
	if s, err := sumFor(h+"\n", ""); err != nil || s != h {
		t.Fatalf("bare: %q %v", s, err)
	}
	list := "0000000000000000000000000000000000000000000000000000000000000000  yt-dlp\n" + h + "  yt-dlp.exe\n"
	if s, err := sumFor(list, "yt-dlp.exe"); err != nil || s != h {
		t.Fatalf("list: %q %v", s, err)
	}
	if _, err := sumFor(list, "nope.exe"); err == nil {
		t.Fatal("missing entry accepted")
	}
}

func TestProgramInside(t *testing.T) {
	prog := make([]byte, 500)
	copy(prog, "MZ")
	prog[0x3c] = 0x80
	copy(prog[0x80:], "PE\x00\x00")
	prog[499] = 7
	h := sha256.Sum256(prog)
	sum := hex.EncodeToString(h[:])
	other := append([]byte(nil), prog...)
	other[499] = 8
	b := append(append(append([]byte("MZxxMZ"), other...), prog...), "tail"...)
	if got := programInside(b, 500, sum); !bytes.Equal(got, prog) {
		t.Fatal("not found")
	}
	if programInside(b[:len(b)-10], 500, sum) != nil {
		t.Fatal("found where it's cut off")
	}
	if programInside(append([]byte(nil), other...), 500, sum) != nil {
		t.Fatal("the wrong one accepted")
	}
}

func TestHomeOnly(t *testing.T) {
	h := homeOnly(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {}))
	ask := func(from string, head ...string) int {
		r := httptest.NewRequest("GET", "/hello", nil)
		r.RemoteAddr = from
		for i := 0; i+1 < len(head); i += 2 {
			r.Header.Set(head[i], head[i+1])
		}
		w := httptest.NewRecorder()
		h.ServeHTTP(w, r)
		return w.Code
	}
	for _, c := range []struct {
		from string
		head []string
		want int
	}{
		{"127.0.0.1:5000", nil, 200}, {"[::1]:5000", nil, 200}, {"172.16.3.20:5000", nil, 200},
		{"10.0.0.4:5000", nil, 200}, {"[::ffff:172.16.3.20]:5000", nil, 200}, {"[fe80::1%12]:5000", nil, 200},
		{"8.8.8.8:5000", nil, 403}, {"[2606:4700::1]:5000", nil, 403},
		{"127.0.0.1:5000", []string{"Sec-Fetch-Site", "none"}, 200},
		{"127.0.0.1:5000", []string{"Sec-Fetch-Site", "cross-site"}, 403},
		{"127.0.0.1:5000", []string{"Origin", "https://example.com"}, 403},
	} {
		if got := ask(c.from, c.head...); got != c.want {
			t.Errorf("%s %v: %d, want %d", c.from, c.head, got, c.want)
		}
	}
}

func TestUnpackFFmpeg(t *testing.T) {
	dir := t.TempDir()
	zf := filepath.Join(dir, "f.zip")
	f, _ := os.Create(zf)
	z := zip.NewWriter(f)
	for name, body := range map[string]string{
		"ffmpeg-8.0-essentials_build/bin/ffmpeg.exe":  "A",
		"ffmpeg-8.0-essentials_build/bin/ffprobe.exe": "B",
		"ffmpeg-8.0-essentials_build/bin/ffplay.exe":  "C",
		"ffmpeg-8.0-essentials_build/LICENSE":         "L",
	} {
		w, _ := z.Create(name)
		w.Write([]byte(body))
	}
	z.Close()
	f.Close()
	out := filepath.Join(dir, "out")
	os.Mkdir(out, 0o755)
	if err := unpackFFmpeg(zf, out); err != nil {
		t.Fatal(err)
	}
	for name, want := range map[string]string{"ffmpeg.exe": "A", "ffprobe.exe": "B", "FFmpeg-LICENSE.txt": "L"} {
		if b, _ := os.ReadFile(filepath.Join(out, name)); string(b) != want {
			t.Fatalf("%s = %q", name, b)
		}
	}
	if _, err := os.Stat(filepath.Join(out, "ffplay.exe")); err == nil {
		t.Fatal("ffplay unpacked")
	}
}

func TestRelayPlaylist(t *testing.T) {
	base, _ := url.Parse("https://a.example/live/master.m3u8?t=1")
	relayed := func(u, as string) string {
		return fmt.Sprintf("http://127.0.0.1:%d/relay?u=%s&as=%s", httpPort, url.QueryEscape(u), as)
	}
	in := "#EXTM3U\r\n#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"a\",URI=\"snd/en.m3u8\"\r\n#EXT-X-STREAM-INF:BANDWIDTH=1\r\nv/low?x=1&y=2\r\n" +
		"#EXT-X-KEY:METHOD=AES-128,URI=\"https://k.example/key\",IV=0x1\n#EXT-X-MAP:URI=\"data:abc\"\n#EXTINF:4,\n/seg/1.M4S\n#EXTINF:4,\n//b.example/2\n\n"
	want := "#EXTM3U\n#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"a\",URI=\"" + relayed("https://a.example/live/snd/en.m3u8", ".m3u8") +
		"\"\n#EXT-X-STREAM-INF:BANDWIDTH=1\n" + relayed("https://a.example/live/v/low?x=1&y=2", ".m3u8") +
		"\n#EXT-X-KEY:METHOD=AES-128,URI=\"" + relayed("https://k.example/key", "") + "\",IV=0x1\n#EXT-X-MAP:URI=\"data:abc\"\n#EXTINF:4,\n" +
		relayed("https://a.example/seg/1.M4S", ".m4s") + "\n#EXTINF:4,\n" + relayed("https://b.example/2", ".ts") + "\n\n"
	if got := relayPlaylist(in, base); got != want {
		t.Errorf("got\n%s\nwant\n%s", got, want)
	}
	if relayURL("http://x.example/a.mp4") != "http://x.example/a.mp4" || !strings.Contains(relayURL("http://x.example/a.m3u8"), "/relay?u=") {
		t.Error("which links go through /relay")
	}
}
