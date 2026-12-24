package main

import (
	"bytes"
	"encoding/binary"
	"encoding/json"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
	"testing"
)

func TestArchiveAndMissingSlots(t *testing.T) {
	dir := t.TempDir()
	out := filepath.Join(dir, "pages.bin")
	args := []string{"pack-pages", dir, out}
	if err := run(args); err == nil {
		t.Fatal("accepted empty directory")
	}
	put(t, dir, "p0000-s1.bin", "abc")
	put(t, dir, "p0001-s0.bin", "de")
	if err := run(args); err != nil {
		t.Fatal(err)
	}
	var want bytes.Buffer
	if err := binary.Write(&want, le, []uint32{0x52414750, 2, 2, 0, 0, 0, 48, 3, 52, 2, 0, 0}); err != nil {
		t.Fatal(err)
	}
	want.WriteString("abc\x00de")
	if got := contents(t, out); got != want.String() {
		t.Fatalf("archive %x", got)
	}
	put(t, dir, "p0000-s01.bin", "duplicate")
	if err := run(args); err == nil || contents(t, out) != want.String() {
		t.Fatal("duplicate replaced valid archive")
	}
}

func TestHeaderPatch(t *testing.T) {
	path := put(t, t.TempDir(), "probe.nds", strings.Repeat("\x00", 0x160)+"unchanged")
	if err := run([]string{"fix-arm7", path}); err != nil {
		t.Fatal(err)
	}
	got := []byte(contents(t, path))
	if le.Uint32(got[0x34:]) != 0x02380000 || le.Uint32(got[0x38:]) != 0x02380000 || le.Uint16(got[0x15e:]) != 0xcc88 || string(got[0x160:]) != "unchanged" {
		t.Fatal("wrong ARM7 header or modified payload")
	}
}

func TestPageValidation(t *testing.T) {
	const origin = 0x02008000
	var image bytes.Buffer
	if err := binary.Write(&image, le, []uint32{pageMagic, 2, origin, 21, 23 | fallbackFlag, 0x47704770, 0x12345678}); err != nil {
		t.Fatal(err)
	}
	check := func(data []byte, cap int) error {
		return validateImage("page", data, []string{"a", "b"}, set{"b": true}, origin, cap, 0x12345678)
	}
	if err := check(image.Bytes(), 28); err != nil {
		t.Fatal(err)
	}
	if check(image.Bytes(), 27) == nil || check(image.Bytes()[:8], 28) == nil || check(image.Bytes()[:24], 28) == nil {
		t.Fatal("ignored capacity or truncation")
	}
	if err := validateImage("page", image.Bytes(), []string{"a", "b"}, set{"b": true}, origin, 28, 0x12345679); err == nil {
		t.Fatal("ignored the mark of another page")
	}
	for _, entry := range []uint32{23, 19 | fallbackFlag, 25 | fallbackFlag} {
		le.PutUint32(image.Bytes()[16:], entry)
		if check(image.Bytes(), 28) == nil {
			t.Fatalf("invalid entry %#x", entry)
		}
	}
}

func TestNativeFallback(t *testing.T) {
	body := `RecompReturn fn(CpuState *cpu) {
  uint32 _entry_context = sr_function_enter(cpu, 1);
  uint16 _entry_s = (uint16)_entry_context;
  uint8 _hrv = (uint8)(_entry_context >> 16);
  if (can_run(cpu)) {
    RecompReturn _r = native(cpu);
    RecompStackPop();
    return cpu_finish_hle_return(cpu, _r, _entry_s, _hrv);
  }
  return slow(cpu);
}`
	stub, cold, err := nativeFirst("fn", body, 4, 2)
	if err != nil || !strings.Contains(stub, "SnesDs_CodeInvokeFallback(cpu, 4u, 2u, _entry_context)") || strings.Contains(stub, "slow(") || strings.Contains(cold, "sr_function_enter") || !strings.Contains(cold, "return slow(cpu);") {
		t.Fatalf("stub %s, body %s, err %v", stub, cold, err)
	}
	if _, _, err := nativeFirst("fn", strings.Replace(body, "  if (", "  side_effect();\n  if (", 1), 4, 2); err == nil {
		t.Fatal("dropped entry side effect")
	}
}

