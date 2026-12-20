package main

import (
	"os"
	"path/filepath"
	"reflect"
	"strings"
	"testing"

	"github.com/DerrickGold/snesrecomp-nds/armelf"
)

func TestArrange(t *testing.T) {
	routines := []routed{
		{Function: "a", Fast: "fast_a", Fallback: "a_ordinary", FastInstructions: 100},
		{Function: "b", Fast: "fast_b", Fallback: "b_ordinary", FastInstructions: 300},
		{Function: "c"}, // no fast body
		{Fast: "part"},  // shared by others
	}
	sizes := map[string]int{"fast_a": 1000, "fast_b": 3000, "a_ordinary": 400, "b_ordinary": 700, "c": 500, "e": 600}
	// The port pages a, c, e and something that this program does not have.
	seed := [][]string{{"a", "c", "gone", "e"}}
	plan, pages := arrange(routines, seed, sizes, set{"a_ordinary": true, "c": true, "e": true}, 2000, 2500, 1720)
	if want := [][]string{{"a_ordinary", "c", "e"}, {"b_ordinary"}}; !reflect.DeepEqual(pages, want) {
		t.Errorf("pages: got %v, want %v", pages, want)
	}
	if plan.Fallbacks != 1 || plan.BytesPaged != 700 || plan.FreeHeap != 2700 || plan.PromoteBudget != nil {
		t.Errorf("plan: %+v", plan)
	}
	// A page over the slot is split.
	if _, pages = arrange(routines, seed, sizes, nil, 2000, 0, 1200); len(pages) != 3 {
		t.Errorf("pages of 1100 bytes: %v", pages)
	}
	// 1300 bytes short of 4000 in fast bodies: about a third has to go.
	plan, _ = arrange(routines, seed, sizes, set{"a_ordinary": true, "c": true, "e": true}, 2000, 4000, 1720)
	if plan.PromoteBudget == nil || *plan.PromoteBudget != 400-143-1 {
		t.Errorf("budget: %+v %v", plan, plan.PromoteBudget)
	}
}

func TestFreeMemory(t *testing.T) {
	text := "Name  Origin  Length\newram            0x02000000         0x002fe000\n\n                0x0231e4a0                        __end__ = ABSOLUTE (.)\n"
	if n, err := freeMemory(text); err != nil || n != 0x22fe000-0x231e4a0 {
		t.Errorf("got %d, %v", n, err)
	}
	if _, err := freeMemory("nothing"); err == nil {
		t.Error("no error without a region")
	}
}

func TestPlaceFast(t *testing.T) {
	list := []helper{
		{"executor", 11000, 900},  // large, and fast code leaves it little to do
		{"open_call", 1200, 5000}, // what fast code needs most
		{"read", 100, 4000},
		{"old_call", 600, 10},
		{"tiny", 40, 1},
	}
	// 19,000 bytes of the platform's own, and 12,940 of helpers.
	plan := placeFast(list, 31940, 24000)
	names := func(list []helper) (out []string) {
		for _, h := range list {
			out = append(out, h.Name)
		}
		return
	}
	// The executor is worth least for its size. With it gone the rest fits.
	if got := names(plan.Leave); !reflect.DeepEqual(got, []string{"executor"}) || plan.Bytes != 20940 {
		t.Errorf("left %v with %d bytes", got, plan.Bytes)
	}
	if got := names(plan.Stay); !reflect.DeepEqual(got, []string{"read", "open_call", "old_call", "tiny"}) {
		t.Errorf("stayed: %v", got)
	}
	if h := plan.coldHeader(); !strings.Contains(h, "\n#define SNESDS_COLD_executor ~,\n") || strings.Contains(h, "open_call") {
		t.Errorf("header: %s", h)
	}
	if plan = placeFast(list, 31940, 32768); len(plan.Leave) != 0 || plan.Bytes != 31940 {
		t.Errorf("a program that fits changed: %+v", plan)
	}
}

func TestHelpers(t *testing.T) {
	const fast, main = itcmStart, 0x02000000
	function := func(name string, at, size uint32) armelf.Symbol {
		return armelf.Symbol{Name: name, Address: at, Size: size, Kind: 2}
	}
	open, executor, irq := function("sr_open.isra.0", fast, 100), function("sr_run", fast+100, 1000), function("irq", fast+1100, 200)
	image := armelf.Image{Symbols: []armelf.Symbol{open, executor, irq, function("fast_a", main, 64), function("a_ordinary", main+64, 64), function("b", main+128, 64)}}
	call := func(from uint32, to armelf.Symbol) armelf.Relocation {
		return armelf.Relocation{Offset: from, Kind: 10, Address: to.Address, Target: to} // R_ARM_THM_CALL
	}
	image.Relocations = []armelf.Relocation{call(main+2, open), call(main+8, open), call(main+70, executor), call(main+130, executor), call(main+134, irq)}
	a := routed{Function: "a", Fast: "fast_a", Fallback: "a_ordinary", Inside: 10}
	a.Runs.MainLoop, a.Runs.Interrupt = 9, 1
	list, used, _, _ := helpers([]routed{
		a,
		{Function: "b", Inside: 50}, // nothing runs it again and again
	}, image)
	if used != 1300 {
		t.Errorf("used %d", used)
	}
	// 500 bytes of tables are there as well.
	image.Sections = []armelf.Section{{Name: ".itcm", Address: fast, Size: 1800}, {Name: ".text", Address: main, Size: 9999}}
	if _, used, _, _ := helpers(nil, image); used != 1800 {
		t.Errorf("used %d with the tables", used)
	}
	// Two calls from fast code, and one from a way back. Nothing gets to b.
	if want := []helper{{"sr_open.isra.0", 100, 200}, {"sr_run", 1000, 2}}; !reflect.DeepEqual(list, want) {
		t.Errorf("got %v, want %v", list, want)
	}
}

