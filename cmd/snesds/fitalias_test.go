package main

import (
	"os"
	"path/filepath"
	"strings"
	"testing"
)

// One route counts once, whatever its folder is called.
func TestRouteAliases(t *testing.T) {
	l := ranLink(t, map[string]int{"a": 10, "b": 10}, testFunction{"a", "a.o", 100, false}, testFunction{"b", "a.o", 60, false})
	image, dir := l.mapFile()+"=", l.profile("Runs/route", 0, 10)
	link := func(target, name string) string {
		t.Helper()
		if err := os.Symlink(target, l.path(name)); err != nil {
			t.Skip(err)
		}
		return l.path(name)
	}
	t.Chdir(l.dir)
	forms := map[string]string{
		"same path":      dir,
		"trailing slash": dir + "/",
		"dot":            dir + "/.",
		"dot dot":        l.path("Runs") + "/../Runs/route",
		"relative":       "Runs/route",
		"link":           link(dir, "link"),
		"relative link":  link("Runs/route", "relative"),
		"link to a link": link("link", "chain"),
		"linked parent":  filepath.Join(link("Runs", "parent"), "route"),
	}
	if _, err := os.Stat(l.path("runs/ROUTE")); err == nil {
		forms["letter case"] = l.path("runs/ROUTE")
	}
	for name, alias := range forms {
		for _, value := range []string{image + dir + "," + alias, image + alias + "," + dir} {
			if _, err := readTraining(value, false); err == nil || !strings.Contains(err.Error(), "is given twice") {
				t.Errorf("%s: %s: %v", name, value, err)
			}
		}
	}

	// Every file is read from DIR/.., not from the parent of what a link names.
	l.profile("Runs/other", 10, 20)
	l.profile("other", 20, 30)
	if _, err := readTraining(image+l.path("other")+","+l.path("link")+"/../other", false); err == nil || !strings.Contains(err.Error(), "is given twice") {
		t.Errorf("dot dot after a link: %v", err)
	}

	// A copy is another folder with the same tables.
	for _, name := range []string{"profile.csv", "sites.csv", "edges.csv"} {
		l.write("copy/"+name, contents(t, filepath.Join(dir, name)))
	}
	l.write("copy/elf.sha256", strings.Repeat("0", 64)+"\n")
	if _, err := readTraining(image+dir+","+l.path("copy"), false); err == nil || !strings.Contains(err.Error(), "same recording as") {
		t.Errorf("copy: %v", err)
	}
	// Each table can tell two routes apart, and the first and last of three are compared.
	other := l.profile("other", 10, 20)
	if got, err := readTraining(image+dir+","+other, false); err != nil || len(got.routes) != 2 {
		t.Errorf("two routes: %v", err)
	}
	for again, want := range map[string]string{"relative": "is given twice", l.path("copy"): "same recording as"} {
		if _, err := readTraining(image+dir+","+other+","+again, false); err == nil || !strings.Contains(err.Error(), want) {
			t.Errorf("%s after another route: %v", again, err)
		}
	}
	for _, name := range []string{"profile.csv", "sites.csv", "edges.csv"} {
		text := contents(t, filepath.Join(dir, name))
		l.write("copy/"+name, text+"\n")
		if err := distinctRoutes([]string{dir, l.path("copy")}); err != nil {
			t.Errorf("another %s: %v", name, err)
		}
		l.write("copy/"+name, text)
	}
	if err := distinctRoutes([]string{l.path("missing")}); !os.IsNotExist(err) {
		t.Errorf("missing folder: %v", err)
	}
	// Images do not share a mean, so each may name its folder as it likes.
	if _, err := readTraining(image+l.path("link"), false); err != nil {
		t.Errorf("a link alone: %v", err)
	}
}