func TestSplitSceneCopies(t *testing.T) {
	src, out := t.TempDir(), t.TempDir()
	bank := `#include "snesrecomp/game/generated_support.h"
RecompReturn first(CpuState *cpu) {
  hook(second, "second(cpu)"); /* second(cpu) */
  return second(cpu);
}
RecompReturn second(CpuState *cpu) {
  return first(cpu);
}
`
	const file = "bank00_v2.c"
	put(t, src, file, bank)
	resident := put(t, out, file, bank)
	partition := put(t, out, "groups.json", `[["first"],["second"]]`)
	scenes := put(t, out, "scenes.json", `[{"keys":[7],"entries":["second","first"]}]`)
	header := filepath.Join(out, "routes.h")
	manifest := filepath.Join(out, "manifest.json")
	if err := run([]string{"code-pages", "split", "--full", src, "--resident", src, "--output", out, "--partition", partition, "--manifest", manifest, "--scenes", scenes, "--scene-routes", header}); err != nil {
		t.Fatal(err)
	}
	got := contents(t, filepath.Join(out, "snesds_code_page_2_0.c"))
	if !strings.Contains(got, `hook(second, "second(cpu)"); /* second(cpu) */`) || !strings.Contains(got, "return SnesDs_CodeBody_second(cpu)") || !strings.Contains(got, "return SnesDs_CodeBody_first(cpu)") {
		t.Fatal(got)
	}
	routes := contents(t, header)
	if !strings.Contains(contents(t, resident), "SnesDs_CodeInvoke(cpu, 1u, 0u)") ||
		!strings.Contains(routes, "static const SnesDsScene kScenes[]") ||
		!strings.Contains(routes, "0x0000u,\n    0x0100u,") {
		t.Fatal("scene copy changed canonical mapping")
	}
	var plan []pageDef
	if err := loadJSON(manifest, &plan); err != nil || len(plan) != 3 || plan[2].Entries[0] != "SnesDs_CodeBody_first" {
		t.Fatalf("%v, %v", plan, err)
	}
}

func TestSceneKeyRanges(t *testing.T) {
	var scenes []scene
	if err := json.Unmarshal([]byte(`[
		{"name":"common","key_ranges":[[60000,65535],[0,3]],"entries":["a"]},
		{"keys":[1,65535],"key_ranges":[[4,4]],"entries":["b"]}
	]`), &scenes); err != nil {
		t.Fatal(err)
	}
	header, err := sceneRoutes(scenes, [][]string{{"a", "b"}})
	if err != nil {
		t.Fatal(err)
	}
	exact, fallback, ok := strings.Cut(header, "    default:\n")
	if !ok || !strings.Contains(exact, "case 0x0001:\n    case 0xffff:\n        return &kScenes[1];") {
		t.Fatalf("exact matches must take priority:\n%s", header)
	}
	for _, line := range []string{
		"if (key - 0x0000u <= 0x0003u) return &kScenes[0];",
		"if (key - 0x0004u <= 0x0000u) return &kScenes[1];",
		"if (key - 0xea60u <= 0x159fu) return &kScenes[0];",
		"return NULL;",
	} {
		if !strings.Contains(fallback, line) {
			t.Errorf("missing %q in fallback:\n%s", line, fallback)
		}
	}
}

