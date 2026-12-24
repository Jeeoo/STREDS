package main

// The helper's tools. Tools come from their official sites, checked against the checksum the site publishes, into
// the helper's own folder. We don't ship them, so their licences travel with them from their own sites.
//
// The answers are kept in tools.json beside the helper, so a tool turned down isn't asked about at every start;
// T + Enter in the window shows the list again at any time.

import (
	"archive/zip"
	"bufio"
	"bytes"
	"crypto/sha256"
	"encoding/binary"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net/http"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"time"
)

const (
	ffmpegZipURL = "https://www.gyan.dev/ffmpeg/builds/ffmpeg-release-essentials.zip"
	ffmpegSumURL = "https://www.gyan.dev/ffmpeg/builds/ffmpeg-release-essentials.zip.sha256"
	ytdlpURL     = "https://github.com/yt-dlp/yt-dlp/releases/latest/download/yt-dlp.exe"
	ytdlpSumURL  = "https://github.com/yt-dlp/yt-dlp/releases/latest/download/SHA2-256SUMS"

	// The MobiClip encoder (Mobipeg-MOFLEX, GPL) has no Windows download of its own: Clownsec Big Top carries it inside
	// its program and writes it out on its first start. So one release of Big Top is downloaded and the encoder taken
	// out of it the same way; both have to match the checksums below.
	bigtopZipURL = "https://github.com/brainphreak/clownsec-bigtop/releases/download/v261219.0414/ClownsecBigTop-261219.0414-windows.zip"
	bigtopZipSum = "87738b75484d19b3355f843bdd3c95e99e72115006809c5af25c9dd0ec54df8d"
	moflexSize   = 24008704
	moflexSum    = "65a790578106f5c7c58e8379d5db4acf1f3571ca299fc14c196589645104f5c9"
)

// The app's name (build.sh sets it: -X main.appName=STREDS).
var appName = "STREDS"

var (
	toolDir   string        // the helper's folder: tools go here
	stdin     *bufio.Reader // the window's keyboard (one reader for the menus and the T command)
	toolsMu   sync.Mutex    // the answers
	toolsSeen toolAnswers
)

// toolAnswers: tools.json
type toolAnswers struct {
	Declined []string `json:"declined,omitempty"`
	Allow3D  bool     `json:"allow3d,omitempty"`  // 2D to 3D may download its files when the 3DS turns it on
}

type tool struct {
	key, name, from string
	size            string // shown when it can't be asked
	sizeURL         string // asked for the real size
	needed          string // "needed to play videos" / "optional"
	what            []string
	have            func() bool
	get             func() error // downloads it now; nil: only a permission (2D to 3D downloads later)
}

func allTools() []tool {
	return []tool{
		{key: "ffmpeg", name: "FFmpeg", from: "gyan.dev", size: "about 115 MB", sizeURL: ffmpegZipURL,
			needed: "needed to play videos",
			what: []string{"Converts videos and torrents into a format the 3DS can play, and makes the",
				"downloads you save for watching offline. Without it, videos don't play through this PC."},
			have: func() bool { return ffmpegPath != "" && ffprobePath != "" },
			get:  getFFmpeg},
		{key: "yt-dlp", name: "yt-dlp", from: "github.com/yt-dlp", size: "about 23 MB", sizeURL: ytdlpURL,
			needed: "optional",
			what: []string{"Plays YouTube videos and the trailers on title pages through this PC, also in 3D",
				"and for downloads."},
			have: func() bool { return ytdlpPath != "" },
			get:  getYtdlp},
		{key: "moflex", name: "MobiClip encoder", from: "Clownsec Big Top's GitHub release", size: "about 28 MB", sizeURL: bigtopZipURL,
			needed: "for an Old 3DS, Old 3DS XL or 2DS only",
			what: []string{"Makes video in the 3DS's own format, the one those play smoothly, also in 3D. A New",
				"3DS doesn't use it. It comes inside Clownsec Big Top: that is downloaded, only the",
				"encoder is kept. Without it, an Old 3DS gets MPEG-2 video."},
			have: func() bool { return moflexEncoder() != "" },
			get:  getMoflex},
		{key: "3d", name: "2D to 3D", from: "Clownsec Big Top's GitHub release", size: "about 65 MB, later",
			needed: "optional",
			what: []string{"Turns 2D videos into 3D for the 3DS's 3D screen, using this PC's graphics card.",
				"Nothing is downloaded now: allowing it lets the helper download ONNX Runtime and a",
				"depth model when you turn 2D to 3D on in the app (about 65 MB, more for extra sizes)."},
			have: func() bool { return allowed3D() || engine3d.Pk.Status().Installed },
			get:  nil},
	}
}

