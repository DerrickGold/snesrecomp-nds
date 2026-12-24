package main

import (
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"strings"
	"testing"
)

// The layer opens the cartridge's files before anything else, and stops if the
// cartridge has none.
func TestCartridgeFiles(t *testing.T) {
	ndstool := os.Getenv("BLOCKSDS")
	if ndstool == "" {
		ndstool = "/opt/wonderful/thirdparty/blocksds/core"
	}
	ndstool += "/tools/ndstool/ndstool"
	for name, tc := range map[string]struct {
		folder, file, link, target string // the link leads out of the tree
		has                        bool
	}{
		"nothing":                 {},
		"an empty folder":         {folder: "maps"},
		"a hidden file":           {file: ".DS_Store"},
		"a file in a hidden one":  {folder: ".git", file: ".git/config"},
		"an empty file":           {file: "port.txt", has: true},
		"a file two folders down": {folder: "maps/one", file: "maps/one/level.bin", has: true},
		"a link to a file":        {link: "level.bin", target: "level.bin", has: true},
		"a link to a folder":      {link: "levels", has: true},
	} {
		t.Run(name, func(t *testing.T) {
			t.Parallel()
			p := newHeapPort(t)
			p.link(1<<20, runtimeHeap(4096))
			p.add(identityOf(testROM(1<<20, 0, 0)).source())
			if err := os.MkdirAll(p.path("nitrofs/"+tc.folder), 0o755); err != nil {
				t.Fatal(err)
			}
			if tc.file != "" {
				p.write("nitrofs/"+tc.file, "")
			}
			if tc.link != "" {
				if err := os.Mkdir(p.path("levels"), 0o755); err != nil {
					t.Fatal(err)
				}
				p.write("levels/level.bin", "")
				if err := os.Symlink(p.path("levels/"+tc.target), p.path("nitrofs/"+tc.link)); err != nil {
					t.Fatal(err)
				}
			}
			pack := func(elf string, env ...string) (string, error) {
				return p.run(env, "sh", filepath.Join(p.root, "tools/pack_cartridge.sh"), "out.nds", elf, "arm7.elf", "nitrofs")
			}
			for _, env := range []string{"SNESDS_PACK_SIZING=0", "SNESDS_PACK_SIZING=1"} {
				if out, err := pack(portELF, env); (err == nil) != tc.has || !tc.has && !strings.Contains(out, "nitrofs has no file") {
					t.Errorf("%s: %v\n%s", env, err, out)
				}
			}
			// A program that does not run the layer may need none.
			p.write("game.s", strings.ReplaceAll(contents(t, p.path("game.s")), "SnesDs_Run", "Main"))
			p.assemble()
			if out, err := pack(portELF); err != nil {
				t.Errorf("a program of its own: %v\n%s", err, out)
			}
			// ndstool decides what gets into the table of files.
			if _, err := os.Stat(ndstool); err != nil {
				t.Skip("no ndstool")
			}
			if out, err := exec.Command(ndstool, "-c", p.path("real.nds"), "-9", p.path(portELF), "-7", p.path(portELF), "-d", p.path("nitrofs")).CombinedOutput(); err != nil {
				t.Fatalf("%v\n%s", err, out)
			}
			info, err := exec.Command(ndstool, "-i", p.path("real.nds")).CombinedOutput()
			size := regexp.MustCompile(`FAT size\s+0x([0-9A-Fa-f]+)`).FindSubmatch(info)
			if err != nil || size == nil || (string(size[1]) != "0") != tc.has {
				t.Errorf("ndstool: %v, %q\n%s", err, size, info)
			}
		})
	}
	// make_nds.sh fills its own folder.
	p := newHeapPort(t)
	p.link(1<<20, runtimeHeap(4096))
	p.add(identityOf(testROM(1<<20, 0, 0)).source())
	if out, err := p.run(nil, "sh", filepath.Join(p.root, "tools/make_nds.sh")); err != nil || !p.exists("build/game/snesds.nds") {
		t.Errorf("make_nds.sh without a file: %v\n%s", err, out)
	}
}
