package main

import (
	"encoding/json"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"testing"
)

const guardProof, guardFrame, guardLost = "sr_compact_proof_0123456789abcdef01234567", "sr_compact_interrupt_89abcdef0123456789abcdef", "sr_compact_irq_dma_00112233445566778899aabb"

// guardFiles are what a build and a profiler run leave behind: a shared proof
// that two sites use, a runtime guard, the restore of an interrupt frame, and a
// helper that the linker dropped.
func guardFiles(t *testing.T, changes ...string) (dir string, args []string) {
	t.Helper()
	dir = t.TempDir()
	files := map[string]string{
		"game.nm": "00002010 00000020 T sr_begin_irq_writes\n00001000 00000010 T " + guardProof + ".constprop.0\n" +
			"00003000 00000008 t " + guardFrame + "\n00004000 00000100 T sr_compact_interrupt_from\n",
		"profile.csv": "start,end,entries,returns\n100,102,2,2\n",
		"sites.csv": "phase,pc,steps,jumps,model,reads,stores,imiss,rmiss,wmiss\nframe,4096,2,1,4,0,0,0,1,0\noutside,4096,3,0,3,0,1,0,0,0\n" +
			"frame,4110,7,0,10,1,0,0,0,0\nframe,4112,111,0,140,0,0,1,0,0\nframe,8208,2,0,4,1,0,0,0,0\nframe,12288,4,0,4,0,0,0,0,0\n",
		"returns.csv": "pc,entries,zero,one,other,inclusive_steps,inclusive_model\n4096,5,1,2,1,13,20\n8208,2,0,2,0,2,4\n12288,4,4,0,0,4,4\n",
		"report.json": `{"version": 1, "semantic_sha256": "s", "generated_sha256": "g", "sites": {"IRQ_DMA": [123]}, "decisions": [
			{"pc": 123, "helper": "` + guardProof + `", "lowering": "native", "pass": "WRITE_PROOF", "outcome": "selected", "guards_saved": 1, "source_checks": 5, "bounds": 2},
			{"pc": 123, "helper": "` + guardProof + `", "lowering": "native", "pass": "IRQ_DMA", "outcome": "selected"},
			{"pc": 124, "helper": "` + guardProof + `", "lowering": "native", "pass": "PPU_WRITES", "outcome": "elided"},
			{"pc": 456, "helper": "` + guardProof + `", "lowering": "packed", "pass": "WRITE_PROOF", "outcome": "selected", "guards_saved": 1, "source_checks": 5, "bounds": 2},
			{"pc": 125, "lowering": "packed", "pass": "DMA_STORE", "outcome": "covered_by_GATHERS"}],
			"guarded_helpers": {"` + guardProof + `": "SHARED_PROOF", "` + guardFrame + `": "INTERRUPT_RESTORES", "` + guardLost + `": "IRQ_DMA"}}`,
		"manifest.json": `{"version": 1, "semantic_sha256": "s", "generated_sha256": "g", "level": "z", "runtime_evidence": "unmeasured", "passes": [
			{"name": "shared-proofs", "enabled": true, "exercised": null, "static_count": 2},
			{"name": "interrupt-frames", "enabled": true, "exercised": null},
			{"name": "interrupt-dma", "enabled": true, "exercised": null},
			{"name": "gathers", "enabled": false, "exercised": null}]}`,
	}
	for i := 0; i < len(changes); i += 3 {
		file, old, now := changes[i], changes[i+1], changes[i+2]
		if !strings.Contains(files[file], old) {
			t.Fatalf("%s has no %q", file, old)
		}
		files[file] = strings.Replace(files[file], old, now, 1)
	}
	for file, content := range files {
		if err := os.WriteFile(filepath.Join(dir, file), []byte(content), 0600); err != nil {
			t.Fatal(err)
		}
	}
	return dir, []string{"--nm", filepath.Join(dir, "game.nm"), "--report", filepath.Join(dir, "report.json"), "--profile", dir,
		"--manifest", filepath.Join(dir, "manifest.json"), "--watch", filepath.Join(dir, "watch"), "--out", filepath.Join(dir, "result")}
}

func readGuards(t *testing.T, dir string) guardSummary {
	t.Helper()
	var s guardSummary
	if err := loadJSON(filepath.Join(dir, "result"), &s); err != nil {
		t.Fatal(err)
	}
	return s
}

func exercised(t *testing.T, s guardSummary) map[string]any {
	t.Helper()
	out := map[string]any{}
	for _, p := range s.Manifest["passes"].([]any) {
		out[p.(map[string]any)["name"].(string)] = p.(map[string]any)["exercised"]
	}
	return out
}

