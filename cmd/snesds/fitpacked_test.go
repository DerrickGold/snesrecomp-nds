package main

import (
	"os"
	"path/filepath"
	"reflect"
	"strings"
	"testing"

	"github.com/DerrickGold/snesrecomp-nds/armelf"
)

func TestPackedFitWithMeasuredSlot(t *testing.T) {
	const seed = "run_ppu_scanout@runner_ppu_services.o # the driver\nppu_runLine\n"
	driver := armelf.Symbol{Name: scanout, Address: itcmStart, Kind: 2, Size: 1024}
	wrapper := armelf.Symbol{Name: scanout, Address: mainStart, Kind: 2, Size: 12}
	image := armelf.Image{Symbols: []armelf.Symbol{driver, wrapper}}
	slot := scanoutSlot(seed, image)
	if slot != 1024 {
		t.Fatal(slot)
	}
	for _, s := range []string{"", "run_ppu_scanout", "run_ppu_scanout@other.o", seed + seed, seed + "?run_ppu_scanout@another.o"} {
		if scanoutSlot(s, image) != 0 {
			t.Fatalf("unsafe swap from %q", s)
		}
	}
	image.Symbols = append(image.Symbols, driver)
	if scanoutSlot(seed, image) != 0 {
		t.Fatal("ambiguous driver")
	}
	run := helper{packedRun, 2561, 10}
	before := fastPlan{Capacity: 4096, Bytes: 3780}
	p := before
	r := packedExecutor{Uses: []int{20, 9, 8, 4, 3, 2, 1, 1}, Primary: 8, Auto: true}
	// 321 bytes per handler, three fit in the 1024-byte slot.
	d := p.packed(&r, run, slot, 0)
	if d.Primary != 3 || d.PrimaryUses != 37 || d.TotalUses != 48 || d.Placed || !reflect.DeepEqual(p, before) {
		t.Fatalf("trial %+v plan %+v", d, p)
	}
	r.Primary, r.Auto, r.Calls = 3, false, true
	run.Size = 1025
	if d = p.packed(&r, run, slot, 3); d.Primary != 0 || d.Placed || !reflect.DeepEqual(p, before) {
		t.Fatalf("oversize primary %+v plan %+v", d, p)
	}
	run.Size = 877
	d = p.packed(&r, run, slot, 3)
	if !d.Placed || p.Bytes != 3780-1024+880 || len(p.Enter) != 1 || len(p.Leave) != 1 {
		t.Fatalf("placement %+v plan %+v", d, p)
	}
	path := filepath.Join(t.TempDir(), "seed.txt")
	if err := os.WriteFile(path, []byte(seed), 0600); err != nil {
		t.Fatal(err)
	}
	if got, err := p.thinLists([]string{path}); err != nil || got != "ppu_runLine\nsr_compact_run\n" {
		t.Fatalf("ITCM %q, %v", got, err)
	}
	// Prefer genuinely unused space if the new link has room.
	p = fastPlan{Capacity: 4096, Bytes: 2600}
	if d = p.packed(&r, run, slot, 3); !d.Placed || p.Bytes != 3480 || len(p.Leave) != 0 {
		t.Fatalf("free space %+v %+v", d, p)
	}
}

func TestPackedRetryUsesMeasuredBudget(t *testing.T) {
	// The scanout slot has 1252 bytes, but preserving both displaced
	// helpers leaves just 1028. The aligned 1236-byte check gives
	// floor(6*1028/1236)-1 = 3. Using the raw 1233 would give 4.
	before := placeFast([]helper{{"first", 128, 1}, {"second", 160, 2}}, 4096-itcmMargin+224, 4096)
	const slot = 1252
	for _, tc := range []struct {
		name        string
		uses        []int
		size, retry int
	}{
		{"majority", []int{10, 8, 5, 4, 3, 2, 1, 1}, 1233, 3},
		{"exact half", []int{4, 3, 3, 3, 2, 2, 2, 1}, 1233, 0},
		{"no smaller split", []int{50, 8, 5, 4, 3, 2, 1, 1}, 4096, 0},
	} {
		t.Run(tc.name, func(t *testing.T) {
			p := before
			r := packedExecutor{Uses: tc.uses, Primary: 6, Calls: true}
			d := p.packed(&r, helper{packedRun, tc.size, 1}, slot, 6)
			if d.Budget != 1028 || d.Primary != 0 || d.Retry != tc.retry || d.Placed || !reflect.DeepEqual(p, before) {
				t.Fatalf("rejected check %+v, plan %+v", d, p)
			}
			if d.Retry == 0 {
				return
			}
			r.Primary = d.Retry
			d = p.packed(&r, helper{packedRun, 1025, 1}, slot, r.Primary)
			if !d.Placed || d.Primary != r.Primary || d.Retry != 0 || p.Bytes != p.Capacity-itcmMargin ||
				len(p.Stay) != 2 || len(p.Leave) != 1 || p.Leave[0].Name != scanout {
				t.Fatalf("rechecked split %+v, plan %+v", d, p)
			}
		})
	}
}

