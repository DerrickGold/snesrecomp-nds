package main

import (
	"crypto/sha256"
	"debug/elf"
	"flag"
	"fmt"
	"os"
	"path/filepath"
	"regexp"
	"slices"
	"strings"
)

const pageMagic = 0x45504741
const fallbackFlag = uint32(1 << 31)

var linkName = regexp.MustCompile(`^[a-zA-Z_][a-zA-Z0-9_]*$`)

// programID tells programs apart. A page holds addresses of the program that it
// was linked against, so they belong together. A copy for --resident-elf with
// other symbol bindings has the same.
func programID(path string) (uint32, error) {
	f, err := elf.Open(path)
	if err != nil {
		return 0, err
	}
	defer f.Close()
	symbols, err := f.Symbols()
	if err != nil {
		return 0, fmt.Errorf("%s: %w", path, err)
	}
	var parts []string
	for _, s := range f.Sections {
		if s.Flags&elf.SHF_ALLOC == 0 || s.Size == 0 {
			continue
		}
		var data []byte
		if s.Type != elf.SHT_NOBITS {
			if data, err = s.Data(); err != nil {
				return 0, fmt.Errorf("%s: %w", path, err)
			}
		}
		parts = append(parts, fmt.Sprintf("section %x %x %x", s.Addr, s.Size, sha256.Sum256(data)))
	}
	for _, s := range symbols {
		// Labels in debug information are no part of the program.
		loaded := s.Section == elf.SHN_ABS || int(s.Section) < len(f.Sections) && f.Sections[s.Section].Flags&elf.SHF_ALLOC != 0
		if loaded && elf.ST_TYPE(s.Info) != elf.STT_FILE {
			parts = append(parts, fmt.Sprintf("symbol %x %s", s.Value, s.Name))
		}
	}
	slices.Sort(parts)
	sum := sha256.Sum256([]byte(strings.Join(parts, "\n")))
	return le.Uint32(sum[:]), nil
}

// imageMark ends an image. It says for which program this is, and for which of
// how many pages. The name of its file is lost in an archive.
func imageMark(program uint32, page, pages int) uint32 {
	sum := sha256.Sum256(fmt.Appendf(nil, "%x %d %d", program, page, pages))
	return le.Uint32(sum[:])
}

// splitName starts the symbol that code-pages split puts into the sources of a
// program and into the manifest of its pages.
const splitName = "__snesds_split_"

// checkSplit fails if another code-pages split numbered the pages of the
// program, or of a part of it that was not compiled again.
func checkSplit(resident string, defs []pageDef) error {
	f, err := elf.Open(resident)
	if err != nil {
		return err
	}
	defer f.Close()
	symbols, err := f.Symbols()
	if err != nil {
		return fmt.Errorf("%s: %w", resident, err)
	}
	has := func(match func(name string) bool) bool {
		return slices.ContainsFunc(symbols, func(s elf.Symbol) bool { return match(s.Name) })
	}
	for _, d := range defs {
		// An adapter that writes its own manifest may name a symbol of its own.
		if d.Split != "" && (!has(func(name string) bool { return name == d.Split }) ||
			strings.HasPrefix(d.Split, splitName) && has(func(name string) bool { return strings.HasPrefix(name, splitName) && name != d.Split })) {
			return fmt.Errorf("%s has page numbers of another code-pages split than the manifest. Compile and link all of the program again after every split, then its pages", resident)
		}
	}
	return nil
}

// checkThumb fails for an entry that is not a Thumb function. The directory of a
// page has the Thumb bit for all of them.
func checkThumb(path string, entries []string) error {
	f, err := elf.Open(path)
	if err != nil {
		return err
	}
	defer f.Close()
	symbols, err := f.Symbols()
	if err != nil {
		return fmt.Errorf("%s: %w", path, err)
	}
	for _, name := range entries {
		if !slices.ContainsFunc(symbols, func(s elf.Symbol) bool {
			return s.Name == name && elf.ST_TYPE(s.Info) == elf.STT_FUNC && s.Value&1 != 0
		}) {
			return fmt.Errorf("%s: %s is no Thumb function, and the program enters pages in Thumb state. Compile their sources with -mthumb", path, name)
		}
	}
	return nil
}

