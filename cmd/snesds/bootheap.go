package main

import (
	"debug/elf"
	"fmt"
	"maps"
	"slices"
	"strings"
)

// bootHeap compares the heap a stock-RAM program leaves with the heap it
// needs before the game starts. arm9/boot_heap.c and ports publish both as
// absolute symbols: the heap runs from __end__ to __snesds_heap_limit, and
// every __snesds_boot_heap_<part> adds bytes to the need.
type bootHeap struct {
	Free  int            `json:"free"`
	Need  int            `json:"need"`
	Parts map[string]int `json:"parts"`
	limit int
}

const (
	bootHeapPart  = "__snesds_boot_heap_"
	bootHeapLimit = "__snesds_heap_limit"
)

// readBootHeap returns nil for a program without a heap limit, such as one
// built for the 32 MB layout, whose heap does not follow the link.
func readBootHeap(path string) (*bootHeap, error) {
	f, err := elf.Open(path)
	if err != nil {
		return nil, err
	}
	defer f.Close()
	symbols, err := f.Symbols()
	if err != nil {
		return nil, fmt.Errorf("%s: %w", path, err)
	}
	h, err := bootHeapOf(symbols)
	if err != nil {
		return nil, fmt.Errorf("%s: %w", path, err)
	}
	return h, nil
}

func bootHeapOf(symbols []elf.Symbol) (*bootHeap, error) {
	h := bootHeap{Parts: map[string]int{}}
	limit, end := false, -1
	for _, s := range symbols {
		switch {
		case s.Name == "__end__":
			end = int(s.Value)
		case s.Section != elf.SHN_ABS || elf.ST_BIND(s.Info) != elf.STB_GLOBAL:
		case s.Name == bootHeapLimit:
			limit, h.limit = true, int(s.Value)
		case strings.HasPrefix(s.Name, bootHeapPart) && len(s.Name) > len(bootHeapPart):
			h.Parts[s.Name[len(bootHeapPart):]] = int(s.Value)
			h.Need += int(s.Value)
		}
	}
	switch {
	case !limit && len(h.Parts) != 0:
		return nil, fmt.Errorf("boot heap parts without %s", bootHeapLimit)
	case !limit:
		return nil, nil
	case end < 0:
		return nil, fmt.Errorf("no __end__ to start the heap")
	}
	h.Free = h.limit - end
	return &h, nil
}

// check fails for a program that would stop before the game starts.
func (h *bootHeap) check() error {
	if h.Free >= h.Need {
		return nil
	}
	var parts []string
	for _, name := range slices.Sorted(maps.Keys(h.Parts)) {
		parts = append(parts, fmt.Sprintf("%s %d", name, h.Parts[name]))
	}
	return fmt.Errorf("the program leaves %d bytes of heap below %#x but needs %d before the game starts (%s). "+
		"It would stop at boot. Free %d bytes of code or data", h.Free, h.limit, h.Need, strings.Join(parts, ", "), h.Need-h.Free)
}
