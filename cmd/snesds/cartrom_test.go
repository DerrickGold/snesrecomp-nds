package main

import (
	"crypto/sha256"
	"fmt"
	"os"
	"path/filepath"
	"regexp"
	"runtime"
	"strings"
	"testing"
)

func hashOf(data []byte) string { return fmt.Sprintf("%x", sha256.Sum256(data)) }

// programFacts is what a program report of the compiler says about its ROM.
func programFacts(file []byte, loading string) string {
	return fmt.Sprintf(`{"version": 1, "rom": {"mapper": "LoROM", "raw_sha256": %q, "sha256": %[1]q%[2]s}, "routines": []}`, hashOf(file), loading)
}

// A cartridge that leaves needs a known start: its ROM inside, or a program
// that says which ROM it takes from the card. Everything that names a ROM has
// to name the one that the code was made from.
func TestCartridgeROM(t *testing.T) {
	game, other := testROM(1<<20, 2, 1), testROM(1<<20, 2, 3)
	headered := withCopierHeader(game)
	id := identityOf(game)
	code, older := id.source(), ""
	facts := func(rom []byte, ram int) string { return programFacts(rom, romLoading(1<<20, 1<<20, 1<<20, ram)) }
	made, others := "was made from "+hashOf(game), "has the ROM with SHA-256 "+hashOf(other)
	const undeclared = -1
	const rom, report = "SNESDS_ROM_FILE=card.sfc", "SNESDS_FIT_REPORT=card.json"
	for _, tc := range []struct {
		name     string
		room     int    // bytes that the program leaves for what its ROM needs
		code     string // what it says about that ROM
		declared int    // save RAM
		inside   []byte
		card     []byte // what SNESDS_ROM_FILE names
		facts    string // and the program report
		env      string
		want     string // empty if it makes a cartridge
	}{
		{"inside", 2056, code, undeclared, game, nil, "", "", ""},
		{"inside, and its save RAM does not fit", 2055, code, undeclared, game, nil, "", "", "The cause is the save RAM"},
		{"another inside", 9000, code, undeclared, other, nil, "", "", made},
		{"the headered file inside", 2056, code, undeclared, headered, nil, "", "", ""},
		{"inside and named", 2056, code, undeclared, game, game, facts(game, 2048), rom + " " + report, ""},
		{"inside and another one on the card", 9000, code, undeclared, game, other, "", rom, "card.sfc " + others},
		{"inside, code of an older compiler", 2056, older, undeclared, game, nil, "", "", ""},
		{"another inside, code of an older compiler", 9000, older, undeclared, other, nil, "", "", ""},
		// Such code does not say which one is right, but they cannot all be.
		{"inside and named, code of an older compiler", 2056, older, undeclared, game, game, facts(game, 2048), rom + " " + report, ""},
		{"inside and another one named, code of an older compiler", 9000, older, undeclared, game, other, "", rom, "card.sfc " + others + ", but nitrofs/rom.sfc has " + hashOf(game)},
		{"inside and facts of another, code of an older compiler", 9000, older, undeclared, game, nil, facts(other, 2048), report, "card.json " + others},
		{"inside and other save RAM, code of an older compiler", 9000, older, undeclared, game, nil, facts(game, 8192), report,
			"card.json has 1048576 bytes and 8192 of save RAM for the program's ROM, but nitrofs/rom.sfc 1048576 and 2048"},
		{"inside and the link's report of another, both older", 9000, older, undeclared, game, nil, programFacts(other, ""), report, "card.json " + others},
		{"the ROM and the link's report disagree, code of an older compiler", 9000, older, undeclared, nil, game, facts(game, 0), rom + " " + report, "card.json has 1048576 bytes and 0 of save RAM"},

		{"nothing named", 2056, code, undeclared, nil, nil, "", "", ""},
		{"nothing named, and the save RAM does not fit", 2055, code, undeclared, nil, nil, "", "", "The cause is the save RAM"},
		{"save RAM declared", 2056, code, 2056, nil, nil, "", "", ""},
		{"too little save RAM declared", 2055, code, 1032, nil, nil, "", "", "The cause is the save RAM in the ROM's header, 1024 bytes more"},
		{"more save RAM declared", 8199, code, 8200, nil, nil, "", "", "Short by 1 bytes"},

		{"code of an older compiler", 9000, older, undeclared, nil, nil, "", "", "did not write down which ROM"},
		{"code of an older compiler, declared", 9000, older, 2056, nil, nil, "", "", "did not write down which ROM"},
		{"code of an older compiler, and the ROM", 9000, older, undeclared, nil, game, "", rom, "did not write down which ROM"},
		{"code of an older compiler, and the link's report", 9000, older, undeclared, nil, nil, facts(game, 2048), report, "did not write down which ROM"},

		// A program holds many hashes that are not about its ROM.
		{"the ROM's hash as an asset", 9000, text(hashOf(game)), 2056, nil, game, "", rom, "did not write down which ROM"},
		{"the hash of another ROM as an asset", 2056, text(hashOf(other)) + code + text(hashOf(other)), undeclared, nil, game, "", rom, ""},
		{"code for another ROM, and the ROM's hash as an asset", 9000, text(hashOf(game)) + identityOf(other).source(), undeclared, nil, game, "", rom,
			"has the ROM with SHA-256 " + hashOf(game) + ", but the program's code was made from " + hashOf(other)},

		{"the ROM", 2056, code, undeclared, nil, game, "", rom, ""},
		{"the ROM, and its save RAM does not fit", 2055, code, undeclared, nil, game, "", rom, "The cause is the save RAM"},
		{"another ROM", 9000, code, undeclared, nil, other, "", rom, "card.sfc " + others},
		{"another ROM that does not fit", 2056, code, undeclared, nil, other, "", rom, made},
		{"the ROM with a copier header", 9000, code, undeclared, nil, headered, "", rom, "card.sfc has a copier header of 512 bytes"},
		{"another ROM with a copier header", 9000, code, undeclared, nil, withCopierHeader(other), "", rom, "card.sfc " + others},
		{"no such file", 9000, code, undeclared, nil, nil, "", rom, "card.sfc"},
		{"a file too short for a header", 9000, code, undeclared, nil, game[:smallestROM-1], "", rom, "card.sfc: no SNES header"},
		{"one inside", 9000, code, undeclared, game[:smallestROM-1], nil, "", "", "nitrofs/rom.sfc: no SNES header"},
		{"one inside, code of an older compiler", 9000, older, undeclared, game[:smallestROM-1], nil, "", "", "nitrofs/rom.sfc: no SNES header"},

		{"the link's report", 2056, code, undeclared, nil, nil, facts(game, 2048), report, ""},
		{"the link's report is of the headered file", 2056, code, undeclared, nil, nil, strings.Replace(programFacts(headered, romLoading(1<<20+512, 1<<20, 1<<20, 2048)),
			`"sha256": "`+hashOf(headered), `"sha256": "`+hashOf(game), 1), report, ""},
		{"the link's report is of another ROM", 9000, code, undeclared, nil, nil, facts(other, 2048), report, "card.json " + others},
		{"the link's report has other save RAM", 9000, code, undeclared, nil, nil, facts(game, 8192), report, "card.json has 1048576 bytes and 8192 of save RAM for the program's ROM, but the program itself 1048576 and 2048"},
		{"the link's report has less save RAM", 9000, code, undeclared, nil, nil, facts(game, 0), report, "but the program itself"},
		{"the link's report has another size", 9000, linkedIdentity{1, 1 << 19, 2048, id.hash}.source(), undeclared, nil, nil, facts(game, 2048), report, "but the program itself 524288 and 2048"},
		{"the link's report is of an older compiler", 2056, code, undeclared, nil, nil, programFacts(game, ""), report, ""},
		{"the link's report is of an older compiler and another ROM", 9000, code, undeclared, nil, nil, programFacts(other, ""), report, "card.json " + others},
		{"the link's report says nothing", 2056, code, undeclared, nil, nil, `{"version": 1, "routines": []}`, report, ""},
		{"the link's report has no hash", 2056, code, undeclared, nil, nil, `{"version": 1, "rom": {` + romLoading(1<<20, 1<<20, 1<<20, 2048)[2:] + `}, "routines": []}`, report, ""},
		{"the link's report is damaged", 2056, code, undeclared, nil, nil, "{", report, "card.json: "},
		{"the link's report is another file", 2056, code, undeclared, nil, nil, `{"version": 1, "raw_sha256": "` + hashOf(other) + `", "sha256": "` + hashOf(other) + `"}`, report,
			"card.json is not what v2regen regen --program-report writes"},
		{"the link's report is gone", 2056, code, undeclared, nil, nil, "", "SNESDS_FIT_REPORT=gone.json", ""},
		{"the ROM and the link's report of another", 9000, code, undeclared, nil, game, facts(other, 2048), rom + " " + report, "card.json " + others},

		{"a program for no ROM that starts", 9000, linkedIdentity{1, 1000, 0, id.hash}.source(), undeclared, nil, nil, "", "", "cannot be: a file of 1000 bytes"},
		{"a program for a ROM that is too large", 9000, linkedIdentity{1, 1<<30 + 1, 0, id.hash}.source(), undeclared, nil, nil, "", "", "cannot be: a ROM of 1073741825 bytes"},
		{"a program for impossible save RAM", 9000, linkedIdentity{1, id.bytes, 3000, id.hash}.source(), undeclared, nil, nil, "", "", "cannot be: save RAM of 3000 bytes"},
	} {
		t.Run(tc.name, func(t *testing.T) {
			t.Parallel()
			p := newHeapPort(t)
			parts := runtimeHeap(4096)
			if tc.declared != undeclared {
				parts[bootHeapPart+"cart_ram"] = tc.declared
			}
			p.link(4096+tc.room, parts)
			p.add(tc.code)
			p.write("nitrofs/port.txt", "port\n")
			if tc.inside != nil {
				p.write("nitrofs/rom.sfc", string(tc.inside))
			}
			if tc.card != nil {
				p.write("card.sfc", string(tc.card))
			}
			p.write("card.json", tc.facts)
			pack := func(env ...string) (string, error) {
				return p.run(append(env, strings.Fields(tc.env)...), "sh", filepath.Join(p.root, "tools/pack_cartridge.sh"), "out.nds", portELF, "arm7.elf", "nitrofs")
			}
			out, err := pack()
			if made := p.exists("out.nds"); made != (tc.want == "") || made != (err == nil) || !strings.Contains(out, tc.want) {
				t.Errorf("%v, made %v\n%s", err, made, out)
			}
			// A sizing pass measures it anyway, if it can read what it was given.
			if tc.want == made || tc.want == "did not write down which ROM" {
				if out, err := pack("SNESDS_PACK_SIZING=1"); err != nil || !p.exists("out.sizing.nds") || tc.want == made && !strings.Contains(out, made) {
					t.Errorf("sizing: %v\n%s", err, out)
				}
			}
		})
	}
}

