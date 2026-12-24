package main

import (
	"bufio"
	"crypto/sha256"
	"debug/elf"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"slices"
)

// The profile consumer understands the ARM9 ABI of fx_plot_loop. An entry
// in sr_gsu_plot_span alone could also be a masked draw. Bind the complete
// helper call and its incoming guest PC before charging a schedule.
type repeatCosts struct {
	Calls, Accepted, CreditMiss, OtherMiss, Partial, Pixels, Retired, Model, IRQModel int64
}

type repeatSummary struct {
	Generated  string
	Start, End int64
	Sites      map[uint32]*repeatCosts
	Total      repeatCosts
}

func (s *repeatSummary) load(report, program string) error {
	var c struct {
		Version   int
		Processor string
		Build     struct {
			Generated string `json:"generated_sha256"`
		}
		Repeats []struct {
			Entry                   struct{ PC uint32 }
			Body                    []struct{ Action string }
			Cursor, Counter         string
			CursorBits, CounterBits int
		}
	}
	data, err := os.ReadFile(report)
	if err != nil {
		return err
	}
	if err = json.Unmarshal(data, &c); err != nil {
		return err
	}
	data, err = os.ReadFile(program)
	if err != nil {
		return err
	}
	s.Generated = fmt.Sprintf("%x", sha256.Sum256(data))
	if c.Version != 1 || c.Processor != "gsu" || s.Generated != c.Build.Generated {
		return errors.New("need a matching GSU communication report and generated program")
	}
	s.Sites = map[uint32]*repeatCosts{}
	for _, r := range c.Repeats {
		if !slices.ContainsFunc(r.Body, func(step struct{ Action string }) bool { return step.Action == "plot" }) {
			continue
		}
		if r.Cursor != "R1" || r.Counter != "R12" || r.CursorBits != 16 || r.CounterBits != 16 || s.Sites[r.Entry.PC] != nil {
			return fmt.Errorf("unsupported or repeated plot entry %x", r.Entry.PC)
		}
		s.Sites[r.Entry.PC] = &repeatCosts{}
	}
	if len(s.Sites) == 0 {
		return errors.New("no projected plot entries")
	}
	return nil
}

func (s *repeatSummary) measure(dir string, board, entry, size int64, out io.Writer) error {
	if err := profileRows(filepath.Join(dir, "profile.csv"), "start end entries returns focus_start focus_size", func(v []int64) error {
		if s.End != 0 || v[1] <= v[0] || v[2] != v[1]-v[0] || v[2] != v[3] || v[4] != entry || v[5] != size {
			return errors.New("incomplete window or wrong helper range")
		}
		s.Start, s.End = v[0], v[1]
		return nil
	}); err != nil {
		return err
	}
	if s.End == 0 {
		return errors.New("missing profile window")
	}
	if _, err := fmt.Fprintf(out, "repeat-v1,gsu,%s\n", s.Generated); err != nil {
		return err
	}
	var last int64
	err := profileRows(filepath.Join(dir, "spans.csv"), "tick arg0 arg1 result model irq_model in0 out0 in1 out1 in2 out2", func(v []int64) error {
		for _, w := range v[6:] {
			if w > 0xffffffff {
				return errors.New("watch is not a word")
			}
		}
		// ARM9 words at board offsets 20,24,48 hold PC, R0:R1, R12:R13.
		if v[0] < s.Start || v[0] > s.End || v[0] < last || v[1] != board || v[2] > 0xffffffff || v[3] > v[2] || v[4] == 0 || v[8]&65535 != v[9]&65535 || v[10]>>16 != v[11]>>16 {
			return errors.New("unexpected window, ABI or register change")
		}
		last = v[0]
		pc := uint32(v[6])
		row := s.Sites[pc]
		if row == nil {
			return fmt.Errorf("no plot schedule at %06x", pc)
		}
		if v[3] != 0 && (v[3]%2 != 0 || v[10]>>16 != v[6]&65535) {
			return errors.New("accepted call without whole iterations or self-edge")
		}
		for _, cost := range []*repeatCosts{row, &s.Total} {
			cost.Calls++
			cost.Model += v[4]
			cost.IRQModel += v[5]
			if cost.Model < 0 || cost.IRQModel < 0 {
				return errors.New("cycle counter overflow")
			}
			switch {
			case v[3] != 0:
				cost.Accepted++
				cost.Retired += v[3]
				cost.Pixels += v[3] / 2
				if v[11]&65535 != 0 {
					cost.Partial++
				}
			case v[2] < 2:
				cost.CreditMiss++
			default:
				cost.OtherMiss++
			}
		}
		_, err := fmt.Fprintf(out, "%d,%d,%d,%d,%d,%d,%d,%d\n", pc, v[2], v[10]&65535, v[8]>>16, v[3], v[7], v[11]&65535, v[9]>>16)
		return err
	})
	if err != nil {
		return err
	}
	if s.Total.Calls == 0 {
		return errors.New("empty helper trace")
	}
	_, err = fmt.Fprintf(out, "end,%d\n", s.Total.Calls)
	return err
}

func repeatReport(args []string) error {
	f := flag.NewFlagSet("repeat-report", flag.ContinueOnError)
	dir := f.String("profile", "", "timed profile directory")
	report := f.String("report", "", "communication report")
	program := f.String("program", "", "matching generated C")
	image := f.String("elf", "", "profiled ARM9 executable")
	board := f.Uint64("board", 0, "watched board address")
	observations := f.String("observations", "", "create a portable repeat trace for optreport")
	if err := f.Parse(args); err != nil {
		return err
	}
	if f.NArg() != 0 || *dir == "" || *board == 0 || *board > 0xffffffff {
		return errors.New("need a profile and ARM9 board address")
	}
	var s repeatSummary
	if err := s.load(*report, *program); err != nil {
		return err
	}
	binary, err := elf.Open(*image)
	if err != nil {
		return err
	}
	defer binary.Close()
	syms, err := binary.Symbols()
	if err != nil {
		return err
	}
	var entry, size int64
	for _, sym := range syms {
		if sym.Name != "fx_plot_loop" {
			continue
		}
		if size != 0 || sym.Size == 0 || binary.Machine != elf.EM_ARM {
			return errors.New("expected one sized ARM9 fx_plot_loop symbol")
		}
		entry, size = int64(sym.Value)&^1, int64(sym.Size)
	}
	if size == 0 {
		return errors.New("fx_plot_loop must be out of line for this measurement")
	}
	var out io.Writer = io.Discard
	var file *os.File
	if *observations != "" {
		file, err = os.OpenFile(*observations, os.O_WRONLY|os.O_CREATE|os.O_EXCL, 0600)
		if err != nil {
			return err
		}
		out = file
	}
	buffer := bufio.NewWriter(out)
	err = s.measure(*dir, int64(*board), entry, size, buffer)
	err = errors.Join(err, buffer.Flush())
	if file != nil {
		err = errors.Join(err, file.Close())
	}
	if err != nil {
		return err
	}
	return json.NewEncoder(os.Stdout).Encode(s)
}
