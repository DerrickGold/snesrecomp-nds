package main

import (
	"bufio"
	"debug/elf"
	"encoding/binary"
	"fmt"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"reflect"
	"slices"
	"strings"
	"testing"
)

// cacheSource defines a code cache of the program, under the name that
// SNESDS_CODE_CACHE gives it.
func cacheSource(name string, slots ...codeSlot) string {
	text := fmt.Sprintf(`.data
.balign 8
.global %[1]s%[2]s
.type %[1]s%[2]s, %%object
.size %[1]s%[2]s, 40
%[1]s%[2]s: .word %[2]s_slots, %[3]d
.space 32
%[2]s_slots:
`, codeCacheName, name, len(slots))
	for _, s := range slots {
		text += fmt.Sprintf(".word %d, %d\n.space 24\n", s.origin, s.bytes)
	}
	return text + ".text\n"
}

// areaSource is what SNESDS_CODE_AREA adds.
func areaSource(name string, start, bytes int) string {
	return memory(codeAreaName+name, "object", start, bytes)
}

// arraySource defines an array at portArray that SNESDS_CODE_ARRAY names.
func arraySource(name string, bytes int) string {
	return fmt.Sprintf(".section .array,\"aw\",%%nobits\n%[1]s:\n.type %[1]s, %%object\n.size %[1]s, %[2]d\n.global %[3]s%[1]s\n.set %[3]s%[1]s, %[1]s\n"+
		".type %[3]s%[1]s, %%object\n.size %[3]s%[1]s, %[2]d\n.space %[2]d\n.text\n", name, bytes, codeAreaName)
}

// pageImage is the image of a page for one slot, linked at origin.
type pageImage struct{ page, slot, origin, bytes int }

// archive makes pages.bin of images as code-pages link writes them for the
// program, if there is one yet.
func (p *heapPort) archive(images ...pageImage) {
	p.t.Helper()
	os.RemoveAll(p.path("pages"))
	program := uint32(0)
	if p.exists(portELF) {
		var err error
		if program, err = programID(p.path(portELF)); err != nil {
			p.t.Fatal(err)
		}
	}
	pages := 0
	for _, im := range images {
		pages = max(pages, im.page+1)
	}
	for _, im := range images {
		image := make([]byte, im.bytes)
		if im.bytes >= pageHeader+pageMark {
			binary.LittleEndian.PutUint32(image[im.bytes-pageMark:], imageMark(program, im.page, pages))
		}
		binary.LittleEndian.PutUint32(image, pageMagic)
		binary.LittleEndian.PutUint32(image[8:], uint32(im.origin))
		p.write(fmt.Sprintf("pages/p%04x-s%d.bin", im.page, im.slot), string(image))
	}
	if out, err := p.tool("pack-pages", "pages", "pages.bin"); err != nil {
		p.t.Fatalf("%v\n%s", err, out)
	}
}

