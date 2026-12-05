package api

import (
	"context"
	"sync"
	"sync/atomic"
	"testing"
	"time"
)

func TestHostControlProbeSeesChangeWithoutWakeup(t *testing.T) {
	hub := newHostEventHub()
	var serial atomic.Uint64
	firstRead := make(chan struct{})
	var once sync.Once
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	done := make(chan struct{})
	go func() {
		hub.waitControl(ctx, "devbox", 0, 4*time.Second, func() bool {
			value := serial.Load()
			once.Do(func() { close(firstRead) })
			return value != 0
		})
		close(done)
	}()
	<-firstRead
	start := time.Now()
	serial.Store(1) // no publish or wakeControl: represents another server
	select {
	case <-done:
		if time.Since(start) > 3*time.Second {
			t.Fatal("durable probe waited for the full poll timeout")
		}
	case <-ctx.Done():
		t.Fatal("durable change was not observed")
	}
}

// One host's statements or role-policy changes must not wake every other
// host's long poll; each woken v2 poll re-runs its database probe.
func TestHostControlWakeupsArePerHost(t *testing.T) {
	hub := newHostEventHub()
	var probes atomic.Int32
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	woke := make(chan time.Duration, 1)
	ready := make(chan struct{})
	var once sync.Once
	go func() {
		start := time.Now()
		hub.waitControl(ctx, "alpha", 0, 3*time.Second, func() bool {
			once.Do(func() { close(ready) })
			// The first call is the initial check; later calls are wakeups.
			return probes.Add(1) > 1
		})
		woke <- time.Since(start)
	}()
	<-ready
	for i := 0; i < 20; i++ {
		hub.publish("bravo", hostEvent{Kind: "policy"})
		hub.wakeControl(map[string]uint64{"bravo": uint64(i + 1)})
	}
	time.Sleep(200 * time.Millisecond)
	if got := probes.Load(); got != 1 {
		t.Fatalf("another host's events re-ran this host's probe %d times", got-1)
	}
	hub.wakeControl(map[string]uint64{"alpha": 9})
	select {
	case elapsed := <-woke:
		if elapsed > time.Second {
			t.Fatal("targeted role-policy wakeup waited for the probe tick")
		}
	case <-ctx.Done():
		t.Fatal("targeted role-policy wakeup was lost")
	}
}

func TestControlPolicyCacheBounds(t *testing.T) {
	var cache controlPolicyCache
	now := time.Now()
	cache.put("devbox", signedControlPolicy{serial: 7, kid: "k1", encoded: "signed", at: now})
	if entry, ok := cache.get("devbox", 7, "k1", now.Add(time.Second)); !ok || entry.encoded != "signed" {
		t.Fatal("fresh entry for the same host, serial and key was not reused")
	}
	for name, lookup := range map[string]func() bool{
		"other serial": func() bool { _, ok := cache.get("devbox", 8, "k1", now); return ok },
		"other key":    func() bool { _, ok := cache.get("devbox", 7, "k2", now); return ok },
		"other host":   func() bool { _, ok := cache.get("other", 7, "k1", now); return ok },
		"expired": func() bool {
			_, ok := cache.get("devbox", 7, "k1", now.Add(controlPolicyCacheTTL+time.Second))
			return ok
		},
	} {
		if lookup() {
			t.Fatalf("cache hit for %s", name)
		}
	}
	cache.clear()
	if _, ok := cache.get("devbox", 7, "k1", now); ok {
		t.Fatal("cleared cache (key revocation) still served a signature")
	}
	if !cache.reportUnavailable("devbox", now) || cache.reportUnavailable("devbox", now.Add(time.Minute)) ||
		!cache.reportUnavailable("devbox", now.Add(controlPolicyUnavailableReport+time.Second)) {
		t.Fatal("unavailable-snapshot reports are not rate limited per host")
	}
}