func TestRejectInvalidSceneSelectors(t *testing.T) {
	for _, tc := range []struct{ name, fields string }{
		{"missing", `"keys":[]`},
		{"duplicate", `"keys":[8,8]`},
		{"unknown", `"keys":[1],"key_range":[[2,3]]`},
		{"negative", `"key_ranges":[[-1,2]]`},
		{"overflow", `"key_ranges":[[0,65536]]`},
		{"null", `"key_ranges":[[null,3]]`},
		{"short", `"key_ranges":[[1]]`},
		{"long", `"key_ranges":[[1,2,3]]`},
		{"reversed", `"key_ranges":[[3,2]]`},
		{"overlap", `"key_ranges":[[10,14],[6,10]]`},
		{"across scenes", `"key_ranges":[[9,10]]},{"entries":["a"],"key_ranges":[[3,11]]`},
	} {
		t.Run(tc.name, func(t *testing.T) {
			input := `[{"entries":["a"],` + tc.fields + `}]`
			var scenes []scene
			if err := json.Unmarshal([]byte(input), &scenes); err == nil {
				if _, err = sceneRoutes(scenes, [][]string{{"a"}}); err == nil {
					t.Fatalf("accepted %s", input)
				}
			}
		})
	}
}

// The program and the images of its pages come from the same split, whatever the
// compiler makes of the sources.
func TestSplitOfTheProgram(t *testing.T) {
	gcc, err := exec.LookPath("arm-none-eabi-gcc")
	if err != nil {
		t.Skip("arm-none-eabi-gcc not found")
	}
	function := func(name, result string) string {
		return "RecompReturn " + name + "(CpuState *cpu) {\n  return " + result + ";\n}\n"
	}
	const include = "#include \"snesrecomp/game/generated_support.h\"\n"
	for name, flags := range map[string][]string{"objects": nil, "LTO": {"-flto"}, "LTO with code": {"-flto", "-ffat-lto-objects"}, "debug information": {"-g3"}} {
		t.Run(name, func(t *testing.T) {
			t.Parallel()
			dir := t.TempDir()
			path := func(name string) string { return filepath.Join(dir, name) }
			compiler := func(args ...string) {
				t.Helper()
				common := []string{"-mcpu=arm946e-s", "-mthumb", "-Os", "-ffunction-sections", "-I" + path("include"), "-nostdlib"}
				if b, err := exec.Command(gcc, append(append(common, flags...), args...)...).CombinedOutput(); err != nil {
					t.Fatalf("%v\n%s", err, b)
				}
			}
			if err := os.MkdirAll(path("include/snesrecomp/game"), 0o755); err != nil {
				t.Fatal(err)
			}
			put(t, dir, "include/snesrecomp/game/generated_support.h", "typedef struct CpuState CpuState;\ntypedef unsigned RecompReturn;\ntypedef unsigned uint32;\n")
			sources := map[string]string{
				"bank00_v2.c": include + function("first", "1") + function("second", "2") + function("rest", "first(cpu) + third(cpu)"),
				"bank01_v2.c": include + function("third", "3") + function("fourth", "4"),
			}
			sources["bank00_v2.c"] = strings.Replace(sources["bank00_v2.c"], include, include+"RecompReturn third(CpuState *cpu);\n", 1)
			// split makes the sources of a program and of its pages in a folder.
			split := func(folder, partition string) string {
				t.Helper()
				src, out := path(folder+"-src"), path(folder)
				for _, d := range []string{src, out} {
					if err := os.Mkdir(d, 0o755); err != nil {
						t.Fatal(err)
					}
					for name, text := range sources {
						put(t, d, name, text)
					}
				}
				put(t, dir, folder+".partition", partition)
				manifest := path(folder + ".json")
				if err := run([]string{"code-pages", "split", "--full", src, "--resident", src, "--output", out, "--partition", path(folder + ".partition"), "--manifest", manifest}); err != nil {
					t.Fatal(err)
				}
				for _, source := range glob(t, out+"/*.c") {
					// Pages are linked without the compiler, so their objects have code.
					args := []string{"-c", source, "-o", strings.TrimSuffix(source, ".c") + ".o"}
					if name == "LTO" && strings.HasPrefix(filepath.Base(source), "snesds_code_page_") {
						args = append([]string{"-fno-lto"}, args...)
					}
					compiler(args...)
				}
				return manifest
			}
			put(t, dir, "main.c", "typedef struct CpuState CpuState;\nunsigned rest(CpuState *), fourth(CpuState *);\n"+
				"unsigned SnesDs_CodeInvoke(CpuState *cpu, unsigned page, unsigned entry) { return page * 2 + entry; }\nint _start(void) { return rest(0) + fourth(0); }\n")
			link := func(program string, objects ...string) string {
				compiler(append([]string{"-Wl,-Ttext=0x02000000", "-Wl,--gc-sections", "-Wl,-u,first,-u,third", path("main.c"), "-o", path(program)}, objects...)...)
				return path(program)
			}
			pages := func(manifest, objects, program string) error {
				return run([]string{"code-pages", "link", "--manifest", manifest, "--objects", objects, "--resident-elf", program, "--output", filepath.Join(t.TempDir(), "pages"),
					"--capacity", "1024", "--origin", "0x02300000"})
			}
			one, again, other := split("one", `[["first"],["third"]]`), split("again", `[["first"],["third"]]`), split("other", `[["third"],["first"]]`)
			program := link("one.elf", path("one/bank00_v2.o"), path("one/bank01_v2.o"))
			for _, tc := range []struct {
				name, manifest, objects, program string
				ok                               bool
			}{
				{"the same split", one, "one", program, true},
				{"the same split once more", again, "again", program, true},
				{"pages with other numbers", other, "other", program, false},
				{"a file of the program from before", other, "other", link("mixed.elf", path("other/bank00_v2.o"), path("one/bank01_v2.o")), false},
				{"one file of the program is not used", one, "one", link("part.elf", "-Wl,--defsym=rest=0,--defsym=first=0", path("one/bank01_v2.o")), true},
				{"no split", one, "one", link("whole.elf", path("one-src/bank00_v2.c"), path("one-src/bank01_v2.c")), false},
			} {
				if err := pages(tc.manifest, path(tc.objects), tc.program); (err == nil) != tc.ok || err != nil && !strings.Contains(err.Error(), "page numbers of another code-pages split") {
					t.Errorf("%s: %v", tc.name, err)
				}
			}
		})
	}
}