// Super FX code says on its own which ROM it was made from, and the program
// compares the whole file with that, also inside the cartridge.
func TestCartridgeROMOfSuperFX(t *testing.T) {
	game, other := testROM(1<<20, 2, 0), testROM(1<<20, 2, 3)
	code, older := identityOf(game).source(), ""
	for _, tc := range []struct {
		name         string
		code         string
		superFX      []byte
		inside, card []byte
		want         string
	}{
		{"inside", code, game, game, nil, ""},
		{"another inside", code, game, other, nil, "was made from " + hashOf(game)},
		{"the headered file inside", code, game, withCopierHeader(game), nil, "nitrofs/rom.sfc has a copier header of 512 bytes"},
		{"on the card", code, game, nil, game, ""},
		{"the headered file on the card", code, game, nil, withCopierHeader(game), "card.sfc has a copier header of 512 bytes"},
		{"another ROM's hash as an asset", code + text(hashOf(other)), game, nil, game, ""},
		{"made from two ROMs", code, other, nil, game, "the Super FX code was made from the ROM with SHA-256 " + hashOf(other) + ", but the other code from " + hashOf(game)},
		{"made from two ROMs, inside", code, other, game, nil, "the Super FX code was made from"},
		{"made from two ROMs, the other one", code, other, nil, other, "the Super FX code was made from"},
		{"older compiler, inside", older, game, game, nil, ""},
		{"older compiler, another inside", older, game, other, nil, "was made from " + hashOf(game)},
		{"older compiler, the headered file inside", older, game, withCopierHeader(game), nil, "has a copier header of 512 bytes"},
		{"older compiler, on the card", older, game, nil, game, "did not write down which ROM"},
	} {
		t.Run(tc.name, func(t *testing.T) {
			t.Parallel()
			p := newHeapPort(t)
			p.link(20000, runtimeHeap(4096))
			p.add(tc.code + superFX(hashOf(tc.superFX)))
			p.write("nitrofs/port.txt", "port\n")
			if tc.inside != nil {
				p.write("nitrofs/rom.sfc", string(tc.inside))
			}
			var env []string
			if tc.card != nil {
				p.write("card.sfc", string(tc.card))
				env = append(env, "SNESDS_ROM_FILE=card.sfc")
			}
			out, err := p.run(env, "sh", filepath.Join(p.root, "tools/pack_cartridge.sh"), "out.nds", portELF, "arm7.elf", "nitrofs")
			if made := p.exists("out.nds"); made != (tc.want == "") || made != (err == nil) || !strings.Contains(out, tc.want) {
				t.Errorf("%v, made %v\n%s", err, made, out)
			}
		})
	}
}

