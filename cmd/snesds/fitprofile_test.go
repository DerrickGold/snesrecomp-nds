package main

import (
	"encoding/binary"
	"encoding/json"
	"fmt"
	"io"
	"maps"
	"math"
	"os"
	"os/exec"
	"path/filepath"
	"reflect"
	"slices"
	"strings"
	"testing"
)

// testFunction is one function section of a synthetic link.
type testFunction struct {
	name, member string
	size         int
	fast         bool
}

// An object of the port is written port/name.o. The others are in the core archive.
func (f testFunction) port() bool { return strings.HasPrefix(f.member, "port/") }

func (f testFunction) key() string {
	if f.port() {
		return f.name + "@port"
	}
	return f.name
}

// testLink lays functions out and writes the files of a link and a profile.
type testLink struct {
	t     *testing.T
	dir   string
	list  []testFunction
	addr  map[string]int
	code  map[int]uint16 // Thumb instructions by address
	jumps [][2]string    // from ARM code, for elfFile
	stubs int            // bytes the linker added to ITCM
	sites [][]int        // pc, opcode, steps, model, ifill, target_fill, rfill
	edges [][]int        // pc, target, target_fill
}

const (
	thumbNop  = 0x46c0
	thumbLoad = 0x4801 // LDR R0, [PC, #4]
	thumbCall = 0xf801
)

func newTestLink(t *testing.T, list ...testFunction) *testLink {
	l := &testLink{t: t, dir: t.TempDir(), list: list, addr: map[string]int{}, code: map[int]uint16{}}
	fast, slow := itcmStart, mainStart
	for _, f := range list {
		at := &slow
		if f.fast {
			at = &fast
		}
		l.addr[f.key()] = *at
		*at += (f.size + 3) &^ 3
	}
	return l
}

// site records an instruction of a function and what the profile charged.
func (l *testLink) site(name string, offset int, op uint16, steps, model, ifill, targetFill, rfill int) {
	pc := l.addr[name] + offset
	l.code[pc] = op
	l.sites = append(l.sites, []int{pc, int(op), steps, model, ifill, targetFill, rfill})
}

func (l *testLink) edge(from string, offset int, to string, into, fill int) {
	l.edges = append(l.edges, []int{l.addr[from] + offset, l.addr[to] + into, fill})
}

func (l *testLink) path(name string) string { return filepath.Join(l.dir, name) }

func (l *testLink) write(name, text string) string {
	l.t.Helper()
	path := l.path(name)
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		l.t.Fatal(err)
	}
	if err := os.WriteFile(path, []byte(text), 0o644); err != nil {
		l.t.Fatal(err)
	}
	return path
}

func (l *testLink) mapText() string {
	var b [2]strings.Builder
	end := [2]int{mainStart, itcmStart}
	for _, f := range l.list {
		i, section, file := 0, ".text.", "build/core/libcore.a("+f.member+")"
		if f.port() {
			file = "build/game/" + f.member
		}
		if f.fast {
			i, section, file = 1, ".itcm.", "build/game/itcm/"+f.member
		}
		// The linker wraps long names.
		fmt.Fprintf(&b[i], " %s%s\n                0x%08x       0x%x %s\n", section, f.name, l.addr[f.key()], f.size, file)
		end[i] = l.addr[f.key()] + (f.size+3)&^3
	}
	if l.stubs > 0 {
		fmt.Fprintf(&b[1], " .itcm.last.__stub\n                0x%08x       0x%x linker stubs\n", end[1], l.stubs)
		end[1] += l.stubs
	}
	return fmt.Sprintf(`ewram            0x02000000         0x002fe000

Linker script and memory map

.text           0x%08x     0x%x
%s                0x%08x                        __end__ = ABSOLUTE (.)

.itcm           0x%08x     0x%x load address 0x02100000
%s                0x%08x                        __itcm_size = (__itcm_end - __itcm_start)
`, mainStart, end[0]-mainStart, b[0].String(), end[0]+0x1000, itcmStart, end[1]-itcmStart, b[1].String(), end[1]-itcmStart)
}

func (l *testLink) mapFile() string { return l.write("game.map", l.mapText()) }

func (l *testLink) profile(dir string, start, end int) string {
	l.write(dir+"/profile.csv", fmt.Sprintf("start,end,entries\n%d,%d,%d\n", start, end, end-start))
	jumps, missed := map[int]int{}, map[int]int{}
	var sites, edges strings.Builder
	edges.WriteString("phase,pc,thumb,target,target_thumb,count,refill_base,target_miss,target_fill\n")
	for _, e := range l.edges {
		jumps[e[0]]++
		missed[e[0]] += min(e[2], 1)
		fmt.Fprintf(&edges, "frame,%d,1,%d,1,1,2,%d,%d\n", e[0], e[1], min(e[2], 1), e[2])
	}
	sites.WriteString("phase,pc,thumb,opcode,steps,jumps,legacy,model,ifill,rfill,target_fill,fetch_adjust,read_adjust,store_adjust,thumb_half,dtcm,floor,writeback,maintenance,external," +
		"skipped,switches,reads,stores,fetches,imiss,rmiss,wmiss,refill_base,target_miss,store_bus\n")
	for _, s := range l.sites {
		imiss := missed[s[0]] + min(s[4]-s[5], 1)
		fmt.Fprintf(&sites, "frame,%d,1,%d,%d,%d,%d,%d,%d,%d,%d,-1,0,1,0,0,0,0,0,0,", s[0], s[1], s[2], jumps[s[0]], s[3]-s[4]-s[6], s[3], s[4], s[6], s[5])
		fmt.Fprintf(&sites, "0,0,%d,%d,%d,%d,%d,0,%d,%d,0\n", s[2], s[2], s[2]+imiss, imiss, min(s[6], 1), 2*jumps[s[0]], missed[s[0]])
	}
	l.write(dir+"/sites.csv", sites.String())
	l.write(dir+"/edges.csv", edges.String())
	return l.path(dir)
}

