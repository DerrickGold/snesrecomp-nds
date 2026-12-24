package main

import (
	"cmp"
	"fmt"
	"math"
	"slices"
	"strings"
)

// candidate is a function that placement can move, in the trial link.
type candidate struct {
	unit     string
	function string
	member   string
	size     int     // a multiple of four
	raw      int     // the section's own size, to compare with training
	use      float64 // static weight, 0 if the program report has none
	fast     bool    // the trial link has it in ITCM
	required bool
	leaves   bool // may move out
	enters   bool // may move in
	body     bool // static planning may move it in as well
	shared   bool // a list entry that also names what fit cannot move
	stubs    []string
}

func (c candidate) helper() helper { return helper{c.function, c.size, c.use} }

// choice explains one decision. The saving is nil if nothing measured it.
type choice struct {
	Function string   `json:"function"`
	Member   string   `json:"member,omitempty"`
	Bytes    int      `json:"bytes"`
	Saving   *float64 `json:"saving_per_frame"`
	PerByte  *float64 `json:"saving_per_byte"`
	Basis    string   `json:"basis"`
	Executed bool     `json:"executed"` // in any training window
	Use      float64  `json:"static_use,omitempty"`
	Kept     string   `json:"kept,omitempty"` // why it stays without competing
	Seed     bool     `json:"in_seed"`        // the trial link had it in ITCM

	unit string
	mark string
	warm bool
}

type profileCounts struct {
	Movable     int `json:"movable"`
	Measured    int `json:"measured"`
	NotExecuted int `json:"no_sample_not_executed"` // no window of any image ran it
	OnlyITCM    int `json:"no_sample_only_in_itcm"`
	Changed     int `json:"no_sample_changed"`
	Absent      int `json:"no_sample_absent"`
}

type prediction struct {
	Reference string  `json:"reference"` // the first training image
	Cycles    float64 `json:"cycles_per_frame"`
	Saving    float64 `json:"saving_per_frame"`
	Percent   float64 `json:"percent"`
	Unpriced  int     `json:"moves_without_sample"` // not in the saving, but ran or changed
}

// profilePlan is what fit reports about a profile-driven choice.
type profilePlan struct {
	Unit      string        `json:"unit"`
	Placement string        `json:"placement"` // "list" or "attributes"
	Training  []trainInfo   `json:"training"`
	Fixed     int           `json:"fixed_bytes"` // in ITCM, and not for fit to move
	Room      int           `json:"room"`
	Used      int           `json:"used"`
	Stubs     int           `json:"stub_bytes"` // reserved for linker stubs
	Kept      []string      `json:"kept_entries,omitempty"`
	Warnings  []string      `json:"warnings,omitempty"`
	Counts    profileCounts `json:"functions"`
	Predicted prediction    `json:"predicted"`
	Chosen    []choice      `json:"chosen"`
	Evicted   []choice      `json:"evicted"`
}

// Why a function keeps its place without a measured saving.
const (
	keptRequired = "required"
	keptUnmarked = "not marked speed only"
	keptShared   = "shares a list entry with a function that fit cannot move"
	keptUnknown  = "ran only in ITCM"
	keptIdle     = "room left"
)

func round(v float64, digits int) float64 {
	p := math.Pow10(digits)
	return math.Round(v*p) / p
}