// NitroFS compares names with case. The disk of the build may not.
func TestCartridgeROMName(t *testing.T) {
	p := newHeapPort(t)
	p.link(9000, runtimeHeap(4096))
	p.write("nitrofs/ROM.SFC", string(testROM(1<<20, 2, 1)))
	out, err := p.run(nil, "sh", filepath.Join(p.root, "tools/pack_cartridge.sh"), "out.nds", portELF, "arm7.elf", "nitrofs")
	// Where names differ by case, this file is not the ROM.
	if err == nil || p.exists("out.nds") || !strings.Contains(out, "has to be named rom.sfc") && !strings.Contains(out, "has no ROM") {
		t.Errorf("%v\n%s", err, out)
	}
	if runtime.GOOS == "darwin" && !strings.Contains(out, "not ROM.SFC") {
		t.Errorf("%s", out)
	}
	os.Remove(p.path("nitrofs/ROM.SFC"))
	p.write("elsewhere.sfc", string(testROM(1<<20, 2, 1)))
	if err := os.Symlink(p.path("elsewhere.sfc"), p.path("nitrofs/rom.sfc")); err != nil {
		t.Fatal(err)
	}
	if out, err := p.run(nil, "sh", filepath.Join(p.root, "tools/pack_cartridge.sh"), "out.nds", portELF, "arm7.elf", "nitrofs"); err != nil {
		t.Errorf("a link to the ROM: %v\n%s", err, out)
	}
}

