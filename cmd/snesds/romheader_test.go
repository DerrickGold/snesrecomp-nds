package main

import (
	"debug/elf"
	"fmt"
	"math/rand/v2"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
)

// residentNeed is what the model counts for a program that keeps its ROM in memory.
func residentNeed(t *testing.T, file []byte) int {
	t.Helper()
	shape, err := readROM(file)
	if err != nil {
		t.Fatal(err)
	}
	global := elf.ST_INFO(elf.STB_GLOBAL, elf.STT_NOTYPE)
	h, err := bootHeapOf([]elf.Symbol{
		{Name: "__end__", Info: global, Section: elf.SHN_ABS, Value: 0x02000000},
		{Name: bootHeapLimit, Info: global, Section: elf.SHN_ABS, Value: 0x02400000},
		{Name: bootHeapROM + "page_bytes", Info: global, Section: elf.SHN_ABS, Value: 0},
		{Name: bootHeapROM + "copies", Info: global, Section: elf.SHN_ABS, Value: 3},
	}, &shape)
	if err != nil {
		t.Fatal(err)
	}
	return h.Need
}

func withCopierHeader(rom []byte) []byte { return append(make([]byte, 0x200), rom...) }

func TestResidentROM(t *testing.T) {
	const kib = 1 << 10
	for _, tc := range []struct {
		name string
		file []byte
		want int // worked out by hand: the file and two images, each with 8 bytes of malloc's own
	}{
		{"power of two", testROM(512*kib, 0, 0), 524296 + 2*524296},
		{"copier header", withCopierHeader(testROM(512*kib, 0, 0)), 524808 + 2*524296},
		{"768 KiB", testROM(768*kib, 0, 0), 786440 + 2*1048584},
		{"768 KiB with a copier header", withCopierHeader(testROM(768*kib, 0, 0)), 786952 + 2*1048584},
		{"1.5 MiB", testROM(1536*kib, 0, 0), 1572872 + 2*2097160},
		{"768 KiB with save RAM", testROM(768*kib, 2, 1), 786440 + 2*1048584 + 2056},
	} {
		if got := residentNeed(t, tc.file); got != tc.want {
			t.Errorf("%s: the model counts %d bytes, loading takes %d", tc.name, got, tc.want)
		}
	}
}

// A program that reads the ROM in pages has one byte for each page of the
// payload, and loads no payload that would have to be mirrored.
func TestPagedROM(t *testing.T) {
	const kib = 1 << 10
	for _, tc := range []struct {
		name string
		file []byte
		page int
		want int // bytes of the page map, or 0 if the program refuses the ROM
	}{
		{"power of two", testROM(512*kib, 0, 0), 8 * kib, 72},
		{"copier header", withCopierHeader(testROM(512*kib, 0, 0)), 8 * kib, 72},
		{"768 KiB", testROM(768*kib, 0, 0), 8 * kib, 0},
		{"768 KiB with a copier header", withCopierHeader(testROM(768*kib, 0, 0)), 8 * kib, 0},
		{"smaller than a page", testROM(32*kib, 0, 0), 64 * kib, 0},
	} {
		p := newHeapPort(t)
		p.link(100000, map[string]int{bootHeapPart + "runtime": 90000})
		none, some := "abs "+bootHeapROM+"page_bytes, 0\n", fmt.Sprintf("abs %spage_bytes, %d\n", bootHeapROM, tc.page)
		p.write("game.s", strings.Replace(contents(t, p.path("game.s")), none, some, 1))
		p.assemble()
		p.write("game.sfc", string(tc.file))
		if got := p.report("--rom", "game.sfc").BootHeap; tc.want != 0 && got.Parts["page_map"] != tc.want || (got.Refused == "") != (tc.want != 0) {
			t.Errorf("%s: page map %d, refused %q", tc.name, got.Parts["page_map"], got.Refused)
		}
		out, err := p.tool("boot-heap", "--elf", portELF, "--rom", "game.sfc")
		if (err == nil) != (tc.want != 0) || err != nil && !strings.Contains(out, "It would stop at boot") {
			t.Errorf("%s: %v\n%s", tc.name, err, out)
		}
		if out, made := p.pack(); made != (tc.want != 0) {
			t.Errorf("%s: made %v\n%s", tc.name, made, out)
		}
	}
}

