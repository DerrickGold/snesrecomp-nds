// Command snesds builds and inspects Nintendo DS ports.
package main

import (
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"slices"
	"strconv"
	"strings"
)

type command struct {
	name, usage string
	run         func([]string) error
}

var commands = []command{
	{"code-pages", "plan|split|link|index [flags]", codePages},
	{"fit", "--report FILE --lib ARCHIVE --map FILE --output PLAN [--partition PLAN] [--heap BYTES] [--packed-plan FILE [--packed-check N [--packed-reference PLAN] [--packed-retry FILE]]] [--train MAP[,ELF]=DIR[,DIR...]]... | --final-map FILE [--elf ELF [--rom ROM] [--report FILE] [--require-boot-heap [--accept-final]]] [--itcm-plan FILE]", fit},
	{"boot-heap", "--elf ELF [--nitrofs DIR] [--rom ROM] [--report FILE] [--json] [--walk FILE] [--sizing | --deliver]", bootHeapCommand},
	{"itcm-train", "--map MAP --fit-report FILE --output DIR (--itcm-lib LIB [--itcm-lists LISTS] | --itcm-marks LISTS --report FILE)", itcmTrain},
	{"code-layout", "install|measure [flags]", codeLayout},
	{"hold-layout", "--reference MAP --map MAP --output ORDER [--code-way BYTES] [--data-way BYTES]", holdLayout},
	{"arm-elf", "ELF [--no-relocs]", elfReport},
	{"pack-ir", "SOURCE ASSETS [--hot-records FILE] [--manifest FILE] [--resident-image | --direct-hot]", packIR},
	{"pack-pages", "PAGES OUTPUT", packPages},
	{"itcm-objects", "LIST[,LIST...] LIB OUTDIR", itcmObjects},
	{"check-separation", "ROOT PLATFORM_OBJS GAME_OBJS RUNTIME_OBJS NAME_REGEX", checkSeparation},
	{"fix-arm7", "CARTRIDGE", fixARM7},
	{"fixtures", "", fixtures},
	{"compare", "[--summary | --arm7 | --video | --scan] REFERENCE [DEVICE]", compare},
	{"apu-receipts", "FILE", apuReceipts},
	{"m7-report", "[--rows] [--images NEW_DIR] FILE", m7Report},
	{"coverage-report", "[--core-lib ARCHIVE]... ELF MAP GEN_DIR NAME=FILE.cov...", coverageReport},
	{"profile-report", "ELF DUMP [N]", profileReport},
	{"superfx-report", "[--limit N] FILE", superfxReport},
	{"repeat-report", "--report FILE --program FILE --elf FILE --profile DIR --board ADDRESS [--observations FILE]", repeatReport},
	{"guard-report", "--report FILE --nm FILE [--watch FILE] [--profile DIR] [--manifest FILE] [--baseline FILE] [--out FILE]", guardReport},
	{"assumption-counts", "ELF", assumptionCounts},
	{"rom-census-report", "DIR [NAME...]", romCensus},
	{"runtime-units", "--map MAP --elf ELF --sources LIST[,LIST...] [--cold LIST]", runtimeUnits},
}

func usage(w io.Writer) {
	fmt.Fprintln(w, "Usage: snesds COMMAND [arguments]")
	for _, c := range commands {
		fmt.Fprintf(w, "  %-19s %s\n", c.name, c.usage)
	}
}

func run(args []string) error {
	if len(args) == 0 {
		usage(os.Stderr)
		return errors.New("missing command")
	}
	if args[0] == "help" || args[0] == "--help" || args[0] == "-h" {
		usage(os.Stdout)
		return nil
	}
	for _, c := range commands {
		if c.name == args[0] {
			if len(args) == 2 && (args[1] == "-h" || args[1] == "--help") {
				fmt.Printf("Usage: snesds %s %s\n", c.name, c.usage)
				return nil
			}
			return c.run(args[1:])
		}
	}
	return fmt.Errorf("unknown command %q (try snesds --help)", args[0])
}

func main() {
	if dir := os.Getenv("SNESDS_TOOL_CWD"); dir != "" {
		if err := os.Chdir(dir); err != nil {
			fmt.Fprintln(os.Stderr, err)
			os.Exit(1)
		}
	}
	if err := run(os.Args[1:]); err != nil && !errors.Is(err, flag.ErrHelp) {
		fmt.Fprintln(os.Stderr, "snesds:", err)
		os.Exit(1)
	}
}

