package main

import (
	"debug/elf"
	"fmt"
	"os"
	"path/filepath"
	"slices"
	"strings"
)

// A program loads its code pages into the slots of a SnesDsCodeCache. It names
// its caches, and the memory that it sets aside for their slots, with the
// macros of include/snesds_code_cache.h. The slots are read from the cache as
// it was linked, where SnesDs_CodeAcquire finds them too.
const (
	codeCacheName = "__snesds_code_cache_"
	codeAreaName  = "__snesds_code_area_"
	// arm9/boot_heap.c names the memory above the heap that has an owner.
	fixedMemory = "__snesds_fixed_"

	// arm9/code_cache.c asserts these sizes, and where the members are.
	codeCacheBytes = 40 // SnesDsCodeCache: slots, count
	codeSlotBytes  = 32 // SnesDsCodeSlot: base, capacity, loaded_size, pins

	cacheLine = 32 // overlay.c refuses a slot that starts within one
)

// codeCache has its slots in the order of the index that
// SnesDs_OverlayLoadPage gets.
type codeCache struct {
	name  string
	slots []codeSlot
}

type codeSlot struct{ origin, bytes int }

// namedMemory is memory that a symbol of the program names.
type namedMemory struct {
	name       string
	start, end int
	absolute   bool // an address that the linker did not choose
	object     bool // a variable
}

func (m namedMemory) String() string { return fmt.Sprintf("%s, %#x to %#x", m.name, m.start, m.end) }

func (m namedMemory) overlaps(other namedMemory) bool {
	return m.start < other.end && other.start < m.end
}

func (m namedMemory) inside(other namedMemory) bool {
	return other.start <= m.start && m.end <= other.end
}

func (m namedMemory) same(other namedMemory) bool {
	return m.start == other.start && m.end == other.end
}

// codeMemory is what a program says about its code pages, and what else has a
// place in its memory.
type codeMemory struct {
	caches   []codeCache
	areas    []namedMemory // set aside for slots
	taken    []namedMemory
	sections []namedMemory // also have what no symbol gives a size
	fixed    bool          // the memory above the heap is in taken
	loads    bool          // the program has a function that loads pages
	broken   error         // why the slots of a cache are not known
}

func codeMemoryOf(f *elf.File, symbols []elf.Symbol) codeMemory {
	m := codeMemory{loads: linksAny(symbols, "SnesDs_CodeInvoke", "SnesDs_CodeAcquire", "SnesDs_OverlayLoadPage")}
	for _, s := range f.Sections {
		if s.Flags&elf.SHF_ALLOC != 0 && s.Size != 0 {
			m.sections = append(m.sections, namedMemory{name: "the section " + s.Name, start: int(s.Addr), end: int(s.Addr + s.Size)})
		}
	}
	for _, s := range symbols {
		memory := namedMemory{name: s.Name, start: int(s.Value), end: int(s.Value + s.Size), absolute: s.Section == elf.SHN_ABS}
		kind := elf.ST_TYPE(s.Info)
		if name, ok := strings.CutPrefix(s.Name, codeCacheName); ok {
			cache, err := readCodeCache(f, name, s)
			// A weak cache can lose its name to another one, and still be in the
			// program. Link-time optimization may give a static one a suffix.
			named := func(c elf.Symbol) bool { return c.Name == name }
			here := func(c elf.Symbol) bool {
				return c.Value == s.Value && (c.Name == name || strings.HasPrefix(c.Name, name+"."))
			}
			if err == nil && slices.ContainsFunc(symbols, named) && !slices.ContainsFunc(symbols, here) {
				err = fmt.Errorf("SNESDS_CODE_CACHE names a code cache %s that is not the one of the program. Define it once", name)
			}
			if err != nil {
				m.broken = err
			}
			m.caches = append(m.caches, cache)
			continue
		}
		if name, ok := strings.CutPrefix(s.Name, codeAreaName); ok {
			memory.name = name
			m.areas = append(m.areas, memory)
			continue
		}
		if name, ok := strings.CutPrefix(s.Name, fixedMemory); ok {
			memory.name, m.fixed = "the layer's "+name, true
		} else if kind == elf.STT_FUNC {
			memory.start &^= 1 // Thumb
			memory.end &^= 1
		} else if kind == elf.STT_OBJECT {
			memory.object = true
		} else {
			continue
		}
		if memory.start < memory.end {
			m.taken = append(m.taken, memory)
		}
	}
	return m
}

