package main

import (
	"encoding/json"
	"flag"
	"fmt"
	"os"
	"regexp"
	"strconv"
	"strings"
)

// A small code change moves everything linked after it. The ARM946E-S
// caches choose a line by address modulo the way size (2 KiB of
// instructions, 1 KiB of data), so a change of a few bytes can cost more
// time than it saves, and a measurement then shows the layout rather than
// the change. hold-layout writes a GNU ld --section-ordering-file that puts
// every input section this link shares with a reference link in the
// reference's order, each at its reference address modulo the way size.
// A section that changed size keeps its start. Fill bytes take up what
// shrank or was removed; a section that grew pushes the next one into the
// next way. New sections follow in the linker's own order.

// holdSection is one input section of a linker map.
type holdSection struct {
	File, Name string // the file as a linker script names it, and the section
	Addr, Size int
}

func (s holdSection) key() string { return s.File + "(" + s.Name + ")" }

// The output sections hold-layout arranges, with the cache way that maps them.
var holdOutputs = []struct {
	name string
	data bool
}{{".text", false}, {".rodata", true}, {".data", true}, {".bss", true}}

var (
	mapOutputRE = regexp.MustCompile(`^(\.\S+)\s+0x([0-9a-f]+)\s+0x([0-9a-f]+)`)
	mapInputRE  = regexp.MustCompile(`^ (\.\S+)\s+0x([0-9a-f]+)\s+0x([0-9a-f]+)\s+(\S.*)$`)
	mapWrapRE   = regexp.MustCompile(`^\s+0x([0-9a-f]+)\s+0x([0-9a-f]+)\s+(\S.*)$`)
	mapNameRE   = regexp.MustCompile(`^ (\.\S+)$`)
	mapMemberRE = regexp.MustCompile(`^(.+\.a)\(([^()]+)\)$`)
)

// mapSections lists the input sections of these output sections in link
// order. Linker stubs, merged strings and constants and empty sections are
// left out: a script cannot place them by file.
func mapSections(text string, outputs map[string]bool) map[string][]holdSection {
	found := map[string][]holdSection{}
	output, pending := "", ""
	add := func(name, addr, size, file string) {
		a, _ := strconv.ParseInt(addr, 16, 64)
		n, _ := strconv.ParseInt(size, 16, 64)
		if m := mapMemberRE.FindStringSubmatch(file); m != nil {
			file = m[1] + ":" + m[2]
		}
		if n == 0 || strings.ContainsAny(file, " \t\"()") || strings.HasPrefix(name, ".rodata.str") ||
			strings.HasPrefix(name, ".rodata.cst") {
			return
		}
		found[output] = append(found[output], holdSection{File: file, Name: name, Addr: int(a), Size: int(n)})
	}
	for line := range strings.Lines(text) {
		line = strings.TrimRight(line, "\r\n")
		if line == "" {
			continue
		}
		if line[0] != ' ' {
			output, pending = "", ""
			if m := mapOutputRE.FindStringSubmatch(line); m != nil && outputs[m[1]] {
				output = m[1]
			}
			continue
		}
		if output == "" {
			continue
		}
		if pending != "" {
			if m := mapWrapRE.FindStringSubmatch(line); m != nil {
				add(pending, m[1], m[2], m[3])
			}
			pending = ""
			continue
		}
		if m := mapInputRE.FindStringSubmatch(line); m != nil {
			add(m[1], m[2], m[3], m[4])
		} else if m := mapNameRE.FindStringSubmatch(line); m != nil {
			pending = m[1]
		}
	}
	return found
}

type holdReport struct {
	Output    string `json:"output"`
	Held      int    `json:"held_sections"`
	HeldBytes int    `json:"held_bytes"`
	Changed   int    `json:"changed_sections"` // held, at a new size
	Removed   int    `json:"removed_sections"`
	New       int    `json:"new_sections"`
	Ambiguous int    `json:"ambiguous_sections"`
	Way       int    `json:"way_bytes"`
}