// A page runs only where it was linked, and loading it overwrites what is
// there. So each image has to be for the very slot that the program loads it
// into, and that slot in memory that has no other use.
func TestCodeSlots(t *testing.T) {
	const above, end = portEnd + 4096, 0x02400000 // the heap ends at above
	const a, b, c = above, above + 512, above + 4096
	slot := func(origin, bytes int) codeSlot { return codeSlot{origin, bytes} }
	area := areaSource("scene", above, 8192)
	cache := cacheSource("pages", slot(a, 512), slot(b, 256))
	good := []pageImage{{0, 0, a, 512}, {0, 1, b, 256}, {1, 0, a, 100}, {1, 1, b, 100}}
	with := func(change func([]pageImage)) []pageImage {
		images := slices.Clone(good)
		change(images)
		return images
	}
	// one slot in memory that source describes, with a page for it
	one := func(origin, bytes int, source ...string) string {
		return strings.Join(source, "") + cacheSource("pages", slot(origin, bytes))
	}
	page := func(origin, bytes int) []pageImage { return []pageImage{{0, 0, origin, bytes}} }
	const other = ".data\n.balign 8\n.global pages\n.type pages, %object\n.size pages, 40\npages: .space 40\n.text\n"
	// A second cache has slots of its own, which count from 0 again.
	wide := cacheSource("wide", slot(c, 1000))
	two := append(slices.Clone(good), pageImage{2, 0, c, 1000})
	const linked, unnamed, there = " was linked at ", " is not in memory that the program sets aside", ". There is "
	for _, tc := range []struct {
		name   string
		source string // what the program says and has
		images []pageImage
		link   string // why the check of the link fails, and with it packaging
		pack   string // why packaging alone fails
	}{
		{"as linked", area + cache, good, "", ""},
		{"an area without a byte to spare", areaSource("scene", above, 768) + cache, good, "", ""},
		{"two areas", areaSource("one", a, 512) + areaSource("two", b, 256) + cache, good, "", ""},
		{"an array of the program", one(portArray, 512, arraySource("s_pages", 512)), page(portArray, 512), "", ""},
		{"an array between others", one(portArray+64, 512, memory("before", "object", portArray-64, 64), arraySource("s_pages", 1024), memory("behind", "object", portArray+1024, 64)),
			page(portArray+64, 512), "", ""},
		{"an array with a label inside", one(portArray, 256, arraySource("s_pages", 512), memory("s_pages_middle", "object", portArray+128, 0)), page(portArray, 256), "", ""},
		{"up to the end of main memory", one(end-256, 256, areaSource("last", end-256, 256)), page(end-256, 256), "", ""},
		{"up to the layer's memory", one(portAudio-256, 256, areaSource("last", portAudio-256, 256)), page(portAudio-256, 256), "", ""},
		{"an area without a cache", area, nil, "", ""},

		// Memory that takes no code, or where the code would not be alone.
		{"an I/O address", one(0x04000000, 256, area), page(0x04000000, 256), "slot 0 of the code cache pages, 0x4000000 to 0x4000100," + unnamed, ""},
		{"an I/O address set aside", one(0x04000000, 256, areaSource("io", 0x04000000, 4096)), page(0x04000000, 256), "pages load nowhere else", ""},
		{"video memory set aside", one(0x06800000, 256, areaSource("vram", 0x06800000, 4096)), page(0x06800000, 256), "pages load nowhere else", ""},
		{"ITCM set aside", one(0x01ff7000, 256, areaSource("itcm", 0x01ff7000, 4096)), page(0x01ff7000, 256), "pages load nowhere else", ""},
		{"DTCM set aside", one(0x02ff0000, 256, areaSource("dtcm", 0x02ff0000, 4096)), page(0x02ff0000, 256), "pages load nowhere else", ""},
		{"a mirror of an area", one(above+4<<20, 256, area), page(above+4<<20, 256), unnamed, ""},
		{"a mirror set aside", one(above+4<<20, 256, areaSource("mirror", above+4<<20, 256)), page(above+4<<20, 256), "pages load nowhere else", ""},
		{"address 0", one(0, 256, area), page(0, 256), unnamed, ""},
		{"an area past main memory", one(end-256, 256, areaSource("last", end-256, 257)), page(end-256, 256), "pages load nowhere else", ""},
		{"inside an unrelated variable", one(portArray+256, 256, memory("g_ram", "object", portArray, 4096)), page(portArray+256, 256),
			unnamed + " for code pages (SNESDS_CODE_AREA and SNESDS_CODE_ARRAY in snesds_code_cache.h)" + there + "g_ram, 0x21ff000 to 0x2200000", ""},
		{"inside an unrelated variable, and an area elsewhere", one(portArray+256, 256, area, memory("g_ram", "object", portArray, 4096)), page(portArray+256, 256), there + "g_ram", ""},
		{"inside another variable than the array", one(portArray+1024, 256, arraySource("s_pages", 1024), memory("g_ram", "object", portArray+1024, 1024)), page(portArray+1024, 256), there + "g_ram", ""},
		{"in the program's code", one(portArray, 256, memory("RunFrame", "function", portArray+192+1, 128)), page(portArray, 256), there + "RunFrame, 0x21ff0c0 to 0x21ff140", ""},
		{"in the heap", one(portEnd, 256, area), page(portEnd, 256), there + "the heap, 0x2200000 to 0x2201000", ""},
		{"in the layer's memory", one(portAudio, 256, area), page(portAudio, 256), there + "the layer's audio, 0x2380000 to 0x2381000", ""},
		{"where nothing is known", one(above+64<<10, 256, area), page(above+64<<10, 256), "0x2211000 to 0x2211100," + unnamed, ""},
		{"behind the area", one(a, 512, areaSource("scene", a, 511)), page(a, 512), unnamed, ""},
		{"before the area", one(a, 512, areaSource("scene", a+32, 512)), page(a, 512), unnamed, ""},
		{"across two areas", one(a, 512, areaSource("one", a, 256), areaSource("two", a+256, 256)), page(a, 512), unnamed, ""},

		// An area is no better than what it names.
		{"an area in the heap", areaSource("other", portEnd+64, 1024) + area + cache, good, "but the heap is there", ""},
		{"an area up to the last bytes of the heap", areaSource("other", above-1, 1) + area + cache, good, "but the heap is there", ""},
		{"an area in the program", one(portArray, 256, areaSource("scene", portArray, 256)), page(portArray, 256), "Use an array of the program", ""},
		{"an area that is a variable's address", one(portArray, 256, areaSource("scene", portArray, 256), memory("g_ram", "object", portArray, 256)), page(portArray, 256), "Use an array of the program", ""},
		{"an area over the layer's memory", areaSource("other", portAudio-32, 64) + area + cache, good, "there is the layer's audio", ""},
		{"an area that is the layer's memory", areaSource("other", portAudio, 4096) + area + cache, good, "there is the layer's audio", ""},
		{"an area over a section", areaSource("other", portHigh-32, 33) + area + cache + ".section .high,\"aw\",%nobits\nlabel: .space 64\n.text\n", good, "there is the section .high, 0x2300000 to 0x2300040", ""},
		{"an area up to a section", areaSource("other", portHigh-32, 32) + area + cache + ".section .high,\"aw\",%nobits\nlabel: .space 64\n.text\n", good, "", ""},
		{"an area over another", areaSource("other", above+8191, 1) + area + cache, good, "there is ", ""},
		{"the same area twice", areaSource("other", above, 8192) + area + cache, good, "there is ", ""},
		{"an empty area", areaSource("other", above+8192, 0) + area + cache, good, "that is empty", ""},
		{"a variable in the array", one(portArray, 256, arraySource("s_pages", 512), memory("counter", "object", portArray+508, 4)), page(portArray, 256), "there is counter, 0x21ff1fc to 0x21ff200", ""},
		{"a function in the array", one(portArray, 256, arraySource("s_pages", 512), memory("RunFrame", "function", portArray+400+1, 100)), page(portArray, 256), "there is RunFrame", ""},

		// The slots themselves.
		{"the same slot twice", area + cacheSource("pages", slot(a, 512), slot(a, 512)), good, "slot 1 of the code cache pages, 0x2201000 to 0x2201200, overlaps slot 0", ""},
		{"slots overlap", area + cacheSource("pages", slot(a, 512), slot(b-32, 256)), good, "overlaps slot 0", ""},
		{"not on a cache line", area + cacheSource("pages", slot(a, 512), slot(b+4, 256)), good, "does not start on a cache line", ""},
		{"only a header", area + cacheSource("pages", slot(a, 512), slot(b, pageHeader+pageMark)), good, "has no room for code", ""},
		{"slots of two caches overlap", area + cache + cacheSource("wide", slot(b+128, 1000)), two, "slot 1 of the code cache pages, 0x2201200 to 0x2201300, overlaps slot 0 of the code cache wide, 0x2201280 to 0x2201668", ""},

		// The program has to have its slots before it runs.
		{"slots of a later moment", area + strings.Replace(cache, "pages_slots, 2", "0, 0", 1), good, "has no slots in its code cache pages", ""},
		{"no number of slots", area + strings.Replace(cache, "pages_slots, 2", "pages_slots, 0", 1), good, "has no slots", ""},
		{"more slots than there are", area + strings.Replace(cache, "pages_slots, 2", "pages_slots, 3", 1), good, "has no slots", ""},
		{"no end of slots", area + strings.Replace(cache, "pages_slots, 2", "pages_slots, 0xffffffff", 1), good, "has no slots", ""},
		{"slots without contents", area + strings.Replace(cache, "pages_slots, 2", fmt.Sprintf("%d, 2", portArray), 1) + ".section .array,\"aw\",%nobits\n.space 64\n.text\n", good, "has no slots", ""},
		{"a cache without contents", area + memory(codeCacheName+"pages", "object", portArray, codeCacheBytes) + ".section .array,\"aw\",%nobits\n.space 64\n.text\n", good, "has no slots", ""},
		{"a slot that looks loaded", area + strings.Replace(cache, fmt.Sprintf(".word %d, 256\n.space 24", b), fmt.Sprintf(".word %d, 256, 256\n.space 20", b), 1), good, "slot 1 of the code cache pages has a page before", ""},
		{"a slot that looks pinned", area + strings.Replace(cache, fmt.Sprintf(".word %d, 512\n.space 24", a), fmt.Sprintf(".word %d, 512, 0, 1\n.space 16", a), 1), good, "slot 0 of the code cache pages has a page before", ""},
		{"a cache that lost its name to another", area + cache + other, good, "names a code cache pages that is not the one of the program", ""},
		{"a cache under its own name", area + cache + ".global pages\n.set pages, " + codeCacheName + "pages\n", good, "", ""},
		{"a cache that has a suffix, and another", area + cache + other + "pages.lto_priv.0 = " + codeCacheName + "pages\n", good, "", ""},
		{"a cache of another layer", area + strings.Replace(cache, codeCacheName+"pages, 40", codeCacheName+"pages, 48", 1), good, "48 bytes, but a SnesDsCodeCache 40", ""},

		// Each image by the index of its slot.
		{"origins swapped", area + cache, with(func(im []pageImage) { im[2].origin, im[3].origin = b, a }), "", "p0001-s0.bin" + linked + "0x2201200 (100 bytes), but slot 0 of the code cache pages is at 0x2201000 (512 bytes)"},
		{"one slot's origin in the other", area + cache, with(func(im []pageImage) { im[3].origin = a }), "", "p0001-s1.bin" + linked},
		{"fits the other slot only", area + cache, with(func(im []pageImage) { im[3].bytes = 257 }), "", "p0001-s1.bin" + linked},
		{"slots in another order", area + cacheSource("pages", slot(b, 256), slot(a, 512)), good, "", "p0000-s0.bin" + linked},
		{"a page above nine", one(a, 512, area), []pageImage{{0, 0, a, 100}, {26, 0, b, 100}}, "", "has no p0001-s0.bin"},
		{"linked for an earlier place", one(a+32, 512, area), page(a, 512), "", "p0000-s0.bin" + linked},
		{"an image for no slot", area + cache, append(slices.Clone(good), pageImage{1, 2, a, 100}), "", "has p0001-s2.bin, but the code cache pages has only 2 slots"},
		{"a slot without images", area + cache, []pageImage{good[0], good[2]}, "", "has no p0000-s1.bin"},
		{"a page without one image", area + cache, good[:3], "", "has no p0001-s1.bin, but the program may load that page into slot 1"},
		{"a page left out", one(a, 512, area), []pageImage{{0, 0, a, 100}, {2, 0, a, 100}}, "", "has no p0001-s0.bin"},
		{"no archive", area + cache, nil, "", "has no pages.bin"},
		{"no cache named", area, good, "", "does not say where it loads them"},
		{"no cache named, and a function of the layer", area + memory("SnesDs_CodeAcquire", "function", 0x02000001, 2), nil, "loads code pages, but does not say where", ""},
		{"no cache named, and the port's function", area + memory("SnesDs_CodeInvoke", "function", 0x02000001, 2), good, "loads code pages, but does not say where", ""},
		{"no cache named, and the loader without a cache", memory("SnesDs_OverlayLoadPage.isra.0", "function", 0x02000001, 2), nil, "loads code pages, but does not say where", ""},

		{"two caches", area + cache + wide, two, "", ""},
		{"two caches, one named", area + cache, two, "", "p0002-s0.bin" + linked},
		{"two caches, the other named", area + wide, two, "", "p0000-s0.bin" + linked},
		{"a wide page over its slot", area + cache + cacheSource("wide", slot(c, 999)), two, "", "p0002-s0.bin"},
		{"a wide page for another place", area + cache + cacheSource("wide", slot(c+32, 1000)), two, "", "p0002-s0.bin"},
		{"a cache without a page", area + cache + wide, good, "", "has no page for the slots of the code cache wide"},
		{"more wide slots", one(a, 512, area) + cacheSource("wide", slot(c, 512), slot(c+512, 512)), []pageImage{{0, 0, a, 100}, {1, 0, c, 100}, {1, 1, c + 512, 100}}, "", ""},
		{"more wide slots, one image missing", one(a, 512, area) + cacheSource("wide", slot(c, 512), slot(c+512, 512)),
			[]pageImage{{0, 0, a, 100}, {1, 0, c, 100}, {1, 1, c + 512, 100}, {2, 0, c, 100}}, "", "has no p0002-s1.bin, but the program may load that page into slot 1 of its code cache wide"},
	} {
		t.Run(tc.name, func(t *testing.T) {
			t.Parallel()
			p := newHeapPort(t)
			p.link(4096, runtimeHeap(4096-616)) // the open archive takes the rest
			p.write("game.s", contents(t, p.path("game.s"))+tc.source)
			p.mark()
			p.write("nitrofs/rom.sfc", contents(t, p.path("game.sfc")))
			if tc.images != nil {
				p.archive(tc.images...)
				p.write("nitrofs/pages.bin", contents(t, p.path("pages.bin")))
			}
			if out, err := p.final("--accept-final"); (err == nil) != (tc.link == "") || !strings.Contains(out, tc.link) {
				t.Errorf("check of the link: %v\n%s", err, out)
			}
			if out, err := p.tool("boot-heap", "--elf", portELF); (err == nil) != (tc.link == "") || !strings.Contains(out, tc.link) {
				t.Errorf("boot-heap: %v\n%s", err, out)
			}
			pack := func(env ...string) (string, error) {
				return p.run(env, "sh", filepath.Join(p.root, "tools/pack_cartridge.sh"), "out.nds", portELF, "arm7.elf", "nitrofs")
			}
			want := tc.link + tc.pack
			if out, err := pack(); p.exists("out.nds") != (want == "") || (err == nil) != (want == "") || !strings.Contains(out, want) {
				t.Errorf("packaging: %v, made %v\n%s", err, p.exists("out.nds"), out)
			}
			// What is refused can still be measured.
			if out, err := pack("SNESDS_PACK_SIZING=1"); err != nil || !p.exists("out.sizing.nds") {
				t.Errorf("sizing: %v\n%s", err, out)
			}
		})
	}
}

