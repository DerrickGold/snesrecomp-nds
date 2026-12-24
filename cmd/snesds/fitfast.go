package main

import (
	"cmp"
	"fmt"
	"maps"
	"os"
	"regexp"
	"slices"
	"strings"

	"github.com/DerrickGold/snesrecomp-nds/armelf"
)

// The fast memory of the ARM9, and what stays free in it.
const (
	itcmStart  = 0x01ff0000
	mainStart  = 0x02000000
	itcmMargin = 256
	// helperRun is about how many bytes of a large helper one call runs.
	helperRun = 256
	// wayBack is how much an ordinary body counts whose routine has a fast one.
	wayBack = 0.02
)

// helper is a function in fast memory that generated code calls itself. Only
// those can give way. What else is there belongs to the platform.
type helper struct {
	Name string  `json:"name"`
	Size int     `json:"bytes"`
	Use  float64 `json:"use"`
}

// worth is the estimated gain for each byte of fast memory.
func (h helper) worth() float64 { return h.Use * float64(min(h.Size, helperRun)) / float64(h.Size) }

// fastPlan says which helpers leave fast memory, because others are worth more.
type fastPlan struct {
	Bytes    int      `json:"bytes"` // in fast memory after it
	Capacity int      `json:"capacity"`
	Leave    []helper `json:"leave"`
	Stay     []helper `json:"stay"`
	Enter    []helper `json:"enter"` // fast bodies that take the room that is left

	warm []string // what a header put there and has to keep there
}

// suffixRE is what the compiler adds to the name of a changed copy.
var suffixRE = regexp.MustCompile(`\.(?:isra|constprop|part|lto_priv|cold)\b.*$`)

func plainName(name string) string { return suffixRE.ReplaceAllString(name, "") }

// helpers finds the functions in fast memory that generated code calls, and
// estimates how often, from the weights in the recompiler's report. It also
// returns the occupied bytes and demand for two optional resident helpers.
func helpers(routines []routed, image armelf.Image) ([]helper, int, helper, helper) {
	weight := map[string]float64{}
	for _, r := range routines {
		if r.Fast == "" {
			weight[r.Function] = r.weight()
			continue
		}
		weight[r.Fast] = r.weight()
		weight[r.Fallback] = r.weight() * wayBack
	}
	code := slices.DeleteFunc(slices.Clone(image.Symbols), func(s armelf.Symbol) bool { return s.Kind != 2 || s.Size == 0 })
	slices.SortFunc(code, func(a, b armelf.Symbol) int { return cmp.Compare(a.Address, b.Address) })
	code = slices.CompactFunc(code, func(a, b armelf.Symbol) bool { return a.Address&^1 == b.Address&^1 })
	at := func(address uint32) *armelf.Symbol {
		i, found := slices.BinarySearchFunc(code, address&^1, func(s armelf.Symbol, v uint32) int { return cmp.Compare(s.Address&^1, v) })
		if !found {
			i--
		}
		if i < 0 || address&^1 >= code[i].Address&^1+code[i].Size {
			return nil
		}
		return &code[i]
	}
	// A trial link may put more there than there is room for.
	fast := func(address uint32) bool { return address >= itcmStart && address < mainStart }
	used, calls := 0, map[string]float64{}
	for _, s := range code {
		if fast(s.Address) {
			used += int(s.Size)
		}
	}
	// Tables, literals and the state of a chip are there too.
	all := 0
	for _, s := range image.Sections {
		if fast(s.Address) {
			all += int(s.Size)
		}
	}
	used = max(used, all)
	for _, r := range image.Relocations {
		if !armelf.BranchRelocation(r.Kind) {
			continue
		}
		from, to := at(r.Offset), at(r.Address)
		if from == nil || to == nil || (!fast(to.Address) && to.Name != packedRun && to.Name != "sr_call_row") {
			continue
		}
		if w := weight[plainName(from.Name)]; w > 0 {
			calls[to.Name] += w
		}
	}
	var out []helper
	var executor, row helper
	count, rows := 0, 0
	for _, s := range code {
		if s.Name == packedRun {
			count++
			if s.Address >= mainStart {
				executor = helper{s.Name, int(s.Size), calls[s.Name]}
			}
		}
		// Direct routes can call this helper instead of sr_call_site.
		// A port that already selected it owns its original ITCM slot.
		if s.Name == "sr_call_row" {
			rows++
			if s.Address >= mainStart && calls[s.Name] > 0 {
				row = helper{s.Name, (int(s.Size) + 3) &^ 3, calls[s.Name]}
			}
		}
		if use := calls[s.Name]; use > 0 && fast(s.Address) {
			out = append(out, helper{s.Name, int(s.Size), use})
		}
	}
	if count != 1 {
		executor = helper{}
	}
	if rows != 1 {
		row = helper{}
	}
	return out, used, executor, row
}

