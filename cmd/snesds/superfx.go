package main

import (
	"cmp"
	"errors"
	"flag"
	"fmt"
	"io"
	"maps"
	"os"
	"slices"
	"strings"
	"text/tabwriter"
)

// What the parts of a translated Super FX program cost on the ARM9, in cycles
// and with the helpers in ITCM, where a call alone takes about five. The base
// matches warm compiled loops on the timed probe. The rest are approximations.
const (
	superfxNative   = 5  // an inline instruction
	superfxScalar   = 45 // the dispatcher and an out-of-line handler
	superfxDispatch = 30 // the switch and the entry tests of a region
	superfxLoop     = 8  // how often a loop is taken to run
)

var superfxHelpers = map[string]float64{
	"fx_ram_word": 12, "fx_ram_store_word": 12, "fx_ram_read_pair": 14, "fx_ram_copy_pair": 14,
	"fx_ram_even_word": 1, "fx_ram_store_even_word": 1,
	"fx_sz": 5, "fx_sz8": 5, "fx_flag": 5, "fx_shift16": 5, "fx_sum16": 9, "fx_sum_cv": 9, "fx_sum_c": 7,
	"sr_product16": 10, "sr_product_q15": 10, "fx_product": 10, "fx_multiply": 10,
	"fx_q15": 12, "fx_q15_value": 12, "fx_q15_registers": 10, "sr_dot3_q15": 30,
	"sr_gsu_linear_rom": 14, "sr_gsu_linear_rom_pair": 18,
	"sr_gsu_plot": 40, "sr_gsu_rpix": 40, "sr_gsu_color": 10, "sr_gsu_offer_region": 100,
	"fx_c": 0, "fx_signed8": 0, "fx_merge_value": 0, // an instruction or two, in the base
}

type superfxRoutine struct {
	Entry     uint32
	Kind      string
	PathMin   int         `json:"path_min"`
	PathMax   int         `json:"path_max"`
	Body      superfxBody // the routine alone
	WithCalls superfxBody `json:"with_calls"`
}

type superfxBody struct {
	Once  *superfxWork `json:"outside_loops"`
	Loops *superfxWork `json:"in_loops"`
}

// superfxWork is what the compiler counts in a set of guest instructions.
type superfxWork struct {
	Instructions, Native int
	Dispatches           int `json:"dispatch_entries"`
	Helpers              map[string]int
}

func (w *superfxWork) cycles() float64 {
	total := float64(superfxNative*w.Native + superfxScalar*(w.Instructions-w.Native) + superfxDispatch*w.Dispatches)
	for name, n := range w.Helpers {
		total += superfxHelpers[name] * float64(n)
	}
	return total
}

func (w *superfxWork) check() error {
	if w == nil {
		return errors.New("lacks counts")
	}
	if w.Dispatches < 0 || w.Dispatches > w.Native || w.Native > w.Instructions {
		return fmt.Errorf("cannot have %d instructions, %d native and %d dispatch entries", w.Instructions, w.Native, w.Dispatches)
	}
	for name, n := range w.Helpers {
		if n < 1 {
			return fmt.Errorf("cannot call %s %d times", name, n)
		}
	}
	return nil
}

// estimate returns the cycles of a run and those of an instruction in it.
func (b superfxBody) estimate() (run, each float64) {
	run = b.Once.cycles() + superfxLoop*b.Loops.cycles()
	return run, run / float64(max(1, b.Once.Instructions+superfxLoop*b.Loops.Instructions))
}

// superfxReport lists the routines of a Super FX program that may cost the
// most on the ARM9. It is a ranking and not a prediction: refills, grant sizes,
// polls and how often a loop really runs are not in the report.
func superfxReport(args []string) error {
	f := flag.NewFlagSet("superfx-report", flag.ContinueOnError)
	limit := f.Int("limit", 30, "how many routines to list, 0 for all")
	if err := parse(f, args, 1); err != nil {
		return err
	}
	return writeSuperfxReport(os.Stdout, f.Arg(0), *limit)
}

func writeSuperfxReport(out io.Writer, path string, limit int) error {
	var report struct {
		Version int
		Program struct{ Routines []superfxRoutine }
	}
	if err := loadJSON(path, &report); err != nil {
		return err
	}
	if report.Version != 2 {
		return fmt.Errorf("%s has version %d, and this command reads version 2. Write it again with v2regen gsu --report", path, report.Version)
	}
	routines, unpriced := report.Program.Routines, make(map[string]int)
	run := make(map[uint32]float64)
	for _, r := range routines {
		for _, w := range []*superfxWork{r.Body.Once, r.Body.Loops, r.WithCalls.Once, r.WithCalls.Loops} {
			if err := w.check(); err != nil {
				return fmt.Errorf("%s: the routine at $%02X:%04X %w", path, r.Entry>>16, r.Entry&0xffff, err)
			}
		}
		run[r.Entry], _ = r.WithCalls.estimate()
		for _, w := range []*superfxWork{r.Body.Once, r.Body.Loops} {
			for name, n := range w.Helpers {
				if _, ok := superfxHelpers[name]; !ok {
					unpriced[name] += n
				}
			}
		}
	}
	slices.SortFunc(routines, func(a, b superfxRoutine) int {
		return cmp.Or(cmp.Compare(run[b.Entry], run[a.Entry]), cmp.Compare(a.Entry, b.Entry))
	})
	if limit > 0 && limit < len(routines) {
		routines = routines[:limit]
	}
	w := tabwriter.NewWriter(out, 0, 0, 2, ' ', tabwriter.AlignRight)
	fmt.Fprintf(w, "routine\tkind\tcycles\tper instruction\twithout calls\tinstructions\tin loops\tshortest\tlongest\t\n")
	for _, r := range routines {
		cycles, each := r.WithCalls.estimate()
		_, own := r.Body.estimate()
		fmt.Fprintf(w, "$%02X:%04X\t%s\t%.0f\t%.1f\t%.1f\t%d\t%d\t%d\t%d\t\n", r.Entry>>16, r.Entry&0xffff, r.Kind, cycles, each, own,
			r.WithCalls.Once.Instructions+r.WithCalls.Loops.Instructions, r.WithCalls.Loops.Instructions, r.PathMin, r.PathMax)
	}
	if err := w.Flush(); err != nil {
		return err
	}
	if names := slices.Sorted(maps.Keys(unpriced)); len(names) != 0 {
		_, err := fmt.Fprintf(out, "Counted as free, because this command has no price for them: %s\n", strings.Join(names, ", "))
		return err
	}
	return nil
}
