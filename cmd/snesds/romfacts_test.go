package main

import (
	"fmt"
	"math/rand"
	"path/filepath"
	"strings"
	"testing"
)

// romLoading is the loading block of a report.
func romLoading(file, payload, image, ram int) string {
	return fmt.Sprintf(`, "loading": {"file_bytes": %d, "payload_bytes": %d, "image_bytes": %d, "save_ram_bytes": %d}`, file, payload, image, ram)
}

// Packaging counts what a report says, so it checks that against the runtime's
// rules on its own. A size that is too small would only show at boot.
func TestROMFactsOfReports(t *testing.T) {
	const kib = 1 << 10
	for _, tc := range []struct {
		name                      string
		file, payload, image, ram int
		want                      string // empty if it makes a cartridge
	}{
		{"768 KiB", 768 * kib, 768 * kib, 1024 * kib, 0, ""},
		{"768 KiB, not expanded", 768 * kib, 768 * kib, 768 * kib, 0, "an image of 786432 bytes for a ROM of 786432, but the runtime makes one of 1048576"},
		{"768 KiB, expanded too far", 768 * kib, 768 * kib, 2048 * kib, 0, "makes one of 1048576"},
		{"768 KiB with a copier header", 768*kib + 512, 768 * kib, 1024 * kib, 0, ""},
		{"768 KiB with a copier header, not expanded", 768*kib + 512, 768 * kib, 768 * kib, 0, "makes one of 1048576"},
		{"half a copier header", 768*kib + 256, 768 * kib, 1024 * kib, 0, "a ROM of 786432 bytes in a file of 786688, but a copier header has 512"},
		{"two copier headers", 768*kib + 1024, 768 * kib, 1024 * kib, 0, "a copier header has 512"},
		{"a ROM larger than its file", 768 * kib, 768*kib + 512, 1024 * kib, 0, "a copier header has 512"},
		{"a header that the ROM still has", 1024*kib + 512, 1024*kib + 512, 1024 * kib, 0, "makes one of 2097152"},
		{"a power of two", 1024 * kib, 1024 * kib, 1024 * kib, 0, ""},
		{"a power of two, expanded", 1024 * kib, 1024 * kib, 2048 * kib, 0, "makes one of 1048576"},
		{"one byte more", 1024*kib + 1, 1024*kib + 1, 1024 * kib, 0, "makes one of 2097152"},
		{"smallest", 32 * kib, 32 * kib, 32 * kib, 0, ""},
		{"smallest file with a copier header", 32 * kib, 32*kib - 512, 32 * kib, 0, ""},
		{"smallest file, image as short as its ROM", 32 * kib, 32*kib - 512, 32*kib - 512, 0, "makes one of 32768"},
		{"too small a file", 32*kib - 1, 32*kib - 1, 32 * kib, 0, "a file of 32767 bytes, but the runtime loads none under 32768"},
		{"nothing", 0, 0, 32 * kib, 0, "loads none under 32768"},
		{"negative ROM", 1024 * kib, -1, 32 * kib, 0, "a copier header has 512"},
		{"largest", 1 << 30, 1 << 30, 1 << 30, 0, ""},
		{"largest with a copier header", 1<<30 + 512, 1 << 30, 1 << 30, 0, ""},
		{"one byte more than the largest", 1<<30 + 1, 1<<30 + 1, 1 << 31, 0, "a ROM of 1073741825 bytes, but the runtime loads none over 1073741824"},
		{"no power of two holds it", 1<<62 + 1, 1<<62 + 1, 1<<62 + 1, 0, "loads none over 1073741824"},
		{"smallest save RAM", 1024 * kib, 1024 * kib, 1024 * kib, 1024, ""},
		{"save RAM of no size", 1024 * kib, 1024 * kib, 1024 * kib, 512, "save RAM of 512 bytes"},
		{"save RAM of an odd size", 1024 * kib, 1024 * kib, 1024 * kib, 6144, "save RAM of 6144 bytes"},
		{"negative save RAM", 1024 * kib, 1024 * kib, 1024 * kib, -2048, "save RAM of -2048 bytes"},
	} {
		game := make([]byte, 1)
		t.Run(tc.name, func(t *testing.T) {
			t.Parallel()
			report := programFacts(game, romLoading(tc.file, tc.payload, tc.image, tc.ram))
			if tc.file != tc.payload {
				report = strings.Replace(report, `"sha256": "`+hashOf(game), `"sha256": "`+hashOf(nil), 1)
			}
			checkReport(t, report, tc.want)
		})
	}
}

