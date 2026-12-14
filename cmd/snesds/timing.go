package main

import (
	"cmp"
	"encoding/csv"
	"flag"
	"fmt"
	"io"
	"os"
	"slices"
	"strconv"
	"strings"
)

type trial struct {
	name                                      string
	size, index, ticks, count, detail, errors int
}
type capture struct {
	hz   int
	rows []trial
	scan [][]string // Extended per-capture results in the v3 comment records.
}

// Appended reports may end mid-write. Only commit a candidate on its # end.
func loadCapture(path string) (capture, error) {
	file, err := os.Open(path)
	if err != nil {
		return capture{}, err
	}
	defer file.Close()
	r := csv.NewReader(file)
	r.FieldsPerRecord = -1
	var last capture
	active := false
	hz, expected := 0, 0
	var raw, scan [][]string
	for {
		row, err := r.Read()
		if err == io.EOF {
			break
		}
		if err != nil {
			return last, err
		}
		if row[0] == "# snesds-timing-v1" {
			hz, expected = 0, -1
			raw, scan = nil, nil
			active = true
			for i := 1; i+1 < len(row); i += 2 {
				v, e := strconv.Atoi(row[i+1])
				if e != nil {
					continue
				}
				switch row[i] {
				case "hz":
					hz = v
				case "rows":
					expected = v
				}
			}
		} else if active && row[0] == "# end" {
			if hz <= 0 || len(raw) != expected {
				return last, fmt.Errorf("%s has invalid clock or inconsistent row count", path)
			}
			last = capture{hz: hz, scan: scan}
			active = false
			for _, fields := range raw {
				if len(fields) != 7 {
					return last, fmt.Errorf("%s: invalid timing row %v", path, fields)
				}
				t := trial{name: fields[0]}
				for i, dst := range []*int{&t.size, &t.index, &t.ticks, &t.count, &t.detail, &t.errors} {
					v, e := strconv.Atoi(fields[i+1])
					if e != nil {
						return last, fmt.Errorf("%s: %w", path, e)
					}
					*dst = v
				}
				last.rows = append(last.rows, t)
			}
		} else if active && (row[0] == "# scan-v3" || row[0] == "# scan") {
			scan = append(scan, row[1:])
		} else if active && !strings.HasPrefix(row[0], "#") && row[0] != "test" {
			raw = append(raw, row)
		}
	}
	if last.hz == 0 {
		return last, fmt.Errorf("no complete timing report in %s", path)
	}
	if active {
		fmt.Fprintf(os.Stderr, "%s ends with an incomplete report. Using prior complete run.\n", path)
	}
	return last, nil
}

type sampleKey struct {
	name      string
	size, tag int
}
type samples struct {
	times  []float64
	errors int
}
type sampleTable map[sampleKey]samples

func measurements(path string, c capture) sampleTable {
	out := sampleTable{}
	add := func(key sampleKey, t float64, errs int) {
		s := out[key]
		s.errors += errs
		if errs == 0 {
			s.times = append(s.times, t)
		}
		out[key] = s
	}
	for _, r := range c.rows {
		name := r.name
		tag := 0
		if strings.HasSuffix(name, "_raw") || strings.HasSuffix(name, "_packed") || strings.HasSuffix(name, "_lz_total") || strings.HasSuffix(name, "_read") || strings.HasPrefix(name, "bus_") || strings.HasPrefix(name, "ipc_") || strings.HasPrefix(name, "a7_") || name == "bios_lz10" {
			tag = r.detail
		}
		if (name == "raster_lines" || name == "raster_repeat") && r.count != 192 {
			fmt.Fprintf(os.Stderr, "%s %s %dB trial %d saw %d/192 lines\n", path, name, r.size, r.index, r.count)
		}
		if strings.HasPrefix(name, "video_") {
			tag = r.detail / 1_000_000
			if !validVideo(r) && r.errors == 0 {
				r.errors = 1
			}
		}
		if strings.HasPrefix(name, "irq_") {
			tag = r.detail // Keep ARM7 IRQ placement and input phases separate.
		}
		if name == "refresh" {
			add(sampleKey{"blank", 0, 0}, float64(r.detail)*1e6/float64(c.hz), r.errors)
		}
		units := 1.0
		if name == "raster_reads" && r.count != 0 {
			units = 1000 / float64(r.count)
		}
		add(sampleKey{name, r.size, tag}, float64(r.ticks)*1e6*units/float64(c.hz), r.errors)
	}
	return out
}

