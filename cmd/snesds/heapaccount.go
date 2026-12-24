package main

import (
	"debug/elf"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io/fs"
	"os"
	"path/filepath"
	"slices"
)

const heapReportVersion = 1

// heapReserve is room that a port keeps beyond the boot heap, for a purpose.
type heapReserve struct {
	Bytes   int    `json:"bytes"`
	Purpose string `json:"purpose,omitempty"`
}

// memoryRegion divides one region among everything that has a claim on it.
// Bytes = Linked + Boot + Reserve + Available, so nothing counts twice.
// Caches, stacks and page slots with a fixed address are outside main_ram's
// range. Available is negative by the shortfall.
type memoryRegion struct {
	Name      string `json:"name"`
	Start     int    `json:"start"`
	End       int    `json:"end"`
	Bytes     int    `json:"bytes"`
	Linked    int    `json:"linked"`
	Boot      int    `json:"boot"`
	Reserve   int    `json:"reserve"`
	Available int    `json:"available"`
}

// heapReport is what boot-heap --json prints and fit --final-map includes.
type heapReport struct {
	Version  int            `json:"version"`
	BootHeap *bootHeap      `json:"boot_heap"`
	Regions  []memoryRegion `json:"memory_regions"`
	Walk     *heapWalk      `json:"heap_walk,omitempty"`
}

const (
	mainRAMStart = 0x02000000
	mainRAMEnd   = 0x02400000 // of the 4 MiB layout, the only one with a heap to check
	itcmBytes    = 32 << 10
)

// memoryRegions needs the linker's symbols for the memories inside the CPU,
// and leaves out what a program does not name.
func memoryRegions(symbols []elf.Symbol, h *bootHeap) []memoryRegion {
	at := map[string]int{}
	for _, s := range symbols {
		if s.Section != elf.SHN_UNDEF {
			at[s.Name] = int(s.Value)
		}
	}
	region := func(name string, start, end, linked, boot, reserve int) memoryRegion {
		return memoryRegion{name, start, end, end - start, linked, boot, reserve, end - start - linked - boot - reserve}
	}
	list := []memoryRegion{region("main_ram", mainRAMStart, h.limit, h.limit-h.Free-mainRAMStart, h.Need, h.Reserve)}
	if start, ok := at["__itcm_start"]; ok {
		if end, ok := at["__itcm_end"]; ok {
			list = append(list, region("itcm", start, start+itcmBytes, end-start, 0, 0))
		}
	}
	// Stacks have the rest of DTCM.
	if start, ok := at["__dtcm_data_start"]; ok {
		top, ok := at["__dtcm_data_top"]
		end, linked := at["__dtcm_end"]
		if ok && linked {
			list = append(list, region("dtcm", start, top, max(end, at["__sbss_end"])-start, 0, 0))
		}
	}
	return list
}

// heapWalk is what a walk of malloc's chunks found in a running program.
type heapWalk struct {
	InUse       int    `json:"in_use"`
	Free        int    `json:"free"`
	LargestFree int    `json:"largest_free"`
	When        string `json:"when,omitempty"`
}

// The heap starts at an aligned address and ends with malloc's own words.
const walkSlack = 64

func readHeapWalk(path string, h *bootHeap) (*heapWalk, error) {
	var w heapWalk
	if err := loadJSON(path, &w); err != nil {
		return nil, err
	}
	switch rest := h.Free - w.InUse - w.Free; {
	case w.InUse <= 0 || w.Free < 0 || w.LargestFree < 0 || w.LargestFree > w.Free:
		return nil, fmt.Errorf("%s: not a heap walk: %+v", path, w)
	case rest < 0 || rest > walkSlack:
		return nil, fmt.Errorf("%s: %d bytes in use and %d free are not the %d bytes of this program's heap", path, w.InUse, w.Free, h.Free)
	}
	return &w, nil
}

func (w *heapWalk) table() string {
	when := w.When
	if when != "" {
		when = "  " + when
	}
	return fmt.Sprintf("Heap walk (measured)%s\n  %-18s %8d\n  %-18s %8d\n  %-18s %8d\n", when,
		"in use", w.InUse, "free", w.Free, "largest free", w.LargestFree)
}

// build_arm9.sh defines provisionalLink in a program that it links to measure
// a layout. The symbol is in the ELF itself, so every copy has it.
const provisionalLink = "__snesds_provisional_link"

// finalMark names the file next to a program that says it passed the final
// check. It holds the program's hash and speaks for no other link.
const finalMark = ".final"

type finalRecord struct {
	ELF string `json:"elf_sha256"`
}

// readLink says whether a program is a provisional link, and whether it runs
// the layer in the 4 MiB layout. It fails without the linker's symbols, because
// the mark may have been stripped with them.
func readLink(program string) (provisional, retail bool, err error) {
	f, err := elf.Open(program)
	if err != nil {
		return false, false, err
	}
	defer f.Close()
	symbols, err := programSymbols(f, program)
	if err != nil {
		return false, false, err
	}
	end := slices.IndexFunc(symbols, func(s elf.Symbol) bool { return s.Name == "__end__" && s.Section != elf.SHN_UNDEF })
	if end < 0 {
		return false, false, fmt.Errorf("%s has no __end__, so a mark of a provisional link may have been stripped too", program)
	}
	at := symbols[end].Value
	return linksAny(symbols, provisionalLink), at >= mainRAMStart && at < mainRAMEnd && linksAny(symbols, "SnesDs_Run"), nil
}