// placeFast lets the helpers leave that are worth least, until the rest fits.
// What became free may then take back some that left.
func placeFast(list []helper, used, capacity int) fastPlan {
	plan := fastPlan{Capacity: capacity}
	room := capacity - itcmMargin
	list = slices.Clone(list)
	slices.SortStableFunc(list, func(a, b helper) int {
		return cmp.Or(cmp.Compare(a.worth(), b.worth()), cmp.Compare(b.Size, a.Size), strings.Compare(a.Name, b.Name))
	})
	n := 0
	for n < len(list) && used > room {
		used -= list[n].Size
		n++
	}
	out, stay := list[:n], list[n:]
	for i := len(out) - 1; i >= 0; i-- {
		if used+out[i].Size <= room {
			used += out[i].Size
			stay = append(stay, out[i])
		} else {
			plan.Leave = append(plan.Leave, out[i])
		}
	}
	slices.SortStableFunc(stay, func(a, b helper) int { return cmp.Compare(b.worth(), a.worth()) })
	plan.Stay, plan.Bytes = stay, used
	return plan
}

// fill gives the room that is left to the fast bodies whose code runs most,
// for each byte of it. A body runs about all of its code, so its weight is
// what worth is for a helper.
func (p *fastPlan) fill(routines []routed, image armelf.Image, row helper) {
	sizes := map[string]int{}
	for _, s := range image.Symbols {
		if s.Kind == 2 && s.Address >= mainStart {
			sizes[plainName(s.Name)] = int(s.Size)
		}
	}
	var list []helper
	if row.Size > 0 {
		list = append(list, row)
	}
	for _, r := range routines {
		if n := sizes[r.Fast]; n > 0 && r.weight() > 0 {
			list = append(list, helper{r.Fast, (n + 3) &^ 3, r.weight()})
		}
	}
	slices.SortStableFunc(list, func(a, b helper) int {
		return cmp.Or(cmp.Compare(b.Use, a.Use), cmp.Compare(a.Size, b.Size), strings.Compare(a.Name, b.Name))
	})
	for _, h := range list {
		if p.Bytes+h.Size <= p.Capacity-itcmMargin {
			p.Enter = append(p.Enter, h)
			p.Bytes += h.Size
		}
	}
}

// coldHeader tells snesds_runtime_config.h which tagged functions stay in main
// memory, and which fast bodies do not. It is for programs whose placement is
// in the source.
func (p fastPlan) coldHeader() string {
	var b strings.Builder
	b.WriteString("/* Written by snesds fit. These functions leave fast memory to others. */\n")
	names := set{}
	for _, h := range p.Leave {
		names[plainName(h.Name)] = true
	}
	for _, name := range slices.Sorted(maps.Keys(names)) {
		fmt.Fprintf(&b, "#define SNESDS_COLD_%s ~,\n", name)
	}
	enter := slices.Clone(p.warm)
	for _, h := range p.Enter {
		enter = append(enter, h.Name)
	}
	for _, name := range enter {
		fmt.Fprintf(&b, "#define SNESDS_WARM_%s ~, __attribute__((section(\".itcm.%s\")))\n", name, name)
	}
	return b.String()
}

// thinLists copies ITCM lists without the functions that leave, and adds the
// fast bodies.
func (p fastPlan) thinLists(paths []string) (string, error) {
	names := set{}
	for _, h := range p.Leave {
		names[h.Name], names[plainName(h.Name)] = true, true
	}
	var b strings.Builder
	for _, path := range paths {
		text, err := read(path)
		if err != nil {
			return "", err
		}
		for line := range strings.Lines(text) {
			if e, _ := parseEntry(line); e.hidden() || !names[e.Name] {
				b.WriteString(strings.TrimRight(line, "\n") + "\n")
			}
		}
	}
	for _, h := range p.Enter {
		if h.Name == packedRun {
			b.WriteString(h.Name + "\n")
		} else {
			b.WriteString("?" + h.Name + "\n")
		}
	}
	return b.String(), nil
}

func writeText(path, text string) error { return os.WriteFile(path, []byte(text), 0o644) }
