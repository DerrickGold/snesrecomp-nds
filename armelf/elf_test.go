package armelf

import (
	"bytes"
	"debug/elf"
	"encoding/binary"
	"os"
	"path/filepath"
	"testing"
)

// Make a linked Thumb function and a pointer to function + 4. This exercises
// the same symbol numbering and linked addend as --emit-relocs without an SDK.
func imageFile(t *testing.T, symbol uint32) string {
	t.Helper()
	const base = 0x02000000
	const sections = 5
	var b bytes.Buffer
	appendPart := func(v any) {
		t.Helper()
		if err := binary.Write(&b, binary.LittleEndian, v); err != nil {
			t.Fatal(err)
		}
	}
	h := elf.Header32{Type: uint16(elf.ET_EXEC), Machine: uint16(elf.EM_ARM), Version: 1, Ehsize: 52, Shoff: 52, Shentsize: 40, Shnum: sections}
	copy(h.Ident[:], "\x7fELF\x01\x01\x01")
	appendPart(h)
	const data = 52 + sections*40
	appendPart(elf.Section32{})
	appendPart(elf.Section32{Type: uint32(elf.SHT_PROGBITS), Flags: uint32(elf.SHF_ALLOC | elf.SHF_EXECINSTR), Addr: base, Off: data, Size: 8})
	appendPart(elf.Section32{Type: uint32(elf.SHT_STRTAB), Off: data + 8, Size: 4})
	appendPart(elf.Section32{Type: uint32(elf.SHT_SYMTAB), Off: data + 12, Size: 32, Link: 2, Info: 1, Entsize: 16})
	appendPart(elf.Section32{Type: uint32(elf.SHT_REL), Off: data + 44, Size: 16, Link: 3, Info: 1, Entsize: 8})
	appendPart([]uint32{0x47704770, base + 5})
	b.WriteString("\x00fn\x00")
	appendPart(elf.Sym32{})
	appendPart(elf.Sym32{Name: 1, Value: base + 1, Size: 4, Info: elf.ST_INFO(elf.STB_GLOBAL, elf.STT_FUNC), Shndx: 1})
	appendPart(elf.Rel32{Off: base, Info: symbol<<8 | 10})
	appendPart(elf.Rel32{Off: base + 4, Info: symbol<<8 | ABS32})
	file := filepath.Join(t.TempDir(), "test.elf")
	if err := os.WriteFile(file, b.Bytes(), 0600); err != nil {
		t.Fatal(err)
	}
	return file
}

func TestThumbSymbolsAndLinkedPointers(t *testing.T) {
	path := imageFile(t, 1)
	img, err := Read(path, true)
	if err != nil {
		t.Fatal(err)
	}
	if len(img.Symbols) != 1 || len(img.Relocations) != 2 || img.Symbols[0].Name != "fn" || img.Symbols[0].Address != 0x02000000 {
		t.Fatal(img)
	}
	if len(img.Sections) != 1 || img.Sections[0].Address != 0x02000000 || img.Sections[0].Size != 8 {
		t.Fatal(img.Sections)
	}
	branch, pointer := img.Relocations[0], img.Relocations[1]
	if !BranchRelocation(branch.Kind) || branch.Target != img.Symbols[0] || branch.Address != 0x02000000 || pointer.Address != 0x02000005 || BranchRelocation(pointer.Kind) {
		t.Fatal(img)
	}
	if got, err := Read(path, false); err != nil || len(got.Symbols) != 1 || len(got.Relocations) != 0 {
		t.Fatal(got, err)
	}
}

func TestRejectInvalidSymbolIndex(t *testing.T) {
	if _, err := Read(imageFile(t, 2), true); err == nil {
		t.Fatal("accepted out-of-range symbol")
	}
}
