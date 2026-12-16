package main

import (
	"bytes"
	"encoding/json"
	"strings"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"ecdi-fake-core/internal/wire"
)

func TestTimerHub_ValidationAndCancel(t *testing.T) {
	var mu sync.Mutex
	var events []map[string]any
	h := newTimerHub(func(m map[string]any) {
		mu.Lock()
		events = append(events, m)
		mu.Unlock()
	})
	defer h.shutdown()

	if res := h.toolSchedule(map[string]any{"delay_seconds": 0, "prompt": "hi"}, "b1"); res.OK {
		t.Fatal("delay_seconds=0 should fail")
	}
	if res := h.toolSchedule(map[string]any{"delay_seconds": 5, "prompt": "   "}, "b1"); res.OK {
		t.Fatal("empty prompt should fail")
	}

	res := h.toolSchedule(map[string]any{"delay_seconds": 60, "prompt": "check build", "label": "build"}, "b2")
	if !res.OK {
		t.Fatalf("schedule failed: %s", res.Output)
	}
	list := h.toolList()
	if !list.OK || !strings.Contains(list.Output, "t1") || !strings.Contains(list.Output, "等待中") {
		t.Fatalf("unexpected timer_list: %s", list.Output)
	}
	if ok, msg := h.cancel("t1", "user"); !ok {
		t.Fatalf("cancel failed: %s", msg)
	}
	if ok, _ := h.cancel("t1", "user"); ok {
		t.Fatal("second cancel should fail")
	}

	mu.Lock()
	defer mu.Unlock()
	if len(events) != 2 || events[0]["phase"] != "create" || events[1]["phase"] != "cancel" || events[1]["reason"] != "user" {
		t.Fatalf("unexpected events: %+v", events)
	}
}

func TestTimerHub_AskPauseBuffering(t *testing.T) {
	var mu sync.Mutex
	var events []map[string]any
	h := newTimerHub(func(m map[string]any) {
		mu.Lock()
		events = append(events, m)
		mu.Unlock()
	})
	defer h.shutdown()

	h.setPaused(true)
	if _, err := h.schedule(30, "hello", "lbl", "b1"); err != nil {
		t.Fatal(err)
	}
	mu.Lock()
	if len(events) != 0 {
		mu.Unlock()
		t.Fatalf("events should be buffered while paused, got %d", len(events))
	}
	mu.Unlock()

	h.resume()
	mu.Lock()
	if len(events) != 1 || events[0]["phase"] != "create" {
		mu.Unlock()
		t.Fatalf("expected create event after resume, got %+v", events)
	}
	mu.Unlock()
}

func TestTimerHub_SessionRunFiresPrompt(t *testing.T) {
	in := make(chan wire.StampedLine, 8)
	var stc atomic.Int32
	stc.Store(wire.CodeIdle)
	var out bytes.Buffer
	var outMu sync.Mutex
	safeOut := &syncWriter{w: &out, mu: &outMu}

	s, err := newSession(
		llmConfig{Driver: "script", Script: "demo", Model: "script-1"},
		[]string{"schedule_timer", "timer_list", "timer_cancel", "list_dir", "write_file"},
		nil, "", "s-timer-e2e", t.TempDir(), false, agentOpts{}, "", 0,
		permConfig{mode: permissionAuto}, in, &stc, func(string, ...any) {}, safeOut,
	)
	if err != nil {
		t.Fatal(err)
	}
	s.llm = &scriptLLM{scenario: "demo", model: "script-1"}

	done := make(chan error, 1)
	go func() {
		done <- s.run()
	}()

	if _, err := s.timers.schedule(1, "自动检查一次", "检查", "b1"); err != nil {
		t.Fatal(err)
	}

	deadline := time.Now().Add(4 * time.Second)
	fired := false
	for time.Now().Before(deadline) {
		outMu.Lock()
		raw := out.String()
		outMu.Unlock()
		if strings.Contains(raw, `"phase":"fire"`) && strings.Contains(raw, `"client_id":"timer-`) && strings.Contains(raw, `"value":"idle"`) {
			fired = true
			break
		}
		time.Sleep(30 * time.Millisecond)
	}
	if !fired {
		outMu.Lock()
		raw := out.String()
		outMu.Unlock()
		t.Fatalf("timer did not fire and run turn in time; out=%s", raw)
	}

	in <- wire.StampedLine{Text: `{"t":"bye","seq":1}`, St: wire.CodeIdle}
	close(in)
	if err := <-done; err != nil {
		t.Fatal(err)
	}

	// Verify emitted JSON lines are valid.
	outMu.Lock()
	lines := strings.Split(strings.TrimSpace(out.String()), "\n")
	outMu.Unlock()
	for _, line := range lines {
		var obj map[string]any
		if err := json.Unmarshal([]byte(line), &obj); err != nil {
			t.Fatalf("invalid json line %q: %v", line, err)
		}
	}
}

type syncWriter struct {
	w  *bytes.Buffer
	mu *sync.Mutex
}

func (s *syncWriter) Write(p []byte) (int, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.w.Write(p)
}
