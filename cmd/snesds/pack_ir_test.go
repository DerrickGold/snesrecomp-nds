package main

import (
	"os/exec"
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
			if strings.Contains(got, "_clocked") {
				t.Fatal("clocked dependency added to ordinary header")
			}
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

func TestClockedRecordPlacement(t *testing.T) {
	hot := recordPrefix + strings.Repeat("a", 24)
	cold := recordPrefix + strings.Repeat("b", 24)
	records := []record{{name: hot, data: "a\x00"}, {name: cold, data: "b\x00"}}
	calls := "sr_compact_run_block_clocked(cpu, " + hot + ", 0xFF008000u);\n" +
		"sr_compact_run_block_clocked(cpu, " + cold + ", 0x8100FFFEu);\n"
	for _, tc := range []struct{ mode, first, second string }{
		{"resident", "sr_compact_run_block_clocked(cpu, SNESDS_PACKED_IR_DATA + 0x00000u", "sr_compact_run_block_clocked(cpu, SNESDS_PACKED_IR_DATA + 0x00002u"},
		{"hybrid", "sr_compact_run_block_clocked(cpu, SNESDS_PACKED_IR_DATA + 0x00000u", "sr_compact_run_cached_block_clocked(cpu, 0x00201000u"},
		{"paged", "sr_compact_run_cached_block_clocked(cpu, 0x00200000u", "sr_compact_run_cached_block_clocked(cpu, 0x00200002u"},
	} {
		t.Run(tc.mode, func(t *testing.T) {
			var warm set
			if tc.mode == "hybrid" {
				warm = set{hot: true}
			}
			layout, err := layoutRecords(records, "", warm, tc.mode == "resident", tc.mode == "hybrid")
			if err != nil {
				t.Fatal(err)
			}
			got, err := layout.rewrite(calls)
			want := tc.first + ", 0xFF008000u);\n" + tc.second + ", 0x8100FFFEu);\n"
			if err != nil || got != want {
				t.Fatalf("rewrite: %v\n%s", err, got)
			}
			if _, err := layout.rewrite("sr_compact_run_block_clocked(cpu, " + hot + ");"); err == nil {
				t.Fatal("dropped a clocked head with no token")
			}
			if tc.mode == "hybrid" {
				// Exercise both paths in the same C translation unit.
				t.Run("checkpoints", func(t *testing.T) { checkClockedHeads(t, layout, got) })
			}
		})
	}
}

func checkClockedHeads(t *testing.T, layout irLayout, calls string) {
	cc, err := exec.LookPath("cc")
	if err != nil {
		t.Skip("C compiler unavailable")
	}
	dir := t.TempDir()
	header, err := layout.header(runDecl+`
#define sr_compact_run_block_clocked(cpu, code, token) do { \
    cpu_trace_block_clocked((cpu), (token)); \
    WatchdogCheck(); \
    sr_compact_run((cpu), (code)); \
} while (0)
`, "ir.bin")
	if err != nil {
		t.Fatal(err)
	}
	put(t, dir, "compact_v2.h", header)
	put(t, dir, "snesds_shared.h", `
#define SNESDS_STOCK_RAM 1
#define SNESDS_STOCK_PACKED_IR 1
#define SNESDS_STOCK_HYBRID_IR 1
#define SNESDS_STOCK_IR_CACHE_ADDR image
`)
	source := put(t, dir, "check.c", `
#include <assert.h>
#include <stdint.h>
typedef uint8_t uint8;
typedef uint32_t uint32;
typedef unsigned CpuState;
#include "compact_v2.h"
static const uint8 image[] = {'a', 0};
static void cpu_trace_block_clocked(CpuState *cpu, uint32 token) {
    uint32 expected = *cpu == 0 ? 0xFF008000u : 0x8100FFFEu;
    assert((*cpu == 0 || *cpu == 3) && token == expected);
#if !SNESRECOMP_BLOCK_CLOCK_HINTS
    token &= 0xffffffu;
    assert(token == (*cpu == 0 ? 0x8000u : 0xfffeu));
#endif
    ++*cpu;
}
#define WatchdogCheck() do { assert(*cpu == 1 || *cpu == 4); ++*cpu; } while (0)
void sr_compact_run(CpuState *cpu, const uint8 *code) {
    assert(*cpu == 2 && code == image);
    ++*cpu;
}
void sr_compact_run_cached(CpuState *cpu, uint32 descriptor) {
    assert(*cpu == 5 && descriptor == 0x00201000u);
    ++*cpu;
}
int main(void) {
    CpuState state = 0, *cpu = &state;
`+calls+`
    assert(state == 6);
    return 0;
}
`)
	bin := filepath.Join(dir, "check")
	for _, hints := range []string{"0", "1"} {
		if out, err := exec.Command(cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-DSNESRECOMP_BLOCK_CLOCK_HINTS="+hints, source, "-o", bin).CombinedOutput(); err != nil {
			t.Fatalf("compiling with hints=%s: %v\n%s", hints, err, out)
		}
		if out, err := exec.Command(bin).CombinedOutput(); err != nil {
			t.Fatalf("running with hints=%s: %v\n%s", hints, err, out)
		}
	}
}