// pageScript puts all code and constants of a page into the sections that the
// image is made of. The linker fails for a section that has no place in it, so
// that nothing of a page is left out silently.
func pageScript(entries []string, fallback set, origin int, mark uint32) string {
	var directory []string
	for _, name := range entries {
		tag := uint32(1)
		if fallback[name] {
			tag |= fallbackFlag
		}
		directory = append(directory, fmt.Sprintf("    LONG((%s - %#x) | %#x)", name, origin, tag))
	}
	return fmt.Sprintf(`SECTIONS {
  . = %#x;
  .snesds_header : {
    LONG(%#x)
    LONG(%d)
    LONG(%#x)
%s
  }
  .text : { *(.text*) INPUT_SECTION_FLAGS(!SHF_WRITE) *(.itcm*) *(.glue_7*) *(.vfp11_veneer) *(.v4_bx) }
  .rodata : { *(.rodata*) INPUT_SECTION_FLAGS(!SHF_WRITE) *(.dtcm*) }
  .snesds_program ALIGN(4) : { LONG(%#x) }
  .data : { *(.data*) *(.sdata*) *(.tdata*) *(.itcm*) *(.dtcm*) }
  .bss : { *(.bss*) *(.sbss*) *(COMMON) *(.tbss*) }
  ASSERT(SIZEOF(.data) == 0 && SIZEOF(.bss) == 0, "code page contains writable state")
  .init_array : { KEEP(*(.preinit_array* .init_array* .fini_array* .ctors* .dtors*)) }
  ASSERT(SIZEOF(.init_array) == 0, "code page contains a constructor, which nothing would call")
  /DISCARD/ : { *(.comment) *(.GCC.command.line) *(.note.*) *(.debug_*) *(.eh_frame*) *(.ARM.exidx*) *(.ARM.extab*) *(.ARM.attributes) *(.rel.*) *(.iplt) *(.igot.plt) }
}
`, origin, pageMagic, len(entries), origin, strings.Join(directory, "\n"), mark)
}

func validateImage(path string, blob []byte, entries []string, fallback set, origin, capacity int, mark uint32) error {
	if len(blob) > capacity {
		return fmt.Errorf("%s uses %d bytes, over the %d-byte slot by %d", path, len(blob), capacity, len(blob)-capacity)
	}
	header := pageHeader + 4*len(entries)
	code := len(blob) - pageMark
	if code < header || le.Uint32(blob) != pageMagic || int(le.Uint32(blob[4:])) != len(entries) || int(le.Uint32(blob[8:])) != origin || le.Uint32(blob[code:]) != mark {
		return fmt.Errorf("invalid header in %s", path)
	}
	for i, name := range entries {
		tag := le.Uint32(blob[pageHeader+4*i:])
		offset := int(tag &^ fallbackFlag)
		if (tag&fallbackFlag != 0) != fallback[name] || offset < header || offset >= code {
			return fmt.Errorf("invalid entry offset or ABI tag for %s in %s", name, path)
		}
	}
	return nil
}

