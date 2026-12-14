package main

import (
	"encoding/json"
	"maps"
	"os"
	"path/filepath"
	"reflect"
	"slices"
	"strings"
	"testing"
)

func put(t *testing.T, dir, file, content string) string {
	t.Helper()
	path := filepath.Join(dir, file)
	if err := os.MkdirAll(filepath.Dir(path), 0755); err != nil {
		t.Fatal(err)
	}
	if err := write(path, content); err != nil {
		t.Fatal(err)
	}
	return path
}

func contents(t *testing.T, path string) string {
	t.Helper()
	s, err := read(path)
	if err != nil {
		t.Fatal(err)
	}
	return s
}

func TestPlatformSourceScope(t *testing.T) {
	for _, marker := range []string{".git/config", ".git"} {
		t.Run(marker, func(t *testing.T) {
			root := t.TempDir()
			put(t, root, marker, "ExampleGame")
			put(t, root, "build/log.txt", "ExampleGame")
			put(t, root, "README.md", "See [ExampleGame](https://example.org/ExampleGame)")
			put(t, root, "docs/PORTING.md", "ExampleGame")
			put(t, root, "arm9/main.c", "ExampleGame")
			link := filepath.Join(t.TempDir(), "platform")
			if err := os.Symlink(root, link); err != nil {
				t.Fatal(err)
			}
			var labels []string
			if err := sourceFiles(link, func(path, label string) error {
				labels = append(labels, filepath.ToSlash(label))
				return nil
			}); err != nil {
				t.Fatal(err)
			}
			if !slices.Equal(labels, []string{"platform/arm9/main.c"}) {
				t.Fatalf("visited %v", labels)
			}
		})
	}
}

func TestGraphAndDirectCalls(t *testing.T) {
	var graph []routine
	if err := json.Unmarshal([]byte(`[
        {"symbol":"a","pc":10,"m":0,"x":1,"inventory":{
            "blocks":[{"pc":10}],"loops":[{"blocks":[0]}],"references":[
            {"kind":"call","from":10,"to":20},
            {"kind":"external_successor","from":12,"to":30},
            {"kind":"load","from":10,"to":30}]}},
        {"symbol":"b","pc":20,"m":0,"x":1},
        {"symbol":"c","pc":20,"m":1,"x":1},
        {"symbol":"d","pc":30,"m":0,"x":1}]`), &graph); err != nil {
		t.Fatal(err)
	}
	got := links(graph, map[string]int{"a": 20, "b": 20, "c": 20, "d": 20}, []pair{{"a", "b"}, {"b", "a"}})
	if !maps.Equal(got, weights{{"a", "b"}: 16, {"a", "c"}: 2, {"a", "d"}: 4}) {
		t.Fatal(got)
	}
}

func TestAffinityAndNeighborOrder(t *testing.T) {
	sizes := map[string]int{"a": 12, "b": 12, "c": 12, "d": 12, "e": 12, "f": 12}
	calls := []pair{{"large", "a"}, {"large", "b"}, {"large", "a"}, {"large", "barrier"}, {"large", "d"}, {"other", "a"}, {"other", "b"}}
	if got := siblingLinks(calls, sizes); !maps.Equal(got, weights{{"a", "b"}: 2}) {
		t.Fatal(got)
	}
	groups := [][]string{{"a", "b"}, {"c", "d"}, {"e", "f"}}
	w := weights{{"b", "f"}: 10, {"b", "d"}: 6, {"d", "e"}: 3}
	got := orderNeighbors(groups, sizes, w)
	if !reflect.DeepEqual(got, [][]string{{"a", "b"}, {"f", "e"}, {"d", "c"}}) || groups[2][0] != "e" {
		t.Fatalf("order %v, input %v", got, groups)
	}
}

func TestClusterCapacityAndTies(t *testing.T) {
	sizes := map[string]int{"a": 5, "b": 5, "c": 5, "d": 5, "e": 5, "f": 5}
	w := weights{{"b", "c"}: 7, {"a", "b"}: 7, {"a", "c"}: 5, {"c", "d"}: 4, {"d", "e"}: 3, {"b", "e"}: 2, {"e", "f"}: 1}
	for range 10 {
		if got := clusters(sizes, w, 24); !reflect.DeepEqual(got, [][]string{{"a", "b", "c"}, {"d", "e"}}) {
			t.Fatal(got)
		}
	}
	if got := clusters(sizes, w, 12); len(got) != 0 {
		t.Fatalf("ignored alignment: %v", got)
	}
}

func TestResidentLayout(t *testing.T) {
	symbols := map[string]function{
		"a": {0x02000000, 32, "T", "a"}, "b": {0x02000c00, 16, "t", "b"},
		"fast": {0x01ff8000, 8, "t", "fast"}, "data": {0x02000040, 8, "D", "data"},
		"overlay": {0x02000060, 8, "T", "overlay"}, "large": {0x02000070, 4096, "T", "large"},
		"bad*": {0x02000080, 8, "T", "bad*"},
	}
	excluded := set{"overlay": true}
	asm := "02000000 <a>:\n"
	for _, name := range sortedKeys(symbols) {
		asm += "    0: fa bl 100 <" + name + ">\n"
	}
	asm += "02000c00 <b>:\n    2: fc b.n 200 <a+0x2>\n"
	groups := makeLayout(symbols, nil, asm, excluded, false)
	if !reflect.DeepEqual(groups, [][]string{{"a", "b"}}) || measure(groups, symbols)["nearby"] != 0 {
		t.Fatal(groups)
	}
	// A large caller can suggest related callees without joining their group.
	asm = "02000070 <large>:\n    0: fa bl 100 <a>\n    4: fa bl 200 <b>\n"
	if got := makeLayout(symbols, nil, asm, excluded, true); !reflect.DeepEqual(got, groups) {
		t.Fatal(got)
	}
	if got := makeLayout(symbols, nil, asm, excluded, false); len(got) != 0 {
		t.Fatal(got)
	}

	root, sdk := t.TempDir(), t.TempDir()
	const marker = "%:getenv(BLOCKSDS /sys/crts/ds_arm9.ld)"
	const wildcard = "        *(EXCLUDE_FILE(*.itcm* *.twl*) .text.*)"
	spec := put(t, root, "arm9/ds_arm9_4mb.specs", marker)
	script := put(t, sdk, "sys/crts/ds_arm9.ld", wildcard+wildcard)
	if err := installLayout(root, sdk, groups); err == nil || contents(t, spec) != marker {
		t.Fatal("accepted ambiguous linker wildcard")
	}
	put(t, sdk, "sys/crts/ds_arm9.ld", wildcard)
	if err := installLayout(root, sdk, groups); err != nil {
		t.Fatal(err)
	}
	if contents(t, script) != wildcard || !strings.Contains(contents(t, spec), "clustered.ld") {
		t.Fatal("unexpected linker script selection")
	}
	want := strings.Replace(wildcard, ".*)", ".a)\n", 1) + strings.Replace(wildcard, ".*)", ".b)\n", 1) + wildcard
	if got := contents(t, filepath.Join(root, "arm9/clustered.ld")); got != want {
		t.Fatal(got)
	}
	if err := installLayout(root, sdk, groups); err == nil {
		t.Fatal("replaced non-stock spec")
	}
}