// The other way to a cartridge packs the images itself.
func TestCodeSlotsOfImages(t *testing.T) {
	const above = portEnd + 4096
	p := newHeapPort(t)
	p.link(4096, runtimeHeap(4096-616))
	p.add(areaSource("scene", above, 512) + cacheSource("pages", codeSlot{above, 256}, codeSlot{above + 256, 256}))
	p.archive(pageImage{0, 0, above, 256}, pageImage{0, 1, above + 256, 256})
	if out, made := p.pack(); !made {
		t.Errorf("refused\n%s", out)
	}
	p.archive(pageImage{0, 0, above + 256, 256}, pageImage{0, 1, above, 256})
	if out, made := p.pack(); made || !strings.Contains(out, "p0000-s0.bin was linked at") {
		t.Errorf("made %v\n%s", made, out)
	}
	// Nothing can be told about an area above the heap without the layer's own.
	p.write("game.s", strings.ReplaceAll(contents(t, p.path("game.s")), fixedMemory, "other_"))
	p.assemble()
	if out, err := p.final(); err == nil || !strings.Contains(out, "older arm9/boot_heap.c") {
		t.Errorf("older link: %v\n%s", err, out)
	}
}

// A page holds addresses of the program that it was linked against, and that one
// the numbers of its pages. So a cartridge gets both from the same link and the
// same split, and each page has its own place.
func TestPagesOfTheProgram(t *testing.T) {
	const above = portEnd + 4096
	p := newHeapPort(t)
	p.link(4096, runtimeHeap(4096-616))
	p.add(areaSource("scene", above, 512) + cacheSource("pages", codeSlot{above, 256}, codeSlot{above + 256, 256}) + `
.thumb
.global Resident
.thumb_func
Resident: movs r0, #1
	bx lr
.thumb_func
Local: movs r0, #2
	bx lr
.global g_device, __snesds_split_1
.set g_device, 0x04000000
.set __snesds_split_1, 0
.bss
.global g_first, g_second
g_first: .space 4
g_second: .space 4
.section .debug_info
in_debug_info: .word 1
.text
`)
	split := `, "split": "__snesds_split_1"`
	link := func(resident, function string, options ...string) (string, error) {
		t.Helper()
		os.RemoveAll(p.path("pages"))
		for name, function := range map[string]string{"Page": function, "Other": "g_device"} {
			p.assemblePage(name, ".thumb\n.global "+name+"\n.thumb_func\n"+name+": ldr r0, ="+function+"\n ldr r1, =g_first\n bx r0\n")
		}
		p.write("pages.json", `[{"entries": ["Page"], "objects": ["Page.o"]`+split+`}, {"entries": ["Other"], "objects": ["Other.o"]`+split+`}]`)
		command := append([]string{"code-pages", "link", "--manifest", "pages.json", "--objects", ".", "--resident-elf", resident, "--output", "pages", "--capacity", "256",
			"--origin", fmt.Sprintf("%#x", above), "--origin", fmt.Sprintf("%#x", above+256), "--discard-intermediates"}, options...)
		return p.tool(command...)
	}
	archive := func() {
		t.Helper()
		if out, err := p.tool("pack-pages", "pages", "pages.bin"); err != nil {
			t.Fatalf("%v\n%s", err, out)
		}
	}
	good := func(resident, function string) {
		t.Helper()
		if out, err := link(resident, function); err != nil {
			t.Fatalf("%v\n%s", err, out)
		}
		archive()
	}
	expect := func(what string, want bool) {
		t.Helper()
		if out, made := p.pack(); made != want || !want && !strings.Contains(out, "is not for this page of the program") {
			t.Errorf("%s: made %v\n%s", what, made, out)
		}
	}
	change := func(from, to string) {
		t.Helper()
		text := contents(t, p.path("game.s"))
		if strings.Count(text, from) != 1 {
			t.Fatalf("%q", from)
		}
		p.write("game.s", strings.Replace(text, from, to, 1))
		p.assemble()
	}
	good(portELF, "Resident")
	expect("as linked", true)
	p.assemble()
	expect("the same program again", true)

	// The first leaves every byte of the program as it was, the second every
	// address, and the third all of its memory.
	change("g_first: .space 4\ng_second: .space 4", "g_second: .space 4\ng_first: .space 4")
	expect("other variables", false)
	good(portELF, "Resident")
	expect("linked again", true)
	change("movs r0, #1", "movs r0, #3")
	expect("another constant", false)
	good(portELF, "Resident")
	change("g_device, 0x04000000", "g_device, 0x04000100")
	expect("another absolute symbol", false)
	good(portELF, "Resident")

	// Each page in its own place, and all of them.
	image := func(page, slot int) string { return p.path("pages/" + imageName(page, slot)) }
	first, second := contents(t, image(0, 0)), contents(t, image(1, 0))
	p.write("pages/p0000-s0.bin", second)
	p.write("pages/p0001-s0.bin", first)
	archive()
	expect("exchanged", false)
	p.write("pages/p0000-s0.bin", first)
	archive()
	expect("one page twice", false)
	if out, err := link(portELF, "Resident", "--shard-count", "2", "--shard-index", "0"); err != nil {
		t.Fatalf("%v\n%s", err, out)
	}
	archive()
	expect("without the last page", false)

	// What a port changes in a copy to link the pages does not make another program.
	objcopy := strings.TrimSuffix(p.as, "as") + "objcopy"
	for _, option := range []string{"--globalize-symbol=Local", "--strip-debug"} {
		if b, err := exec.Command(objcopy, option, p.path(portELF), p.path("copy.elf")).CombinedOutput(); err != nil {
			t.Fatalf("%v\n%s", err, b)
		}
		good("copy.elf", map[bool]string{true: "Local", false: "Resident"}[option != "--strip-debug"])
		expect(option, true)
	}
	// A cartridge to measure may have any pages.
	change("movs r0, #3", "movs r0, #4")
	if out, _ := p.pack("SNESDS_PACK_SIZING=1"); strings.Contains(out, "is not for this page") {
		t.Errorf("sizing: %s", out)
	}

	// The program was built from another split, so its numbers mean other pages.
	// It can also be one of its files that was not compiled again.
	for _, change := range [][2]string{{"__snesds_split_1, 0", "__snesds_split_2, 0"}, {"g_device, __snesds_split_1", "g_device, __snesds_split_1, __snesds_split_2"}, {".set __snesds_split_2, 0", ".set __snesds_split_2, 0\n.set __snesds_split_1, 0"}} {
		p.write("game.s", strings.Replace(contents(t, p.path("game.s")), change[0], change[1], 1))
		p.assemble()
		if out, err := link(portELF, "Resident"); err == nil || !strings.Contains(out, "page numbers of another code-pages split") || p.exists("pages/p0000-s0.bin") {
			t.Errorf("another split, %v: %v\n%s", change, err, out)
		}
	}
	// An adapter that makes its own manifest names a symbol of its own, or none.
	split = `, "split": "Local"`
	good(portELF, "Resident")
	split = `, "split": "Gone"`
	if out, err := link(portELF, "Resident"); err == nil || !strings.Contains(out, "page numbers of another code-pages split") {
		t.Errorf("no such symbol: %v\n%s", err, out)
	}
	split = ""
	good(portELF, "Resident")
	expect("no name of a split", true)
}

