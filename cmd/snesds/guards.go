package main

import (
	"bufio"
	"cmp"
	"encoding/csv"
	"errors"
	"flag"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"regexp"
	"slices"
	"sort"
	"strconv"
	"strings"
)

// guard-report joins the compiler's optimization report with the linked image
// and an ARM9 profile: which guarded helpers were linked, how often a guard
// held, and what the helpers cost. Nothing here influences a build.

type guardSummary struct {
	Version    int                   `json:"version"`
	Source     string                `json:"semantic_sha256"`
	Generated  string                `json:"generated_sha256,omitempty"`
	Unlinked   []string              `json:"unlinked,omitempty"`
	Helpers    []*guardHelper        `json:"linked"`
	Window     *guardWindow          `json:"window,omitempty"`
	Overall    guardCounters         `json:"overall"`
	Families   map[string]*guardCost `json:"families"`
	Difference *guardChange          `json:"change,omitempty"`
	Manifest   map[string]any        `json:"optimization_manifest,omitempty"`
}

type guardHelper struct {
	PC     uint32 `json:"pc"`
	Size   uint32 `json:"size"`
	Name   string `json:"symbol"`
	Family string `json:"family"`
	// A joined helper can implement more than one pass per successful entry.
	Parts          []string      `json:"parts,omitempty"`
	GuardsSaved    int           `json:"guards_saved_per_hit,omitempty"`
	BoundsSaved    int           `json:"bounds_saved_per_hit,omitempty"`
	Calls          guardCalls    `json:"calls"`
	Exclusive      guardCounters `json:"exclusive"`
	InclusiveSteps int64         `json:"inclusive_steps"`
	InclusiveModel int64         `json:"inclusive_model"`
}

// Include callees in each family total, but never sum nested families.
type guardCost struct {
	InclusiveSteps int64         `json:"inclusive_steps"`
	InclusiveModel int64         `json:"inclusive_model"`
	Linked         int           `json:"linked"`
	Executed       int           `json:"executed"`
	Bytes          int64         `json:"bytes"`
	Calls          guardCalls    `json:"calls"`
	Exclusive      guardCounters `json:"exclusive"`
	GuardsSaved    int64         `json:"successful_guards_avoided"`
	BoundsSaved    int64         `json:"successful_bounds_avoided"`
}

type guardChange struct {
	Overall  guardCounters         `json:"overall"`
	Families map[string]*guardCost `json:"families"`
}

type guardWindow struct {
	Start   int64 `json:"start"`
	End     int64 `json:"end"`
	Entries int64 `json:"entries"`
	Returns int64 `json:"returns"`
}

type guardCalls struct {
	Entries    int64 `json:"entries"`
	Zero       int64 `json:"zero"`
	One        int64 `json:"one"`
	Other      int64 `json:"other"`
	Unfinished int64 `json:"unfinished"`
}

func (c *guardCalls) add(o guardCalls, sign int64) {
	c.Entries += sign * o.Entries
	c.Zero += sign * o.Zero
	c.One += sign * o.One
	c.Other += sign * o.Other
	c.Unfinished += sign * o.Unfinished
}

type guardCounters struct {
	Steps  int64 `json:"steps"`
	Jumps  int64 `json:"jumps"`
	Model  int64 `json:"model"`
	Reads  int64 `json:"reads"`
	Stores int64 `json:"stores"`
	IMiss  int64 `json:"imiss"`
	RMiss  int64 `json:"rmiss"`
	WMiss  int64 `json:"wmiss"`
}

func (c *guardCounters) add(o guardCounters, sign int64) {
	c.Steps += sign * o.Steps
	c.Jumps += sign * o.Jumps
	c.Model += sign * o.Model
	c.Reads += sign * o.Reads
	c.Stores += sign * o.Stores
	c.IMiss += sign * o.IMiss
	c.RMiss += sign * o.RMiss
	c.WMiss += sign * o.WMiss
}

// optimizationReport has the parts of v2regen's --optimization-report that a
// link is joined with.
type optimizationReport struct {
	Version   int
	Source    string `json:"semantic_sha256"`
	Generated string `json:"generated_sha256"`
	Decisions []struct {
		Pass, Outcome, Helper string
		GuardsSaved           int `json:"guards_saved"`
		SourceChecks          int `json:"source_checks"`
		Bounds                int
	}
	Helpers map[string]string `json:"guarded_helpers"`
}

// Only functions with a known boolean return can be watched. The compiler's
// report names the generated ones. These are in the runtime.
var runtimeGuards = []string{"sr_begin_irq_writes", "sr_interrupt_stack_ready", "sr_try_ppu_writes", "sr_unobserved_wram"}

// A linked function with such a name that the report lacks is of another build.
var generatedGuard = regexp.MustCompile(`^sr_compact_((gather|irq_dma|irq_registers|interrupt|ppu_writes|proof)_[0-9a-f]{24}$|region_state_|scatter_)`)

