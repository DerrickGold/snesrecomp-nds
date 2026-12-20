package main

import (
	"slices"
	"strings"

	"github.com/DerrickGold/snesrecomp-nds/armelf"
)

// These counts are from the final compiler catalogue. There is no replay
// input. Older reports and explicit compiler layouts never request a redo.
type packedExecutor struct {
	Uses    []int `json:"handler_uses"`
	Primary int   `json:"primary_handlers"`
	Calls   bool  `json:"secondary_calls"`
	Auto    bool  `json:"auto_split"`
}

const packedRun = "sr_compact_run"
const scanout = "run_ppu_scanout"

type packedPlan struct {
	Ranking     []int  `json:"handler_uses,omitempty"` // kept by the initial plan to check regeneration
	Reason      string `json:"reason"`
	Handlers    int    `json:"handlers"`
	Bytes       int    `json:"executor_bytes"`
	Budget      int    `json:"budget"`
	Primary     int    `json:"primary_handlers"`
	Retry       int    `json:"retry_handlers,omitempty"`
	PrimaryUses int64  `json:"primary_uses"`
	TotalUses   int64  `json:"total_uses"`
	Placed      bool   `json:"placed"`
}

// On every retry compare the complete static ranking against the first
// pass. A new catalogue makes the original cutoff and budget meaningless.
func (p *packedPlan) matches(r *packedExecutor) bool {
	return p != nil && p.Primary > 0 && !p.Placed && len(p.Ranking) == p.Handlers &&
		r != nil && slices.Equal(p.Ranking, r.Uses)
}

// Only a list-selected driver may give up its slot. A wrapper of the same
// name can also exist in ordinary RAM. Never count it, other platform
// callbacks, section attributes, or a name shared by multiple list entries.
func scanoutSlot(lists string, image armelf.Image) int {
	eligible := false
	for line := range strings.Lines(lists) {
		key, _, _ := strings.Cut(line, "#")
		key = strings.TrimPrefix(strings.TrimSpace(key), "?")
		name, _, _ := strings.Cut(key, "@")
		if name == scanout {
			if eligible || key != "run_ppu_scanout@runner_ppu_services.o" {
				return 0
			}
			eligible = true
		}
	}
	if !eligible {
		return 0
	}
	n := 0
	for _, s := range image.Symbols {
		if s.Kind == 2 && s.Name == scanout && s.Address >= itcmStart && s.Address < mainStart && s.Size > 0 {
			if n != 0 || s.Size%4 != 0 {
				return 0
			}
			n = int(s.Size)
		}
	}
	return n
}

// A full executor's average handler size is only a planning estimate.
// Re-run on the actual split ELF before changing placement. Never spend
// both the slot and existing headroom or displace another selected helper.
func (p *fastPlan) packed(r *packedExecutor, run helper, slot, check int) packedPlan {
	d := packedPlan{Bytes: run.Size}
	reject := func(reason string) packedPlan { d.Reason = reason; return d }
	if r == nil {
		return reject("missing handler counts")
	}
	d.Handlers = len(r.Uses)
	if d.Handlers < 2 || run.Size <= 0 || run.Use <= 0 {
		return reject("no active resident executor")
	}
	if check == 0 {
		if !r.Auto || r.Calls || r.Primary != d.Handlers {
			return reject("compiler layout already specified")
		}
	} else if r.Auto || !r.Calls || r.Primary != check || check >= d.Handlers || check > 253 || check < 1 {
		return reject("regenerated layout does not match request")
	}
	// placeFast may have provisionally displaced helpers to fit the seed.
	// A scanout swap is an alternative to those evictions. Price it against
	// the full seed, and commit it only if every helper can stay.
	seed := p.Bytes
	for _, h := range p.Leave {
		if h.Name == scanout || h.Size <= 0 {
			return reject("cannot restore seed helper")
		}
		seed += h.Size
	}
	room := p.Capacity - itcmMargin - seed
	d.Budget = max(room, slot+min(0, room))
	if room < 0 && d.Budget <= 0 {
		return reject("scanout slot cannot cover seed pressure")
	}
	n := check
	whole := check == 0 && (run.Size+3)&^3 <= d.Budget
	if whole {
		n = d.Handlers
	} else if check == 0 {
		unit := (run.Size + d.Handlers - 1) / d.Handlers
		// Estimate the same candidate from the whole slot even under
		// pressure. Its actual primary is often smaller than this estimate.
		// Only the measured check below can spend the reduced budget.
		n = min(253, d.Handlers-1, max(room, slot)/unit)
	}
	if n < 1 {
		return reject("no handler fits")
	}
	for i, v := range r.Uses {
		if v < 0 || v > 1<<31-1 || i > 0 && r.Uses[i-1] < v {
			return reject("invalid handler counts")
		}
		d.TotalUses += int64(v)
		if i < n {
			d.PrimaryUses += int64(v)
		}
	}
	if d.PrimaryUses <= d.TotalUses/2 {
		return reject("primary handlers cover at most half of static uses")
	}
	if check == 0 && !whole {
		d.Primary = n
		d.Ranking = r.Uses
		d.Reason = "try ranked split"
		return d
	}
	run.Size = (run.Size + 3) &^ 3
	if run.Size > d.Budget {
		d.Retry = smallerPrimary(r.Uses, d.TotalUses, check, run.Size, d.Budget)
		return reject("compiled primary exceeds budget")
	}
	if len(p.Leave) != 0 {
		p.Stay = append(p.Stay, p.Leave...)
		p.Leave = nil
		p.Bytes = seed
	}
	if run.Size > room {
		p.Leave = append(p.Leave, helper{Name: scanout, Size: slot})
		p.Bytes -= slot
	}
	p.Enter = append(p.Enter, run)
	p.Bytes += run.Size
	d.Primary = n
	d.Placed = true
	d.Reason = "measured primary fits"
	if whole {
		d.Reason = "whole executor fits"
	}
	return d
}

// smallerPrimary suggests the next count to try after a measured primary of
// size bytes with check handlers missed the budget, or 0 for none. A miss of
// at most one average handler steps down one handler. A larger miss scales
// the count by budget/size and leaves one handler of slack for fixed
// dispatch costs. The suggestion is always smaller than check, so a driver
// that repeats the check on each suggestion ends. It is never placed without
// its own check, and it must still cover more than half of the static uses.
func smallerPrimary(uses []int, total int64, check, size, budget int) int {
	retry := check - 1
	if unit := (size + check - 1) / check; size-budget > unit {
		retry = int(int64(check)*int64(budget)/int64(size)) - 1
	}
	if retry < 1 || retry >= check || retry > len(uses) {
		return 0
	}
	var covered int64
	for _, v := range uses[:retry] {
		covered += int64(v)
	}
	if covered <= total/2 {
		return 0
	}
	return retry
}