// elfFile writes a linked ELF with this code. Every call is a relocation
// from the caller's first halfword to the callee.
func (l *testLink) elfFile(calls ...[2]string) string {
	text, names := []byte{0}, []byte("\x00.text\x00.itcm\x00.rel.text\x00.symtab\x00.strtab\x00.shstrtab\x00")
	body := [2][]byte{}
	symbols := make([]byte, 16)
	index := map[string]int{}
	put := func(b []byte, v ...uint32) []byte {
		for _, x := range v {
			b = binary.LittleEndian.AppendUint32(b, x)
		}
		return b
	}
	for _, f := range l.list {
		i := 0
		if f.fast {
			i = 1
		}
		for at := 0; at < (f.size+3)&^3; at += 2 {
			op, ok := l.code[l.addr[f.key()]+at]
			if !ok {
				op = thumbNop
			}
			body[i] = binary.LittleEndian.AppendUint16(body[i], op)
		}
		index[f.key()] = len(symbols) / 16
		symbols = put(symbols, uint32(len(text)), uint32(l.addr[f.key()]|1), uint32(f.size), uint32(2|(i+1)<<16))
		text = append(append(text, f.name...), 0)
	}
	body[1] = append(body[1], make([]byte, l.stubs)...)
	var rel []byte
	for _, c := range calls {
		rel = put(rel, uint32(l.addr[c[0]]), uint32(index[c[1]]<<8|10))
	}
	for _, c := range l.jumps {
		rel = put(rel, uint32(l.addr[c[0]]), uint32(index[c[1]]<<8|29))
	}
	type section struct {
		name                          string
		kind, flags, addr, link, info uint32
		size                          uint32
		data                          []byte
	}
	sections := []section{{},
		{name: ".text", kind: 1, flags: 6, addr: mainStart, data: body[0]},
		{name: ".itcm", kind: 1, flags: 6, addr: itcmStart, data: body[1]},
		{name: ".rel.text", kind: 9, link: 4, info: 1, size: 8, data: rel},
		{name: ".symtab", kind: 2, link: 5, info: 1, size: 16, data: symbols},
		{name: ".strtab", kind: 3, data: text},
		{name: ".shstrtab", kind: 3, data: names}}
	out := append([]byte("\x7fELF\x01\x01\x01"), make([]byte, 9)...)
	out = put(out, 2|40<<16, 1, mainStart, 0, 0, 0x05000000, 52, 40<<16, uint32(len(sections))|6<<16)
	var table []byte
	for _, s := range sections {
		table = put(table, uint32(max(0, strings.Index(string(names), "\x00"+s.name+"\x00")+1)), s.kind, s.flags, s.addr,
			uint32(len(out)), uint32(len(s.data)), s.link, s.info, 4, s.size)
		if s.name == "" {
			table = make([]byte, 40)
		}
		out = append(out, s.data...)
	}
	binary.LittleEndian.PutUint32(out[32:], uint32(len(out)))
	return l.write("game.elf", string(append(out, table...)))
}

// tools puts an nm in the path that knows the functions of the core archive,
// and returns the archive.
func (l *testLink) tools() string {
	sh, err := exec.LookPath("sh")
	if err != nil {
		l.t.Skip("needs a POSIX shell")
	}
	var plain, archive strings.Builder
	for _, f := range l.list {
		fmt.Fprintf(&plain, "%08x %08x T %s\n", l.addr[f.key()], f.size, f.name)
		if f.port() {
			continue
		}
		fmt.Fprintf(&archive, "libcore.a:%s:00000000 %08x T %s\n", f.member, f.size, f.name)
		l.write("core/"+f.member, "")
	}
	bin := l.path("bin")
	l.write("bin/plain", plain.String())
	l.write("bin/archive", archive.String())
	nm := l.write("bin/arm-none-eabi-nm", "#!"+sh+"\ncase \"$1\" in -A) cat '"+bin+"/archive' ;; *) cat '"+bin+"/plain' ;; esac\n")
	if err := os.Chmod(nm, 0o755); err != nil {
		l.t.Fatal(err)
	}
	l.t.Setenv("PATH", bin+string(os.PathListSeparator)+os.Getenv("PATH"))
	return l.write("core/libcore.a", "")
}

// captured runs a command and returns what it printed.
func captured(t *testing.T, run func() error) (string, error) {
	t.Helper()
	r, w, err := os.Pipe()
	if err != nil {
		t.Fatal(err)
	}
	old := os.Stdout
	os.Stdout = w
	done := make(chan string)
	go func() { b, _ := io.ReadAll(r); done <- string(b) }()
	err = run()
	os.Stdout = old
	w.Close()
	return <-done, err
}

func near(a, b float64) bool { return math.Abs(a-b) < 1e-9 }

func TestProfileModel(t *testing.T) {
	l := newTestLink(t, testFunction{"caller", "a.o", 64, false}, testFunction{"callee", "a.o", 100, false},
		testFunction{"other", "b.o", 40, false}, testFunction{"resident", "b.o", 40, true})
	// 70 of the caller's 100 fill cycles belong to the function it called.
	l.site("caller", 2, thumbCall, 10, 500, 100, 70, 9)
	l.site("callee", 8, thumbNop, 10, 10, 0, 0, 0)
	l.site("callee", 0, thumbNop, 10, 90, 40, 0, 5) // a data fill that is no literal
	l.site("callee", 2, thumbLoad, 10, 90, 0, 0, 25)
	l.site("other", 0, thumbNop, 1, 7, 0, 0, 0)
	l.site("resident", 0, thumbNop, 10, 20, 0, 0, 0)
	l.edge("caller", 2, "callee", 0, 50)
	l.edge("caller", 2, "callee", 8, 20) // a branch into the middle counts as well
	l.edge("caller", 2, "other", 0, 0)
	image := l.mapFile() + "=" + l.profile("run", 100, 110)
	// One call in three lands inside a function: not a profile of this map.
	if _, err := readTraining(image, false); err == nil || !strings.Contains(err.Error(), "1 of 3 direct calls") {
		t.Fatalf("stray calls: %v", err)
	}
	for i := range 19 {
		l.edge("caller", 4+2*i, "callee", 0, 0)
		l.site("caller", 4+2*i, thumbCall, 1, 0, 0, 0, 0)
	}
	l.profile("run", 100, 110)
	got, err := readTraining(image, false)
	if err != nil {
		t.Fatal(err)
	}
	for key, want := range map[string]float64{
		"caller@a.o": (100 - 70) / 10.0, "callee@a.o": (40 + 70 + 25) / 10.0, "other@b.o": 0, "resident@b.o": 0} {
		if !near(got.saving[key], want) {
			t.Errorf("%s saves %v per frame, want %v", key, got.saving[key], want)
		}
	}
	if r := got.info.Profiles[0]; !near(r.Cycles, 71.7) || !near(r.Attributed, 100) || r.Calls != 22 || r.Stray != 1 {
		t.Errorf("route %+v", r)
	}
	// Two routes count the same, whatever their length.
	l.profile("long", 0, 100)
	two, err := readTraining(image+","+l.path("long"), false)
	if err != nil || !near(two.saving["callee@a.o"], (13.5+1.35)/2) {
		t.Errorf("mean %v, %v", two.saving["callee@a.o"], err)
	}
}