// families returns the family of each generated helper. The report files the
// two halves of an interrupt's frame under the site that uses them.
func (r optimizationReport) families() map[string]string {
	out := map[string]string{}
	for name, family := range r.Helpers {
		if family == "INTERRUPT_SAVES" || family == "INTERRUPT_RESTORES" {
			family = "INTERRUPT_FRAMES"
		}
		out[name] = family
	}
	return out
}

func (s *guardSummary) link(nm io.Reader, report optimizationReport) error {
	families := report.families()
	type proof struct{ guards, bounds int }
	parts, proofs := map[string][]string{}, map[string]proof{}
	for _, d := range report.Decisions {
		if d.Helper == "" || d.Outcome != "selected" {
			continue
		}
		if d.Pass != "WRITE_PROOF" {
			if !slices.Contains(parts[d.Helper], d.Pass) {
				parts[d.Helper] = append(parts[d.Helper], d.Pass)
			}
			continue
		}
		if d.GuardsSaved < 0 || d.Bounds < 0 || d.SourceChecks < d.Bounds {
			return fmt.Errorf("invalid proof counts for %s", d.Helper)
		}
		p := proof{d.GuardsSaved, d.SourceChecks - d.Bounds}
		if old, ok := proofs[d.Helper]; ok && old != p {
			return fmt.Errorf("ambiguous proof counts for %s", d.Helper)
		}
		proofs[d.Helper] = p
	}
	linked := map[string]bool{}
	scan := bufio.NewScanner(nm)
	for scan.Scan() {
		f := strings.Fields(scan.Text())
		if len(f) < 3 || len(f[len(f)-2]) != 1 || !strings.Contains("TtWw", f[len(f)-2]) {
			continue
		}
		name := f[len(f)-1]
		base, _, _ := strings.Cut(name, ".")
		family := families[base]
		if family == "" && slices.Contains(runtimeGuards, base) {
			family = base
		}
		if family == "" {
			if generatedGuard.MatchString(base) {
				return fmt.Errorf("the linked helper %s is not in the compiler's report, so the two are of different builds", base)
			}
			continue
		}
		if len(f) != 4 {
			return fmt.Errorf("%s has no size, use nm -S", name)
		}
		pc, e1 := strconv.ParseUint(f[0], 16, 32)
		size, e2 := strconv.ParseUint(f[1], 16, 32)
		if e1 != nil || e2 != nil || pc == 0 || pc&1 != 0 || size == 0 || pc+size > 1<<32 {
			return fmt.Errorf("bad symbol %q", scan.Text())
		}
		s.Helpers = append(s.Helpers, &guardHelper{PC: uint32(pc), Size: uint32(size), Name: name, Family: family, Parts: parts[base],
			GuardsSaved: proofs[base].guards, BoundsSaved: proofs[base].bounds})
		linked[base] = true
	}
	if err := scan.Err(); err != nil {
		return err
	}
	for name := range families {
		if !linked[name] {
			s.Unlinked = append(s.Unlinked, name)
		}
	}
	slices.Sort(s.Unlinked)
	slices.SortFunc(s.Helpers, func(a, b *guardHelper) int { return cmp.Or(cmp.Compare(a.PC, b.PC), cmp.Compare(a.Name, b.Name)) })
	for i, h := range s.Helpers {
		if i > 0 && h.PC-s.Helpers[i-1].PC < s.Helpers[i-1].Size {
			return fmt.Errorf("ambiguous overlapping helper %s at %08x", h.Name, h.PC)
		}
	}
	return nil
}

// Read only the required numeric columns. Extra profiler columns and
// column order are independent of this tool.
func profileRows(file, columns string, visit func([]int64) error) error {
	in, err := os.Open(file)
	if err != nil {
		return err
	}
	defer in.Close()
	r := csv.NewReader(in)
	r.ReuseRecord = true
	header, err := r.Read()
	if err != nil {
		return fmt.Errorf("%s: %w", file, err)
	}
	fields := strings.Fields(columns)
	indexes := make([]int, len(fields))
	for i, key := range fields {
		if indexes[i] = slices.Index(header, key); indexes[i] < 0 {
			return fmt.Errorf("%s: missing column %s", file, key)
		}
	}
	values := make([]int64, len(indexes))
	for line := 2; ; line++ {
		record, err := r.Read()
		if err == io.EOF {
			return nil
		}
		if err != nil {
			return fmt.Errorf("%s: %w", file, err)
		}
		for i, col := range indexes {
			values[i], err = strconv.ParseInt(record[col], 10, 64)
			if err != nil || values[i] < 0 {
				return fmt.Errorf("%s:%d: invalid %s %q", file, line, fields[i], record[col])
			}
		}
		if err := visit(values); err != nil {
			return fmt.Errorf("%s:%d: %w", file, line, err)
		}
	}
}

