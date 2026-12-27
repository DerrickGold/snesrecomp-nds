package main

import (
	"debug/elf"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"maps"
	"os"
	"os/exec"
	"path/filepath"
	"reflect"
	"slices"
	"strings"
	"testing"
)

// heapPort is a port with small programs in place of links, and the real
// packaging scripts.
type heapPort struct {
	t         *testing.T
	dir, root string
	as        string
}

const (
	portELF = "build/game/game.elf"
	portMap = "build/game/game.map"
	portEnd = 0x02200000
	// Where the test program has an array, and a section above the heap, if it has them.
	portArray = portEnd - 4096
	portHigh  = 0x02300000
)

func newHeapPort(t *testing.T) *heapPort {
	as, err := exec.LookPath("arm-none-eabi-as")
	if err != nil {
		t.Skip("arm-none-eabi-as not found")
	}
	root, err := filepath.Abs("../..")
	if err != nil {
		t.Fatal(err)
	}
	p := &heapPort{t, t.TempDir(), root, as}
	p.write("tool", "#!/bin/sh\nexec "+os.Args[0]+" -test.run='^TestBootHeapHelper$' -- \"$@\"\n")
	p.write("blocksds/tools/ndstool/ndstool", "#!/bin/sh\necho \"$@\" > args\necho cartridge > \"$2\"\n")
	p.write("game.sfc", string(testROM(1<<20, 0, 0)))
	// The usual script defines __end__.
	p.write("game.ld", fmt.Sprintf("SECTIONS { .text 0x02000000 : { *(.text*) } .array %#x (NOLOAD) : { *(.array) } .high %#x (NOLOAD) : { *(.high) } }\n", portArray, portHigh))
	return p
}

func (p *heapPort) path(name string) string { return filepath.Join(p.dir, name) }

func (p *heapPort) write(name, text string) {
	p.t.Helper()
	if err := os.MkdirAll(filepath.Dir(p.path(name)), 0o755); err != nil {
		p.t.Fatal(err)
	}
	if err := os.WriteFile(p.path(name), []byte(text), 0o755); err != nil {
		p.t.Fatal(err)
	}
}

func (p *heapPort) exists(name string) bool {
	_, err := os.Stat(p.path(name))
	return err == nil
}

// link starts from an empty build/game, as build_arm9.sh does. The heap has
// free bytes from the program's end to the limit.
func (p *heapPort) link(free int, parts map[string]int, functions ...string) {
	p.t.Helper()
	os.RemoveAll(p.path("build/game"))
	text := ".macro abs name, value\n.global \\name\n.set \\name, \\value\n.endm\n.text\n"
	for _, name := range append([]string{"SnesDs_Run"}, functions...) {
		text += name + ":\n.word 0\n"
	}
	all := map[string]int{"__end__": portEnd, bootHeapLimit: portEnd + free, bootHeapROM + "page_bytes": 0}
	maps.Copy(all, parts)
	for _, name := range slices.Sorted(maps.Keys(all)) {
		text += fmt.Sprintf("abs %s, %d\n", name, all[name])
	}
	p.write("game.s", text+memory(fixedMemory+"audio", "object", portAudio, 4096))
	p.write(portMap, fmt.Sprintf("ewram     0x02000000       0x002fe000\n  0x%08x    __end__ = ABSOLUTE (.)\n"+
		"  0x000077c0     __itcm_size = (__itcm_end - __itcm_start)\n", portEnd))
	p.assemble()
}

// portAudio is where the test program has memory of the layer above the heap.
const portAudio = 0x02380000

// memory defines a symbol for memory that a program uses.
func memory(name, kind string, start, bytes int) string {
	return fmt.Sprintf(".global %[1]s\n.type %[1]s, %%%[2]s\n.set %[1]s, %[3]d\n.size %[1]s, %[4]d\n", name, kind, start, bytes)
}

