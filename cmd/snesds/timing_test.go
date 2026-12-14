package main

import (
	"bytes"
	"crypto/sha256"
	"encoding/csv"
	"fmt"
	"strings"
	"testing"
)

func TestTimingFixtures(t *testing.T) {
	// Keep the exact LZ10 input sequence used for existing hardware captures.
	data, rows := fixtureData()
	if got := fmt.Sprintf("%x", sha256.Sum256(data)); got != "f9069f9c0d5e86be5c793e71a0fbb8cb5578acd50fafd9e3c8486f9ce4a6b2bc" {
		t.Fatal(got)
	}
	if got := fmt.Sprintf("%x", sha256.Sum256([]byte(rows))); got != "cc66b14897d6928b60ddfcb6c7bf16f9c0d2f5f7ac7d21f34120d3447178913f" {
		t.Fatal(got)
	}
}

func reportRows(t *testing.T, data string, summary bool) map[string]map[string]string {
	t.Helper()
	path := put(t, t.TempDir(), "probe.csv", data)
	args := []string{path}
	if !summary {
		args = append(args, path)
	}
	var buf bytes.Buffer
	if err := reportTimings(&buf, args, false, summary); err != nil {
		t.Fatal(err)
	}
	rows, err := csv.NewReader(&buf).ReadAll()
	if err != nil || len(rows) < 2 {
		t.Fatalf("report has %d rows, %v", len(rows), err)
	}
	result := map[string]map[string]string{}
	for _, row := range rows[1:] {
		fields := map[string]string{}
		for i, cell := range row {
			fields[rows[0][i]] = cell
		}
		result[strings.Join(row[:3], ",")] = fields
	}
	return result
}

func TestInputTimingSeparatesModes(t *testing.T) {
	rows := reportRows(t, `# snesds-timing-v1,hz,1000000,rows,3
irq_publish,2048,0,105,192194,6,0
irq_publish,2048,0,50,192193,13,0
irq_publish,2048,1,70,192193,13,0
# end
`, true)
	if len(rows) != 2 || rows["irq_publish,2048,6"] == nil || rows["irq_publish,2048,13"] == nil {
		t.Fatalf("input modes were merged: %v", rows)
	}
}

func TestSummaryUsesLastCompleteRun(t *testing.T) {
	rows := reportRows(t, `# snesds-timing-v1,hz,1000000,rows,1
refresh,0,0,99,1,1,0
# end
# snesds-timing-v1,hz,1000000,rows,6
refresh,0,0,80,1,17,0
refresh,0,1,800,1,400,1
bus_trace,8192,0,12,8192,4,0
bus_trace,8192,1,14,8192,4,0
bus_trace,8192,0,28,8192,6,1
raster_reads,48,0,300,1500,0,0
# end
# snesds-timing-v1,hz,1000000,rows,3
`, true)
	blank := rows["blank,0,0"]
	valid := rows["bus_trace,8192,4"]
	invalid := rows["bus_trace,8192,6"]
	if blank["median_us"] != "17.0" || blank["errors"] != "1" || valid["valid_trials"] != "2" || valid["min_us"] != "12.0" || valid["median_us"] != "13.0" || valid["max_us"] != "14.0" || invalid["median_us"] != "" || invalid["errors"] != "1" || rows["raster_reads,48,0"]["median_us"] != "200.0" {
		t.Fatal(rows)
	}
}

func TestCompareSeparatesCompressionProfiles(t *testing.T) {
	rows := reportRows(t, `# snesds-timing-v1,hz,1000000,rows,2
fat_lz_total,4096,0,100,1,1024,0
fat_lz_total,4096,0,140,1,2560,0
# end
`, false)
	if rows["fat_lz_total,4096,1024"]["device_over_ref"] != "1.0" || rows["fat_lz_total,4096,2560"]["device_us"] != "140.0" {
		t.Fatal(rows)
	}
	if err := compare([]string{"--summary=false", "summary"}); err == nil {
		t.Fatal("accepted single input without summary")
	}
}

func TestARM7Columns(t *testing.T) {
	c := capture{hz: 1000000}
	for mode := 1; mode <= 7; mode++ {
		for i := range 5 {
			add := func(name string, size int) { c.rows = append(c.rows, trial{name, size, i, 1000, 1, mode, 0}) }
			add("a7_empty", 0)
			add("bus_arm", 16384)
			add("bus_thumb", 16384)
			add("bus_itcm", 256)
			add("bus_trace", 1024)
			add("bus_trace", 8192)
			add("bus_read", 16384)
			if mode >= 3 {
				add("bus_spc", 16384)
				add("ipc_tail", 4)
				add("ipc_ack", 4)
				add("ipc_total", 16)
				add("ipc_total", 128)
				add("ipc_total", 1024)
				add("a7_pump", 0)
				add("a7_dsp_work", 0)
			}
		}
	}
	var b bytes.Buffer
	w := csv.NewWriter(&b)
	if err := contention(w, c); err != nil {
		t.Fatal(err)
	}
	w.Flush()
	rows, err := csv.NewReader(&b).ReadAll()
	if err != nil || len(rows) != 8 || len(rows[0]) != 17 || rows[1][16] != "" || rows[2][16] != "" || rows[3][10] != "5" {
		t.Fatalf("rows %v, error %v", rows, err)
	}
}

func TestROMCensus(t *testing.T) {
	rows := []pages{{3}, {2}, {4}, {1}}
	if got := windowMax(rows, 3); got != 3 {
		t.Fatal(got)
	}
	if misses, worst := lru(rows, 2); misses != 2 || worst != 1 {
		t.Fatalf("loads=%d worst=%d", misses, worst)
	}
	if got := (pages{3, 1, 0, 1 << 63}).coarsen(8); got != (pages{1 | 1<<32, 1 << 63}) {
		t.Fatal(got)
	}
}
