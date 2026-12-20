package main

import (
	"encoding/json"
	"flag"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"slices"
	"strconv"
	"strings"

	"github.com/DerrickGold/snesrecomp-nds/armelf"
)

// programReport is what fit reads of the recompiler's --program-report. Its
// docs/PROGRAM_REPORT.md describes the format.
type programReport struct {
	Packed   *packedExecutor `json:"packed_executor,omitempty"`
	Version  int             `json:"version"`
	Routines []routed        `json:"routines"`
}

const programReportVersion = 1

// routed is one routine. Function is what callers use. With a Fast body,
// Fallback is only a way back from it.
type routed struct {
	Function         string  `json:"function"`
	Fast             string  `json:"fast"`
	Fallback         string  `json:"fallback"`
	FastInstructions int     `json:"fast_instructions"`
	Inside           float64 `json:"inside"`
	Runs             struct {
		MainLoop  float64 `json:"main_loop"`
		Interrupt float64 `json:"interrupt"`
		Unknown   float64 `json:"unknown"`
	} `json:"runs"`
}

// weight is how often an average instruction of the routine runs in one pass
// of the main loop. Startup code does not need fast memory.
func (r routed) weight() float64 {
	return r.Inside * (r.Runs.MainLoop + r.Runs.Interrupt + r.Runs.Unknown)
}

// fitPlan is what fit decides. PromoteBudget is nil if the program fits.
type fitPlan struct {
	Packed        *packedPlan `json:"packed_executor,omitempty"`
	Pages         int         `json:"pages"`
	Paged         int         `json:"paged_bodies"`
	Fallbacks     int         `json:"fallbacks_added"`
	BytesPaged    int         `json:"bytes_added_to_pages"`
	FreeHeap      int         `json:"free_heap"`
	FastBytes     int         `json:"fast_body_bytes"`
	FastCode      int         `json:"fast_instructions"`
	PromoteBudget *int        `json:"promote_budget"`
	Fast          *fastPlan   `json:"fast_memory,omitempty"`
	BootHeap      *bootHeap   `json:"boot_heap,omitempty"`
}