// assemble makes a program of game.s, at the start of main memory.
func (p *heapPort) assemble() {
	p.t.Helper()
	for _, command := range [][]string{
		{p.as, p.path("game.s"), "-o", p.path("game.o")},
		{strings.TrimSuffix(p.as, "as") + "ld", "-T", p.path("game.ld"), "-e", "0", p.path("game.o"), "-o", p.path(portELF)},
	} {
		if b, err := exec.Command(command[0], command[1:]...).CombinedOutput(); err != nil {
			p.t.Fatalf("%v\n%s", err, b)
		}
	}
}

// add puts more into the program.
func (p *heapPort) add(text string) {
	p.t.Helper()
	p.write("game.s", contents(p.t, p.path("game.s"))+text)
	p.assemble()
}

func (p *heapPort) run(env []string, name string, args ...string) (string, error) {
	cmd := exec.Command(name, args...)
	cmd.Dir = p.dir
	cmd.Env = append(append(os.Environ(), "SNESDS_BOOT_HEAP_HELPER=1", "SNESDS_TOOL="+p.path("tool"), "BLOCKSDS="+p.path("blocksds"),
		"SNESDS_STOCK_RAM=1", "SNESDS_RUNTIME="+p.dir), env...)
	out, err := cmd.CombinedOutput()
	return string(out), err
}

func (p *heapPort) tool(args ...string) (string, error) { return p.run(nil, p.path("tool"), args...) }

// mark links the same program once more, as a provisional one.
func (p *heapPort) mark() {
	p.t.Helper()
	p.add(".global " + provisionalLink + "\n.set " + provisionalLink + ", 1\n")
}

func (p *heapPort) final(args ...string) (string, error) {
	return p.tool(append([]string{"fit", "--final-map", portMap, "--elf", portELF, "--require-boot-heap"}, args...)...)
}

// pack makes the cartridge both ways and returns the port's visible output.
func (p *heapPort) pack(env ...string) (string, bool) {
	p.t.Helper()
	var logs string
	var made [2]bool
	for i, script := range [][]string{
		{"tools/make_nds.sh", "game.sfc"},
		{"tools/pack_cartridge.sh", "out.nds", portELF, "arm7.elf", "build/game/nitrofs"},
	} {
		if i == 1 {
			p.write("build/game/nitrofs/rom.sfc", contents(p.t, p.path("game.sfc")))
			if p.exists("pages.bin") {
				p.write("build/game/nitrofs/pages.bin", contents(p.t, p.path("pages.bin")))
			}
		}
		output := []string{"build/game/snesds.nds", "out.nds"}[i]
		// What an earlier build left must not pass for the result.
		p.write(output, "old")
		script[0] = filepath.Join(p.root, script[0])
		out, err := p.run(append(env, "SNESDS_CODE_PAGES_DIR="+p.pages()), "sh", script...)
		logs += out
		made[i] = p.exists(output) && contents(p.t, p.path(output)) == "cartridge\n"
		if made[i] != (err == nil) && !slices.Contains(env, "SNESDS_PACK_SIZING=1") || err != nil && p.exists(output) {
			p.t.Errorf("%s: %v, made %v\n%s", script[0], err, made[i], out)
		}
	}
	if made[0] != made[1] {
		p.t.Errorf("the two scripts disagree: %v\n%s", made, logs)
	}
	return logs, made[0]
}

func (p *heapPort) pages() string {
	if p.exists("pages") {
		return "pages"
	}
	return ""
}

func (p *heapPort) report(args ...string) heapReport {
	p.t.Helper()
	cmd := append([]string{"boot-heap", "--elf", portELF, "--sizing", "--json"}, args...)
	out, err := p.tool(cmd...)
	if err != nil {
		p.t.Fatalf("%v\n%s", err, out)
	}
	line, _, _ := strings.Cut(out, "\n")
	var r heapReport
	if err := json.Unmarshal([]byte(line), &r); err != nil {
		p.t.Fatalf("%v\n%s", err, out)
	}
	return r
}

func runtimeHeap(bytes int) map[string]int { return map[string]int{bootHeapPart + "runtime": bytes} }

