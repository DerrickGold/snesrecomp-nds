package main

import (
	"fmt"
	"slices"

	"github.com/DerrickGold/snesrecomp-nds/armelf"
)

// Linker stubs in ITCM. ARM code calls Thumb code with BLX, but a jump at
// the end of an ARM function has no such form, so the linker sends it
// through a stub next to the code that jumps. It also adds one where a Thumb
// call cannot reach, 4 MiB away. Every target has one stub of a load and an
// address, whatever number of functions use it.
const (
	stubBytes  = 8
	stubAlign  = 4            // functions are rounded up to 4 bytes, stubs start at 8
	thumbReach = 4<<20 - 4096 // from the start of ITCM, which is the farthest
)

// itcmStubs returns, for each unit of the trial link, the targets that need a
// stub once the unit is in ITCM. The empty unit is what fit cannot name.
func itcmStubs(m codeMap, image armelf.Image) map[string][]string {
	out := map[string][]string{}
	for _, r := range image.Relocations {
		far := r.Target.Address >= mainStart && int(r.Target.Address)-itcmStart >= thumbReach
		needs := false
		switch r.Kind {
		case 27, 29: // PLT32 and JUMP24, both can be a jump
			needs = r.Target.Thumb
		case 10: // THM_CALL
			needs = far
		case 30: // THM_JUMP24
			needs = far || !r.Target.Thumb
		}
		from := m.at(int(r.Offset))
		if !needs || from == nil {
			continue
		}
		// What a group of functions without a name jumps to counts as fixed.
		if from.unit == "" && !from.fast {
			continue
		}
		target := fmt.Sprintf("%s@%x", r.Target.Name, r.Target.Address)
		if !slices.Contains(out[from.unit], target) {
			out[from.unit] = append(out[from.unit], target)
		}
	}
	return out
}

// stubSet counts the bytes of the stubs for the targets in it.
type stubSet set

func (s stubSet) bytes() int {
	if len(s) == 0 {
		return 0
	}
	return len(s)*stubBytes + stubAlign
}

// more is what these targets add.
func (s stubSet) more(targets []string) int {
	before, n := s.bytes(), len(s)
	for _, t := range targets {
		if !s[t] {
			n++
		}
	}
	if n == 0 {
		return 0
	}
	return n*stubBytes + stubAlign - before
}

func (s stubSet) add(targets []string) {
	for _, t := range targets {
		s[t] = true
	}
}
