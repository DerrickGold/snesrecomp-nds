package main

import (
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
)

// What the build scripts ask of this tool, with profiles and for training.
func TestBuildArm9Profiles(t *testing.T) {
	const tool = `#!/bin/sh
echo "$*" >> args
case "$1:$2" in
  itcm-objects:build/game/itcm.txt) echo placed.o ;;
  itcm-objects:*) echo seed.o ;;
  fit:*) echo '{}' ;;
  *) exit 5 ;;
esac
`
	const direct = `exec sh "$SNESDS_ROOT/tools/build_arm9.sh"`
	const wrapped = `
. "$SNESDS_ROOT/tools/fit_arm9.sh"
build_core() { [ "$#" = 0 ] || exit 9; echo core >> trace; }
snesds_fit_arm9 build_core
`
	const (
		pairs   = "SNESDS_FIT_PROFILES=a.map,a.elf=pa,pb b.map=pc"
		planned = "mark\ntrial\nfinal\n"
		seed    = "itcm-objects seed.txt,ROOT/itcm_promoted.txt core.a "
		list    = "--itcm-lists seed.txt,ROOT/itcm_promoted.txt "
		train   = "--itcm-lib core.a --itcm-marks ROOT/itcm_speed.txt --train a.map,a.elf=pa,pb --train b.map=pc"
		check   = "fit --final-map build/game/game.map --elf build/game/game.elf --require-boot-heap"
		report  = " --report program.json"
	)
	for _, tc := range []struct {
		name, script, report string
		env                  []string
		trace                string
		ok                   bool
		has, not             []string
	}{
		{"profiles", direct, "program.json", []string{pairs}, planned, true, []string{seed, list, train, check + report + " --itcm-plan build/game/fit.json\n"}, nil},
		{"list has the promoted group", direct, "program.json", []string{pairs, "SNESDS_ITCM_LIST=x/itcm_promoted.txt,seed.txt"}, planned, true,
			[]string{"itcm-objects x/itcm_promoted.txt,seed.txt core.a ", train}, []string{"ROOT/itcm_promoted.txt"}},
		{"no profiles", direct, "program.json", nil, planned, true, []string{"itcm-objects seed.txt core.a ", "--itcm-lists seed.txt ", check + report + "\n"},
			[]string{"itcm_promoted", "--train", "--itcm-lib", "--itcm-marks", "--itcm-plan"}},
		{"profiles without report", direct, "", []string{pairs}, "", false, nil, nil},
		{"profile in the output", direct, "program.json", []string{"SNESDS_FIT_PROFILES=a.map=pa,build/game/p"}, "", false, nil, nil},
		{"map in the output", direct, "program.json", []string{"SNESDS_FIT_PROFILES=build/game/train.txt=pa"}, "", false, nil, nil},
		{"another spelling", direct, "program.json", []string{"SNESDS_FIT_PROFILES=./build//game/train.txt=pa"}, "", false, nil, nil},
		{"through a parent", direct, "program.json", []string{"SNESDS_FIT_PROFILES=a.map=pa,pa/../build/./game/p"}, "", false, nil, nil},
		{"through a link", direct, "program.json", []string{"SNESDS_FIT_PROFILES=a.map=link/p"}, "", false, nil, nil},
		{"the output itself", direct, "program.json", []string{"SNESDS_FIT_PROFILES=a.map=build/game"}, "", false, nil, nil},
		{"output of another build", direct, "program.json", []string{"SNESDS_FIT_PROFILES=other/build/game/x.map=pa"}, planned, true, []string{"--train other/build/game/x.map=pa"}, nil},
		{"missing profile", direct, "program.json", []string{"SNESDS_FIT_PROFILES=a.map=pa,nowhere"}, "", false, nil, nil},
		{"training", direct, "program.json", []string{pairs, "SNESDS_ITCM_TRAIN=train.txt"}, "legacy\n", true,
			[]string{"itcm-objects train.txt core.a ", check + "\n"}, []string{"fit --report", "--itcm-plan", "itcm_promoted"}},
		{"training callback", wrapped, "program.json", []string{"SNESDS_ITCM_TRAIN=train.txt"}, "core\nlegacy\n", true, []string{"itcm-objects train.txt core.a "}, []string{"fit --report"}},
		{"training list missing", direct, "", []string{"SNESDS_ITCM_TRAIN=missing.txt"}, "", false, nil, nil},
		{"training list in the output", direct, "", []string{"SNESDS_ITCM_TRAIN=build/game/train.txt"}, "", false, nil, nil},
		{"training list in another spelling", direct, "", []string{"SNESDS_ITCM_TRAIN=./build/../build//game/train.txt"}, "", false, nil, nil},
		{"training without ITCM", direct, "", []string{"SNESDS_ITCM_TRAIN=train.txt", "SNESDS_NO_ITCM=1"}, "", false, nil, nil},
	} {
		t.Run(tc.name, func(t *testing.T) {
			cmd := arm9TestCommand(t, tc.report, "-c", tc.script)
			cmd.Env = append(append(cmd.Env, tc.env...), "FAIL_TRIAL=0")
			put(t, cmd.Dir, "train.txt", "")
			put(t, cmd.Dir, "args", "")
			// The driver removes this folder. It must refuse first.
			put(t, cmd.Dir, "build/game/train.txt", "")
			for _, name := range []string{"a.map", "a.elf", "b.map", "pa/x", "pb/x", "pc/x", "build/game/p/x", "other/build/game/x.map"} {
				put(t, cmd.Dir, name, "")
			}
			if err := os.Symlink("build/game", filepath.Join(cmd.Dir, "link")); err != nil {
				t.Fatal(err)
			}
			if err := os.WriteFile(filepath.Join(cmd.Dir, "tool"), []byte(tool), 0o755); err != nil {
				t.Fatal(err)
			}
			checkArm9Trace(t, cmd, tc.trace, tc.ok)
			root, err := filepath.Abs("../..")
			if err != nil {
				t.Fatal(err)
			}
			args := strings.ReplaceAll(contents(t, filepath.Join(cmd.Dir, "args")), root, "ROOT")
			for _, s := range tc.has {
				if !strings.Contains(args, s) {
					t.Errorf("no %q in\n%s", s, args)
				}
			}
			for _, s := range tc.not {
				if strings.Contains(args, s) {
					t.Errorf("%q in\n%s", s, args)
				}
			}
			if _, err := os.Stat(filepath.Join(cmd.Dir, "build/game/train.txt")); tc.ok != os.IsNotExist(err) {
				t.Errorf("output folder: %v", err)
			}
		})
	}
}

