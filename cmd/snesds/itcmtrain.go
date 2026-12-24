package main

import (
	"cmp"
	"flag"
	"fmt"
	"maps"
	"os"
	"path/filepath"
	"slices"
	"strings"
)

// A function shows its saving only while it is in main RAM. Training links
// the program without its ITCM functions if the heap has room for them.
// Otherwise two links each move half of them out and put other code in
// their place, so that main RAM keeps its size and every function is in main
// RAM in at least one of the two.

// trainReserve is what a training image keeps above its boot heap. The need
// is a floor: an image 1,877 bytes above it linked and did not start.
const trainReserve = 8192

type trainingImage struct {
	File string `json:"file"`
	Out  int    `json:"bytes_out"` // of ITCM, compared with the map
	In   int    `json:"bytes_in"`
	Left int    `json:"functions_out"`

	keep, add set // units
}

type trainingPlan struct {
	Case      string          `json:"case"` // "empty" or "rotate"
	FreeHeap  int             `json:"heap_free"`
	Need      int             `json:"heap_need"`
	Reserve   int             `json:"reserve"`
	Functions int             `json:"itcm_functions"`
	Bytes     int             `json:"itcm_function_bytes"`
	Required  int             `json:"required_functions"` // never measured
	Images    []trainingImage `json:"images"`
}

func planTraining(list []candidate, free, need, reserve int) (trainingPlan, error) {
	plan := trainingPlan{Case: "empty", FreeHeap: free, Need: need, Reserve: reserve}
	list = slices.Clone(list)
	slices.SortFunc(list, func(a, b candidate) int {
		return cmp.Or(cmp.Compare(b.size, a.size), strings.Compare(a.unit, b.unit))
	})
	var fast, slow []candidate
	for _, c := range list {
		switch {
		case c.fast && c.required:
			plan.Required++
		case c.fast:
			fast = append(fast, c)
			plan.Functions++
			plan.Bytes += c.size
		case c.enters:
			slow = append(slow, c)
		}
	}
	if len(fast) == 0 {
		return plan, fmt.Errorf("no function in ITCM can move: this image already trains all of them")
	}
	spare := free - need - reserve
	if plan.Bytes <= spare {
		plan.Images = []trainingImage{{Out: plan.Bytes, Left: len(fast), keep: set{}, add: set{}}}
		return plan, nil
	}
	plan.Case = "rotate"
	plan.Images = []trainingImage{{keep: set{}, add: set{}}, {keep: set{}, add: set{}}}
	for _, c := range fast {
		out, stay := &plan.Images[0], &plan.Images[1]
		if out.Out > stay.Out {
			out, stay = stay, out
		}
		out.Out += c.size
		out.Left++
		stay.keep[c.unit] = true
	}
	// No filler in both, or neither image would have it in main RAM.
	used := set{}
	for i := range plan.Images {
		image := &plan.Images[i]
		for _, c := range slow {
			if !used[c.unit] && image.In+c.size <= image.Out {
				used[c.unit], image.add[c.unit] = true, true
				image.In += c.size
			}
		}
		// The program itself starts with this heap. Allow for padding.
		if loss := image.Out - image.In; loss > max(64, spare) {
			return plan, fmt.Errorf("a rotation image would lose %d bytes of heap, with %d to spare", loss, spare)
		}
	}
	return plan, nil
}

// trainingList names what one image has in ITCM.
func trainingList(list []candidate, kept []string, image trainingImage) string {
	var b strings.Builder
	b.WriteString("# Written by snesds itcm-train for SNESDS_ITCM_TRAIN. For measuring, not for release.\n")
	for _, line := range kept {
		b.WriteString(line + "\n")
	}
	for _, c := range list {
		if c.shared {
			continue
		}
		mark := "?"
		if c.fast && c.required {
			mark = "!"
		} else if !image.keep[c.unit] && !image.add[c.unit] {
			continue
		}
		fmt.Fprintf(&b, "%s%s@%s\n", mark, c.function, c.member)
	}
	return b.String()
}