func TestPackedRetryStepsDownOneHandler(t *testing.T) {
	// The same budget as above. A miss within one average handler (172
	// bytes for 6) asks for one handler fewer, not a scaled count.
	before := placeFast([]helper{{"first", 128, 1}, {"second", 160, 2}}, 4096-itcmMargin+224, 4096)
	p := before
	r := packedExecutor{Uses: []int{10, 8, 5, 4, 3, 2, 1, 1}, Primary: 6, Calls: true}
	d := p.packed(&r, helper{packedRun, 1029, 1}, 1252, 6)
	if d.Budget != 1028 || d.Retry != 5 || d.Placed || !reflect.DeepEqual(p, before) {
		t.Fatalf("near miss %+v, plan %+v", d, p)
	}
	r.Primary = 5
	if d = p.packed(&r, helper{packedRun, 1000, 1}, 1252, 5); !d.Placed || d.Primary != 5 || d.Retry != 0 {
		t.Fatalf("smaller split %+v, plan %+v", d, p)
	}
}

func TestSmallerPrimaryRepeatsUntilFit(t *testing.T) {
	// A measured port: 431 handlers, budget 8,876 bytes. 79 handlers measured
	// 9,104 bytes and the scaled retry of 76 measured 8,880, 4 bytes over.
	// A single retry fell back to the unsplit executor. 75 fit (8,744).
	uses := make([]int, 431)
	var total int64
	for i := range uses {
		uses[i] = 1
		if i < 80 {
			uses[i] = 1000
		}
		total += int64(uses[i])
	}
	if got := smallerPrimary(uses, total, 79, 9104, 8876); got != 76 {
		t.Fatalf("scaled retry %d", got)
	}
	if got := smallerPrimary(uses, total, 76, 8880, 8876); got != 75 {
		t.Fatalf("near miss retry %d", got)
	}
	// A driver that repeats the check on each suggestion: the counts fall
	// until the measured primary fits, and every count is smaller.
	measured := map[int]int{79: 9104, 76: 8880, 75: 8744}
	n, steps := 79, 0
	for measured[n] > 8876 {
		next := smallerPrimary(uses, total, n, measured[n], 8876)
		if next <= 0 || next >= n || measured[next] == 0 {
			t.Fatalf("no measured progress from %d: %d", n, next)
		}
		n, steps = next, steps+1
	}
	if n != 75 || steps != 2 {
		t.Fatalf("settled at %d after %d steps", n, steps)
	}
	for _, tc := range []struct {
		name                       string
		uses                       []int
		check, size, budget, retry int
	}{
		{"one handler left", []int{9, 1}, 1, 120, 100, 0},
		{"majority lost", []int{2, 2, 2, 2, 2}, 3, 330, 300, 0},
		{"exact half kept out", []int{4, 3, 3, 3, 2, 2, 2, 1}, 4, 410, 400, 0},
		{"miss of one handler", []int{5, 4, 1, 1}, 3, 300, 200, 2},
		{"larger miss scales", []int{9, 8, 7, 1, 1, 1}, 5, 500, 300, 2},
	} {
		var sum int64
		for _, v := range tc.uses {
			sum += int64(v)
		}
		if got := smallerPrimary(tc.uses, sum, tc.check, tc.size, tc.budget); got != tc.retry {
			t.Errorf("%s: %d, want %d", tc.name, got, tc.retry)
		}
	}
}

func TestPackedRetryRequiresSeparateCheckOutput(t *testing.T) {
	base := []string{"--report", "report", "--map", "trial", "--output", "pages", "--elf", "image",
		"--itcm-lists", "seed", "--itcm-output", "out", "--packed-plan", "count"}
	for _, args := range [][]string{
		{"--packed-retry", "retry"},
		{"--packed-check", "6", "--packed-retry", "count"},
	} {
		if err := fit(append(base, args...)); err == nil || !strings.Contains(err.Error(), "--packed-retry") {
			t.Fatalf("expected retry diagnostic for %v, got %v", args, err)
		}
	}
}

func TestPackedKeepRanking(t *testing.T) {
	p := fastPlan{Capacity: 4096, Bytes: 3700}
	r := packedExecutor{Uses: []int{7, 2, 1, 1}, Primary: 4, Auto: true}
	d := p.packed(&r, helper{packedRun, 2048, 10}, 512, 0)
	r.Primary, r.Auto, r.Calls = 1, false, true
	if !d.matches(&r) || d.matches(nil) {
		t.Fatalf("initial plan %+v", d)
	}
	// Same total, length and prefix coverage, but different counts.
	r.Uses = []int{7, 2, 2, 0}
	if d.matches(&r) {
		t.Fatal("accepted a different ranking")
	}
}