// assemblePage makes the object of a page whose code is in a section of its own.
func (p *heapPort) assemblePage(name, source string) {
	p.t.Helper()
	p.write(name+".s", ".syntax unified\n.cpu arm946e-s\n.section .text."+name+",\"ax\"\n"+source)
	if b, err := exec.Command(p.as, p.path(name+".s"), "-o", p.path(name+".o")).CombinedOutput(); err != nil {
		p.t.Fatalf("%v\n%s", err, b)
	}
}

// An image has everything that the linker has given a place in the page, and the
// program can enter it. Otherwise there is no image.
func TestPageContents(t *testing.T) {
	const page = ".thumb\n.global Page\n.thumb_func\nPage: push {lr}\n bl Helper\n ldr r1, =Table\n pop {pc}\n.pool\n"
	const helper, table = ".thumb_func\nHelper: movs r0, #1\n bx lr\n.balign 4\n.word 0x11223344\n", "Table: .word 0x55667788\n"
	in := func(section, text string) string { return ".section " + section + "\n" + text }
	constants := in(`.rodata.Table,"a"`, table)
	for _, tc := range []struct{ name, source, want string }{
		{"as compiled", page + in(`.text.Helper,"ax"`, helper) + constants, ""},
		{"code for ITCM", page + in(`.itcm.text.Helper,"ax"`, helper) + constants, ""},
		{"code for ITCM without a name", page + in(`.itcm,"ax"`, helper) + constants, ""},
		{"code for ITCM alone", in(`.itcm.Page,"ax"`, page+helper) + constants, ""},
		{"notes and debug information", page + in(`.text.Helper,"ax"`, helper) + constants + in(".debug_info", ".word Page\n") + in(".comment", ".word 1\n") + in(".GCC.command.line", ".word 1\n") + in(`.note.gnu,"",%note`, ".word 1\n"), ""},
		{"tables for unwinding", strings.Replace(page, "Page: push {lr}\n", "Page: .fnstart\n push {lr}\n .save {lr}\n", 1) + ".handlerdata\n.word 0\n.fnend\n" + in(`.text.Helper,"ax"`, helper) + constants, ""},
		{"a variable", page + in(`.text.Helper,"ax"`, helper) + in(`.data.Table,"aw"`, table), "writable state"},
		{"constants for DTCM", page + in(`.text.Helper,"ax"`, helper) + in(`.dtcm.Table,"a"`, table), ""},
		{"a variable for ITCM", page + in(`.text.Helper,"ax"`, helper) + in(`.itcm.Table,"aw"`, table), "writable state"},
		{"a variable for ITCM beside code for it", page + in(`.itcm.text.Helper,"ax"`, helper) + constants + in(`.itcm.State,"aw"`, "State: .word 1\n") + in(`.text.Page,"ax"`, ".word State\n"), "writable state"},
		{"a constructor", page + in(`.text.Helper,"ax"`, helper) + constants + in(`.init_array,"aw",%init_array`, ".word Helper\n"), "a constructor"},
		{"a constructor of an older kind", page + in(`.text.Helper,"ax"`, helper) + constants + in(`.ctors,"aw"`, ".word Helper\n"), "a constructor"},
		{"a variable for DTCM", page + in(`.text.Helper,"ax"`, helper) + in(`.dtcm.Table,"aw"`, table), "writable state"},
		{"an empty variable", page + in(`.text.Helper,"ax"`, helper) + in(`.bss.Table,"aw",%nobits`, "Table: .space 4\n"), "writable state"},
		{"a section nobody knows", page + in(`.special.Helper,"ax"`, helper) + constants, ".special.Helper"},
		{"constants in one", page + in(`.text.Helper,"ax"`, helper) + in(`.lookup,"a"`, table), ".lookup"},
		{"ARM code", ".arm\n.global Page\n.type Page, %function\nPage: ldr r1, =Table\n bx lr\n.pool\n" + constants, "Page is no Thumb function"},
		{"a constant at an odd address", in(`.rodata.Page,"a"`, ".byte 0\n.global Page\n.type Page, %object\nPage: .byte 1\n"), "Page is no Thumb function"},
		{"not a function", strings.Replace(page, ".thumb_func\n", "", 1) + in(`.text.Helper,"ax"`, helper) + constants, "Page is no Thumb function"},
	} {
		t.Run(tc.name, func(t *testing.T) {
			t.Parallel()
			p := newHeapPort(t)
			p.link(4096, runtimeHeap(4096))
			p.assemblePage("Page", tc.source)
			p.write("pages.json", `[{"entries": ["Page"], "objects": ["Page.o"]}]`)
			out, err := p.tool("code-pages", "link", "--manifest", "pages.json", "--objects", ".", "--resident-elf", portELF, "--output", "pages", "--capacity", "256",
				"--origin", fmt.Sprintf("%#x", portHigh))
			if tc.want != "" {
				if err == nil || !strings.Contains(out, tc.want) {
					t.Errorf("%v\n%s", err, out)
				}
				return
			}
			if err != nil {
				t.Fatalf("%v\n%s", err, out)
			}
			image := contents(t, p.path("pages/p0000-s0.bin"))
			for _, word := range []string{"\x44\x33\x22\x11", "\x88\x77\x66\x55"} {
				if strings.Count(image, word) != 1 {
					t.Errorf("no %x in the image %x", word, image)
				}
			}
		})
	}
}

