package main

import (
	"cmp"
	"flag"
	"fmt"
	"os"
	"path/filepath"
	"regexp"
	"slices"
	"strings"
)

// One index span of the four-way, 8 KiB ARM9 instruction cache.
const wayBytes = 64 * 32

type routine struct {
	Symbol    string
	PC, M, X  int
	Inventory struct {
		Blocks     []struct{ PC int }
		Loops      []struct{ Blocks []int }
		References []struct {
			From, To  int
			Kind      string
			FromBlock *int `json:"from_block"`
			TargetM   *int `json:"target_m"`
			TargetX   *int `json:"target_x"`
		}
	}
}
type pair struct{ a, b string }
type weights map[pair]int

func keyPair(a, b string) pair {
	if a > b {
		return pair{b, a}
	}
	return pair{a, b}
}

type function struct {
	addr, size int
	kind, name string
}

func parseSymbols(text string) ([]function, error) {
	var symbols []function
	for line := range strings.SplitSeq(text, "\n") {
		f := strings.Fields(line)
		if len(f) != 4 || len(f[2]) != 1 {
			continue
		}
		addr, err := hexNum(f[0])
		if err != nil {
			return nil, err
		}
		size, err := hexNum(f[1])
		if err != nil {
			return nil, err
		}
		symbols = append(symbols, function{addr, size, f[2], f[3]})
	}
	return symbols, nil
}

func readCalls(asm string, eligible map[string]int, external bool) []pair {
	header := regexp.MustCompile(`^\s*[a-fA-F0-9]+ <([^>]+)>:$`)
	branch := regexp.MustCompile(`\s(?:b|bl|blx)(?:\.n|\.w)?\s+[a-fA-F0-9x]+\s+<([^>]+)>`)
	var calls []pair
	current := ""
	for line := range strings.SplitSeq(asm, "\n") {
		if h := header.FindStringSubmatch(line); h != nil {
			current = h[1]
			if eligible[current] == 0 {
				current = ""
			}
			continue
		}
		if current == "" {
			continue
		}
		if e := branch.FindStringSubmatch(line); e != nil && (external || eligible[e[1]] != 0 && e[1] != current) {
			calls = append(calls, pair{current, e[1]})
		}
	}
	return calls
}

// Combine post-link transfers and edges hidden inside compact dispatch.
func links(inventory []routine, sizes map[string]int, calls []pair) weights {
	w := weights{}
	add := func(a, b string, n int) {
		if a != b && sizes[a] != 0 && sizes[b] != 0 {
			w[keyPair(a, b)] += n
		}
	}
	for _, c := range calls {
		add(c.a, c.b, 4)
	}
	targets := map[int][]int{}
	for i, r := range inventory {
		if sizes[r.Symbol] != 0 {
			targets[r.PC] = append(targets[r.PC], i)
		}
	}
	for _, r := range inventory {
		if sizes[r.Symbol] == 0 {
			continue
		}
		graph := r.Inventory
		loopBlock := make([]bool, len(graph.Blocks))
		loopPC := map[int]bool{}
		for _, loop := range graph.Loops {
			for _, i := range loop.Blocks {
				if i >= 0 && i < len(graph.Blocks) {
					loopBlock[i] = true
					loopPC[graph.Blocks[i].PC] = true
				}
			}
		}
		for _, ref := range graph.References {
			if ref.Kind != "call" && ref.Kind != "external_successor" {
				continue
			}
			// From is an instruction PC. Only the source block identifies
			// its loop when the call follows other instructions or the same
			// PC occurs in several decode contexts.
			inLoop := loopPC[ref.From]
			if b := ref.FromBlock; b != nil && *b >= 0 && *b < len(loopBlock) {
				inLoop = loopBlock[*b]
			}
			// Widths can change within a routine. Older reports lack these
			// hints, so retain their entry-width heuristic as a fallback.
			m, x := r.M, r.X
			if ref.TargetM != nil && ref.TargetX != nil && uint(*ref.TargetM) <= 1 && uint(*ref.TargetX) <= 1 {
				m, x = *ref.TargetM, *ref.TargetX
			}
			for _, i := range targets[ref.To] {
				dst := inventory[i]
				v := 1
				if m == dst.M && x == dst.X {
					v = 4
				}
				if inLoop {
					v *= 2
				}
				add(r.Symbol, dst.Symbol, v)
			}
		}
	}
	return w
}

