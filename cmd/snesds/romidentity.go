package main

import (
	"debug/elf"
	"errors"
	"fmt"
	"regexp"
	"strings"
)

// programROM is the ROM that a program's code was made from, as constants of
// the program say it. OpenRom (arm9/rom_open.h) goes by the same ones, so nothing
// here depends on what else the program holds.
type programROM struct {
	identity *romIdentity // nil for code of a compiler that wrote none
	superFX  string       // hash that the Super FX code asks for, if there is any
}

// romIdentity is SrRomIdentity (snesrecomp/rom_identity.h) without its
// version: a ROM file that has no copier header.
type romIdentity struct {
	bytes, ram int
	hash       string
}

const (
	identitySymbol = "g_sr_rom_identity"
	identityBytes  = 3*4 + 64 + 1
	// SrGsuProgram (snesrecomp/gsu.h). Its third word points to the hash.
	superFXProgram = "g_sr_gsu_program"

	olderCode = "The compiler that made the code did not write down which ROM it is for (" + identitySymbol + " in snesrecomp/rom_identity.h). Generate it again with a newer one"
)

var romHash = regexp.MustCompile(`^[0-9a-f]{64}$`)

func (id *romIdentity) shape() *romShape {
	return &romShape{File: id.bytes, Payload: id.bytes, Image: mirrored(id.bytes), RAM: id.ram}
}

func programROMOf(f *elf.File, symbols []elf.Symbol) (programROM, error) {
	var p programROM
	object, err := linkedObject(f, symbols, identitySymbol)
	if err != nil {
		return p, err
	}
	if object != nil {
		// Later versions only add members at the end.
		if len(object) < identityBytes || f.ByteOrder.Uint32(object) == 0 || object[identityBytes-1] != 0 || !romHash.Match(object[12:identityBytes-1]) {
			return p, fmt.Errorf("%s is not what the compiler writes (snesrecomp/rom_identity.h)", identitySymbol)
		}
		p.identity = &romIdentity{int(f.ByteOrder.Uint32(object[4:])), int(f.ByteOrder.Uint32(object[8:])), string(object[12 : identityBytes-1])}
	}
	if object, err = linkedObject(f, symbols, superFXProgram); err != nil || object == nil {
		return p, err
	}
	if len(object) >= 12 {
		if text := linkedBytes(f, uint64(f.ByteOrder.Uint32(object[8:])), 65); len(text) == 65 && text[64] == 0 && romHash.Match(text[:64]) {
			p.superFX = string(text[:64])
			return p, nil
		}
	}
	return p, fmt.Errorf("%s names no ROM (SrGsuProgram in snesrecomp/gsu.h)", superFXProgram)
}

// linkedObject returns the bytes of a constant that the program defines once,
// or nothing. Link time optimization may put a suffix behind its name.
func linkedObject(f *elf.File, symbols []elf.Symbol, name string) ([]byte, error) {
	var found *elf.Symbol
	for i, s := range symbols {
		if base, _, _ := strings.Cut(s.Name, "."); base != name || s.Section == elf.SHN_UNDEF {
			continue
		}
		if found != nil {
			return nil, fmt.Errorf("the program has two %s", name)
		}
		found = &symbols[i]
	}
	if found == nil {
		return nil, nil
	}
	if int(found.Section) < len(f.Sections) {
		if data := sectionBytes(f.Sections[found.Section], found.Value, found.Size); len(data) != 0 {
			return data, nil
		}
	}
	return nil, fmt.Errorf("%s has no bytes in the program", name)
}

// linkedBytes returns what the program loads at an address, or nothing.
func linkedBytes(f *elf.File, address, size uint64) []byte {
	for _, s := range f.Sections {
		if data := sectionBytes(s, address, size); data != nil {
			return data
		}
	}
	return nil
}

func sectionBytes(s *elf.Section, address, size uint64) []byte {
	if s.Type != elf.SHT_PROGBITS || s.Flags&elf.SHF_ALLOC == 0 || address < s.Addr || address-s.Addr > s.Size || size > s.Size-(address-s.Addr) {
		return nil
	}
	data := make([]byte, size)
	if _, err := s.ReadAt(data, int64(address-s.Addr)); err != nil {
		return nil
	}
	return data
}

// contradiction says why a cartridge with these ROMs and this program cannot
// be right, or nothing. All of them have to be the one ROM that the code was
// made from: translated code is wrong for the data of any other. If the code
// does not say, they still have to be the same one.
func (p programROM) contradiction(n *namedROMs) string {
	known := cartridgeROM{content: p.superFX}
	made, sizes := "the program's code was made from", "the program itself"
	if id := p.identity; id != nil {
		if why := id.shape().contradiction(); why != "" {
			return "the program's own " + identitySymbol + " cannot be: " + why
		}
		if p.superFX != "" && p.superFX != id.hash {
			return fmt.Sprintf("the Super FX code was made from the ROM with SHA-256 %s, but the other code from %s", p.superFX, id.hash)
		}
		known = cartridgeROM{romShape: *id.shape(), content: id.hash}
	}
	for _, rom := range n.all() {
		if known.content == "" {
			known.content, made = rom.content, rom.path+" has"
		}
		if rom.content != known.content {
			return fmt.Sprintf("%s has the ROM with SHA-256 %s, but %s %s", rom.path, rom.content, made, known.content)
		}
		if !rom.sized() {
			continue
		}
		if !known.sized() {
			known.romShape, sizes = rom.romShape, rom.path
		}
		if rom.Payload != known.Payload || rom.RAM != known.RAM {
			return fmt.Sprintf("%s has %d bytes and %d of save RAM for the program's ROM, but %s %d and %d",
				rom.path, rom.Payload, rom.RAM, sizes, known.Payload, known.RAM)
		}
	}
	return ""
}

// shape is what the runtime allocates for the ROM of the cartridge, or nil if
// nothing says that.
func (p programROM) shape(n *namedROMs) *romShape {
	switch {
	case n.inside != nil:
		return &n.inside.romShape
	case n.card != nil:
		return &n.card.romShape
	case p.identity != nil:
		return p.identity.shape()
	case n.report != nil && n.report.sized():
		return &n.report.romShape
	}
	return nil
}

// starts fails for a cartridge that would not start with that ROM.
func (p programROM) starts(n *namedROMs) error {
	whole := func(rom *cartridgeROM) error {
		if rom == nil || rom.File == rom.Payload {
			return nil
		}
		return fmt.Errorf("%s has a copier header of %d bytes. The program compares the whole file, so use the ROM without it", rom.path, rom.File-rom.Payload)
	}
	switch {
	case n.inside != nil && p.superFX != "":
		return whole(n.inside)
	case n.inside != nil:
		return nil
	case p.identity == nil:
		return errors.New("the cartridge has no ROM, and nothing settles which one it takes from a card. " + olderCode + ". For your own use, the ROM can also go into the cartridge as rom.sfc (the first argument of make_nds.sh)")
	}
	return whole(n.card)
}
