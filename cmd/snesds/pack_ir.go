package main

import (
	"cmp"
	"crypto/sha256"
	"flag"
	"fmt"
	"os"
	"path/filepath"
	"regexp"
	"slices"
	"strconv"
	"strings"
)

const recordPage = 4096
const recordPrefix = "sr_compact_sequence_"
const recordName = recordPrefix + `[0-9a-f]{24}`
const recordBase = "#define SR_COMPACT_RECORD_POOL sr_compact_run_data\n"
const runDecl = "void sr_compact_run(CpuState *cpu, const uint8 *code);"
const offsetMask = 1<<20 - 1

var recordDef = regexp.MustCompile(`(?m)^const uint8 (` + recordName + `)\[(\d+)\] = \{([^}]+)\};\n`)
var recordDecl = regexp.MustCompile(`(?m)^extern const uint8 ` + recordName + `\[\d+\];\n`)
var poolDef = regexp.MustCompile(`(?m)^const uint8 sr_compact_run_data\[(\d+)\] = \{([^}]+)\};\n`)
var poolDecl = regexp.MustCompile(`(?m)^extern const uint8 sr_compact_run_data\[\d+\];\n`)
var aliasDef = regexp.MustCompile(`(?m)^#define (` + recordName + `) \(sr_compact_run_data \+ (\d+)u\) /\* (\d+) bytes, pc \$([0-9A-F]{6}) \*/\n`)
var compactCall = regexp.MustCompile(`sr_compact_run(_block(?:_clocked)?)?\(cpu, (` + recordName + `)(?:, (0x[0-9A-Fa-f]+u|[A-Za-z_]\w*))?\)`)
var recordRef = regexp.MustCompile(recordName)
var byteValue = regexp.MustCompile(`0x([a-f0-9]{2})`)

type record struct {
	name, data string
	pc, offset int
}
type irLayout struct {
	data                           []byte
	ordered                        []record
	words                          map[string]int
	oversized                      map[string]string
	hotBytes, hotCount             int
	resident, hybrid, preservePool bool
}

func literal(s string) string {
	var data strings.Builder
	for _, m := range byteValue.FindAllStringSubmatch(s, -1) {
		v, _ := hexNum(m[1])
		data.WriteByte(byte(v))
	}
	return data.String()
}

func records(source, header string) ([]record, string, error) {
	var all []record
	var pool string
	if m := poolDef.FindStringSubmatch(source); m != nil {
		pool = literal(m[2])
		size, err := strconv.Atoi(m[1])
		if err != nil || len(pool) != size {
			return nil, "", fmt.Errorf("invalid compact record pool size")
		}
		for _, a := range aliasDef.FindAllStringSubmatch(header, -1) {
			start, e1 := strconv.Atoi(a[2])
			size, e2 := strconv.Atoi(a[3])
			pc, _ := hexNum(a[4])
			if e1 != nil || e2 != nil || size > len(pool) || start > len(pool)-size {
				return nil, "", fmt.Errorf("invalid pooled record %s", a[1])
			}
			all = append(all, record{a[1], pool[start : start+size], pc, start})
		}
	} else {
		for _, m := range recordDef.FindAllStringSubmatch(source, -1) {
			data := literal(m[3])
			n, e := strconv.Atoi(m[2])
			if e != nil || len(data) != n {
				return nil, "", fmt.Errorf("invalid packed record %s", m[1])
			}
			pc := 0xffffff
			if n > 0 && data[0] == 1 {
				pc = 0
				for i := 1; i < min(n, 4); i++ {
					pc |= int(data[i]) << (8 * (i - 1))
				}
			}
			all = append(all, record{m[1], data, pc, 0})
		}
	}
	seen := set{}
	for _, r := range all {
		if !strings.HasSuffix(r.data, "\x00") || seen[r.name] {
			return nil, "", fmt.Errorf("invalid or duplicate packed record %s", r.name)
		}
		seen[r.name] = true
	}
	if len(all) == 0 {
		return nil, "", fmt.Errorf("no packed records, enable a compact hot-PC profile first")
	}
	return all, pool, nil
}

func (l *irLayout) place(r record, offset int) {
	l.words[r.name] = len(r.data)<<20 | offset
	l.ordered = append(l.ordered, r)
}

