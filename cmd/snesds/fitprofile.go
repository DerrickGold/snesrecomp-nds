package main

import (
	"bufio"
	"cmp"
	"crypto/sha256"
	"errors"
	"fmt"
	"io/fs"
	"math"
	"os"
	"path/filepath"
	"regexp"
	"slices"
	"strconv"
	"strings"

	"github.com/DerrickGold/snesrecomp-nds/armelf"
)

// The saving model. A function that moves from main RAM to ITCM executes the
// same instructions. What it no longer pays is the time the profile charges
// to cache fills on its behalf:
//
//	own      instruction fills at its own addresses, without those that the
//	         target of a jump caused (sites.csv: ifill - target_fill)
//	jump-in  fills of its lines that a jump into it caused, which the profile
//	         books on the instruction that jumped (edges.csv: target_fill by
//	         target)
//	literal  data fills of its PC-relative loads, because literal pools move
//	         with the code (sites.csv: rfill of such loads)
//
// The unit is modeled ARM9 cycles for each guest frame: the window's total
// divided by the guest boundaries it spans (profile.csv: end - start), over
// both phases, so work outside the frame routine counts too.
//
// It leaves out what happens to code that does not move. That code competes
// with fewer lines for the cache, and its own conflicts change with every
// link. On linked builds of two games the measured saving was larger, and the
// estimate 4 to 26 percent below it. Linker stubs count as bytes, but not
// as time. A function that already ran in ITCM shows no
// fills, so its saving is unknown there, not zero.

// profileCycles names the unit in reports.
const profileCycles = "modeled ARM9 cycles per guest frame"

// Limits for the scale between two images. The same routes gave 0.89 to 1.06
// on linked builds of two games, with half of all fills or more in functions
// that both had in main RAM. Other routes gave 0.48 to 2.
const (
	minScale, maxScale  = 0.5, 2
	lowScale, highScale = 0.75, 1.33
	minShared           = 0.25
)

// maxValue is more cycles than four hours of ARM9 time. Nothing in a window
// is larger, and sums of fewer than 8 million rows cannot overflow.
const maxValue = 1 << 40

// maxStray is how many percent of the direct calls between functions may
// land inside a section instead of on its start. A few sections hold several
// functions. With the map of another link most calls miss.
const maxStray = 5

// codeSection is one input section of a link with its function, if it has
// one of its own.
type codeSection struct {
	addr, size int
	fast       bool
	function   string
	unit       string
}

// codeUnit is what placement moves as one: a function section of an object,
// or with source attributes every section of that name.
type codeUnit struct {
	key, function, member string
	size, fast            int // bytes, and how many of them are in ITCM
	sections              int
}

type codeMap struct {
	sections []codeSection // by address
	units    map[string]*codeUnit
	stubs    int // bytes of linker stubs in ITCM
}

// mapStubRE matches what the linker added to an output section.
var mapStubRE = regexp.MustCompile(`(?m)^ \S+\s+0x([0-9a-f]+)\s+0x([0-9a-f]+) linker stubs$`)

// readCodeMap finds the functions of a linker map. The unit is
// function@member for lists. Source attributes name a function without what
// the compiler adds, and link time optimization renames the objects.
func readCodeMap(text string, attributes bool) (codeMap, error) {
	m := codeMap{units: map[string]*codeUnit{}}
	found := mapSections(text, map[string]bool{".text": true, ".itcm": true})
	for _, output := range sortedKeys(found) {
		for _, s := range found[output] {
			c := codeSection{addr: s.Addr, size: s.Size, fast: output == ".itcm"}
			name, ok := strings.CutPrefix(s.Name, ".text.")
			if !ok {
				name, ok = strings.CutPrefix(s.Name, ".itcm.")
			}
			if ok && name != "" {
				member := filepath.Base(s.File)
				if i := strings.LastIndexByte(s.File, ':'); i >= 0 {
					member = s.File[i+1:]
				}
				c.function, c.unit = name, name+"@"+member
				if attributes {
					c.unit, member = plainName(name), ""
				}
				u := m.units[c.unit]
				if u == nil {
					u = &codeUnit{key: c.unit, function: name, member: member}
					if attributes {
						u.function = c.unit
					}
					m.units[c.unit] = u
				}
				u.size += s.Size
				u.sections++
				if c.fast {
					u.fast += s.Size
				}
			}
			m.sections = append(m.sections, c)
		}
	}
	for _, s := range mapStubRE.FindAllStringSubmatch(text, -1) {
		addr, err := hexNum(s[1])
		if err != nil {
			return m, err
		}
		size, err := hexNum(s[2])
		if err != nil {
			return m, err
		}
		if addr >= itcmStart && addr < mainStart {
			m.stubs += size
		}
	}
	slices.SortStableFunc(m.sections, func(a, b codeSection) int { return cmp.Compare(a.addr, b.addr) })
	if len(m.sections) == 0 {
		return m, errors.New("the map has no input sections in .text or .itcm")
	}
	return m, nil
}

