package main

import (
	"context"
	"os"
	"testing"
)

// Real YouTube links, whole files (needs the network): YT_TEST=<video id, over 10 min> YT_DLP=<yt-dlp.exe> go test -run YouTubeLinks
func TestYouTubeLinks(t *testing.T) {
	id := os.Getenv("YT_TEST")
	if id == "" {
		t.Skip("YT_TEST not set")
	}
	ytdlpPath = os.Getenv("YT_DLP")
	for i := 0; i < 6; i++ {
		s := &session{id: "test", ctx: context.Background()}
		secs, links, err := youtubeLinks(s, id, 1080)
		if err != "" || len(links) != 2 || !ytLinksWhole(s.ctx, links) {
			t.Errorf("try %d: %d s, %d links, %q", i, secs, len(links), err)
		}
	}
}