func median(values []float64) float64 {
	slices.Sort(values)
	n := len(values)
	return (values[n/2] + values[(n-1)/2]) / 2
}

func decimal(x float64) string {
	s := strconv.FormatFloat(x, 'f', 3, 64)
	s = strings.TrimRight(s, "0")
	if strings.HasSuffix(s, ".") {
		s += "0"
	}
	return s
}

func mid(v []float64) string {
	if len(v) == 0 {
		return ""
	}
	return decimal(median(v))
}

func timingKeys(ref, device sampleTable) []sampleKey {
	var keys []sampleKey
	for k := range ref {
		keys = append(keys, k)
	}
	for k := range device {
		if _, ok := ref[k]; !ok {
			keys = append(keys, k)
		}
	}
	slices.SortFunc(keys, func(a, b sampleKey) int { return cmp.Or(cmp.Compare(a.name, b.name), a.size-b.size, a.tag-b.tag) })
	return keys
}

func timingTable(w *csv.Writer, ref, device sampleTable) {
	header := []string{"test", "bytes", "stride_packed_bytes_or_mode"}
	if device == nil {
		header = append(header, "valid_trials", "min_us", "median_us", "max_us", "errors")
	} else {
		header = append(header, "ref_us", "device_us", "device_over_ref", "ref_errors", "device_errors")
	}
	w.Write(header)
	for _, k := range timingKeys(ref, device) {
		a, b := ref[k], device[k]
		line := []string{k.name, strconv.Itoa(k.size), strconv.Itoa(k.tag)}
		if device == nil {
			lo, hi := "", ""
			if len(a.times) > 0 {
				lo = decimal(slices.Min(a.times))
				hi = decimal(slices.Max(a.times))
			}
			line = append(line, strconv.Itoa(len(a.times)), lo, mid(a.times), hi, strconv.Itoa(a.errors))
		} else {
			ratio := ""
			if len(a.times) > 0 && len(b.times) > 0 && median(a.times) != 0 {
				ratio = decimal(median(b.times) / median(a.times))
			}
			line = append(line, mid(a.times), mid(b.times), ratio, strconv.Itoa(a.errors), strconv.Itoa(b.errors))
		}
		w.Write(line)
	}
}