// Every way from a link to a cartridge.
func TestDeliverable(t *testing.T) {
	const need = 1 << 20
	const final, measure = "final", "SNESDS_PACK_SIZING=1"
	for _, tc := range []struct {
		name        string
		free        int
		provisional bool
		accept      bool
		want        string // empty if it makes a cartridge
	}{
		{"fits exactly", need, false, false, ""},
		{"one byte short", need - 1, false, false, "Short by 1 bytes"},
		// The size of a shortfall that a real port had.
		{"4,387 bytes short", need - 4387, false, false, "Short by 4387 bytes"},
		{"provisional, fits", need, true, false, "no final check has passed"},
		{"provisional, short", need - 1, true, false, "Short by 1 bytes"},
		{"provisional, accepted", need, true, true, ""},
		{"provisional, short, not accepted", need - 1, true, true, "Short by 1 bytes"},
	} {
		p := newHeapPort(t)
		p.link(tc.free, runtimeHeap(need))
		if tc.provisional {
			p.mark()
		}
		if tc.accept {
			out, err := p.final("--accept-final")
			if (err == nil) != (tc.want == "") || !strings.Contains(out, tc.want) || (err == nil) != p.exists(portELF+finalMark) {
				t.Errorf("%s: %s: %v\n%s", tc.name, final, err, out)
			}
		}
		out, made := p.pack()
		if made != (tc.want == "") || !strings.Contains(out, tc.want) || p.exists("out.sizing.nds") {
			t.Errorf("%s: made %v\n%s", tc.name, made, out)
		}
		// Measuring always works, under another name and with the whole report.
		out, made = p.pack(measure)
		if made || !p.exists("out.sizing.nds") || !p.exists("build/game/snesds.sizing.nds") || !strings.Contains(out, "\n  modeled margin ") ||
			!strings.Contains(contents(t, p.path("args")), "SIZING ONLY") {
			t.Errorf("%s: sizing made %v\n%s", tc.name, made, out)
		}
	}
}

// A mark or record speaks for one ELF only.
func TestDeliverableStale(t *testing.T) {
	p := newHeapPort(t)
	expect := func(name string, want bool) {
		t.Helper()
		if out, made := p.pack(); made != want {
			t.Errorf("%s: made %v\n%s", name, made, out)
		}
	}
	p.link(4096, runtimeHeap(4096))
	p.mark()
	expect("provisional", false)
	if out, err := p.final("--accept-final"); err != nil {
		t.Fatalf("%v\n%s", err, out)
	}
	expect("accepted", true)
	record := contents(t, p.path(portELF+finalMark))

	// A record of another program is an error, also for one that needs none.
	p.link(4104, runtimeHeap(4096))
	p.write(portELF+finalMark, record)
	refuse := func(name, want string) {
		t.Helper()
		if out, made := p.pack(); made || !strings.Contains(out, want) {
			t.Errorf("%s: made %v\n%s", name, made, out)
		}
	}
	refuse("ordinary link, foreign record", "is the final check of a different ELF")
	p.mark()
	refuse("provisional link, foreign record", "is the final check of a different ELF")
	p.write(portELF+finalMark, "{")
	refuse("damaged record", finalMark+": ")

	// A failed final check takes back an earlier pass.
	if _, err := p.final("--accept-final"); err != nil {
		t.Fatal(err)
	}
	if out, err := p.final("--accept-final", "--report", "gone.json"); err == nil || !strings.Contains(out, "gone.json") {
		t.Errorf("no such file: %v\n%s", err, out)
	}
	expect("failed after a pass", false)

	// A clean final link after a provisional failure.
	p.link(4095, runtimeHeap(4096))
	p.mark()
	expect("provisional and short", false)
	p.link(4096, runtimeHeap(4096))
	if out, err := p.final(); err != nil || p.exists(portELF+finalMark) {
		t.Errorf("clean final link: %v\n%s", err, out)
	}
	expect("clean final link", true)

	p.write(portELF+finalMark+"/x", "")
	expect("record is a folder", false)
}