// The driver removes build/game before it reads its inputs. However a path
// gets there, it has to refuse while the file still exists.
func TestBuildArm9InputsOutsideOutput(t *testing.T) {
	inputs := []struct {
		name  string
		value func(path string) string // of the setting
	}{
		{"SNESDS_ITCM_TRAIN", func(p string) string { return p }},
		{"SNESDS_ITCM_LIST", func(p string) string { return "seed.txt," + p }},
		{"SNESDS_ITCM_LIST", func(p string) string { return p + ",seed.txt" }},
		{"SNESDS_FIT_REPORT", func(p string) string { return p }},
		{"SNESDS_LAYOUT_REFERENCE", func(p string) string { return p }},
		{"SNESDS_ROM_FILE", func(p string) string { return p }},
		{"SNESDS_CORE_LIB", func(p string) string { return p }},
		{"SNESDS_FIT_PROFILES", func(p string) string { return p + ",a.elf=pa" }},
		{"SNESDS_FIT_PROFILES", func(p string) string { return "a.map," + p + "=pa" }},
		{"SNESDS_FIT_PROFILES", func(p string) string { return "a.map,a.elf=pa a.map=" + p }},
	}
	paths := []struct {
		name, path string
		ok         bool
	}{
		{"relative path", "build/game/d/f", false},
		{"parent", "pa/../build/./game//d/f", false},
		{"linked folder", "folder/f", false},
		{"parent of a linked folder", "folder/../d/f", false},
		{"parent below the output", "deep/../g/f", false},
		{"linked file", "file", false},
		{"absolute link", "absolute", false},
		{"chain of links", "pa/chain", false},
		{"link in the output", "build/game/away", false},
		{"link through the output", "through", false},
		{"folder that leaves the output", "build/game/out/x", false},
		{"outside", "pa/x", true},
		{"outside through a parent", "build/../pa/x", true},
		{"link to the outside", "plain", true},
		{"another build", "other/build/game/f", true},
		{"similar name", "build/game2/f", true},
	}
	lay := func(t *testing.T, cmd *exec.Cmd) {
		for _, name := range []string{"seed.txt", "core.a", "a.map", "a.elf", "pa/x", "build/game/d/f", "build/game/e/g/f", "other/build/game/f", "build/game2/f"} {
			put(t, cmd.Dir, name, "")
		}
		for from, to := range map[string]string{"folder": "build/game/d", "deep": "build/game/e/g", "file": "build/game/d/f", "absolute": filepath.Join(cmd.Dir, "build/game/d/f"),
			"pa/chain": "../file", "build/game/away": "../../pa/x", "through": "build/game/away", "build/game/out": "../../pa", "plain": "pa/x", "circle": "circle"} {
			if err := os.Symlink(to, filepath.Join(cmd.Dir, from)); err != nil {
				t.Fatal(err)
			}
		}
		// The first compiler run ends an accepted build.
		if err := os.WriteFile(filepath.Join(cmd.Dir, "arm-none-eabi-gcc"), []byte("#!/bin/sh\nexit 1\n"), 0o755); err != nil {
			t.Fatal(err)
		}
	}
	// Whether the driver got past its checks shows in the output folder.
	run := func(t *testing.T, name, value string, ok bool, args []string, prepare func(dir string)) {
		t.Helper()
		script, err := filepath.Abs("../../tools/build_arm9.sh")
		if err != nil {
			t.Fatal(err)
		}
		cmd := arm9TestCommand(t, "program.json", append([]string{script}, args...)...)
		cmd.Env = append(cmd.Env, name+"="+value)
		lay(t, cmd)
		if prepare != nil {
			prepare(cmd.Dir)
		}
		out, err := cmd.CombinedOutput()
		_, stat := os.Lstat(filepath.Join(cmd.Dir, "build/game/d/f"))
		if ok {
			if !os.IsNotExist(stat) || strings.Contains(string(out), "must be outside") {
				t.Errorf("refused %s=%s: %v %s", name, value, err, out)
			}
		} else if err == nil || stat != nil || !strings.Contains(string(out), name+" must be outside build/game") {
			t.Errorf("accepted %s=%s: %v, file %v: %s", name, value, err, stat, out)
		}
	}
	for _, p := range paths {
		t.Run(p.name, func(t *testing.T) {
			t.Parallel()
			for _, in := range inputs {
				if in.name == "SNESDS_FIT_REPORT" && p.name == "another build" {
					continue // refused by its name, as before
				}
				run(t, in.name, in.value(p.path), p.ok, nil, nil)
			}
		})
	}
	t.Run("folders", func(t *testing.T) {
		for _, name := range []string{"SNESDS_PORT_DIR", "SNESDS_RUNTIME", "SNESDS_FIT_PROFILES"} {
			value := "folder"
			if name == "SNESDS_FIT_PROFILES" {
				value = "a.map=folder"
			}
			run(t, name, value, false, nil, nil)
		}
		run(t, "SNESDS_ROOT", "build/game/root", false, nil, func(dir string) {
			root, err := filepath.Abs("../..")
			if err != nil {
				t.Fatal(err)
			}
			if err := os.Symlink(root, filepath.Join(dir, "build/game/root")); err != nil {
				t.Fatal(err)
			}
		})
	})
	t.Run("tables of a profile", func(t *testing.T) {
		for _, table := range []string{"profile.csv", "sites.csv", "edges.csv", "data.csv", "elf.sha256"} {
			run(t, "SNESDS_FIT_PROFILES", "a.map=pa", false, nil, func(dir string) {
				if err := os.Symlink("../build/game/d/f", filepath.Join(dir, "pa", table)); err != nil {
					t.Fatal(err)
				}
			})
		}
	})
	t.Run("packed reference", func(t *testing.T) {
		link := func(dir string) {
			if err := os.Symlink("build/game/d/f", filepath.Join(dir, "program.json.fit.json")); err != nil {
				t.Fatal(err)
			}
		}
		run(t, "SNESDS_FIT_REPORT", "program.json", false, []string{"--fit-packed-check=64"}, link)
		run(t, "SNESDS_FIT_REPORT", "program.json", true, nil, link) // not read
	})
	t.Run("circle of links", func(t *testing.T) { run(t, "SNESDS_LAYOUT_REFERENCE", "circle", true, nil, nil) })
	t.Run("another case", func(t *testing.T) {
		dir := t.TempDir()
		put(t, dir, "x", "")
		if _, err := os.Stat(filepath.Join(dir, "X")); err != nil {
			t.Skip("file names differ by case here")
		}
		run(t, "SNESDS_LAYOUT_REFERENCE", "BUILD/Game/d/f", false, nil, nil)
	})
}