func (m codeMap) at(addr int) *codeSection {
	i, found := slices.BinarySearchFunc(m.sections, addr, func(s codeSection, v int) int { return cmp.Compare(s.addr, v) })
	if !found {
		i--
	}
	if i < 0 || addr >= m.sections[i].addr+m.sections[i].size {
		return nil
	}
	return &m.sections[i]
}

// literalLoad recognizes LDR Rd, [PC, #offset].
func literalLoad(thumb bool, op int) bool {
	if thumb {
		return op&0xf800 == 0x4800
	}
	return op&0x0f7f0000 == 0x051f0000
}

// directCall recognizes BL and BLX with an offset. The profile lists the
// second halfword of a Thumb call, which is the one that jumps.
func directCall(thumb bool, op int) bool {
	if thumb {
		return op&0xf800 == 0xe800 || op&0xf800 == 0xf800
	}
	return op>>28 != 15 && op&0x0f000000 == 0x0b000000 || op>>25 == 0x7d
}

// unitFills are the totals of one function over a window.
type unitFills struct{ own, target, literal, steps int64 }

func (f unitFills) total() int64 { return f.own + f.target + f.literal }

// route is one profile directory.
type route struct {
	fills map[string]*unitFills
	info  routeInfo
}

type routeInfo struct {
	Dir         string  `json:"profile"`
	Start       int64   `json:"window_start"`
	End         int64   `json:"window_end"`
	Cycles      float64 `json:"cycles_per_frame"`
	Attributed  float64 `json:"attributed_percent"` // of the cycles, to a section of the map
	Calls       int     `json:"calls_checked"`      // distinct direct calls between functions
	Stray       int     `json:"calls_off_start"`    // that do not land on the start of one
	Opcodes     int     `json:"opcodes_checked,omitempty"`
	RecordedELF string  `json:"recorded_elf_sha256,omitempty"`
}

// readColumns calls row with these columns of a CSV file with a header: the
// labels as text, the others as numbers.
func readColumns(path string, labels, names []string, row func([]string, []int64) error) error {
	f, err := os.Open(path)
	if err != nil {
		return err
	}
	defer f.Close()
	in := bufio.NewScanner(f)
	if !in.Scan() {
		return errors.Join(fmt.Errorf("%s is empty", path), in.Err())
	}
	header := strings.Split(strings.TrimRight(in.Text(), "\r"), ",")
	for i, name := range header {
		if slices.Contains(header[:i], name) {
			return fmt.Errorf("%s has two columns %s", path, name)
		}
	}
	var index []int
	for _, name := range slices.Concat(labels, names) {
		at := slices.Index(header, name)
		if at < 0 {
			return fmt.Errorf("%s has no column %s", path, name)
		}
		index = append(index, at)
	}
	text, values := make([]string, len(labels)), make([]int64, len(names))
	for line := 2; in.Scan(); line++ {
		fields := strings.Split(strings.TrimRight(in.Text(), "\r"), ",")
		if len(fields) != len(header) {
			return fmt.Errorf("%s:%d: %d fields, expected %d", path, line, len(fields), len(header))
		}
		for i, at := range index {
			if i < len(labels) {
				text[i] = fields[at]
			} else if values[i-len(labels)], err = strconv.ParseInt(fields[at], 10, 64); err != nil {
				return fmt.Errorf("%s:%d: %w", path, line, err)
			}
		}
		if err := row(text, values); err != nil {
			return fmt.Errorf("%s:%d: %w", path, line, err)
		}
	}
	return in.Err()
}

// profileTable is a table of a profile with what holds in each of its rows,
// because the profiler counts both columns of a rule at the same place.
type profileTable struct {
	columns []string
	counts  int      // columns that cannot be negative. The others are adjustments.
	atMost  [][2]int // the first column counts some of what the second counts
	needs   [][2]int // the first column is a cost of what the second counts
}