func TestGuardReport(t *testing.T) {
	dir, args := guardFiles(t)
	if err := guardReport(args); err != nil {
		t.Fatal(err)
	}
	s := readGuards(t, dir)
	watch, err := os.ReadFile(filepath.Join(dir, "watch"))
	if err != nil || string(watch) != "00001000\n00002010\n00003000\n" {
		t.Fatalf("watch %q %v", watch, err)
	}
	c := s.Families["SHARED_PROOF"]
	if c == nil || c.Calls != (guardCalls{5, 1, 2, 1, 1}) || c.Exclusive.Steps != 12 || c.Exclusive.Model != 17 || c.InclusiveModel != 20 ||
		c.GuardsSaved != 2 || c.BoundsSaved != 6 || c.Linked != 1 || c.Executed != 1 || c.Bytes != 16 {
		t.Errorf("shared proof: %+v", c)
	}
	if !slices.Equal(s.Helpers[0].Parts, []string{"IRQ_DMA"}) || s.Overall.Steps != 129 || !slices.Equal(s.Unlinked, []string{guardLost}) ||
		*s.Window != (guardWindow{100, 102, 2, 2}) || s.Source != "s" || s.Generated != "g" {
		t.Errorf("summary: %+v", s)
	}
	if f := s.Families["INTERRUPT_FRAMES"]; f == nil || f.Calls.Zero != 4 || s.Families["INTERRUPT_RESTORES"] != nil {
		t.Errorf("interrupt frames: %+v", s.Families)
	}
	// One proof held. The interrupt's guard never did. Nobody could watch the
	// helper that is not in the program, and a pass that is off says nothing.
	got := exercised(t, s)
	if got["shared-proofs"] != true || got["interrupt-frames"] != false || got["interrupt-dma"] != nil || got["gathers"] != nil {
		t.Errorf("exercised: %v", got)
	}
	if s.Manifest["level"] != "z" || !strings.HasPrefix(s.Manifest["runtime_evidence"].(string), "successful returns") ||
		s.Manifest["passes"].([]any)[0].(map[string]any)["static_count"] != 2.0 {
		t.Errorf("the manifest lost something: %v", s.Manifest)
	}

	// Against itself nothing changes. Another window cannot be compared.
	again := filepath.Join(dir, "again")
	compare := append(slices.Clone(args[:len(args)-1]), again, "--baseline", filepath.Join(dir, "result"))
	if err := guardReport(compare); err != nil {
		t.Fatal(err)
	}
	if err := os.Rename(again, filepath.Join(dir, "result")); err != nil {
		t.Fatal(err)
	}
	if s = readGuards(t, dir); s.Difference == nil || s.Difference.Overall != (guardCounters{}) || *s.Difference.Families["SHARED_PROOF"] != (guardCost{}) {
		t.Errorf("difference from itself: %+v", s.Difference)
	}
	s.Window.Start++
	old, err := json.Marshal(s)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(dir, "result"), old, 0600); err != nil {
		t.Fatal(err)
	}
	if err := guardReport(compare); err == nil || !strings.Contains(err.Error(), "same window") {
		t.Errorf("another window: %v", err)
	}
}

// Evidence that is incomplete is not evidence against a pass.
func TestGuardReportUnknown(t *testing.T) {
	for _, c := range []struct {
		name, pass string
		changes    []string
		want       any
	}{
		{"every return is a failed guard", "interrupt-frames", nil, false},
		{"one guard held", "interrupt-frames", []string{"returns.csv", "12288,4,4,0,0", "12288,4,3,1,0"}, true},
		{"a call without a return", "interrupt-frames", []string{"returns.csv", "12288,4,4,0,0", "12288,4,3,0,0"}, nil},
		{"a return that is neither", "interrupt-frames", []string{"returns.csv", "12288,4,4,0,0", "12288,4,3,0,1"}, nil},
		{"another half is not in the program", "interrupt-frames", []string{"report.json", `"IRQ_DMA"}}`, `"INTERRUPT_SAVES"}}`}, nil},
		{"the pass is off", "shared-proofs", []string{"manifest.json", `"shared-proofs", "enabled": true`, `"shared-proofs", "enabled": false`}, nil},
	} {
		dir, args := guardFiles(t, c.changes...)
		if err := guardReport(args); err != nil {
			t.Errorf("%s: %v", c.name, err)
			continue
		}
		if got := exercised(t, readGuards(t, dir))[c.pass]; got != c.want {
			t.Errorf("%s: exercised is %v, want %v", c.name, got, c.want)
		}
	}
	// Without a profile the calls are zero because nobody counted.
	dir, args := guardFiles(t)
	args = slices.Delete(args, 4, 6)
	if err := guardReport(args); err != nil {
		t.Fatal(err)
	}
	linked := readGuards(t, dir)
	for pass, got := range exercised(t, linked) {
		if got != nil {
			t.Errorf("without a profile exercised is %v for %s", got, pass)
		}
	}
	if linked.Window != nil || linked.Manifest["runtime_evidence"] != "unmeasured" || linked.Families["SHARED_PROOF"].Bytes != 16 {
		t.Errorf("without a profile: %+v", linked)
	}
	// And it cannot be compared with a measured one.
	measured, args := guardFiles(t)
	if err := guardReport(args); err != nil {
		t.Fatal(err)
	}
	if err := guardReport(append(slices.Delete(slices.Clone(args), 4, 6), "--baseline", filepath.Join(measured, "result"), "--out", filepath.Join(dir, "again"))); err == nil {
		t.Error("a link without a profile was compared with a measured one")
	}
}