func readCodeCache(f *elf.File, name string, s elf.Symbol) (codeCache, error) {
	c := codeCache{name: name}
	if s.Size != codeCacheBytes {
		return c, fmt.Errorf("the code cache %s has %d bytes, but a SnesDsCodeCache %d. Build the program with the headers that belong to this tool", name, s.Size, codeCacheBytes)
	}
	var table []byte
	count := uint64(0)
	if cache := linkedBytes(f, s.Value, s.Size); cache != nil {
		count = uint64(f.ByteOrder.Uint32(cache[4:]))
		table = linkedBytes(f, uint64(f.ByteOrder.Uint32(cache)), count*codeSlotBytes)
	}
	if count == 0 || table == nil {
		return c, fmt.Errorf("the program as linked has no slots in its code cache %s. Initialize the cache and its slots where they are defined, not at run time", name)
	}
	for ; len(table) != 0; table = table[codeSlotBytes:] {
		if f.ByteOrder.Uint64(table[8:]) != 0 {
			return c, fmt.Errorf("slot %d of the code cache %s has a page before the program has loaded any. Initialize only its base and its capacity", len(c.slots), name)
		}
		c.slots = append(c.slots, codeSlot{int(f.ByteOrder.Uint32(table)), int(f.ByteOrder.Uint32(table[4:]))})
	}
	return c, nil
}

// check says why the program cannot load its pages where the caches have their
// slots. That takes main memory that is set aside for this and has no other use.
func (m *codeMemory) check(h *bootHeap) error {
	if m.broken != nil {
		return m.broken
	}
	if m.loads && len(m.caches) == 0 {
		return fmt.Errorf("the program loads code pages, but does not say where. Name its code cache with SNESDS_CODE_CACHE (snesds_code_cache.h)")
	}
	heap := namedMemory{name: "the heap", start: h.limit - h.Free, end: h.limit}
	for i, area := range m.areas {
		wrong := func(why string, args ...any) error {
			return fmt.Errorf("the program sets aside %s for code pages, but %s", area, fmt.Sprintf(why, args...))
		}
		switch {
		case area.start >= area.end:
			return wrong("that is empty")
		case area.start < mainRAMStart || area.end > mainRAMEnd:
			return wrong("the main memory is %#x to %#x, and pages load nowhere else", mainRAMStart, mainRAMEnd)
		case area.overlaps(heap):
			return wrong("the heap is there, %#x to %#x", heap.start, heap.end)
		case area.absolute && area.start < heap.start:
			return wrong("the linker places the program there. Use an array of the program (SNESDS_CODE_ARRAY)")
		case area.absolute && !m.fixed:
			return wrong("the program does not say what else is above the heap: linked with an older arm9/boot_heap.c. Link the program again")
		}
		others := slices.Concat(m.taken, m.areas[:i])
		if area.absolute { // an array is in a section
			others = append(others, m.sections...)
		}
		for _, other := range others {
			if area.overlaps(other) && !(other.object && other.same(area)) {
				return wrong("there is %s", other)
			}
		}
	}
	var slots []namedMemory
	taken := append(slices.Clone(m.taken), heap)
	for _, c := range m.caches {
		for i, s := range c.slots {
			slot := namedMemory{name: fmt.Sprintf("slot %d of the code cache %s", i, c.name), start: s.origin, end: s.origin + s.bytes}
			switch {
			case s.origin%cacheLine != 0:
				return fmt.Errorf("%s, does not start on a cache line of %d bytes, so the program loads nothing into it", slot, cacheLine)
			case s.bytes <= pageHeader+pageMark:
				return fmt.Errorf("%s, has no room for code", slot)
			case !slices.ContainsFunc(m.areas, slot.inside):
				there := ""
				if i := slices.IndexFunc(taken, slot.overlaps); i >= 0 {
					there = fmt.Sprintf(". There is %s", taken[i])
				}
				return fmt.Errorf("%s, is not in memory that the program sets aside for code pages (SNESDS_CODE_AREA and SNESDS_CODE_ARRAY in snesds_code_cache.h)%s", slot, there)
			}
			if i := slices.IndexFunc(slots, slot.overlaps); i >= 0 {
				return fmt.Errorf("%s, overlaps %s", slot, slots[i])
			}
			slots = append(slots, slot)
		}
	}
	return nil
}

// archivedImage is one image of a page archive. bytes is 0 if there is none.
type archivedImage struct {
	origin, bytes int
	mark          uint32
}

// imageName is what code-pages link and pack-pages call an image.
func imageName(page, slot int) string { return fmt.Sprintf("p%04x-s%d.bin", page, slot) }

