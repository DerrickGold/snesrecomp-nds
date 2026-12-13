package main

import (
	"bytes"
	"encoding/binary"
	"encoding/json"
	"path/filepath"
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
	if err := binary.Write(&image, le, []uint32{pageMagic, 2, origin, 21, 23 | fallbackFlag, 0x47704770}); err != nil {
		t.Fatal(err)
	}
	check := func(data []byte, cap int) error {
		return validateImage("page", data, []string{"a", "b"}, set{"b": true}, origin, cap)
	}
	if err := check(image.Bytes(), 24); err != nil {
		t.Fatal(err)
	}
	if check(image.Bytes(), 23) == nil || check(image.Bytes()[:8], 24) == nil {
		t.Fatal("ignored capacity or truncation")
	}
	for _, entry := range []uint32{23, 22 | fallbackFlag, 19 | fallbackFlag, 25 | fallbackFlag} {
		le.PutUint32(image.Bytes()[16:], entry)
		if check(image.Bytes(), 24) == nil {
			t.Fatalf("invalid Thumb entry %#x", entry)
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