func TestPageArchive(t *testing.T) {
	word := binary.LittleEndian.AppendUint32
	path := filepath.Join(t.TempDir(), "pages.bin")
	check := func(data []byte) error {
		if err := os.WriteFile(path, data, 0o644); err != nil {
			t.Fatal(err)
		}
		return checkPages(path, []codeCache{{"pages", []codeSlot{{portArray, 256}}}}, 0)
	}
	good := append(word(word(word(word(word(word(word(word(word(nil, 0x52414750), 1), 1), 0), 24), 64), pageMagic), 0), portArray), make([]byte, 48)...)
	good = word(good, imageMark(0, 0, 1))
	if err := check(good); err != nil {
		t.Fatal(err)
	}
	for name, data := range map[string][]byte{
		"empty":     nil,
		"magic":     append([]byte("p"), good[1:]...),
		"directory": word(word(word(word(nil, 0x52414750), 1<<31), 1<<31), 0),
		"no slots":  word(word(word(word(nil, 0x52414750), 0), 1), 0),
		"no pages":  word(word(word(word(nil, 0x52414750), 1), 0), 0),
		"range":     word(word(word(word(word(word(nil, 0x52414750), 1), 1), 0), 24), 64),
		"short":     word(word(word(word(word(word(word(word(nil, 0x52414750), 1), 1), 0), 24), 8), pageMagic), 0),
		"no mark":   word(word(word(word(word(word(word(word(word(nil, 0x52414750), 1), 1), 0), 24), 12), pageMagic), 1), portArray),
		"image":     append(word(word(word(word(word(word(nil, 0x52414750), 1), 1), 0), 24), 64), make([]byte, 64)...),
	} {
		if err := check(data); err == nil || !strings.Contains(err.Error(), " is not a page ") {
			t.Errorf("%s: %v", name, err)
		}
	}
}

