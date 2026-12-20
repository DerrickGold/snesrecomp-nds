package main

import (
	"debug/elf"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
	"testing"
)

func TestBootHeapOf(t *testing.T) {
	global := elf.ST_INFO(elf.STB_GLOBAL, elf.STT_NOTYPE)
	abs := func(name string, value uint64) elf.Symbol {
		return elf.Symbol{Name: name, Info: global, Section: elf.SHN_ABS, Value: value}
	}
	// A Super FX port with SNESRECOMP_PPU_HARDWARE_ONLY: 324,708 bytes from
	// __end__ to the limit, 256,743 needed.
	symbols := []elf.Symbol{
		abs("__end__", 0x022eab9c),
		abs("__snesds_heap_limit", 0x0233a000),
		abs("__snesds_boot_heap_runtime", 247952),
		abs("__snesds_boot_heap_dsp_accuracy", 7744),
		abs("__snesds_boot_heap_platform", 992),
		abs("__snesds_boot_heap_malloc", 55),
		// Not parts: local, in a section, or no tag.
		{Name: "__snesds_boot_heap_local", Info: elf.ST_INFO(elf.STB_LOCAL, elf.STT_NOTYPE), Section: elf.SHN_ABS, Value: 1},
		{Name: "__snesds_boot_heap_data", Info: global, Section: 3, Value: 0x02000000},
		abs("__snesds_boot_heap_", 1),
	}
	h, err := bootHeapOf(symbols)
	if err != nil || h == nil || h.Free != 324708 || h.Need != 256743 || len(h.Parts) != 4 || h.check() != nil {
		t.Fatalf("hardware-only heap %+v: %v", h, err)
	}
	// The same port before the PPU guard: 40,264 bytes more. An image
	// with 46,532 bytes of fit free heap stopped in snes_init, one with
	// 55,340 started. The heap ends 245,760 bytes past the linker's region.
	h.Parts["runtime"] += 40264
	h.Need += 40264
	for _, tc := range []struct {
		free int
		ok   bool
	}{{46532, false}, {55340, true}, {77604, true}, {37380, false}} {
		h.Free = tc.free + 245760
		if err := h.check(); (err == nil) != tc.ok {
			t.Errorf("fit free heap %d: %v", tc.free, err)
		}
	}
	h.Free = 46532 + 245760
	if err := h.check(); err == nil || !strings.Contains(err.Error(), "runtime 288216") ||
		!strings.Contains(err.Error(), "Free 4715 bytes") || !strings.Contains(err.Error(), "0x233a000") {
		t.Errorf("message: %v", err)
	}

	if h, err := bootHeapOf(symbols[:1]); h != nil || err != nil {
		t.Errorf("no limit: %+v, %v", h, err)
	}
	if _, err := bootHeapOf([]elf.Symbol{symbols[0], symbols[2]}); err == nil {
		t.Error("accepted parts without a limit")
	}
	if _, err := bootHeapOf(symbols[1:3]); err == nil {
		t.Error("accepted a limit without __end__")
	}
}

// The final-map check reads the symbols that arm9/boot_heap.c emits.
func TestFitFinalMapBootHeap(t *testing.T) {
	as, err := exec.LookPath("arm-none-eabi-as")
	if err != nil {
		t.Skip("arm-none-eabi-as not found")
	}
	dir := t.TempDir()
	object := func(name string, need int) string {
		src := filepath.Join(dir, name+".s")
		text := ".global __end__\n.set __end__, 0x022eab9c\n" +
			".global __snesds_heap_limit\n.set __snesds_heap_limit, 0x0233a000\n" +
			".global __snesds_boot_heap_runtime\n.set __snesds_boot_heap_runtime, " + strconv.Itoa(need) + "\n"
		if err := os.WriteFile(src, []byte(text), 0o644); err != nil {
			t.Fatal(err)
		}
		out := filepath.Join(dir, name+".o")
		if b, err := exec.Command(as, src, "-o", out).CombinedOutput(); err != nil {
			t.Fatalf("%v\n%s", err, b)
		}
		return out
	}
	const m = "ewram     0x02000000       0x002fe000\n  0x022eab9c    __end__ = ABSOLUTE (.)\n" +
		"  0x000077c0     __itcm_size = (__itcm_end - __itcm_start)\n"
	mapPath := filepath.Join(dir, "game.map")
	if err := os.WriteFile(mapPath, []byte(m), 0o644); err != nil {
		t.Fatal(err)
	}
	if h, err := readBootHeap(object("fits", 324708)); err != nil || h == nil || h.Free != 324708 || h.Need != 324708 {
		t.Fatalf("read %+v: %v", h, err)
	}
	if err := fit([]string{"--final-map", mapPath, "--elf", object("fits", 324708), "--require-boot-heap"}); err != nil {
		t.Errorf("exact fit: %v", err)
	}
	if err := fit([]string{"--final-map", mapPath, "--elf", object("short", 324709)}); err == nil ||
		!strings.Contains(err.Error(), "It would stop at boot") {
		t.Errorf("one byte short: %v", err)
	}
	if err := fit([]string{"--final-map", mapPath, "--elf", object("empty", 0), "--require-boot-heap"}); err == nil ||
		!strings.Contains(err.Error(), "missing stock boot heap") {
		t.Errorf("empty runtime declaration: %v", err)
	}
	if err := fit([]string{"--final-map", mapPath, "--require-boot-heap"}); err == nil {
		t.Error("stock check accepted a missing ELF")
	}
	if err := fit([]string{"--final-map", mapPath, "--heap", "1"}); err == nil {
		t.Error("allowed planning options with the final check")
	}
}