// Links that nothing can settle, and calls that make no sense.
func TestCartridgeROMOfTheLink(t *testing.T) {
	p := newHeapPort(t)
	p.link(10000, runtimeHeap(9000))
	p.add(linkedIdentity{1, 1 << 20, 0, hashOf(nil)}.source())
	p.write("nitrofs/port.txt", "port\n")
	pack := func() (string, error) {
		return p.run(nil, "sh", filepath.Join(p.root, "tools/pack_cartridge.sh"), "out.nds", portELF, "arm7.elf", "nitrofs")
	}
	if out, err := pack(); err != nil {
		t.Errorf("complete: %v\n%s", err, out)
	}
	if out, err := p.tool("boot-heap", "--elf", portELF, "--deliver", "--nitrofs", "absent"); err == nil || !strings.Contains(out, "absent") {
		t.Errorf("a delivery without the cartridge's files: %v\n%s", err, out)
	}
	// An older arm9/boot_heap.c does not publish the page size.
	p.write("game.s", strings.Replace(contents(t, p.path("game.s")), "abs "+bootHeapROM+"page_bytes, 0\n", "", 1))
	p.assemble()
	if out, err := pack(); err == nil || p.exists("out.nds") || !strings.Contains(out, "older arm9/boot_heap.c") {
		t.Errorf("older link: %v\n%s", err, out)
	}
}