func newProfileTable(counts, adjustments, atMost, needs string) profileTable {
	t := profileTable{columns: strings.Fields(counts + " " + adjustments), counts: len(strings.Fields(counts))}
	pairs := func(text string) (out [][2]int) {
		for _, rule := range strings.Fields(text) {
			a, b, _ := strings.Cut(rule, ":")
			out = append(out, [2]int{slices.Index(t.columns, a), slices.Index(t.columns, b)})
		}
		return out
	}
	t.atMost, t.needs = pairs(atMost), pairs(needs)
	return t
}

// A row of sites.csv sums up one instruction in one phase, a row of edges.csv
// its jumps to one target, and a row of data.csv its accesses to one block.
// The constants are the columns that readRoute uses.
const (
	sitePC, siteThumb, siteOpcode, siteSteps, siteModel = 0, 1, 2, 3, 4
	siteIFill, siteTargetFill, siteRFill, siteJumps     = 5, 6, 7, 8
	siteSwitches, siteTargetMiss, siteReads             = 9, 10, 11

	edgePC, edgeThumb, edgeTarget, edgeTargetThumb, edgeCount, edgeTargetMiss, edgeTargetFill, edgeRefill = 0, 1, 2, 3, 4, 5, 6, 7

	dataPC, dataThumb, dataBlock, dataReads, dataRMiss, dataWMiss = 0, 1, 2, 3, 5, 6
)

var (
	siteTable = newProfileTable("pc thumb opcode steps model ifill target_fill rfill jumps switches target_miss reads stores rmiss wmiss store_bus skipped fetches imiss",
		"refill_base "+ledgerColumns,
		"jumps:steps skipped:steps switches:jumps imiss:fetches target_miss:imiss target_fill:ifill rmiss:reads wmiss:stores",
		"ifill:imiss target_fill:target_miss target_miss:jumps refill_base:jumps rfill:rmiss store_bus:stores fetch_adjust:fetches read_adjust:reads store_adjust:stores")
	edgeTable = newProfileTable("pc thumb target target_thumb count target_miss target_fill", "refill_base", "", "target_fill:target_miss")
	dataTable = newProfileTable("pc thumb block reads stores rmiss wmiss store_bus", "", "rmiss:reads wmiss:stores", "store_bus:stores")

	dataKinds = []string{"cached", "uncached", "itcm", "dtcm"}
)

// ledgerColumns add up to the cycles of an instruction, with its fills.
const ledgerColumns = "legacy fetch_adjust read_adjust store_adjust thumb_half dtcm floor writeback maintenance external"

func (t profileTable) check(v []int64) error {
	for i, n := range v {
		if n > maxValue || n < -maxValue || n < 0 && i < t.counts {
			return fmt.Errorf("%d is not a plausible count", n)
		}
	}
	for _, r := range t.atMost {
		if v[r[0]] > v[r[1]] {
			return fmt.Errorf("%d %s of only %d %s", v[r[0]], t.columns[r[0]], v[r[1]], t.columns[r[1]])
		}
	}
	for _, r := range t.needs {
		if v[r[0]] != 0 && v[r[1]] == 0 {
			return fmt.Errorf("%d %s without %s", v[r[0]], t.columns[r[0]], t.columns[r[1]])
		}
	}
	return nil
}

// checkPlace rejects what is no address of an instruction.
func checkPlace(pc, thumb int64) error {
	if thumb > 1 || pc > math.MaxUint32 || pc%(4-2*thumb) != 0 {
		return fmt.Errorf("%#x with thumb %d is no address of an instruction", pc, thumb)
	}
	return nil
}

type flowSite struct{ phase, pc, thumb int64 }

// tally sums up the rows of one instruction. The order is that of the file,
// so the same profile always gets the same error.
type tally struct {
	sums  map[flowSite][5]int64
	order []flowSite
}

func (t *tally) add(key flowSite, values ...int64) {
	if t.sums == nil {
		t.sums = map[flowSite][5]int64{}
	}
	s, ok := t.sums[key]
	if !ok {
		t.order = append(t.order, key)
	}
	for i, v := range values {
		s[i] += v
	}
	t.sums[key] = s
}

// flow checks that the tables are whole: they describe the same jumps and
// the same accesses twice.
type flow struct {
	siteJumps, edgeJumps tally // jumps, switches, target_miss, target_fill, refill_base
	siteData, blockData  tally // reads, stores, rmiss, wmiss, store_bus
	targets              [][2]int64
	seen                 map[[6]int64]bool
	phases               map[string]int64
}

func newFlow() *flow { return &flow{seen: map[[6]int64]bool{}, phases: map[string]int64{}} }

