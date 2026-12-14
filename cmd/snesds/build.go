package main

import (
	"bytes"
	"fmt"
	"io/fs"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"slices"
	"strings"
	"unicode/utf8"
)

func itcmObjects(args []string) error {
	if len(args) != 3 {
		return fmt.Errorf("itcm-objects expects LIST[,LIST...] LIB OUTDIR")
	}
	lib, out := args[1], args[2]
	var want []string
	required := set{}
	for _, file := range strings.Split(args[0], ",") {
		s, err := read(file)
		if err != nil {
			return err
		}
		for line := range strings.SplitSeq(s, "\n") {
			line, _, _ = strings.Cut(line, "#")
			line = strings.TrimSpace(line)
			if line == "" {
				continue
			}
			key := strings.TrimLeft(line, "?")
			if _, ok := required[key]; !ok {
				want = append(want, key)
				required[key] = key == line
			}
		}
	}
	type definition struct {
		member string
		size   int
	}
	defs := map[string][]definition{}
	nm, err := output("arm-none-eabi-nm", "-A", "-S", lib)
	if err != nil {
		return err
	}
	for line := range strings.SplitSeq(nm, "\n") {
		p := strings.Fields(line)
		if len(p) != 4 || !slices.Contains([]string{"t", "T", "W"}, p[2]) {
			continue
		}
		parts := strings.Split(p[0], ":")
		if len(parts) < 3 {
			return fmt.Errorf("unexpected archive symbol %q", line)
		}
		size, err := hexNum(p[1])
		if err != nil {
			return err
		}
		defs[p[3]] = append(defs[p[3]], definition{parts[len(parts)-2], size})
	}
	members := map[string][]string{}
	placed, total := 0, 0
	for _, key := range want {
		fn, member, _ := strings.Cut(key, "@")
		var found []definition
		for _, d := range defs[fn] {
			if member == "" || member == d.member {
				found = append(found, d)
			}
		}
		if len(found) == 0 && !required[key] {
			continue
		}
		if len(found) != 1 {
			return fmt.Errorf("itcm_objects: %s: %d definitions %v", key, len(found), found[:min(4, len(found))])
		}
		obj := found[0]
		members[obj.member] = append(members[obj.member], fn)
		placed++
		total += obj.size
	}
	paths := map[string]string{}
	err = filepath.WalkDir(filepath.Dir(lib), func(path string, d fs.DirEntry, e error) error {
		if e != nil {
			return e
		}
		if !d.IsDir() && members[d.Name()] != nil {
			if paths[d.Name()] != "" {
				return fmt.Errorf("%s is not unique under %s", d.Name(), filepath.Dir(lib))
			}
			paths[d.Name()] = path
		}
		return nil
	})
	if err != nil {
		return err
	}
	if err = os.MkdirAll(out, 0755); err != nil {
		return err
	}
	for _, member := range sortedKeys(members) {
		if paths[member] == "" {
			return fmt.Errorf("missing object %s alongside %s", member, lib)
		}
		var opts []string
		for _, fn := range members[member] {
			opts = append(opts, "--rename-section", ".text."+fn+"=.itcm."+fn)
		}
		dst := filepath.Join(out, member)
		if err = invoke("arm-none-eabi-objcopy", append(opts, paths[member], dst)...); err != nil {
			return err
		}
		fmt.Println(dst)
	}
	fmt.Fprintf(os.Stderr, "itcm_objects: %d functions, %d bytes\n", placed, total)
	return nil
}

func objectSymbols(paths []string) (set, set, error) {
	// Plain nm silently skips definitions in slim LTO objects. The GCC
	// wrapper loads the matching plugin for both plain and LTO inputs.
	nm := "arm-none-eabi-gcc-nm"
	if _, err := exec.LookPath(nm); err != nil {
		nm = "arm-none-eabi-nm"
	}
	undef, def := set{}, set{}
	for chunk := range slices.Chunk(paths, 200) {
		cmd := exec.Command(nm, append([]string{"-A"}, chunk...)...)
		var diagnostics bytes.Buffer
		cmd.Stderr = &diagnostics
		text, err := cmd.Output()
		// Empty generated banks are valid. Preserve all other diagnostics.
		for line := range strings.SplitSeq(diagnostics.String(), "\n") {
			if line != "" && !strings.HasSuffix(line, ": no symbols") {
				fmt.Fprintln(os.Stderr, line)
			}
		}
		if err != nil {
			return nil, nil, fmt.Errorf("%s: %w", nm, err)
		}
		for line := range strings.SplitSeq(string(text), "\n") {
			p := strings.Fields(line)
			n := len(p)
			if n < 2 {
				continue
			}
			k, name := p[n-2], p[n-1]
			if name == "__gnu_lto_slim" {
				return nil, nil, fmt.Errorf("cannot read LTO object %s with %s, check the GCC plugin", p[0], nm)
			}
			if k == "U" {
				undef[name] = true
			} else if n >= 3 && len(k) == 1 && k[0] >= 'A' && k[0] <= 'Z' {
				def[name] = true
			}
		}
	}
	return undef, def, nil
}