// The 32 MB layout has no heap to check, but its code is for one ROM too.
func TestCartridgeROMWithoutAHeap(t *testing.T) {
	game, other := testROM(1<<20, 2, 1), testROM(1<<20, 2, 3)
	code := identityOf(game).source()
	for _, tc := range []struct {
		name, code string
		inside     []byte
		want       string
	}{
		{"inside", code, game, ""},
		{"another inside", code, other, "was made from " + hashOf(game)},
		{"on the card", code, nil, ""},
		{"code of an older compiler", "", other, ""},
		{"code of an older compiler, on the card", "", nil, ""},
	} {
		p := newHeapPort(t)
		p.write("game.s", ".global __end__\n.set __end__, 0x0d200000\n.text\nSnesDs_Run:\n.word 0\n"+tc.code)
		p.write(portELF, "")
		p.assemble()
		p.write("nitrofs/port.txt", "port\n")
		if tc.inside != nil {
			p.write("nitrofs/rom.sfc", string(tc.inside))
		}
		for _, env := range []string{"SNESDS_PACK_SIZING=0", "SNESDS_PACK_SIZING=1"} {
			out, err := p.run([]string{env}, "sh", filepath.Join(p.root, "tools/pack_cartridge.sh"), "out.nds", portELF, "arm7.elf", "nitrofs")
			if sizing := strings.HasSuffix(env, "1"); (err == nil) != (sizing || tc.want == "") || !sizing && !strings.Contains(out, tc.want) {
				t.Errorf("%s, %s: %v\n%s", tc.name, env, err, out)
			}
		}
		if tc.inside != nil {
			if out, err := p.tool("boot-heap", "--elf", portELF, "--rom", "nitrofs/rom.sfc"); (err == nil) != (tc.want == "") || !strings.Contains(out, tc.want) {
				t.Errorf("%s, checked: %v\n%s", tc.name, err, out)
			}
		}
	}
}

// A program for 4 MiB without a heap limit is from before arm9/boot_heap.c.
func TestCartridgeOfOlderLayer(t *testing.T) {
	for _, tc := range []struct {
		name, code string
		end        int
		made       bool
	}{
		{"4 MiB", "SnesDs_Run", portEnd, false},
		{"32 MB", "SnesDs_Run", 0x0d200000, true},
		{"a program of its own", "main", portEnd, true},
	} {
		p := newHeapPort(t)
		p.write("game.s", fmt.Sprintf(".global __end__\n.set __end__, %d\n.text\n%s:\n.word 0\n", tc.end, tc.code))
		p.write(portELF, "")
		p.assemble()
		if out, made := p.pack(); made != tc.made || !made && !strings.Contains(out, "Link the program again") {
			t.Errorf("%s: made %v\n%s", tc.name, made, out)
		}
	}
}

// Packaging passes on what it is given, also a path with spaces, and a sizing
// pass counts the ROM inside.
func TestPackCartridgeROM(t *testing.T) {
	game, other := testROM(1<<20, 2, 1), testROM(1<<20, 2, 3)
	p := newHeapPort(t)
	p.link(9000, runtimeHeap(4096))
	p.add(identityOf(game).source())
	p.write("my files/port.txt", "port\n")
	p.write("my game.sfc", string(game))
	p.write("my other.sfc", string(other))
	pack := func(nitrofs string, env ...string) (string, error) {
		return p.run(env, "sh", filepath.Join(p.root, "tools/pack_cartridge.sh"), "out.nds", portELF, "arm7.elf", nitrofs)
	}
	if out, err := pack("my files", "SNESDS_ROM_FILE=my game.sfc"); err != nil || !p.exists("out.nds") {
		t.Errorf("%v\n%s", err, out)
	}
	if out, err := pack("my files", "SNESDS_ROM_FILE=my other.sfc"); err == nil || p.exists("out.nds") || !strings.Contains(out, "my other.sfc has the ROM with") {
		t.Errorf("another ROM: %v\n%s", err, out)
	}
	for _, nitrofs := range []string{"", "absent"} {
		if out, err := pack(nitrofs, "SNESDS_ROM_FILE=my game.sfc"); err == nil || !strings.Contains(out, "no folder for the cartridge's files") {
			t.Errorf("files %q: %v\n%s", nitrofs, err, out)
		}
	}
	p.write("my files/rom.sfc", string(testROM(1<<20, 2, 5))) // 32 KiB of save RAM
	out, err := pack("my files", "SNESDS_PACK_SIZING=1", "SNESDS_ROM_FILE=my game.sfc")
	if err != nil || !p.exists("out.sizing.nds") || !regexp.MustCompile(`cart_ram +32776\b`).MatchString(out) {
		t.Errorf("sizing with a ROM inside: %v\n%s", err, out)
	}
}