func read(path string) (string, error) { b, err := os.ReadFile(path); return string(b), err }
func write(path, s string) error       { return os.WriteFile(path, []byte(s), 0644) }
func loadJSON(path string, v any) error {
	b, err := os.ReadFile(path)
	if err != nil {
		return err
	}
	if err = json.Unmarshal(b, v); err != nil {
		return fmt.Errorf("%s: %w", path, err)
	}
	return nil
}

func emitJSON(path string, v any) error {
	w := os.Stdout
	if path != "" {
		f, err := os.Create(path)
		if err != nil {
			return err
		}
		w = f
	}
	enc := json.NewEncoder(w)
	enc.SetIndent("", "  ")
	enc.SetEscapeHTML(false)
	err := enc.Encode(v)
	if path != "" {
		err = errors.Join(err, w.Close())
	}
	return err
}

func output(name string, args ...string) (string, error) {
	c := exec.Command(name, args...)
	c.Stderr = os.Stderr
	b, err := c.Output()
	if err != nil {
		return "", fmt.Errorf("%s: %w", name, err)
	}
	return string(b), nil
}

func invoke(name string, args ...string) error {
	c := exec.Command(name, args...)
	c.Stderr = os.Stderr
	c.Stdout = os.Stdout
	if err := c.Run(); err != nil {
		return fmt.Errorf("%s: %w", name, err)
	}
	return nil
}

func readDirFiles(dir, pattern string) ([]string, error) {
	entries, err := os.ReadDir(dir)
	if err != nil {
		return nil, err
	}
	var paths []string
	for _, e := range entries {
		if yes, _ := filepath.Match(pattern, e.Name()); yes && !e.IsDir() {
			paths = append(paths, filepath.Join(dir, e.Name()))
		}
	}
	return paths, nil
}

func number(s string) (int, error) {
	n, err := strconv.ParseUint(s, 0, 32)
	return int(n), err
}

func hexNum(s string) (int, error) { n, err := strconv.ParseUint(s, 16, 32); return int(n), err }

type set map[string]bool

func words(path string) (set, error) {
	seen := set{}
	if path == "" {
		return seen, nil
	}
	s, err := read(path)
	if err != nil {
		return nil, err
	}
	for _, name := range strings.Fields(s) {
		seen[name] = true
	}
	return seen, nil
}

// The original command lines allow flags on either side of positional arguments.
func parse(f *flag.FlagSet, args []string, n int) error {
	var options, pos []string
	for len(args) > 0 {
		a := args[0]
		args = args[1:]
		if a == "--" {
			pos = append(pos, args...)
			break
		}
		if !strings.HasPrefix(a, "-") || a == "-" {
			pos = append(pos, a)
			continue
		}
		options = append(options, a)
		name, _, inline := strings.Cut(strings.TrimLeft(a, "-"), "=")
		if opt := f.Lookup(name); opt != nil && !inline {
			if b, ok := opt.Value.(interface{ IsBoolFlag() bool }); !ok || !b.IsBoolFlag() {
				if len(args) == 0 {
					return fmt.Errorf("missing value for %s", a)
				}
				options = append(options, args[0])
				args = args[1:]
			}
		}
	}
	if err := f.Parse(append(append(options, "--"), pos...)); err != nil {
		return err
	}
	if n >= 0 && f.NArg() != n {
		return fmt.Errorf("%s expects %d positional arguments, got %d", f.Name(), n, f.NArg())
	}
	return nil
}

func required(f *flag.FlagSet, names ...string) error {
	for _, name := range names {
		if v := f.Lookup(name); v == nil || v.Value.String() == "" {
			return fmt.Errorf("%s requires --%s", f.Name(), name)
		}
	}
	return nil
}

func repeated(f *flag.FlagSet, name, help string) *[]string {
	var list []string
	f.Func(name, help, func(s string) error { list = append(list, s); return nil })
	return &list
}

func ints(f *flag.FlagSet, name, help string) *[]int {
	var list []int
	f.Func(name, help, func(s string) error {
		v, err := number(s)
		if err != nil {
			return err
		}
		list = append(list, v)
		return nil
	})
	return &list
}

func sortedKeys[V any](m map[string]V) []string {
	out := make([]string, 0, len(m))
	for k := range m {
		out = append(out, k)
	}
	slices.Sort(out)
	return out
}