func (s *guardSummary) profile(dir string) error {
	err := profileRows(filepath.Join(dir, "profile.csv"), "start end entries returns", func(v []int64) error {
		if s.Window != nil || v[1] <= v[0] || v[2] != v[1]-v[0] || v[2] != v[3] {
			return errors.New("expected one complete guest window")
		}
		s.Window = &guardWindow{v[0], v[1], v[2], v[3]}
		return nil
	})
	if err != nil {
		return err
	}
	if s.Window == nil {
		return errors.New("missing guest window")
	}
	pending := map[int64]*guardHelper{}
	for _, h := range s.Helpers {
		pending[int64(h.PC)] = h
	}
	err = profileRows(filepath.Join(dir, "returns.csv"), "pc entries zero one other inclusive_steps inclusive_model", func(v []int64) error {
		h := pending[v[0]]
		if h == nil {
			return fmt.Errorf("unknown or duplicate watched PC %08x, check the nm file", v[0])
		}
		delete(pending, v[0])
		h.Calls = guardCalls{v[1], v[2], v[3], v[4], v[1] - v[2] - v[3] - v[4]}
		if h.Calls.Unfinished < 0 {
			return fmt.Errorf("more returns than entries for %s", h.Name)
		}
		h.InclusiveSteps, h.InclusiveModel = v[5], v[6]
		return nil
	})
	if err != nil {
		return err
	}
	if len(pending) != 0 {
		return fmt.Errorf("missing %d watched symbols, check image and watch list", len(pending))
	}
	// Both phases are part of the guest update. Only charge the contiguous
	// address range of each function. Its callees have their own rows.
	entries := map[*guardHelper]int64{}
	err = profileRows(filepath.Join(dir, "sites.csv"), "pc steps jumps model reads stores imiss rmiss wmiss", func(v []int64) error {
		if v[0] > 0xffffffff {
			return errors.New("invalid instruction address")
		}
		pc := uint32(v[0])
		c := guardCounters{v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8]}
		s.Overall.add(c, 1)
		i := sort.Search(len(s.Helpers), func(i int) bool { return s.Helpers[i].PC > pc }) - 1
		if i >= 0 {
			h := s.Helpers[i]
			if pc == h.PC {
				entries[h] += c.Steps
			}
			if pc-h.PC < h.Size {
				h.Exclusive.add(c, 1)
			}
		}
		return nil
	})
	if err != nil {
		return err
	}
	if s.Overall.Steps == 0 {
		return errors.New("empty ARM9 profile")
	}
	for _, h := range s.Helpers {
		if entries[h] != h.Calls.Entries {
			return fmt.Errorf("%s: instruction and return observers disagree on entries (%d and %d)", h.Name, entries[h], h.Calls.Entries)
		}
	}
	return nil
}

func (s *guardSummary) aggregate() {
	s.Families = map[string]*guardCost{}
	for _, h := range s.Helpers {
		a := s.Families[h.Family]
		if a == nil {
			a = &guardCost{}
			s.Families[h.Family] = a
		}
		a.InclusiveSteps += h.InclusiveSteps
		a.InclusiveModel += h.InclusiveModel
		a.Linked++
		if h.Calls.Entries > 0 {
			a.Executed++
		}
		a.Bytes += int64(h.Size)
		a.Exclusive.add(h.Exclusive, 1)
		a.Calls.add(h.Calls, 1)
		a.GuardsSaved += int64(h.GuardsSaved) * h.Calls.One
		a.BoundsSaved += int64(h.BoundsSaved) * h.Calls.One
	}
}

func (s *guardSummary) compare(b guardSummary) error {
	if b.Version != s.Version || b.Families == nil || (s.Window == nil) != (b.Window == nil) || s.Window != nil && *s.Window != *b.Window {
		return errors.New("the baseline is not a summary of this command for the same window")
	}
	d := &guardChange{Families: map[string]*guardCost{}, Overall: s.Overall}
	d.Overall.add(b.Overall, -1)
	for k, v := range s.Families {
		c := *v
		d.Families[k] = &c
	}
	for k, v := range b.Families {
		if v == nil {
			return fmt.Errorf("the baseline has no figures for %q", k)
		}
		c := d.Families[k]
		if c == nil {
			c = &guardCost{}
			d.Families[k] = c
		}
		c.InclusiveSteps -= v.InclusiveSteps
		c.InclusiveModel -= v.InclusiveModel
		c.Linked -= v.Linked
		c.Executed -= v.Executed
		c.Bytes -= v.Bytes
		c.GuardsSaved -= v.GuardsSaved
		c.BoundsSaved -= v.BoundsSaved
		c.Calls.add(v.Calls, -1)
		c.Exclusive.add(v.Exclusive, -1)
	}
	s.Difference = d
	return nil
}