// once numbers the phase and rejects a second row with the same key.
func (f *flow) once(table int64, phase string, key ...int64) (int64, error) {
	p, ok := f.phases[phase]
	if !ok {
		p = int64(len(f.phases))
		f.phases[phase] = p
	}
	id := [6]int64{table, p}
	copy(id[2:], key)
	if f.seen[id] {
		return p, errors.New("the row is there twice")
	}
	f.seen[id] = true
	return p, nil
}

func (f *flow) site(phase string, v []int64) error {
	if err := cmp.Or(siteTable.check(v), checkPlace(v[sitePC], v[siteThumb])); err != nil {
		return err
	}
	if v[siteSteps] == 0 {
		return errors.New("an instruction without steps")
	}
	if v[siteOpcode]>>(32-16*v[siteThumb]) != 0 {
		return fmt.Errorf("opcode %#x is too long", v[siteOpcode])
	}
	ledger := v[siteTable.counts:]
	sum := v[siteIFill] + v[siteRFill]
	for _, n := range ledger[1:] {
		sum += n
	}
	if sum != v[siteModel] {
		return fmt.Errorf("the cycles add up to %d, not to %d", sum, v[siteModel])
	}
	p, err := f.once(0, phase, v[sitePC], v[siteThumb], v[siteOpcode])
	key := flowSite{p, v[sitePC], v[siteThumb]}
	f.siteJumps.add(key, v[siteJumps], v[siteSwitches], v[siteTargetMiss], v[siteTargetFill], ledger[0])
	f.siteData.add(key, v[siteReads:siteReads+5]...)
	return err
}

func (f *flow) edge(phase string, v []int64) error {
	if err := cmp.Or(edgeTable.check(v), checkPlace(v[edgePC], v[edgeThumb]), checkPlace(v[edgeTarget], v[edgeTargetThumb])); err != nil {
		return err
	}
	if v[edgeCount] == 0 {
		return errors.New("a target without jumps to it")
	}
	switches := int64(0)
	if v[edgeThumb] != v[edgeTargetThumb] {
		switches = v[edgeCount]
	}
	p, err := f.once(1, phase, v[edgePC], v[edgeThumb], v[edgeTarget], v[edgeTargetThumb])
	f.edgeJumps.add(flowSite{p, v[edgePC], v[edgeThumb]}, v[edgeCount], switches, v[edgeTargetMiss], v[edgeTargetFill], v[edgeRefill])
	f.targets = append(f.targets, [2]int64{v[edgeTarget], v[edgeTargetThumb]})
	return err
}

func (f *flow) data(phase, kind string, v []int64) error {
	if err := cmp.Or(dataTable.check(v), checkPlace(v[dataPC], v[dataThumb])); err != nil {
		return err
	}
	k := slices.Index(dataKinds, kind)
	if k < 0 {
		return fmt.Errorf("%q is no kind of memory", kind)
	}
	if kind != "cached" && v[dataRMiss]+v[dataWMiss] != 0 {
		return fmt.Errorf("cache misses in %s memory", kind)
	}
	p, err := f.once(2, phase, v[dataPC], v[dataThumb], v[dataBlock], int64(k))
	f.blockData.add(flowSite{p, v[dataPC], v[dataThumb]}, v[dataReads:dataReads+5]...)
	return err
}

// agree compares sites.csv with another table for every instruction, not
// only in total.
func agree(sites, other tally, file, columns string) error {
	cut := "sites.csv and " + file + " do not belong together or are cut off"
	names := strings.Fields(columns)
	for _, key := range sites.order {
		for i, name := range names {
			if a, b := sites.sums[key][i], other.sums[key][i]; a != b {
				return fmt.Errorf("%s: %d %s at %#x, but %d in %s", cut, a, name, key.pc, b, file)
			}
		}
	}
	for _, key := range other.order {
		if _, ok := sites.sums[key]; !ok {
			return fmt.Errorf("%s: a row for %#x, which never ran", cut, key.pc)
		}
	}
	return nil
}

// jumps compares the jumps of both tables. What a jump lands on ran as well,
// so rows without jumps are missed too.
func (f *flow) jumps() error {
	const file = "edges.csv"
	if err := agree(f.siteJumps, f.edgeJumps, file, "jumps switches target_miss target_fill refill_base"); err != nil {
		return err
	}
	ran := map[[2]int64]bool{}
	for _, key := range f.siteJumps.order {
		ran[[2]int64{key.pc, key.thumb}] = true
	}
	for _, target := range f.targets {
		if !ran[target] {
			return fmt.Errorf("sites.csv and %s do not belong together or are cut off: a jump to %#x, which never ran", file, target[0])
		}
	}
	return nil
}