// Nothing has the name of the cartridge after a run that did not finish: neither
// the part that ndstool leaves when it fails, or when all of it is interrupted,
// nor a cartridge of an earlier run.
func TestPackingFails(t *testing.T) {
	const ndstool = "blocksds/tools/ndstool/ndstool"
	p := newHeapPort(t)
	p.link(4096, runtimeHeap(4096))
	works := contents(t, p.path(ndstool))
	fails := func(name, script string, env []string, args ...string) (string, error) {
		t.Helper()
		output := map[string]string{"make_nds.sh": "build/game/snesds", "pack_cartridge.sh": "out"}[script] + ".nds"
		sizing := strings.Replace(output, ".nds", ".sizing.nds", 1)
		kept, wrong := sizing, output // a run touches one of the two only
		if slices.Contains(env, "SNESDS_PACK_SIZING=1") {
			kept, wrong = output, sizing
		}
		p.write(output, "old")
		p.write(sizing, "old")
		out, err := p.run(env, "sh", append([]string{filepath.Join(p.root, "tools", script)}, args...)...)
		if err == nil || p.exists(wrong) || !p.exists(kept) {
			t.Errorf("%s: %s %v: %v, %s exists: %v, %s exists: %v\n%s", name, script, env, err, wrong, p.exists(wrong), kept, p.exists(kept), out)
		}
		return out, err
	}
	sizing := []string{"SNESDS_PACK_SIZING=1"}
	pack := []string{"out.nds", portELF, "arm7.elf", "build/game/nitrofs"}
	for _, env := range [][]string{nil, sizing} {
		p.write(ndstool, "#!/bin/sh\necho part > \"$2\"\necho the card is full\nexit 7\n")
		for script, args := range map[string][]string{"make_nds.sh": {"game.sfc"}, "pack_cartridge.sh": pack} {
			// The missing ROM case can leave an empty directory. Either tool may run first.
			if script == "pack_cartridge.sh" && !p.exists("build/game/nitrofs/rom.sfc") {
				p.write("build/game/nitrofs/rom.sfc", contents(t, p.path("game.sfc")))
			}
			out, err := fails("a full card", script, env, args...)
			var exit *exec.ExitError
			if !errors.As(err, &exit) || exit.ExitCode() != 7 || !strings.Contains(out, "the card is full") {
				t.Errorf("%s %v: %v, want the status of ndstool\n%s", script, env, err, out)
			}
		}
		for _, signal := range []string{"INT", "TERM", "HUP"} {
			p.write(ndstool, "#!/bin/sh\necho part > \"$2\"\nkill -"+signal+" $PPID\nsleep 0.1\nkill -KILL $$\n")
			fails(signal, "pack_cartridge.sh", env, pack...)
		}
		p.write(ndstool, works)
		fails("no pages", "make_nds.sh", append(slices.Clone(env), "SNESDS_CODE_PAGES_DIR=gone"), "game.sfc")
		fails("no ROM", "make_nds.sh", env, "gone.sfc")
	}
	// The 32 MB layout patches the header of the finished cartridge.
	p.write(ndstool, "#!/bin/sh\necho short > \"$2\"\n")
	fails("no header", "make_nds.sh", []string{"SNESDS_STOCK_RAM=0", "SNESDS_ARM7=arm7.elf"}, "game.sfc")
}

// Copying or renaming a provisional program changes nothing about it.
func TestDeliverableCopy(t *testing.T) {
	p := newHeapPort(t)
	pack := func(name, elf, want string) {
		t.Helper()
		p.write("nitrofs/rom.sfc", contents(t, p.path("game.sfc")))
		out, err := p.run(nil, "sh", filepath.Join(p.root, "tools/pack_cartridge.sh"), "copy.nds", elf, "arm7.elf", "nitrofs")
		if made := p.exists("copy.nds"); made != (want == "") || made != (err == nil) || !strings.Contains(out, want) {
			t.Errorf("%s: %v, made %v\n%s", name, err, made, out)
		}
	}
	p.link(4096, runtimeHeap(4096))
	p.write("ordinary/other.elf", contents(t, p.path(portELF)))
	pack("ordinary copy", "ordinary/other.elf", "")
	p.mark()
	p.write("away/other.elf", contents(t, p.path(portELF)))
	pack("provisional copy", "away/other.elf", "no final check has passed")
	if out, err := p.final("--accept-final"); err != nil {
		t.Fatalf("%v\n%s", err, out)
	}
	pack("accepted, copied without its record", "away/other.elf", "no final check has passed")
	p.write("away/other.elf"+finalMark, contents(t, p.path(portELF+finalMark)))
	pack("accepted, copied with its record", "away/other.elf", "")
}

