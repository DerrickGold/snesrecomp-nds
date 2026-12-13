package main

import (
	"cmp"
	"flag"
	"fmt"
	"os"
	"path/filepath"
	"regexp"
	"slices"
	"sort"
	"strings"
)

// The runner writes a raw bitmap with one bit per ARM9 halfword. The
// expanded 32 MiB window is the only one that uses the 0x0C alias.
type coverageWindow struct {
	base, size int
}

func bitmapWindow(bytes int) (coverageWindow, error) {
	size := bytes * 16
	switch size {
	case 4 << 20, 8 << 20, 16 << 20:
		return coverageWindow{0x02000000, size}, nil
	case 32 << 20:
		return coverageWindow{0x0c000000, size}, nil
	default:
		return coverageWindow{}, fmt.Errorf("invalid coverage bitmap size %d bytes, expected a full 4, 8, 16 or 32 MiB capture", bytes)
	}
}

func coverageRuns(args []string) ([]coverageRun, coverageWindow, error) {
	var runs []coverageRun
	var window coverageWindow
	seen := set{}
	for _, arg := range args {
		name, path, ok := strings.Cut(arg, "=")
		if !ok || name == "" || path == "" || seen[name] {
			return nil, window, fmt.Errorf("expected unique NAME=FILE, got %q", arg)
		}
		seen[name] = true
		b, err := os.ReadFile(path)
		if err != nil {
			return nil, window, err
		}
		w, err := bitmapWindow(len(b))
		if err != nil {
			return nil, window, fmt.Errorf("%s: %w", path, err)
		}
		if len(runs) > 0 && window != w {
			return nil, window, fmt.Errorf("coverage %s is for %d MiB, expected %d MiB for all runs", name, w.size>>20, window.size>>20)
		}
		window = w
		runs = append(runs, coverageRun{name: name, data: b, sizes: map[string]int{}})
	}
	return runs, window, nil
}

// Only main RAM is tracked. Ignore ITCM and data symbols, but never
// silently report an empty image when the ELF uses a different layout.
func (w coverageWindow) functions(symbols []function) ([]function, error) {
	var out []function
	for _, s := range symbols {
		addr := s.addr &^ 1
		if s.size == 0 || !strings.Contains("tTwW", s.kind) || addr < w.base || addr >= w.base+w.size {
			continue
		}
		if s.size > w.base+w.size-addr {
			return nil, fmt.Errorf("%s extends past the %d MiB coverage window", s.name, w.size>>20)
		}
		out = append(out, s)
	}
	if len(out) == 0 {
		return nil, fmt.Errorf("no sized code symbols in the %d MiB coverage window [%#x, %#x). Check that the ELF and captures come from the same build", w.size>>20, w.base, w.base+w.size)
	}
	return out, nil
}

// functions has already checked that the entire range lies in the bitmap.
func (w coverageWindow) lastHit(data []byte, s function) int {
	start := (s.addr &^ 1) - w.base
	for off := (s.size - 1) &^ 1; off >= 0; off -= 2 {
		addr := start + off
		if data[addr>>4]&(1<<((addr>>1)&7)) != 0 {
			return off
		}
	}
	return -1
}

type coverageRun struct {
	name   string
	data   []byte
	sizes  map[string]int
	needed int
}
type coldSymbol struct {
	size              int
	name, origin, obj string
}

// The linker can put several functions in .text, or add prefixes such as
// .text.startup. Use the linked address to identify the input section.
// Long section names put the address and size on the following line.
func coverageObjects(path string, funcs []function) (map[int]string, error) {
	text, err := read(path)
	if err != nil {
		return nil, err
	}
	type section struct {
		start, end int
		obj        string
	}
	var sections []section
	line := regexp.MustCompile(`(?m)^[ \t]*\.(?:text|itcm|init|fini|crt0|gnu\.linkonce\.t)(?:\.\S+)?[ \t]*(?:\n[ \t]+)?0x([[:xdigit:]]+)[ \t]+0x([[:xdigit:]]+)[ \t]+([^\n]+?\.o\)?)[ \t]*$`)
	for _, m := range line.FindAllStringSubmatch(text, -1) {
		start, err := hexNum(m[1])
		if err != nil {
			return nil, err
		}
		size, err := hexNum(m[2])
		if err != nil {
			return nil, err
		}
		if start != 0 && size != 0 {
			sections = append(sections, section{start, start + size, m[3]})
		}
	}
	slices.SortFunc(sections, func(a, b section) int { return cmp.Compare(a.start, b.start) })
	objects := map[int]string{}
	for _, s := range funcs {
		addr := s.addr &^ 1
		i := sort.Search(len(sections), func(i int) bool { return sections[i].start > addr }) - 1
		if i >= 0 && addr < sections[i].end {
			objects[s.addr] = sections[i].obj
		}
	}
	return objects, nil
}