// executed compares every row of sites.csv with the linked code. A phase or
// an overlay can put another instruction at an address that had one before.
type executed struct {
	code  []armelf.Code
	ops   map[[2]int64]int // by pc and thumb
	wrong map[[2]int64]bool
	known int // instructions that the ELF has
}

func (e *executed) add(s *codeSection, pc, thumb, op int64) error {
	key := [2]int64{pc, thumb}
	if _, mixed := e.ops[[2]int64{pc, 1 - thumb}]; mixed && s != nil {
		return fmt.Errorf("%#x ran as ARM and as Thumb code", pc)
	}
	first, again := e.ops[key]
	if !again {
		e.ops[key] = int(op)
	}
	if have, ok := opcodeAt(e.code, pc, thumb != 0); ok {
		if !again {
			e.known++
		}
		if have != int(op) {
			e.wrong[key] = true
		}
	} else if again && first != int(op) {
		if s != nil {
			return fmt.Errorf("opcode %#x at %#x, which had %#x in an earlier row", op, pc, first)
		}
		// Memory outside the link can change. Then nothing is known of it.
		e.ops[key] = 0
	}
	return nil
}

// readRoute reads one profile and checks that it was measured on this link.
func readRoute(dir string, m codeMap, code []armelf.Code) (route, error) {
	r := route{fills: map[string]*unitFills{}, info: routeInfo{Dir: dir}}
	windows, entries := 0, int64(0)
	err := readColumns(filepath.Join(dir, "profile.csv"), nil, []string{"start", "end", "entries"}, func(_ []string, v []int64) error {
		windows++
		r.info.Start, r.info.End, entries = v[0], v[1], v[2]
		return nil
	})
	if err != nil {
		return r, err
	}
	frames := r.info.End - r.info.Start
	if windows != 1 || frames <= 0 || r.info.Start < 0 || r.info.End > maxValue {
		return r, fmt.Errorf("%s: expected one window of guest frames", dir)
	}
	if entries != frames {
		return r, fmt.Errorf("%s: incomplete, %d of %d guest frames", dir, entries, frames)
	}
	unit := func(s *codeSection) *unitFills {
		if s == nil || s.unit == "" {
			return &unitFills{}
		}
		f := r.fills[s.unit]
		if f == nil {
			f = &unitFills{}
			r.fills[s.unit] = f
		}
		return f
	}
	ran := executed{code: code, ops: map[[2]int64]int{}, wrong: map[[2]int64]bool{}}
	var cycles, attributed, fills int64
	checked := map[[2]int64]bool{}
	sums := newFlow()
	phase := []string{"phase"}
	err = readColumns(filepath.Join(dir, "sites.csv"), phase, siteTable.columns, func(text []string, v []int64) error {
		if err := sums.site(text[0], v); err != nil {
			return err
		}
		fills += v[siteIFill] + v[siteRFill]
		s := m.at(int(v[sitePC]))
		cycles += v[siteModel]
		if s != nil {
			attributed += v[siteModel]
		}
		f := unit(s)
		f.steps += v[siteSteps]
		f.own += v[siteIFill] - v[siteTargetFill]
		if literalLoad(v[siteThumb] != 0, int(v[siteOpcode])) {
			f.literal += v[siteRFill]
		}
		return ran.add(s, v[sitePC], v[siteThumb], v[siteOpcode])
	})
	if err != nil {
		return r, err
	}
	err = readColumns(filepath.Join(dir, "edges.csv"), phase, edgeTable.columns, func(text []string, v []int64) error {
		if err := sums.edge(text[0], v); err != nil {
			return err
		}
		to := m.at(int(v[edgeTarget]))
		unit(to).target += v[edgeTargetFill]
		op, ok := ran.ops[[2]int64{v[edgePC], v[edgeThumb]}]
		from := m.at(int(v[edgePC]))
		if !ok || !directCall(v[edgeThumb] != 0, op) || to == nil || to.function == "" || from == to {
			return nil
		}
		if key := [2]int64{v[edgePC], v[edgeTarget]}; !checked[key] {
			checked[key] = true
			r.info.Calls++
			if int(v[edgeTarget]) != to.addr {
				r.info.Stray++
			}
		}
		return nil
	})
	if err != nil {
		return r, err
	}
	if err := sums.jumps(); err != nil {
		return r, fmt.Errorf("%s: %w", dir, err)
	}
	// The saving does not need this table, so a profile may come without it.
	err = readColumns(filepath.Join(dir, "data.csv"), []string{"phase", "kind"}, dataTable.columns, func(text []string, v []int64) error {
		return sums.data(text[0], text[1], v)
	})
	if err == nil {
		if err = agree(sums.siteData, sums.blockData, "data.csv", "reads stores rmiss wmiss store_bus"); err != nil {
			err = fmt.Errorf("%s: %w", dir, err)
		}
	}
	if err != nil && !errors.Is(err, fs.ErrNotExist) {
		return r, err
	}
	r.info.Opcodes = ran.known
	if fills > cycles {
		return r, fmt.Errorf("%s: %d cycles of fills in a total of %d", dir, fills, cycles)
	}
	switch {
	case code != nil && r.info.Opcodes == 0:
		return r, fmt.Errorf("%s: no executed instruction is in the ELF", dir)
	case len(ran.wrong) > 0:
		return r, fmt.Errorf("%s was not measured on this ELF: %d of %d executed instructions differ", dir, len(ran.wrong), r.info.Opcodes)
	case r.info.Calls == 0:
		return r, fmt.Errorf("%s: no direct call between functions of the map, so the profile cannot be tied to it", dir)
	case r.info.Stray*100 > r.info.Calls*maxStray:
		return r, fmt.Errorf("%s was not measured on this map: %d of %d direct calls miss the start of a function", dir, r.info.Stray, r.info.Calls)
	}
	r.info.Cycles = float64(cycles) / float64(frames)
	if cycles > 0 {
		r.info.Attributed = 100 * float64(attributed) / float64(cycles)
	}
	return r, nil
}

