package main

// Streams for an Old 3DS. Its 268 MHz processor takes ~80 ms to decode one 400x240 H.264 frame (24 fps needs under
// 42), so it asks (lite=1&vc=...) for a format it can decode in time:
//
//	vc=mobiclip  MobiClip video + IMA-ADPCM sound in a live moflex stream, as Clownsec Big Top sends an Old 3DS.
//	             MobiClip is Nintendo's own 3DS video format. The encoder is Big Top's (Mobipeg-MOFLEX, a modified
//	             FFmpeg, GPL): moflex-ffmpeg.exe beside the helper (the tools menu downloads it, tools.go), or the
//	             one Big Top installed in %APPDATA%\Clownsec Big Top\moflex. 3D: each eye a full 400x240, the eyes as frames of their own,
//	             left then right (the moflex 3D layout). The stream's timestamps start at 0: the 3DS adds the start.
//	vc=mpeg2     MPEG-2 video + MP3 sound in Matroska (subtitle tracks kept). 3D: 800x240 side by side.
//
// Without the MobiClip encoder, vc=mobiclip falls back to MPEG-2.

import (
	"fmt"
	"math"
	"net/url"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
)

// oldFormat: "" (not an Old 3DS), "mobiclip" or "mpeg2".
func oldFormat(q url.Values) string {
	if q.Get("lite") != "1" {
		return ""
	}
	if q.Get("vc") == "mobiclip" {
		if moflexEncoder() != "" {
			return "mobiclip"
		}
		noEncoder.Do(func() {
			fmt.Println("An Old 3DS is watching. The MobiClip encoder would make its video smoother (now: MPEG-2).")
			fmt.Println("Type T and press Enter to add it.")
		})
	}
	return "mpeg2"
}

var noEncoder sync.Once // (said once)

// moflexEncoder: the MobiClip encoder's path, "" if this PC has none.
func moflexEncoder() string {
	var try []string
	if exe, err := os.Executable(); err == nil {
		try = append(try, filepath.Join(filepath.Dir(exe), "moflex-ffmpeg.exe"))
	}
	if dir, err := os.UserConfigDir(); err == nil {
		try = append(try, filepath.Join(dir, "Clownsec Big Top", "moflex", "moflex-ffmpeg.exe"))
	}
	for _, p := range try {
		if st, err := os.Stat(p); err == nil && !st.IsDir() {
			return p
		}
	}
	return ""
}

// moflexEnv: the encoder's tuning, as Big Top sets it (its notes: an 8x8 luma transform, 4x4 chroma where an edge
// needs it, a quantizer per frame following Nintendo's encoder; MOBI_SUBME 7 is ~40% faster than 9 at the same
// quality). stereo: both eyes coded as a pair, with the fast motion search (Big Top's "Fast", ~2.7x faster than
// its best at -0.6 dB): 3D is twice the pictures and shares the PC with the depth model; measured here with 7, the
// 3D pipeline managed only 23-29 fps (the encoder ~25 ms a pair), too close to the 24 it must keep up with.
// kbps: the bitrate the 3DS asked for (0: Big Top's quality), see moflexQuality.
func moflexEnv(stereo bool, kbps int) []string {
	env := append(os.Environ(), "MOBI_8X8=1", "MOBI_8X8_MS=1", "MOBI_V11_MV_REFINE=1", "MOBI_V11_MV_PENALTY=0",
		"MOBI_SKIP=0", "MOBI_CSPLIT=1", "MOBI_DZ=3", "MOBI_INTER4_DZ=1", "MOBI_P_INTRA_BIAS=200",
		"MOBI_AQ=1", "MOBI_AQ_OFFSET="+strconv.FormatFloat(moflexOffset(stereo, kbps), 'f', 1, 64))
	if stereo {
		return append(env, "MOBI_DUAL_EYES=1", "MOBI_SUBME=3")
	}
	return append(env, "MOBI_SUBME=7")
}

// moflexOffset: moflexQuality, but 3D no finer than the usual 4. An Old 3DS decodes 48 pictures a second in 3D, and
// the decoder's time grows with the bitrate: measured on an Old 3DS (Ip Man, 3D), ~11 ms a picture at 4 but ~19 ms
// at 0 (Video bitrate 2000), which with the rest of the player is more than a second's work every second: the
// picture then falls behind for good.
func moflexOffset(stereo bool, kbps int) float64 {
	off := moflexQuality(kbps)
	if stereo {
		off = math.Max(off, 4)
	}
	return off
}