func layoutRecords(all []record, pool string, hot set, resident, hybrid bool) (irLayout, error) {
	l := irLayout{resident: resident, hybrid: hybrid, preservePool: resident && pool != "", words: map[string]int{}, oversized: map[string]string{}}
	if resident && len(hot) > 0 {
		return l, fmt.Errorf("a resident image does not need a preloaded prefix")
	}
	if hybrid && (resident || len(hot) == 0) {
		return l, fmt.Errorf("direct hot records require a paged image and hot records")
	}
	if l.preservePool {
		// Fixed-offset tickets may address suffixes of the original immutable pool.
		l.data = []byte(pool)
		for _, r := range all {
			l.place(r, r.offset)
		}
	} else {
		var warm, cold []record
		suffixes := set{}
		for _, r := range all {
			if len(r.data) >= recordPage {
				l.oversized[r.name] = r.data
				continue
			}
			if hot[r.name] {
				warm = append(warm, r)
			} else {
				cold = append(cold, r)
			}
			if hybrid {
				suffixes[r.data] = true
			}
		}
		if hybrid && len(warm) == 0 {
			return l, fmt.Errorf("no selected hot records exist in the generated image")
		}
		offsets := map[string]int{}
		for index, part := range [][]record{warm, cold} {
			preload := index == 0
			slices.SortFunc(part, func(a, b record) int {
				if hybrid {
					if !preload && a.pc>>11 != b.pc>>11 {
						return (a.pc >> 11) - (b.pc >> 11)
					}
					if len(a.data) != len(b.data) {
						return len(b.data) - len(a.data)
					}
				}
				return cmp.Or(a.pc-b.pc, strings.Compare(a.name, b.name))
			})
			for _, r := range part {
				offset, found := offsets[r.data]
				if !found {
					// Cache misses fetch a single page. Only directly addressed hot
					// records are allowed to straddle a page boundary.
					if !(hybrid && preload) && len(l.data)%recordPage+len(r.data) > recordPage {
						l.data = pad(l.data, recordPage)
					}
					offset = len(l.data)
					offsets[r.data] = offset
					l.data = append(l.data, r.data...)
					if hybrid {
						for i := 1; i < len(r.data); i++ {
							suffix := r.data[i:]
							if _, exists := offsets[suffix]; !exists && suffixes[suffix] {
								offsets[suffix] = offset + i
							}
						}
					}
				}
				l.place(r, offset)
			}
			l.data = pad(l.data, recordPage)
			if preload {
				l.hotBytes = len(l.data)
				l.hotCount = len(warm)
			}
		}
	}
	if l.hotBytes > 96*1024 || len(l.data) > 1<<20 {
		return l, fmt.Errorf("packed IR exceeds layout limits (%d hot bytes, %d total bytes)", l.hotBytes, len(l.data))
	}
	return l, nil
}

func (l irLayout) rewrite(text string) (string, error) {
	result := compactCall.ReplaceAllStringFunc(text, func(s string) string {
		m := compactCall.FindStringSubmatch(s)
		word, ok := l.words[m[2]]
		// A block head must keep its checkpoint operand. Leave malformed
		// references for the validation below instead of dropping the hook.
		if !ok || (m[1] == "") != (m[3] == "") {
			return s
		}
		offset := word & offsetMask
		fn, arg := "sr_compact_run_cached", fmt.Sprintf("0x%08xu", word)
		if l.resident || l.hybrid && offset < l.hotBytes {
			fn = "sr_compact_run"
			arg = fmt.Sprintf("SNESDS_PACKED_IR_DATA + 0x%05xu", offset)
		}
		if m[1] != "" {
			fn += m[1]
			arg += ", " + m[3]
		}
		return fn + "(cpu, " + arg + ")"
	})
	for _, ref := range recordRef.FindAllString(result, -1) {
		if _, ok := l.oversized[ref]; !ok {
			return "", fmt.Errorf("unsupported reference to %s remains", ref)
		}
	}
	if strings.Contains(result, "sr_compact_run_data") {
		return "", fmt.Errorf("unsupported reference to compact record pool remains")
	}
	return result, nil
}

func (l irLayout) header(text, asset string) (string, error) {
	contents := poolDecl.ReplaceAllString(aliasDef.ReplaceAllString(recordDecl.ReplaceAllString(text, ""), ""), "")
	if strings.Contains(contents, "#define SNESRECOMP_COMPACT_PACKED_TICKETS ") {
		if strings.Count(contents, recordBase) != 1 {
			return "", fmt.Errorf("missing compact record base")
		}
		replacement := ""
		if l.preservePool {
			replacement = "#define SR_COMPACT_RECORD_POOL SNESDS_PACKED_IR_DATA\n"
		}
		contents = strings.Replace(contents, recordBase, replacement, 1)
	}
	if strings.Count(contents, runDecl) != 1 || recordRef.MatchString(contents) {
		return "", fmt.Errorf("unexpected compact runtime declarations")
	}
	enter := "cpu_trace_block"
	if strings.Contains(text, "#define sr_compact_run_enter_block(") {
		enter = "sr_compact_run_enter_block"
	}
	var w strings.Builder
	if l.resident || l.hybrid {
		mode, description := "RESIDENT", "Resident instruction image requires the stock resident IR layout"
		if l.hybrid {
			mode = "HYBRID"
			description = "Direct hot instruction records require the hybrid IR layout"
		}
		fmt.Fprintf(&w, `#include "snesds_shared.h"
#if !SNESDS_STOCK_RAM || !SNESDS_STOCK_PACKED_IR || !SNESDS_STOCK_%s_IR
#error %s
#endif
#define SNESDS_PACKED_IR_DATA ((const uint8 *)SNESDS_STOCK_IR_CACHE_ADDR)
#define SNESDS_PACKED_IR_IS_%s 1
`, mode, description, mode)
	}
	for _, name := range sortedKeys(l.oversized) {
		fmt.Fprintf(&w, "extern const uint8 %s[%d];\n", name, len(l.oversized[name]))
	}
	fmt.Fprintf(&w, `%s
void sr_compact_run_cached(CpuState *cpu, uint32 descriptor);
#define sr_compact_run_cached_block(cpu, descriptor, pc) do { \
    %s((cpu), (pc)); \
    sr_compact_run_cached((cpu), (descriptor)); \
} while (0)
`, runDecl, enter)
	// Match the generated direct head. The runtime handles disabled hints
	// by forwarding the low 24 bits to the ordinary checkpoint.
	if strings.Contains(text, "#define sr_compact_run_block_clocked(") {
		w.WriteString(`#define sr_compact_run_cached_block_clocked(cpu, descriptor, token) do { \
    cpu_trace_block_clocked((cpu), (token)); \
    WatchdogCheck(); \
    sr_compact_run_cached((cpu), (descriptor)); \
} while (0)
`)
	}
	fmt.Fprintf(&w, `#define SNESDS_PACKED_IR_FILE "nitro:/%s"
#define SNESDS_PACKED_IR_BYTES %du
#define SNESDS_PACKED_IR_HOT_BYTES %du`, asset, len(l.data), l.hotBytes)
	return strings.Replace(contents, runDecl, w.String(), 1), nil
}

