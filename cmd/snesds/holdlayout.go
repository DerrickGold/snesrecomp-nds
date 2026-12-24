package main

import (
	"encoding/json"
	"flag"
	"fmt"
	"math"
	"os"
	"path"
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
//
// A function that moved into ITCM leaves a hole, which fill takes up like
// that of a removed section. The hole loses whole ways, which changes no
// cache position. A function that came back from ITCM has no reference
// position, so it follows the held sections with the new ones.

// holdSection is one input section of a linker map.
type holdSection struct {
	File, Name string // the file as a linker script names it, and the section
	Addr, Size int
	Object     string // set by matchLinks: what identifies File across links, if not its name
	Moved      bool   // set by matchLinks: the other link has this function in ITCM
}

func (s holdSection) object() string {
	if s.Object != "" {
		return s.Object
	}
	return s.File
}

func (s holdSection) key() string { return s.object() + "(" + s.Name + ")" }

// placed names the section for the ordering file, which the next link reads.
func (s holdSection) placed() string {
	if ltoObject(s.File) != "" {
		return s.key()
	}
	if extracted(s.File) {
		// A pattern that matches only this file. ld can also take a plain
		// name in a script as an input file, and with these objects that
		// made the held link load archive members the ordinary one did not.
		return strings.TrimSuffix(s.File, "o") + "[o](" + s.Name + ")"
	}
	return s.File + "(" + s.Name + ")"
}

// function is the part of a section name after .text. or .itcm.
func (s holdSection) function() string {
	if p := strings.SplitN(s.Name, ".", 3); len(p) == 3 {
		return p[2]
	}
	return ""
}

// extracted tells whether itcm-objects wrote this object: build_arm9.sh puts
// its copies of archive members in a folder named itcm.
func extracted(file string) bool {
	return !strings.Contains(file, ":") && path.Base(path.Dir(file)) == "itcm"
}

// ltoObject returns a pattern for all code GCC generated at link time, or "".
// Those objects have a random name in every link, and their number is only
// that of a partition, so neither says where a section came from. Section
// names have to: GCC keeps the names of functions unique over the partitions.
func ltoObject(file string) string {
	for _, end := range []string{".ltrans.o", ".lto.o"} {
		if strings.HasSuffix(file, end) {
			return "*" + end
		}
	}
	return ""
}

// matchLinks finds the objects and functions that both links have under
// different names. Moving one function to ITCM replaces the archive member it
// is in, LIB:X.o, by a changed copy, DIR/itcm/X.o, for all its sections.
//
// The maps do not name the archive of a copy, and another archive or folder
// can also have an X.o. But all copies come from one archive. So it is the
// one that most often has the same member, with a section in common, in the
// other link and not in the copy's own.
func matchLinks(reference, current map[string][]holdSection) {
	links := []map[string][]holdSection{reference, current}
	files := []map[string]set{{}, {}}
	for i, link := range links {
		for _, list := range link {
			for j := range list {
				s := &list[j]
				s.Object = ltoObject(s.File)
				if files[i][s.File] == nil {
					files[i][s.File] = set{}
				}
				files[i][s.File][s.function()] = true
			}
		}
	}
	votes := map[string]int{}
	for i, own := range files {
		for file, names := range own {
			if !extracted(file) {
				continue
			}
			for other, otherNames := range files[1-i] {
				lib, member, _ := strings.Cut(other, ":")
				if member != path.Base(file) || own[other] != nil {
					continue
				}
				for name := range names {
					if otherNames[name] {
						votes[lib]++
						break
					}
				}
			}
		}
	}
	source, most := "", 0
	for lib, n := range votes {
		if n > most {
			source, most = lib, n
		} else if n == most {
			source = "" // a tie, unless a later archive has more
		}
	}
	for i, link := range links {
		for _, list := range link {
			for j := range list {
				s := &list[j]
				member := source + ":" + path.Base(s.File)
				if source != "" && extracted(s.File) && files[i][member] == nil && files[1-i][s.File] == nil {
					s.Object = member
				}
			}
		}
	}
	for i, link := range links {
		fast := set{}
		for _, s := range links[1-i][".itcm"] {
			fast[s.object()+"("+s.function()+")"] = true
		}
		for j := range link[".text"] {
			s := &link[".text"][j]
			s.Moved = s.function() != "" && fast[s.object()+"("+s.function()+")"]
		}
	}
}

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
	mergedRE    = regexp.MustCompile(`\.(str|cst)[0-9]+(\.[0-9]+)?$`)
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

	// The ordinary link's output section is the held bytes, those from ITCM,
	// the unmatched ones of this link, and the rest: fill, linker stubs, and
	// merged strings and constants.
	Bytes         int             `json:"output_bytes"`
	Percent       float64         `json:"held_percent"` // of Bytes
	ToITCM        int             `json:"moved_to_itcm_sections"`
	ToITCMBytes   int             `json:"moved_to_itcm_bytes"` // in the reference
	FromITCM      int             `json:"moved_from_itcm_sections"`
	FromITCMBytes int             `json:"moved_from_itcm_bytes"`
	LostBytes     int             `json:"unmatched_bytes"` // of this link
	RestBytes     int             `json:"unplaceable_bytes"`
	Unmatched     []holdUnmatched `json:"unmatched"`
}

