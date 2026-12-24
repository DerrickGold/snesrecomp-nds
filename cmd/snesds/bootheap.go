package main

import (
	"cmp"
	"debug/elf"
	"errors"
	"fmt"
	"maps"
	"slices"
	"strings"
)

// bootHeap compares the heap a stock-RAM program leaves with the heap it
// needs before the game starts. arm9/boot_heap.c and ports publish both as
// absolute symbols: the heap runs from __end__ to __snesds_heap_limit, and
// every __snesds_boot_heap_<part> and __snesds_heap_extra_<part> adds bytes
// to the need. Further parts
// follow from linked functions and from the cartridge.
type bootHeap struct {
	Free  int            `json:"free"`
	Need  int            `json:"need"`
	Parts map[string]int `json:"parts"`
	// Bounds says which parts are upper bounds, and Unknown which allocations
	// the need leaves out.
	Bounds  map[string]string `json:"bounds,omitempty"`
	Unknown map[string]string `json:"unknown,omitempty"`
	// Assumed is what stands in for a ROM that was not given.
	Assumed int `json:"assumed,omitempty"`
	// Provisional lists the parts of Unknown that the ROM decides. With one,
	// a program that passes may still be too large for its cartridge.
	Provisional []string `json:"provisional,omitempty"`
	// Refused says why the program would not load this ROM, whatever fits.
	Refused string `json:"refused,omitempty"`
	// Conflict says why the ROM is not the one that the code was made from.
	Conflict string `json:"conflict,omitempty"`
	// Reserves is what the port keeps on top of Need, and Available what the
	// model leaves for more code or data. It is not free memory: the need
	// holds bounds that a run may not use, such as EmulatorUnused.
	Reserves       map[string]heapReserve `json:"reserves,omitempty"`
	Reserve        int                    `json:"reserve"`
	Margin         int                    `json:"modeled_margin"` // Free - Need
	Available      int                    `json:"available"`      // Margin - Reserve
	EmulatorUnused map[string]int         `json:"emulator_unused,omitempty"`

	limit   int
	saveRAM int // bytes that only the ROM's header asked for
}

const (
	bootHeapPart  = "__snesds_boot_heap_"
	bootHeapExtra = "__snesds_heap_extra_" // parts that ports do not add up
	bootHeapLimit = "__snesds_heap_limit"
	bootHeapROM   = "__snesds_heap_rom_"
	heapReserved  = "__snesds_heap_reserve_"
	// One "tag: purpose" string for each reserve, in no segment.
	reserveSection = ".snesds_heap_reserve"
	// The most that LoROM or HiROM, the runtime's two mappings, can address.
	largestROM = 4 << 20
)

// cartRAM says whether a declared part is the cartridge's save RAM, which the
// runtime allocates once. The names are a convention (TOOLS.md "Boot heap").
func cartRAM(part string) bool {
	return part == "cart_ram" || part == "sram" || strings.HasSuffix(part, "_sram")
}

// linkedHeap lists allocations of functions that only some programs link.
// unless names a symbol whose static storage replaces the allocation. A
// declaration proves a function that link time optimization has inlined.
var linkedHeap = []struct {
	part, function, declaration, unless string
	bytes                               int
}{
	// overlay.c keeps nitro:/pages.bin open.
	{"page_archive", "SnesDs_OverlayLoadPage", codeCacheName, "", heapChunk(16) + heapChunk(588)},
	// libstdc++ reserves its emergency exception pool before main.
	{"cxx_exceptions", "_GLOBAL__sub_I__ZN9__gnu_cxx9__freeresEv", "", "", heapChunk(1088)},
	// dsp1.cpp: the device, and the interpreter when firmware is supplied.
	{"dsp1", "cart_attach_dsp1_program", "", "nativeStorage", heapChunk(584)},
	{"dsp1_interpreter", "cart_attach_dsp1", "", "", heapChunk(584) + heapChunk(10808)},
}

// reachedHeap lists declared parts that a build option alone does not prove.
// They count if any of the functions is linked. A reader has several, because
// link time optimization can inline one with a single caller.
var reachedHeap = map[string][]string{
	// packed_records.c. A port may keep the records in RAM instead.
	"packed_ir": {"SnesDs_PrepareRecords", "SnesDs_RunRecord", "ReadRecords"},
}