// moflexQuality: the encoder's quantizer offset (MOBI_AQ_OFFSET) for about kbps in 2D. The MobiClip encoder has no
// bitrate target: it picks a quantizer per frame, shifted by this offset. Measured here on two movie trailers at
// 400x240 (2D): each +4 multiplies the bitrate by ~0.68 (offset 0: 920/1321 kbit/s, 4: 635/885, 8: 421/609,
// 12: 264/417, 16: 184/291), so Big Top's 4 is ~700 kbit/s for ordinary footage. Below 0 isn't used: ~1100 kbit/s
// is the most it gives. 3D keeps the same quality per eye.
func moflexQuality(kbps int) float64 {
	if kbps <= 0 {
		return 4
	}
	off := 4 + 4*math.Log(700/float64(kbps))/math.Log(1/0.68)
	return math.Max(0, math.Min(24, off))
}

// askedKbps: the video bitrate the 3DS asked for (its Settings), 0 = the usual.
func askedKbps(q url.Values) int {
	k, err := strconv.Atoi(q.Get("kbps"))
	if err != nil || k < 100 || k > 4000 {
		return 0
	}
	return k
}

// orKbps: k, or def when the 3DS asked for nothing; stereo: 1.4x (two pictures, the second partly predicted).
func orKbps(k, def int, stereo bool) int {
	if k <= 0 {
		return def
	}
	if stereo {
		return k * 14 / 10
	}
	return k
}

// h264Video: H.264 for a New 3DS at kbps. preset: x264's; 2D uses medium; 3D stays veryfast.
func h264Video(kbps int, level, preset string) []string {
	return []string{"-c:v", "libx264", "-preset", preset, "-profile:v", "baseline", "-level", level,
		"-b:v", fmt.Sprintf("%dk", kbps), "-maxrate", fmt.Sprintf("%dk", kbps*10/7),
		"-bufsize", fmt.Sprintf("%dk", kbps*20/7), "-g", "60"}
}

// oldAudioFilter: Old 3DS sound, louder. Movie soundtracks are mixed quiet (dialogue low, room for effects) and
// FFmpeg's 5.1-to-stereo downmix lowers them again to stay clear of clipping: on the Old 3DS's speaker that was too
// quiet even at 400%. Stereo first, then a dynamic normaliser lifts quiet stretches (up to 10x, ~1 s look-ahead)
// with the peaks kept under full scale. Measured on a quiet 5.1 mix: -35.6 dB mean -> -18.1 dB, peaks -0.6 dB.
const oldAudioFilter = "aformat=channel_layouts=stereo,dynaudnorm=f=150:g=15:p=0.95:m=10"

// moflexVideoAudio: the MobiClip video and ADPCM sound options and the live moflex output.
func moflexVideoAudio() []string {
	return []string{"-sn", "-dn", "-af", oldAudioFilter,
		"-c:v", "mobiclip", "-mobiclip", "1", "-qp", "16", "-mobi_qyx", "0",
		"-preset", "medium", "-me_method", "hex", "-g", "240", "-keyint_min", "48",
		"-c:a", "pcm_s16le", "-ar", "44100", "-ac", "2", "-mo_audio", "adpcm",
		"-flush_packets", "1", "-mo_live", "1", "-f", "moflex", "pipe:1"}
}

// moflexPicture: where moflexEye puts a w x h picture (sample aspect sar, after crop "crop=w:h:x:y," if any) inside
// its 400x240: x, y, width, height, as FFmpeg's scale and pad work it out. The 3DS gets it in /status (pic2d, pic3d)
// and takes the area inside as the picture, for its picture modes and ambient light: finding the bars from the
// pictures themselves went wrong when a scene lit them (the found area only grew). nil: not known.
func moflexPicture(w, h int, sar, crop string) []int {
	var cw, ch, cx, cy int
	if n, _ := fmt.Sscanf(crop, "crop=%d:%d:%d:%d", &cw, &ch, &cx, &cy); n == 4 && cw > 0 && ch > 0 {
		w, h = cw, ch
	}
	if w <= 0 || h <= 0 {
		return nil
	}
	k := 1.0
	if a, b, ok := strings.Cut(sar, ":"); ok {
		n, _ := strconv.ParseFloat(a, 64)
		d, _ := strconv.ParseFloat(b, 64)
		if n > 0 && d > 0 {
			k = n / d
		}
	}
	w1, h1 := int(float64(w)*k), h // scale=w=iw*sar:h=ih (FFmpeg truncates)
	if w1 <= 0 {
		return nil
	}
	// force_original_aspect_ratio=decrease, then force_divisible_by=8: the other side truncated, then the nearest
	// multiple of 8 (halves up). Checked against FFmpeg's own output (cropdetect) for 11 sizes, 787 and 788 rows
	// of 1920 included (160 and 168).
	pw, ph := min(400, 240*w1/h1), min(240, 400*h1/w1)
	pw, ph = (pw+4)/8*8, (ph+4)/8*8
	if pw <= 0 || ph <= 0 {
		return nil
	}
	return []int{(400 - pw) / 16 * 8, (240 - ph) / 16 * 8, pw, ph}
}

