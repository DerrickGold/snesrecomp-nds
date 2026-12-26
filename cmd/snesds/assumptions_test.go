package main

import (
	"debug/elf"
	"fmt"
	"strings"
	"testing"

	"github.com/DerrickGold/snesrecomp-nds/armelf"
)

func TestAssumptionTable(t *testing.T) {
	table := armelf.Symbol{Name: "g_sr_assumption_counts", Kind: uint8(elf.STT_OBJECT), Writable: true, Address: 0x02200000, Size: 60}
	local, moved, resized, other := table, table, table, table
	local.Name += ".lto_priv.0"
	moved.Address += 4
	resized.Size += 12
	other.Name += "_other"
	readonly, function, empty, overflow := table, table, table, table
	readonly.Writable = false
	function.Kind = uint8(elf.STT_FUNC)
	empty.Size = 0
	overflow.Address = 0xfffffffc
	for _, c := range []struct {
		name    string
		symbols []armelf.Symbol
		ok      bool
	}{
		{"global", []armelf.Symbol{other, table}, true},
		{"local", []armelf.Symbol{local, other}, true},
		{"alias", []armelf.Symbol{table, local}, true},
		{"absent", []armelf.Symbol{other}, false},
		{"different addresses", []armelf.Symbol{table, moved}, false},
		{"different sizes", []armelf.Symbol{table, resized}, false},
		{"empty first", []armelf.Symbol{empty, table}, false},
		{"read only", []armelf.Symbol{readonly}, false},
		{"function", []armelf.Symbol{function}, false},
		{"overflow", []armelf.Symbol{overflow}, false},
	} {
		at, size, err := assumptionTable(c.symbols)
		if (err == nil) != c.ok || c.ok && (at != table.Address || size != table.Size) {
			t.Errorf("%s: %x %d %v", c.name, at, size, err)
		}
	}
}

func TestAssumptionCountsCommand(t *testing.T) {
	p := newHeapPort(t)
	p.link(4096, nil)
	if out, err := p.tool("assumption-counts", portELF); err == nil || !strings.Contains(out, "-fpromote-count") {
		t.Fatalf("without counters: %v %s", err, out)
	}
	p.add(`.section .array,"aw",%nobits
.type g_sr_assumption_counts.lto_priv.0, %object
g_sr_assumption_counts.lto_priv.0:
.space 60
.size g_sr_assumption_counts.lto_priv.0, 60
`)
	want := fmt.Sprintf("0x%08x:60\n", portArray)
	if out, err := p.tool("assumption-counts", portELF); err != nil || !strings.HasPrefix(out, want) {
		t.Fatalf("want %q, got %q (%v)", want, out, err)
	}
}