// linksAny reports whether the program has one of the functions or variables.
func linksAny(symbols []elf.Symbol, functions ...string) bool {
	return slices.ContainsFunc(symbols, func(s elf.Symbol) bool {
		// The compiler may have split or renamed the function.
		name, _, _ := strings.Cut(s.Name, ".")
		return s.Section != elf.SHN_UNDEF && slices.Contains(functions, name)
	})
}

// heapChunk is SNESDS_HEAP_CHUNK in snesds.h.
func heapChunk(n int) int { return max(16, (n+11)&^7) }

// linkedProgram is a program with the ROM that it starts with.
type linkedProgram struct {
	path  string
	layer bool // it runs the layer, which opens the cartridge's files first
	// heap is nil for a program without a heap limit, such as one built for
	// the 32 MB layout, whose heap does not follow the link.
	heap     *bootHeap
	regions  []memoryRegion
	code     programROM
	named    *namedROMs
	conflict string // also in heap
	pages    codeMemory
}

// check fails for a program with a heap to check that would not run with its
// ROM and its code pages.
func (p *linkedProgram) check() error {
	if err := p.heap.check(); err != nil {
		return err
	}
	return p.pages.check(p.heap)
}

func readProgram(path string, sources romSources) (*linkedProgram, error) {
	named, err := sources.read()
	if err != nil {
		return nil, err
	}
	f, err := elf.Open(path)
	if err != nil {
		return nil, err
	}
	defer f.Close()
	symbols, err := programSymbols(f, path)
	if err != nil {
		return nil, err
	}
	p := &linkedProgram{path: path, named: named, layer: linksAny(symbols, "SnesDs_Run")}
	if p.code, err = programROMOf(f, symbols); err != nil {
		return nil, fmt.Errorf("%s: %w", path, err)
	}
	p.conflict = p.code.contradiction(named)
	h, err := bootHeapOf(symbols, p.code.shape(named))
	if err != nil {
		return nil, fmt.Errorf("%s: %w", path, err)
	}
	if h == nil {
		return p, nil
	}
	h.Conflict = p.conflict
	p.pages = codeMemoryOf(f, symbols)
	if notes := f.Section(reserveSection); notes != nil {
		data, err := notes.Data()
		if err != nil {
			return nil, fmt.Errorf("%s: %w", path, err)
		}
		for _, note := range strings.Split(string(data), "\x00") {
			tag, purpose, _ := strings.Cut(note, ": ")
			if r, ok := h.Reserves[tag]; ok {
				r.Purpose = purpose
				h.Reserves[tag] = r
			}
		}
	}
	p.heap, p.regions = h, memoryRegions(symbols, h)
	return p, nil
}

// programSymbols fails for a stripped program. Nothing about its heap or
// how it was linked is known, so it must not pass for one without a limit.
func programSymbols(f *elf.File, path string) ([]elf.Symbol, error) {
	symbols, err := f.Symbols()
	if errors.Is(err, elf.ErrNoSymbols) {
		return nil, fmt.Errorf("%s has no symbol table. Use the program as linked, not a stripped one", path)
	}
	if err != nil {
		return nil, fmt.Errorf("%s: %w", path, err)
	}
	return symbols, nil
}