// The name of a split stands for the numbers of its pages and for their code. A
// program made from another ROM can have the same numbers.
func TestNameOfTheSplit(t *testing.T) {
	function := func(name, result string) string {
		return "RecompReturn " + name + `(CpuState *cpu) {
  uint32 _entry_context = sr_function_enter(cpu, 1);
  uint16 _entry_s = (uint16)_entry_context;
  uint8 _hrv = (uint8)(_entry_context >> 16);
  if (can_run(cpu)) {
    RecompReturn _r = native(cpu);
    RecompStackPop();
    return cpu_finish_hle_return(cpu, _r, _entry_s, _hrv);
  }
  return ` + result + ";\n}\n"
	}
	split := func(first, partition string) string {
		t.Helper()
		const include = "#include \"snesrecomp/game/generated_support.h\"\n"
		src, out := t.TempDir(), t.TempDir()
		for _, dir := range []string{src, out} {
			put(t, dir, "bank00_v2.c", include+function("first", first)+function("third", "3"))
			put(t, dir, "bank01_v2.c", include+function("second", "2"))
		}
		manifest := filepath.Join(out, "manifest.json")
		if err := run([]string{"code-pages", "split", "--full", src, "--resident", src, "--output", out, "--partition", put(t, out, "groups.json", partition), "--manifest", manifest,
			"--native-first", put(t, out, "native.txt", "first second third")}); err != nil {
			t.Fatal(err)
		}
		var plan []pageDef
		if err := loadJSON(manifest, &plan); err != nil || len(plan) != 1 || plan[0].Split == "" {
			t.Fatalf("%v, %v", plan, err)
		}
		return plan[0].Split
	}
	const order = `[["first","second","third"]]`
	name := split("1", order)
	if again := split("1", order); again != name {
		t.Errorf("%s and %s for the same split", name, again)
	}
	if split("5", order) == name {
		t.Error("other code has the same name")
	}
	// These pages have the same sources as the first, and other numbers.
	if split("1", `[["first","third","second"]]`) == name {
		t.Error("other numbers have the same name")
	}
}

