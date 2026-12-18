package main

import (
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
)

const holdReferenceMap = `.init           0x02004b00        0x8
.text           0x02004b08     0x1000
 *(EXCLUDE_FILE(*.twl* *.itcm*) .text)
 .text          0x02004b08       0x44 build/game/snesds/coroutine.o
                0x02004b08                SnesDs_CoroutineSwitch
 .text.kept_long_name_that_wraps
                0x02004b4c      0x100 build/core/libgame.a(program.o)
                0x02004b4c                kept_long_name_that_wraps
 .text.grows    0x02004c4c       0x40 build/core/libgame.a(program.o)
 .text.gone     0x02004c8c       0x10 build/game/port/game.o
 *fill*         0x02004c9c        0x4 ff
 .text.after    0x02004ca0       0x20 build/core/libgame.a(program.o)
 .text.twice    0x02004cc0        0x8 build/core/libgame.a(util.o)
 .text.twice    0x02004cc8        0x8 build/core/libgame.a(util.o)
 .text.empty    0x02004cd0        0x0 build/core/libgame.a(program.o)
                0x02004cd0       0x60 linker stubs
.fini           0x02005b08        0x8
.rodata         0x02005b10      0x100
 .rodata.table  0x02005b10       0x40 build/core/libgame.a(program.o)
 .rodata.str1.4
                0x02005b50       0x10 build/game/port/game.o
.data           0x02005c10       0x10
 .data.x        0x02005c10       0x10 build/game/port/game.o
.itcm           0x01ff0000      0x100 load address 0x02005c20
 .itcm.hot      0x01ff0000      0x100 build/game/itcm/program.o
`

func TestMapSections(t *testing.T) {
	got := mapSections(holdReferenceMap, map[string]bool{".text": true, ".rodata": true, ".data": true, ".bss": true})
	var text []string
	for _, s := range got[".text"] {
		text = append(text, s.key())
	}
	want := "build/game/snesds/coroutine.o(.text) build/core/libgame.a:program.o(.text.kept_long_name_that_wraps) " +
		"build/core/libgame.a:program.o(.text.grows) build/game/port/game.o(.text.gone) " +
		"build/core/libgame.a:program.o(.text.after) build/core/libgame.a:util.o(.text.twice) build/core/libgame.a:util.o(.text.twice)"
	if strings.Join(text, " ") != want {
		t.Errorf("text sections\n%s\nwant\n%s", strings.Join(text, " "), want)
	}
	if s := got[".text"][1]; s.Addr != 0x02004b4c || s.Size != 0x100 {
		t.Errorf("wrapped section %+v", s)
	}
	if len(got[".rodata"]) != 1 || len(got[".data"]) != 1 || len(got[".itcm"]) != 0 {
		t.Errorf("other sections %+v", got)
	}
}

func TestHoldOrder(t *testing.T) {
	outputs := map[string]bool{".text": true}
	ref := mapSections(holdReferenceMap, outputs)[".text"]
	// grows by 8 bytes, gone is removed, fresh is new.
	current := strings.NewReplacer(
		"0x40 build/core/libgame.a(program.o)", "0x48 build/core/libgame.a(program.o)",
		" .text.gone     0x02004c8c       0x10 build/game/port/game.o\n", " .text.fresh    0x02004c8c       0x10 build/game/port/game.o\n",
	).Replace(holdReferenceMap)
	var b strings.Builder
	r := holdOrder(&b, ".text", 2048, ref, mapSections(current, outputs)[".text"])
	if r.Held != 4 || r.HeldBytes != 0x1ac || r.Changed != 1 || r.Removed != 1 || r.New != 1 || r.Ambiguous != 1 {
		t.Errorf("report %+v", r)
	}
	fill := func(at string) string {
		return "  . = ((ABSOLUTE(.) & 0x7ff) != 0 && (ABSOLUTE(.) & 0x7ff) <= " + at +
			") ? ALIGN(0x800) - 0x800 + " + at + " : ALIGN(0x800) + " + at + ";\n"
	}
	want := ".text : {\n" + fill("0x308") + "  build/game/snesds/coroutine.o(.text)\n" +
		fill("0x34c") + "  build/core/libgame.a:program.o(.text.kept_long_name_that_wraps)\n" +
		fill("0x44c") + "  build/core/libgame.a:program.o(.text.grows)\n" +
		fill("0x4a0") + "  build/core/libgame.a:program.o(.text.after)\n}\n"
	if b.String() != want {
		t.Errorf("ordering\n%s\nwant\n%s", b.String(), want)
	}
}

