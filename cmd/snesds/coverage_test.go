package main

import (
	"fmt"
	"slices"
	"strings"
	"testing"
)

func TestCoverageMainRAM(t *testing.T) {
	for _, tc := range []struct{ mib, base, code int }{
		{4, 0x02000000, 0x02000000},
		{8, 0x02000000, 0x02000000},
		{16, 0x02000000, 0x02000000},
		{32, 0x0c000000, 0x0d000000},
	} {
		t.Run(fmt.Sprintf("%dMiB", tc.mib), func(t *testing.T) {
			size := tc.mib << 20
			data := make([]byte, size/16)
			w, err := bitmapWindow(len(data))
			if err != nil || w.base != tc.base || w.size != size {
				t.Fatalf("window %+v, %v", w, err)
			}
			// Thumb entry, a gap and the last halfword of the tracked window.
			code := []function{{tc.code + 1, 20, "T", "first"}, {tc.code + 20, 8, "t", "cold"}, {tc.base + size - 2, 2, "W", "last"}}
			symbols := slices.Concat(code, []function{{0x01ff0000, 8, "T", "itcm"}, {tc.code + 28, 8, "D", "variable"}})
			got, err := w.functions(symbols)
			if err != nil || !slices.Equal(got, code) {
				t.Fatal(got, err)
			}
			data[(tc.code-tc.base)/16] = 1
			data[(tc.code-tc.base)/16+1] = 2
			data[len(data)-1] = 128
			for i, want := range []int{18, -1, 0} {
				if last := w.lastHit(data, got[i]); last != want {
					t.Errorf("%s last hit %d, want %d", code[i].name, last, want)
				}
			}
		})
	}
}

func TestCoverageRejectsIncompatibleInputs(t *testing.T) {
	dir := t.TempDir()
	a := put(t, dir, "retail.cov", strings.Repeat("\x00", 256<<10))
	b := put(t, dir, "expanded.cov", strings.Repeat("\x00", 2<<20))
	short := put(t, dir, "short.cov", "x")
	for _, args := range [][]string{{"a=" + a, "b=" + b}, {"a=" + a, "a=" + a}, {"a=" + short}} {
		if _, _, err := coverageRuns(args); err == nil {
			t.Fatalf("accepted %v", args)
		}
	}
	runs, w, err := coverageRuns([]string{"a=" + a, "b=" + a})
	if err != nil || len(runs) != 2 {
		t.Fatal(err)
	}
	for _, f := range []function{{0x0d000000, 4, "T", "expanded"}, {0x023ffffe, 4, "T", "overrun"}} {
		if _, err := w.functions([]function{f}); err == nil {
			t.Fatalf("accepted %v", f)
		}
	}
}

func TestCoverageArchiveAttribution(t *testing.T) {
	t.Setenv("SNESDS_CORE_LIB", "")
	// Names repeat across translation units. Discarded sections, GCC
	// prefixes and sections with multiple symbols must not affect ownership.
	path := put(t, t.TempDir(), "game.map", ` .text.same 0x00000000 0x30 discard.a(discard.o)
 .text.startup.main
                0x02000000 0x10 build/game/port/adapter.o
 .text 0x02000010 0x10 build/core/libcustom.a(native.o)
 .text.cold.name 0x02000020 0x08 build/core/libcustom.a(bankaf_part01_v2.o)
 .text.same 0x02000028 0x08 sdk/libother.a(helper.o)
 .text.other 0x02000030 0x04 build/libsecond.a(helper.o)
 .text.irq 0x02000034 0x04 sdk/libother.a(dispatch_diagnostics.o)
`)
	funcs := []function{
		{0x02000000, 16, "T", "main"}, {0x02000010, 8, "t", "same"},
		{0x02000019, 8, "T", "other"}, {0x02000020, 8, "T", "name"},
		{0x02000028, 8, "t", "same"}, {0x02000030, 4, "T", "other"},
		{0x02000034, 4, "T", "irq"}, {0x02000038, 4, "T", "unmapped"},
	}
	objects, err := coverageObjects(path, funcs)
	if err != nil {
		t.Fatal(err)
	}
	check := func(explicit []string, wantSecond string) {
		t.Helper()
		cores := coreArchives(funcs, objects, explicit)
		for i, want := range []string{"ds", "native", "native", "generated", "lib", wantSecond, "lib", "other"} {
			s := funcs[i]
			if got := coverageOrigin(s.name, objects[s.addr], cores); got != want {
				t.Errorf("%s at %#x attributed to %s, want %s", s.name, s.addr, got, want)
			}
		}
	}
	check(nil, "lib")
	t.Setenv("SNESDS_CORE_LIB", "/project/build/libsecond.a")
	check(nil, "native")
	check([]string{"third.a"}, "lib")
	check([]string{"libsecond.a", "third.a"}, "native")
}