func opcodeAt(code []armelf.Code, pc int64, thumb bool) (int, bool) {
	width := int64(4)
	if thumb {
		width = 2
	}
	for _, c := range code {
		if at := pc - int64(c.Address); at >= 0 && at+width <= int64(len(c.Data)) {
			if thumb {
				return int(le.Uint16(c.Data[at:])), true
			}
			return int(le.Uint32(c.Data[at:])), true
		}
	}
	return 0, false
}

// trainImage is one linked image with the profiles measured on it.
type trainImage struct {
	code   codeMap
	routes []route
	saving map[string]float64 // for each unit, mean of the routes
	info   trainInfo
	notes  []string
}

// ran says whether the routes of this image executed the function.
func (t trainImage) ran(key string) bool {
	for _, r := range t.routes {
		if f := r.fills[key]; f != nil && f.steps > 0 {
			return true
		}
	}
	return false
}

// window describes the routes, to compare them between images.
func (t trainImage) window() string {
	var out []string
	for _, r := range t.routes {
		out = append(out, fmt.Sprintf("%s %d-%d", filepath.Base(filepath.Clean(r.info.Dir)), r.info.Start, r.info.End))
	}
	slices.Sort(out)
	return strings.Join(out, ", ")
}

type trainInfo struct {
	Map      string      `json:"map"`
	MapHash  string      `json:"map_sha256"`
	ELF      string      `json:"elf,omitempty"`
	ELFHash  string      `json:"elf_sha256,omitempty"`
	Scale    float64     `json:"scale"` // to the first image
	Profiles []routeInfo `json:"profiles"`
}

func fileHash(path string) (string, error) {
	data, err := os.ReadFile(path)
	return fmt.Sprintf("%x", sha256.Sum256(data)), err
}

// recordedHash reads what `shasum -a 256 game.elf >DIR/elf.sha256` wrote.
func recordedHash(dir string) (string, error) {
	path := filepath.Join(dir, "elf.sha256")
	text, err := read(path)
	if errors.Is(err, fs.ErrNotExist) {
		return "", nil
	}
	if err != nil {
		return "", err
	}
	text = strings.TrimSpace(text)
	hash, _, _ := strings.Cut(text, " ")
	if strings.Contains(text, "\n") || len(hash) != 64 || strings.Trim(hash, "0123456789abcdef") != "" {
		return "", fmt.Errorf("%s: expected one SHA-256 line", path)
	}
	return hash, nil
}