// Without symbols nobody can tell how a program was linked.
func TestDeliverableStripped(t *testing.T) {
	p := newHeapPort(t)
	for _, tc := range []struct {
		name, want         string
		provisional, limit bool
		strip              []string
	}{
		{"all symbols", "has no symbol table", true, true, []string{"--strip-all"}},
		{"all symbols, ordinary link", "has no symbol table", false, true, []string{"--strip-all"}},
		{"all but one", "has no __end__", true, true, []string{"--strip-all", "--keep-symbol=other"}},
		{"debugging information only", "no final check has passed", true, true, []string{"--strip-debug"}},
		{"older program", "", false, false, []string{"--strip-debug"}},
	} {
		p.link(4096, runtimeHeap(4096), "other")
		if !tc.limit {
			p.write("game.s", fmt.Sprintf(".global __end__\n.set __end__, %d\n.global other\nother: .word 0\n", portEnd))
			p.assemble()
		}
		if tc.provisional {
			p.mark()
		}
		if b, err := exec.Command("arm-none-eabi-objcopy", append(tc.strip, p.path(portELF))...).CombinedOutput(); err != nil {
			t.Fatalf("%v\n%s", err, b)
		}
		if out, made := p.pack(); made != (tc.want == "") || !strings.Contains(out, tc.want) {
			t.Errorf("%s: made %v\n%s", tc.name, made, out)
		}
		if _, err := p.tool("boot-heap", "--elf", portELF); (err != nil) != (tc.want == "has no symbol table") {
			t.Errorf("%s: plain check: %v", tc.name, err)
		}
	}
}

// The flag that build_arm9.sh gives the linker leaves everything that is
// loaded as it was: program headers, entry point, and loaded sections.
func TestProvisionalLinkBytes(t *testing.T) {
	gcc, err := exec.LookPath("arm-none-eabi-gcc")
	if err != nil {
		t.Skip("arm-none-eabi-gcc not found")
	}
	p := newHeapPort(t)
	script := contents(t, filepath.Join(p.root, "tools/build_arm9.sh"))
	_, flag, _ := strings.Cut(script, "\nPROV_LINK=")
	flag, _, _ = strings.Cut(flag, "\n")
	if !strings.Contains(flag, provisionalLink) {
		t.Fatalf("build_arm9.sh links with %q", flag)
	}
	// Merged strings, calls that need a veneer, data, and functions to drop.
	source := "__attribute__((noipa)) int other(const char *); __attribute__((noipa, target(\"arm\"))) int far(int);\nint counter = 7; int zero[9];\n"
	for i := range 40 {
		source += fmt.Sprintf("__attribute__((noinline)) int f%d(int x) { return other(\"text %d\") + far(x + %d) + counter++; }\n", i, i%25, i)
	}
	source += "int main(void) { int n = zero[0];\n"
	for i := range 30 {
		source += fmt.Sprintf("n += f%d(n);\n", i)
	}
	p.write("a.c", source+"return n; }\n")
	p.write("b.c", "__attribute__((noipa)) int other(const char *s) { return s[0] + s[5]; }\n__attribute__((noipa, target(\"arm\"), section(\".far\"))) int far(int x) { return x * other(\"text 3\"); }\n")
	type image struct {
		header   elf.FileHeader
		segments []elf.ProgHeader
		sections []elf.SectionHeader
		bytes    []string
	}
	for _, lto := range []string{"-fno-lto", "-flto"} {
		load := func(extra ...string) image {
			t.Helper()
			args := append([]string{"-mthumb", "-mcpu=arm946e-s+nofp", "-O2", "-ffunction-sections", "-fdata-sections", "-nostdlib", lto,
				p.path("a.c"), p.path("b.c"), "-Wl,--gc-sections,-e,main,-Ttext=0x02000000,--section-start=.far=0x04000000", "-o", p.path("a.elf")}, extra...)
			if b, err := exec.Command(gcc, args...).CombinedOutput(); err != nil {
				t.Fatalf("%v\n%s", err, b)
			}
			f, err := elf.Open(p.path("a.elf"))
			if err != nil {
				t.Fatal(err)
			}
			defer f.Close()
			im := image{header: f.FileHeader}
			for _, s := range f.Progs {
				im.segments = append(im.segments, s.ProgHeader)
				b, err := io.ReadAll(s.Open())
				if err != nil {
					t.Fatal(err)
				}
				im.bytes = append(im.bytes, string(b))
			}
			for _, s := range f.Sections {
				if s.Flags&elf.SHF_ALLOC != 0 {
					im.sections = append(im.sections, s.SectionHeader)
				}
			}
			return im
		}
		plain, marked := load(), load(flag)
		if !reflect.DeepEqual(plain, marked) || len(plain.segments) < 2 {
			t.Errorf("%s: the mark changes the program\n%+v\n%+v", lto, plain, marked)
		}
		if symbols, err := exec.Command("arm-none-eabi-nm", p.path("a.elf")).Output(); err != nil || !strings.Contains(string(symbols), " A "+provisionalLink+"\n") ||
			!strings.Contains(string(symbols), "_from_thumb") {
			t.Errorf("%s: no mark or no veneer: %v\n%s", lto, err, symbols)
		}
	}
}