func writeFinal(program string) error {
	hash, err := fileHash(program)
	if err != nil {
		return err
	}
	text, err := json.Marshal(finalRecord{hash})
	if err != nil {
		return err
	}
	return writeText(program+finalMark, string(text)+"\n")
}

// readFinal returns nil without a record. A record of another program is an
// error, because something was replaced after the final check.
func readFinal(program string) (*finalRecord, error) {
	text, err := os.ReadFile(program + finalMark)
	if errors.Is(err, fs.ErrNotExist) {
		return nil, nil
	}
	if err != nil {
		return nil, err
	}
	var final finalRecord
	if err := json.Unmarshal(text, &final); err != nil {
		return nil, fmt.Errorf("%s%s: %w", program, finalMark, err)
	}
	hash, err := fileHash(program)
	if err != nil {
		return nil, err
	}
	if final.ELF != hash {
		return nil, fmt.Errorf("%s%s is the final check of a different ELF. Check %s again, or remove the record", program, finalMark, program)
	}
	return &final, nil
}

// deliverable fails for a program that packaging must not turn into a
// normal cartridge. nitrofs is the folder of the cartridge's files.
func deliverable(p *linkedProgram, nitrofs string) error {
	h, program := p.heap, p.path
	provisional, retail, err := readLink(program)
	switch {
	case err != nil:
		return err
	case h == nil && retail:
		return fmt.Errorf("%s does not publish its heap, so it was linked before arm9/boot_heap.c existed. Link the program again", program)
	case p.conflict != "":
		return errors.New(p.conflict)
	case h != nil:
		if err := p.code.starts(p.named); err != nil {
			return err
		}
		if why, ok := h.Unknown["page_map"]; ok {
			return fmt.Errorf("the page map of the ROM is not counted: %s. Link the program again", why)
		}
		if err := p.check(); err != nil {
			return err
		}
	}
	final, err := readFinal(program)
	if err != nil {
		return err
	}
	if provisional && final == nil {
		return fmt.Errorf("%s is a provisional link that no final check has passed. Run snesds fit --final-map MAP --elf ELF "+
			"--require-boot-heap --accept-final, or set SNESDS_PACK_SIZING=1 for a cartridge that only measures", program)
	}
	if h == nil {
		return nil
	}
	return p.pages.deliverable(program, nitrofs)
}

// hasFiles reports whether ndstool finds a file for the cartridge. It passes
// over names that begin with a dot.
func hasFiles(dir string) bool {
	entries, _ := os.ReadDir(dir)
	return slices.ContainsFunc(entries, func(e fs.DirEntry) bool {
		path := filepath.Join(dir, e.Name())
		info, err := os.Stat(path)
		return err == nil && e.Name()[0] != '.' && (info.Mode().IsRegular() || info.IsDir() && hasFiles(path))
	})
}

// bootHeapCommand reports the heap of a linked program, and checks it.
func bootHeapCommand(args []string) error {
	f := flag.NewFlagSet("boot-heap", flag.ContinueOnError)
	program := f.String("elf", "", "linked ARM9 program")
	romPath := f.String("rom", "", "ROM, to compare with the one that the program's code names, or for code that names none")
	linked := f.String("report", "", "the compiler's program report of this link")
	asJSON := f.Bool("json", false, "print the report as JSON")
	walk := f.String("walk", "", "measured heap (JSON: in_use, free, largest_free, when) to print beside the model")
	sizing := f.Bool("sizing", false, "report only, and succeed for a program that is too large")
	nitrofs := f.String("nitrofs", "", "folder of the cartridge's files")
	deliver := f.Bool("deliver", false, "with --nitrofs: also refuse what may not leave as a cartridge. That is a provisional link without a final check, "+
		"code pages that do not match its slots, and a ROM that is not settled")
	if err := parse(f, args, 0); err != nil {
		return err
	}
	if err := required(f, "elf"); err != nil {
		return err
	}
	if *sizing && *deliver || *deliver && *nitrofs == "" {
		return fmt.Errorf("--deliver needs --nitrofs and excludes --sizing")
	}
	p, err := readProgram(*program, romSources{*nitrofs, *romPath, *linked})
	if err != nil {
		return err
	}
	if *nitrofs != "" && p.layer && !hasFiles(*nitrofs) {
		return fmt.Errorf("%s has no file. A cartridge without one has no NitroFS, and the program stops at boot. Put any file into it", *nitrofs)
	}
	h := p.heap
	if h == nil {
		// The 32 MB layout publishes no heap to check. Only packaging is fine with that.
		switch {
		case *asJSON || *walk != "":
			return fmt.Errorf("%s publishes no boot heap", *program)
		case *deliver:
			return deliverable(p, *nitrofs)
		case p.conflict != "" && !*sizing:
			return errors.New(p.conflict)
		}
		return nil
	}
	report := heapReport{Version: heapReportVersion, BootHeap: h, Regions: p.regions}
	if *walk != "" {
		if report.Walk, err = readHeapWalk(*walk, h); err != nil {
			return err
		}
	}
	if *asJSON {
		if err := json.NewEncoder(os.Stdout).Encode(report); err != nil {
			return err
		}
	} else {
		fmt.Print("Boot heap (modeled)\n" + h.table())
		if report.Walk != nil {
			fmt.Print(report.Walk.table())
		}
	}
	switch {
	case *sizing:
		return nil
	case *deliver:
		return deliverable(p, *nitrofs)
	}
	return p.check()
}