func allowed3D() bool {
	toolsMu.Lock()
	defer toolsMu.Unlock()
	return toolsSeen.Allow3D
}

func loadToolAnswers() {
	if b, err := os.ReadFile(filepath.Join(toolDir, "tools.json")); err == nil {
		json.Unmarshal(b, &toolsSeen)
	}
}

func saveToolAnswers() {
	toolsMu.Lock()
	b, _ := json.MarshalIndent(toolsSeen, "", "  ")
	toolsMu.Unlock()
	if err := os.WriteFile(filepath.Join(toolDir, "tools.json"), b, 0o644); err != nil {
		fmt.Println("(Couldn't save your answers in this folder:", err, ")")
	}
}

func declined(key string) bool {
	toolsMu.Lock()
	defer toolsMu.Unlock()
	for _, k := range toolsSeen.Declined {
		if k == key {
			return true
		}
	}
	return false
}

// answer: records yes (allowed / downloading) or no for a tool
func answer(t tool, yes bool) {
	toolsMu.Lock()
	var keep []string
	for _, k := range toolsSeen.Declined {
		if k != t.key {
			keep = append(keep, k)
		}
	}
	if !yes {
		keep = append(keep, t.key)
	}
	toolsSeen.Declined = keep
	if t.key == "3d" {
		toolsSeen.Allow3D = yes
	}
	toolsMu.Unlock()
	saveToolAnswers()
}

func readLine() string {
	s, err := stdin.ReadString('\n')
	if err != nil && s == "" {
		time.Sleep(time.Second) // no keyboard (started without a window): don't spin
	}
	return strings.ToLower(strings.TrimSpace(s))
}

// ask: a question until the answer is one of the letters
func ask(q string, letters string) string {
	for {
		fmt.Print(q)
		a := readLine()
		if len(a) == 1 && strings.Contains(letters, a) {
			return a
		}
		fmt.Printf("Please type one of: %s\n", strings.Join(strings.Split(strings.ToUpper(letters), ""), ", "))
	}
}

// realSize: the download's size from the site ("" = couldn't ask)
func realSize(url string) string {
	if url == "" {
		return ""
	}
	cl := &http.Client{Timeout: 8 * time.Second}
	r, err := cl.Head(url)
	if err != nil {
		return ""
	}
	r.Body.Close()
	if r.StatusCode != 200 || r.ContentLength <= 0 {
		return ""
	}
	return fmt.Sprintf("%d MB", (r.ContentLength+(1<<19))>>20)
}

// toolsAtStart: before the helper starts; false = the user chose not to use the helper
func toolsAtStart() bool {
	var missing []tool
	for _, t := range allTools() {
		if !t.have() && !declined(t.key) {
			missing = append(missing, t)
		}
	}
	if len(missing) == 0 {
		return true
	}
	return toolsMenu(missing, true)
}

// toolsCommand: T + Enter while the helper runs
func toolsCommand() {
	var missing []tool
	for _, t := range allTools() {
		if !t.have() {
			missing = append(missing, t)
		}
	}
	if len(missing) == 0 {
		fmt.Println("All tools are here. (To remove one, delete its file from this folder.)")
		return
	}
	toolsMenu(missing, false)
	fmt.Println("The helper is running. Type T and press Enter to see the tools again.")
}