func packIR(args []string) error {
	f := flag.NewFlagSet("pack-ir", flag.ContinueOnError)
	hotFile := f.String("hot-records", "", "one compact record hash per line")
	manifest := f.String("manifest", "", "write TSV offsets, lengths and symbols")
	resident := f.Bool("resident-image", false, "keep immutable records resident")
	hybrid := f.Bool("direct-hot", false, "use direct addresses for the hot prefix")
	if err := parse(f, args, 2); err != nil {
		return err
	}
	source, assets := f.Arg(0), f.Arg(1)
	hot := set{}
	if *hotFile != "" {
		list, err := read(*hotFile)
		if err != nil {
			return err
		}
		for line := range strings.SplitSeq(list, "\n") {
			key := strings.TrimSpace(line)
			if key == "" {
				continue
			}
			if len(key) != 24 || !recordRef.MatchString(recordPrefix+key) {
				return fmt.Errorf("%s: invalid compact record hash %q", *hotFile, key)
			}
			hot[recordPrefix+key] = true
		}
	}
	support, header := filepath.Join(source, "compact_v2.c"), filepath.Join(source, "compact_v2.h")
	text, err := read(support)
	if err != nil {
		return err
	}
	hdr, err := read(header)
	if err != nil {
		return err
	}
	all, pool, err := records(text, hdr)
	if err != nil {
		return err
	}
	l, err := layoutRecords(all, pool, hot, *resident, *hybrid)
	if err != nil {
		return err
	}
	sum := sha256.Sum256(l.data)
	asset := fmt.Sprintf("ir-%x.bin", sum[:6])
	newHeader, err := l.header(hdr, asset)
	if err != nil {
		return fmt.Errorf("%s: %w", header, err)
	}
	total := 0
	var large strings.Builder
	for _, name := range sortedKeys(l.oversized) {
		data := l.oversized[name]
		total += len(data)
		fmt.Fprintf(&large, "\nconst uint8 %s[%d] = {", name, len(data))
		for i, v := range []byte(data) {
			if i > 0 {
				large.WriteString(", ")
			}
			fmt.Fprintf(&large, "0x%02x", v)
		}
		large.WriteString("};\n")
	}
	paths, err := readDirFiles(source, "*.c")
	if err != nil {
		return err
	}
	edits := map[string]string{}
	for _, path := range paths {
		content, err := read(path)
		if err != nil {
			return err
		}
		before := content
		if path == support {
			content = poolDef.ReplaceAllString(recordDef.ReplaceAllString(content, ""), "") + large.String()
		}
		rewritten, err := l.rewrite(content)
		if err != nil {
			return fmt.Errorf("%s: %w", path, err)
		}
		if rewritten != before {
			edits[path] = rewritten
		}
	}
	if err = os.MkdirAll(assets, 0755); err != nil {
		return err
	}
	if err = os.WriteFile(filepath.Join(assets, asset), l.data, 0644); err != nil {
		return err
	}
	if *manifest != "" {
		var tsv strings.Builder
		for _, r := range l.ordered {
			word := l.words[r.name]
			fmt.Fprintf(&tsv, "%d\t%d\t%s\n", word&offsetMask, word>>20, r.name)
		}
		if err = write(*manifest, tsv.String()); err != nil {
			return err
		}
	}
	for _, path := range sortedKeys(edits) {
		if err = write(path, edits[path]); err != nil {
			return err
		}
	}
	if err = write(header, newHeader); err != nil {
		return err
	}
	kind := "paged"
	if *resident {
		kind = "resident"
	}
	fmt.Printf("%d %s records, %d preloaded, %d preloaded bytes, %d NitroFS bytes, %d oversized records kept resident (%d bytes)\n", len(l.ordered), kind, l.hotCount, l.hotBytes, len(l.data), len(l.oversized), total)
	return nil
}