func bootHeapOf(symbols []elf.Symbol, rom *romShape) (*bootHeap, error) {
	h := bootHeap{Parts: map[string]int{}, Bounds: map[string]string{}, Unknown: map[string]string{}, Reserves: map[string]heapReserve{}, EmulatorUnused: map[string]int{}}
	limit, end := false, -1
	facts := map[string]int{}
	for _, s := range symbols {
		switch {
		case s.Name == "__end__":
			end = int(s.Value)
		case s.Section != elf.SHN_ABS || elf.ST_BIND(s.Info) != elf.STB_GLOBAL:
		case s.Name == bootHeapLimit:
			limit, h.limit = true, int(s.Value)
		case strings.HasPrefix(s.Name, bootHeapROM):
			facts[s.Name[len(bootHeapROM):]] = int(s.Value)
		case strings.HasPrefix(s.Name, heapReserved):
			h.Reserves[s.Name[len(heapReserved):]] = heapReserve{Bytes: int(s.Value)}
			h.Reserve += int(s.Value)
		case strings.HasPrefix(s.Name, bootHeapExtra):
			h.Parts[s.Name[len(bootHeapExtra):]] = int(s.Value)
		case strings.HasPrefix(s.Name, bootHeapPart) && len(s.Name) > len(bootHeapPart):
			h.Parts[s.Name[len(bootHeapPart):]] = int(s.Value)
		}
	}
	switch {
	case !limit && len(h.Parts)+len(h.Reserves) != 0:
		return nil, fmt.Errorf("boot heap parts without %s", bootHeapLimit)
	case !limit:
		return nil, nil
	case end < 0:
		return nil, fmt.Errorf("no __end__ to start the heap")
	}
	for part, functions := range reachedHeap {
		if !linksAny(symbols, functions...) {
			delete(h.Parts, part)
		}
	}
	for _, l := range linkedHeap {
		static := l.unless != "" && slices.ContainsFunc(symbols, func(s elf.Symbol) bool { return strings.Contains(s.Name, l.unless) })
		declared := l.declaration != "" && slices.ContainsFunc(symbols, func(s elf.Symbol) bool { return strings.HasPrefix(s.Name, l.declaration) })
		if !static && (declared || linksAny(symbols, l.function)) {
			h.Parts[l.part] = l.bytes
		}
	}
	h.addCartridge(facts, rom)
	h.Unknown["port"] = "files and storage that boot() keeps, unless declared with SNESDS_BOOT_HEAP (snesds.h)"
	for _, bytes := range h.Parts {
		h.Need += bytes
	}
	h.Free = h.limit - end
	for part, why := range map[string]string{
		"flashcart":   "started from a flashcart with fragmented files",
		"launch_path": "longest path",
	} {
		if bytes, ok := h.Parts[part]; ok {
			h.Bounds[part] = why
			h.EmulatorUnused[part] = bytes
		}
	}
	h.Margin = h.Free - h.Need
	h.Available = h.Margin - h.Reserve
	return &h, nil
}

// addCartridge counts what follows from the ROM's size and header.
func (h *bootHeap) addCartridge(facts map[string]int, rom *romShape) {
	size, ram := romShape{File: largestROM + copierHeader, Payload: largestROM, Image: largestROM}, 0
	if rom != nil {
		size = *rom
		if rom.RAM > 0 {
			ram = heapChunk(rom.RAM)
		}
	}
	// The port's own line replaces this one. It may not declare too little.
	part, declared := "cart_ram", 0
	for _, name := range slices.Sorted(maps.Keys(h.Parts)) {
		if cartRAM(name) {
			part, declared = name, declared+1
			ram -= h.Parts[name]
		}
	}
	switch {
	case ram > 0:
		h.Parts[part] += ram
		h.saveRAM = ram
	case rom == nil && declared == 0:
		h.Unknown[part] = "the cartridge's save RAM. " + olderCode + ". To count it here, give the ROM (--rom, SNESDS_ROM_FILE) or declare it with SNESDS_BOOT_CART_RAM(bytes)"
		h.Provisional = append(h.Provisional, part)
	}
	page, ok := facts["page_bytes"]
	if !ok {
		h.Unknown["page_map"] = "linked with an older arm9/boot_heap.c"
		return
	}
	// rom_shadow.c reads the payload in place, so it takes none that
	// sr_rom_prepare would have to mirror.
	if page > 0 && (size.Payload != size.Image || size.Payload%page != 0) {
		h.Refused = fmt.Sprintf("the program reads its ROM in pages of %d bytes and refuses one of %d. The size has to be a power of two and at least one page", page, size.Payload)
	}
	if page > 0 && size.Payload/page > facts["index_pages"] {
		h.Parts["page_map"] = heapChunk(size.Payload / page)
		if rom == nil {
			h.assume("page_map", h.Parts["page_map"], "4 MiB ROM, give --rom")
		}
	}
	// The first copy is the file as stored. The others are sr_rom_prepare's
	// image and the cart's.
	if copies := facts["copies"]; copies > 0 {
		h.Parts["rom_image"] = heapChunk(size.File) + (copies-1)*heapChunk(size.Image)
		if rom == nil {
			h.assume("rom_image", h.Parts["rom_image"], "4 MiB ROM, give --rom")
		}
	}
}