// trainingHeader does the same for source attributes. Everything else that a
// header could move is held out, also what the header of this program did.
func trainingHeader(m codeMap, list []candidate, marks []listEntry, image trainingImage) string {
	in, cold := set{}, set{}
	for _, c := range list {
		if c.fast && c.required || image.keep[c.unit] || image.add[c.unit] {
			in[c.unit] = true
		} else if c.fast {
			cold[c.unit] = true
		}
	}
	for _, e := range marks {
		if name := plainName(e.Name); e.Speed && !in[name] && m.units[name] != nil {
			cold[name] = true
		}
	}
	var b strings.Builder
	b.WriteString("/* Written by snesds itcm-train, for SNESDS_FIT_HEADER. For measuring, not for release. */\n")
	for _, name := range slices.Sorted(maps.Keys(cold)) {
		fmt.Fprintf(&b, "#define SNESDS_COLD_%s ~,\n", name)
	}
	for _, c := range list {
		if in[c.unit] && c.enters {
			fmt.Fprintf(&b, "#define SNESDS_WARM_%s ~, __attribute__((section(\".itcm.%s\")))\n", c.unit, c.unit)
		}
	}
	return b.String()
}

func itcmTrain(args []string) error {
	f := flag.NewFlagSet("itcm-train", flag.ContinueOnError)
	linkMap := f.String("map", "", "map of the ordinary final link")
	final := f.String("fit-report", "", "fit-final.json of the same link")
	core := f.String("itcm-lib", "", "core archive, for ports with ITCM lists")
	lists := f.String("itcm-lists", "", "ITCM lists of the port, for their marks, separated by commas")
	marks := f.String("itcm-marks", "", "more lists for their marks: for ports with source attributes, itcm_speed.txt")
	report := f.String("report", "", "--program-report of the recompiler, for ports with source attributes")
	out := f.String("output", "", "folder for the training lists or headers, outside build/game")
	reserve := f.Int("reserve", trainReserve, "bytes to keep above the declared boot heap")
	if err := parse(f, args, 0); err != nil {
		return err
	}
	if err := required(f, "map", "fit-report", "output"); err != nil {
		return err
	}
	if *core == "" && (*marks == "" || *report == "") {
		return fmt.Errorf("itcm-train needs --itcm-lib, or --itcm-marks and --report for source attributes")
	}
	text, err := read(*linkMap)
	if err != nil {
		return err
	}
	var memory linkedMemory
	if err := loadJSON(*final, &memory); err != nil {
		return err
	}
	if linked, err := finalMemory(text); err != nil {
		return err
	} else if linked.FreeHeap != memory.FreeHeap || linked.ITCM != memory.ITCM {
		return fmt.Errorf("%s does not describe %s", *final, *linkMap)
	}
	m, err := readCodeMap(text, *core == "")
	if err != nil {
		return err
	}
	seeds, err := readEntries(splitList(*lists))
	if err != nil {
		return err
	}
	entries, err := readEntries(splitList(*marks))
	if err != nil {
		return err
	}
	entries = append(slices.Clone(seeds), entries...)
	var movable set
	if *core != "" {
		if movable, err = placeable(*core); err != nil {
			return err
		}
	}
	var described programReport
	if *report != "" {
		if err := loadJSON(*report, &described); err != nil {
			return err
		}
		if described.Version != programReportVersion {
			return fmt.Errorf("%s has version %d, this tool reads %d", *report, described.Version, programReportVersion)
		}
	}
	list := candidates(m, movable, entries, described.Routines, nil)
	var kept []string
	if *core != "" {
		kept, _ = keepEntries(m, movable, seeds, list)
		for i := range list {
			list[i].required = list[i].required || list[i].shared
		}
	}
	free, need := memory.FreeHeap, 0
	if memory.BootHeap != nil {
		free, need = memory.BootHeap.Free, memory.BootHeap.planned()
		*reserve = max(*reserve, memory.BootHeap.Reserve)
	} else {
		// Without declarations the heap does not follow the link.
		free = 1 << 30
	}
	plan, err := planTraining(list, free, need, *reserve)
	if err != nil {
		return err
	}
	if memory.BootHeap == nil {
		plan.FreeHeap = memory.FreeHeap
	}
	if err := os.MkdirAll(*out, 0o755); err != nil {
		return err
	}
	for i := range plan.Images {
		image := &plan.Images[i]
		name := "train-empty"
		if plan.Case == "rotate" {
			name = "train-" + string(rune('a'+i))
		}
		if *core != "" {
			image.File = filepath.Join(*out, name+".txt")
			err = writeText(image.File, trainingList(list, kept, *image))
		} else {
			image.File = filepath.Join(*out, name+".h")
			err = writeText(image.File, trainingHeader(m, list, entries, *image))
		}
		if err != nil {
			return err
		}
	}
	return emitJSON("", plan)
}