// readPages returns the images of a pages.bin by page and slot index.
func readPages(path string) ([][]archivedImage, error) {
	data, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}
	if len(data) < 16 || le.Uint32(data) != 0x52414750 {
		return nil, fmt.Errorf("%s is not a page archive", path)
	}
	slots, count := uint64(le.Uint32(data[4:])), uint64(le.Uint32(data[8:]))
	if slots == 0 || count == 0 || slots*count > uint64(len(data)-16)/8 {
		return nil, fmt.Errorf("%s is not a page archive", path)
	}
	pages := make([][]archivedImage, count)
	for i := range int(slots * count) {
		page, slot := i/int(slots), i%int(slots)
		at, size := uint64(le.Uint32(data[16+8*i:])), uint64(le.Uint32(data[20+8*i:]))
		var image archivedImage
		if size != 0 {
			if size < pageHeader+pageMark || at+size > uint64(len(data)) || le.Uint32(data[at:]) != pageMagic {
				return nil, fmt.Errorf("%s in %s is not a page image", imageName(page, slot), path)
			}
			image = archivedImage{int(le.Uint32(data[at+8:])), int(size), le.Uint32(data[at+size-pageMark:])}
		}
		pages[page] = append(pages[page], image)
	}
	return pages, nil
}

// misfit returns the index of the first image of a page that is wrong for these
// slots, or -1. The cache picks any of its slots, so each needs an image. One
// that is not there has origin 0, where no slot is.
func (c *codeCache) misfit(page []archivedImage) int {
	for i := range max(len(page), len(c.slots)) {
		var image archivedImage
		if i < len(page) {
			image = page[i]
		}
		switch {
		case i >= len(c.slots):
			if image.bytes != 0 {
				return i
			}
		case image.origin != c.slots[i].origin || image.bytes > c.slots[i].bytes:
			return i
		}
	}
	return -1
}

// checkPages compares every image of a pages.bin with the program, and with the
// slot that this loads it into. A page is for one of the caches.
func checkPages(path string, caches []codeCache, program uint32) error {
	pages, err := readPages(path)
	if err != nil {
		return err
	}
	used := make([]bool, len(caches))
	const again = "Link all pages again into an empty folder, for the program as it is and its slots in the same order"
	for number, page := range pages {
		mark := imageMark(program, number, len(pages))
		if i := slices.IndexFunc(page, func(im archivedImage) bool { return im.bytes != 0 && im.mark != mark }); i >= 0 {
			return fmt.Errorf("%s in %s is not for this page of the program. It was linked against another program, for another page or number of pages, or by an older code-pages link. %s", imageName(number, i), path, again)
		}
		cache, slot := 0, -1
		for i := range caches {
			at := caches[i].misfit(page)
			if at < 0 {
				cache, slot = i, -1
				break
			}
			if at > slot {
				cache, slot = i, at
			}
		}
		used[cache] = true
		if slot < 0 {
			continue
		}
		c, name := &caches[cache], imageName(number, slot)
		switch {
		case slot >= len(c.slots):
			return fmt.Errorf("%s has %s, but the code cache %s has only %d slots. %s", path, name, c.name, len(c.slots), again)
		case slot >= len(page) || page[slot].bytes == 0:
			return fmt.Errorf("%s has no %s, but the program may load that page into slot %d of its code cache %s. %s", path, name, slot, c.name, again)
		}
		return fmt.Errorf("%s was linked at %#x (%d bytes), but slot %d of the code cache %s is at %#x (%d bytes). %s",
			name, page[slot].origin, page[slot].bytes, slot, c.name, c.slots[slot].origin, c.slots[slot].bytes, again)
	}
	if i := slices.Index(used, false); i >= 0 {
		return fmt.Errorf("%s has no page for the slots of the code cache %s", path, caches[i].name)
	}
	return nil
}

// pageArchive returns the page archive among the files of a cartridge, or
// nothing. Without the archive overlay.c opens each image by its name, and
// those would go unchecked.
func pageArchive(nitrofs string) (string, error) {
	files, err := readDirFiles(nitrofs, "*.bin")
	if err != nil {
		return "", err
	}
	loose := ""
	for _, file := range files {
		switch name := filepath.Base(file); {
		case name == "pages.bin":
			return file, nil
		case pageName.MatchString(name):
			loose = file
		}
	}
	if loose != "" {
		return "", fmt.Errorf("%s is a code page outside of an archive, which nothing can check. Put the images into pages.bin with snesds pack-pages", loose)
	}
	return "", nil
}

// deliverable fails for a cartridge whose files do not have the pages that the
// program loads.
func (m *codeMemory) deliverable(program, nitrofs string) error {
	pages, err := pageArchive(nitrofs)
	switch {
	case err != nil:
		return err
	case pages == "" && len(m.caches) == 0:
		return nil
	case pages == "":
		return fmt.Errorf("%s has a code cache, %s, but the cartridge has no pages.bin. Give make_nds.sh the folder of the images (SNESDS_CODE_PAGES_DIR)", program, m.caches[0].name)
	case len(m.caches) == 0:
		return fmt.Errorf("the cartridge has code pages, but %s does not say where it loads them. Name its code cache with SNESDS_CODE_CACHE (snesds_code_cache.h)", program)
	}
	id, err := programID(program)
	if err != nil {
		return err
	}
	return checkPages(pages, m.caches, id)
}