func TestInstructionForms(t *testing.T) {
	for _, tc := range []struct {
		thumb         bool
		op            int
		literal, call bool
	}{
		{true, 0x4801, true, false}, {true, 0x6801, false, false},
		{true, 0xf801, false, true}, {true, 0xe800, false, true}, {true, 0xf001, false, false}, {true, 0xe001, false, false},
		{false, 0xe59f0004, true, false}, {false, 0xe51f0004, true, false}, {false, 0xe5910004, false, false},
		{false, 0xe5df0004, false, false}, {false, 0xe58f0004, false, false},
		{false, 0xeb000001, false, true}, {false, 0x1b000001, false, true}, {false, 0xfa000001, false, true},
		{false, 0xfb000001, false, true}, {false, 0xea000001, false, false},
	} {
		if l, c := literalLoad(tc.thumb, tc.op), directCall(tc.thumb, tc.op); l != tc.literal || c != tc.call {
			t.Errorf("%v %#x: literal %v, call %v", tc.thumb, tc.op, l, c)
		}
	}
}

// ranLink is a link where main calls each function in fills once, which then
// has these fill cycles of its own. The others never run.
func ranLink(t *testing.T, fills map[string]int, list ...testFunction) *testLink {
	l := newTestLink(t, append([]testFunction{{"main", "main.o", 64, false}}, list...)...)
	for i, f := range list {
		if n, ok := fills[f.name]; ok {
			l.site("main", 2+2*i, thumbCall, 1, 2, 0, 0, 0)
			l.edge("main", 2+2*i, f.name, 0, 0)
			l.site(f.name, 0, thumbNop, 1, n+1, n, 0, 0)
		}
	}
	return l
}

func (l *testLink) train(frames int) string { return l.mapFile() + "=" + l.profile("run", 0, frames) }

func TestTrainingImages(t *testing.T) {
	first := ranLink(t, map[string]int{"same": 1000, "low": 1000, "warm": 0, "grown": 500},
		testFunction{"same", "a.o", 100, false}, testFunction{"low", "a.o", 100, false},
		testFunction{"warm", "a.o", 100, true}, testFunction{"only", "a.o", 100, true}, testFunction{"grown", "a.o", 100, false})
	// Everything costs twice as much here, except that low costs the same.
	second := ranLink(t, map[string]int{"same": 3000, "low": 1000, "warm": 800, "grown": 0},
		testFunction{"same", "a.o", 100, false}, testFunction{"low", "a.o", 100, false},
		testFunction{"warm", "a.o", 100, false}, testFunction{"only", "a.o", 100, true}, testFunction{"grown", "a.o", 104, false})
	trained, err := readTrainings([]string{first.train(10), second.train(10)}, false)
	if err != nil {
		t.Fatal(err)
	}
	if trained[0].info.Scale != 1 || !near(trained[1].info.Scale, 0.5) {
		t.Fatalf("scales %v and %v", trained[0].info.Scale, trained[1].info.Scale)
	}
	for _, tc := range []struct {
		key    string
		size   int
		saving float64
		basis  string
		ran    bool
	}{
		{"same@a.o", 100, 100, basisMeasured, true}, // the smaller of 100 and 150
		{"low@a.o", 100, 50, basisMeasured, true},   // the smaller of 100 and 50
		{"warm@a.o", 100, 40, basisMeasured, true},  // the image that has it in main RAM
		{"only@a.o", 100, 0, basisIdle, false},
		{"grown@a.o", 100, 50, basisMeasured, true}, // the other image has another size
		{"grown@a.o", 96, 0, basisChanged, true},
		{"renamed@a.o", 100, 0, basisAbsent, false},
		{"same@b.o", 100, 0, basisAbsent, false}, // another function of that name
	} {
		saving, basis := trained.estimate(tc.key, tc.size)
		if !near(saving, tc.saving) || basis != tc.basis || trained.ran(tc.key) != tc.ran {
			t.Errorf("%s with %d bytes: %v, %s, ran %v", tc.key, tc.size, saving, basis, trained.ran(tc.key))
		}
	}
	if _, err := readTrainings([]string{first.train(10), first.train(10)}, false); err == nil || !strings.Contains(err.Error(), "same map") {
		t.Errorf("one map twice: %v", err)
	}
}

