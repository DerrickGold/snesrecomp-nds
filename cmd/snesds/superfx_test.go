package main

import (
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func superfxFile(t *testing.T, text string) string {
	t.Helper()
	path := filepath.Join(t.TempDir(), "program.json")
	if err := os.WriteFile(path, []byte(text), 0600); err != nil {
		t.Fatal(err)
	}
	return path
}

const superfxExample = `{"version": 2, "program": {"routines": [
  {"entry": 98304, "kind": "launch", "path_min": 3, "path_max": 9,
   "body": {"outside_loops": {"instructions": 4, "native": 3, "dispatch_entries": 1, "helpers": {"fx_ram_word": 2}},
            "in_loops": {"instructions": 0, "native": 0, "dispatch_entries": 0}},
   "with_calls": {"outside_loops": {"instructions": 4, "native": 3, "dispatch_entries": 1, "helpers": {"fx_ram_word": 2}},
                  "in_loops": {"instructions": 10, "native": 10, "dispatch_entries": 0, "helpers": {"sr_gsu_plot": 1}}}},
  {"entry": 65568, "kind": "call", "path_min": 10, "path_max": 10,
   "body": {"outside_loops": {"instructions": 10, "native": 10, "dispatch_entries": 0, "helpers": {"sr_gsu_plot": 1}},
            "in_loops": {"instructions": 0, "native": 0, "dispatch_entries": 0}},
   "with_calls": {"outside_loops": {"instructions": 10, "native": 10, "dispatch_entries": 0, "helpers": {"sr_gsu_plot": 1}},
                  "in_loops": {"instructions": 0, "native": 0, "dispatch_entries": 0}}}]}}`

func TestSuperfxReport(t *testing.T) {
	report := func(text string, limit int) (string, error) {
		var out strings.Builder
		err := writeSuperfxReport(&out, superfxFile(t, text), limit)
		return out.String(), err
	}
	got, err := report(superfxExample, 0)
	if err != nil {
		t.Fatal(err)
	}
	// Three native instructions, one in the dispatcher, an entry and two words
	// are 15 + 45 + 30 + 24 = 114. The callee takes 50 + 40 = 90, eight times
	// in the loop. The dearer routine comes first.
	lines := strings.Split(strings.TrimSpace(got), "\n")
	if len(lines) != 3 {
		t.Fatalf("report:\n%s", got)
	}
	for i, want := range []string{"$01:8000 launch 834 9.9 28.5 14 10 3 9", "$01:0020 call 90 9.0 9.0 10 0 10 10"} {
		if line := strings.Join(strings.Fields(lines[i+1]), " "); line != want {
			t.Errorf("line %d is %q, want %q", i+1, line, want)
		}
	}
	if got, err = report(superfxExample, 1); err != nil || strings.Contains(got, "$01:0020") || !strings.Contains(got, "$01:8000") {
		t.Errorf("the dearest routine alone: %v\n%s", err, got)
	}
	// A helper without a price is named and not passed over.
	if got, err = report(strings.ReplaceAll(superfxExample, "fx_ram_word", "fx_new"), 0); err != nil || !strings.Contains(got, "no price for them: fx_new\n") {
		t.Errorf("unknown helper: %v\n%s", err, got)
	}
	for _, c := range []struct{ name, old, new, want string }{
		{"a report with cycles of its own", `"version": 2`, `"version": 1`, "has version 1"},
		{"a later report", `"version": 2`, `"version": 3`, "has version 3"},
		{"no counts", `"with_calls"`, `"with_callees"`, "$01:8000 lacks counts"},
		{"more native instructions than there are", `"native": 3`, `"native": 5`, "$01:8000 cannot have 4 instructions, 5 native"},
		{"more dispatch entries than native instructions", `"dispatch_entries": 1`, `"dispatch_entries": 4`, "4 dispatch entries"},
		{"less than no instructions", `"instructions": 0`, `"instructions": -1`, "-1 instructions"},
		{"less than no dispatch entries", `"dispatch_entries": 1`, `"dispatch_entries": -1`, "-1 dispatch entries"},
		{"a helper called less than once", `"fx_ram_word": 2`, `"fx_ram_word": -2`, "cannot call fx_ram_word -2 times"},
	} {
		if _, err := report(strings.ReplaceAll(superfxExample, c.old, c.new), 0); err == nil || !strings.Contains(err.Error(), c.want) {
			t.Errorf("%s: error %v, want %q", c.name, err, c.want)
		}
	}
}