func TestFinalCheck(t *testing.T) {
	p := newHeapPort(t)
	p.link(4096, map[string]int{bootHeapPart + "platform": 992})
	if out, err := p.final("--accept-final"); err == nil || !strings.Contains(out, "missing stock boot heap") || p.exists(portELF+finalMark) {
		t.Errorf("missing declaration: %v\n%s", err, out)
	}
	p.link(4096, runtimeHeap(4096))
	p.write(portMap, strings.Replace(contents(t, p.path(portMap)), "0x02200000", "0x02200008", 1))
	if out, err := p.final(); err == nil || !strings.Contains(out, "different links") {
		t.Errorf("map of another link: %v\n%s", err, out)
	}
	p.link(4096, runtimeHeap(4096))
	for _, tc := range []struct{ args, want string }{
		{"fit --final-map MAP --elf ELF --accept-final", "needs --require-boot-heap"},
		{"fit --final-map MAP --rom card.sfc", "need --elf"},
		{"fit --final-map MAP --report card.json", "need --elf"},
		{"boot-heap --elf ELF --sizing --deliver --nitrofs .", "excludes --sizing"},
		{"boot-heap --elf ELF --deliver", "needs --nitrofs"},
	} {
		if out, err := p.tool(strings.Fields(strings.NewReplacer("MAP", portMap, "ELF", portELF).Replace(tc.args))...); err == nil || !strings.Contains(out, tc.want) {
			t.Errorf("%s: %v\n%s", tc.args, err, out)
		}
	}
	// A program without a heap limit has nothing to check, but a sizing pass stays one.
	p.write("game.s", ".global __end__\n.set __end__, 1\n")
	if b, err := exec.Command(p.as, p.path("game.s"), "-o", p.path(portELF)).CombinedOutput(); err != nil {
		t.Fatalf("%v\n%s", err, b)
	}
	if out, made := p.pack(); !made {
		t.Errorf("no limit: refused\n%s", out)
	}
	p.mark()
	if out, made := p.pack(); made {
		t.Errorf("no limit, provisional: made\n%s", out)
	}
}