// fit arranges a program with fast bodies for a small main memory. The ways
// back from fast code go on pages, because they rarely run. If the program
// still leaves too little room, fit says what budget to give the recompiler.
func fit(args []string) error {
	f := flag.NewFlagSet("fit", flag.ContinueOnError)
	report := f.String("report", "", "what the recompiler's --program-report wrote")
	var libs []string
	f.Func("lib", "archive, object or folder of objects with compiled bodies, for their sizes (repeatable)", func(s string) error {
		if info, err := os.Stat(s); err != nil || !info.IsDir() {
			libs = append(libs, s)
			return err
		}
		objects, err := filepath.Glob(filepath.Join(s, "*.o"))
		libs = append(libs, objects...)
		return err
	})
	linkMap := f.String("map", "", "map of a trial link, also of one that did not fit")
	final := f.String("final-map", "", "report the actual memory layout of a strict final link and exit")
	stock := f.Bool("require-boot-heap", false, "require the stock boot heap declarations on a final map and ELF")
	seed := f.String("partition", "", "the port's own page plan (JSON), if it has one")
	out := f.String("output", "", "page plan to write (JSON), for code-pages split")
	capacity := f.Int("capacity", 26624, "bytes of one page slot")
	heap := f.Int("heap", 0, "bytes the program needs free after the link (default: the boot heap the --elf publishes)")
	program := f.String("elf", "", "program of the trial link, with --emit-relocs, to plan the fast memory")
	itcm := f.Int("itcm", 32768, "bytes of fast memory for code")
	header := f.String("cold-header", "", "header to write for SNESDS_FIT_HEADER, with the functions that leave fast memory")
	lists := f.String("itcm-lists", "", "ITCM lists of the port, separated by commas")
	thin := f.String("itcm-output", "", "list to write in place of --itcm-lists")
	packedFile := f.String("packed-plan", "", "write recommended primary handler count, empty for no split (list builds)")
	reference := f.String("packed-reference", "", "initial fit plan to verify static handler counts on regeneration")
	retryFile := f.String("packed-retry", "", "write smaller unverified count after a measured oversize split, otherwise empty")
	check := f.Int("packed-check", 0, "verify and place a regenerated split with this many primary handlers")
	if err := parse(f, args, 0); err != nil {
		return err
	}
	if *stock && (*final == "" || *program == "") {
		return fmt.Errorf("--require-boot-heap needs --final-map and --elf")
	}
	if *final != "" {
		var bad string
		f.Visit(func(opt *flag.Flag) {
			switch opt.Name {
			case "final-map", "elf", "require-boot-heap":
			default:
				bad = opt.Name
			}
		})
		if bad != "" {
			return fmt.Errorf("--final-map cannot be combined with --%s", bad)
		}
		text, err := read(*final)
		if err != nil {
			return err
		}
		m, err := finalMemory(text)
		if err != nil {
			return err
		}
		if *program != "" {
			if m.BootHeap, err = readBootHeap(*program); err != nil {
				return err
			}
		}
		if *stock && (m.BootHeap == nil || m.BootHeap.Parts["runtime"] <= 0) {
			return fmt.Errorf("%s: missing stock boot heap declarations, link arm9/boot_heap.c with SNESDS_STOCK_RAM=1", *program)
		}
		if err := json.NewEncoder(os.Stdout).Encode(m); err != nil || m.BootHeap == nil {
			return err
		}
		return m.BootHeap.check()
	}
	if err := required(f, "report", "map", "output"); err != nil {
		return err
	}
	if *packedFile != "" && (*thin == "" || *lists == "" || *program == "" || *header != "") {
		return fmt.Errorf("--packed-plan requires --elf, --itcm-lists and --itcm-output without --cold-header")
	}
	if *check < 0 || *check > 253 || *check > 0 && *packedFile == "" {
		return fmt.Errorf("--packed-check needs --packed-plan and a count in 1..253")
	}
	if *retryFile != "" && (*check == 0 || *retryFile == *packedFile) {
		return fmt.Errorf("--packed-retry requires --packed-check and a separate output file")
	}
	if *reference != "" && *check == 0 {
		return fmt.Errorf("--packed-reference requires --packed-check")
	}
	if len(libs) == 0 {
		return fmt.Errorf("fit needs --lib")
	}
	var described programReport
	if err := loadJSON(*report, &described); err != nil {
		return err
	}
	if described.Version != programReportVersion {
		return fmt.Errorf("%s has version %d, this tool reads %d", *report, described.Version, programReportVersion)
	}
	routines := described.Routines
	var pages [][]string
	if *seed != "" {
		var err error
		if pages, _, err = readPartition(*seed); err != nil {
			return err
		}
	}
	sizes, paged, err := functionSizes(libs)
	if err != nil {
		return err
	}
	text, err := read(*linkMap)
	if err != nil {
		return err
	}
	free, err := freeMemory(text)
	if err != nil {
		return err
	}
	var boot *bootHeap
	if *program != "" {
		if boot, err = readBootHeap(*program); err != nil {
			return err
		}
	}
	if boot != nil && *heap == 0 {
		// The same need in the terms of free: the heap continues past the
		// linker's region up to the limit.
		*heap = boot.Need - boot.Free + free
	}
	plan, pages := arrange(routines, pages, sizes, paged, free, *heap, *capacity)
	plan.BootHeap = boot
	if *program != "" {
		image, err := armelf.Read(*program, true)
		if err != nil {
			return err
		}
		list, used, executor, row := helpers(routines, image)
		fast := placeFast(list, used, *itcm)
		if *packedFile != "" {
			seedText, err := fast.thinLists(strings.Split(*lists, ","))
			if err != nil {
				return err
			}
			slot := scanoutSlot(seedText, image)
			var decision packedPlan
			if *reference != "" {
				var initial fitPlan
				if err := loadJSON(*reference, &initial); err != nil {
					return err
				}
				if !initial.Packed.matches(described.Packed) {
					decision.Reason = "packed handler counts changed during regeneration"
				}
			}
			if decision.Reason == "" {
				decision = fast.packed(described.Packed, executor, slot, *check)
			}
			if decision.Primary == 0 && decision.Retry == 0 && executor.Size > 0 && executor.Use > 0 {
				fmt.Fprintf(os.Stderr, "fit: keeping packed executor in main RAM (%s)\n", decision.Reason)
			}
			plan.Packed = &decision
			if *retryFile != "" {
				retry := ""
				if decision.Retry > 0 {
					retry = strconv.Itoa(decision.Retry) + "\n"
				}
				if err := writeText(*retryFile, retry); err != nil {
					return err
				}
			}
			count := ""
			if decision.Primary > 0 && (!decision.Placed || *check != 0) {
				count = strconv.Itoa(decision.Primary) + "\n"
			}
			if err := writeText(*packedFile, count); err != nil {
				return err
			}
		}
		// Only ITCM lists can move a runtime helper into fast memory.
		// A header can demote it, but cannot promote it like a fast body.
		if *thin == "" || *header != "" {
			row = helper{}
		}
		fast.fill(routines, image, row)
		plan.Fast = &fast
		if *header != "" {
			if err := writeText(*header, fast.coldHeader()); err != nil {
				return err
			}
		}
		if *thin != "" {
			text, err := fast.thinLists(strings.Split(*lists, ","))
			if err != nil {
				return err
			}
			if err := writeText(*thin, text); err != nil {
				return err
			}
		}
	}
	data, err := json.Marshal(pages)
	if err != nil {
		return err
	}
	if err := os.WriteFile(*out, append(data, '\n'), 0o644); err != nil {
		return err
	}
	shown, err := json.MarshalIndent(plan, "", " ")
	if err == nil {
		fmt.Println(string(shown))
	}
	return err
}

// thumbBytes is about what one guest instruction takes in a fast body.
const thumbBytes = 15