// checkSymbols compares a map with an ELF: where both name a function, one
// of that name has to start with its section. Both can have several, and the
// compiler can have added to either name.
func checkSymbols(m codeMap, image armelf.Image) error {
	type start struct {
		name string
		addr int
	}
	named, at := set{}, map[start]bool{}
	for _, s := range image.Symbols {
		if s.Kind == 2 {
			named[s.Name] = true
			at[start{plainName(s.Name), int(s.Address)}] = true
		}
	}
	shared := 0
	for _, s := range m.sections {
		if !named[s.function] {
			continue
		}
		shared++
		if !at[start{plainName(s.function), s.addr}] {
			return fmt.Errorf("%s is at %#x in the map and elsewhere in the ELF", s.function, s.addr)
		}
	}
	if shared == 0 {
		return errors.New("the map and the ELF share no function")
	}
	return nil
}

// distinctRoutes rejects a route that would count more than once in the mean:
// one folder under two names, or a copy of a recording. A window has as many
// cycles as the route took, so two routes never give the same tables.
func distinctRoutes(dirs []string) error {
	var folders []fs.FileInfo
	recorded := map[string]string{}
	for _, dir := range dirs {
		// The readers join names to dir, which drops a/.. without following a.
		folder, err := os.Stat(filepath.Clean(dir))
		if err != nil {
			return err
		}
		for i, other := range folders {
			if os.SameFile(folder, other) {
				if filepath.Clean(dir) == filepath.Clean(dirs[i]) {
					return fmt.Errorf("%s is given twice", dir)
				}
				return fmt.Errorf("%s is given twice, it is the same folder as %s,", dir, dirs[i])
			}
		}
		folders = append(folders, folder)
		// The tables that the saving comes from. data.csv is optional.
		var hashes string
		for _, name := range []string{"profile.csv", "sites.csv", "edges.csv"} {
			hash, err := fileHash(filepath.Join(dir, name))
			if err != nil {
				return err
			}
			hashes += hash
		}
		if other, ok := recorded[hashes]; ok {
			return fmt.Errorf("%s has the same recording as %s, which would count twice", dir, other)
		}
		recorded[hashes] = dir
	}
	return nil
}

// readTraining reads one --train value, MAP[,ELF]=DIR[,DIR...].
func readTraining(value string, attributes bool) (trainImage, error) {
	var t trainImage
	left, right, ok := strings.Cut(value, "=")
	files, dirs := strings.Split(left, ","), strings.Split(right, ",")
	if !ok || len(files) > 2 || slices.Contains(files, "") || slices.Contains(dirs, "") {
		return t, fmt.Errorf("expected --train MAP[,ELF]=DIR[,DIR...], got %q", value)
	}
	t.info.Map = files[0]
	text, err := read(files[0])
	if err != nil {
		return t, err
	}
	t.info.MapHash = fmt.Sprintf("%x", sha256.Sum256([]byte(text)))
	if t.code, err = readCodeMap(text, attributes); err != nil {
		return t, fmt.Errorf("%s: %w", files[0], err)
	}
	var code []armelf.Code
	if len(files) == 2 {
		t.info.ELF = files[1]
		if t.info.ELFHash, err = fileHash(files[1]); err != nil {
			return t, err
		}
		image, err := armelf.Read(files[1], false)
		if err != nil {
			return t, err
		}
		if err := checkSymbols(t.code, image); err != nil {
			return t, fmt.Errorf("%s does not belong to %s: %w", files[0], files[1], err)
		}
		if code, err = armelf.ReadCode(files[1]); err != nil {
			return t, err
		}
	}
	t.saving = map[string]float64{}
	if err := distinctRoutes(dirs); err != nil {
		return t, fmt.Errorf("%w for %s", err, files[0])
	}
	for _, dir := range dirs {
		recorded, err := recordedHash(dir)
		if err != nil {
			return t, err
		}
		if recorded != "" && t.info.ELFHash != "" && recorded != t.info.ELFHash {
			return t, fmt.Errorf("%s was recorded with another ELF than %s", dir, files[1])
		}
		if recorded != "" && t.info.ELF == "" {
			t.notes = append(t.notes, fmt.Sprintf("%s was not verified, because --train names no ELF for %s", filepath.Join(dir, "elf.sha256"), t.info.Map))
		}
		r, err := readRoute(dir, t.code, code)
		if err != nil {
			return t, err
		}
		r.info.RecordedELF = recorded
		frames := float64(r.info.End - r.info.Start)
		for key, f := range r.fills {
			t.saving[key] += float64(f.total()) / frames / float64(len(dirs))
		}
		t.routes = append(t.routes, r)
		t.info.Profiles = append(t.info.Profiles, r.info)
	}
	return t, nil
}