func TestDirectRouteSpareSpace(t *testing.T) {
	caller := armelf.Symbol{Name: "caller", Address: mainStart, Kind: 2, Size: 32}
	row := armelf.Symbol{Name: "sr_call_row", Address: mainStart + 64, Kind: 2, Size: 101}
	image := armelf.Image{Symbols: []armelf.Symbol{caller, row}, Relocations: []armelf.Relocation{
		{Offset: mainStart + 4, Kind: 10, Address: row.Address, Target: row},
	}}
	r := routed{Function: caller.Name, Inside: 1}
	r.Runs.MainLoop = 3
	_, _, _, candidate := helpers([]routed{r}, image)
	if candidate != (helper{"sr_call_row", 104, 3}) {
		t.Fatalf("candidate %+v", candidate)
	}
	for _, room := range []int{100, 104} {
		p := fastPlan{Capacity: 4096, Bytes: 4096 - itcmMargin - room}
		p.fill(nil, image, candidate)
		if (len(p.Enter) == 1) != (room == 104) || len(p.Leave) > 0 {
			t.Fatalf("%d free: %+v", room, p)
		}
	}
	if _, _, _, empty := helpers(nil, image); empty.Size > 0 {
		t.Fatal("selected an inactive helper")
	}
	image.Symbols = append(image.Symbols, armelf.Symbol{Name: row.Name, Address: itcmStart, Kind: 2, Size: 100})
	if _, _, _, dup := helpers([]routed{r}, image); dup.Size > 0 {
		t.Fatal("selected an ambiguous helper")
	}
}

func TestThinLists(t *testing.T) {
	path := filepath.Join(t.TempDir(), "list.txt")
	if err := os.WriteFile(path, []byte("# all\nkeep\n?go@a.o\n?go # optional helper\ngo_on\n"), 0o600); err != nil {
		t.Fatal(err)
	}
	got, err := fastPlan{Leave: []helper{{Name: "go"}}}.thinLists([]string{path})
	if want := "# all\nkeep\ngo_on\n"; err != nil || got != want {
		t.Errorf("got %q, %v", got, err)
	}
}

func TestFitRejectsOtherVersions(t *testing.T) {
	dir := t.TempDir()
	report := filepath.Join(dir, "program.json")
	if err := os.WriteFile(report, []byte(`{"version": 2, "routines": []}`), 0o600); err != nil {
		t.Fatal(err)
	}
	err := fit([]string{"--report", report, "--lib", report, "--map", report, "--output", filepath.Join(dir, "out.json")})
	if err == nil || !strings.Contains(err.Error(), "version 2") {
		t.Errorf("got %v", err)
	}
}

func TestFillFast(t *testing.T) {
	function := func(name string, at, size uint32) armelf.Symbol {
		return armelf.Symbol{Name: name, Address: at, Size: size, Kind: 2}
	}
	busy := func(name string, runs float64) routed {
		r := routed{Function: name, Fast: "fast_" + name, Inside: 1}
		r.Runs.MainLoop = runs
		return r
	}
	image := armelf.Image{Symbols: []armelf.Symbol{function("fast_a", mainStart, 400), function("fast_b.lto_priv.1", mainStart+400, 900),
		function("fast_c", mainStart+1300, 300), function("fast_d", mainStart+1600, 100), function("fast_e", itcmStart, 100)}}
	plan := fastPlan{Bytes: 1000, Capacity: 2000 + itcmMargin}
	plan.fill([]routed{busy("a", 5), busy("b", 9), busy("c", 7), busy("d", 0), busy("e", 99)}, image, helper{})
	// b is worth most and leaves room for nothing but small ones. d never runs
	// again, and e is there already.
	if want := []helper{{"fast_b", 900, 9}}; !reflect.DeepEqual(plan.Enter, want) || plan.Bytes != 1900 {
		t.Errorf("got %v with %d bytes", plan.Enter, plan.Bytes)
	}
	if h := plan.coldHeader(); !strings.Contains(h, `#define SNESDS_WARM_fast_b ~, __attribute__((section(".itcm.fast_b")))`) {
		t.Errorf("header: %s", h)
	}
}