func toolsMenu(missing []tool, atStart bool) bool {
	fmt.Println()
	fmt.Println("Tools")
	fmt.Println("=====")
	fmt.Println("The helper uses some free tools made by others that aren't in this folder yet.")
	fmt.Println("It can download them for you, from their official sites, into this folder:")
	fmt.Println("  " + toolDir)
	fmt.Println()
	for i, t := range missing {
		size := realSize(t.sizeURL)
		if size == "" {
			size = t.size
		}
		fmt.Printf("  %d. %s (%s, from %s): %s\n", i+1, t.name, size, t.from, t.needed)
		for _, l := range t.what {
			fmt.Println("       " + l)
		}
		fmt.Println()
	}
	fmt.Println("  A  Download all of them")
	fmt.Println("  C  Choose which ones")
	if atStart {
		fmt.Println("  N  Don't use the helper (closes it)")
	} else {
		fmt.Println("  N  Not now")
	}
	a := ask("Type A, C or N and press Enter: ", "acn")
	if a == "n" {
		return !atStart
	}
	var want []tool
	for _, t := range missing {
		yes := true
		if a == "c" {
			verb := "Download"
			if t.get == nil {
				verb = "Allow"
			}
			yes = ask(fmt.Sprintf("%s %s? Type Y or N and press Enter: ", verb, t.name), "yn") == "y"
		}
		answer(t, yes)
		if yes {
			want = append(want, t)
		}
	}
	for _, t := range want {
		if t.get == nil {
			fmt.Printf("%s: allowed. It downloads when you turn it on in the app.\n", t.name)
			continue
		}
		fmt.Printf("Downloading %s from %s...\n", t.name, t.from)
		if err := t.get(); err != nil {
			fmt.Printf("\n%s: couldn't download it: %v\n", t.name, err)
			fmt.Println("Type T and press Enter later to try again.")
			continue
		}
		fmt.Printf("\n%s: ready.\n", t.name)
	}
	if ffmpegPath == "" {
		fmt.Println()
		fmt.Println("Without FFmpeg, videos don't play through this PC: the 3DS plays them on its own instead.")
		fmt.Println("Type T and press Enter at any time to add it.")
	}
	fmt.Println()
	return true
}

// ---------------------------------------------------------------- downloads --

// download: url into file (a .part first), showing progress; returns its SHA-256
func download(url, file string) (string, error) {
	cl := &http.Client{Timeout: 30 * time.Minute}
	r, err := cl.Get(url)
	if err != nil {
		return "", err
	}
	defer r.Body.Close()
	if r.StatusCode != 200 {
		return "", fmt.Errorf("the site answered %s", r.Status)
	}
	part := file + ".part"
	f, err := os.Create(part)
	if err != nil {
		return "", fmt.Errorf("can't write in this folder (move the helper to a folder of your own, e.g. Documents): %v", err)
	}
	h := sha256.New()
	pw := &progressOut{total: r.ContentLength}
	_, err = io.Copy(io.MultiWriter(f, h, pw), r.Body)
	f.Close()
	if err != nil {
		os.Remove(part)
		return "", err
	}
	os.Remove(file)
	if err := os.Rename(part, file); err != nil {
		os.Remove(part)
		return "", err
	}
	return hex.EncodeToString(h.Sum(nil)), nil
}

type progressOut struct {
	total, done int64
	shown       time.Time
}

func (p *progressOut) Write(b []byte) (int, error) {
	p.done += int64(len(b))
	if time.Since(p.shown) > 300*time.Millisecond || p.done == p.total {
		p.shown = time.Now()
		if p.total > 0 {
			fmt.Printf("\r  %3d%%  %d of %d MB   ", p.done*100/p.total, p.done>>20, p.total>>20)
		} else {
			fmt.Printf("\r  %d MB   ", p.done>>20)
		}
	}
	return len(b), nil
}

// publishedSum: the checksum the site gives for name ("" name: the file holds just one)
func publishedSum(url, name string) (string, error) {
	cl := &http.Client{Timeout: 30 * time.Second}
	r, err := cl.Get(url)
	if err != nil {
		return "", err
	}
	defer r.Body.Close()
	b, err := io.ReadAll(io.LimitReader(r.Body, 1<<20))
	if err != nil {
		return "", err
	}
	if r.StatusCode != 200 {
		return "", fmt.Errorf("the checksum: the site answered %s", r.Status)
	}
	return sumFor(string(b), name)
}

// sumFor: "hash" or lines of "hash  name" (a * before the name: binary mode)
func sumFor(text, name string) (string, error) {
	for _, line := range strings.Split(text, "\n") {
		f := strings.Fields(line)
		if len(f) == 0 || len(f[0]) != 64 {
			continue
		}
		if name == "" || (len(f) >= 2 && strings.TrimPrefix(f[1], "*") == name) {
			return strings.ToLower(f[0]), nil
		}
	}
	return "", errors.New("the site's checksum list has no entry for it")
}

func getYtdlp() error {
	want, err := publishedSum(ytdlpSumURL, "yt-dlp.exe")
	if err != nil {
		return err
	}
	file := filepath.Join(toolDir, "yt-dlp.exe")
	got, err := download(ytdlpURL, file)
	if err != nil {
		return err
	}
	if got != want {
		os.Remove(file)
		return errors.New("the download doesn't match the site's checksum (removed it)")
	}
	ytdlpPath = file
	return nil
}