// choose fills ITCM. In this order:
//
//  1. Required functions, and those that no list calls speed only.
//  2. Functions that ran, but only in ITCM. Their saving is unknown and not
//     zero. They give way only to those above, the lowest static worth first.
//  3. Everything measured, by saving for each byte.
//  4. Functions without a sample, by static weight as without a profile:
//     those in ITCM that no window ran, and bodies.
//  5. What was in ITCM already, if there is still room.
//
// Every function also pays for the linker stubs that nothing before it
// needed. stubs are those of the fixed code.
//
// Static weights and measured cycles are never compared with each other.
func (t training) choose(list []candidate, fixed, capacity int, stubs []string) (profilePlan, error) {
	plan := profilePlan{Unit: profileCycles, Fixed: fixed, Room: capacity - itcmMargin - fixed, Warnings: t.warnings()}
	reserved := stubSet{}
	reserved.add(stubs)
	for _, image := range t {
		plan.Training = append(plan.Training, image.info)
	}
	list = slices.Clone(list)
	slices.SortFunc(list, func(a, b candidate) int { return strings.Compare(a.unit, b.unit) })
	type rated struct {
		candidate
		saving float64
		basis  string
		kept   string
		in     bool
	}
	all := make([]rated, len(list))
	take := func(r *rated, kept string) bool {
		if r.in || plan.Used+r.size+reserved.bytes()+reserved.more(r.stubs) > plan.Room {
			return false
		}
		r.in, r.kept = true, kept
		plan.Used += r.size
		reserved.add(r.stubs)
		return true
	}
	var unknown []*rated
	need, must := 0, stubSet{}
	must.add(stubs)
	for i, c := range list {
		r := &all[i]
		r.candidate = c
		r.saving, r.basis = t.estimate(c.unit, c.raw)
		plan.Counts.Movable++
		switch r.basis {
		case basisMeasured:
			plan.Counts.Measured++
		case basisIdle:
			plan.Counts.NotExecuted++
		case basisITCM:
			plan.Counts.OnlyITCM++
		case basisChanged:
			plan.Counts.Changed++
		default:
			plan.Counts.Absent++
		}
		if !c.fast {
			continue
		}
		if c.required || !c.leaves {
			need += c.size
			must.add(c.stubs)
			kept := keptUnmarked
			if c.required {
				kept = keptRequired
			} else if c.shared {
				kept = keptShared
			}
			take(r, kept)
		} else if r.basis != basisMeasured && t.ran(c.unit) {
			unknown = append(unknown, r)
		}
	}
	if need += must.bytes(); need > plan.Room {
		return plan, fmt.Errorf("functions that must stay in ITCM need %d bytes with their linker stubs, but %d are free: mark those that are there for speed with ~", need, plan.Room)
	}
	// The most worthwhile first, so that the least worthwhile find no room.
	slices.SortStableFunc(unknown, func(a, b *rated) int {
		return cmp.Or(cmp.Compare(b.helper().worth(), a.helper().worth()), cmp.Compare(a.size, b.size))
	})
	for _, r := range unknown {
		take(r, keptUnknown)
	}
	order := make([]*rated, len(all))
	for i := range all {
		order[i] = &all[i]
	}
	slices.SortStableFunc(order, func(a, b *rated) int {
		return cmp.Compare(b.saving/float64(b.size), a.saving/float64(a.size))
	})
	for _, r := range order {
		if r.basis == basisMeasured && r.saving > 0 && (r.fast || r.enters) {
			take(r, "")
		}
	}
	static := slices.Clone(order)
	slices.SortStableFunc(static, func(a, b *rated) int {
		return cmp.Or(cmp.Compare(b.use, a.use), cmp.Compare(a.size, b.size), strings.Compare(a.function, b.function))
	})
	for _, r := range static {
		if r.basis != basisMeasured && r.use > 0 && (r.fast || r.body && r.enters) {
			take(r, "")
		}
	}
	for _, r := range order {
		if r.fast {
			take(r, keptIdle)
		}
	}

	plan.Stubs = reserved.bytes()
	reference := t[0]
	saved := 0.0
	for _, r := range order {
		u := reference.code.units[r.unit]
		was := u != nil && u.fast > 0
		if was != r.in {
			switch {
			case r.basis == basisIdle: // costs nothing in these windows
			case r.basis != basisMeasured:
				plan.Predicted.Unpriced++
			case r.in:
				saved += r.saving
			default:
				saved -= r.saving
			}
		}
		if !r.in && !was && !r.fast {
			continue
		}
		c := choice{Function: r.function, Member: r.member, Bytes: r.size, Basis: r.basis, Executed: t.ran(r.unit), Kept: r.kept, Seed: r.fast, unit: r.unit, warm: r.enters}
		if r.basis == basisMeasured {
			s, b := round(r.saving, 1), round(r.saving/float64(r.size), 4)
			c.Saving, c.PerByte = &s, &b
		} else {
			c.Use = r.use
		}
		switch {
		case r.shared: // the entry itself is written back
		case r.required:
			c.mark = "!"
		case r.leaves || !r.fast:
			c.mark = "?~"
		default:
			c.mark = "?"
		}
		if r.in {
			plan.Chosen = append(plan.Chosen, c)
		} else {
			plan.Evicted = append(plan.Evicted, c)
		}
	}
	cycles := 0.0
	for _, r := range reference.routes {
		cycles += r.info.Cycles / float64(len(reference.routes))
	}
	plan.Predicted.Reference = reference.info.Map
	plan.Predicted.Cycles, plan.Predicted.Saving = round(cycles, 1), round(saved, 1)
	if cycles > 0 {
		plan.Predicted.Percent = round(100*saved/cycles, 3)
	}
	for i, image := range plan.Training {
		plan.Training[i].Scale = round(image.Scale, 4)
		plan.Training[i].Profiles = slices.Clone(image.Profiles)
		for j := range image.Profiles {
			p := &plan.Training[i].Profiles[j]
			p.Cycles, p.Attributed = round(p.Cycles, 1), round(p.Attributed, 2)
		}
	}
	return plan, nil
}