func TestProfileIdentity(t *testing.T) {
	list := []testFunction{{"a", "a.o", 100, false}, {"b", "a.o", 60, false}, {"c", "a.o", 40, true}, {"d", "a.o", 80, false}}
	l := ranLink(t, map[string]int{"a": 10, "b": 10, "c": 0, "d": 10}, list...)
	elf, dir := l.elfFile(), l.profile("run", 0, 10)
	image := l.mapFile() + "," + elf
	got, err := readTraining(image+"="+dir, false)
	if err != nil {
		t.Fatal(err)
	}
	if r := got.info.Profiles[0]; r.Opcodes != 8 || r.Calls != 4 || r.Stray != 0 || len(got.info.ELFHash) != 64 || len(got.info.MapHash) != 64 {
		t.Errorf("evidence %+v %+v", got.info, r)
	}
	fails := func(name, value, want string) {
		t.Helper()
		if _, err := readTraining(value, false); err == nil || !strings.Contains(err.Error(), want) {
			t.Errorf("%s: got %v, want %q", name, err, want)
		}
	}
	// The same functions after one of them grew.
	list[0].size = 112
	moved := ranLink(t, nil, list...)
	fails("another map", moved.mapFile()+"="+dir, "not measured on this map")
	fails("map and ELF differ", moved.mapFile()+","+elf+"="+dir, "does not belong")
	// The same addresses with other code.
	list[0].size = 100
	edited := ranLink(t, map[string]int{"a": 10, "b": 10, "c": 0, "d": 10}, list...)
	edited.code[edited.addr["b"]] = thumbLoad
	fails("another ELF", edited.mapFile()+","+edited.elfFile()+"="+dir, "1 of 8 executed instructions differ")

	l.write("run/elf.sha256", got.info.ELFHash+"  game.elf\n")
	if again, err := readTraining(image+"="+dir, false); err != nil || again.info.Profiles[0].RecordedELF != got.info.ELFHash {
		t.Errorf("recorded hash: %v", err)
	}
	l.write("run/elf.sha256", strings.Repeat("0", 64)+"  game.elf\n")
	fails("another recorded hash", image+"="+dir, "recorded with another ELF")
	l.write("run/elf.sha256", "game.elf\n")
	fails("malformed hash", image+"="+dir, "expected one SHA-256")
	os.Remove(l.path("run/elf.sha256"))

	fails("no profile", image, "expected --train")
	fails("no folder", image+"=", "expected --train")
	fails("folder twice", image+"="+dir+","+dir+"/", "given twice")
	calls := l.edges
	l.edges = nil
	l.profile("run", 0, 10)
	fails("no calls", image+"="+dir, "cannot be tied")
	l.edges = calls
	l.profile("run", 0, 10)
	l.write("run/profile.csv", "start,end,entries\n10,10,0\n")
	fails("no frames", image+"="+dir, "one window")
	l.write("run/profile.csv", "start,end,entries\n0,10,10\n")
	sites := contents(t, l.path("run/sites.csv"))
	l.write("run/sites.csv", strings.Replace(sites, "steps", "stops", 1))
	fails("no columns", image+"="+dir, "no column steps")
	l.write("run/sites.csv", strings.Replace(sites, "phase", "face", 1))
	fails("no phase", image+"="+dir, "no column phase")
	l.write("run/sites.csv", sites+"frame,1\n")
	fails("short row", image+"="+dir, "2 fields")
}

func chosenNames(list []choice) (out []string) {
	for _, c := range list {
		out = append(out, c.Function)
	}
	slices.Sort(out)
	return
}

