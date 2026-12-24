package main

import (
	"debug/elf"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
)

// linkedIdentity is g_sr_rom_identity as the compiler writes it.
type linkedIdentity struct {
	version, bytes, ram int
	hash                string
}

func identityOf(rom []byte) linkedIdentity {
	shape, err := readROM(rom)
	if err != nil {
		panic(err)
	}
	return linkedIdentity{1, shape.Payload, shape.RAM, hashOf(rom[shape.File-shape.Payload:])}
}

func (id linkedIdentity) source() string { return id.object(identitySymbol, "") }

// object defines the constant under a name, with more behind it.
func (id linkedIdentity) object(name, more string) string {
	return fmt.Sprintf(`.section .rodata.%[1]s,"a",%%progbits
.balign 4
.type %[1]s, %%object
%[1]s:
.word %[2]d, %[3]d, %[4]d
.asciz "%[5]s"
.balign 4
%[6]s
.size %[1]s, . - %[1]s
.text
`, name, id.version, id.bytes, id.ram, id.hash, more)
}

// superFX is what a program with a Super FX board links (snesrecomp/gsu.h).
func superFX(hash string) string {
	return fmt.Sprintf(".section .rodata\n.balign 4\n.type %[1]s, %%object\n%[1]s:\n.word 1, 1048576, 1f, 0\n.size %[1]s, 16\n1: .asciz \"%[2]s\"\n.balign 4\n.text\n", superFXProgram, hash)
}

// text puts strings among the constants of the program.
func text(lines ...string) string {
	out := ".section .rodata\n"
	for _, line := range lines {
		out += ".asciz \"" + line + "\"\n"
	}
	return out + ".balign 4\n.text\n"
}

// What the program says about its ROM comes from one constant, whatever else
// it holds.
func TestLinkedROMIdentity(t *testing.T) {
	game := testROM(1<<20, 2, 1)
	id := identityOf(game)
	want := romIdentity{1 << 20, 2048, hashOf(game)}
	for _, tc := range []struct {
		name, source, fails string
		want                *romIdentity
		superFX             string
	}{
		{name: "none", source: text(id.hash)},
		{name: "one", source: id.source(), want: &want},
		{name: "among other hashes", source: text(hashOf(nil)) + id.source() + text(hashOf([]byte("asset")), strings.Repeat("0", 64)), want: &want},
		{name: "with a suffix", source: id.object(identitySymbol+".lto_priv.0", ""), want: &want},
		{name: "of a later version", source: linkedIdentity{2, id.bytes, id.ram, id.hash}.object(identitySymbol, ".word 7, 8"), want: &want},
		{name: "two", source: id.source() + id.object(identitySymbol+".1", ""), fails: "two " + identitySymbol},
		{name: "another name", source: id.object(identitySymbol+"_of_another", "")},
		{name: "version 0", source: linkedIdentity{0, id.bytes, id.ram, id.hash}.source(), fails: "not what the compiler writes"},
		{name: "a short hash", source: linkedIdentity{1, id.bytes, id.ram, id.hash[1:]}.source(), fails: "not what the compiler writes"},
		{name: "a long hash", source: linkedIdentity{1, id.bytes, id.ram, "0" + id.hash}.source(), fails: "not what the compiler writes"},
		{name: "an upper case hash", source: linkedIdentity{1, id.bytes, id.ram, strings.ToUpper(id.hash)}.source(), fails: "not what the compiler writes"},
		{name: "cut off", source: strings.Replace(id.source(), ".size "+identitySymbol+", . -", ".size "+identitySymbol+", 76 + 0 *", 1), fails: "not what the compiler writes"},
		{name: "without a size", source: strings.Replace(id.source(), ".size", "@", 1), fails: "no bytes"},
		{name: "not loaded", source: strings.Replace(id.source(), `.rodata.g_sr_rom_identity,"a",`, `.notes,"",`, 1), fails: "no bytes"},
		{name: "an address", source: memory(identitySymbol, "object", 0x02000000, 80), fails: "no bytes"},
		{name: "without contents", source: strings.NewReplacer("%progbits", "%nobits", ".word", ".space 12 @", ".asciz", ".space 68 @").Replace(id.source()), fails: "no bytes"},
		{name: "Super FX", source: superFX(id.hash) + id.source(), want: &want, superFX: id.hash},
		{name: "Super FX without the constant", source: superFX(id.hash), superFX: id.hash},
		{name: "Super FX without a hash", source: strings.Replace(superFX(id.hash), "1f", "0", 1), fails: "names no ROM"},
		{name: "Super FX with a short hash", source: superFX(id.hash[1:]), fails: "names no ROM"},
		{name: "Super FX with a long hash", source: superFX("0" + id.hash), fails: "names no ROM"},
		{name: "Super FX with something else", source: superFX(strings.Repeat("game", 16)), fails: "names no ROM"},
		{name: "Super FX cut off", source: strings.Replace(superFX(id.hash), ", 16", ", 8", 1), fails: "names no ROM"},
	} {
		p := newHeapPort(t)
		p.link(1<<20, runtimeHeap(4096), "main")
		p.add(tc.source)
		got, err := readProgram(p.path(portELF), romSources{})
		if tc.fails != "" {
			if err == nil || !strings.Contains(err.Error(), tc.fails) {
				t.Errorf("%s: %v, want %q", tc.name, err, tc.fails)
			}
			continue
		}
		if err != nil {
			t.Errorf("%s: %v", tc.name, err)
			continue
		}
		if id := got.code.identity; (id == nil) != (tc.want == nil) || id != nil && *id != *tc.want || got.code.superFX != tc.superFX {
			t.Errorf("%s: %+v, Super FX %q", tc.name, id, got.code.superFX)
		}
	}
	// The loader asks for the constant whether there is one or not.
	if code, err := programROMOf(&elf.File{}, []elf.Symbol{{Name: identitySymbol}, {Name: superFXProgram}}); err != nil || code != (programROM{}) {
		t.Errorf("only asked for: %+v, %v", code, err)
	}
}