// moflexEye: one eye (or the 2D picture) fitted into 400x240 with black bars, on 8-pixel boundaries (an edge inside
// a block would ring into the bar; Nintendo's encoder does the same). Moflex has no aspect field: the bars carry it.
const moflexEye = "scale=w=iw*sar:h=ih:flags=lanczos,setsar=1," +
	"scale=400:240:force_original_aspect_ratio=decrease:force_divisible_by=8:flags=lanczos," +
	"pad=400:240:floor((ow-iw)/16)*8:floor((oh-ih)/16)*8:black,setsar=1,format=yuv420p"

// mpeg2Video: MPEG-2 for an Old 3DS (no B-frames: nothing decoded out of order), at kbps.
func mpeg2Video(kbps int) []string {
	return []string{"-c:v", "mpeg2video", "-b:v", fmt.Sprintf("%dk", kbps), "-maxrate", fmt.Sprintf("%dk", kbps*3/2),
		"-bufsize", fmt.Sprintf("%dk", kbps*3/2), "-g", "24", "-bf", "0", "-mbd", "rd", "-trellis", "1"}
}

// hwDecodeArgs: AV1 decoded on the graphics card when it can (FFmpeg falls back to its own decoders when not).
// Measured here: 4K AV1 1.25x real time in software (too slow with the 2D-to-3D converter), 7.8x on the card.
func hwDecodeArgs(vcodec string) []string {
	if vcodec == "av1" {
		return []string{"-hwaccel", "auto"}
	}
	return nil
}

// moflexCantDecode: codecs Big Top's MobiClip encoder can't read (its FFmpeg's AV1 decoder needs a graphics card's
// help, and it has none: "Task finished with error code" on every picture).
func moflexCantDecode(vcodec string) bool { return vcodec == "av1" }

// moflexPipeArgs: for those, the helper's FFmpeg decodes (picture fitted as moflex2DArgs does, sound as PCM) and the
// MobiClip encoder reads its pictures from a pipe, as Big Top feeds it its screen mirroring. Decoder, encoder args.
func moflexPipeArgs(input, audioIn, ts, audioMap, crop, rate, vcodec string) ([]string, []string) {
	d := []string{"-hide_banner", "-loglevel", "error", "-nostdin"}
	d = append(d, httpInputArgs(input)...)
	d = append(d, reconnectArgs(input)...)
	d = append(d, hwDecodeArgs(vcodec)...)
	d = append(d, "-ss", ts, "-i", input)
	if audioIn != "" {
		d = append(d, httpInputArgs(audioIn)...)
		d = append(d, reconnectArgs(audioIn)...)
		d = append(d, "-ss", ts, "-i", audioIn)
		audioMap = "1:a:0"
	}
	d = append(d, "-map", "0:v:0", "-map", audioMap, "-sn", "-dn",
		"-vf", crop+"fps="+rate+","+moflexEye, "-r", rate,
		"-c:v", "rawvideo", "-c:a", "pcm_s16le", "-ar", "44100", "-ac", "2", "-f", "nut", "pipe:1")
	e := []string{"-hide_banner", "-loglevel", "error", "-nostdin", "-f", "nut", "-i", "pipe:0",
		"-map", "0:v:0", "-map", "0:a:0?", "-r", rate, "-mo_layout", "6"}
	return d, append(e, moflexVideoAudio()...)
}

// moflex2DArgs: the MobiClip encoder reading the source itself (2D).
func moflex2DArgs(input, audioIn, ts, audioMap, crop, rate string) []string {
	reconnect := reconnectArgs(input)
	input, audioIn = relayURL(input), relayURL(audioIn) // (it has no https)
	a := []string{"-hide_banner", "-loglevel", "error", "-nostdin"}
	a = append(a, httpInputArgs(input)...)
	a = append(a, reconnect...)
	a = append(a, "-ss", ts, "-i", input)
	if audioIn != "" {
		a = append(a, httpInputArgs(audioIn)...)
		a = append(a, reconnectArgs(audioIn)...)
		a = append(a, "-ss", ts, "-i", audioIn)
		audioMap = "1:a:0"
	}
	a = append(a, "-map", "0:v:0", "-map", audioMap,
		"-vf", crop+"fps="+rate+","+moflexEye, "-r", rate, "-mo_layout", "6")
	return append(a, moflexVideoAudio()...)
}
