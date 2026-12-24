package main

import (
	"errors"
	"io"
	"net/http"
	"net/url"
	"strings"
	"testing"
	"time"
)

type fakeServers struct {
	dead  map[string]bool
	asked []string
}

func (f *fakeServers) RoundTrip(r *http.Request) (*http.Response, error) {
	f.asked = append(f.asked, r.URL.Host)
	if f.dead[r.URL.Host] {
		return nil, errors.New("no connection")
	}
	return &http.Response{StatusCode: 206, Body: io.NopCloser(strings.NewReader("x"))}, nil
}

// A YouTube server that takes no connections: its second one answers, and goes first for a while.
func TestSecondServer(t *testing.T) {
	const a, b = "rr1---sn-aaa-1.googlevideo.com", "rr3---sn-bbb.googlevideo.com"
	link := "https://" + a + "/videoplayback?mn=sn-aaa-1%2Csn-bbb&fvip=3&clen=5"
	f := &fakeServers{dead: map[string]bool{a: true}}
	c := &http.Client{Transport: &ytTransport{base: f, badAt: map[string]time.Time{}}}
	for i, want := range []string{a + " " + b, b} {
		f.asked = nil
		resp, err := c.Get(link)
		if err != nil || resp.StatusCode != 206 || strings.Join(f.asked, " ") != want {
			t.Errorf("try %d: %v, asked %v", i, err, f.asked)
		}
	}
	f.dead[b], f.asked = true, nil
	if _, err := c.Get(link); err == nil || len(f.asked) != 2 {
		t.Errorf("both dead: %v, asked %v", err, f.asked)
	}
	for _, l := range []string{"https://x.example/?mn=a,sn-b&fvip=1", "https://" + a + "/?mn=sn-a", "https://" + a + "/?mn=sn-a,sn-b.evil.example%2F&fvip=1", "https://" + a + "/?mn=sn-a,sn-b&fvip=x"} {
		u, _ := url.Parse(l)
		if h := ytSecond(u); h != "" {
			t.Errorf("%s: %s", l, h)
		}
	}
}
