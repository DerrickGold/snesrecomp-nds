// Package armelf reads linked ARM symbols and resolves page dependencies.
package armelf

import (
	"debug/elf"
	"encoding/binary"
	"fmt"
)

const (
	// ABS32 identifies an absolute 32-bit data relocation.
	ABS32 = 2
	// ThumbBit marks a function pointer that enters Thumb code.
	ThumbBit = 1
)

// BranchRelocation reports whether kind represents a direct ARM or Thumb transfer.
func BranchRelocation(kind uint8) bool {
	switch kind {
	case 10, 27, 28, 29, 30, 51, 102, 103:
		return true
	}
	return false
}

// Symbol holds an ELF symbol with the Thumb bit cleared for functions.
type Symbol struct {
	Name     string `json:"name"`
	Address  uint32 `json:"address"`
	Size     uint32 `json:"size"`
	Kind     uint8  `json:"kind"`
	Writable bool   `json:"writable"`
	Thumb    bool   `json:"-"` // the cleared bit
}

// Relocation identifies a reference at Offset. For ABS32, Address includes
// the linked addend and Thumb bit, while Target describes the named symbol.
type Relocation struct {
	Offset  uint32 `json:"offset"`
	Kind    uint8  `json:"kind"`
	Address uint32 `json:"address"`
	Target  Symbol `json:"target"`
}

// Section is an allocated output section.
type Section struct {
	Name    string `json:"name"`
	Address uint32 `json:"address"`
	Size    uint32 `json:"size"`
}

// Code is the content of an allocated section that the program image carries.
type Code struct {
	Address uint32
	Data    []byte
}

// ReadCode loads those sections at their run addresses.
func ReadCode(path string) ([]Code, error) {
	f, err := elf.Open(path)
	if err != nil {
		return nil, err
	}
	defer f.Close()
	var out []Code
	for _, s := range f.Sections {
		if s.Type == elf.SHT_PROGBITS && s.Flags&elf.SHF_ALLOC != 0 && s.Size > 0 {
			data, err := s.Data()
			if err != nil {
				return nil, fmt.Errorf("%s: %s: %w", path, s.Name, err)
			}
			out = append(out, Code{uint32(s.Addr), data})
		}
	}
	return out, nil
}

// Image holds allocated sections and symbols and optional relocations from allocated sections.
type Image struct {
	Sections    []Section    `json:"sections,omitempty"`
	Symbols     []Symbol     `json:"symbols"`
	Relocations []Relocation `json:"relocations"`
}

// Read loads a little-endian, 32-bit ARM executable. Request relocations only
// for executables linked with --emit-relocs.
func Read(path string, relocs bool) (Image, error) {
	f, err := elf.Open(path)
	if err != nil {
		return Image{}, err
	}
	defer f.Close()
	if f.Class != elf.ELFCLASS32 || f.Data != elf.ELFDATA2LSB || f.Type != elf.ET_EXEC || f.Machine != elf.EM_ARM {
		return Image{}, fmt.Errorf("%s: expected a linked 32-bit little-endian ARM ELF", path)
	}
	syms, err := f.Symbols()
	if err != nil {
		return Image{}, err
	}
	// debug/elf omits the null symbol. Keep original indices for r_info.
	table := make([]Symbol, len(syms)+1)
	image := Image{Symbols: []Symbol{}, Relocations: []Relocation{}}
	for _, s := range f.Sections {
		if s.Flags&elf.SHF_ALLOC != 0 {
			image.Sections = append(image.Sections, Section{s.Name, uint32(s.Addr), uint32(s.Size)})
		}
	}
	for i, s := range syms {
		entry := Symbol{Name: s.Name, Address: uint32(s.Value), Size: uint32(s.Size), Kind: uint8(elf.ST_TYPE(s.Info))}
		if elf.ST_TYPE(s.Info) == elf.STT_FUNC {
			entry.Thumb = entry.Address&ThumbBit != 0
			entry.Address &^= ThumbBit
		}
		if int(s.Section) < len(f.Sections) {
			flags := f.Sections[s.Section].Flags
			entry.Writable = flags&elf.SHF_WRITE != 0
			if s.Value != 0 && flags&elf.SHF_ALLOC != 0 {
				image.Symbols = append(image.Symbols, entry)
			}
		}
		table[i+1] = entry
	}
	if !relocs {
		return image, nil
	}
	for _, section := range f.Sections {
		if section.Type != elf.SHT_REL && section.Type != elf.SHT_RELA {
			continue
		}
		if int(section.Info) >= len(f.Sections) || int(section.Link) >= len(f.Sections) {
			return Image{}, fmt.Errorf("%s: bad relocation section", section.Name)
		}
		source := f.Sections[section.Info]
		if source.Flags&elf.SHF_ALLOC == 0 {
			continue
		}
		if f.Sections[section.Link].Type != elf.SHT_SYMTAB {
			return Image{}, fmt.Errorf("%s: expected static symbol table", section.Name)
		}
		stride := 8
		if section.Type == elf.SHT_RELA {
			stride = 12
		}
		records, err := section.Data()
		if err != nil {
			return Image{}, err
		}
		if len(records)%stride != 0 {
			return Image{}, fmt.Errorf("%s: incomplete relocation", section.Name)
		}
		var data []byte
		for len(records) > 0 {
			off, info := binary.LittleEndian.Uint32(records), binary.LittleEndian.Uint32(records[4:])
			records = records[stride:]
			if int(info>>8) >= len(table) {
				return Image{}, fmt.Errorf("%s: invalid symbol index", section.Name)
			}
			target := table[info>>8]
			address := target.Address
			// For ABS32 the linked word includes the addend and the Thumb bit.
			if uint8(info) == ABS32 && source.Type != elf.SHT_NOBITS && uint64(off) >= source.Addr {
				if data == nil {
					data, err = source.Data()
					if err != nil {
						return Image{}, err
					}
				}
				if within := uint64(off) - source.Addr; within+4 <= uint64(len(data)) {
					address = binary.LittleEndian.Uint32(data[within:])
				}
			}
			image.Relocations = append(image.Relocations, Relocation{off, uint8(info), address, target})
		}
	}
	if len(image.Relocations) == 0 {
		return Image{}, fmt.Errorf("ELF has no relocations. Rebuild with -Wl,--emit-relocs")
	}
	return image, nil
}
