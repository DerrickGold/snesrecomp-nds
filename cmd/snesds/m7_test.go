package main

import (
	"bytes"
	"encoding/binary"
	"encoding/csv"
	"image/png"
	"io"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func TestM7History(t *testing.T) {
	var b bytes.Buffer
	put := func(v any) {
		t.Helper()
		if err := binary.Write(&b, binary.LittleEndian, v); err != nil {
			t.Fatal(err)
		}
	}
	b.WriteString(m7Magic)
	put([6]uint32{m7Size, 2, 12, 39, 1024, m7Screen})
	f := m7Frame{VBlank: 39, Flags: 128 | 16 | 2, First: 32, End: 34}
	f.Rows[32] = m7Row{A: 256, B: -1, X: -5, Y: 10}
	f.Rows[33] = m7Row{A: 256, X: -6, Y: 10}
	put(f)
	f.VBlank++
	f.Rows[33] = m7Row{Y: 1 << 27}
	put(f)
	put(uint16(31))
	b.Write(make([]byte, m7Screen-2))
	b.WriteString("M7ND")
	put(uint32(12))
	if b.Len() != 40+2*m7Size+m7Screen {
		t.Fatal("capture ABI size")
	}
	data := append(append(bytes.Clone(b.Bytes()), b.Bytes()[:99]...), b.Bytes()...)
	if m7Decode(b.Bytes()[:b.Len()-1], io.Discard, io.Discard, false, "") == nil {
		t.Fatal("missing trailer accepted")
	}
	dir := t.TempDir()
	var out, warn bytes.Buffer
	if err := m7Decode(data, &out, &warn, false, dir); err != nil {
		t.Fatal(err)
	}
	table, err := csv.NewReader(&out).ReadAll()
	if err != nil || len(table) != 5 || table[4][0] != "2" || table[4][1] != "12" || table[1][2] != "1" || table[2][2] != "0" || !strings.Contains(warn.String(), "99 bytes") {
		t.Fatal(table, err, warn.String())
	}
	for i, k := range table[0] {
		if k == "overflow_rows" || k == "step_mismatches" || k == "zero_rows" {
			if table[1][i] != "0" || table[2][i] != "1" {
				t.Fatal(k, table[1][i], table[2][i])
			}
		}
	}
	im, err := os.Open(filepath.Join(dir, "capture-002.png"))
	if err != nil {
		t.Fatal(err)
	}
	defer im.Close()
	shot, err := png.Decode(im)
	if err != nil {
		t.Fatal(err)
	}
	if r, g, b, _ := shot.At(0, 0).RGBA(); r != 65535 || g != 0 || b != 0 {
		t.Fatal(r, g, b)
	}
	out.Reset()
	if err := m7Decode(b.Bytes(), &out, io.Discard, true, ""); err != nil {
		t.Fatal(err)
	}
	table, err = csv.NewReader(&out).ReadAll()
	if err != nil || len(table) != 5 || !strings.Contains(strings.Join(table[1], ","), "32,256,-1,0,0,-5,10,") {
		t.Fatal(table, err)
	}
}

func TestM7MixedStridesAndEndTags(t *testing.T) {
	var log bytes.Buffer
	write := func(v any) {
		t.Helper()
		if err := binary.Write(&log, binary.LittleEndian, v); err != nil {
			t.Fatal(err)
		}
	}
	appendMarker := func(marker uint32, probe *m7Probe) {
		size := uint32(m7Size)
		if probe != nil {
			size += m7ProbeSize
		}
		log.WriteString(m7Magic)
		write([6]uint32{size, 1, marker, 2, 0, 0})
		write(m7Frame{VBlank: 2, End: 1, Flags: 128})
		if probe != nil {
			write(*probe)
		}
		log.WriteString("M7ND")
		write(marker)
	}
	appendMarker(1, nil)
	appendMarker(2, &m7Probe{Kind: 1, Exmem: 0x8000, Expected: 0x1301, Observed: 0x1801})
	for i, tag := range []uint32{63, 1, 24, 62, 0} {
		appendMarker(uint32(i+3), &m7Probe{Kind: 2, Expected: 0x3f17, Observed: tag<<8 | 0x17, Split: [4]uint32{20, 1, 21, 3}})
	}
	appendMarker(8, &m7Probe{})
	for _, rows := range []bool{false, true} {
		var out, warn bytes.Buffer
		if err := m7Decode(log.Bytes(), &out, &warn, rows, ""); err != nil {
			t.Fatal(err)
		}
		table, err := csv.NewReader(&out).ReadAll()
		if err != nil || len(table) != 9 || warn.Len() != 0 {
			t.Fatal(err, len(table), warn.String())
		}
		col := map[string]int{}
		for i, field := range table[0] {
			col[field] = i
		}
		if table[1][col["priority"]] != "" || table[2][col["priority"]] != "7" ||
			table[2][col["end_miss"]] != "true" || table[3][col["priority"]] != "9" ||
			table[3][col["end_miss"]] != "false" || table[4][col["split9_misses"]] != "3" ||
			table[8][col["end_miss"]] != "" {
			t.Fatal(table)
		}
		for j, want := range []string{"0", "1", "24", "62+", "unknown"} {
			if got := table[3+j][col["lines_behind"]]; got != want {
				t.Errorf("marker %d got %q, want %q", 3+j, got, want)
			}
		}
	}
}