// holdUnmatched is a section that is not held and did not move to or from ITCM.
type holdUnmatched struct {
	Link    string `json:"link"` // this or reference
	File    string `json:"file"`
	Section string `json:"section"`
	Bytes   int    `json:"bytes"`
	Reason  string `json:"reason"`
}

// holdOrder writes the ordering statements for one output section and
// reports what they hold.
func holdOrder(b *strings.Builder, output string, way int, reference, current []holdSection) holdReport {
	r := holdReport{Output: output, Way: way, Unmatched: []holdUnmatched{}}
	index := func(list []holdSection) (map[string][]holdSection, set) {
		keys, objects := map[string][]holdSection{}, set{}
		for _, s := range list {
			keys[s.key()] = append(keys[s.key()], s)
			objects[s.object()] = true
		}
		return keys, objects
	}
	refKeys, refObjects := index(reference)
	curKeys, curObjects := index(current)
	unmatched := func(link string, s holdSection, reason string) {
		r.Unmatched = append(r.Unmatched, holdUnmatched{link, s.File, s.Name, s.Size, reason})
	}
	missing := func(s holdSection, objects set, other string) string {
		switch {
		case mergedRE.MatchString(s.Name):
			return "merged strings, which the linker puts where the first of them is"
		case objects[s.object()]:
			return "the object has no such section in " + other
		case extracted(s.File) && s.Object == "":
			return "the maps do not tell which archive this extracted object is from"
		}
		return "the object has nothing in this output section of " + other
	}
	repeats := set{}
	for _, s := range current {
		k := s.key()
		switch {
		case len(refKeys[k]) == 0 && s.Moved:
			r.FromITCM++
			r.FromITCMBytes += s.Size
		case len(refKeys[k]) == 0:
			r.New++
			r.LostBytes += s.Size
			unmatched("this", s, missing(s, refObjects, "the reference"))
		case len(refKeys[k]) > 1 || len(curKeys[k]) > 1:
			repeats[k] = true
			r.LostBytes += s.Size
			reason := "the object has several sections of this name"
			if ltoObject(s.File) != "" {
				reason = "several LTO partitions have a section of this name"
			}
			unmatched("this", s, reason)
		}
	}
	r.Ambiguous = len(repeats)
	fmt.Fprintf(b, "%s : {\n", output)
	for _, s := range reference {
		k := s.key()
		switch {
		case len(curKeys[k]) == 0 && s.Moved:
			r.ToITCM++
			r.ToITCMBytes += s.Size
		case len(curKeys[k]) == 0:
			r.Removed++
			unmatched("reference", s, missing(s, curObjects, "this link"))
		case !repeats[k]:
			now := curKeys[k][0]
			if now.Size != s.Size {
				r.Changed++
			}
			// Fill to the reference address modulo the way, then place.
			// Inside an output section, arithmetic on the location counter
			// uses its offset from the section's start, which need not be
			// on a way boundary. ALIGN works on the address: fill up to the
			// target in this way if it is still ahead, otherwise in the next.
			at := s.Addr & (way - 1)
			fmt.Fprintf(b, "  . = ((ABSOLUTE(.) & 0x%x) != 0 && (ABSOLUTE(.) & 0x%x) <= 0x%x) ? ALIGN(0x%x) - 0x%x + 0x%x : ALIGN(0x%x) + 0x%x;\n  %s\n",
				way-1, way-1, at, way, way, at, way, at, now.placed())
			r.Held++
			r.HeldBytes += now.Size
		}
	}
	b.WriteString("}\n")
	return r
}

// outputSize is the size of an output section in a map.
func outputSize(text, output string) int {
	for line := range strings.Lines(text) {
		if m := mapOutputRE.FindStringSubmatch(line); m != nil && m[1] == output {
			n, _ := strconv.ParseInt(m[3], 16, 64)
			return int(n)
		}
	}
	return 0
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
	outputs := map[string]bool{".itcm": true} // only to see what moved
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
	matchLinks(ref, cur)
	var b strings.Builder
	b.WriteString("/* snesds hold-layout: keep shared sections at the reference's cache positions. */\n")
	var reports []holdReport
	for _, o := range holdOutputs {
		way := *codeWay
		if o.data {
			way = *dataWay
		}
		if len(ref[o.name]) != 0 {
			r := holdOrder(&b, o.name, way, ref[o.name], cur[o.name])
			r.Bytes = outputSize(curText, o.name)
			r.RestBytes = r.Bytes - r.HeldBytes - r.FromITCMBytes - r.LostBytes
			if r.Bytes > 0 {
				r.Percent = math.Round(1000*float64(r.HeldBytes)/float64(r.Bytes)) / 10
			}
			reports = append(reports, r)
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