func TestChooseITCM(t *testing.T) {
	fills := map[string]int{"dense": 3000, "large": 4000, "small": 100, "cold": 0, "hot_in": 0, "cold_in": 0, "pinned": 0}
	place := func(fast bool) *testLink {
		return ranLink(t, fills, testFunction{"dense", "a.o", 200, false}, testFunction{"large", "a.o", 800, false},
			testFunction{"small", "a.o", 100, false}, testFunction{"cold", "a.o", 100, false}, testFunction{"hot_in", "a.o", 200, fast},
			testFunction{"cold_in", "a.o", 400, fast}, testFunction{"pinned", "a.o", 100, fast}, testFunction{"unseen", "a.o", 100, true},
			testFunction{"warm", "a.o", 100, true})
	}
	first := place(true)
	first.site("warm", 0, thumbNop, 5, 5, 0, 0, 0)
	fills["hot_in"] = 5000
	second := place(false)
	trained, err := readTrainings([]string{first.train(10), second.train(10)}, false)
	if err != nil {
		t.Fatal(err)
	}
	base := func() []candidate {
		return []candidate{
			{unit: "dense@a.o", function: "dense", member: "a.o", size: 200, raw: 200, enters: true},
			{unit: "large@a.o", function: "large", member: "a.o", size: 800, raw: 800, enters: true},
			{unit: "small@a.o", function: "small", member: "a.o", size: 100, raw: 100, enters: true},
			{unit: "cold@a.o", function: "cold", member: "a.o", size: 100, raw: 100, enters: true},
			{unit: "hot_in@a.o", function: "hot_in", member: "a.o", size: 200, raw: 200, fast: true, leaves: true, enters: true},
			{unit: "cold_in@a.o", function: "cold_in", member: "a.o", size: 400, raw: 400, fast: true, leaves: true, enters: true},
		}
	}
	for _, tc := range []struct {
		name            string
		room            int
		change          func([]candidate) []candidate
		chosen, evicted string
	}{
		// By saving for each byte: hot_in 25, dense 15, large 5, small 1.
		{"most dense first", 400, nil, "dense hot_in", "cold_in"},
		{"smaller ones fill gaps", 1100, nil, "cold_in dense hot_in small", ""},
		{"budget", 1200, nil, "dense hot_in large", "cold_in"},
		{"one byte less", 1199, nil, "cold_in dense hot_in small", ""},
		{"nothing leaves for nothing", 1700, nil, "cold_in dense hot_in large small", ""},
		{"required", 700, func(l []candidate) []candidate { l[5].required = true; return l }, "cold_in hot_in small", ""},
		{"not marked", 700, func(l []candidate) []candidate { l[5].leaves = false; return l }, "cold_in hot_in small", ""},
		{"header cannot move it", 1300, func(l []candidate) []candidate { l[0].enters = false; return l }, "hot_in large small", "cold_in"},
		{"ran only in ITCM", 400, func(l []candidate) []candidate {
			return append(l, candidate{unit: "warm@a.o", function: "warm", member: "a.o", size: 100, raw: 100, fast: true, leaves: true})
		}, "hot_in small warm", "cold_in"},
		{"never ran and no sample", 400, func(l []candidate) []candidate {
			return append(l, candidate{unit: "unseen@a.o", function: "unseen", member: "a.o", size: 100, raw: 100, fast: true, leaves: true, use: 9})
		}, "dense hot_in", "cold_in unseen"},
		{"bodies without a sample come last", 1400, func(l []candidate) []candidate {
			return append(l, candidate{unit: "new@b.o", function: "new", member: "b.o", size: 60, raw: 60, enters: true, body: true, use: 1},
				candidate{unit: "newer@b.o", function: "newer", member: "b.o", size: 60, raw: 60, enters: true, body: true, use: 1e9},
				candidate{unit: "unknown@b.o", function: "unknown", member: "b.o", size: 4, raw: 4, enters: true, use: 1e9})
		}, "dense hot_in large newer small", "cold_in"},
	} {
		list := base()
		if tc.change != nil {
			list = tc.change(list)
		}
		plan, err := trained.choose(list, 1000, 1000+itcmMargin+tc.room, nil)
		if err != nil {
			t.Errorf("%s: %v", tc.name, err)
			continue
		}
		in, out := strings.Join(chosenNames(plan.Chosen), " "), strings.Join(chosenNames(plan.Evicted), " ")
		used := 0
		for _, c := range plan.Chosen {
			used += c.Bytes
		}
		if in != tc.chosen || out != tc.evicted || plan.Used != used || used > tc.room {
			t.Errorf("%s: chose %q and evicted %q with %d bytes (%d reported)", tc.name, in, out, used, plan.Used)
		}
		// The order of the candidates does not matter.
		slices.Reverse(list)
		again, err := trained.choose(list, 1000, 1000+itcmMargin+tc.room, nil)
		if err != nil || !reflect.DeepEqual(plan, again) {
			t.Errorf("%s: another plan for another order, %v", tc.name, err)
		}
	}
	list := base()
	list[4].required, list[5].leaves = true, false
	if _, err := trained.choose(list, 1000, 1000+itcmMargin+599, nil); err == nil || !strings.Contains(err.Error(), "need 600 bytes") {
		t.Errorf("required functions over the limit: %v", err)
	}
	plan, err := trained.choose(base(), 1000, 1000+itcmMargin+1200, nil)
	if err != nil {
		t.Fatal(err)
	}
	// Against the first image: dense and large enter, cold_in leaves for free.
	if p := plan.Predicted; !near(p.Saving, 700) || p.Unpriced != 0 || p.Reference != first.path("game.map") {
		t.Errorf("predicted %+v", p)
	}
	if c := plan.Chosen[0]; c.Function != "hot_in" || *c.Saving != 500 || *c.PerByte != 2.5 || c.Basis != basisMeasured || !c.Seed {
		t.Errorf("first choice %+v", c)
	}
	if want := (profileCounts{Movable: 6, Measured: 6}); plan.Counts != want {
		t.Errorf("counts %+v", plan.Counts)
	}
}

func TestCandidateMarks(t *testing.T) {
	l := newTestLink(t, testFunction{"listed", "a.o", 40, true}, testFunction{"speed", "a.o", 40, true}, testFunction{"pinned", "a.o", 42, true},
		testFunction{"helper", "a.o", 40, true}, testFunction{"offered", "a.o", 40, false}, testFunction{"offered.part.0", "a.o", 40, false},
		testFunction{"plain", "a.o", 40, false}, testFunction{"body", "b.o", 40, false}, testFunction{"foreign", "port.o", 40, true})
	marks, err := readEntries([]string{l.write("list.txt", "listed\n~speed # comment\n!?pinned@a.o\n~pinned\n~+offered\n~foreign@a.o\n")})
	if err != nil {
		t.Fatal(err)
	}
	body := routed{Function: "x", Fast: "body", Inside: 2}
	body.Runs.MainLoop = 3
	helpers := []helper{{"helper", 40, 7}}
	flags := func(list []candidate) map[string]string {
		out := map[string]string{}
		for _, c := range list {
			s := ""
			for _, f := range []struct {
				on   bool
				name string
			}{{c.fast, "f"}, {c.required, "r"}, {c.leaves, "l"}, {c.enters, "e"}, {c.body, "b"}} {
				if f.on {
					s += f.name
				}
			}
			out[c.unit] = fmt.Sprintf("%s %d %v", s, c.size, c.use)
		}
		return out
	}
	m, err := readCodeMap(l.mapText(), false)
	if err != nil {
		t.Fatal(err)
	}
	movable := set{}
	for _, f := range l.list[:8] {
		movable[f.name+"@"+f.member] = true
	}
	want := map[string]string{"listed@a.o": "fe 40 0", "speed@a.o": "fle 40 0", "pinned@a.o": "frle 44 0", "helper@a.o": "fle 40 7",
		"offered@a.o": "le 40 0", "offered.part.0@a.o": "e 40 0", "plain@a.o": "e 40 0", "body@b.o": "leb 40 6"}
	if got := flags(candidates(m, movable, marks, []routed{body}, helpers)); !maps.Equal(got, want) {
		t.Errorf("lists: %v", got)
	}
	// A header moves what it has a macro for, with every copy of it.
	if m, err = readCodeMap(l.mapText(), true); err != nil {
		t.Fatal(err)
	}
	want = map[string]string{"speed": "fl 40 0", "pinned": "frl 44 0", "helper": "fl 40 7", "offered": "le 80 0", "body": "leb 40 6", "foreign": "fl 40 0"}
	if got := flags(candidates(m, nil, marks, []routed{body}, helpers)); !maps.Equal(got, want) {
		t.Errorf("attributes: %v", got)
	}
	if _, err := readEntries([]string{l.write("bad.txt", "!~both\n")}); err == nil {
		t.Error("accepted an entry that is required and speed only")
	}
}