// The tool finds what the macros of snesds_code_cache.h say, however the
// program is optimized and linked.
func TestCodeSlotDeclarations(t *testing.T) {
	gcc, err := exec.LookPath("arm-none-eabi-gcc")
	if err != nil {
		t.Skip("arm-none-eabi-gcc not found")
	}
	root, err := filepath.Abs("../..")
	if err != nil {
		t.Fatal(err)
	}
	dir := t.TempDir()
	for name, text := range map[string]string{
		"hw_trace.h": "#include <stdint.h>\n",
		"port.c": `#include "snesds_code_cache.h"
static uint8_t s_storage[2][4096] __attribute__((aligned(32)));
uint8_t g_ram[8192] __attribute__((aligned(32)));
extern uint8_t g_fixed_slots[2][8192];
static SnesDsCodeSlot s_slots[] = {{.overlay = {.base = s_storage[0], .capacity = 4096}}, {.overlay = {.base = s_storage[1], .capacity = 4000}}};
static SnesDsCodeCache s_cache = {.slots = s_slots, .count = sizeof s_slots / sizeof s_slots[0]};
SNESDS_CODE_CACHE(s_cache);
SNESDS_CODE_ARRAY(s_storage);
SnesDsCodeSlot g_wide_slots[1] = {{.overlay = {.base = g_fixed_slots[1], .capacity = 8192}}};
SnesDsCodeCache g_wide = {.slots = g_wide_slots, .count = 1};
SNESDS_CODE_CACHE(g_wide);
SNESDS_CODE_AREA(fixed, 0x023b8000u, 2u * 8192u);
int main(void)
{
    SnesDsCodeLease lease;
    if (SnesDs_CodeAcquire(&s_cache, g_ram[3], 0, &lease)) SnesDs_CodeRelease(&lease);
    return SnesDs_CodeAcquire(&g_wide, g_ram[4], 0, &lease);
}
`,
		"loader.c": `#include "snesds_overlay.h"
extern volatile uint8_t *volatile g_card;
volatile uint8_t *volatile g_card;
bool SnesDs_OverlayLoadPage(SnesDsOverlay *slot, unsigned page, unsigned slot_index)
{
    for (size_t i = 0; i < slot->capacity; ++i) slot->base[i] = *g_card;
    slot->loaded_size = page + slot_index;
    return true;
}
void *SnesDs_OverlayPin(SnesDsOverlay *slot, size_t offset) { ++slot->pins; return slot->base + offset; }
void SnesDs_OverlayUnpin(SnesDsOverlay *slot) { --slot->pins; }
void *memset(void *to, int c, size_t n) { for (volatile char *p = to; n--;) *p++ = (char)c; return to; }
int main(void);
void _start(void) { main(); for (;;) {} }
`,
	} {
		if err := os.WriteFile(filepath.Join(dir, name), []byte(text), 0o644); err != nil {
			t.Fatal(err)
		}
	}
	for _, flags := range []string{"-Os", "-O2 -flto", "-Os -flto -ffunction-sections -fdata-sections -Wl,--gc-sections", "-O2 -ffunction-sections -fdata-sections -Wl,--gc-sections"} {
		out := filepath.Join(dir, "game.elf")
		args := append([]string{"-mthumb", "-mcpu=arm946e-s+nofp", "-std=gnu23", "-Wall", "-Wextra", "-Werror", "-nostdlib", "-I" + dir, "-I" + root + "/include"}, strings.Fields(flags)...)
		args = append(args, filepath.Join(dir, "port.c"), filepath.Join(dir, "loader.c"), root+"/arm9/code_cache.c",
			"-Wl,-Ttext=0x02000000,-e,_start,--no-warn-rwx-segments,--defsym=g_fixed_slots=0x023b8000", "-o", out)
		if b, err := exec.Command(gcc, args...).CombinedOutput(); err != nil {
			t.Fatalf("%s: %v\n%s", flags, err, b)
		}
		f, err := elf.Open(out)
		if err != nil {
			t.Fatal(err)
		}
		symbols, err := f.Symbols()
		if err != nil {
			t.Fatal(err)
		}
		m := codeMemoryOf(f, symbols)
		f.Close()
		if m.broken != nil || !m.loads {
			t.Fatalf("%s: %+v", flags, m)
		}
		slices.SortFunc(m.caches, func(a, b codeCache) int { return strings.Compare(b.name, a.name) })
		slices.SortFunc(m.areas, func(a, b namedMemory) int { return a.start - b.start })
		if len(m.areas) != 2 || len(m.caches) != 2 {
			t.Fatalf("%s: %+v", flags, m)
		}
		array := m.areas[0].start
		if want := []codeCache{{"s_cache", []codeSlot{{array, 4096}, {array + 4096, 4000}}}, {"g_wide", []codeSlot{{0x023ba000, 8192}}}}; !reflect.DeepEqual(m.caches, want) {
			t.Errorf("%s: %+v, want %+v", flags, m.caches, want)
		}
		if want := []namedMemory{{name: "s_storage", start: array, end: array + 8192}, {name: "fixed", start: 0x023b8000, end: 0x023bc000, absolute: true}}; !slices.Equal(m.areas, want) {
			t.Errorf("%s: %+v, want %+v", flags, m.areas, want)
		}
		m.fixed = true // there is no boot_heap.c
		if err := m.check(&bootHeap{limit: 0x02300000, Free: 0x100000}); err != nil {
			t.Errorf("%s: %v", flags, err)
		}
	}
}

