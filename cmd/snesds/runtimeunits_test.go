package main

import (
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"

	"github.com/DerrickGold/snesrecomp-nds/armelf"
)

const unitsMap = `
Linker script and memory map

.text           0x02000000     0x1000
 .text.ppu_line
                0x02000000      0x100 build/core/libcore.a(ppu.o)
 .text.ppu_draw
                0x02000100      0x300 build/core/libcore.a(ppu.o)
 .text.cpu_run  0x02000400      0x200 build/core/libcore.a(cpu.o)
 .text.step     0x02000600       0x40 build/core/libcore.a(spc.o)
 .text.replay   0x02000700       0x80 build/game/snesds/ppu.o
 .text.whole    0x02000800       0x20 /tmp/ccXY.ltrans0.ltrans.o

.rodata         0x02001000      0x100
 .rodata.sizes  0x02001000       0x10 build/core/libcore.a(ppu.o)

.itcm           0x01ff8000      0x100
 .text.cpu_bus  0x01ff8000       0x60 build/game/itcm/cpu.o
`

func unitSymbols() []armelf.Symbol {
	f := func(address uint32, thumb bool) armelf.Symbol {
		return armelf.Symbol{Address: address, Kind: 2, Thumb: thumb}
	}
	return []armelf.Symbol{f(0x02000000, false), f(0x02000100, true), f(0x02000400, false),
		f(0x02000600, false), f(0x02000700, false), f(0x01ff8000, false)}
}

func TestRuntimeUnitsAreMeasuredFromTheLink(t *testing.T) {
	sources := []string{"src/core/cpu.c", "src/snes/ppu.c", "src/snes/spc.c", "src/snes/unused.c"}
	units, optimized, err := measureUnits(unitsMap, unitSymbols(), sources, []string{"src/snes/ppu.c", "src/snes/spc.c"})
	if err != nil {
		t.Fatal(err)
	}
	want := []runtimeUnit{
		{source: "src/snes/ppu.c", arm: 0x100, thumb: 0x300, data: 0x10, cold: true},
		{source: "src/core/cpu.c", arm: 0x260, fast: 0x60},
		{source: "src/snes/spc.c", arm: 0x40, cold: true},
	}
	if len(units) != len(want) || optimized != 0x20 {
		t.Fatalf("got %+v and %d optimized bytes", units, optimized)
	}
	for i := range want {
		if units[i] != want[i] {
			t.Errorf("got %+v, want %+v", units[i], want[i])
		}
	}
	// The renderer keeps its hot function in ARM. The sound CPU was not
	// compiled for size at all, which the summary has to show.
	text := formatUnits(units, optimized)
	if !strings.HasSuffix(text, "cold units compiled for speed 64\n") {
		t.Errorf("summary:\n%s", text)
	}
}

func TestRuntimeUnitsRejectUnknownColdUnit(t *testing.T) {
	if _, _, err := measureUnits(unitsMap, nil, []string{"src/snes/ppu.c"}, []string{"src/snes/dsp.c"}); err == nil {
		t.Error("a cold unit outside the runtime sources was accepted")
	}
	if _, _, err := measureUnits(unitsMap, nil, []string{"src/a/x.c", "src/b/x.c"}, nil); err == nil {
		t.Error("two units with one object name were accepted")
	}
}

// The shipped lists have to agree, or a renamed source stays compiled for speed.
func TestColdListNamesRuntimeSources(t *testing.T) {
	sources, err := readSources("../../runtime-sources.txt,../../runtime-dsp1-sources.txt,../../runtime-superfx-sources.txt,../../runtime-wait-sources.txt")
	if err != nil {
		t.Fatal(err)
	}
	cold, err := readSources("../../runtime-cold-sources.txt")
	if err != nil {
		t.Fatal(err)
	}
	if _, _, err := measureUnits("", nil, sources, cold); err != nil {
		t.Error(err)
	}
}

func TestColdRuntimeMakefile(t *testing.T) {
	if _, err := exec.LookPath("make"); err != nil {
		t.Skip("no make")
	}
	root, err := filepath.Abs("../..")
	if err != nil {
		t.Fatal(err)
	}
	file := filepath.Join(t.TempDir(), "core.mk")
	if err := os.WriteFile(file, []byte(`
.PHONY: all
all: out/src/snes/ppu.o out/src/snes/dsp_accuracy_unit.o out/src/core/cpu_state.o
CFLAGS = -marm -O2
CXXFLAGS := -marm -O2
include $(SNESDS_ROOT)/tools/cold_runtime.mk
$(eval $(call snesds_cold_runtime,out/,CFLAGS CXXFLAGS,$(TEST_KEEP_FAST)))
out/%.o:
	@echo $(@F) c $(CFLAGS) c++ $(CXXFLAGS)
`), 0o644); err != nil {
		t.Fatal(err)
	}
	const fast, cold = "-marm -O2", "-marm -O2 -mthumb -Os -DSNESDS_COLD_UNIT=1"
	line := func(object, flags string) string { return object + " c " + flags + " c++ " + flags + "\n" }
	for _, c := range []struct{ setting, ppu, dsp string }{
		{"TEST_KEEP_FAST=", cold, cold},
		{"TEST_KEEP_FAST=src/snes/ppu.c", fast, cold},
		{"SNESDS_COLD_RUNTIME=0", fast, fast},
	} {
		got, err := exec.Command("make", "-s", "-f", file, "SNESDS_ROOT="+root, c.setting).CombinedOutput()
		want := line("ppu.o", c.ppu) + line("dsp_accuracy_unit.o", c.dsp) + line("cpu_state.o", fast)
		if err != nil || string(got) != want {
			t.Errorf("%s: %v\n%swant\n%s", c.setting, err, got, want)
		}
	}
	if got, err := exec.Command("make", "-s", "-f", file, "SNESDS_ROOT="+root, "TEST_KEEP_FAST=src/snes/ppuu.c").CombinedOutput(); err == nil {
		t.Errorf("an unknown unit was accepted:\n%s", got)
	}
}