// GNU ld places the held sections and fills to the reference positions.
func TestHoldLayoutLink(t *testing.T) {
	gcc, err := exec.LookPath("arm-none-eabi-gcc")
	if err != nil {
		t.Skip("arm-none-eabi-gcc not found")
	}
	dir := t.TempDir()
	write := func(name, text string) string {
		path := filepath.Join(dir, name)
		if err := os.WriteFile(path, []byte(text), 0o644); err != nil {
			t.Fatal(err)
		}
		return path
	}
	link := func(src, order, out string) string {
		obj := filepath.Join(dir, "a.o")
		if b, err := exec.Command(gcc, "-mthumb", "-Os", "-fno-inline", "-fno-toplevel-reorder", "-ffunction-sections", "-fdata-sections", "-c", src, "-o", obj).CombinedOutput(); err != nil {
			t.Fatalf("%v\n%s", err, b)
		}
		// Starts off the way boundaries, to check that fill uses absolute addresses.
		args := []string{"-nostartfiles", "-nostdlib", "-Wl,-Ttext=0x8104", "-Wl,-Tdata=0x20234", "-Wl,-e,main", "-Wl,--gc-sections",
			"-Wl,-Map," + out + ".map", obj, "-o", out + ".elf"}
		if order != "" {
			args = append(args, "-Wl,--section-ordering-file="+order)
		}
		cmd := exec.Command(gcc, args...)
		cmd.Dir = dir
		if b, err := cmd.CombinedOutput(); err != nil {
			t.Fatalf("%v\n%s", err, b)
		}
		text, err := os.ReadFile(out + ".map")
		if err != nil {
			t.Fatal(err)
		}
		return string(text)
	}
	const body = `int middle(int x) { return x * 3 + 1; }
int last(int x) { return x * 5 + 2; }
int table[4] = {1, 2, 3, 4};
int main(void) { return first(1) + middle(2) + last(3) + head[0] + table[1]; }
`
	refMap := link(write("ref.c", "int first(int x) { return x + 1; }\nint head[2] = {5, 6};\n"+body), "", filepath.Join(dir, "ref"))
	// first and head grow. Unheld, the sections after them move.
	grown := write("new.c", "int first(int x) { return x * x * x + x * 7 + 1; }\nint head[9] = {5, 6};\n"+body)
	outputs := map[string]bool{".text": true, ".data": true}
	plainMap := link(grown, "", filepath.Join(dir, "plain"))
	ref, plain := mapSections(refMap, outputs), mapSections(plainMap, outputs)
	var b strings.Builder
	holdOrder(&b, ".text", 2048, ref[".text"], plain[".text"])
	holdOrder(&b, ".data", 1024, ref[".data"], plain[".data"])
	held := mapSections(link(grown, write("order.ld", b.String()), filepath.Join(dir, "held")), outputs)
	addr := func(m map[string][]holdSection, output, name string) int {
		for _, s := range m[output] {
			if s.Name == name {
				return s.Addr
			}
		}
		t.Fatalf("no %s in %+v", name, m)
		return 0
	}
	for _, c := range []struct {
		output, name string
		way          int
	}{{".text", ".text.middle", 2048}, {".text", ".text.last", 2048}, {".data", ".data.table", 1024}} {
		if addr(plain, c.output, c.name) == addr(ref, c.output, c.name) {
			t.Fatalf("%s did not move without holding", c.name)
		}
		if got, want := addr(held, c.output, c.name), addr(ref, c.output, c.name); (got-want)%c.way != 0 {
			t.Errorf("%s at %#x, reference %#x", c.name, got, want)
		}
	}
	// A section that grew keeps its start.
	if got, want := addr(held, ".text", ".text.first"), addr(ref, ".text", ".text.first"); (got-want)%2048 != 0 {
		t.Errorf(".text.first at %#x, reference %#x", got, want)
	}
}