// The compiler's own header, link time optimization and a linker that drops
// what nobody uses. The loader's reference in arm9/rom_open.h keeps the constant.
func TestROMIdentityOfALink(t *testing.T) {
	gcc, err := exec.LookPath("arm-none-eabi-gcc")
	if err != nil {
		t.Skip("arm-none-eabi-gcc not found")
	}
	p := newHeapPort(t)
	const declare = `
#if __has_include("snesrecomp/rom_identity.h")
#include "snesrecomp/rom_identity.h"
#else
#include <stdint.h>
typedef struct { uint32_t version, rom_bytes, save_ram_bytes; char sha256[65]; } SrRomIdentity;
extern const SrRomIdentity g_sr_rom_identity;
#endif
`
	hash := hashOf([]byte("game"))
	p.write("generated.c", declare+"const SrRomIdentity g_sr_rom_identity = {1u, 1048576u, 2048u, \""+hash+"\"};\nint generated(void) { return 1; }\n")
	p.write("used.c", declare+"extern const SrRomIdentity g_sr_rom_identity __attribute__((weak));\nint generated(void);\n"+
		"int main(int argc, char **argv) {\n    const char *expected = &g_sr_rom_identity ? g_sr_rom_identity.sha256 : \"\";\n"+
		"    for (int i = 0; i < 64; i++) if (expected[i] != argv[argc][i]) return i;\n    return generated();\n}\n")
	p.write("unused.c", "int generated(void);\nint main(void) { return generated(); }\n")
	p.write("older.c", "int generated(void) { return 1; }\n")
	for _, tc := range []struct {
		name          string
		core, port    string
		files         [2]string
		found, linked bool
	}{
		{"plain", "", "", [2]string{"generated.c", "used.c"}, true, true},
		{"optimized core", "-flto", "", [2]string{"generated.c", "used.c"}, true, true},
		{"all optimized", "-flto", "-flto", [2]string{"generated.c", "used.c"}, true, true},
		{"nothing uses it", "", "", [2]string{"generated.c", "unused.c"}, false, true},
		{"code of an older compiler", "", "", [2]string{"older.c", "used.c"}, false, true},
	} {
		var objects []string
		for i, flags := range []string{tc.core, tc.port} {
			object := p.path(fmt.Sprintf("%d.o", i))
			args := append([]string{"-mthumb", "-mcpu=arm946e-s+nofp", "-std=gnu23", "-Os", "-Wall", "-Wextra", "-Werror", "-ffunction-sections", "-fdata-sections",
				"-I" + filepath.Join(os.Getenv("SNESDS_RUNTIME"), "include")}, strings.Fields(flags)...)
			if b, err := exec.Command(gcc, append(args, "-c", p.path(tc.files[i]), "-o", object)...).CombinedOutput(); err != nil {
				t.Fatalf("%s: %v\n%s", tc.name, err, b)
			}
			objects = append(objects, object)
		}
		out := p.path("linked.elf")
		args := append(objects, "-mthumb", "-mcpu=arm946e-s+nofp", "-Os", "-flto", "-nostdlib", "-Wl,--gc-sections,-e,main,-Ttext=0x02000000", "-o", out)
		if b, err := exec.Command(gcc, args...).CombinedOutput(); err != nil {
			t.Fatalf("%s: %v\n%s", tc.name, err, b)
		}
		f, err := elf.Open(out)
		if err != nil {
			t.Fatal(err)
		}
		symbols, err := f.Symbols()
		if err != nil {
			t.Fatal(err)
		}
		got, err := programROMOf(f, symbols)
		f.Close()
		if want := (romIdentity{1 << 20, 2048, hash}); err != nil || (got.identity != nil) != tc.found || tc.found && *got.identity != want {
			t.Errorf("%s: %+v, %v", tc.name, got.identity, err)
		}
	}
}

// The loader compares the player's ROM with the one that the code was made
// from. Its own test is a program, which this script builds and runs.
func TestROMLoader(t *testing.T) {
	runtime, err := filepath.Abs(runtimeSources(t))
	if err != nil {
		t.Fatal(err)
	}
	if _, err := exec.LookPath("cc"); err != nil {
		t.Skip("no C compiler")
	}
	cmd := exec.Command("sh", "../../tools/rom_options_test.sh")
	cmd.Env = append(os.Environ(), "SNESDS_RUNTIME="+runtime)
	if out, err := cmd.CombinedOutput(); err != nil {
		t.Errorf("%v\n%s", err, out)
	}
}
