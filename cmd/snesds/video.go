package main

import (
	"encoding/csv"
	"fmt"
	"io"
	"slices"
	"strconv"
	"strings"
)

// v3 keeps the existing timing columns. The upper digits of detail are the
// load ID. The two three-digit fields are the actual entry and exit lines.
var videoLoad = [...]string{"", "blank", "draw", "raster_draw", "audio_draw", "audio_blank"}

func videoSpans(name string) int {
	if strings.HasPrefix(name, "video_scatter_") {
		return 32
	}
	return 1
}

func validVideo(r trial) bool {
	load, first, last := r.detail/1_000_000, r.detail/1000%1000, r.detail%1000
	blank := load == 1 || load == 5
	return load > 0 && load < len(videoLoad) && first <= last && last < 263 &&
		(first >= 192) == blank && (last >= 192) == blank &&
		r.ticks > 0 && r.count == videoSpans(r.name) && r.size >= 0 &&
		(r.size == 0) == (r.name == "video_floor")
}

// measurements retains full batch durations for --summary and normal compare.
// Only the video-specific report divides by the number of spans in a batch.
func videoSamples(path string) (sampleTable, error) {
	c, err := loadCapture(path)
	if err != nil {
		return nil, err
	}
	type videoTrial struct {
		name               string
		bytes, load, index int
	}
	seen := make(map[videoTrial]bool)
	for _, r := range c.rows {
		if !strings.HasPrefix(r.name, "video_") {
			continue
		}
		load := r.detail / 1_000_000
		k := videoTrial{r.name, r.size, load, r.index}
		if seen[k] || load < 1 || load >= len(videoLoad) {
			return nil, fmt.Errorf("%s: duplicate trial or invalid video load at %v", path, k)
		}
		seen[k] = true
	}
	if len(seen) == 0 {
		return nil, fmt.Errorf("%s lacks video transfers, run SnesDsTiming v3", path)
	}
	data := measurements(path, c)
	for k, s := range data {
		if !strings.HasPrefix(k.name, "video_") {
			delete(data, k)
			continue
		}
		for i := range s.times {
			s.times[i] /= float64(videoSpans(k.name))
		}
	}
	return data, nil
}

func videoReport(out io.Writer, paths []string) error {
	if len(paths) < 1 || len(paths) > 2 {
		return fmt.Errorf("compare --video expects one file or a reference and device pair")
	}
	var tables [2]sampleTable
	header := []string{"test", "load", "bytes_per_span", "spans"}
	for i, path := range paths {
		m, err := videoSamples(path)
		if err != nil {
			return err
		}
		tables[i] = m
		prefix := ""
		if len(paths) == 2 {
			prefix = []string{"ref_", "device_"}[i]
		}
		for _, field := range []string{"valid_trials", "errors", "min_us_per_span", "median_us_per_span", "max_us_per_span", "median_MiB_s"} {
			header = append(header, prefix+field)
		}
	}
	if len(paths) == 2 {
		header = append(header, "delta_us_per_span", "device_over_ref")
	}
	w := csv.NewWriter(out)
	w.UseCRLF = true
	w.Write(header)
	for _, k := range timingKeys(tables[0], tables[1]) {
		spans := videoSpans(k.name)
		line := []string{k.name, videoLoad[k.tag], strconv.Itoa(k.size), strconv.Itoa(spans)}
		var us [2]float64
		for i := range paths {
			s := tables[i][k]
			line = append(line, strconv.Itoa(len(s.times)), strconv.Itoa(s.errors))
			lo, midpoint, hi, rate := "", "", "", ""
			if len(s.times) > 0 {
				us[i] = median(s.times)
				lo, midpoint, hi = decimal(slices.Min(s.times)), decimal(us[i]), decimal(slices.Max(s.times))
				if k.size > 0 {
					rate = decimal(float64(k.size) * 1e6 / (us[i] * 1024 * 1024))
				}
			}
			line = append(line, lo, midpoint, hi, rate)
		}
		if len(paths) == 2 {
			delta, ratio := "", ""
			if us[0] > 0 && us[1] > 0 {
				delta, ratio = decimal(us[1]-us[0]), decimal(us[1]/us[0])
			}
			line = append(line, delta, ratio)
		}
		w.Write(line)
	}
	w.Flush()
	return w.Error()
}

// Keep anomalous images and positive controls visible even if a timing was
// flagged. Require a matching detail record for each ordinary timing row.
func scanReport(out io.Writer, path string) error {
	c, err := loadCapture(path)
	if err != nil {
		return err
	}
	if len(c.scan) < 2 || len(c.scan[0]) < 2 || c.scan[0][0] != "test" || c.scan[0][1] != "trial" {
		return fmt.Errorf("%s lacks scanout details, run SnesDsTiming v3", path)
	}
	tests := make(map[[2]string]bool)
	for _, r := range c.rows {
		if strings.HasPrefix(r.name, "scan_") {
			id := [2]string{r.name, strconv.Itoa(r.index)}
			if tests[id] {
				return fmt.Errorf("%s: duplicate scan trial: %v", path, id)
			}
			tests[id] = true
		}
	}
	for _, row := range c.scan[1:] {
		if len(row) != len(c.scan[0]) || !tests[[2]string{row[0], row[1]}] {
			return fmt.Errorf("%s: invalid or duplicate scan detail: %v", path, row)
		}
		delete(tests, [2]string{row[0], row[1]})
	}
	if len(tests) > 0 {
		return fmt.Errorf("%s: missing %d scan details", path, len(tests))
	}
	w := csv.NewWriter(out)
	w.UseCRLF = true
	return w.WriteAll(c.scan)
}
