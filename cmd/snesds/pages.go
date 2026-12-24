package main

import (
	"bytes"
	"encoding/json"
	"flag"
	"fmt"
	"path/filepath"
	"regexp"
	"slices"
	"strconv"
	"strings"

	"github.com/DerrickGold/snesrecomp-nds/armelf"
)

func elfReport(args []string) error {
	f := flag.NewFlagSet("arm-elf", flag.ContinueOnError)
	no := f.Bool("no-relocs", false, "only list symbols")
	if err := parse(f, args, 1); err != nil {
		return err
	}
	image, err := armelf.Read(f.Arg(0), !*no)
	if err != nil {
		return err
	}
	return emitJSON("", image)
}

const pageEntry = "SnesDs_CodeBody_"
const (
	pageHeader = 12
	pageMark   = 4 // at the end: imageMark
)

var generatedBody = regexp.MustCompile(`(?ms)^RecompReturn ([A-Za-z_]\w*)\(CpuState \*cpu\) \{\n.*?^\}`)
var cToken = regexp.MustCompile(`(?s)/\*.*?\*/|//[^\n]*|"(?:\\.|[^"\\])*"|\b[A-Za-z_]\w*\b`)

type bodyRef struct {
	Name  string `json:"name"`
	File  string `json:"file"`
	Start int    `json:"start"`
	End   int    `json:"end"`
}
type banks struct {
	text    map[string]string
	prefix  map[string]string
	byName  map[string]bodyRef
	entries []bodyRef
}

func (b banks) body(name string) string { m := b.byName[name]; return b.text[m.File][m.Start:m.End] }
func readBanks(dir string) (banks, error) {
	b := banks{map[string]string{}, map[string]string{}, map[string]bodyRef{}, []bodyRef{}}
	files, err := readDirFiles(dir, "bank*_v2.c")
	if err != nil {
		return b, err
	}
	for _, path := range files {
		text, err := read(path)
		if err != nil {
			return b, err
		}
		file := filepath.Base(path)
		b.text[file] = text
		for _, m := range generatedBody.FindAllStringSubmatchIndex(text, -1) {
			name := text[m[2]:m[3]]
			if _, exists := b.byName[name]; exists {
				return b, fmt.Errorf("duplicate generated definition %s", name)
			}
			if _, ok := b.prefix[file]; !ok {
				b.prefix[file] = text[:m[0]]
			}
			entry := bodyRef{name, file, m[0], m[1]}
			b.byName[name] = entry
			b.entries = append(b.entries, entry)
		}
	}
	return b, nil
}

func readPartition(path string) ([][]string, set, error) {
	var pages [][]string
	if err := loadJSON(path, &pages); err != nil {
		return nil, nil, err
	}
	if len(pages) == 0 {
		return nil, nil, fmt.Errorf("partition must contain at least one page")
	}
	seen := set{}
	for i, page := range pages {
		if len(page) == 0 {
			return nil, nil, fmt.Errorf("page %d must contain at least one entry", i)
		}
		for _, name := range page {
			if name == "" || seen[name] {
				return nil, nil, fmt.Errorf("invalid or duplicate partition entry %q on page %d", name, i)
			}
			seen[name] = true
		}
	}
	return pages, seen, nil
}

func codePages(args []string) error {
	if len(args) == 0 {
		return fmt.Errorf("expected plan, split, link or index")
	}
	f := flag.NewFlagSet("code-pages "+args[0], flag.ContinueOnError)
	switch args[0] {
	case "index":
		full := f.String("full", "", "generated banks")
		out := f.String("output", "", "optional JSON index")
		if err := parse(f, args[1:], 0); err != nil {
			return err
		}
		if err := required(f, "full"); err != nil {
			return err
		}
		b, err := readBanks(*full)
		if err != nil {
			return err
		}
		return emitJSON(*out, b.entries)
	case "plan":
		return planPages(f, args[1:])
	case "split":
		return splitPages(f, args[1:])
	case "link":
		return linkPages(f, args[1:])
	}
	return fmt.Errorf("unknown code-pages command %q", args[0])
}