// candidates finds the functions of the trial link that fit may move.
// movable has the keys itcm-objects can move, nil for source attributes.
func candidates(m codeMap, movable set, marks []listEntry, routines []routed, helpers []helper) []candidate {
	attributes := movable == nil
	name := func(s string) string {
		if attributes {
			return plainName(s)
		}
		return s
	}
	use, called, body := map[string]float64{}, set{}, set{}
	for _, h := range helpers {
		use[name(h.Name)] += h.Use
		called[name(h.Name)] = true
	}
	for _, r := range routines {
		if r.Fast != "" {
			use[r.Fast] = r.weight()
			body[r.Fast] = true
		}
	}
	marked := map[string][]listEntry{}
	for _, e := range marks {
		marked[name(e.Name)] = append(marked[name(e.Name)], e)
	}
	var out []candidate
	for _, key := range sortedKeys(m.units) {
		u := m.units[key]
		// Two sections with one key cannot be told apart in a list, and with
		// attributes all of them move together.
		if attributes && u.fast != 0 && u.fast != u.size || !attributes && (u.sections != 1 || !movable[key]) {
			continue
		}
		c := candidate{unit: key, function: u.function, member: u.member, raw: u.size, size: (u.size + 3) &^ 3, fast: u.fast > 0}
		plain := plainName(u.function)
		c.use, c.body = use[u.function], body[plain]
		if c.body && c.use == 0 {
			c.use = use[plain]
		}
		c.leaves = called[u.function] || c.body
		c.enters = !attributes || c.body
		for _, e := range marked[u.function] {
			if e.Member == "" || attributes || e.Member == u.member {
				c.required = c.required || e.Required
				c.leaves = c.leaves || e.Speed
				c.enters = c.enters || e.Warms
			}
		}
		if u.function == "sr_call_row" && !attributes {
			c.body = c.use > 0
		}
		// The header cannot move anything else.
		if attributes && !(c.fast && (c.leaves || c.required)) && !(!c.fast && c.enters) {
			continue
		}
		out = append(out, c)
	}
	return out
}