// A plan counts what code-pages link makes of a page at most: the header, a word
// of the directory and the code from one word to another for each entry, and the
// mark at the end.
func TestPagePlan(t *testing.T) {
	p := newHeapPort(t)
	p.link(4096, runtimeHeap(4096))
	p.write("resident.elf", contents(t, p.path(portELF)))
	names := []string{"ResetHandler_M1X1", "NmiHandler_M1X1", "IrqHandler_M1X1", "One", "Two", "Three", "Four"}
	program, generated := ".thumb\n", ""
	for i, name := range names {
		// 10, 14, ... bytes, which the linker rounds up to a word.
		program += fmt.Sprintf(".balign 4\n.global %[1]s\n.type %[1]s, %%function\n%[1]s: .space %[2]d\n.size %[1]s, %[2]d\n", name, 10+4*i)
		generated += fmt.Sprintf("RecompReturn %s(CpuState *cpu) {\n}\n", name)
	}
	p.add(program)
	p.write("full/bank00_v2.c", generated)
	paged := names[3:]
	image := func(from, to int) int {
		var entries, objects []string
		for i := from; i < to; i++ {
			name := paged[i]
			p.assemblePage(name, fmt.Sprintf(".thumb\n.balign 4\n.global %[1]s\n.thumb_func\n%[1]s: .space %[2]d\n", name, 10+4*(i+3)))
			entries, objects = append(entries, strconv.Quote(name)), append(objects, strconv.Quote(name+".o"))
		}
		p.write("page.json", fmt.Sprintf(`[{"entries": [%s], "objects": [%s]}]`, strings.Join(entries, ","), strings.Join(objects, ",")))
		os.RemoveAll(p.path("pages"))
		if out, err := p.tool("code-pages", "link", "--manifest", "page.json", "--objects", ".", "--resident-elf", "resident.elf", "--output", "pages", "--capacity", "512",
			"--origin", fmt.Sprintf("%#x", portHigh)); err != nil {
			t.Fatalf("%v\n%s", err, out)
		}
		return len(contents(t, p.path("pages/p0000-s0.bin")))
	}
	plan := func(args ...string) ([][]string, string) {
		out, err := p.tool(append([]string{"code-pages", "plan", "--full", "full", "--reference-elf", portELF, "--output", "plan.json"}, args...)...)
		if err != nil {
			return nil, out
		}
		pages, _, err := readPartition(p.path("plan.json"))
		if err != nil {
			t.Fatal(err)
		}
		return pages, out
	}
	number := func(n int) string { return strconv.Itoa(n) }
	all, half, last := image(0, 4), max(image(0, 2), image(2, 4)), image(3, 4)
	for _, tc := range []struct {
		target int
		pages  int
		want   string
	}{
		{all, 1, ""}, {all - 1, 2, ""}, {half, 2, ""}, {half - 1, 3, ""}, {last, 4, ""}, {last - 1, 0, "Four exceeds the page target"},
		{pageHeader + pageMark, 0, "page target must be larger"},
	} {
		pages, out := plan("--capacity", "512", "--target-bytes", number(tc.target))
		if len(pages) != tc.pages || !strings.Contains(out, tc.want) {
			t.Errorf("for %d bytes: %q\n%s", tc.target, pages, out)
		}
	}
	// A seed may fill the slot.
	p.write("seed.json", `[["One", "Two", "Three", "Four"]]`)
	if pages, out := plan("--capacity", number(all), "--target-bytes", number(last), "--seed", "seed.json"); len(pages) != 1 {
		t.Errorf("a seed as large as the slot: %q\n%s", pages, out)
	}
	if pages, out := plan("--capacity", number(all-1), "--target-bytes", number(last), "--seed", "seed.json"); pages != nil || !strings.Contains(out, "seed page exceeds the slot") {
		t.Errorf("a seed larger than the slot: %q\n%s", pages, out)
	}
}

func glob(t *testing.T, pattern string) []string {
	t.Helper()
	files, err := filepath.Glob(pattern)
	if err != nil || len(files) == 0 {
		t.Fatal(err, pattern)
	}
	return files
}