// Resolve the root once: ports symlink the entire platform into the working
// directory. Never follow nested directory links or scan Git metadata.
func sourceFiles(root string, visit func(string, string) error) error {
	path, err := filepath.EvalSymlinks(root)
	if err != nil {
		return err
	}
	skip := set{".git": true, "build": true, "docs-internal": true}
	return filepath.WalkDir(path, func(p string, d fs.DirEntry, err error) error {
		if err != nil {
			return err
		}
		if p != path && skip[d.Name()] {
			if d.IsDir() {
				return fs.SkipDir
			}
			return nil
		}
		if d.IsDir() || d.Type()&fs.ModeSymlink != 0 {
			return nil
		}
		switch filepath.Ext(p) {
		case ".md": // Documentation can link to game ports.
			return nil
		case ".nds", ".elf", ".o":
			return nil
		}
		rel, err := filepath.Rel(path, p)
		if err != nil {
			return err
		}
		return visit(p, filepath.Join(filepath.Base(root), rel))
	})
}

func checkSeparation(args []string) error {
	if len(args) != 5 {
		return fmt.Errorf("check-separation expects ROOT PLATFORM_OBJS GAME_OBJS RUNTIME_OBJS NAME_REGEX")
	}
	re, err := regexp.Compile(args[4])
	if err != nil {
		return err
	}
	bad := 0
	err = sourceFiles(args[0], func(path, label string) error {
		b, err := os.ReadFile(path)
		if err != nil {
			return err
		}
		if !utf8.Valid(b) {
			return nil
		}
		for i, line := range strings.Split(string(b), "\n") {
			if re.MatchString(line) {
				fmt.Printf("game name: %s:%d: %s\n", label, i+1, strings.TrimSpace(line))
				bad++
			}
		}
		return nil
	})
	if err != nil {
		return err
	}
	ds, err := readDirFiles(args[1], "*.o")
	if err != nil {
		return err
	}
	undef, defined, err := objectSymbols(ds)
	if err != nil {
		return err
	}
	runtimeDir, err := filepath.Abs(args[3])
	if err != nil {
		return err
	}
	if canonical, e := filepath.EvalSymlinks(runtimeDir); e == nil {
		runtimeDir = canonical
	}
	var game []string
	for _, dir := range filepath.SplitList(args[2]) {
		base, err := filepath.EvalSymlinks(dir)
		if err != nil {
			return err
		}
		err = filepath.WalkDir(base, func(path string, d fs.DirEntry, e error) error {
			if e != nil {
				return e
			}
			if d.IsDir() || filepath.Ext(path) != ".o" {
				return nil
			}
			resolved, e := filepath.EvalSymlinks(path)
			if e != nil {
				return e
			}
			abs, e := filepath.Abs(resolved)
			if e != nil {
				return e
			}
			if !strings.HasPrefix(abs, runtimeDir+string(filepath.Separator)) {
				game = append(game, path)
			}
			return nil
		})
		if err != nil {
			return err
		}
	}
	_, gameDefs, err := objectSymbols(game)
	if err != nil {
		return err
	}
	for _, sym := range sortedKeys(undef) {
		if !defined[sym] && gameDefs[sym] {
			fmt.Println("game symbol used by snes-ds:", sym)
			bad++
		}
	}
	if bad > 0 {
		return fmt.Errorf("snes-ds separation: %d problem(s) (%d undefined references checked against %d game objects)", bad, len(undef), len(game))
	}
	fmt.Printf("snes-ds separation: OK (%d undefined references checked against %d game objects)\n", len(undef), len(game))
	return nil
}