// keepEntries returns the seed entries that have to stay as they are: they
// put a function in ITCM that is no candidate, because its object or section
// name is not unique. What else such an entry names has to stay with it. It
// also names the entries that put nothing there.
func keepEntries(m codeMap, movable set, seed []listEntry, list []candidate) (kept []string, absent []string) {
	at := map[string]int{}
	for i, c := range list {
		at[c.unit] = i
	}
	seen := set{}
	for _, e := range seed {
		var free []int
		fixed := false
		for _, key := range sortedKeys(m.units) {
			u := m.units[key]
			_, defined := movable[key]
			if u.fast == 0 || !defined || !e.names(u) {
				continue
			}
			if i, ok := at[key]; ok {
				free = append(free, i)
			} else {
				fixed = true
			}
		}
		line := e.marks + e.Key
		switch {
		case !fixed && len(free) == 0:
			if !e.Optional {
				absent = append(absent, line)
			}
			continue
		case !fixed || seen[line]:
			continue
		}
		seen[line] = true
		kept = append(kept, line)
		for _, i := range free {
			list[i].leaves, list[i].shared = false, true
		}
	}
	return kept, absent
}

// apply expresses the choice in the terms of the plan without a profile.
func (p *fastPlan) apply(plan profilePlan, list []candidate, fixed int) {
	in := set{}
	for _, c := range plan.Chosen {
		in[c.unit] = true
	}
	p.Leave, p.Stay, p.Enter = nil, nil, nil
	for _, c := range plan.Chosen {
		if c.Seed && c.warm {
			p.warm = append(p.warm, c.Function)
		}
	}
	for _, c := range list {
		switch {
		case c.fast && !in[c.unit]:
			p.Leave = append(p.Leave, c.helper())
		case c.fast && c.use > 0:
			p.Stay = append(p.Stay, c.helper())
		case !c.fast && in[c.unit]:
			p.Enter = append(p.Enter, c.helper())
		}
	}
	p.Bytes = fixed + plan.Used + plan.Stubs
}

// list writes an ITCM list with exactly the chosen functions. Its marks let
// a later fit start from it.
func (p profilePlan) list() string {
	var b strings.Builder
	b.WriteString("# Written by snesds fit from execution profiles: bytes, then cycles saved per guest frame.\n" +
		"# It names compiler output. Train again after compiler, runtime or game changes.\n")
	for _, line := range p.Kept {
		fmt.Fprintf(&b, "%s  # kept, fit cannot move it\n", line)
	}
	for _, c := range p.Chosen {
		if c.mark == "" {
			continue
		}
		note := c.Basis
		if c.Saving != nil {
			note = fmt.Sprintf("%.1f", *c.Saving)
		}
		if c.Kept != "" {
			note += ", " + c.Kept
		}
		fmt.Fprintf(&b, "%s%s@%s  # %d %s\n", c.mark, c.Function, c.Member, c.Bytes, note)
	}
	return b.String()
}

// profileCheck compares the final link with the plan. A list places exactly
// what it names. A source attribute can be lost to inlining.
type profileCheck struct {
	profilePlan
	Missing []string `json:"chosen_in_main_ram"`
	Stayed  []string `json:"evicted_in_itcm"`
	Over    int      `json:"linked_minus_planned_bytes"`
}

func (p profilePlan) check(text string) (*profileCheck, error) {
	m, err := readCodeMap(text, p.Placement == "attributes")
	if err != nil {
		return nil, err
	}
	out := &profileCheck{profilePlan: p, Missing: []string{}, Stayed: []string{}}
	fast := func(c choice) bool {
		key := c.Function
		if c.Member != "" {
			key += "@" + c.Member
		}
		u := m.units[key]
		return u != nil && u.fast > 0
	}
	for _, c := range p.Chosen {
		if !fast(c) {
			out.Missing = append(out.Missing, c.Function)
		}
	}
	for _, c := range p.Evicted {
		if fast(c) {
			out.Stayed = append(out.Stayed, c.Function)
		}
	}
	return out, nil
}