// A driver that sizes slots below a fixed end from a trial link, and checks
// the final one, gets one answer: what the slots give up is what the final
// link has.
func TestHeapSizing(t *testing.T) {
	const slots, largest = 3, 24 << 10
	for _, tc := range []struct {
		name            string
		available, want int
	}{
		{"one screen", -(slots * 8 << 10), 16 << 10},
		{"no byte to spare", -(slots * 8 << 10) - 1, 15 << 10},
		{"two screens", 5000, largest},
	} {
		p := newHeapPort(t)
		parts := map[string]int{bootHeapPart + "runtime": 200000, bootHeapExtra + "launch_path": 1032, heapReserved + "scratch": 600}
		free := 201632 + tc.available
		p.link(free, parts)
		p.mark()
		r := p.report()
		if r.BootHeap.Available != tc.available || r.Version != heapReportVersion {
			t.Fatalf("%s: %+v", tc.name, r.BootHeap)
		}
		capacity := min(largest, (slots*largest+r.BootHeap.Available)/(slots<<10)<<10)
		if capacity != tc.want {
			t.Errorf("%s: %d-byte slots, want %d", tc.name, capacity, tc.want)
		}
		moved := slots * (largest - capacity)
		p.link(free+moved, parts)
		if got := p.report().BootHeap.Available; got != tc.available+moved || got < 0 {
			t.Errorf("%s: %d bytes after sizing", tc.name, got)
		}
		if out, err := p.final(); err != nil {
			t.Errorf("%s: %v\n%s", tc.name, err, out)
		}
	}
}

func TestHeapReport(t *testing.T) {
	p := newHeapPort(t)
	parts := map[string]int{bootHeapPart + "runtime": 100000, bootHeapExtra + "launch_path": 1032, bootHeapExtra + "flashcart": 3152,
		bootHeapExtra + "packed_ir": 632, heapReserved + "scratch": 600,
		"__itcm_start": 0x01ff0000, "__itcm_end": 0x01ff7f00, "__dtcm_data_start": 0x02ff65c0, "__dtcm_data_top": 0x02ff75c0,
		"__dtcm_end": 0x02ff6b00, "__sbss_end": 0x02ff6c00}
	// Records in the resident image have no reader, streamed ones keep a file open.
	p.link(110000, parts)
	resident := p.report().BootHeap
	p.link(110000, parts, "SnesDs_RunRecord")
	r := p.report()
	h := r.BootHeap
	if resident.Need != 104184 || h.Need != 104184+632 || h.Free != 110000 || h.Reserve != 600 || h.Margin != h.Free-h.Need || h.Available != h.Margin-600 ||
		!maps.Equal(h.EmulatorUnused, map[string]int{"launch_path": 1032, "flashcart": 3152}) {
		t.Errorf("resident %+v\nstreamed %+v", resident, h)
	}
	want := []memoryRegion{
		{"main_ram", 0x02000000, portEnd + 110000, 0x200000 + 110000, 0x200000, h.Need, 600, h.Available},
		{"itcm", 0x01ff0000, 0x01ff8000, 32768, 0x7f00, 0, 0, 0x100},
		{"dtcm", 0x02ff65c0, 0x02ff75c0, 4096, 0x640, 0, 0, 0x9c0},
	}
	if !slices.Equal(r.Regions, want) {
		t.Errorf("regions %+v", r.Regions)
	}
	out, err := p.final()
	var linked struct {
		BootHeap *bootHeap      `json:"boot_heap"`
		Regions  []memoryRegion `json:"memory_regions"`
	}
	line, _, _ := strings.Cut(out, "\n")
	if err != nil || json.Unmarshal([]byte(line), &linked) != nil || linked.BootHeap == nil || linked.BootHeap.Available != h.Available || !slices.Equal(linked.Regions, want) {
		t.Errorf("the final check has another account: %v\n%s", err, out)
	}

	// The model's margin is not what a walk finds free.
	walk := func(text string) (string, error) {
		p.write("walk.json", text)
		return p.tool("boot-heap", "--elf", portELF, "--walk", "walk.json")
	}
	out, err = walk(`{"in_use": 100632, "free": 9360, "largest_free": 9000, "when": "after boot"}`)
	for _, text := range []string{"Boot heap (modeled)", "modeled margin         5184  provisional, without cart_ram; not free memory: an emulator boot does not use 4184 of the need",
		"scratch                 600  reserve: no purpose recorded", "available              4584", "Heap walk (measured)  after boot", "largest free           9000"} {
		if err != nil || !strings.Contains(out, text) {
			t.Errorf("report has no %q: %v\n%s", text, err, out)
		}
	}
	for name, text := range map[string]string{
		"another program": `{"in_use": 100632, "free": 9295, "largest_free": 9000}`,
		"too much":        `{"in_use": 100632, "free": 9369, "largest_free": 9000}`,
		"fragment":        `{"in_use": 100632, "free": 9360, "largest_free": 9361}`,
		"nothing":         `{"free": 110000}`,
	} {
		if out, err := walk(text); err == nil {
			t.Errorf("%s: accepted\n%s", name, out)
		}
	}
}