func TestGuardReportRefuses(t *testing.T) {
	for _, c := range [][4]string{
		{"returns.csv", "8208,2,0,2", "8180,2,0,2", "unknown or duplicate"},
		{"returns.csv", "8208,2,0,2", "8208,2,1,2", "more returns than entries"},
		{"returns.csv", "8208,2,0,2,0,2,4\n", "", "missing 1 watched"},
		{"sites.csv", "4096,3,0", "4096,2,0", "disagree on entries"},
		{"profile.csv", "102,2,2", "102,2,1", "one complete guest window"},
		{"profile.csv", "100,102,2,2\n", "", "missing guest window"},
		{"profile.csv", "100,102,2,2\n", "100,102,2,2\n102,104,2,2\n", "one complete guest window"},
		{"profile.csv", "entries", "calls", "missing column entries"},
		{"game.nm", "00002010", "0000100e", "overlapping"},
		{"game.nm", "00000008 t", "t", "use nm -S"},
		{"game.nm", "00003000 00000008", "00003001 00000008", "bad symbol"},
		{"game.nm", "00003000 00000008", "00000000 00000008", "bad symbol"},
		{"game.nm", "00003000 00000008", "00003000 00000000", "bad symbol"},
		{"game.nm", guardFrame, "sr_compact_gather_89abcdef0123456789abcdef", "different builds"},
		{"game.nm", guardFrame, "sr_compact_region_state_x", "different builds"},
		{"report.json", `"version": 1`, `"version": 2`, "not an optimization report"},
		{"report.json", `"guarded_helpers"`, `"helpers"`, "not an optimization report"},
		{"report.json", `"guards_saved": 1`, `"guards_saved": 2`, "ambiguous proof"},
		{"report.json", `"bounds": 2`, `"bounds": 6`, "invalid proof"},
		{"manifest.json", `"generated_sha256": "g"`, `"generated_sha256": "h"`, "not from the same generation"},
		{"manifest.json", `"semantic_sha256": "s"`, `"semantic_sha256": "t"`, "not from the same generation"},
	} {
		_, args := guardFiles(t, c[0], c[1], c[2])
		if err := guardReport(args); err == nil || !strings.Contains(err.Error(), c[3]) {
			t.Errorf("%s with %q: error %v, want %q", c[0], c[2], err, c[3])
		}
	}
	// A profile of nothing agrees with helpers that nobody called.
	dir, args := guardFiles(t)
	header := "phase,pc,steps,jumps,model,reads,stores,imiss,rmiss,wmiss\n"
	calls := "pc,entries,zero,one,other,inclusive_steps,inclusive_model\n4096,0,0,0,0,0,0\n8208,0,0,0,0,0,0\n12288,0,0,0,0,0,0\n"
	for name, text := range map[string]string{"sites.csv": header, "returns.csv": calls} {
		if err := os.WriteFile(filepath.Join(dir, name), []byte(text), 0600); err != nil {
			t.Fatal(err)
		}
	}
	if err := guardReport(args); err == nil || !strings.Contains(err.Error(), "empty ARM9 profile") {
		t.Errorf("an empty profile: %v", err)
	}
	nm, report := args[1], args[3]
	for _, bad := range [][]string{
		{"--nm", nm}, {"--report", report}, {"--nm", nm, "--report", report, "--watch", nm}, {"--nm", nm, "--report", report, "--out", report},
		{"--nm", nm, "--report", report, "--watch", filepath.Join(dir, "same"), "--out", filepath.Join(dir, "same")},
	} {
		if err := guardReport(bad); err == nil {
			t.Errorf("accepted %q", bad)
		}
	}
	if data, err := os.ReadFile(nm); err != nil || len(data) == 0 {
		t.Errorf("an input was overwritten: %v", err)
	}
}