func TestPackedWholeFits(t *testing.T) {
	for _, tc := range []struct {
		used, slot int
		swap       bool
	}{
		{3328, 0, false}, {3800, 512, true},
	} {
		p := fastPlan{Capacity: 4096, Bytes: tc.used}
		r := packedExecutor{Uses: []int{7, 2, 1, 1}, Primary: 4, Auto: true}
		d := p.packed(&r, helper{packedRun, 509, 10}, tc.slot, 0)
		if !d.Placed || d.Primary != 4 || d.Retry != 0 || d.PrimaryUses != d.TotalUses ||
			len(p.Enter) != 1 || p.Enter[0].Size != 512 || (len(p.Leave) > 0) != tc.swap || p.Bytes > 4096-itcmMargin {
			t.Fatalf("unexpected whole placement %+v in %+v", d, p)
		}
	}
}

func TestPackedFitFallbacks(t *testing.T) {
	p := fastPlan{Capacity: 4096, Bytes: 3700}
	run := helper{packedRun, 2048, 10}
	for _, tc := range []struct {
		report *packedExecutor
		check  int
	}{
		{nil, 0},
		{&packedExecutor{[]int{4, 2, 1, 1}, 4, false, false}, 0},
		{&packedExecutor{[]int{4, 2, 1, 1}, 4, false, true}, 0}, // half is insufficient
		{&packedExecutor{[]int{6, 1, 2, 1}, 4, false, true}, 0},
		{&packedExecutor{[]int{6, 1, 1, -1}, 4, false, true}, 0},
		{&packedExecutor{[]int{6, 2, 1, 1}, 2, true, false}, 1},
		{&packedExecutor{[]int{6, 2, 1, 1}, 1, false, false}, 1},
	} {
		before := p
		if d := p.packed(tc.report, run, 512, tc.check); d.Primary != 0 || d.Retry != 0 || d.Placed || d.Reason == "" || !reflect.DeepEqual(before, p) {
			t.Fatalf("failed to skip %+v: %+v", tc, d)
		}
	}
	r := packedExecutor{Uses: []int{6, 2, 1, 1}, Primary: 4, Auto: true}
	if d := p.packed(&r, helper{packedRun, 2048, 0}, 512, 0); d.Primary != 0 {
		t.Fatal("unused executor selected")
	}
	p.Leave = []helper{{Name: "pinned"}}
	if d := p.packed(&r, run, 512, 0); d.Primary != 0 {
		t.Fatal("displaced another helper")
	}
	p.Leave = nil
	r.Primary = 300
	r.Uses = make([]int, r.Primary)
	for i := range r.Uses {
		r.Uses[i] = 1
	}
	if d := p.packed(&r, helper{packedRun, 3000, 1}, 2900, 0); d.Primary != 253 {
		t.Fatalf("bytecode cutoff %+v", d)
	}
}

func TestPackedSwapRestoresSeedHelpers(t *testing.T) {
	// A larger platform helper pushes the seed above the reserve. The
	// measured split is smaller than the original estimated slot.
	calls := []helper{{"first", 128, 1}, {"second", 160, 2}}
	p := placeFast(calls, 4096-itcmMargin+224, 4096)
	if len(p.Leave) != 2 {
		t.Fatal(p)
	}
	before := p
	r := packedExecutor{Uses: []int{20, 9, 8, 4, 3, 2, 1, 1}, Primary: 8, Auto: true}
	run := helper{packedRun, 2561, 10}
	d := p.packed(&r, run, 1024, 0)
	if d.Primary != 3 || d.Budget != 800 || d.Placed || !reflect.DeepEqual(before, p) {
		t.Fatalf("trial %+v plan %+v", d, p)
	}
	r.Primary, r.Auto, r.Calls = 3, false, true
	run.Size = 801
	for _, slot := range []int{0, 224, 1024} {
		if d = p.packed(&r, run, slot, 3); d.Placed || d.Primary != 0 || !reflect.DeepEqual(before, p) {
			t.Fatalf("oversize or missing slot %+v, plan %+v", d, p)
		}
	}
	run.Size = 799
	d = p.packed(&r, run, 1024, 3)
	if !d.Placed || d.Budget != 800 || p.Bytes != p.Capacity-itcmMargin ||
		len(p.Enter) != 1 || p.Enter[0].Size != 800 || len(p.Leave) != 1 ||
		p.Leave[0].Name != scanout || len(p.Stay) != 2 {
		t.Fatalf("swap %+v plan %+v", d, p)
	}
}

func TestFitFinalMap(t *testing.T) {
	const m = "ewram     0x02000000       0x002fe000\n  0x022eb75c    __end__ = ABSOLUTE (.)\n"
	got, err := finalMemory(m + "  0x000077c0     __itcm_size = (__itcm_end - __itcm_start)\n")
	if err != nil || got.FreeHeap != 75940 || got.ITCM != 30656 {
		t.Fatalf("linked memory %+v: %v", got, err)
	}
	if _, err := finalMemory(m); err == nil {
		t.Fatal("missing ITCM size")
	}
	if err := fit([]string{"--final-map", "ignored", "--report", "ignored"}); err == nil {
		t.Fatal("allowed mixing final measurement and planning")
	}
}
