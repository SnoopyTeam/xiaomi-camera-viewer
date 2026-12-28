package stream

import (
	"strings"
	"sync/atomic"
	"testing"
	"time"
)

func TestAutoLANRequiresTwoPositiveMatchesAndStops(t *testing.T) {
	s := &Session{done: make(chan struct{})}
	var calls atomic.Int32
	s.StartLANProbe(func() bool {
		// First check is negative, then one positive that is not confirmed.
		// Only checks 4 and 5 are consecutive positives.
		n := calls.Add(1)
		return n == 2 || n >= 4
	}, 2*time.Millisecond, 2*time.Millisecond, time.Second)
	defer close(s.done)
	if s.LANReady() {
		t.Fatal("LAN ready without any probe")
	}
	deadline := time.Now().Add(2 * time.Second)
	for !s.LANReady() && time.Now().Before(deadline) {
		time.Sleep(time.Millisecond)
	}
	if !s.LANReady() || calls.Load() < 5 {
		t.Fatalf("ready=%v calls=%d", s.LANReady(), calls.Load())
	}
}

func TestAutoLANFreshness(t *testing.T) {
	s := &Session{done: make(chan struct{})}
	s.lanReadyUntil.Store(time.Now().Add(-time.Second).UnixNano())
	if s.LANReady() {
		t.Fatal("expired LAN identity")
	}
	s.lanReadyUntil.Store(time.Now().Add(time.Second).UnixNano())
	if !s.LANReady() {
		t.Fatal("fresh LAN identity rejected")
	}
	close(s.done)
	if s.LANReady() {
		t.Fatal("closed session still ready")
	}
}

func TestAutoReadTimeout(t *testing.T) {
	s := &Session{frames: make(chan *Frame, 1)}
	s.SetReadTimeout(5 * time.Millisecond)
	s.frames <- &Frame{Kind: KindVideo}
	f, err := s.Read()
	if err != nil || f.Kind != KindVideo {
		t.Fatalf("frame lost: %v", err)
	}
	if _, err = s.Read(); err == nil || !strings.Contains(err.Error(), "no media") {
		t.Fatalf("silent Auto session did not time out: %v", err)
	}
}
