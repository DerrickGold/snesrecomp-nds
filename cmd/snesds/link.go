package main

import (
	"flag"
	"fmt"
	"os"
	"path/filepath"
	"regexp"
	"strings"
)

const pageMagic = 0x45504741
const fallbackFlag = uint32(1 << 31)

var linkName = regexp.MustCompile(`^[a-zA-Z_][a-zA-Z0-9_]*$`)

func pageScript(entries []string, fallback set, origin int) string {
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
  .text : { *(.text*) *(.glue_7*) }
  .rodata : { *(.rodata*) }
  .data : { *(.data*) *(.sdata*) *(.tdata*) }
  .bss : { *(.bss*) *(.sbss*) *(COMMON) *(.tbss*) }
  ASSERT(SIZEOF(.data) == 0 && SIZEOF(.bss) == 0, "code page contains writable state")
  /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) *(.ARM.exidx*) *(.ARM.extab*) }
}
`, origin, pageMagic, len(entries), origin, strings.Join(directory, "\n"))
}

func validateImage(path string, blob []byte, entries []string, fallback set, origin, capacity int) error {
	if len(blob) > capacity {
		return fmt.Errorf("%s uses %d bytes, over the %d-byte slot by %d", path, len(blob), capacity, len(blob)-capacity)
	}
	header := pageHeader + 4*len(entries)
	if len(blob) < header || le.Uint32(blob) != pageMagic || int(le.Uint32(blob[4:])) != len(entries) || int(le.Uint32(blob[8:])) != origin {
		return fmt.Errorf("invalid header in %s", path)
	}
	for i, name := range entries {
		tag := le.Uint32(blob[pageHeader+4*i:])
		offset := int(tag &^ fallbackFlag)
		if (tag&fallbackFlag != 0) != fallback[name] || offset&1 == 0 || offset&^1 < header || offset >= len(blob) {
			return fmt.Errorf("invalid Thumb entry offset or ABI tag for %s in %s", name, path)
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
		origins, size := *origin, *capacity
		if isWide[page] {
			origins, size = *wideOrigins, *wideCap
		}
		for slot, addr := range origins {
			name := fmt.Sprintf("p%04x-s%d", page, slot)
			base := filepath.Join(*out, name)
			script, elf, image := base+".ld", base+".elf", base+".bin"
			if err := write(script, pageScript(d.Entries, fallback, addr)); err != nil {
				return err
			}
			opts := []string{"--gc-sections", "--use-blx", "-T", script, "-e", d.Entries[0], "--just-symbols=" + *resident}
			opts = append(opts, inputs...)
			opts = append(opts, "-o", elf)
			if err := invoke("arm-none-eabi-ld", opts...); err != nil {
				return err
			}
			if err := invoke("arm-none-eabi-objcopy", "-O", "binary", "-j", ".snesds_header", "-j", ".text", "-j", ".rodata", elf, image); err != nil {
				return err
			}
			blob, err := os.ReadFile(image)
			if err != nil {
				return err
			}
			if err = validateImage(image, blob, d.Entries, fallback, addr, size); err != nil {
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