func getMoflex() error {
	zipFile := filepath.Join(toolDir, "bigtop-download.zip")
	defer os.Remove(zipFile)
	got, err := download(bigtopZipURL, zipFile)
	if err != nil {
		return err
	}
	if got != bigtopZipSum {
		return errors.New("the download doesn't match its checksum")
	}
	fmt.Print("\n  unpacking...")
	z, err := zip.OpenReader(zipFile)
	if err != nil {
		return err
	}
	defer z.Close()
	for _, f := range z.File {
		if !strings.HasSuffix(strings.ToLower(f.Name), ".exe") {
			continue
		}
		r, err := f.Open()
		if err != nil {
			return err
		}
		b, err := io.ReadAll(io.LimitReader(r, 200<<20))
		r.Close()
		if err != nil {
			return err
		}
		if enc := programInside(b, moflexSize, moflexSum); enc != nil {
			file := filepath.Join(toolDir, "moflex-ffmpeg.exe")
			if err := os.WriteFile(file+".part", enc, 0o755); err != nil {
				os.Remove(file + ".part")
				return err
			}
			os.Remove(file)
			return os.Rename(file+".part", file)
		}
	}
	return errors.New("the encoder isn't where it should be in it")
}

// programInside: the Windows program of that size and SHA-256 carried inside b (Go keeps an embedded file as it is, in
// one piece); nil if it isn't there.
func programInside(b []byte, size int, sum string) []byte {
	for at := 0; ; at++ {
		i := bytes.Index(b[at:], []byte("MZ"))
		if i < 0 || at+i+size > len(b) {
			return nil
		}
		at += i
		one := b[at : at+size]
		pe := int(binary.LittleEndian.Uint32(one[0x3c:]))
		if pe < 0x40 || pe > 0x1000 || !bytes.HasPrefix(one[pe:], []byte("PE\x00\x00")) {
			continue
		}
		if h := sha256.Sum256(one); hex.EncodeToString(h[:]) == sum {
			return one
		}
	}
}

func getFFmpeg() error {
	want, err := publishedSum(ffmpegSumURL, "")
	if err != nil {
		return err
	}
	zipFile := filepath.Join(toolDir, "ffmpeg-download.zip")
	defer os.Remove(zipFile)
	got, err := download(ffmpegZipURL, zipFile)
	if err != nil {
		return err
	}
	if got != want {
		return errors.New("the download doesn't match the site's checksum")
	}
	fmt.Print("\n  unpacking...")
	if err := unpackFFmpeg(zipFile, toolDir); err != nil {
		return err
	}
	ffmpegPath = filepath.Join(toolDir, "ffmpeg.exe")
	ffprobePath = filepath.Join(toolDir, "ffprobe.exe")
	return nil
}

// unpackFFmpeg: bin/ffmpeg.exe, bin/ffprobe.exe and the LICENSE out of the build's zip (one top folder inside)
func unpackFFmpeg(zipFile, dir string) error {
	z, err := zip.OpenReader(zipFile)
	if err != nil {
		return err
	}
	defer z.Close()
	want := map[string]string{"bin/ffmpeg.exe": "ffmpeg.exe", "bin/ffprobe.exe": "ffprobe.exe", "LICENSE": "FFmpeg-LICENSE.txt"}
	found := 0
	for _, f := range z.File {
		name := f.Name
		if i := strings.Index(name, "/"); i >= 0 {
			name = name[i+1:] // the top folder ("ffmpeg-8.0-essentials_build/")
		}
		out, ok := want[name]
		if !ok {
			continue
		}
		if err := unzipOne(f, filepath.Join(dir, out)); err != nil {
			return err
		}
		found++
	}
	if found < 2 {
		return errors.New("the zip doesn't hold ffmpeg.exe and ffprobe.exe where expected")
	}
	return nil
}

func unzipOne(f *zip.File, file string) error {
	r, err := f.Open()
	if err != nil {
		return err
	}
	defer r.Close()
	part := file + ".part"
	w, err := os.Create(part)
	if err != nil {
		return err
	}
	_, err = io.Copy(w, r)
	w.Close()
	if err != nil {
		os.Remove(part)
		return err
	}
	os.Remove(file)
	return os.Rename(part, file)
}
