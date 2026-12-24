package main

import (
	"fmt"
	"io/fs"
	"path/filepath"
	"slices"
	"strings"
)

// listMarkers may precede a name in an ITCM list, in any order.
//
//	?  only some configurations have the function
//	!  required: it must be in ITCM, fit never moves it out
//	~  there for speed only: with a profile, fit may move it out
//	+  the source attribute also takes SNESDS_WARM_name: a header can move it in
//
// Without ! or ~ an entry stays, unless it is a helper that generated code
// calls itself. Those could always give way.
const listMarkers = "?!~+"

type listEntry struct {
	Key, Name, Member                string // Key is name[@member]
	Optional, Required, Speed, Warms bool

	marks string
}

func parseEntry(line string) (listEntry, bool) {
	line, _, _ = strings.Cut(line, "#")
	line = strings.TrimSpace(line)
	key := strings.TrimLeft(line, listMarkers)
	marks := line[:len(line)-len(key)]
	name, member, _ := strings.Cut(key, "@")
	has := func(m string) bool { return strings.Contains(marks, m) }
	return listEntry{key, name, member, has("?"), has("!"), has("~"), has("+"), marks}, key != ""
}

func readEntries(paths []string) ([]listEntry, error) {
	var out []listEntry
	for _, path := range paths {
		text, err := read(path)
		if err != nil {
			return nil, err
		}
		for line := range strings.Lines(text) {
			if e, ok := parseEntry(line); ok {
				if e.Required && e.Speed {
					return nil, fmt.Errorf("%s: %s is marked both required and speed only", path, e.Key)
				}
				out = append(out, e)
			}
		}
	}
	return out, nil
}

// splitList separates a comma-separated option, where empty means none.
func splitList(s string) []string {
	if s == "" {
		return nil
	}
	return strings.Split(s, ",")
}

// hidden entries are placed, but fit without a profile leaves them alone. It
// has always read ??name as the optional function ?name.
func (e listEntry) hidden() bool { return strings.Count(e.marks, "?") > 1 }

func (e listEntry) names(u *codeUnit) bool {
	return e.Name == u.function && (e.Member == "" || e.Member == u.member)
}

// presentRequired checks that what a list requires is in ITCM of this link.
// Otherwise the mark would protect nothing.
func presentRequired(m codeMap, entries []listEntry, attributes bool) error {
	for _, e := range entries {
		if !e.Required || e.Optional {
			continue
		}
		found := false
		for _, u := range m.units {
			found = found || u.fast > 0 && (e.names(u) || attributes && plainName(e.Name) == u.function)
		}
		if !found {
			return fmt.Errorf("%s is marked required, but the trial link does not have it in ITCM: add it to the seed lists, or mark it ?! if some configurations lack it", e.Key)
		}
	}
	return nil
}

type definition struct {
	member string
	size   int
}

// archiveFunctions lists the definitions of every function of an archive.
func archiveFunctions(lib string) (map[string][]definition, error) {
	defs := map[string][]definition{}
	nm, err := output("arm-none-eabi-nm", "-A", "-S", lib)
	if err != nil {
		return nil, err
	}
	for line := range strings.SplitSeq(nm, "\n") {
		p := strings.Fields(line)
		if len(p) != 4 || !slices.Contains([]string{"t", "T", "W"}, p[2]) {
			continue
		}
		parts := strings.Split(p[0], ":")
		if len(parts) < 3 {
			return nil, fmt.Errorf("unexpected archive symbol %q", line)
		}
		size, err := hexNum(p[1])
		if err != nil {
			return nil, err
		}
		defs[p[3]] = append(defs[p[3]], definition{parts[len(parts)-2], size})
	}
	return defs, nil
}

// placeable returns the function@member keys that itcm-objects can move: one
// definition in the archive, and one object of that name alongside it. The
// others that the archive defines have the value false.
func placeable(lib string) (set, error) {
	defs, err := archiveFunctions(lib)
	if err != nil {
		return nil, err
	}
	objects := map[string]int{}
	err = filepath.WalkDir(filepath.Dir(lib), func(path string, d fs.DirEntry, e error) error {
		if e == nil && !d.IsDir() {
			objects[d.Name()]++
		}
		return e
	})
	if err != nil {
		return nil, err
	}
	count := map[string]int{}
	for name, list := range defs {
		for _, d := range list {
			count[name+"@"+d.member]++
		}
	}
	out := set{}
	for key, n := range count {
		_, member, _ := strings.Cut(key, "@")
		out[key] = n == 1 && objects[member] == 1
	}
	return out, nil
}