// The loader itself runs a page only where it was linked, whatever packaging has
// let through. It reads the archive that pack-pages makes.
func TestCodePageLoader(t *testing.T) {
	cc, err := exec.LookPath("cc")
	if err != nil {
		t.Skip("cc not found")
	}
	p := newHeapPort(t)
	p.write("nds.h", "#include <stdint.h>\ntypedef uint32_t u32;\n#define DC_FlushRange(from, n) ((void)(from), (void)(n))\n#define IC_InvalidateRange DC_FlushRange\n")
	p.write("hw_trace.h", "")
	p.write("loader.c", `#include <inttypes.h>
#include <stdio.h>
#include <string.h>
static FILE *OpenCard(const char *path, const char *mode)
{
    return strncmp(path, "nitro:/", 7) == 0 ? fopen(path + 7, mode) : NULL;
}
#define fopen OpenCard
#include "overlay.c"
#undef fopen
#include "code_cache.c"

static _Alignas(32) uint8_t s_memory[2][256];
static SnesDsCodeSlot s_slots[] = {{.overlay = {.base = s_memory[0], .capacity = 256}}, {.overlay = {.base = s_memory[1], .capacity = 192}}};
static SnesDsCodeCache s_cache = {.slots = s_slots, .count = 2};
SNESDS_CODE_CACHE(s_cache);
SNESDS_CODE_ARRAY(s_memory);
SNESDS_CODE_AREA(fixed, 0x023b8000u, 2u * 8192u);

int main(void)
{
    printf("%" PRIu32 " %" PRIu32 "\n", (uint32_t)(uintptr_t)s_memory[0], (uint32_t)(uintptr_t)s_memory[1]);
    fflush(stdout);
    getchar();  // until the images are there
    for (unsigned page = 0; page < 7; ++page) {
        printf("page %u:", page);
        for (unsigned i = 0; i < 2; ++i) {
            const bool loaded = SnesDs_OverlayLoadPage(&s_slots[i].overlay, page, i);
            printf(" %s%zu", loaded ? "" : "no ", s_slots[i].overlay.loaded_size);
        }
        printf("\n");
    }
    // A page that does not load leaves no trace of the one before it.
    s_slots[0].overlay.loaded_size = s_slots[1].overlay.loaded_size = 0;
    SnesDsCodeLease lease;
    for (const char *page = "0010"; *page; ++page) {
        const bool have = SnesDs_CodeAcquire(&s_cache, (unsigned)(*page - '0'), 0, &lease);
        printf("%c %s, ", *page, have ? "runs" : "fails");
        if (have) SnesDs_CodeRelease(&lease);
    }
    printf("%u loads, %u errors\n", s_cache.loads, s_cache.errors);
    return 0;
}
`)
	program := p.path("loader")
	if b, err := exec.Command(cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-I"+p.dir, "-I"+p.root+"/include", "-I"+p.root+"/arm9", p.path("loader.c"), "-o", program).CombinedOutput(); err != nil {
		t.Fatalf("%v\n%s", err, b)
	}
	run := func(images func(a, b int)) string {
		t.Helper()
		os.RemoveAll(p.path("card"))
		p.write("card/other", "")
		cmd := exec.Command(program)
		cmd.Dir = p.path("card")
		in, err := cmd.StdinPipe()
		if err != nil {
			t.Fatal(err)
		}
		out, err := cmd.StdoutPipe()
		if err != nil {
			t.Fatal(err)
		}
		if err := cmd.Start(); err != nil {
			t.Fatal(err)
		}
		var a, b int
		lines := bufio.NewReader(out)
		if _, err := fmt.Fscanf(lines, "%d %d\n", &a, &b); err != nil {
			t.Fatal(err)
		}
		images(a, b)
		fmt.Fprintln(in)
		text, err := io.ReadAll(lines)
		if err != nil {
			t.Fatal(err)
		}
		if err := cmd.Wait(); err != nil {
			t.Fatal(err)
		}
		return string(text)
	}
	pages := func(a, b int) {
		p.archive(pageImage{0, 0, a, 200}, pageImage{0, 1, b, 192}, // right
			pageImage{1, 0, b, 100}, pageImage{1, 1, a, 100}, // swapped
			pageImage{2, 0, a, 100},                          // and none for the other
			pageImage{3, 0, a, 257}, pageImage{3, 1, b, 193}, // too large
			pageImage{4, 0, a, 12}, pageImage{4, 1, b + 1, 12})
		p.write("pages/p0005-s0.bin", contents(t, p.path("pages/p0004-s0.bin"))[:11])
		p.write("pages/p0005-s1.bin", "code"+contents(t, p.path("pages/p0001-s0.bin"))[4:])
		if out, err := p.tool("pack-pages", "pages", "pages.bin"); err != nil {
			t.Fatalf("%v\n%s", err, out)
		}
	}
	const want = "page 0: 200 192\npage 1: no 0 no 0\npage 2: 100 no 0\npage 3: no %s\npage 4: 12 no 0\npage 5: no 0 no 0\npage 6: no 0 no 0\n" +
		"0 runs, 0 runs, 1 fails, 0 runs, %s\n"
	// The archive's index says that page 3 is too large before anything is read.
	if got := run(func(a, b int) { pages(a, b); p.write("card/pages.bin", contents(t, p.path("pages.bin"))) }); got != fmt.Sprintf(want, "100 no 0", "1 loads, 1 errors") {
		t.Errorf("archive:\n%s", got)
	}
	if got := run(func(a, b int) {
		pages(a, b)
		files, _ := filepath.Glob(p.path("pages/*.bin"))
		for _, file := range files {
			p.write("card/"+filepath.Base(file), contents(t, file))
		}
	}); got != fmt.Sprintf(want, "100 no 0", "1 loads, 1 errors") {
		t.Errorf("loose images:\n%s", got)
	}
}