func gateNames(dir string) (set, error) {
	files, err := readDirFiles(dir, "*.c")
	if err != nil {
		return nil, err
	}
	out := set{}
	for _, path := range files {
		text, err := read(path)
		if err != nil {
			return nil, err
		}
		for _, m := range generatedBody.FindAllStringSubmatch(text, -1) {
			if strings.HasPrefix(m[1], "bank_") && strings.Contains(m[0], "cpu_finish_hle_return") {
				out[m[1]] = true
			}
		}
	}
	return out, nil
}

var bankObject = regexp.MustCompile(`(?:^|[/(])(?:bank[[:xdigit:]]{2}(?:_part[[:xdigit:]]+)?_v2|dispatch_v2|compact_v2)\.o\)?$`)

func generatedSymbol(name, obj string) bool {
	return strings.HasPrefix(name, "bank_") || bankObject.MatchString(obj)
}

// A map entry looks like path/libname.a(member.o). A core that also
// contains generated objects identifies itself even outside a build shell.
func archiveName(obj string) string {
	archive, _, ok := strings.Cut(obj, "(")
	if !ok || !strings.HasSuffix(archive, ".a") {
		return ""
	}
	return filepath.Base(archive)
}

func coreArchives(funcs []function, objects map[int]string, explicit []string) set {
	cores := set{}
	if env := os.Getenv("SNESDS_CORE_LIB"); len(explicit) == 0 && env != "" {
		explicit = []string{env}
	}
	for _, path := range explicit {
		cores[filepath.Base(path)] = true
	}
	for _, s := range funcs {
		obj := objects[s.addr]
		if lib := archiveName(obj); lib != "" && generatedSymbol(s.name, obj) {
			cores[lib] = true
		}
	}
	return cores
}

func coverageOrigin(name, obj string, cores set) string {
	switch {
	case generatedSymbol(name, obj):
		return "generated"
	case cores[archiveName(obj)]:
		return "native"
	case strings.HasPrefix(obj, "build/game/") || strings.Contains(obj, "/build/game/"):
		return "ds"
	case obj != "":
		return "lib"
	default:
		return "other"
	}
}

func kb(n int) string {
	if n > 0 && n < 512 {
		return fmt.Sprintf("%8d B", n)
	}
	return fmt.Sprintf("%7.0f KB", float64(n)/1024)
}

func shortKB(n int) string { return strings.TrimSpace(kb(n)) }