// holdOrder writes the ordering statements for one output section and
// reports what they hold.
func holdOrder(b *strings.Builder, output string, way int, reference, current []holdSection) holdReport {
	r := holdReport{Output: output, Way: way}
	count := func(list []holdSection) map[string]int {
		n := map[string]int{}
		for _, s := range list {
			n[s.key()]++
		}
		return n
	}
	refCount, curCount := count(reference), count(current)
	size := map[string]int{}
	for _, s := range current {
		size[s.key()] = s.Size
	}
	for k, n := range curCount {
		if n > 1 || refCount[k] > 1 {
			r.Ambiguous++
		} else if refCount[k] == 0 {
			r.New++
		}
	}
	fmt.Fprintf(b, "%s : {\n", output)
	for _, s := range reference {
		k := s.key()
		switch {
		case refCount[k] > 1 || curCount[k] > 1:
		case curCount[k] == 0:
			r.Removed++
		default:
			if size[k] != s.Size {
				r.Changed++
			}
			// Fill to the reference address modulo the way, then place.
			// Inside an output section, arithmetic on the location counter
			// uses its offset from the section's start, which need not be
			// on a way boundary. ALIGN works on the address: fill up to the
			// target in this way if it is still ahead, otherwise in the next.
			at := s.Addr & (way - 1)
			fmt.Fprintf(b, "  . = ((ABSOLUTE(.) & 0x%x) != 0 && (ABSOLUTE(.) & 0x%x) <= 0x%x) ? ALIGN(0x%x) - 0x%x + 0x%x : ALIGN(0x%x) + 0x%x;\n  %s(%s)\n",
				way-1, way-1, at, way, way, at, way, at, s.File, s.Name)
			r.Held++
			r.HeldBytes += size[k]
		}
	}
	b.WriteString("}\n")
	return r
}

// holdLayout writes the ordering file and prints what it holds.
func holdLayout(args []string) error {
	f := flag.NewFlagSet("hold-layout", flag.ContinueOnError)
	reference := f.String("reference", "", "map of the reference link")
	current := f.String("map", "", "map of this program's ordinary link")
	out := f.String("output", "", "section ordering file to write, for -Wl,--section-ordering-file")
	codeWay := f.Int("code-way", 2048, "bytes of one instruction cache way")
	dataWay := f.Int("data-way", 1024, "bytes of one data cache way")
	if err := parse(f, args, 0); err != nil {
		return err
	}
	if err := required(f, "reference", "map", "output"); err != nil {
		return err
	}
	for _, way := range []int{*codeWay, *dataWay} {
		if way <= 0 || way&(way-1) != 0 {
			return fmt.Errorf("cache ways must be powers of two")
		}
	}
	outputs := map[string]bool{}
	for _, o := range holdOutputs {
		outputs[o.name] = true
	}
	refText, err := read(*reference)
	if err != nil {
		return err
	}
	curText, err := read(*current)
	if err != nil {
		return err
	}
	ref, cur := mapSections(refText, outputs), mapSections(curText, outputs)
	if len(ref[".text"]) == 0 || len(cur[".text"]) == 0 {
		return fmt.Errorf("both maps need input sections in .text")
	}
	var b strings.Builder
	b.WriteString("/* snesds hold-layout: keep shared sections at the reference's cache positions. */\n")
	var reports []holdReport
	for _, o := range holdOutputs {
		way := *codeWay
		if o.data {
			way = *dataWay
		}
		if len(ref[o.name]) != 0 {
			reports = append(reports, holdOrder(&b, o.name, way, ref[o.name], cur[o.name]))
		}
	}
	if err := writeText(*out, b.String()); err != nil {
		return err
	}
	shown, err := json.MarshalIndent(reports, "", " ")
	if err == nil {
		_, err = fmt.Fprintln(os.Stdout, string(shown))
	}
	return err
}