func planPages(f *flag.FlagSet, args []string) error {
	full := f.String("full", "", "generated banks")
	ref := f.String("reference-elf", "", "linked ARM9 image")
	out := f.String("output", "", "partition JSON")
	seed := f.String("seed", "", "initial groups")
	keep := repeated(f, "keep", "additional resident entry")
	capacity := f.Int("capacity", 0, "slot size")
	target := f.Int("target-bytes", 0, "maximum estimated page size")
	if err := parse(f, args, 0); err != nil {
		return err
	}
	if err := required(f, "full", "reference-elf", "output"); err != nil {
		return err
	}
	if *target <= pageHeader+pageMark || *target > *capacity {
		return fmt.Errorf("page target must be larger than the header and at most slot capacity")
	}
	b, err := readBanks(*full)
	if err != nil {
		return err
	}
	if len(b.entries) == 0 {
		return fmt.Errorf("no generated entries found in %s", *full)
	}
	image, err := armelf.Read(*ref, false)
	if err != nil {
		return err
	}
	costs := map[string]int{}
	for _, s := range image.Symbols {
		if s.Kind == 2 && s.Size != 0 {
			costs[s.Name] = 4 + ((int(s.Size) + 3) &^ 3)
		}
	}
	var missing []string
	for _, e := range b.entries {
		if costs[e.Name] == 0 {
			missing = append(missing, e.Name)
		}
	}
	if len(missing) > 0 {
		return fmt.Errorf("%d generated entries missing from reference ELF, including %s", len(missing), slices.Min(missing))
	}
	resident := set{"ResetHandler_M1X1": true, "NmiHandler_M1X1": true, "IrqHandler_M1X1": true}
	for _, s := range *keep {
		resident[s] = true
	}
	for _, s := range sortedKeys(resident) {
		if _, ok := b.byName[s]; !ok {
			return fmt.Errorf("unknown resident entry %s", s)
		}
	}
	var pages [][]string
	var seeded set
	if *seed != "" {
		pages, seeded, err = readPartition(*seed)
		if err != nil {
			return err
		}
		for _, page := range pages {
			used := pageHeader + pageMark
			for _, s := range page {
				if _, ok := b.byName[s]; !ok || resident[s] {
					return fmt.Errorf("invalid seeded entry %s", s)
				}
				used += costs[s]
			}
			if used > *capacity {
				return fmt.Errorf("seed page exceeds the slot estimate: %s", page[0])
			}
		}
	}
	used := pageHeader + pageMark
	previous := ""
	var group []string
	for _, e := range b.entries {
		if resident[e.Name] || seeded[e.Name] {
			continue
		}
		size := costs[e.Name]
		if size+pageHeader+pageMark > *target {
			return fmt.Errorf("%s exceeds the page target estimate", e.Name)
		}
		if len(group) > 0 && (used+size > *target || previous != e.File) {
			pages = append(pages, group)
			group = nil
			used = pageHeader + pageMark
		}
		used += size
		previous = e.File
		group = append(group, e.Name)
	}
	if len(group) > 0 {
		pages = append(pages, group)
	}
	if len(pages) == 0 {
		return fmt.Errorf("no generated entries selected for paging")
	}
	if err := emitJSON(*out, pages); err != nil {
		return err
	}
	fmt.Printf("%d pages, %d pageable entries, %d resident entries\n", len(pages), len(b.entries)-len(resident), len(resident))
	return nil
}

type pageDef struct {
	Entries   []string `json:"entries"`
	Objects   []string `json:"objects"`
	Fallbacks []string `json:"fallbacks,omitempty"`
	// Split is a symbol that only the program of the same split has.
	Split string `json:"split,omitempty"`
}

type sceneKey uint16

func (k *sceneKey) UnmarshalJSON(data []byte) error {
	// A null endpoint must not silently select key zero.
	n, err := strconv.ParseUint(string(data), 10, 16)
	if err != nil {
		return fmt.Errorf("invalid scene key %s, expected an integer from 0 to 65535", data)
	}
	*k = sceneKey(n)
	return nil
}