// A reserve is a claim of its own, not part of what boot needs.
func TestHeapReserve(t *testing.T) {
	p := newHeapPort(t)
	parts := map[string]int{bootHeapPart + "runtime": 4096, heapReserved + "scratch": 600}
	p.link(4696, parts)
	if out, err := p.final(); err != nil {
		t.Errorf("exact: %v\n%s", err, out)
	}
	p.link(4695, parts)
	if out, err := p.final(); err == nil || !strings.Contains(out, "the port reserves 600 (scratch). Short by 1 bytes") || strings.Contains(out, "stop at boot") {
		t.Errorf("reserve short: %v\n%s", err, out)
	}
	p.link(4095, parts)
	if out, err := p.final(); err == nil || !strings.Contains(out, "Short by 1 bytes. It would stop at boot. Free 601 bytes") {
		t.Errorf("boot short: %v\n%s", err, out)
	}
}

// The purpose comes from the declaration, through a link that drops unused
// sections, and takes no memory.
func TestHeapReservePurpose(t *testing.T) {
	gcc, err := exec.LookPath("arm-none-eabi-gcc")
	if err != nil {
		t.Skip("arm-none-eabi-gcc not found")
	}
	p := newHeapPort(t)
	p.write("snesrecomp/game.h", "typedef struct RtlGameModule RtlGameModule;\ntypedef struct CpuState CpuState;\n")
	p.write("port.c", "#include \"snesds.h\"\nSNESDS_BOOT_HEAP(runtime, 4096u);\n"+
		"SNESDS_HEAP_RESERVE(replay, SNESDS_HEAP_NITRO_OPEN + SNESDS_HEAP_FILE, \"input replay: read after boot\");\n"+
		"SNESDS_HEAP_RESERVE(work, 6u * 1024, \"working room\");\nint main(void) { return 0; }\n")
	for _, flags := range [][]string{nil, {"-flto"}} {
		args := append([]string{"-mthumb", "-mcpu=arm946e-s+nofp", "-std=gnu23", "-Os", "-Wall", "-Werror", "-ffunction-sections", "-nostdlib",
			"-Wl,--gc-sections,-e,main,--defsym=__end__=0x02200000,--defsym=__snesds_heap_limit=0x02300000",
			"-I" + p.dir, "-I" + p.root + "/include", p.path("port.c"), "-o", p.path("port.elf")}, flags...)
		if b, err := exec.Command(gcc, args...).CombinedOutput(); err != nil {
			t.Fatalf("%v\n%s", err, b)
		}
		port, err := readProgram(p.path("port.elf"), romSources{})
		if err != nil {
			t.Fatal(err)
		}
		if want := map[string]heapReserve{"replay": {616, "input replay: read after boot"}, "work": {6144, "working room"}}; port.heap == nil || !maps.Equal(port.heap.Reserves, want) || port.heap.Reserve != 6760 {
			t.Errorf("%v: %+v", flags, port.heap)
		}
		if b, err := exec.Command("arm-none-eabi-readelf", "-SW", p.path("port.elf")).Output(); err != nil || !strings.Contains(string(b), reserveSection) || strings.Contains(strings.Split(strings.Split(string(b), reserveSection)[1], "\n")[0], " A ") {
			t.Errorf("section takes memory: %v\n%s", err, b)
		}
	}
}