func coverageReport(args []string) error {
	f := flag.NewFlagSet("coverage-report", flag.ContinueOnError)
	libraries := repeated(f, "core-lib", "game core archive (repeatable, defaults to SNESDS_CORE_LIB)")
	if err := parse(f, args, -1); err != nil {
		return err
	}
	args = f.Args()
	if len(args) < 4 {
		return fmt.Errorf("coverage-report expects ELF MAP GEN_DIR NAME=FILE.cov...")
	}
	runs, window, err := coverageRuns(args[3:])
	if err != nil {
		return err
	}
	text, err := output("arm-none-eabi-nm", "-S", "--defined-only", args[0])
	if err != nil {
		return err
	}
	funcs, err := parseSymbols(text)
	if err != nil {
		return err
	}
	funcs, err = window.functions(funcs)
	if err != nil {
		return err
	}
	objects, err := coverageObjects(args[1], funcs)
	if err != nil {
		return err
	}
	gates, err := gateNames(args[2])
	if err != nil {
		return err
	}
	cores := coreArchives(funcs, objects, *libraries)
	var groups []string
	members := map[string][]string{}
	for part := range strings.SplitSeq(os.Getenv("COV_GROUPS"), ";") {
		if part == "" {
			continue
		}
		group, list, ok := strings.Cut(part, ":")
		if !ok {
			return fmt.Errorf("invalid COV_GROUPS entry %q", part)
		}
		if _, exists := members[group]; !exists {
			groups = append(groups, group)
		}
		members[group] = strings.Split(list, ",")
	}
	total, anyRun, allRun := map[string]int{}, map[string]int{}, map[string]int{}
	union, core := 0, 0
	only := map[string]int{}
	never, gateOnly, body, regular := 0, 0, 0, 0
	var cold []coldSymbol
	for _, s := range funcs {
		obj := objects[s.addr]
		origin := coverageOrigin(s.name, obj, cores)
		gate := gates[s.name] && origin == "generated"
		threshold := max(64, s.size/8)
		total[origin] += s.size
		hits, furthest := 0, -1
		need := set{}
		for i := range runs {
			r := &runs[i]
			last := window.lastHit(r.data, s)
			if last < 0 {
				continue
			}
			r.sizes[origin] += s.size
			hits++
			furthest = max(furthest, last)
			if !gate || last >= threshold {
				need[r.name] = true
				r.needed += s.size
			}
		}
		if hits > 0 {
			anyRun[origin] += s.size
		}
		if hits == len(runs) {
			allRun[origin] += s.size
		}
		if origin == "generated" {
			switch {
			case !gate:
				if hits > 0 {
					regular += s.size
				}
			case hits == 0:
				never += s.size
			case furthest < threshold:
				gateOnly += s.size
			default:
				body += s.size
			}
		} else if hits == 0 {
			cold = append(cold, coldSymbol{s.size, s.name, origin, obj})
		}
		if len(need) == 0 {
			continue
		}
		union += s.size
		var hit []string
		for _, group := range groups {
			for _, name := range members[group] {
				if need[name] {
					hit = append(hit, group)
					break
				}
			}
		}
		if len(hit) > 1 {
			core += s.size
		} else if len(hit) == 1 {
			only[hit[0]] += s.size
		}
	}
	order := []string{"generated", "native", "ds", "lib", "other"}
	fmt.Printf("%-10s %10s %10s %10s %10s\n", "origin", "linked", "ran (any)", "ran (all)", "never")
	for _, origin := range append(order, "total") {
		for _, s := range []map[string]int{total, anyRun, allRun} {
			if origin != "total" {
				s["total"] += s[origin]
			}
		}
		fmt.Printf("%-10s %s %s %s %s\n", origin, kb(total[origin]), kb(anyRun[origin]), kb(allRun[origin]), kb(total[origin]-anyRun[origin]))
	}
	fmt.Printf("\ngenerated, gated: never entered %s; gate only %s; body ran %s\ngenerated, no gate: ran %s\n", kb(never), kb(gateOnly), kb(body), kb(regular))
	fmt.Println("\nper replay (functions entered):")
	for _, r := range runs {
		var line []string
		for _, o := range order {
			if r.sizes[o] > 0 {
				line = append(line, o+" "+shortKB(r.sizes[o]))
			}
		}
		fmt.Printf("  %-8s%s\n", r.name, strings.Join(line, " "))
	}
	fmt.Println("\nlargest never-run non-generated functions:")
	slices.SortFunc(cold, func(a, b coldSymbol) int {
		return cmp.Or(b.size-a.size, strings.Compare(b.name, a.name), strings.Compare(b.origin, a.origin))
	})
	for _, s := range cold[:min(25, len(cold))] {
		fmt.Printf("  %6d %-6s %s %s\n", s.size, s.origin, s.name, strings.TrimRight(s.obj[strings.LastIndexByte(s.obj, '(')+1:], ")"))
	}
	if len(groups) > 0 {
		fmt.Println("\noverlay model (gate-only generated functions as shims):")
		var parts []string
		for _, r := range runs {
			parts = append(parts, r.name+" "+shortKB(r.needed))
		}
		fmt.Printf("  union of all replays %s\n  per replay: %s\n  core (2+ groups) %s\n", shortKB(union), strings.Join(parts, ", "), shortKB(core))
		for _, g := range groups {
			fmt.Printf("  %-7s overlay %s  -> core + overlay %s\n", g, shortKB(only[g]), shortKB(core+only[g]))
		}
	}
	return nil
}
