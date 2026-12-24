package main

import (
	"encoding/json"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"slices"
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

// holdMap writes a map with these input sections, given as "output section file size".
func holdMap(sections ...string) string {
	var b strings.Builder
	addr := 0x02004b08
	for _, output := range []string{".text", ".rodata", ".itcm"} {
		fmt.Fprintf(&b, "%s 0x%08x 0x10000\n", output, addr)
		for _, s := range sections {
			var out, name, file string
			var size int
			if _, err := fmt.Sscan(s, &out, &name, &file, &size); err != nil {
				panic(err)
			}
			if out == output {
				fmt.Fprintf(&b, " %s\n                0x%08x 0x%x %s\n", name, addr, size, file)
				addr += size
			}
		}
	}
	return b.String()
}

func holdText(reference, current []string) (holdReport, string) {
	outputs := map[string]bool{".text": true, ".rodata": true, ".itcm": true}
	ref, cur := mapSections(holdMap(reference...), outputs), mapSections(holdMap(current...), outputs)
	matchLinks(ref, cur)
	var b strings.Builder
	r := holdOrder(&b, ".text", 2048, ref[".text"], cur[".text"])
	var placed []string
	for line := range strings.Lines(b.String()) {
		if strings.HasPrefix(line, "  ") && !strings.HasPrefix(line, "  . =") {
			placed = append(placed, strings.TrimSpace(line))
		}
	}
	return r, strings.Join(placed, " ")
}

func TestHoldMatching(t *testing.T) {
	const noArchive = "the maps do not tell which archive this extracted object is from"
	member := []string{".text .text.a lib/core.a(x.o) 16", ".text .text.b lib/core.a(x.o) 32", ".text .text.c lib/core.a(x.o) 64"}
	copied := []string{".text .text.a out/itcm/x.o 16", ".text .text.c out/itcm/x.o 64", ".itcm .itcm.b out/itcm/x.o 32"}
	for _, c := range []struct {
		name               string
		reference, current []string
		placed             string
		held, to, from     int      // bytes
		unmatched          []string // link:file(section):reason
	}{
		{name: "into ITCM", reference: member, current: copied,
			placed: "out/itcm/x.[o](.text.a) out/itcm/x.[o](.text.c)", held: 80, to: 32},
		{name: "out of ITCM", reference: copied, current: member,
			placed: "lib/core.a:x.o(.text.a) lib/core.a:x.o(.text.c)", held: 80, from: 32},
		{name: "extracted in both, one in, one out", reference: copied,
			current: []string{".text .text.b out/itcm/x.o 32", ".text .text.c out/itcm/x.o 64", ".itcm .itcm.a out/itcm/x.o 16"},
			placed:  "out/itcm/x.[o](.text.c)", held: 64, to: 16, from: 32},
		{name: "extracted to two folders", reference: append([]string{".text .text.d lib/core.a(y.o) 4"}, copied...),
			current: []string{".text .text.a other/itcm/x.o 16", ".text .text.c other/itcm/x.o 64", ".itcm .itcm.b other/itcm/x.o 32",
				".text .text.d other/itcm/y.o 4"},
			placed: "other/itcm/y.[o](.text.d) other/itcm/x.[o](.text.a) other/itcm/x.[o](.text.c)", held: 84},
		{name: "same base name elsewhere",
			reference: append([]string{".text .text.a lib/other.a(x.o) 8", ".text .text.a port/x.o 4"}, member...),
			current:   append([]string{".text .text.a lib/other.a(x.o) 8", ".text .text.a port/x.o 4"}, copied...),
			placed:    "lib/other.a:x.o(.text.a) port/x.o(.text.a) out/itcm/x.[o](.text.a) out/itcm/x.[o](.text.c)", held: 92, to: 32},
		{name: "same base name, removed from another archive",
			reference: append([]string{".text .text.a lib/other.a(x.o) 8", ".text .text.d lib/core.a(y.o) 4"}, member...),
			current:   append([]string{".text .text.d out/itcm/y.o 4"}, copied...),
			placed:    "out/itcm/y.[o](.text.d) out/itcm/x.[o](.text.a) out/itcm/x.[o](.text.c)", held: 84, to: 32,
			unmatched: []string{"reference:lib/other.a:x.o(.text.a):the object has nothing in this output section of this link"}},
		{name: "either archive possible",
			reference: []string{".text .text.a lib/core.a(x.o) 16", ".text .text.a lib/other.a(x.o) 8"},
			current:   []string{".text .text.a out/itcm/x.o 16"},
			unmatched: []string{"this:out/itcm/x.o(.text.a):" + noArchive,
				"reference:lib/core.a:x.o(.text.a):the object has nothing in this output section of this link",
				"reference:lib/other.a:x.o(.text.a):the object has nothing in this output section of this link"}},
		{name: "not an extracted object", reference: member[:1], current: []string{".text .text.a port/x.o 16"},
			unmatched: []string{"this:port/x.o(.text.a):the object has nothing in this output section of the reference",
				"reference:lib/core.a:x.o(.text.a):the object has nothing in this output section of this link"}},
		{name: "same function of another object in ITCM",
			reference: append([]string{".text .text.b port/z.o 4", ".text .text.e port/z.o 4"}, member...),
			current:   append([]string{".text .text.e port/z.o 4"}, copied...),
			placed:    "port/z.o(.text.e) out/itcm/x.[o](.text.a) out/itcm/x.[o](.text.c)", held: 84, to: 32,
			unmatched: []string{"reference:port/z.o(.text.b):the object has no such section in this link"}},
		{name: "resized, removed and new", reference: member,
			current: []string{".text .text.a out/itcm/x.o 20", ".text .text.n out/itcm/x.o 8", ".itcm .itcm.b out/itcm/x.o 32"},
			placed:  "out/itcm/x.[o](.text.a)", held: 20, to: 32,
			unmatched: []string{"this:out/itcm/x.o(.text.n):the object has no such section in the reference",
				"reference:lib/core.a:x.o(.text.c):the object has no such section in this link"}},
		{name: "repeated name", reference: append(member[:1:1], member[0]), current: copied[:1],
			unmatched: []string{"this:out/itcm/x.o(.text.a):the object has several sections of this name"}},
		{name: "merged strings", reference: member[:1], current: []string{copied[0], ".text .rodata.f.str1.4 out/itcm/x.o 8"},
			placed: "out/itcm/x.[o](.text.a)", held: 16,
			unmatched: []string{"this:out/itcm/x.o(.rodata.f.str1.4):merged strings, which the linker puts where the first of them is"}},
		{name: "LTO partitions",
			reference: []string{".text .text.a /tmp/ccA.ltrans0.ltrans.o 16", ".text .text.b /tmp/ccA.ltrans1.ltrans.o 32", ".text .text /tmp/ccA.ltrans1.ltrans.o 4"},
			current: []string{".text .text.b /tmp/ccB.ltrans0.ltrans.o 32", ".text .text /tmp/ccB.ltrans0.ltrans.o 4", ".text .text /tmp/ccB.ltrans1.ltrans.o 4",
				".itcm .itcm.a /tmp/ccB.ltrans1.ltrans.o 16"},
			placed: "*.ltrans.o(.text.b)", held: 32, to: 16,
			unmatched: []string{"this:/tmp/ccB.ltrans0.ltrans.o(.text):several LTO partitions have a section of this name",
				"this:/tmp/ccB.ltrans1.ltrans.o(.text):several LTO partitions have a section of this name"}},
	} {
		t.Run(c.name, func(t *testing.T) {
			r, placed := holdText(c.reference, c.current)
			if placed != c.placed {
				t.Errorf("placed %s\nwant   %s", placed, c.placed)
			}
			if r.HeldBytes != c.held || r.ToITCMBytes != c.to || r.FromITCMBytes != c.from {
				t.Errorf("held %d, to ITCM %d, from ITCM %d, want %d, %d, %d", r.HeldBytes, r.ToITCMBytes, r.FromITCMBytes, c.held, c.to, c.from)
			}
			var got []string
			for _, u := range r.Unmatched {
				got = append(got, u.Link+":"+u.File+"("+u.Section+"):"+u.Reason)
			}
			if !slices.Equal(got, c.unmatched) {
				t.Errorf("unmatched\n%s\nwant\n%s", strings.Join(got, "\n"), strings.Join(c.unmatched, "\n"))
			}
		})
	}
}

// The report accounts for every byte of the output section.
func TestHoldReport(t *testing.T) {
	dir := t.TempDir()
	path := func(name, text string) string {
		p := filepath.Join(dir, name)
		if err := os.WriteFile(p, []byte(text), 0o644); err != nil {
			t.Fatal(err)
		}
		return p
	}
	ref := path("ref.map", holdMap(".text .text.a lib/core.a(x.o) 16", ".text .text.b lib/core.a(x.o) 32", ".itcm .itcm.c out/itcm/y.o 8"))
	cur := path("cur.map", strings.Replace(holdMap(".text .text.a out/itcm/x.o 16", ".text .text.c lib/core.a(y.o) 8", ".text .text.n out/itcm/x.o 4",
		".itcm .itcm.b out/itcm/x.o 32"), "0x10000", "0x20", 1))
	saved := os.Stdout
	out, err := os.Create(filepath.Join(dir, "report"))
	if err != nil {
		t.Fatal(err)
	}
	os.Stdout = out
	err = holdLayout([]string{"--reference", ref, "--map", cur, "--output", filepath.Join(dir, "order.ld")})
	os.Stdout = saved
	out.Close()
	if err != nil {
		t.Fatal(err)
	}
	text, err := os.ReadFile(out.Name())
	if err != nil {
		t.Fatal(err)
	}
	var reports []holdReport
	if err := json.Unmarshal(text, &reports); err != nil || len(reports) != 1 {
		t.Fatalf("%v: %s", err, text)
	}
	r := reports[0]
	if r.Bytes != 32 || r.HeldBytes != 16 || r.Percent != 50 || r.ToITCMBytes != 32 || r.FromITCMBytes != 8 || r.LostBytes != 4 || r.RestBytes != 4 || len(r.Unmatched) != 1 {
		t.Errorf("report %+v", r)
	}
}

// GNU ld takes the patterns for extracted objects and for LTO partitions,
// whose names differ in every link.
func TestHoldLayoutLinkForms(t *testing.T) {
	const cc, ar = "arm-none-eabi-gcc", "arm-none-eabi-ar"
	for _, tool := range []string{cc, ar, "arm-none-eabi-objcopy"} {
		if _, err := exec.LookPath(tool); err != nil {
			t.Skip(tool + " not found")
		}
	}
	const functions = `int middle(int x) { return x * 3 + 1; }
int last(int x) { return x * 5 + 2; }
`
	const main = "int first(int), middle(int), last(int);\nint main(void) { return first(1) + middle(2) + last(3); }\n"
	outputs := map[string]bool{".text": true, ".itcm": true}
	setup := func(t *testing.T) (func(string, ...string), func(string, string), func(string, string, ...string) map[string][]holdSection) {
		dir := t.TempDir()
		run := func(name string, args ...string) {
			t.Helper()
			cmd := exec.Command(name, args...)
			cmd.Dir = dir
			if b, err := cmd.CombinedOutput(); err != nil {
				t.Fatalf("%v\n%s", err, b)
			}
		}
		write := func(name, text string) {
			t.Helper()
			if err := os.WriteFile(filepath.Join(dir, name), []byte(text), 0o644); err != nil {
				t.Fatal(err)
			}
		}
		write("main.c", main)
		link := func(out, order string, args ...string) map[string][]holdSection {
			t.Helper()
			args = append([]string{"-mthumb", "-Os", "-nostartfiles", "-nostdlib", "-Wl,-Ttext=0x8104", "-Wl,--section-start=.itcm=0x4000",
				"-Wl,-e,main", "-Wl,--gc-sections", "-Wl,-Map," + out + ".map", "-o", out + ".elf"}, args...)
			if order != "" {
				write("order.ld", order)
				args = append(args, "-Wl,--section-ordering-file=order.ld")
			}
			run(cc, args...)
			text, err := os.ReadFile(filepath.Join(dir, out+".map"))
			if err != nil {
				t.Fatal(err)
			}
			return mapSections(string(text), outputs)
		}
		if err := os.Mkdir(filepath.Join(dir, "itcm"), 0o755); err != nil {
			t.Fatal(err)
		}
		return run, write, link
	}
	check := func(t *testing.T, ref, plain map[string][]holdSection, relink func(string) map[string][]holdSection, names ...string) {
		t.Helper()
		matchLinks(ref, plain)
		var b strings.Builder
		r := holdOrder(&b, ".text", 2048, ref[".text"], plain[".text"])
		held := relink(b.String())
		addr := func(m map[string][]holdSection, name string) int {
			for _, s := range m[".text"] {
				if s.Name == name {
					return s.Addr
				}
			}
			t.Fatalf("no %s in %+v", name, m)
			return 0
		}
		moved := false
		for _, name := range names {
			moved = moved || addr(plain, name) != addr(ref, name)
			if got, want := addr(held, name), addr(ref, name); (got-want)%2048 != 0 {
				t.Errorf("%s at %#x, reference %#x\n%s", name, got, want, b.String())
			}
		}
		if !moved {
			t.Error("nothing moved without holding")
		}
		if r.Held != len(names) {
			t.Errorf("held %d sections, want %d: %+v", r.Held, len(names), r)
		}
	}
	const first = "int first(int x) { return x * x * x + 1; }\n"
	t.Run("extracted", func(t *testing.T) {
		run, write, link := setup(t)
		write("x.c", first+functions)
		run(cc, "-mthumb", "-Os", "-fno-toplevel-reorder", "-ffunction-sections", "-c", "x.c", "main.c")
		run(ar, "rcs", "core.a", "x.o")
		run("arm-none-eabi-objcopy", "--rename-section", ".text.first=.itcm.first", "x.o", "itcm/x.o")
		script := "SECTIONS { .itcm 0x4000 : { *(.itcm.*) } } INSERT BEFORE .text;\n"
		write("itcm.ld", script)
		objects := []string{"main.o", "itcm/x.o", "core.a", "-Wl,-T,itcm.ld"}
		ref := link("ref", "", "main.o", "core.a")
		check(t, ref, link("plain", "", objects...), func(order string) map[string][]holdSection {
			return link("held", order, objects...)
		}, ".text.middle", ".text.last", ".text.startup.main")
	})
	t.Run("LTO", func(t *testing.T) {
		_, write, link := setup(t)
		options := []string{"-flto=1", "-flto-partition=max", "-fno-inline", "-fno-ipa-cp", "-fno-ipa-icf", "-ffunction-sections", "main.c", "x.c"}
		write("x.c", first+functions)
		ref := link("ref", "", options...)
		if !slices.ContainsFunc(ref[".text"], func(s holdSection) bool { return ltoObject(s.File) != "" }) {
			t.Skipf("no LTO partitions in %+v", ref)
		}
		write("x.c", "int first(int x) { return x * x * x * 9 + (x ^ 77) * x + 1; }\n"+
			"int middle(int x) { return x * 3 + 1; }\nint last(int x) { return x * x * x * 11 + (x ^ 55) * x + 1; }\n")
		check(t, ref, link("plain", "", options...), func(order string) map[string][]holdSection {
			return link("held", order, options...)
		}, ".text.first", ".text.middle", ".text.last", ".text.startup.main")
	})
}