// Each caller votes once per pair in a three-target neighborhood. A call
// outside the eligible set ends the neighborhood.
func siblingLinks(calls []pair, sizes map[string]int) weights {
	voted := map[string]map[pair]bool{}
	out := weights{}
	var recent []string
	prev := ""
	for _, c := range calls {
		if prev != c.a || sizes[c.b] == 0 {
			recent = nil
			prev = c.a
		}
		if sizes[c.b] == 0 {
			continue
		}
		if voted[c.a] == nil {
			voted[c.a] = map[pair]bool{}
		}
		for _, name := range recent {
			k := keyPair(name, c.b)
			if name != c.b && !voted[c.a][k] {
				voted[c.a][k] = true
				out[k]++
			}
		}
		recent = append(recent, c.b)
		if len(recent) > 3 {
			recent = recent[1:]
		}
	}
	return out
}

func reversed(v []string) []string { r := slices.Clone(v); slices.Reverse(r); return r }
func aligned(n int) int            { return (n + 3) &^ 3 }

// Greedy path cover. Interior vertices cannot join another chain.
func clusters(sizes map[string]int, w weights, capacity int) [][]string {
	type chain struct {
		names []string
		size  int
	}
	ends := map[string]*chain{}
	var keys []pair
	for k, n := range w {
		if n >= 2 {
			keys = append(keys, k)
		}
	}
	slices.SortFunc(keys, func(l, r pair) int { return cmp.Or(w[r]-w[l], strings.Compare(l.a, r.a), strings.Compare(l.b, r.b)) })
	for _, k := range keys {
		for _, name := range []string{k.a, k.b} {
			if _, ok := ends[name]; !ok {
				ends[name] = &chain{[]string{name}, aligned(sizes[name])}
			}
		}
		a, b := ends[k.a], ends[k.b]
		if a == nil || b == nil || a == b || a.size+b.size > capacity {
			continue
		}
		u, v := a.names, b.names
		if u[len(u)-1] != k.a {
			u = reversed(u)
		}
		if v[0] != k.b {
			v = reversed(v)
		}
		row := slices.Concat(u, v)
		ends[k.a], ends[k.b] = nil, nil
		joined := &chain{row, a.size + b.size}
		ends[row[0]], ends[row[len(row)-1]] = joined, joined
	}
	var out [][]string
	for _, key := range sortedKeys(ends) {
		if c := ends[key]; c != nil && c.names[0] == key && len(c.names) > 1 {
			out = append(out, c.names)
		}
	}
	return out
}

func orderNeighbors(groups [][]string, sizes map[string]int, w weights) [][]string {
	owner := map[string]int{}
	length := make([]int, len(groups))
	edges := make([]map[int]int, len(groups))
	for i, g := range groups {
		edges[i] = map[int]int{}
		for _, s := range g {
			owner[s] = i
			length[i] += aligned(sizes[s])
		}
	}
	for p, weight := range w {
		i, ok := owner[p.a]
		j, found := owner[p.b]
		if ok && found && i != j {
			edges[i][j] += weight
			edges[j][i] += weight
		}
	}
	used := make([]bool, len(groups))
	var out [][]string
	for start := range groups {
		for i := start; !used[i]; {
			used[i] = true
			row := groups[i]
			if len(out) > 0 {
				last := out[len(out)-1]
				prev := last[len(last)-1]
				if w[keyPair(prev, row[len(row)-1])] > w[keyPair(prev, row[0])] {
					row = reversed(row)
				}
			}
			out = append(out, row)
			best := i
			for j, n := range edges[i] {
				if !used[j] && cmp.Or(edges[i][best]-n, length[j]-length[best], j-best) < 0 {
					best = j
				}
			}
			i = best
		}
	}
	return out
}

var safeName = regexp.MustCompile(`^[A-Za-z_][A-Za-z0-9_.]*$`)

func makeLayout(symbols map[string]function, inventory []routine, asm string, excluded set, affinity bool) [][]string {
	resident, sizes := map[string]int{}, map[string]int{}
	for name, s := range symbols {
		if (s.kind == "T" || s.kind == "t") && s.addr >= 0x02000000 && s.addr < 0x02400000 && s.size > 0 && !excluded[name] && safeName.MatchString(name) {
			resident[name] = s.size
			if s.size <= wayBytes {
				sizes[name] = s.size
			}
		}
	}
	eligible := sizes
	if affinity {
		eligible = resident
	}
	calls := readCalls(asm, eligible, affinity)
	w := links(inventory, sizes, calls)
	if affinity {
		for k, n := range siblingLinks(calls, sizes) {
			w[k] += 2 * n
		}
	}
	groups := clusters(sizes, w, wayBytes)
	slices.SortFunc(groups, func(a, b []string) int {
		return cmp.Or(symbols[a[0]].addr-symbols[b[0]].addr, strings.Compare(a[0], b[0]))
	})
	if affinity {
		groups = orderNeighbors(groups, sizes, w)
	}
	return groups
}