// fitExample is a small program with two helpers, a platform function and
// three promoted bodies.
func fitExample(t *testing.T) (*testLink, []string) {
	t.Helper()
	l := newTestLink(t, testFunction{"fast_a", "p.o", 400, false}, testFunction{"fast_b", "p.o", 300, false}, testFunction{"fast_c", "p.o", 200, false},
		testFunction{"hot", "r.o", 120, false}, testFunction{"a_ordinary", "g.o", 80, false}, testFunction{"open_call", "r.o", 200, true},
		testFunction{"old_call", "r.o", 600, true}, testFunction{"scan", "s.o", 300, true})
	report := l.write("program.json", `{"version": 1, "routines": [
 {"function": "a", "fast": "fast_a", "fallback": "a_ordinary", "fast_instructions": 20, "inside": 1, "runs": {"main_loop": 5}},
 {"function": "b", "fast": "fast_b", "fallback": "", "fast_instructions": 15, "inside": 1, "runs": {"main_loop": 9}},
 {"function": "c", "fast": "fast_c", "fallback": "", "fast_instructions": 10, "inside": 1, "runs": {"interrupt": 2}}]}`)
	list := l.write("list.txt", "# platform\nscan@s.o\n\nopen_call\n?old_call # rarely\n?absent\n")
	l.tools()
	elf := l.elfFile([2]string{"fast_a", "open_call"}, [2]string{"fast_b", "open_call"}, [2]string{"a_ordinary", "old_call"})
	return l, []string{"--report", report, "--lib", elf, "--map", l.mapFile(), "--elf", elf, "--output", l.path("pages.json"), "--itcm-lists", list}
}

// What the tool wrote for these inputs before it could read profiles.
func TestFitWithoutProfile(t *testing.T) {
	l, args := fitExample(t)
	const common = `{
 "pages": 1,
 "paged_bodies": 1,
 "fallbacks_added": 1,
 "bytes_added_to_pages": 80,
 "free_heap": 3132420,
 "fast_body_bytes": 900,
 "fast_instructions": 45,
 "promote_budget": null,
 "fast_memory": {
  "bytes": %d,
  "capacity": %d,
  "leave": %s,
  "stay": [
   {
    "name": "open_call",
    "bytes": 200,
    "use": 14
   }%s
  ],
  "enter": [
   {
    "name": "%s",
    "bytes": %d,
    "use": %d
   }
  ]
 }
}
`
	const old = "{\n    \"name\": \"old_call\",\n    \"bytes\": 600,\n    \"use\": 0.1\n   }"
	const seed = "# platform\nscan@s.o\n\nopen_call\n"
	for _, tc := range []struct{ itcm, json, list string }{
		{"1200", fmt.Sprintf(common, 800, 1200, "[\n   "+old+"\n  ]", "", "fast_b", 300, 9), seed + "?absent\n?fast_b\n"},
		{"1700", fmt.Sprintf(common, 1400, 1700, "null", ",\n   "+old, "fast_b", 300, 9), seed + "?old_call # rarely\n?absent\n?fast_b\n"},
	} {
		run := append(slices.Clone(args), "--itcm", tc.itcm, "--itcm-output", l.path("itcm.txt"))
		got, err := captured(t, func() error { return fit(run) })
		if err != nil {
			t.Fatal(err)
		}
		if list := contents(t, l.path("itcm.txt")); got != tc.json || list != tc.list {
			t.Errorf("%s bytes: got %s\n%s", tc.itcm, got, list)
		}
		if pages := contents(t, l.path("pages.json")); pages != "[[\"a_ordinary\"]]\n" {
			t.Errorf("pages %q", pages)
		}
	}
}

func TestRequiredWithoutProfile(t *testing.T) {
	l, args := fitExample(t)
	l.write("list.txt", "scan@s.o\nopen_call\n!old_call\n")
	run := append(args, "--itcm", "1200", "--itcm-output", l.path("itcm.txt"))
	if _, err := captured(t, func() error { return fit(run) }); err != nil {
		t.Fatal(err)
	}
	if list := contents(t, l.path("itcm.txt")); !strings.Contains(list, "!old_call\n") || strings.Contains(list, "open_call") {
		t.Errorf("list %q", list)
	}
}