type scene struct {
	Name      string       `json:"name,omitempty"`
	Keys      []sceneKey   `json:"keys,omitempty"`
	KeyRanges [][]sceneKey `json:"key_ranges,omitempty"`
	Entries   []string     `json:"entries"`
}

func (s *scene) UnmarshalJSON(data []byte) error {
	// Reject obsolete or misspelled selectors instead of losing a fallback.
	type fields scene
	d := json.NewDecoder(bytes.NewReader(data))
	d.DisallowUnknownFields()
	return d.Decode((*fields)(s))
}

func sceneRoutes(scenes []scene, plan [][]string) (string, error) {
	if len(plan) >= 256 {
		return "", fmt.Errorf("scene routing supports up to 255 canonical pages")
	}
	loc := map[string]int{}
	for page, names := range plan {
		if len(names) > 256 {
			return "", fmt.Errorf("scene routing supports up to 256 entries per page")
		}
		for i, name := range names {
			loc[name] = page<<8 | i
		}
	}
	type keyRange struct {
		first, last sceneKey
		index       int
	}
	var ranges []keyRange
	keys := map[sceneKey]bool{}
	var w strings.Builder
	w.WriteString("/* Generated from the overlay manifest. */\n")
	for i, s := range scenes {
		if len(s.Keys) == 0 && len(s.KeyRanges) == 0 {
			return "", fmt.Errorf("scene %d needs keys or key_ranges", i)
		}
		for _, key := range s.Keys {
			if keys[key] {
				return "", fmt.Errorf("repeated scene key %d", key)
			}
			keys[key] = true
		}
		for _, pair := range s.KeyRanges {
			if len(pair) != 2 || pair[0] > pair[1] {
				return "", fmt.Errorf("scene %d has invalid key range %v, expected [first, last]", i, pair)
			}
			ranges = append(ranges, keyRange{pair[0], pair[1], i})
		}
		seen := set{}
		if len(s.Entries) == 0 {
			return "", fmt.Errorf("empty scene %d", i)
		}
		for _, name := range s.Entries {
			if _, ok := loc[name]; !ok || seen[name] {
				return "", fmt.Errorf("invalid scene entry %s", name)
			}
			seen[name] = true
		}
		slices.SortFunc(s.Entries, func(a, b string) int { return loc[a] - loc[b] })
		fmt.Fprintf(&w, "static const uint16_t kSceneRoutes%d[] = {\n", i)
		for _, name := range s.Entries {
			fmt.Fprintf(&w, "    0x%04xu,\n", loc[name])
		}
		w.WriteString("};\n")
	}
	w.WriteString("static const SnesDsScene kScenes[] = {\n")
	for i, s := range scenes {
		fmt.Fprintf(&w, "    {%du, kSceneRoutes%d, %du},\n", i+len(plan), i, len(s.Entries))
	}
	w.WriteString("};\nstatic const SnesDsScene *SceneForKey(unsigned key)\n{\n    switch (key) {\n")
	for i, s := range scenes {
		for _, k := range s.Keys {
			fmt.Fprintf(&w, "    case 0x%04x:\n", k)
		}
		if len(s.Keys) > 0 {
			fmt.Fprintf(&w, "        return &kScenes[%d];\n", i)
		}
	}
	w.WriteString("    default:\n")
	// Exact keys above override ranges. Reject ambiguous fallbacks regardless
	// of manifest order. Unsigned subtraction also rejects keys below first.
	slices.SortFunc(ranges, func(a, b keyRange) int { return int(a.first) - int(b.first) })
	for i, r := range ranges {
		if i > 0 && ranges[i-1].last >= r.first {
			return "", fmt.Errorf("overlapping key ranges for scenes %d and %d at key %d", ranges[i-1].index, r.index, r.first)
		}
		fmt.Fprintf(&w, "        if (key - 0x%04xu <= 0x%04xu) return &kScenes[%d];\n", r.first, r.last-r.first, r.index)
	}
	w.WriteString("        return NULL;\n    }\n}\n")
	return w.String(), nil
}