// checkReport checks a program with nothing but this report about its ROM.
func checkReport(t *testing.T, report, want string) string {
	t.Helper()
	p := newHeapPort(t)
	p.link(1<<30, runtimeHeap(4096))
	p.write("card.json", report)
	out, err := p.tool("boot-heap", "--elf", portELF, "--report", "card.json")
	if (err == nil) != (want == "") || !strings.Contains(out, want) {
		t.Errorf("%v, want %q\n%s", err, want, out)
	}
	return out
}

// The other fields of the same report say the same, or one of them is wrong.
func TestROMFactsWithinAReport(t *testing.T) {
	const size, a, b = 1 << 20, "a", "b"
	plain, headered := romLoading(size, size, size, 0), romLoading(size+512, size, size, 0)
	for _, tc := range []struct{ name, report, want string }{
		{"all of it", `"bytes": 1048576, "raw_sha256": "a", "sha256": "a"` + plain, ""},
		{"with a copier header", `"bytes": 1048576, "raw_sha256": "a", "sha256": "b"` + headered, ""},
		{"another ROM", `"bytes": 524288, "raw_sha256": "a", "sha256": "a"` + plain, "a ROM of 524288 bytes, but 1048576 in loading"},
		{"no header, and two hashes", `"raw_sha256": "a", "sha256": "b"` + plain, "the hashes of the file and of its ROM"},
		{"a header, and one hash", `"raw_sha256": "a", "sha256": "a"` + headered, "the hashes of the file and of its ROM"},
	} {
		t.Run(tc.name, func(t *testing.T) {
			t.Parallel()
			hashes := strings.NewReplacer(`"a"`, `"`+hashOf([]byte(a))+`"`, `"b"`, `"`+hashOf([]byte(b))+`"`)
			checkReport(t, `{"rom": {`+hashes.Replace(tc.report)+`}, "routines": []}`, tc.want)
		})
	}
}

// A fact that is missing is not known. That is no contradiction, and no zero.
func TestROMFactsMissing(t *testing.T) {
	game := make([]byte, 1)
	for _, field := range []string{"file_bytes", "payload_bytes", "image_bytes", "save_ram_bytes", "loading"} {
		loading := strings.Replace(romLoading(1<<20, 1<<20, 1<<20, 2048), field, "other", 1)
		t.Run(field, func(t *testing.T) {
			t.Parallel()
			if out := checkReport(t, programFacts(game, loading), ""); !strings.Contains(out, "not counted: the cartridge's save RAM") {
				t.Error(out)
			}
		})
	}
}

// A report that is wrong makes no cartridge, also for a program that needs none.
func TestPackMalformedROMReport(t *testing.T) {
	const kib = 1 << 10
	game := testROM(768*kib, 2, 1)
	for image, want := range map[int]string{1024 * kib: "", 768 * kib: "the runtime makes one of 1048576"} {
		p := newHeapPort(t)
		p.link(1<<30, runtimeHeap(4096))
		p.add(identityOf(game).source())
		p.write("nitrofs/port.txt", "port\n")
		p.write("card.json", programFacts(game, romLoading(768*kib, 768*kib, image, 2048)))
		out, err := p.run([]string{"SNESDS_FIT_REPORT=card.json"}, "sh", filepath.Join(p.root, "tools/pack_cartridge.sh"), "out.nds", portELF, "arm7.elf", "nitrofs")
		if made := p.exists("out.nds"); made != (want == "") || made != (err == nil) || !strings.Contains(out, want) {
			t.Errorf("an image of %d: %v, made %v\n%s", image, err, made, out)
		}
	}
}

// The tool's own reading of any file is one that the runtime can have, and no
// neighbour of it is.
func TestROMShapeContradiction(t *testing.T) {
	r := rand.New(rand.NewSource(1))
	for range 300 {
		file := testROM(smallestROM+r.Intn(6<<20), byte(r.Intn(16)), byte(r.Intn(24)))
		if r.Intn(2) == 0 {
			file = withCopierHeader(file)
		}
		shape, err := readROM(file)
		if err != nil {
			t.Fatal(err)
		}
		if why := shape.contradiction(); why != "" {
			t.Fatalf("%+v: %s", shape, why)
		}
		for _, change := range []func(*romShape){
			func(s *romShape) { s.File++ },
			func(s *romShape) { s.File-- },
			func(s *romShape) { s.File += 1024 },
			func(s *romShape) { s.Payload-- },
			func(s *romShape) { s.Payload += 1024 },
			func(s *romShape) { s.Image *= 2 },
			func(s *romShape) { s.Image /= 2 },
			func(s *romShape) { s.Image++ },
			func(s *romShape) { s.RAM++ },
			func(s *romShape) { s.RAM = 3 << 30 },
			func(s *romShape) { s.RAM = 4 << 30 },
		} {
			wrong := shape
			if change(&wrong); wrong.contradiction() == "" {
				t.Fatalf("accepted %+v next to %+v", wrong, shape)
			}
		}
	}
}