// Without the archive the program opens the images one by one. No check reads them.
func TestLoosePageImages(t *testing.T) {
	p := newHeapPort(t)
	p.link(4096, runtimeHeap(4096))
	p.write("build/game/nitrofs/rom.sfc", contents(t, p.path("game.sfc")))
	p.write("build/game/nitrofs/p0000-s0.bin", "code")
	pack := func() (string, error) {
		return p.run(nil, "sh", filepath.Join(p.root, "tools/pack_cartridge.sh"), "out.nds", portELF, "arm7.elf", "build/game/nitrofs")
	}
	if out, err := pack(); err == nil || p.exists("out.nds") || !strings.Contains(out, "pack-pages") {
		t.Errorf("%v\n%s", err, out)
	}
	// The 32 MB layout has no heap to check.
	checked := contents(t, p.path(portELF))
	p.write("game.s", ".global __end__\n.set __end__, 1\n")
	p.assemble()
	if out, err := pack(); err != nil || !p.exists("out.nds") {
		t.Errorf("32 MB: %v\n%s", err, out)
	}
	p.write(portELF, checked)
	os.Remove(p.path("build/game/nitrofs/p0000-s0.bin"))
	p.write("build/game/nitrofs/p0000-screen.bin", "a picture")
	if out, err := pack(); err != nil || !p.exists("out.nds") {
		t.Errorf("another file: %v\n%s", err, out)
	}
}
