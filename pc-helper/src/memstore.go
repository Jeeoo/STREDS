package main

// Torrent data kept in RAM instead of on disk.
//
// The torrent library's default storage creates the whole file on disk before
// it writes anything, so a nearly full disk breaks playback ("not enough space
// on the disk"). Watching needs only the part around the playback position, so
// the helper keeps pieces in memory up to a fixed limit and drops the least
// recently used finished pieces when it needs room. The library supports this
// ("capped" storage): a dropped piece is simply downloaded again if it's needed.

import (
	"context"
	"errors"
	"sync"

	"github.com/anacrolix/torrent/metainfo"
	"github.com/anacrolix/torrent/storage"
)

type memKey struct {
	ih    metainfo.Hash
	index int
}

type memStore struct {
	mu      sync.Mutex
	limit   int64
	used    int64
	tick    uint64
	pieces  map[memKey]*memPiece
	capFn   func() (int64, bool)
	onEvict func(ih metainfo.Hash, index int) // called without the lock held
}

func newMemStore(limit int64) *memStore {
	m := &memStore{limit: limit, pieces: map[memKey]*memPiece{}}
	m.capFn = func() (int64, bool) { return m.limit, true }
	return m
}

type memPiece struct {
	m        *memStore
	key      memKey
	length   int64
	buf      []byte
	complete bool
	lastUse  uint64
}

var errPieceGone = errors.New("piece not in memory")

func (m *memStore) OpenTorrent(ctx context.Context, info *metainfo.Info, ih metainfo.Hash) (storage.TorrentImpl, error) {
	return storage.TorrentImpl{
		Piece: func(p metainfo.Piece) storage.PieceImpl {
			key := memKey{ih, p.Index()}
			m.mu.Lock()
			defer m.mu.Unlock()
			mp := m.pieces[key]
			if mp == nil {
				mp = &memPiece{m: m, key: key, length: p.Length()}
				m.pieces[key] = mp
			}
			return mp
		},
		Close: func() error {
			m.mu.Lock()
			defer m.mu.Unlock()
			for k, p := range m.pieces {
				if k.ih == ih {
					m.used -= int64(len(p.buf))
					p.buf = nil
					p.complete = false
					delete(m.pieces, k)
				}
			}
			return nil
		},
		Capacity: &m.capFn,
	}, nil
}

// Makes room for need more bytes by dropping the least recently used finished
// pieces. Pieces still being downloaded are never dropped (the library would
// lose track of their chunks), so the limit is soft. Called with the lock held;
// returns the pieces dropped.
func (m *memStore) makeRoom(need int64, keep *memPiece) []memKey {
	var dropped []memKey
	for m.used+need > m.limit {
		var oldest *memPiece
		for _, p := range m.pieces {
			if p == keep || p.buf == nil || !p.complete {
				continue
			}
			if oldest == nil || p.lastUse < oldest.lastUse {
				oldest = p
			}
		}
		if oldest == nil {
			break
		}
		m.used -= int64(len(oldest.buf))
		oldest.buf = nil
		oldest.complete = false
		dropped = append(dropped, oldest.key)
	}
	return dropped
}

func (m *memStore) notify(dropped []memKey) {
	if m.onEvict == nil {
		return
	}
	for _, k := range dropped {
		// The library takes its own lock to update the piece's state, so do
		// it outside whatever called into the storage.
		go m.onEvict(k.ih, k.index)
	}
}

func (p *memPiece) ReadAt(b []byte, off int64) (int, error) {
	m := p.m
	m.mu.Lock()
	defer m.mu.Unlock()
	if p.buf == nil {
		return 0, errPieceGone
	}
	m.tick++
	p.lastUse = m.tick
	if off >= int64(len(p.buf)) {
		return 0, errPieceGone
	}
	n := copy(b, p.buf[off:])
	if n < len(b) {
		return n, errPieceGone
	}
	return n, nil
}

func (p *memPiece) WriteAt(b []byte, off int64) (int, error) {
	m := p.m
	m.mu.Lock()
	var dropped []memKey
	if p.buf == nil {
		dropped = m.makeRoom(p.length, p)
		p.buf = make([]byte, p.length)
		m.used += p.length
	}
	m.tick++
	p.lastUse = m.tick
	n := 0
	if off < int64(len(p.buf)) {
		n = copy(p.buf[off:], b)
	}
	m.mu.Unlock()
	m.notify(dropped)
	if n < len(b) {
		return n, errors.New("write past the end of a piece")
	}
	return n, nil
}

func (p *memPiece) MarkComplete() error {
	p.m.mu.Lock()
	defer p.m.mu.Unlock()
	if p.buf == nil {
		return errPieceGone
	}
	p.complete = true
	return nil
}

func (p *memPiece) MarkNotComplete() error {
	p.m.mu.Lock()
	defer p.m.mu.Unlock()
	p.complete = false
	return nil
}

func (p *memPiece) Completion() storage.Completion {
	p.m.mu.Lock()
	defer p.m.mu.Unlock()
	return storage.Completion{Ok: true, Complete: p.complete && p.buf != nil}
}