func contention(w *csv.Writer, c capture) error {
	type key struct {
		name              string
		size, mode, index int
	}
	trials := map[key]trial{}
	for _, r := range c.rows {
		if !strings.HasPrefix(r.name, "a7_") && !strings.HasPrefix(r.name, "ipc_") && !strings.HasPrefix(r.name, "bus_") {
			continue
		}
		k := key{r.name, r.size, r.detail, r.index}
		if _, ok := trials[k]; ok || r.errors != 0 {
			return fmt.Errorf("invalid or duplicate trial %v", k)
		}
		trials[k] = r
	}
	if len(trials) == 0 {
		return fmt.Errorf("capture lacks the ARM7 tests, run SnesDsTiming v2")
	}
	modes := []string{"", "sleep", "spin", "game_no_tick", "game", "main_gate", "local_gate", "fifo"}
	w.Write(strings.Split("mode,loops_per_ms_empty,arm16_ms,thumb16_ms,itcm_ms,trace1_ms,trace8_ms,trace8_over_sleep,read16_ms,read16_with_spc_ms,spc_pending_trials,ack_us_each,writes_1_ms,writes_8_ms,writes_64_ms,pump_ms,dsp_work_ms", ","))
	baseline := 0.0
	for mode := 1; mode < len(modes); mode++ {
		var err error
		get := func(name string, size int) [5]trial {
			var a [5]trial
			for i := range a {
				k := key{name, size, mode, i}
				t, ok := trials[k]
				if !ok && err == nil {
					err = fmt.Errorf("missing trial %v", k)
				}
				a[i] = t
			}
			return a
		}
		ms := func(name string, size int) float64 {
			var values []float64
			for _, t := range get(name, size) {
				values = append(values, float64(t.ticks)*1000/float64(c.hz))
			}
			return median(values)
		}
		var loops []float64
		for _, t := range get("a7_empty", 0) {
			if t.ticks <= 0 && err == nil {
				return fmt.Errorf("invalid empty-loop duration for mode %d", mode)
			}
			loops = append(loops, float64(t.count)*float64(c.hz)/float64(t.ticks)/1000)
		}
		trace := ms("bus_trace", 8192)
		if mode == 1 {
			baseline = trace
		}
		if err != nil {
			return err
		}
		if baseline <= 0 {
			return fmt.Errorf("missing positive sleep baseline")
		}
		data := []float64{median(loops), ms("bus_arm", 16384), ms("bus_thumb", 16384), ms("bus_itcm", 256), ms("bus_trace", 1024), trace, trace / baseline, ms("bus_read", 16384)}
		row := make([]string, 17)
		row[0] = modes[mode]
		if mode >= 3 {
			pending := 0
			for _, t := range get("ipc_tail", 4) {
				pending += t.count
			}
			data = append(data, ms("bus_spc", 16384), float64(pending), ms("ipc_ack", 4)*1000/64, ms("ipc_total", 16), ms("ipc_total", 128), ms("ipc_total", 1024), ms("a7_pump", 0), ms("a7_dsp_work", 0))
			row[10] = strconv.Itoa(pending)
		}
		if err != nil {
			return err
		}
		for i, v := range data {
			if i != 9 {
				row[i+1] = decimal(v)
			}
		}
		w.Write(row)
	}
	return nil
}

func compare(args []string) error {
	f := flag.NewFlagSet("compare", flag.ContinueOnError)
	arm := f.Bool("arm7", false, "summarize ARM7 contention")
	video := f.Bool("video", false, "summarize or compare video transfers")
	scan := f.Bool("scan", false, "export captured scanline checks")
	summary := f.Bool("summary", false, "summarize all timings")
	if err := parse(f, args, -1); err != nil {
		return err
	}
	modes := 0
	for _, mode := range []bool{*arm, *summary, *video, *scan} {
		if mode {
			modes++
		}
	}
	if modes > 1 {
		return fmt.Errorf("choose only one of --summary, --arm7, --video and --scan")
	}
	if *video {
		return videoReport(os.Stdout, f.Args())
	}
	expected := 2
	if *arm || *summary || *scan {
		expected = 1
	}
	if f.NArg() != expected {
		return fmt.Errorf("compare expects %d input file(s), got %d", expected, f.NArg())
	}
	if *scan {
		return scanReport(os.Stdout, f.Arg(0))
	}
	return reportTimings(os.Stdout, f.Args(), *arm, *summary)
}

func reportTimings(out io.Writer, paths []string, arm, summary bool) error {
	c, err := loadCapture(paths[0])
	if err != nil {
		return err
	}
	w := csv.NewWriter(out)
	w.UseCRLF = true
	if arm {
		if err := contention(w, c); err != nil {
			return err
		}
	} else {
		var device sampleTable
		if !summary {
			d, err := loadCapture(paths[1])
			if err != nil {
				return err
			}
			device = measurements(paths[1], d)
		}
		timingTable(w, measurements(paths[0], c), device)
	}
	w.Flush()
	return w.Error()
}