// The compiler's names of the passes whose helpers the report files under
// another one.
var guardFamilies = map[string]string{
	"shared-proofs": "SHARED_PROOF", "interrupt-dma": "IRQ_DMA", "interrupt-registers": "IRQ_REGISTERS",
	"interrupt-frames": "INTERRUPT_FRAMES", "ppu-writes": "PPU_WRITES", "gathers": "GATHERS",
}

// annotate fills in the `exercised` of the compiler's optimization manifest,
// which is null there. It uses guarded helper completions only. Samples at an
// address or an entry followed by a fallback cannot prove a fast path ran.
func (s *guardSummary) annotate(manifest map[string]any, report optimizationReport) error {
	passes, ok := manifest["passes"].([]any)
	if !ok || manifest["version"] != 1.0 || manifest["semantic_sha256"] != report.Source || report.Source == "" ||
		manifest["generated_sha256"] != report.Generated || report.Generated == "" {
		return errors.New("the manifest is not from the same generation as the report (semantic and generated SHA-256)")
	}
	missing, families := map[string]bool{}, report.families()
	for _, name := range s.Unlinked {
		missing[families[name]] = true
	}
	for _, entry := range passes {
		p, ok := entry.(map[string]any)
		if !ok {
			return errors.New("the manifest has a pass without fields")
		}
		p["exercised"] = nil
		if p["enabled"] != true || s.Window == nil {
			continue
		}
		pass, _ := p["name"].(string)
		name := pass
		if family, ok := guardFamilies[pass]; ok {
			name = family
		}
		f := s.Families[name]
		if f == nil || f.Linked == 0 {
			continue
		}
		success := f.Calls.One > 0
		if name == pass {
			// Region return values also encode selected continuation exits.
			success = success || f.Calls.Other > 0
		} else if f.Calls.Other != 0 && !success {
			continue
		}
		if success || (f.Calls.Unfinished == 0 && !missing[name]) {
			p["exercised"] = success
		}
	}
	manifest["runtime_evidence"] = "unmeasured"
	if s.Window != nil {
		manifest["runtime_evidence"] = "successful returns from linked helpers in the profile window (null when unmeasured)"
	}
	s.Manifest = manifest
	return nil
}

func guardReport(args []string) error {
	f := flag.NewFlagSet("guard-report", flag.ContinueOnError)
	reportPath := f.String("report", "", "v2regen --optimization-report of this build")
	manifestPath := f.String("manifest", "", "v2regen --optimization-manifest of this build, to add what ran")
	nm := f.String("nm", "", "nm -S output of the linked ELF")
	watch := f.String("watch", "", "write the helpers' addresses for the profiler")
	dir := f.String("profile", "", "ARM9 profile directory with profile.csv, returns.csv and sites.csv")
	baseline := f.String("baseline", "", "earlier output of this command for the same workload and window")
	out := f.String("out", "", "summary, standard output if empty")
	if err := parse(f, args, 0); err != nil {
		return err
	}
	if *reportPath == "" || *nm == "" {
		return errors.New("guard-report needs --report and --nm")
	}
	for i, path := range []string{*watch, *out} {
		if path != "" && slices.Contains([]string{*nm, *reportPath, *baseline, *manifestPath, []string{*out, ""}[i]}, path) {
			return errors.New("guard-report needs different files for what it reads and writes")
		}
	}
	var report optimizationReport
	if err := loadJSON(*reportPath, &report); err != nil {
		return err
	}
	if report.Version != 1 || report.Source == "" || report.Helpers == nil {
		return fmt.Errorf("%s is not an optimization report of the compiler", *reportPath)
	}
	input, err := os.Open(*nm)
	if err != nil {
		return err
	}
	defer input.Close()
	s := guardSummary{Version: 1, Source: report.Source, Generated: report.Generated}
	if err := s.link(input, report); err != nil {
		return err
	}
	if *dir != "" {
		if err := s.profile(*dir); err != nil {
			return err
		}
	}
	s.aggregate()
	if *manifestPath != "" {
		var manifest map[string]any
		if err := loadJSON(*manifestPath, &manifest); err != nil {
			return err
		}
		if err := s.annotate(manifest, report); err != nil {
			return err
		}
	}
	if *baseline != "" {
		var b guardSummary
		if err := loadJSON(*baseline, &b); err != nil {
			return err
		}
		if err := s.compare(b); err != nil {
			return err
		}
	}
	if *watch != "" {
		if len(s.Helpers) == 0 {
			return errors.New("the program has no guarded helpers to watch")
		}
		var b strings.Builder
		for _, h := range s.Helpers {
			fmt.Fprintf(&b, "%08x\n", h.PC)
		}
		if err := write(*watch, b.String()); err != nil {
			return err
		}
	}
	return emitJSON(*out, s)
}
