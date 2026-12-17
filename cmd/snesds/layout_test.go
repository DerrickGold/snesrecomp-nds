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

func TestLayoutTransferHints(t *testing.T) {
	// Blocks 0 and 1 have the same start PC. Only block 0 is in the loop.
	// The caller enters with M1X1 and can change both widths before the call.
	for _, tc := range []struct {
		name, ref string
		want      [4]int // M0X0, M0X1, M1X0, M1X1
	}{
		{"call inside first block", `{"kind":"call","from":14,"to":20,"from_block":0,"target_m":0,"target_x":0}`, [4]int{8, 2, 2, 2}},
		{"outside loop at same PC", `{"kind":"external_successor","from":10,"to":20,"from_block":1,"target_m":1,"target_x":0}`, [4]int{1, 1, 4, 1}},
		{"only block known", `{"kind":"call","from":14,"to":20,"from_block":0}`, [4]int{2, 2, 2, 8}},
		{"only width known", `{"kind":"call","from":10,"to":20,"target_m":0,"target_x":1}`, [4]int{2, 8, 2, 2}},
		{"legacy non-leading call", `{"kind":"call","from":14,"to":20}`, [4]int{1, 1, 1, 4}},
		{"legacy loop PC", `{"kind":"call","from":10,"to":20}`, [4]int{2, 2, 2, 8}},
		{"invalid block and partial width", `{"kind":"call","from":10,"to":20,"from_block":-1,"target_m":0}`, [4]int{2, 2, 2, 8}},
		{"past end and invalid width", `{"kind":"call","from":14,"to":20,"from_block":2,"target_m":0,"target_x":2}`, [4]int{1, 1, 1, 4}},
		{"negative width", `{"kind":"call","from":14,"to":20,"from_block":0,"target_m":-1,"target_x":0}`, [4]int{2, 2, 2, 8}},
	} {
		t.Run(tc.name, func(t *testing.T) {
			var caller routine
			src := `{"symbol":"caller","pc":10,"m":1,"x":1,"inventory":{
				"blocks":[{"pc":10},{"pc":10}],"loops":[{"blocks":[-1,0,2]}],
				"references":[` + tc.ref + `]}}`
			if err := json.Unmarshal([]byte(src), &caller); err != nil {
				t.Fatal(err)
			}
			graph := []routine{caller}
			sizes := map[string]int{"caller": 20}
			want := weights{}
			for i, name := range []string{"w00", "w01", "w10", "w11"} {
				graph = append(graph, routine{Symbol: name, PC: 20, M: i >> 1, X: i & 1})
				sizes[name] = 20
				want[keyPair("caller", name)] = tc.want[i]
			}
			if got := links(graph, sizes, nil); !maps.Equal(got, want) {
				t.Fatalf("got %v, want %v", got, want)
			}
		})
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
