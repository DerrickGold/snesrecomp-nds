package main

import (
	"fmt"
	"math/bits"
	"os"
	"path/filepath"
	"slices"
	"strings"
)

// A ROM watch row has one bit per 4 KiB page of a 1 MiB image.
type pages [4]uint64

func (p pages) count() int {
	n := 0
	for _, v := range p {
		n += bits.OnesCount64(v)
	}
	return n
}

func (p *pages) merge(other pages) {
	for i, v := range other {
		p[i] |= v
	}
}

func (p pages) coarsen(kib int) pages {
	if kib == 4 {
		return p
	}
	var out pages
	for offset, mask := range p {
		for mask != 0 {
			i := (offset*64 + bits.TrailingZeros64(mask)) / (kib / 4)
			out[i/64] |= 1 << (i % 64)
			mask &= mask - 1
		}
	}
	return out
}

func windowMax(rows []pages, width int) int {
	best := 0
	for i := 0; i < max(1, len(rows)-width+1); i += max(1, width/4) {
		var seen pages
		for _, p := range rows[i:min(len(rows), i+width)] {
			seen.merge(p)
		}
		best = max(best, seen.count())
	}
	return best
}

// The first slots distinct pages count as a free preload.
func lru(rows []pages, slots int) (loads, worst int) {
	var order []int
	for _, r := range rows {
		misses := 0
		for base, mask := range r {
			for mask != 0 {
				page := base*64 + bits.TrailingZeros64(mask)
				mask &= mask - 1
				if i := slices.Index(order, page); i >= 0 {
					order = slices.Delete(order, i, i+1)
				} else if len(order) >= slots {
					order = slices.Delete(order, 0, 1)
					misses++
				}
				order = append(order, page)
			}
		}
		loads += misses
		worst = max(worst, misses)
	}
	return
}

func romCensus(args []string) error {
	if len(args) == 0 {
		return fmt.Errorf("rom-census-report expects DIR [NAME...]")
	}
	names := args[1:]
	if len(names) == 0 {
		files, err := readDirFiles(args[0], "*.rw")
		if err != nil {
			return err
		}
		for _, f := range files {
			names = append(names, strings.TrimSuffix(filepath.Base(f), ".rw"))
		}
	}
	rows := map[string][]pages{}
	var union pages
	totals := map[string]pages{}
	grains := []int{4, 8, 16, 32}
	fmt.Println("ROM pages read (of 1024 KB), per replay:")
	fmt.Printf("%-8s %7s", "replay", "frames")
	for _, g := range grains {
		fmt.Printf(" %9s", fmt.Sprintf("%dK pages", g))
	}
	fmt.Println()
	printSet := func(p pages) {
		for _, g := range grains {
			fmt.Printf(" %9s", fmt.Sprintf("%4d KB", p.coarsen(g).count()*g))
		}
		fmt.Println()
	}
	for _, name := range names {
		data, err := os.ReadFile(filepath.Join(args[0], name+".rw"))
		if err != nil {
			return err
		}
		if len(data)%32 != 0 {
			return fmt.Errorf("%s: incomplete ROM watch frame", name)
		}
		var total pages
		for len(data) > 0 {
			var row pages
			for j := range row {
				row[j] = le.Uint64(data[j*8:])
			}
			data = data[32:]
			rows[name] = append(rows[name], row)
			total.merge(row)
		}
		union.merge(total)
		totals[name] = total
		fmt.Printf("%-8s %7d", name, len(rows[name]))
		printSet(total)
	}
	fmt.Printf("%-8s %7s", "union", "")
	printSet(union)
	fmt.Printf("%-8s %7s", "in all", "")
	// Intersection is computed after coarsening to account for runs hitting
	// different 4 KiB subpages of the same larger page.
	for _, g := range grains {
		var common pages
		for i, name := range names {
			p := totals[name].coarsen(g)
			if i == 0 {
				common = p
			} else {
				for j := range common {
					common[j] &= p[j]
				}
			}
		}
		fmt.Printf(" %9s", fmt.Sprintf("%4d KB", common.count()*g))
	}
	fmt.Println()
	fmt.Println("\nLargest working set in a sliding window (8 KB pages, KB):")
	fmt.Printf("%-8s", "replay")
	widths := []int{60, 600, 3600}
	for _, w := range widths {
		fmt.Printf(" %7s", fmt.Sprintf("%ds", w/60))
	}
	fmt.Println()
	coarse := func(name string, g int) []pages {
		v := make([]pages, len(rows[name]))
		for i, row := range rows[name] {
			v[i] = row.coarsen(g)
		}
		return v
	}
	for _, name := range names {
		a := coarse(name, 8)
		fmt.Printf("%-8s", name)
		for _, w := range widths {
			fmt.Printf(" %7d", windowMax(a, w)*8)
		}
		fmt.Println()
	}
	caps := []int{128, 256, 384, 512, 768}
	for _, g := range []int{8, 32} {
		fmt.Printf("\nLRU cache of %d KB pages: loads after warm-up / worst loads in one frame\n", g)
		fmt.Printf("%-8s", "replay")
		for _, c := range caps {
			fmt.Printf(" %11s", fmt.Sprintf("%d KB", c))
		}
		fmt.Println()
		for _, name := range names {
			a := coarse(name, g)
			fmt.Printf("%-8s", name)
			for _, c := range caps {
				l, w := lru(a, c/g)
				fmt.Printf(" %11s", fmt.Sprintf("%5d/%-3d", l, w))
			}
			fmt.Println()
		}
	}
	return nil
}
