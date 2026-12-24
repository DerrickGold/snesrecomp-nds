package main

import (
	"crypto/sha256"
	"encoding/json"
	"errors"
	"fmt"
	"io/fs"
	"os"
	"path/filepath"
	"slices"
	"strings"
)

// cartridgeROM is a ROM that the build names for a cartridge, or what the
// compiler's program report says about it.
type cartridgeROM struct {
	romShape
	path    string
	content string // SHA-256 of the ROM without a copier header
}

// sized reports whether more than the hash is known.
func (r *cartridgeROM) sized() bool { return r.File != 0 }

// namedROMs is what a build says about the ROM of its cartridge. Each of them
// may be nil, and all of them have to be the same ROM.
type namedROMs struct {
	inside *cartridgeROM // rom.sfc among the files of the cartridge
	card   *cartridgeROM // the file for the card
	report *cartridgeROM // the program report of the build
}

func (n *namedROMs) all() []*cartridgeROM {
	return slices.DeleteFunc([]*cartridgeROM{n.inside, n.card, n.report}, func(r *cartridgeROM) bool { return r == nil })
}

// romSources are the options that name a ROM. Each may be empty.
type romSources struct{ nitrofs, rom, report string }

func (s romSources) read() (*namedROMs, error) {
	var n namedROMs
	var err error
	if s.nitrofs != "" {
		inside := filepath.Join(s.nitrofs, "rom.sfc")
		if _, err := os.Stat(inside); err == nil {
			if err := exactName(s.nitrofs, "rom.sfc"); err != nil {
				return nil, err
			}
			if n.inside, err = readROMFile(inside); err != nil {
				return nil, err
			}
		} else if !errors.Is(err, fs.ErrNotExist) {
			return nil, err
		}
	}
	if s.rom != "" {
		if n.card, err = readROMFile(s.rom); err != nil {
			return nil, err
		}
	}
	if s.report != "" {
		if n.report, err = readReportedROM(s.report); err != nil {
			return nil, err
		}
	}
	return &n, nil
}

// exactName fails if only a disk that ignores case has the file. NitroFS
// does not, so the program would not find it.
func exactName(dir, name string) error {
	files, err := os.ReadDir(dir)
	if err != nil {
		return err
	}
	other := ""
	for _, f := range files {
		switch {
		case f.Name() == name:
			return nil
		case strings.EqualFold(f.Name(), name):
			other = f.Name()
		}
	}
	return fmt.Errorf("the ROM in %s has to be named %s, not %s", dir, name, other)
}

func readROMFile(path string) (*cartridgeROM, error) {
	data, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}
	shape, err := readROM(data)
	if err != nil {
		return nil, fmt.Errorf("%s: %w", path, err)
	}
	return &cartridgeROM{romShape: shape, path: path, content: fmt.Sprintf("%x", sha256.Sum256(data[shape.File-shape.Payload:]))}, nil
}

// readReportedROM reads the rom block of a program report. An older compiler
// left out its sizes or all of it. Without a hash there is nothing to compare,
// and it returns nil.
func readReportedROM(path string) (*cartridgeROM, error) {
	// What is not there is not known, and 0 is an answer.
	var report struct {
		Routines json.RawMessage `json:"routines"`
		ROM      struct {
			Hash    string `json:"raw_sha256"` // of the file
			Content string `json:"sha256"`     // of the ROM in it
			Bytes   *int   `json:"bytes"`      // of the ROM
			Loading struct {
				File    *int `json:"file_bytes"`
				Payload *int `json:"payload_bytes"`
				Image   *int `json:"image_bytes"`
				RAM     *int `json:"save_ram_bytes"`
			} `json:"loading"`
		} `json:"rom"`
	}
	if err := loadJSON(path, &report); err != nil {
		return nil, err // it names the file
	}
	if report.Routines == nil {
		return nil, fmt.Errorf("%s is not what v2regen regen --program-report writes", path)
	}
	info := report.ROM
	if info.Content == "" {
		return nil, nil
	}
	rom := &cartridgeROM{path: path, content: info.Content}
	l := info.Loading
	if l.File == nil || l.Payload == nil || l.Image == nil || l.RAM == nil {
		return rom, nil
	}
	shape := romShape{*l.File, *l.Payload, *l.Image, *l.RAM}
	why := shape.contradiction()
	if why == "" && info.Bytes != nil && *info.Bytes != shape.Payload {
		why = fmt.Sprintf("a ROM of %d bytes, but %d in loading", *info.Bytes, shape.Payload)
	}
	if same := info.Hash == info.Content; why == "" && same != (shape.File == shape.Payload) {
		why = "the hashes of the file and of its ROM have to differ if there is a copier header, and only then"
	}
	if why != "" {
		return nil, fmt.Errorf("%s contradicts itself: %s", path, why)
	}
	rom.romShape = shape
	return rom, nil
}