// training holds every image, the first one as the reference.
type training []trainImage

func readTrainings(values []string, attributes bool) (training, error) {
	var out training
	for _, v := range values {
		t, err := readTraining(v, attributes)
		if err != nil {
			return nil, err
		}
		for _, other := range out {
			if other.info.MapHash == t.info.MapHash {
				return nil, fmt.Errorf("%s and %s are the same map, give its profiles together", other.info.Map, t.info.Map)
			}
		}
		out = append(out, t)
	}
	return out, out.scale()
}

// warnings are doubts about the training that do not stop fit.
func (t training) warnings() []string {
	var out []string
	for _, image := range t {
		out = append(out, image.notes...)
		if have, want := image.window(), t[0].window(); have != want {
			out = append(out, fmt.Sprintf("different routes: %s has %s, but %s has %s. The smallest saving of all images counts, so measure each on the same routes and give their folders the same names", t[0].info.Map, want, image.info.Map, have))
		}
		if s := image.info.Scale; s < lowScale || s > highScale {
			out = append(out, fmt.Sprintf("%s needs a scale of %.2f. The same routes give about 1", image.info.Map, s))
		}
	}
	return out
}

// scale makes images comparable. Each has other code in ITCM, so the code
// that stays in main RAM competes for the cache with another set of lines.
// The functions that both images ran from main RAM show by how much.
func (t training) scale() error {
	for i := range t {
		t[i].info.Scale = 1
		if i == 0 {
			continue
		}
		var first, here, firstAll, hereAll float64
		// Rounding depends on the order of a sum. Never add in map order.
		for _, key := range sortedKeys(t[0].code.units) {
			if t[0].code.units[key].fast == 0 {
				firstAll += t[0].saving[key]
			}
		}
		for _, key := range sortedKeys(t[i].code.units) {
			a, b := t[0].code.units[key], t[i].code.units[key]
			if b.fast == 0 {
				hereAll += t[i].saving[key]
			}
			if a != nil && a.fast == 0 && b.fast == 0 && a.size == b.size && t[0].ran(key) && t[i].ran(key) {
				first += t[0].saving[key]
				here += t[i].saving[key]
			}
		}
		pair := fmt.Sprintf("%s and %s", t[0].info.Map, t[i].info.Map)
		if first <= 0 || here <= 0 || first < minShared*firstAll || here < minShared*hereAll {
			return fmt.Errorf("%s cannot be compared: functions that both ran from main RAM have %.0f of %.0f and %.0f of %.0f fill cycles per frame, less than %.0f%%",
				pair, first, firstAll, here, hereAll, 100*minShared)
		}
		s := first / here
		if s < minScale || s > maxScale {
			return fmt.Errorf("%s cannot be compared: the same functions have %.0f and %.0f fill cycles per frame, a scale of %.3g outside %v to %v. Were the routes the same?",
				pair, first, here, s, minScale, maxScale)
		}
		t[i].info.Scale = s
	}
	return nil
}

// Where a saving comes from. Everything but basisMeasured falls back to the
// static weight: no sample does not mean that a function is cold.
const (
	basisMeasured = "measured"
	basisITCM     = "fallback: only seen in ITCM"
	basisIdle     = "fallback: no training window ran it"
	basisChanged  = "fallback: size changed since training"
	basisAbsent   = "fallback: not in any training image"
)

// estimate returns the saving of a function of this size. Of several images
// that ran it in main RAM the smallest scaled saving counts: conflicts of one
// particular link should not promise a gain that others do not show. An image
// whose routes did not run it knows nothing about it.
func (t training) estimate(key string, size int) (saving float64, basis string) {
	var measured, itcm, changed, idle, known bool
	for _, image := range t {
		u := image.code.units[key]
		switch {
		case u == nil:
			continue
		case u.size != size:
			changed = changed || image.ran(key)
		case !image.ran(key):
			idle = true
		case u.fast > 0:
			itcm = true
		default:
			if s := image.saving[key] * image.info.Scale; !measured || s < saving {
				saving = s
			}
			measured = true
		}
		known = true
	}
	switch {
	case measured:
		return saving, basisMeasured
	case itcm:
		return 0, basisITCM
	case changed || known && !idle:
		return 0, basisChanged
	case idle:
		return 0, basisIdle
	}
	return 0, basisAbsent
}

// ran says whether any profile executed the function, wherever it was.
func (t training) ran(key string) bool {
	return slices.ContainsFunc(t, func(image trainImage) bool { return image.ran(key) })
}