// loadHarness does what LoadRom and SnesInit do with a ROM, and reports the
// most heap that it had in use, as malloc on the DS would count it.
const loadHarness = `
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static size_t in_use, peak;
static size_t chunk(size_t n) { return n + 11 < 16 ? 16 : (n + 11) & ~(size_t)7; }
void *test_malloc(size_t n) {
    size_t *p = malloc(n + 16);
    p[0] = chunk(n);
    if ((in_use += p[0]) > peak) peak = in_use;
    return p + 2;
}
void *test_calloc(size_t n, size_t size) { return memset(test_malloc(n * size), 0, n * size); }
void test_free(void *p) {
    if (!p) return;
    size_t *start = (size_t *)p - 2;
    in_use -= start[0];
    free(start);
}
#define malloc test_malloc
#define calloc test_calloc
#define free test_free
#include "snes/cart_map.c"
#include "snes/cart.c"
#include "snes/rom.c"
#include "snes/snes_other.c"
/* The cart reports writes to these. Loading makes none. */
SrEventMask g_sr_runner_event_mask;
void sr_runner_emit_memory_write(Snes *snes, SrMemoryRegion region, uint32_t address,
                                 uint32_t previous_value, uint32_t value, uint32_t width_bytes) {}
int main(void) {
    size_t size;
    int patches;
    while (scanf("%zu %d", &size, &patches) == 2) {
        static Snes snes;
        Cart *cart = cart_init(&snes);
        snes.cart = cart;
        in_use = peak = 0;
        uint8_t *file = calloc(size, 1);
        while (patches--) {
            size_t at;
            unsigned value;
            if (scanf("%zu %u", &at, &value) != 2) return 1;
            file[at] = (uint8_t)value;
        }
        const bool loaded = snes_loadRom(&snes, file, (int)size);
        printf("%zu\n", loaded ? peak : 0);
        free(file);
        cart_free(cart);
    }
    return 0;
}
`

// runtimeSources finds a checkout of the runtime for tests that compare with it.
func runtimeSources(t *testing.T) string {
	t.Helper()
	for _, dir := range []string{os.Getenv("SNESDS_RUNTIME"), "../../../snesrecomp-go/runtime"} {
		if dir == "" {
			continue
		}
		if _, err := os.Stat(filepath.Join(dir, "src/snes/rom.c")); err == nil {
			return dir
		}
	}
	t.Skip("SNESDS_RUNTIME does not name the runtime")
	return ""
}

// What the model counts is what the runtime allocates, for files of any size,
// with and without a copier header and with any headers at the four places.
func TestResidentROMFollowsTheRuntime(t *testing.T) {
	dir := runtimeSources(t)
	cc, err := exec.LookPath("cc")
	if err != nil {
		t.Skip("no C compiler")
	}
	source, tool := filepath.Join(t.TempDir(), "load.c"), filepath.Join(t.TempDir(), "load")
	if err := os.WriteFile(source, []byte(loadHarness), 0o600); err != nil {
		t.Fatal(err)
	}
	if out, err := exec.Command(cc, "-std=c11", "-O1", "-w", "-I"+dir+"/src", "-I"+dir+"/src/runner", "-I"+dir+"/include", source, "-o", tool).CombinedOutput(); err != nil {
		t.Fatalf("%v\n%s", err, out)
	}
	random := rand.New(rand.NewPCG(18, 26))
	pick := func(values ...byte) byte { return values[random.IntN(len(values))] }
	var input strings.Builder
	var want []int
	for range 3000 {
		payload := (32 + 16*random.IntN(64)) << 10
		if random.IntN(3) == 0 {
			payload = 0x8000 << random.IntN(6)
		}
		file := make([]byte, payload+random.IntN(2)*copierHeader)
		for _, at := range []int{0x7fc0, 0x81c0, 0xffc0, 0x101c0} {
			if at+0x40 > len(file) || random.IntN(4) == 0 {
				continue // no header there
			}
			h := file[at : at+0x40]
			h[0x15] = pick(0x20, 0x21, 0x23, 0x30, 0x31, 0x25, 0x44, byte(random.IntN(256)))
			h[0x16] = pick(0, 1, 2, 3, 5, 0x13, 0x59, 0x5a, 0x67, byte(random.IntN(256)))
			h[0x18] = pick(0, 1, 3, 5, 7, 22, 255) // 8 to 21 would take up to 2 GiB
			h[0x19] = pick(0, 1, 0x14, 0x15)
			sum := uint16(random.IntN(1 << 16))
			le.PutUint16(h[0x1c:], sum)
			le.PutUint16(h[0x1e:], ^sum)
			h[0x1f] ^= pick(0, 1)
			reset := []int{0x8000, 0xff00, 0x7fff, 0x1234}[random.IntN(4)]
			le.PutUint16(h[0x3c:], uint16(reset))
			file[at+0x40-0x8000+reset&0x7fff] = pick(0x78, 0x18, 0x4c, 0x5c, 0x9c, 0, 0xff, 0xdb, 0xea)
		}
		fmt.Fprint(&input, len(file), " ")
		var bytes []string
		for at, value := range file {
			if value != 0 {
				bytes = append(bytes, fmt.Sprint(at, " ", value))
			}
		}
		fmt.Fprintln(&input, len(bytes), strings.Join(bytes, " "))
		want = append(want, residentNeed(t, file))
	}
	cmd := exec.Command(tool)
	cmd.Stdin = strings.NewReader(input.String())
	out, err := cmd.Output()
	if err != nil {
		t.Fatal(err)
	}
	got := strings.Fields(string(out))
	if len(got) != len(want) {
		t.Fatalf("%d answers for %d files", len(got), len(want))
	}
	wrong := 0
	for i := range got {
		if got[i] != fmt.Sprint(want[i]) {
			if wrong++; wrong <= 5 {
				t.Errorf("file %d: loading takes %s bytes, the model counts %d", i, got[i], want[i])
			}
		}
	}
	if wrong > 5 {
		t.Errorf("%d of %d files are counted wrong", wrong, len(want))
	}
}