func installLayout(shared, sdk string, groups [][]string) error {
	if len(groups) == 0 {
		return fmt.Errorf("no eligible resident code clusters")
	}
	spec := filepath.Join(shared, "arm9", "ds_arm9_4mb.specs")
	text, err := read(spec)
	if err != nil {
		return err
	}
	const marker = "%:getenv(BLOCKSDS /sys/crts/ds_arm9.ld)"
	if strings.Count(text, marker) != 1 {
		return fmt.Errorf("unexpected stock linker specification")
	}
	ld, err := read(filepath.Join(sdk, "sys", "crts", "ds_arm9.ld"))
	if err != nil {
		return err
	}
	const anchor = "        *(EXCLUDE_FILE(*.itcm* *.twl*) .text.*)"
	if strings.Count(ld, anchor) != 1 {
		return fmt.Errorf("unexpected BlocksDS text wildcard")
	}
	var lines strings.Builder
	for _, g := range groups {
		for _, name := range g {
			fmt.Fprintf(&lines, "        *(EXCLUDE_FILE(*.itcm* *.twl*) .text.%s)\n", name)
		}
	}
	if err := write(filepath.Join(shared, "arm9", "clustered.ld"), strings.Replace(ld, anchor, lines.String()+anchor, 1)); err != nil {
		return err
	}
	return write(spec, strings.Replace(text, marker, "%:getenv(SNESDS_ROOT /arm9/clustered.ld)", 1))
}

func measure(groups [][]string, symbols map[string]function) map[string]int {
	m := map[string]int{"clusters": len(groups), "functions": 0, "neighbors": 0, "nearby": 0, "under_32_bytes": 0}
	for _, row := range groups {
		m["functions"] += len(row)
		for i := 1; i < len(row); i++ {
			a, ok := symbols[row[i-1]]
			b, found := symbols[row[i]]
			if !ok || !found {
				continue
			}
			d := max(a.addr, b.addr) - min(a.addr, b.addr)
			m["neighbors"]++
			if d < wayBytes {
				m["nearby"]++
			}
			if d < 32 {
				m["under_32_bytes"]++
			}
		}
	}
	return m
}

func codeLayout(args []string) error {
	if len(args) < 1 || (args[0] != "install" && args[0] != "measure") {
		return fmt.Errorf("code-layout expects install or measure")
	}
	f := flag.NewFlagSet("code-layout "+args[0], flag.ContinueOnError)
	elf := f.String("elf", "", "linked ARM9 image")
	sym := f.String("symbols", "", "optional nm -S symbol list")
	file := f.String("groups", "", "JSON cluster list (install writes, measure reads)")
	dir := f.String("shared", "", "private platform copy to modify")
	report := f.String("report", "", "region report JSON")
	sdk := f.String("blocksds", os.Getenv("BLOCKSDS"), "BlocksDS SDK")
	affinity := f.Bool("affinity", false, "use sibling calls and neighbor order")
	exclude := repeated(f, "exclude", "skip overlay symbol (repeatable)")
	skip := f.String("exclude-file", "", "file of excluded symbols")
	if err := parse(f, args[1:], 0); err != nil {
		return err
	}
	if err := required(f, "groups"); err != nil {
		return err
	}
	var text string
	var err error
	if *sym != "" {
		text, err = read(*sym)
	} else if *elf != "" {
		text, err = output("arm-none-eabi-nm", "-S", *elf)
	} else {
		return fmt.Errorf("supply --elf or --symbols")
	}
	if err != nil {
		return err
	}
	syms, err := parseSymbols(text)
	if err != nil {
		return err
	}
	symbols := map[string]function{}
	for _, s := range syms {
		symbols[s.name] = s
	}
	var groups [][]string
	if args[0] == "measure" {
		if err := loadJSON(*file, &groups); err != nil {
			return err
		}
	} else {
		if err := required(f, "elf", "report", "shared", "blocksds"); err != nil {
			return err
		}
		excluded, err := words(*skip)
		if err != nil {
			return err
		}
		for _, name := range *exclude {
			excluded[name] = true
		}
		var graph struct{ Routines []routine }
		if err := loadJSON(*report, &graph); err != nil {
			return err
		}
		asm, err := output("arm-none-eabi-objdump", "-d", "-j", ".text", *elf)
		if err != nil {
			return err
		}
		groups = makeLayout(symbols, graph.Routines, asm, excluded, *affinity)
		if err := installLayout(*dir, *sdk, groups); err != nil {
			return err
		}
		if err := emitJSON(*file, groups); err != nil {
			return err
		}
	}
	return emitJSON("", measure(groups, symbols))
}
