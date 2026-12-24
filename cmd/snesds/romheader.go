package main

import (
	"encoding/binary"
	"fmt"
)

// romShape is what the runtime loads a ROM file as. The names are those of
// loading in the compiler's reports, which have the same facts.
type romShape struct {
	File    int `json:"file_bytes"`     // as stored, with a copier header
	Payload int `json:"payload_bytes"`  // without one
	Image   int `json:"image_bytes"`    // the power of two that sr_rom_prepare mirrors it to
	RAM     int `json:"save_ram_bytes"` // what the header asks for
}

const (
	// copierHeader is what some dumps have in front of the ROM.
	copierHeader = 0x200
	smallestROM  = 0x8000
	largestImage = 1 << 30 // sr_rom_prepare makes no image over INT_MAX
)

// mirrored is the size of the image that sr_rom_prepare makes of a ROM.
func mirrored(payload int) int {
	image := smallestROM
	for image < payload {
		image *= 2
	}
	return image
}

// contradiction says why the runtime makes these sizes of no file at all, or
// nothing. A report can be damaged, edited or written by other rules, and a
// cartridge that counts too little stops at boot.
func (s romShape) contradiction() string {
	switch header := s.File - s.Payload; {
	case s.File < smallestROM:
		return fmt.Sprintf("a file of %d bytes, but the runtime loads none under %d", s.File, smallestROM)
	case header != 0 && header != copierHeader:
		return fmt.Sprintf("a ROM of %d bytes in a file of %d, but a copier header has %d", s.Payload, s.File, copierHeader)
	case s.Payload > largestImage:
		return fmt.Sprintf("a ROM of %d bytes, but the runtime loads none over %d", s.Payload, largestImage)
	case s.Image != mirrored(s.Payload):
		return fmt.Sprintf("an image of %d bytes for a ROM of %d, but the runtime makes one of %d", s.Image, s.Payload, mirrored(s.Payload))
	case s.RAM != 0 && (s.RAM < 0x400 || s.RAM > 0x400<<21 || s.RAM&(s.RAM-1) != 0):
		return fmt.Sprintf("save RAM of %d bytes, but a header asks for 0 or a power of two from 1024", s.RAM)
	}
	return ""
}

// readROM follows sr_rom_analyze_reader in the runtime's snes/rom.c, so that
// it settles on the same header.
func readROM(rom []byte) (romShape, error) {
	var best romShape
	found, top := false, 0
	for _, at := range []int{0x7fc0, 0x81c0, 0xffc0, 0x101c0} {
		if len(rom) < smallestROM || at+0x40 > len(rom) {
			continue
		}
		h := rom[at : at+0x40]
		score := 0
		add := func(ok bool, yes, no int) {
			if ok {
				score += yes
			} else {
				score += no
			}
		}
		speed, content, chips, coprocessor := h[0x15]>>4, h[0x15]&15, h[0x16]&15, h[0x16]>>4
		add(speed == 2 || speed == 3, 5, -4)
		add(content <= 3 || content == 5, 5, -2)
		add(coprocessor <= 5 || coprocessor >= 14, 5, -2)
		add(chips <= 6 || chips == 9 || chips == 10, 5, -2)
		add(h[0x19] <= 0x14, 5, -2)
		add(binary.LittleEndian.Uint16(h[0x1c:])+binary.LittleEndian.Uint16(h[0x1e:]) == 0xffff, 8, -6)
		reset := int(binary.LittleEndian.Uint16(h[0x3c:]))
		add(reset >= 0x8000, 8, -20)
		// The bank ends with this header, so the file has all of it.
		switch rom[at+0x40-0x8000+reset&0x7fff] {
		case 0x78, 0x18:
			score += 6
		case 0x4c, 0x5c, 0x9c:
			score += 3
		case 0x00, 0xff, 0xdb:
			score -= 6
		}
		if found && score <= top {
			continue
		}
		found, top = true, score
		best = romShape{File: len(rom), Payload: len(rom)}
		if at == 0x81c0 || at == 0x101c0 {
			best.Payload -= copierHeader
		}
		best.Image = mirrored(best.Payload)
		if chips != 0 && chips != 3 && h[0x18] < 22 {
			best.RAM = 0x400 << h[0x18]
		}
	}
	if !found {
		return best, fmt.Errorf("no SNES header in %d bytes", len(rom))
	}
	return best, nil
}
