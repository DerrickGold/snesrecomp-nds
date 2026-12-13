package main

import (
	"cmp"
	"fmt"
	"os"
	"regexp"
	"slices"
	"sort"
	"strconv"
	"strings"
)

type counts struct {
	values map[string]int
	order  []string
}

func (c *counts) add(name string, n int) {
	if c.values == nil {
		c.values = map[string]int{}
	}
	if _, ok := c.values[name]; !ok {
		c.order = append(c.order, name)
	}
	c.values[name] += n
}

func (c counts) print(total, n int) {
	order := slices.Clone(c.order)
	slices.SortStableFunc(order, func(a, b string) int { return cmp.Compare(c.values[b], c.values[a]) })
	for _, name := range order[:min(n, len(order))] {
		fmt.Printf("  %5.1f%%  %.100s\n", float64(100*c.values[name])/float64(total), name)
	}
}

var areaPatterns = []struct {
	name    string
	pattern *regexp.Regexp
}{
	{"audio: S-DSP", regexp.MustCompile(`snaggletooth|dsp_|Dsp|sr_dsp`)},
	{"audio: SPC700", regexp.MustCompile(`^spc_|Spc[A-Z_]|apu_|Apu`)},
	{"video: PPU", regexp.MustCompile(`ppu|Ppu|PPU|scanout|Scanout`)},
	{"game: recompiled", regexp.MustCompile(`^bank_|_M[01]X[01]$`)},
	{"DS: present", regexp.MustCompile(`SnesDs_Video`)},
	{"idle/IRQ", regexp.MustCompile(`swiWaitForVBlank|IntrMain|swiIntrWait|^Sample$`)},
}

func profileSymbols(elf string, objects bool) ([]function, error) {
	opts := []string{"-n", "-C", elf}
	if objects {
		opts = []string{"-n", "-S", "-C", elf}
	}
	data, err := output("arm-none-eabi-nm", opts...)
	if err != nil {
		return nil, err
	}
	var syms []function
	for line := range strings.SplitSeq(data, "\n") {
		n := 3
		kinds := "tTwW"
		if objects {
			n = 4
			kinds = "bBdD"
		}
		p := strings.SplitN(line, " ", n)
		if len(p) != n || len(p[n-2]) != 1 || !strings.Contains(kinds, p[n-2]) {
			continue
		}
		addr, err := hexNum(p[0])
		if err != nil {
			return nil, err
		}
		size := 0
		if objects {
			size, err = hexNum(p[1])
			if err != nil {
				return nil, err
			}
		} else {
			addr &^= 1
		}
		syms = append(syms, function{addr, size, p[n-2], p[n-1]})
	}
	return syms, nil
}

func resolve(s []function, addr int, object bool) string {
	if !object {
		addr &^= 1
	}
	i := sort.Search(len(s), func(i int) bool { return s[i].addr > addr }) - 1
	if i >= 0 && (!object || addr < s[i].addr+s[i].size) {
		return s[i].name
	}
	if !object {
		return "?"
	}
	if addr >= 0x0C800000 && addr < 0x0D000000 || addr >= 0x02FF0000 {
		return "heap/stack"
	}
	return fmt.Sprintf("%#x", addr)
}

func profileReport(args []string) error {
	if len(args) < 2 || len(args) > 3 {
		return fmt.Errorf("profile-report expects ELF DUMP [N]")
	}
	top := 30
	if len(args) == 3 {
		n, err := strconv.Atoi(args[2])
		if err != nil || n < 0 {
			return fmt.Errorf("bad top count")
		}
		top = n
	}
	data, err := os.ReadFile(args[1])
	if err != nil {
		return err
	}
	if len(data) < 8 {
		return fmt.Errorf("incomplete profile header")
	}
	n := int(le.Uint32(data[4:]))
	if n > 65536 || len(data) < 8+4*n {
		return fmt.Errorf("invalid profile length for %d samples", n)
	}
	funcs, err := profileSymbols(args[0], false)
	if err != nil {
		return err
	}
	hasR0 := len(data) >= 8+8*65536
	var objects []function
	if hasR0 {
		objects, err = profileSymbols(args[0], true)
		if err != nil {
			return err
		}
	}
	var hits, areas, dests counts
	memory := regexp.MustCompile(`mem(set|cpy)|lwordset|wordset`)
	for i := range n {
		name := resolve(funcs, int(le.Uint32(data[8+i*4:])), false)
		hits.add(name, 1)
		if hasR0 && memory.MatchString(name) {
			dests.add(resolve(objects, int(le.Uint32(data[8+4*(65536+i):])), true), 1)
		}
	}
	for _, name := range hits.order {
		label := "other"
		for _, a := range areaPatterns {
			if a.pattern.MatchString(name) {
				label = a.name
				break
			}
		}
		areas.add(label, hits.values[name])
	}
	fmt.Printf("%d samples (magic %#x)\n", n, le.Uint32(data))
	areas.print(n, len(areas.order))
	fmt.Println("top functions:")
	hits.print(n, top)
	if hasR0 && n > 0 {
		fmt.Println("memset/memcpy destinations:")
		dests.print(n, 12)
	}
	return nil
}