func TestFitWithProfile(t *testing.T) {
	l, args := fitExample(t)
	core := l.path("core/libcore.a")
	// The training image has every function that can move in main RAM.
	list := slices.Clone(l.list)
	for i := range list[:7] {
		list[i].fast = false
	}
	trained := ranLink(t, map[string]int{"fast_a": 0, "fast_b": 30, "fast_c": 4000, "hot": 9000, "open_call": 6000, "scan": 0}, list...)
	elf := trained.elfFile()
	train := trained.mapFile() + "," + elf + "=" + trained.profile("run", 0, 10)
	l.write("marks.txt", "~old_call\n")
	args = append(args, "--itcm", "1200", "--train", train, "--itcm-lib", core, "--itcm-marks", l.path("marks.txt"))
	lists := append(slices.Clone(args), "--itcm-output", l.path("itcm.txt"), "--packed-plan", l.path("count"))
	got, err := captured(t, func() error { return fit(lists) })
	if err != nil {
		t.Fatal(err)
	}
	const want = "?~hot@r.o  # 120 900.0\n?~open_call@r.o  # 200 600.0\n?~fast_c@p.o  # 200 400.0\n"
	itcm := contents(t, l.path("itcm.txt"))
	if entries := itcm[strings.Index(itcm, "\n?")+1:]; !strings.HasPrefix(entries, want) || strings.Count(entries, "\n") != 4 ||
		!strings.Contains(entries, "?scan@s.o  # 300 "+basisITCM+", "+keptUnmarked+"\n") {
		t.Errorf("list %s", itcm)
	}
	if contents(t, l.path("count")) != "" {
		t.Error("asked for a packed split")
	}
	var plan fitPlan
	if err := json.Unmarshal([]byte(got), &plan); err != nil {
		t.Fatal(err)
	}
	p := plan.Profile
	if p == nil || p.Unit != profileCycles || p.Placement != "list" || p.Fixed != 0 || p.Used != 820 || len(p.Training) != 1 ||
		p.Training[0].Profiles[0].Opcodes == 0 || plan.Fast.Bytes != 820 || len(plan.Fast.Leave) != 1 || len(plan.Fast.Enter) != 2 {
		t.Fatalf("plan %s", got)
	}
	if e := p.Evicted; len(e) != 1 || e[0].Function != "old_call" || e[0].Saving != nil || e[0].Basis != basisIdle || e[0].Executed {
		t.Errorf("evicted %+v", e)
	}
	if want := (profileCounts{Movable: 8, Measured: 5, NotExecuted: 2, OnlyITCM: 1}); p.Counts != want {
		t.Errorf("counts %+v", p.Counts)
	}
	again, err := captured(t, func() error { return fit(lists) })
	if err != nil || again != got || contents(t, l.path("itcm.txt")) != itcm {
		t.Errorf("not deterministic: %v", err)
	}

	// The final link as planned, and one that lost a function.
	l.write("fit.json", got)
	final := slices.Clone(l.list)
	for i := range final {
		final[i].fast = slices.Contains([]string{"hot", "open_call", "fast_c", "scan"}, final[i].name)
	}
	for _, missing := range []bool{false, true} {
		if missing {
			final[2].fast, final[6].fast, final[6].size = false, true, 500
		}
		link := newTestLink(t, final...)
		text, err := captured(t, func() error { return fit([]string{"--final-map", link.mapFile(), "--itcm-plan", l.path("fit.json")}) })
		var m linkedMemory
		if err = joinJSON(err, text, &m); err != nil {
			t.Fatal(err)
		}
		if m.Profile == nil || !reflect.DeepEqual(m.Profile.profilePlan.Predicted, p.Predicted) ||
			m.Profile.Over != m.ITCM-820 ||
			(len(m.Profile.Missing) == 1 && m.Profile.Missing[0] == "fast_c" && len(m.Profile.Stayed) == 1) != missing || len(m.Profile.Missing) > 1 {
			t.Errorf("final report %s", text)
		}
	}

	final[6].size = 600 // 1,220 bytes with it, of 1,200
	if err := fit([]string{"--final-map", newTestLink(t, final...).mapFile(), "--itcm-plan", l.path("fit.json")}); err == nil || !strings.Contains(err.Error(), "over the limit of 1200") {
		t.Errorf("final link over the limit: %v", err)
	}

	// A header can move the bodies and what is marked.
	args = slices.DeleteFunc(args, func(s string) bool { return s == "--itcm-lib" || s == core })
	header := append(args, "--cold-header", l.path("fit.h"))
	if _, err := captured(t, func() error { return fit(header) }); err != nil {
		t.Fatal(err)
	}
	h := contents(t, l.path("fit.h"))
	if !strings.Contains(h, "#define SNESDS_COLD_old_call ~,\n") || !strings.Contains(h, "#define SNESDS_WARM_fast_c ~,") || strings.Contains(h, "hot") || strings.Contains(h, "open_call") {
		t.Errorf("header %s", h)
	}

	for name, extra := range map[string][]string{
		"no archive":  {"--train", train, "--itcm-output", "x"},
		"no output":   {"--train", train, "--itcm-lib", core},
		"both":        {"--train", train, "--itcm-lib", core, "--itcm-output", "x", "--cold-header", "y"},
		"no training": {"--itcm-lib", core, "--itcm-output", "x"},
		"split check": {"--train", train, "--itcm-lib", core, "--itcm-output", "x", "--packed-plan", "p", "--packed-check", "3"},
		"no final":    {"--itcm-plan", "x"},
	} {
		if err := fit(append(slices.Clone(args[:14]), extra...)); err == nil {
			t.Errorf("%s: accepted", name)
		}
	}
}

func joinJSON(err error, text string, v any) error {
	if err != nil {
		return err
	}
	return json.Unmarshal([]byte(text), v)
}

func TestSharedListsAreClassified(t *testing.T) {
	root := "../../"
	speed, err := readEntries([]string{root + "itcm_speed.txt"})
	if err != nil {
		t.Fatal(err)
	}
	known := set{}
	for _, e := range speed {
		if known[e.Key] || !e.Speed || e.Optional || e.Required {
			t.Errorf("%s: expected one plain ~ entry", e.Key)
		}
		known[e.Key] = true
	}
	for _, name := range []string{"runtime", "compact", "promoted", "superfx"} {
		list, err := readEntries([]string{root + "itcm_" + name + ".txt"})
		if err != nil {
			t.Fatal(err)
		}
		for _, e := range list {
			if e.Required || e.Speed {
				t.Errorf("itcm_%s.txt: marks belong in itcm_speed.txt, %s", name, e.Key)
			}
			if !known[e.Key] {
				t.Errorf("itcm_%s.txt: classify %s in itcm_speed.txt, or mark it required there and here", name, e.Key)
			}
		}
	}
}