// assume counts the most that a cartridge can need.
func (h *bootHeap) assume(part string, bytes int, why string) {
	h.Parts[part], h.Bounds[part] = bytes, why
	h.Assumed += bytes
}

// table has one line per allocation class, largest first.
func (h *bootHeap) table() string {
	names := slices.SortedFunc(maps.Keys(h.Parts), func(a, b string) int {
		return cmp.Or(h.Parts[b]-h.Parts[a], strings.Compare(a, b))
	})
	var out strings.Builder
	line := func(name string, bytes any, note string) {
		if note != "" {
			note = "  " + note
		}
		fmt.Fprintf(&out, "  %-18s %8v%s\n", name, bytes, note)
	}
	for _, name := range names {
		note := h.Bounds[name]
		if note != "" {
			note = "at most: " + note
		}
		line(name, h.Parts[name], note)
	}
	for _, name := range slices.Sorted(maps.Keys(h.Unknown)) {
		line(name, "?", "not counted: "+h.Unknown[name])
	}
	for _, why := range []string{h.Conflict, h.Refused} {
		if why != "" {
			line("ROM", "!", why)
		}
	}
	line("modeled need", h.Need, "")
	line("heap", h.Free, "from the program's end to the limit, before any allocation")
	note := ""
	if len(h.Provisional) != 0 {
		note = "provisional, without " + strings.Join(h.Provisional, ", ")
	}
	unused := 0
	for _, bytes := range h.EmulatorUnused {
		unused += bytes
	}
	if note != "" {
		note += "; "
	}
	note += "not free memory"
	if unused != 0 {
		note += fmt.Sprintf(": an emulator boot does not use %d of the need (%s)", unused, strings.Join(slices.Sorted(maps.Keys(h.EmulatorUnused)), ", "))
	}
	line("modeled margin", h.Margin, note)
	for _, name := range slices.Sorted(maps.Keys(h.Reserves)) {
		line(name, h.Reserves[name].Bytes, "reserve: "+cmp.Or(h.Reserves[name].Purpose, "no purpose recorded"))
	}
	if len(h.Reserves) != 0 {
		line("available", h.Available, "after the reserves")
	}
	return out.String()
}

// planned is the need to plan code with, without the port's reserves. The check asks for the ROM if the
// rest matters, so that a cartridge that may not exist moves no code.
func (h *bootHeap) planned() int { return h.Need - h.Assumed }

// check fails for a program that would stop before the game starts.
func (h *bootHeap) check() error {
	if h.Conflict != "" {
		return errors.New(h.Conflict) // figures for the wrong ROM would name the wrong cause
	}
	if h.Refused != "" {
		return fmt.Errorf("%s. It would stop at boot", h.Refused)
	}
	margin := h.Free - h.Need
	left := margin - h.Reserve
	if left >= 0 {
		return nil
	}
	if margin >= 0 {
		return fmt.Errorf("the program leaves %d bytes after the modeled boot heap, but the port reserves %d (%s). Short by %d bytes",
			margin, h.Reserve, strings.Join(slices.Sorted(maps.Keys(h.Reserves)), ", "), -left)
	}
	if h.Free >= h.planned() {
		return fmt.Errorf("the program leaves %d bytes of heap below %#x and may need up to %d before the game starts, %d of them for a cartridge of unknown size. Short by %d bytes. "+
			olderCode+", or give the ROM (--rom, SNESDS_ROM_FILE)", h.Free, h.limit, h.Need, h.Assumed, -margin)
	}
	cause := ""
	if h.Free >= h.Need-h.saveRAM {
		cause = fmt.Sprintf("The cause is the save RAM in the ROM's header, %d bytes more than the program declares. A link without the ROM does not count it. ", h.saveRAM)
	}
	return fmt.Errorf("the program leaves %d bytes of heap below %#x but needs %d before the game starts. Short by %d bytes. "+
		"It would stop at boot. %sFree %d bytes of code or data", h.Free, h.limit, h.Need, -margin, cause, -left)
}
