package main

import (
	"debug/elf"
	"errors"
	"fmt"
	"strings"

	"github.com/DerrickGold/snesrecomp-nds/armelf"
)

// The compiler owns the table format and validates the recorded bytes. The
// backend only locates the linked object. LTO can give a local copy a suffix.
func assumptionTable(symbols []armelf.Symbol) (at, size uint32, err error) {
	for _, s := range symbols {
		name, _, _ := strings.Cut(s.Name, ".")
		if name != "g_sr_assumption_counts" {
			continue
		}
		if s.Kind != uint8(elf.STT_OBJECT) || !s.Writable || s.Size == 0 || uint64(s.Address)+uint64(s.Size) > 1<<32 {
			return 0, 0, fmt.Errorf("%s is not a writable counter table", s.Name)
		}
		if size != 0 && (at != s.Address || size != s.Size) {
			return 0, 0, errors.New("more than one g_sr_assumption_counts table")
		}
		at, size = s.Address, s.Size
	}
	if size == 0 {
		return 0, 0, errors.New("no counters found, generate the game with -fpromote-count")
	}
	return at, size, nil
}

func assumptionCounts(args []string) error {
	if len(args) != 1 {
		return errors.New("assumption-counts expects the unstripped ARM9 ELF")
	}
	image, err := armelf.Read(args[0], false)
	if err != nil {
		return err
	}
	at, size, err := assumptionTable(image.Symbols)
	if err != nil {
		return fmt.Errorf("%s: %w", args[0], err)
	}
	fmt.Printf("0x%08x:%d\n", at, size)
	return nil
}