func TestTrainingPlan(t *testing.T) {
	var list []candidate
	add := func(name string, size int, fast bool) {
		list = append(list, candidate{unit: name + "@a.o", function: name, member: "a.o", size: size, raw: size, fast: fast, leaves: true, enters: true})
	}
	for i, size := range []int{900, 700, 600, 500, 300} {
		add(fmt.Sprintf("in%d", i), size, true)
	}
	for i, size := range []int{1000, 1000, 600, 400, 400, 300, 200, 100, 8000} {
		add(fmt.Sprintf("out%d", i), size, false)
	}
	list = append(list, candidate{unit: "must@a.o", function: "must", member: "a.o", size: 50, fast: true, required: true})
	plan, err := planTraining(list, 20000, 9000, 8000)
	if err != nil || plan.Case != "empty" || plan.Functions != 5 || plan.Bytes != 3000 || plan.Required != 1 {
		t.Fatalf("exactly enough heap: %+v, %v", plan, err)
	}
	if text := trainingList(list, nil, plan.Images[0]); !strings.HasSuffix(text, ".\n!must@a.o\n") {
		t.Errorf("empty list %q", text)
	}
	plan, err = planTraining(list, 19999, 9000, 8000)
	if err != nil || plan.Case != "rotate" || len(plan.Images) != 2 {
		t.Fatalf("one byte short: %+v, %v", plan, err)
	}
	a, b := plan.Images[0], plan.Images[1]
	for _, c := range list {
		inA, inB := a.keep[c.unit] || a.add[c.unit], b.keep[c.unit] || b.add[c.unit]
		if !c.required && (inA && inB || c.fast && inA == inB) {
			t.Errorf("%s in both or neither image", c.unit)
		}
	}
	for _, image := range plan.Images {
		if image.Out-image.In > 2999 || image.In > image.Out {
			t.Errorf("heap changes: %+v", image)
		}
	}
	if _, err := planTraining(list[:5], 19999, 9000, 8000); err != nil {
		t.Errorf("spare heap covers half of them: %v", err)
	}
	if _, err := planTraining(list[:5], 17000, 9000, 8000); err == nil {
		t.Error("no filler and no heap, but a rotation")
	}
	if _, err := planTraining(list[5:9], 1<<20, 0, 0); err == nil {
		t.Error("nothing to train, but a plan")
	}
}

func TestTrainingCommand(t *testing.T) {
	l, args := fitExample(t)
	text, err := captured(t, func() error { return fit([]string{"--final-map", l.mapFile()}) })
	if err != nil {
		t.Fatal(err)
	}
	var m linkedMemory
	if err := json.Unmarshal([]byte(text), &m); err != nil {
		t.Fatal(err)
	}
	reserve := 0
	report := func(free int) string {
		m.BootHeap = &bootHeap{Free: free, Need: 5000 + 1<<17, Assumed: 1 << 17, Reserve: reserve}
		b, _ := json.Marshal(m)
		return l.write("fit-final.json", string(b))
	}
	lists := []string{"--map", l.path("game.map"), "--fit-report", report(20000), "--itcm-lib", l.path("core/libcore.a"),
		"--itcm-lists", l.path("list.txt"), "--output", l.path("train")}
	if text, err = captured(t, func() error { return itcmTrain(lists) }); err != nil || !strings.Contains(text, `"case": "empty"`) {
		t.Fatalf("%v: %s", err, text)
	}
	if s := contents(t, l.path("train/train-empty.txt")); strings.Count(s, "\n") != 1 {
		t.Errorf("empty list %q", s)
	}
	// The port's reserve counts if it is the larger one.
	reserve = 14500
	report(20000)
	if text, err = captured(t, func() error { return itcmTrain(lists) }); err != nil || !strings.Contains(text, `"case": "rotate"`) {
		t.Fatalf("reserve: %v: %s", err, text)
	}
	reserve = 0
	report(13500)
	if text, err = captured(t, func() error { return itcmTrain(lists) }); err != nil || !strings.Contains(text, `"case": "rotate"`) {
		t.Fatalf("%v: %s", err, text)
	}
	a, b := contents(t, l.path("train/train-a.txt")), contents(t, l.path("train/train-b.txt"))
	if strings.Contains(a, "old_call@") == strings.Contains(b, "old_call@") || strings.Contains(a, "scan@") == strings.Contains(b, "scan@") {
		t.Errorf("rotation\n%s\n%s", a, b)
	}
	l.write("marks.txt", "~old_call\n~scan\n~+hot\n~nowhere\n~fast_c\n")
	header := []string{"--map", l.path("game.map"), "--fit-report", l.path("fit-final.json"), "--itcm-marks", l.path("marks.txt"),
		"--report", args[1], "--output", l.path("train")}
	if text, err = captured(t, func() error { return itcmTrain(header) }); err != nil || !strings.Contains(text, `"case": "rotate"`) {
		t.Fatalf("%v: %s", err, text)
	}
	h := contents(t, l.path("train/train-a.h"))
	if !strings.Contains(h, "SNESDS_COLD_old_call ~,\n") || strings.Contains(h, "COLD_scan") || !strings.Contains(h, "SNESDS_WARM_fast_a ~, __attribute__") || strings.Contains(h, "nowhere") {
		t.Errorf("header %s", h)
	}
	// A report of another link.
	m.FreeHeap++
	report(20000)
	if err := itcmTrain(lists); err == nil || !strings.Contains(err.Error(), "does not describe") {
		t.Errorf("another report: %v", err)
	}
}

// The video hooks of a split executor stay empty until a header offers them.
func TestVideoPlacementHeader(t *testing.T) {
	cc, err := exec.LookPath("cc")
	if err != nil {
		t.Skip("needs a host C preprocessor")
	}
	dir := t.TempDir()
	put(t, dir, "snesrecomp/runtime_config.h", "")
	put(t, dir, "fit.h", "#define SNESDS_WARM_draw ~, WARM_ATTRIBUTE\n#define SNESDS_COLD_draw ~,\n")
	source := put(t, dir, "use.c", "#include \"snesds_runtime_config.h\"\n[SNESRECOMP_HOT_VIDEO(draw)][SNESRECOMP_HOT_VIDEO_DISPATCH(draw)][SNESRECOMP_HOT_VIDEO(idle)][SNESRECOMP_HOT_VIDEO_DISPATCH(idle)]\n")
	for _, tc := range []struct{ header, want string }{{"", "[][][][]"}, {`-DSNESDS_FIT_HEADER="fit.h"`, "[WARM_ATTRIBUTE][WARM_ATTRIBUTE][][]"}} {
		opts := []string{"-E", "-P", "-I../../include", "-I" + dir, "-DSNESDS_ITCM_EXECUTOR=1", "-DSNESDS_LTO_ITCM=1", source}
		if tc.header != "" {
			opts = append(opts, tc.header)
		}
		out, err := exec.Command(cc, opts...).Output()
		if got := strings.Join(strings.Fields(string(out)), ""); err != nil || got != tc.want {
			t.Errorf("%q: got %q, %v", tc.header, got, err)
		}
	}
}