// The check of a link knows the ROM as packaging does.
func TestFinalCheckOfTheROM(t *testing.T) {
	game := testROM(1<<20, 2, 1)
	const loading = `, "loading": {"file_bytes": 1048576, "payload_bytes": 1048576, "image_bytes": 1048576, "save_ram_bytes": 2048}`
	p := newHeapPort(t)
	p.write("game.sfc", string(game))
	p.write("report.json", programFacts(game, loading))
	p.write("older.json", programFacts(game, ""))
	p.write("other.json", programFacts(game, strings.Replace(loading, "2048", "8192", 1)))
	for _, tc := range []struct {
		room int // for what the ROM needs: a page map of 136 bytes, or 520 for 4 MiB, and 2056 for its save RAM
		args string
		want string // empty if the link passes
	}{
		{519, "", "a cartridge of unknown size"},
		{520, "", ""},
		{2191, "--rom game.sfc", "The cause is the save RAM"},
		{2192, "--rom game.sfc", ""},
		{2191, "--report report.json", "The cause is the save RAM"},
		{2192, "--report report.json", ""},
		{519, "--report older.json", "a cartridge of unknown size"},
		{520, "--report older.json", ""},
		{2192, "--report other.json", "The cause is the save RAM"},
		{2192, "--rom game.sfc --report report.json", ""},
		{9000, "--rom game.sfc --report other.json", "but game.sfc 1048576 and 2048"},
	} {
		parts := runtimeHeap(4096)
		parts[bootHeapROM+"page_bytes"] = 8192
		p.link(4096+tc.room, parts)
		if out, err := p.final(strings.Fields(tc.args)...); (err == nil) != (tc.want == "") || !strings.Contains(out, tc.want) {
			t.Errorf("%d bytes, %q: %v\n%s", tc.room, tc.args, err, out)
		}
	}
	// With code that says which ROM it is for, nobody has to name one.
	p.write("card.sfc", string(withCopierHeader(game)))
	p.write("another.sfc", string(testROM(1<<20, 2, 3)))
	for _, tc := range []struct {
		room int
		args string
		want string
	}{
		{2191, "", "The cause is the save RAM"},
		{2192, "", ""},
		{2192, "--rom game.sfc --report report.json", ""},
		{2192, "--rom card.sfc", ""}, // it may go inside
		{2192, "--report older.json", ""},
		{9000, "--rom another.sfc", "was made from"},
		{9000, "--report other.json", "but the program itself"},
		{9000, "--rom game.sfc --report other.json", "but the program itself"},
	} {
		parts := runtimeHeap(4096)
		parts[bootHeapROM+"page_bytes"] = 8192
		p.link(4096+tc.room, parts)
		p.add(identityOf(game).source())
		if out, err := p.final(strings.Fields(tc.args)...); (err == nil) != (tc.want == "") || !strings.Contains(out, tc.want) {
			t.Errorf("identity, %d bytes, %q: %v\n%s", tc.room, tc.args, err, out)
		}
	}
	if out, err := p.tool("boot-heap", "--elf", portELF, "--rom", "another.sfc", "--sizing", "--json"); err != nil || !strings.Contains(out, `"conflict":"another.sfc has the ROM`) {
		t.Errorf("sizing: %v\n%s", err, out)
	}
	// Nor does a link without a published heap take another ROM's.
	p.write("game.s", fmt.Sprintf(".global __end__\n.set __end__, %d\n.text\n", portEnd)+identityOf(game).source())
	p.assemble()
	for name, want := range map[string]string{"game.sfc": "", "another.sfc": "was made from"} {
		if out, err := p.tool("fit", "--final-map", portMap, "--elf", portELF, "--rom", name); (err == nil) != (want == "") || !strings.Contains(out, want) {
			t.Errorf("no heap, %s: %v\n%s", name, err, out)
		}
	}
}
