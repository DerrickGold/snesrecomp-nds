package main

import (
	"encoding/binary"
	"fmt"
	"io"
	"math"
	"os"
	"path/filepath"
	"regexp"
	"slices"
	"strconv"
)

var le = binary.LittleEndian
var pageName = regexp.MustCompile(`^p([0-9a-f]{4})-s([0-9]+)\.bin$`)

// PGAR is indexed by page * slots + slot. Missing slots have two zero words.
// Stream the images after the directory to avoid keeping two copies in RAM.
func packPages(args []string) error {
	if len(args) != 2 {
		return fmt.Errorf("pack-pages expects PAGES OUTPUT")
	}
	files, err := readDirFiles(args[0], "*.bin")
	if err != nil {
		return err
	}
	type image struct {
		path       string
		page, slot int
		size       int64
	}
	var images []image
	pages, slots := 0, 0
	for _, path := range files {
		m := pageName.FindStringSubmatch(filepath.Base(path))
		if m == nil {
			continue
		}
		page, _ := hexNum(m[1])
		slot, e := strconv.Atoi(m[2])
		if e != nil || slot > 65535 {
			return fmt.Errorf("invalid slot in %s", path)
		}
		stat, e := os.Stat(path)
		if e != nil {
			return e
		}
		if stat.Size() == 0 {
			return fmt.Errorf("empty native page image %s", path)
		}
		images = append(images, image{path, page, slot, stat.Size()})
		pages = max(pages, page+1)
		slots = max(slots, slot+1)
	}
	if len(images) == 0 {
		return fmt.Errorf("no native pages found in %s", args[0])
	}
	slices.SortFunc(images, func(a, b image) int { return (a.page-b.page)*slots + a.slot - b.slot })
	pos := int64(16) + 8*int64(pages)*int64(slots)
	if pos > math.MaxUint32 {
		return fmt.Errorf("page directory exceeds 32-bit archive capacity")
	}
	err = writeArchive(args[1], func(f *os.File) error {
		if err := binary.Write(f, le, [4]uint32{0x52414750, uint32(slots), uint32(pages), 0}); err != nil {
			return err
		}
		previous := -1
		for _, im := range images {
			idx := im.page*slots + im.slot
			if idx == previous {
				return fmt.Errorf("duplicate slot in %s", im.path)
			}
			previous = idx
			pos = (pos + 3) &^ 3
			if im.size > math.MaxUint32-pos {
				return fmt.Errorf("archive exceeds 32-bit capacity")
			}
			var entry [8]byte
			le.PutUint32(entry[:], uint32(pos))
			le.PutUint32(entry[4:], uint32(im.size))
			if _, err = f.WriteAt(entry[:], 16+8*int64(idx)); err != nil {
				return err
			}
			if _, err = f.Seek(pos, io.SeekStart); err != nil {
				return err
			}
			src, e := os.Open(im.path)
			if e != nil {
				return e
			}
			_, e = io.CopyN(f, src, im.size)
			src.Close()
			if e != nil {
				return e
			}
			pos += im.size
		}
		return nil
	})
	if err == nil {
		fmt.Printf("%s: %d images, %d pages x %d slots, %d bytes\n", filepath.Base(args[1]), len(images), pages, slots, pos)
	}
	return err
}

func writeArchive(path string, generate func(*os.File) error) error {
	f, err := os.CreateTemp(filepath.Dir(path), ".pgar-*")
	if err != nil {
		return err
	}
	defer os.Remove(f.Name())
	err = generate(f)
	closeErr := f.Close()
	if err != nil {
		return err
	}
	if closeErr != nil {
		return closeErr
	}
	return os.Rename(f.Name(), path)
}

func fixARM7(args []string) error {
	if len(args) != 1 {
		return fmt.Errorf("fix-arm7 expects CARTRIDGE")
	}
	f, err := os.OpenFile(args[0], os.O_RDWR, 0)
	if err != nil {
		return err
	}
	defer f.Close()
	var header [0x160]byte
	if _, err = io.ReadFull(f, header[:]); err != nil {
		return err
	}
	for _, offset := range []int{0x34, 0x38} {
		le.PutUint32(header[offset:], 0x02380000)
	}
	crc := uint16(0xffff)
	for _, b := range header[:0x15e] {
		crc ^= uint16(b)
		for range 8 {
			if crc&1 != 0 {
				crc = (crc >> 1) ^ 0xa001
			} else {
				crc >>= 1
			}
		}
	}
	le.PutUint16(header[0x15e:], crc)
	if _, err = f.WriteAt(header[:], 0); err != nil {
		return err
	}
	fmt.Printf("%s: ARM9 %#x+%#x, ARM7 -> 0x02380000\n", filepath.Base(args[0]), le.Uint32(header[0x28:]), le.Uint32(header[0x2c:]))
	return nil
}
