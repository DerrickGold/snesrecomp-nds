package main

import (
	"bytes"
	"debug/elf"
	"encoding/json"
	"fmt"
	"maps"
	"os"
	"os/exec"
	"path/filepath"
	"slices"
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
	h, err := bootHeapOf(symbols, nil)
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
	if err := h.check(); err == nil || !strings.Contains(h.table(), "runtime              288216\n") ||
		!strings.Contains(err.Error(), "Free 4715 bytes") || !strings.Contains(err.Error(), "0x233a000") {
		t.Errorf("message: %v", err)
	}

	if h, err := bootHeapOf(symbols[:1], nil); h != nil || err != nil {
		t.Errorf("no limit: %+v, %v", h, err)
	}
	if _, err := bootHeapOf([]elf.Symbol{symbols[0], symbols[2]}, nil); err == nil {
		t.Error("accepted parts without a limit")
	}
	if _, err := bootHeapOf(symbols[1:3], nil); err == nil {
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
	if p, err := readProgram(object("fits", 324708), romSources{}); err != nil || p.heap == nil || p.heap.Free != 324708 || p.heap.Need != 324708 {
		t.Fatalf("read %+v: %v", p, err)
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

// loads is a ROM of a power of two without a copier header.
func loads(bytes, ram int) *romShape { return &romShape{bytes, bytes, bytes, ram} }

// testROM has a LoROM header with a cartridge type and a save RAM size.
func testROM(size int, kind, ram byte) []byte {
	rom := make([]byte, size)
	h := rom[0x7fc0:]
	h[0x15], h[0x16], h[0x18] = 0x20, kind, ram
	h[0x1c], h[0x1d] = 0xff, 0xff
	h[0x3d] = 0x80
	rom[0] = 0x78
	return rom
}

func TestReadROM(t *testing.T) {
	hirom := testROM(1<<20, 2, 5)
	copy(hirom[0xffc0:], hirom[0x7fc0:0x8000])
	clear(hirom[0x7fc0:0x8000])
	hirom[0x8000], hirom[0xffc0+0x15] = 0x78, 0x21
	// Two equal headers. Only the instruction at each reset vector differs.
	reset := testROM(1<<20, 2, 1)
	copy(reset[0xffc0:], reset[0x7fc0:0x8000])
	reset[0], reset[0x8000], reset[0xffc0+0x18] = 0, 0x78, 2
	tie := bytes.Clone(reset)
	tie[0] = 0x78
	for _, tc := range []struct {
		name string
		rom  []byte
		want romShape
	}{
		{"reset instruction", reset, *loads(1<<20, 4096)},
		{"first of equals", tie, *loads(1<<20, 2048)},
		{"LoROM", testROM(1<<20, 2, 3), *loads(1<<20, 8192)},
		{"HiROM", hirom, *loads(1<<20, 32768)},
		{"copier header", withCopierHeader(testROM(1<<20, 2, 1)), romShape{1<<20 + 0x200, 1 << 20, 1 << 20, 2048}},
		{"HiROM with a copier header", withCopierHeader(hirom), romShape{1<<20 + 0x200, 1 << 20, 1 << 20, 32768}},
		{"no power of two", testROM(768<<10, 0, 3), romShape{768 << 10, 768 << 10, 1 << 20, 0}},
		{"no save RAM", testROM(1<<19, 0, 3), *loads(1<<19, 0)},
		{"chip without RAM", testROM(1<<19, 3, 3), *loads(1<<19, 0)},
		{"battery and chip", testROM(1<<19, 5, 1), *loads(1<<19, 2048)},
		{"largest exponent", testROM(1<<19, 2, 21), *loads(1<<19, 2<<30)},
		{"exponent out of range", testROM(1<<19, 2, 22), *loads(1<<19, 0)},
	} {
		if got, err := readROM(tc.rom); err != nil || got != tc.want {
			t.Errorf("%s: %+v, %v, want %+v", tc.name, got, err, tc.want)
		}
	}
	if _, err := readROM(make([]byte, 0x7fff)); err == nil {
		t.Error("accepted a short file")
	}
}

func TestBootHeapParts(t *testing.T) {
	global := elf.ST_INFO(elf.STB_GLOBAL, elf.STT_NOTYPE)
	program := func(facts map[string]int, functions ...string) []elf.Symbol {
		symbols := []elf.Symbol{
			{Name: "__end__", Info: global, Section: elf.SHN_ABS, Value: 0x02200000},
			{Name: "__snesds_heap_limit", Info: global, Section: elf.SHN_ABS, Value: 0x02300000},
		}
		for name, value := range facts {
			symbols = append(symbols, elf.Symbol{Name: name, Info: global, Section: elf.SHN_ABS, Value: uint64(value)})
		}
		for _, name := range functions {
			symbols = append(symbols, elf.Symbol{Name: name, Section: 1})
		}
		return symbols
	}
	paged := func(page, index int) map[string]int {
		return map[string]int{bootHeapROM + "page_bytes": page, bootHeapROM + "index_pages": index, bootHeapROM + "copies": 0}
	}
	type parts = map[string]int
	for _, tc := range []struct {
		name    string
		symbols []elf.Symbol
		rom     *romShape
		want    parts
		bounds  string
		unknown string
	}{
		{"page map", program(paged(2048, 0)), loads(4<<20, 0), parts{"page_map": 2056}, "", ""},
		{"page map without a ROM", program(paged(8192, 0)), nil, parts{"page_map": 520}, "page_map", "cart_ram"},
		{"index holds the map", program(paged(4096, 128)), loads(512<<10, 0), parts{}, "", ""},
		{"index too small", program(paged(4096, 128)), loads(1<<20, 0), parts{"page_map": 264}, "", ""},
		{"save RAM", program(paged(4096, 128)), loads(512<<10, 2048), parts{"cart_ram": 2056}, "", ""},
		{"declared save RAM", program(map[string]int{bootHeapPart + "cart_ram": 2056, bootHeapROM + "page_bytes": 4096, bootHeapROM + "index_pages": 1024}),
			nil, parts{"cart_ram": 2056}, "", ""},
		{"declared too little", program(map[string]int{bootHeapPart + "cart_ram": 2056, bootHeapROM + "page_bytes": 0}),
			loads(512<<10, 8192), parts{"cart_ram": 8200}, "", ""},
		{"port's save RAM", program(map[string]int{bootHeapPart + "game_sram": 2056, bootHeapROM + "page_bytes": 0}),
			loads(512<<10, 2048), parts{"game_sram": 2056}, "", ""},
		{"port's save RAM without a ROM", program(map[string]int{bootHeapPart + "game_sram": 2056, bootHeapROM + "page_bytes": 0}),
			nil, parts{"game_sram": 2056}, "", ""},
		{"port's save RAM too small", program(map[string]int{bootHeapPart + "sram": 2056, bootHeapROM + "page_bytes": 0}),
			loads(512<<10, 8192), parts{"sram": 8200}, "", ""},
		{"declared none", program(map[string]int{bootHeapPart + "cart_ram": 0, bootHeapROM + "page_bytes": 0}), nil, parts{"cart_ram": 0}, "", ""},
		{"none in the header", program(map[string]int{bootHeapROM + "page_bytes": 0}), loads(1<<20, 0), parts{}, "", ""},
		{"another allocation", program(map[string]int{bootHeapPart + "sram_copy": 2056, bootHeapROM + "page_bytes": 0}),
			loads(512<<10, 2048), parts{"sram_copy": 2056, "cart_ram": 2056}, "", ""},
		{"whole ROM", program(map[string]int{bootHeapROM + "page_bytes": 0, bootHeapROM + "copies": 3}), loads(256<<10, 0),
			parts{"rom_image": 3 * (256<<10 + 8)}, "", ""},
		{"whole ROM of unknown size", program(map[string]int{bootHeapROM + "page_bytes": 0, bootHeapROM + "copies": 3}), nil,
			parts{"rom_image": 4<<20 + 0x208 + 2*(4<<20+8)}, "rom_image", "cart_ram"},
		{"older link", program(nil), loads(1<<20, 0), parts{}, "", "page_map"},
		{"platform bounds", program(map[string]int{bootHeapExtra + "flashcart": 3152, bootHeapExtra + "launch_path": 1032, bootHeapROM + "page_bytes": 0}),
			loads(1<<20, 0), parts{"flashcart": 3152, "launch_path": 1032}, "flashcart launch_path", ""},
		{"page archive", program(paged(8192, 512), "SnesDs_OverlayLoadPage.lto_priv.0"), loads(1<<20, 0), parts{"page_archive": 616}, "", ""},
		{"page archive with an inlined loader", program(paged(8192, 512), codeCacheName+"s_cache"), loads(1<<20, 0), parts{"page_archive": 616}, "", ""},
		{"exceptions", program(paged(8192, 512), "_GLOBAL__sub_I__ZN9__gnu_cxx9__freeresEv"), loads(1<<20, 0), parts{"cxx_exceptions": 1096}, "", ""},
		{"DSP-1", program(paged(8192, 512), "cart_attach_dsp1_program.part.0"), loads(1<<20, 0), parts{"dsp1": 592}, "", ""},
		{"static DSP-1", program(paged(8192, 512), "cart_attach_dsp1_program", "_ZN12_GLOBAL__N_113nativeStorageE"), loads(1<<20, 0), parts{}, "", ""},
		{"DSP-1 firmware", program(paged(8192, 512), "cart_attach_dsp1"), loads(1<<20, 0), parts{"dsp1_interpreter": 592 + 10816}, "", ""},
		{"other names", program(paged(8192, 512), "SnesDs_OverlayLoadPages", "report_missing_dsp1"), loads(1<<20, 0), parts{}, "", ""},
	} {
		h, err := bootHeapOf(tc.symbols, tc.rom)
		if err != nil {
			t.Errorf("%s: %v", tc.name, err)
			continue
		}
		need := 0
		for name, bytes := range tc.want {
			need += bytes
			if !strings.Contains(h.table(), "\n  "+name+" ") && !strings.HasPrefix(h.table(), "  "+name+" ") {
				t.Errorf("%s: no line for %s in\n%s", tc.name, name, h.table())
			}
		}
		bounds := strings.Join(slices.Sorted(maps.Keys(h.Bounds)), " ")
		if !strings.Contains(h.table(), "not counted: files and storage that boot() keeps") {
			t.Errorf("%s: no hint for the port", tc.name)
		}
		delete(h.Unknown, "port")
		unknown := strings.Join(slices.Sorted(maps.Keys(h.Unknown)), " ")
		// Only save RAM that nothing states leaves the verdict open.
		if open := strings.Contains(unknown, "cart_ram"); open != slices.Equal(h.Provisional, []string{"cart_ram"}) ||
			open != strings.Contains(h.table(), "provisional, without cart_ram") {
			t.Errorf("%s: provisional %v in\n%s", tc.name, h.Provisional, h.table())
		}
		if !maps.Equal(h.Parts, tc.want) || h.Need != need || bounds != tc.bounds || unknown != tc.unknown {
			t.Errorf("%s: need %d %v, bounds %q, unknown %q", tc.name, h.Need, h.Parts, bounds, unknown)
		}
	}
}

// Without the ROM the check counts the largest page map and leaves out the
// save RAM. With it the verdict is final, and names the save RAM if that is why.
func TestBootHeapWithoutROM(t *testing.T) {
	global := elf.ST_INFO(elf.STB_GLOBAL, elf.STT_NOTYPE)
	const (
		big   = 520 // page map of 4 MiB
		small = 136 // and of 1 MiB
		stop  = "It would stop at boot"
		cause = "The cause is the save RAM"
	)
	for _, tc := range []struct {
		free     int
		declared int
		rom      *romShape
		want     []string
		not      string
	}{
		{1000 + big, -1, nil, nil, ""},
		{1000 + big - 1, -1, nil, []string{"SNESDS_ROM_FILE", "may need up to 1520"}, stop},
		{1000, -1, nil, []string{"SNESDS_ROM_FILE"}, stop},
		{999, -1, nil, []string{stop}, cause},
		{1000 + small + 2056, -1, loads(1<<20, 2048), nil, ""},
		{1000 + small + 2055, -1, loads(1<<20, 2048), []string{stop, cause, " 2056 bytes more", "Free 1 bytes"}, ""},
		{1000 + small, -1, loads(1<<20, 2048), []string{stop, cause}, ""},
		{1000 + small - 1, -1, loads(1<<20, 2048), []string{stop}, cause},
		{1000 + small + 2056, 2056, loads(1<<20, 8192), []string{stop, cause, " 6144 bytes more"}, ""},
		{1000 + small + 2055, 2056, loads(1<<20, 2048), []string{stop}, cause},
	} {
		symbols := []elf.Symbol{
			{Name: "__end__", Info: global, Section: elf.SHN_ABS, Value: uint64(0x02300000 - tc.free)},
			{Name: bootHeapLimit, Info: global, Section: elf.SHN_ABS, Value: 0x02300000},
			{Name: bootHeapPart + "runtime", Info: global, Section: elf.SHN_ABS, Value: 1000},
			{Name: bootHeapROM + "page_bytes", Info: global, Section: elf.SHN_ABS, Value: 8192},
		}
		if tc.declared >= 0 {
			symbols = append(symbols, elf.Symbol{Name: bootHeapPart + "game_sram", Info: global, Section: elf.SHN_ABS, Value: uint64(tc.declared)})
		}
		h, err := bootHeapOf(symbols, tc.rom)
		if err != nil {
			t.Fatal(err)
		}
		err = h.check()
		text := fmt.Sprint(err)
		if (err == nil) != (tc.want == nil) || tc.not != "" && strings.Contains(text, tc.not) || tc.rom != nil && h.Assumed != 0 {
			t.Errorf("%+v: %v, assumed %d", tc, err, h.Assumed)
		}
		for _, want := range tc.want {
			if !strings.Contains(text, want) {
				t.Errorf("%+v: no %q in %v", tc, want, err)
			}
		}
	}
}

// What a missing ROM leaves open moves no code.
func TestFitPlanWithoutROM(t *testing.T) {
	objcopy, err := exec.LookPath("arm-none-eabi-objcopy")
	if err != nil {
		t.Skip("arm-none-eabi-objcopy not found")
	}
	l, args := fitExample(t)
	budget := func(free, page, sram, reserve int) *int {
		t.Helper()
		program := l.path("heap.elf")
		add := []string{"--strip-symbol=__end__"}
		for name, value := range map[string]int{"__end__": 0x02300000 - free, bootHeapLimit: 0x02300000, bootHeapPart + "runtime": 1000,
			bootHeapROM + "page_bytes": page, bootHeapPart + "cart_ram": sram, heapReserved + "scratch": reserve} {
			if value >= 0 {
				add = append(add, "--add-symbol", name+"="+strconv.Itoa(value)+",global")
			}
		}
		if b, err := exec.Command(objcopy, append(add, args[slices.Index(args, "--elf")+1], program)...).CombinedOutput(); err != nil {
			t.Fatalf("%v\n%s", err, b)
		}
		with := slices.Clone(args)
		with[slices.Index(with, "--elf")+1] = program
		text, err := captured(t, func() error { return fit(with) })
		var plan fitPlan
		if err != nil || json.Unmarshal([]byte(text), &plan) != nil || plan.BootHeap == nil {
			t.Fatalf("%v: %s", err, text)
		}
		return plan.PromoteBudget
	}
	if got := budget(1000, 8192, -1, 0); got != nil {
		t.Errorf("unknown ROM: budget %d", *got)
	}
	// Nor does what the program report says about it. An older compiler says nothing.
	report := args[slices.Index(args, "--report")+1]
	text := contents(t, report)
	l.write("program.json", strings.Replace(text, `"version": 1,`, `"version": 1, "rom": {"raw_sha256": "", "loading": {"file_bytes": 1048576, "payload_bytes": 1048576, "image_bytes": 1048576, "save_ram_bytes": 2048}},`, 1))
	if got := budget(1000, 8192, -1, 0); got != nil || contents(t, report) == text {
		t.Errorf("a report with the ROM: budget %d", *got)
	}
	// Two ROMs cannot both be the program's, so nothing is planned.
	l.write("game.sfc", string(testROM(1<<20, 2, 1)))
	l.write("program.json", strings.Replace(text, `"version": 1,`, `"version": 1, "rom": {"raw_sha256": "`+hashOf(nil)+`", "sha256": "`+hashOf(nil)+`"},`, 1))
	os.Remove(l.path("pages.json"))
	out, err := captured(t, func() error { return fit(append(slices.Clone(args), "--rom", l.path("game.sfc"))) })
	if _, missing := os.Stat(l.path("pages.json")); err == nil || !strings.Contains(err.Error(), "program.json has the ROM with SHA-256") || missing == nil {
		t.Errorf("two ROMs: %v\n%s", err, out)
	}
	l.write("program.json", text)
	if got := budget(1000, 8192, 2056, 0); got == nil {
		t.Error("declared save RAM does not fit, but no budget")
	}
	if got := budget(1000, 8192, -1, 2056); got == nil {
		t.Error("the port's reserve does not fit, but no budget")
	}
}

// heapSource compiles arm9/boot_heap.c with stand-ins for the runtime's
// structs, and returns the object with what the compiler printed.
func heapSource(t *testing.T) func(flags string) (string, string, error) {
	t.Helper()
	gcc, err := exec.LookPath("arm-none-eabi-gcc")
	if err != nil {
		t.Skip("arm-none-eabi-gcc not found")
	}
	root, err := filepath.Abs("../..")
	if err != nil {
		t.Fatal(err)
	}
	dir := t.TempDir()
	write := func(name, text string) {
		path := filepath.Join(dir, name)
		if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(path, []byte(text), 0o644); err != nil {
			t.Fatal(err)
		}
	}
	write("snesrecomp/game.h", "#pragma once\ntypedef struct RtlGameModule RtlGameModule;\ntypedef struct CpuState CpuState;\n")
	write("snes/rom.h", "typedef struct SrRomInfo SrRomInfo;\n")
	for file, name := range map[string]string{"apu": "Apu", "cart": "Cart", "cpu": "Cpu", "dma": "Dma", "dsp": "Dsp",
		"dsp_shadow": "DspShadow", "ppu": "Ppu", "snes": "Snes", "spc": "Spc"} {
		write("snes/"+file+".h", "typedef struct "+name+" { char bytes[100]; } "+name+";\n")
	}
	return func(flags string) (string, string, error) {
		out := filepath.Join(dir, "heap.o")
		args := []string{"-mthumb", "-mcpu=arm946e-s+nofp", "-std=gnu23", "-Os", "-Wall", "-Werror", "-DSNESDS_STOCK_RAM=1",
			"-I" + dir, "-I" + root + "/include", "-I" + root + "/arm9"}
		args = append(append(args, strings.Fields(flags)...), "-c", root+"/arm9/boot_heap.c", "-o", out)
		b, err := exec.Command(gcc, args...).CombinedOutput()
		return out, string(b), err
	}
}

func TestBootHeapSource(t *testing.T) {
	compile := heapSource(t)
	base := map[string]int{"runtime": 9 * 104, "dsp_accuracy": 7744, "platform": 992, "flashcart": 560 + 2056 + 536,
		"launch_path": 1032, "malloc": 55, "page_map": 512, "cart_ram": 2056}
	for _, tc := range []struct {
		name, flags string
		want        map[string]int
		reader      string
	}{
		{"paged", "-DSNESDS_ROM_PAGING=1", map[string]int{"page_map": 136}, ""},
		{"small pages", "-DSNESDS_ROM_PAGING=1 -DSNESDS_ROM_PAGE_BYTES=2048", map[string]int{"page_map": 520}, ""},
		{"hybrid pages", "-DSNESDS_ROM_PAGING=1 -DSNESDS_STOCK_PACKED_IR=1 -DSNESDS_STOCK_HYBRID_IR=1 -DSNESDS_STOCK_ROM_CACHE2_SIZE=0",
			map[string]int{"page_map": 264, "packed_ir": 24 + 592 + 16}, "SnesDs_PrepareRecords"},
		{"index", "-DSNESDS_ROM_PAGING=1 -DSNESDS_DTCM_ROM_INDEX=128", map[string]int{"page_map": 0}, ""},
		{"packed", "-DSNESDS_ROM_PAGING=1 -DSNESDS_STOCK_PACKED_IR=1", map[string]int{"page_map": 136, "packed_ir": 632}, "SnesDs_RunRecord.lto_priv.0"},
		{"trace", "-DSNESDS_ROM_PAGING=1 -DSNESDS_HW_TRACE=1", map[string]int{"page_map": 136, "trace_file": 560 + 520 + 592}, ""},
		{"resident", "", map[string]int{"page_map": 0, "rom_image": 3 * (1<<20 + 8)}, ""},
		{"shadow", "-DSNESDS_ROM_SHADOW=1", map[string]int{"page_map": 136, "rom_shadow": 16, "rom_image": 3 * (1<<20 + 8)}, ""},
		{"packed, reader inlined", "-DSNESDS_ROM_PAGING=1 -DSNESDS_STOCK_PACKED_IR=1", map[string]int{"page_map": 136, "packed_ir": 632}, "ReadRecords"},
		{"packed, all in RAM", "-DSNESDS_ROM_PAGING=1 -DSNESDS_STOCK_PACKED_IR=1", map[string]int{"page_map": 136}, "OtherRunRecord"},
		{"no records", "-DSNESDS_ROM_PAGING=1", map[string]int{"page_map": 136}, "SnesDs_RunRecord"},
	} {
		out, log, err := compile(tc.flags)
		if err != nil {
			t.Fatalf("%s: %v\n%s", tc.name, err, log)
		}
		f, err := elf.Open(out)
		if err != nil {
			t.Fatal(err)
		}
		symbols, err := f.Symbols()
		for _, s := range f.Sections {
			if s.Flags&elf.SHF_ALLOC != 0 && s.Size != 0 {
				t.Errorf("%s: %s takes %d bytes", tc.name, s.Name, s.Size)
			}
		}
		f.Close()
		if err != nil {
			t.Fatal(err)
		}
		symbols = append(symbols, elf.Symbol{Name: "__end__", Value: 0x02200000}, elf.Symbol{Name: "SnesDs_PrepareRecords", Section: elf.SHN_UNDEF})
		if tc.reader != "" {
			symbols = append(symbols, elf.Symbol{Name: tc.reader, Section: 1})
		}
		h, err := bootHeapOf(symbols, loads(1<<20, 2048))
		if err != nil {
			t.Fatal(err)
		}
		want := maps.Clone(base)
		maps.Copy(want, tc.want)
		maps.DeleteFunc(want, func(_ string, n int) bool { return n == 0 })
		if !maps.Equal(h.Parts, want) {
			t.Errorf("%s: %v, want %v", tc.name, h.Parts, want)
		}
		// Older ports place sections by the sum of these, so a new part must not join.
		placed := 0
		for _, s := range symbols {
			if strings.HasPrefix(s.Name, bootHeapPart) {
				placed += int(s.Value)
			}
		}
		if placed != 9*104+7744+992+55 {
			t.Errorf("%s: ports see %d bytes", tc.name, placed)
		}
	}
}

// Everything between the heap and the end of main memory has an owner, but for
// what a port takes from the ROM pages. Only the code area is for code pages.
func TestFixedMemory(t *testing.T) {
	compile := heapSource(t)
	type area struct{ start, end int }
	const paged, packed, code = "-DSNESDS_ROM_PAGING=1 ", "-DSNESDS_STOCK_PACKED_IR=1 ", "-DSNESDS_STOCK_NATIVE_CODE_CACHE=1 -DSNESDS_STOCK_NATIVE_CODE_SLOTS="
	for flags, free := range map[string][]area{
		paged:                   nil,
		"-DSNESDS_ROM_SHADOW=1": nil,
		"":                      {{0x022fe000, 0x0233e000}, {0x023a0000, 0x023e0000}}, // no pager
		paged + code + "2":      nil,
		paged + code + "3":      nil,
		paged + code + "6":      nil,
		paged + packed:          nil,
		paged + packed + "-DSNESDS_STOCK_ROM_CACHE2_SIZE=0":                                  nil,
		paged + packed + "-DSNESDS_STOCK_RESIDENT_IR=1":                                      nil,
		paged + packed + "-DSNESDS_STOCK_HYBRID_IR=1":                                        nil,
		paged + packed + "-DSNESDS_STOCK_HYBRID_IR=1 -DSNESDS_STOCK_HYBRID_IR_VIDEO_STAGE=1": nil,
		paged + "-DSNESDS_STOCK_HYBRID_IR=1":                                                 nil, // records that nothing uses
		paged + "-DSNESDS_STOCK_RASTER_RESERVE=1":                                            nil,
		paged + "-DSNESDS_ROM_PRIMARY_BYTES=65536 -DSNESDS_ROM_SECONDARY_BYTES=8192":         {{0x02300000, 0x0233e000}, {0x023b0000, 0x023e0000}},
		// What is left of a run behind its last whole page stays unused.
		paged + "-DSNESDS_ROM_PAGE_BYTES=32768 " + code + "3": {{0x023c8000, 0x023cc000}},
		paged + "-DSNESDS_STOCK_ROM_CACHE2_SIZE=36864":        {{0x0233d000, 0x0233e000}},
	} {
		out, log, err := compile(flags)
		if err != nil {
			t.Fatalf("%s: %v\n%s", flags, err, log)
		}
		f, err := elf.Open(out)
		if err != nil {
			t.Fatal(err)
		}
		symbols, err := f.Symbols()
		if err != nil {
			t.Fatal(err)
		}
		m := codeMemoryOf(f, symbols)
		f.Close()
		if !m.fixed || len(m.caches) != 0 {
			t.Fatalf("%s: %+v", flags, m)
		}
		h, err := bootHeapOf(append(symbols, elf.Symbol{Name: "__end__", Value: 0x02200000}), nil)
		if err != nil || h == nil {
			t.Fatalf("%s: %+v, %v", flags, h, err)
		}
		if err := m.check(h); err != nil {
			t.Errorf("%s: %v", flags, err)
		}
		_, slots, on := strings.Cut(flags, code)
		if start := map[string]int{"2": 0x023d0000, "3": 0x023cc000, "6": 0x023b8000}[slots]; len(m.areas) != 0 != on ||
			on && m.areas[0] != (namedMemory{name: "stock", start: start, end: 0x023e0000, absolute: true}) {
			t.Errorf("%s: for code pages %+v", flags, m.areas)
		}
		taken := append(m.taken, m.areas...)
		slices.SortFunc(taken, func(a, b namedMemory) int { return a.start - b.start })
		var gaps []area
		at := h.limit
		for _, m := range taken {
			if m.start < at || m.object {
				t.Errorf("%s: %+v overlaps what is before it, up to %#x", flags, m, at)
			}
			if m.start > at {
				gaps = append(gaps, area{at, m.start})
			}
			at = m.end
		}
		if at != mainRAMEnd || !slices.Equal(gaps, free) {
			t.Errorf("%s: free are %#x, up to %#x, want %#x\n%+v", flags, gaps, at, free, taken)
		}
	}
}

// The declarations a port writes, for save RAM and for files it keeps open.
func TestBootHeapDeclarations(t *testing.T) {
	gcc, err := exec.LookPath("arm-none-eabi-gcc")
	if err != nil {
		t.Skip("arm-none-eabi-gcc not found")
	}
	dir := t.TempDir()
	for name, text := range map[string]string{
		"snesrecomp/game.h": "typedef struct RtlGameModule RtlGameModule;\ntypedef struct CpuState CpuState;\n",
		"port.c": "#include \"snesds.h\"\nSNESDS_BOOT_HEAP(assets, 2u * SNESDS_HEAP_FAT_OPEN);\n" +
			"SNESDS_BOOT_HEAP(log, SNESDS_HEAP_NITRO_OPEN + SNESDS_HEAP_FILE);\nSNESDS_BOOT_CART_RAM(SRAM);\n",
	} {
		if err := os.MkdirAll(filepath.Dir(filepath.Join(dir, name)), 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(dir, name), []byte(text), 0o644); err != nil {
			t.Fatal(err)
		}
	}
	for sram, chunk := range map[string]int{"0": 0, "2048": 2056} {
		out := filepath.Join(dir, "port.o")
		if b, err := exec.Command(gcc, "-mthumb", "-mcpu=arm946e-s+nofp", "-std=gnu23", "-Os", "-Wall", "-Werror", "-DSRAM="+sram,
			"-I"+dir, "-I../../include", "-c", filepath.Join(dir, "port.c"), "-o", out).CombinedOutput(); err != nil {
			t.Fatalf("%v\n%s", err, b)
		}
		f, err := elf.Open(out)
		if err != nil {
			t.Fatal(err)
		}
		symbols, err := f.Symbols()
		f.Close()
		if err != nil {
			t.Fatal(err)
		}
		global := elf.ST_INFO(elf.STB_GLOBAL, elf.STT_NOTYPE)
		symbols = append(symbols, elf.Symbol{Name: "__end__"}, elf.Symbol{Name: bootHeapLimit, Info: global, Section: elf.SHN_ABS, Value: 1 << 20})
		h, err := bootHeapOf(symbols, nil)
		if want := map[string]int{"assets": 1120, "log": 616, "cart_ram": chunk}; err != nil || !maps.Equal(h.Parts, want) {
			t.Errorf("SRAM %s: %+v, %v", sram, h, err)
		}
	}
}

// Packaging checks the program against the ROM that goes into the cartridge.
func TestPackCartridgeBootHeap(t *testing.T) {
	as, err := exec.LookPath("arm-none-eabi-as")
	if err != nil {
		t.Skip("arm-none-eabi-as not found")
	}
	root, err := filepath.Abs("../..")
	if err != nil {
		t.Fatal(err)
	}
	dir := t.TempDir()
	path := func(name string) string { return filepath.Join(dir, name) }
	// 1 MiB in 8 KiB pages needs 136 bytes, and 2 KiB of save RAM 2,056.
	source := ".macro abs name, value\n.global \\name\n.set \\name, \\value\n.endm\nabs __end__, 0x02200000\n" +
		"abs __snesds_heap_limit, 0x02300000\nabs __snesds_heap_rom_page_bytes, 8192\n" +
		"abs __snesds_boot_heap_runtime, 0x100000 - 2192\n"
	for name, text := range map[string]string{"game.s": source, "nitrofs/other": "", "blocksds/tools/ndstool/ndstool": "#!/bin/sh\n: > \"$2\"\n",
		"tool": "#!/bin/sh\nexec " + os.Args[0] + " -test.run='^TestBootHeapHelper$' -- \"$@\"\n"} {
		if err := os.MkdirAll(filepath.Dir(path(name)), 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(path(name), []byte(text), 0o755); err != nil {
			t.Fatal(err)
		}
	}
	if b, err := exec.Command(as, path("game.s"), "-o", path("game.elf")).CombinedOutput(); err != nil {
		t.Fatalf("%v\n%s", err, b)
	}
	const saveRAM = "The cause is the save RAM"
	for _, tc := range []struct {
		name string
		rom  []byte
		want string // empty if it makes a cartridge
	}{
		{"no ROM", nil, "did not write down which ROM"},
		{"exact", testROM(1<<20, 2, 1), ""},
		{"more save RAM", testROM(1<<20, 2, 2), saveRAM},
		{"larger ROM", testROM(2<<20, 2, 1), saveRAM},
	} {
		os.Remove(path("out.nds"))
		if tc.rom != nil {
			if err := os.WriteFile(path("nitrofs/rom.sfc"), tc.rom, 0o644); err != nil {
				t.Fatal(err)
			}
		}
		cmd := exec.Command("sh", root+"/tools/pack_cartridge.sh", "out.nds", "game.elf", "arm7.elf", "nitrofs")
		cmd.Dir = dir
		cmd.Env = append(os.Environ(), "SNESDS_BOOT_HEAP_HELPER=1", "SNESDS_TOOL="+path("tool"), "BLOCKSDS="+path("blocksds"))
		out, err := cmd.CombinedOutput()
		_, packed := os.Stat(path("out.nds"))
		// A refusal comes with the parts, and says when the save RAM is why.
		if report := string(out); !strings.Contains(report, "\n  cart_ram ") || !strings.Contains(report, "\n  modeled margin ") ||
			!strings.Contains(report, tc.want) || strings.Contains(report, saveRAM) != (tc.want == saveRAM) ||
			strings.Contains(report, "It would stop at boot") != (tc.want == saveRAM) {
			t.Errorf("%s: report\n%s", tc.name, out)
		}
		if ok := tc.want == ""; (err == nil) != ok || (packed == nil) != ok {
			t.Errorf("%s: %v, packed %v\n%s", tc.name, err, packed == nil, out)
		}
	}
}

// TestBootHeapHelper is the tool that the packaging tests run.
func TestBootHeapHelper(t *testing.T) {
	if os.Getenv("SNESDS_BOOT_HEAP_HELPER") == "" {
		t.Skip("only for the packaging tests")
	}
	if err := run(os.Args[slices.Index(os.Args, "--")+1:]); err != nil {
		t.Fatal(err)
	}
}