// arrange keeps the port's pages, adds the ways back, and splits what would
// not fit a slot. What is paged already in the program that free was read from
// makes no more room.
func arrange(routines []routed, seed [][]string, sizes map[string]int, paged set, free, heap, capacity int) (fitPlan, [][]string) {
	fallback := map[string]string{} // by the name the port's plan uses
	var ways []string
	plan := fitPlan{}
	for _, r := range routines {
		if r.Fast != "" {
			plan.FastBytes += sizes[r.Fast]
			plan.FastCode += r.FastInstructions
		}
		if sizes[r.Fallback] > 0 {
			fallback[r.Function] = r.Fallback
			ways = append(ways, r.Fallback)
		}
	}
	// A slot also holds literals and the page's header, and a body can be
	// larger on a page than in the program the sizes come from.
	target := capacity - capacity/8
	placed := map[string]bool{}
	var pages [][]string
	put := func(names []string) {
		var page []string
		used := 0
		for _, name := range names {
			if placed[name] || sizes[name] == 0 {
				continue
			}
			placed[name] = true
			if n := sizes[name]; len(page) != 0 && used+n > target {
				pages = append(pages, page)
				page, used = nil, 0
			}
			page = append(page, name)
			used += sizes[name]
		}
		if len(page) != 0 {
			pages = append(pages, page)
		}
	}
	for _, page := range seed {
		names := make([]string, len(page))
		for i, name := range page {
			if names[i] = name; fallback[name] != "" {
				names[i] = fallback[name]
			}
		}
		put(names)
	}
	before := len(placed)
	slices.Sort(ways)
	put(ways)
	for name := range placed {
		if !paged[name] {
			plan.BytesPaged += sizes[name]
		}
	}
	plan.Pages, plan.Paged, plan.Fallbacks = len(pages), len(placed), len(placed)-before
	plan.FreeHeap = free + plan.BytesPaged
	if plan.FastBytes == 0 {
		// Objects for link time optimization have no sizes, and there is no
		// program to read them from if it did not fit.
		plan.FastBytes = plan.FastCode * thumbBytes
	}
	if short := heap - plan.FreeHeap; short > 0 && plan.FastBytes > 0 {
		// A tenth more than the average body needs, because the routines that
		// go last are not the average ones.
		budget := max(0, plan.FastCode-int(float64(plan.FastCode)*float64(short)*1.1/float64(plan.FastBytes))-1)
		plan.PromoteBudget = &budget
	}
	return plan, pages
}

// functionSizes reads the size of every function in these files. A body on a
// page has a name of its own there, and a small entry with the plain name.
func functionSizes(paths []string) (sizes map[string]int, paged set, err error) {
	out, err := exec.Command("arm-none-eabi-nm", append([]string{"-S", "--defined-only"}, paths...)...).Output()
	if err != nil {
		return nil, nil, fmt.Errorf("arm-none-eabi-nm: %w", err)
	}
	sizes, paged = map[string]int{}, set{}
	for line := range strings.Lines(string(out)) {
		if f := strings.Fields(line); len(f) == 4 && strings.ContainsAny(f[2], "tTwW") {
			n, err := strconv.ParseInt(f[1], 16, 32)
			if err != nil {
				return nil, nil, err
			}
			name, onPage := strings.CutPrefix(f[3], pageEntry)
			if onPage {
				paged[name] = true
			}
			sizes[name] = max(sizes[name], int(n))
		}
	}
	return sizes, paged, nil
}

var (
	mapITCMRE   = regexp.MustCompile(`(?m)^\s+0x([0-9a-f]+)\s+__itcm_size = `)
	mapRegionRE = regexp.MustCompile(`(?m)^ewram\s+0x([0-9a-f]+)\s+0x([0-9a-f]+)`)
	mapEndRE    = regexp.MustCompile(`(?m)^\s+0x([0-9a-f]+)\s+__end__ = `)
)

// freeMemory reads from a linker map what main memory has left for the heap.
// It is negative for a program that does not fit.
func freeMemory(text string) (int, error) {
	region, end := mapRegionRE.FindStringSubmatch(text), mapEndRE.FindStringSubmatch(text)
	if region == nil || end == nil {
		return 0, fmt.Errorf("the map names no ewram region or no __end__")
	}
	var n [3]int64
	for i, s := range []string{region[1], region[2], end[1]} {
		v, err := strconv.ParseInt(s, 16, 64)
		if err != nil {
			return 0, err
		}
		n[i] = v
	}
	return int(n[0] + n[1] - n[2]), nil
}

// Trial sections can move between ITCM and main memory and change link
// padding. Read actual usage back from the final link without replanning.
type linkedMemory struct {
	FreeHeap int       `json:"final_free_heap"`
	ITCM     int       `json:"final_itcm_bytes"`
	BootHeap *bootHeap `json:"boot_heap,omitempty"`
}

func finalMemory(text string) (linkedMemory, error) {
	free, err := freeMemory(text)
	if err != nil {
		return linkedMemory{}, err
	}
	itcm := mapITCMRE.FindStringSubmatch(text)
	if itcm == nil {
		return linkedMemory{}, fmt.Errorf("the map names no __itcm_size")
	}
	used, err := hexNum(itcm[1])
	return linkedMemory{FreeHeap: free, ITCM: used}, err
}
