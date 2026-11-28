package api_test

import (
	"bytes"
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func checkNativeSpecialKeysEvidence(data, trace []byte) error {
	var result struct {
		Passed bool `json:"passed"`
		Steps  []struct {
			Name   string `json:"name"`
			Passed bool   `json:"passed"`
			Start  int    `json:"trace_start"`
			End    int    `json:"trace_end"`
		} `json:"steps"`
	}
	if err := json.Unmarshal(bytes.TrimPrefix(data, []byte{0xef, 0xbb, 0xbf}), &result); err != nil {
		return err
	}
	names := []string{"win", "alt_tab", "alt_f4", "task_manager"}
	expected := []string{
		"227:down:8|227:up:0",
		"226:down:4|43:down:4|43:up:4|226:up:0",
		"226:down:4|61:down:4|61:up:4|226:up:0",
		"224:down:1|225:down:3|41:down:3|41:up:3|225:up:1|224:up:0",
	}
	if !result.Passed || len(result.Steps) != len(names) {
		return fmt.Errorf("incomplete toolbar chord evidence")
	}
	type traceEvent struct {
		Kind      string `json:"kind"`
		Usage     int    `json:"hid_usage"`
		Action    string `json:"action"`
		Modifiers int    `json:"modifiers"`
	}
	var events []traceEvent
	for _, line := range strings.Split(string(trace), "\n") {
		if strings.TrimSpace(line) == "" {
			continue
		}
		var event traceEvent
		if err := json.Unmarshal([]byte(line), &event); err != nil {
			return err
		}
		events = append(events, event)
	}
	previousEnd := 0
	for i, step := range result.Steps {
		if !step.Passed || step.Name != names[i] || step.Start < previousEnd || step.End <= step.Start || step.End > len(events) {
			return fmt.Errorf("invalid toolbar chord boundary: %+v", step)
		}
		var actual []string
		for _, event := range events[step.Start:step.End] {
			if event.Kind == "legacy_key" {
				return fmt.Errorf("unexpected Legacy key in %s", step.Name)
			}
			if event.Kind == "key" {
				actual = append(actual, fmt.Sprintf("%d:%s:%d", event.Usage, event.Action, event.Modifiers&255))
			}
		}
		if strings.Join(actual, "|") != expected[i] {
			return fmt.Errorf("%s host trace: got %v, want %s", step.Name, actual, expected[i])
		}
		previousEnd = step.End
	}
	return nil
}

func verifyNativeFlutterSpecialKeysEvidence(t *testing.T, artifacts, tracePath string) {
	t.Helper()
	path := filepath.Join(artifacts, "flutter-special-keys.json")
	data, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	trace, err := os.ReadFile(tracePath)
	if err != nil {
		t.Fatal(err)
	}
	if err := checkNativeSpecialKeysEvidence(data, trace); err != nil {
		t.Fatal(err)
	}
	t.Logf("PASS: four toolbar chords independently verified in host dry-run trace (%s)", path)
}

func TestNativeSpecialKeysEvidence(t *testing.T) {
	evidence := []byte(`{"passed":true,"steps":[
{"name":"win","passed":true,"trace_start":0,"trace_end":2},
{"name":"alt_tab","passed":true,"trace_start":2,"trace_end":6},
{"name":"alt_f4","passed":true,"trace_start":6,"trace_end":10},
{"name":"task_manager","passed":true,"trace_start":10,"trace_end":16}]}`)
	trace := []byte(`{"kind":"key","hid_usage":227,"action":"down","modifiers":520}
{"kind":"key","hid_usage":227,"action":"up","modifiers":512}
{"kind":"key","hid_usage":226,"action":"down","modifiers":516}
{"kind":"key","hid_usage":43,"action":"down","modifiers":516}
{"kind":"key","hid_usage":43,"action":"up","modifiers":516}
{"kind":"key","hid_usage":226,"action":"up","modifiers":512}
{"kind":"key","hid_usage":226,"action":"down","modifiers":516}
{"kind":"key","hid_usage":61,"action":"down","modifiers":516}
{"kind":"key","hid_usage":61,"action":"up","modifiers":516}
{"kind":"key","hid_usage":226,"action":"up","modifiers":512}
{"kind":"key","hid_usage":224,"action":"down","modifiers":513}
{"kind":"key","hid_usage":225,"action":"down","modifiers":515}
{"kind":"key","hid_usage":41,"action":"down","modifiers":515}
{"kind":"key","hid_usage":41,"action":"up","modifiers":515}
{"kind":"key","hid_usage":225,"action":"up","modifiers":513}
{"kind":"key","hid_usage":224,"action":"up","modifiers":512}
`)
	for _, bom := range []bool{false, true} {
		t.Run(fmt.Sprintf("valid_bom_%t", bom), func(t *testing.T) {
			data := evidence
			if bom {
				data = append([]byte{0xef, 0xbb, 0xbf}, evidence...)
			}
			if err := checkNativeSpecialKeysEvidence(data, trace); err != nil {
				t.Fatal(err)
			}
		})
	}
	for _, tc := range []struct {
		name        string
		data, trace []byte
	}{
		{"duplicate_down", evidence, bytes.Replace(trace, []byte(`"hid_usage":227,"action":"up"`), []byte(`"hid_usage":227,"action":"down"`), 1)},
		{"wrong_modifier", evidence, bytes.Replace(trace, []byte(`"modifiers":520`), []byte(`"modifiers":521`), 1)},
		{"unexpected_legacy", evidence, bytes.Replace(trace, []byte(`"kind":"key"`), []byte(`"kind":"legacy_key"`), 1)},
		{"overlapping_ranges", bytes.Replace(evidence, []byte(`"trace_start":2`), []byte(`"trace_start":1`), 1), trace},
		{"out_of_bounds", bytes.Replace(evidence, []byte(`"trace_end":16`), []byte(`"trace_end":17`), 1), trace},
		{"negative_start", bytes.Replace(evidence, []byte(`"trace_start":0`), []byte(`"trace_start":-1`), 1), trace},
		{"truncated_trace", evidence, trace[:len(trace)/2]},
	} {
		t.Run(tc.name, func(t *testing.T) {
			if err := checkNativeSpecialKeysEvidence(tc.data, tc.trace); err == nil {
				t.Fatal("invalid evidence accepted")
			}
		})
	}
}
