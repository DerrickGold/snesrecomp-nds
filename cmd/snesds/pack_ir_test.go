package main

import (
	"path/filepath"
	"strings"
	"testing"
)

func TestCompactTickets(t *testing.T) {
	hash := strings.Repeat("a", 24)
	name := recordPrefix + hash
	for _, tc := range []struct{ mode, call string }{
		{"resident", "sr_compact_run_block(cpu, SNESDS_PACKED_IR_DATA + 0x00001u, 0x008000u)"},
		{"paged", "sr_compact_run_cached_block(cpu, 0x00200000u, 0x008000u)"},
		{"hybrid", "sr_compact_run_block(cpu, SNESDS_PACKED_IR_DATA + 0x00000u, 0x008000u)"},
		{"missing-base", ""},
	} {
		t.Run(tc.mode, func(t *testing.T) {
			dir := t.TempDir()
			header := runDecl + "\nextern const uint8 sr_compact_run_data[3];\n#define " + name + " (sr_compact_run_data + 1u) /* 2 bytes, pc $008000 */\n#define SNESRECOMP_COMPACT_PACKED_TICKETS 1\n"
			if tc.mode != "missing-base" {
				header += recordBase
			}
			h := put(t, dir, "compact_v2.h", header)
			put(t, dir, "compact_v2.c", "const uint8 sr_compact_run_data[3] = {0x04, 0x02, 0x00};\n")
			line := "sr_compact_ticket(cpu, sr_compact_enter_000000, 0x01008000u, sr_compact_run_block(cpu, " + name + ", 0x008000u));\n"
			bank := put(t, dir, "bank.c", line)
			args := []string{"pack-ir", dir, filepath.Join(dir, "assets")}
			switch tc.mode {
			case "resident", "missing-base":
				args = append(args, "--resident-image")
			case "hybrid":
				args = append(args, "--hot-records", put(t, dir, "hot", hash+"\n"), "--direct-hot")
			}
			err := run(args)
			if tc.mode == "missing-base" {
				if err == nil || !strings.Contains(err.Error(), "missing compact record base") || contents(t, bank) != line || contents(t, h) != header {
					t.Fatalf("unsafe rewrite, err = %v", err)
				}
				return
			}
			if err != nil {
				t.Fatal(err)
			}
			got := contents(t, h)
			if tc.mode == "resident" || tc.mode == "hybrid" {
				if !strings.Contains(got, `#include "snesds_shared.h"`) ||
					!strings.Contains(got, "#if !SNESDS_STOCK_RAM || !SNESDS_STOCK_PACKED_IR || !SNESDS_STOCK_"+strings.ToUpper(tc.mode)+"_IR") ||
					!strings.Contains(got, "#define SNESDS_PACKED_IR_DATA ((const uint8 *)SNESDS_STOCK_IR_CACHE_ADDR)") {
					t.Fatalf("wrong shared memory layout in %s header:\n%s", tc.mode, got)
				}
			}
			if tc.mode == "resident" {
				if !strings.Contains(got, "#define SR_COMPACT_RECORD_POOL SNESDS_PACKED_IR_DATA\n") {
					t.Fatal(got)
				}
			} else if strings.Contains(got, "#define SR_COMPACT_RECORD_POOL ") {
				t.Fatal(got)
			}
			if got := contents(t, bank); !strings.Contains(got, tc.call) {
				t.Fatal(got)
			}
		})
	}
}

func TestPackedRecordBoundaries(t *testing.T) {
	records := []record{
		{name: "first", data: strings.Repeat("a", recordPage-2) + "\x00"},
		{name: "second", data: "b\x00", pc: 1},
		{name: "alias", data: "b\x00", pc: 2},
		{name: "oversized", data: strings.Repeat("z", recordPage-1) + "\x00"},
	}
	l, err := layoutRecords(records, "", nil, false, false)
	if err != nil {
		t.Fatal(err)
	}
	if len(l.data) != 2*recordPage || l.words["second"]&offsetMask != recordPage || l.words["alias"] != l.words["second"] || l.oversized["oversized"] != records[3].data {
		t.Fatal(l.words)
	}
	records = []record{{name: "all", data: "abc\x00"}, {name: "suffix", data: "bc\x00"}}
	l, err = layoutRecords(records, "", set{"all": true}, false, true)
	if err != nil || l.words["suffix"]&offsetMask != 1 || l.hotBytes != recordPage || len(l.data) != recordPage {
		t.Fatalf("suffix reuse: %v, %v", l.words, err)
	}
	if _, err = layoutRecords(records, "", nil, false, true); err == nil {
		t.Fatal("allowed empty direct hot list")
	}
	if _, err = layoutRecords(records, "", set{"all": true}, true, false); err == nil {
		t.Fatal("allowed resident prefix")
	}
}

func TestRejectInvalidRecords(t *testing.T) {
	name := recordPrefix + strings.Repeat("b", 24)
	decl := "const uint8 " + name + "[2] = {0x01, 0x00};\n"
	for _, src := range []string{decl + decl, strings.Replace(decl, "0x00", "0x02", 1), strings.Replace(decl, "[2]", "[4]", 1)} {
		if _, _, err := records(src, ""); err == nil {
			t.Fatal(src)
		}
	}
}