func linkPages(f *flag.FlagSet, args []string) error {
	plan := f.String("manifest", "", "page manifest")
	objects := f.String("objects", "", "object directory")
	resident := f.String("resident-elf", "", "linked resident ELF")
	out := f.String("output", "", "image directory")
	origin := ints(f, "origin", "slot address (repeat per slot)")
	capacity := f.Int("capacity", 0, "maximum bytes per slot")
	wide := ints(f, "wide-page", "index of a wide page")
	wideOrigins := ints(f, "wide-origin", "wide slot address")
	wideCap := f.Int("wide-capacity", 0, "wide slot bytes")
	support := repeated(f, "support-object", "link shared helper sections on demand")
	discard := f.Bool("discard-intermediates", false, "retain only the linked images")
	shards := f.Int("shard-count", 1, "parallel workers")
	index := f.Int("shard-index", 0, "worker index")
	if err := parse(f, args, 0); err != nil {
		return err
	}
	if err := required(f, "manifest", "objects", "resident-elf", "output"); err != nil {
		return err
	}
	if len(*origin) == 0 || *capacity <= 0 {
		return fmt.Errorf("specify at least one --origin and a positive --capacity")
	}
	if *index < 0 || *index >= *shards {
		return fmt.Errorf("page-link shard index must be within shard count")
	}
	var defs []pageDef
	if err := loadJSON(*plan, &defs); err != nil {
		return err
	}
	if len(defs) == 0 {
		return fmt.Errorf("empty manifest")
	}
	if len(*wide)+len(*wideOrigins) > 0 || *wideCap != 0 {
		if len(*wide) == 0 || len(*wideOrigins) == 0 || *wideCap <= 0 {
			return fmt.Errorf("specify wide pages, their slot addresses, and a positive capacity together")
		}
	}
	isWide := map[int]bool{}
	for _, p := range *wide {
		if p >= len(defs) {
			return fmt.Errorf("wide page is outside the manifest")
		}
		isWide[p] = true
	}
	program, err := programID(*resident)
	if err != nil {
		return err
	}
	if err := checkSplit(*resident, defs); err != nil {
		return err
	}
	if err := os.MkdirAll(*out, 0755); err != nil {
		return err
	}
	for page := *index; page < len(defs); page += *shards {
		d := defs[page]
		if len(d.Entries) == 0 || len(d.Objects) == 0 {
			return fmt.Errorf("empty page %d", page)
		}
		fallback, seen := set{}, set{}
		var inputs []string
		for _, name := range d.Entries {
			if !linkName.MatchString(name) || seen[name] {
				return fmt.Errorf("invalid or repeated entry %q on page %d", name, page)
			}
			seen[name] = true
			inputs = append(inputs, "--undefined="+name)
		}
		for _, name := range d.Fallbacks {
			if !seen[name] {
				return fmt.Errorf("unknown fallback entry in page %d", page)
			}
			fallback[name] = true
		}
		for _, obj := range d.Objects {
			inputs = append(inputs, filepath.Join(*objects, obj))
		}
		inputs = append(inputs, *support...)
		mark := imageMark(program, page, len(defs))
		origins, size := *origin, *capacity
		if isWide[page] {
			origins, size = *wideOrigins, *wideCap
		}
		for slot, addr := range origins {
			name := fmt.Sprintf("p%04x-s%d", page, slot)
			base := filepath.Join(*out, name)
			script, elf, image := base+".ld", base+".elf", base+".bin"
			if err := write(script, pageScript(d.Entries, fallback, addr, mark)); err != nil {
				return err
			}
			opts := []string{"--gc-sections", "--orphan-handling=error", "--use-blx", "-T", script, "-e", d.Entries[0], "--just-symbols=" + *resident}
			opts = append(opts, inputs...)
			opts = append(opts, "-o", elf)
			if err := invoke("arm-none-eabi-ld", opts...); err != nil {
				return err
			}
			if err := checkThumb(elf, d.Entries); err != nil {
				return err
			}
			if err := invoke("arm-none-eabi-objcopy", "-O", "binary", "-j", ".snesds_header", "-j", ".text", "-j", ".rodata", "-j", ".snesds_program", elf, image); err != nil {
				return err
			}
			blob, err := os.ReadFile(image)
			if err != nil {
				return err
			}
			if err = validateImage(image, blob, d.Entries, fallback, addr, size, mark); err != nil {
				return err
			}
			if *discard {
				if err = os.Remove(elf); err != nil {
					return err
				}
				if err = os.Remove(script); err != nil {
					return err
				}
			}
			fmt.Printf("%s\t%d\t%d\n", name, len(d.Entries), len(blob))
		}
	}
	return nil
}
