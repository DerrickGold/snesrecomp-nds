package main

import (
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
)

// Exercise the same environment a game reads before compiling its core.
// No cross-compiler or runtime checkout is required.
func TestBuildMemorySelection(t *testing.T) {
	sh, err := exec.LookPath("sh")
	if err != nil {
		t.Skip("platform build scripts require a POSIX shell")
	}
	root, err := filepath.Abs("../..")
	if err != nil {
		t.Fatal(err)
	}
	for _, tc := range []struct{ name, setting, want string }{
		{"unset", "", "1"},
		{"empty", "SNESDS_STOCK_RAM=", "1"},
		{"retail", "SNESDS_STOCK_RAM=1", "1"},
		{"expanded", "SNESDS_STOCK_RAM=0", "0"},
		{"invalid", "SNESDS_STOCK_RAM=32", ""},
	} {
		t.Run(tc.name, func(t *testing.T) {
			cmd := exec.Command(sh, "-ec", `
                . "$SNESDS_ROOT/tools/env.sh"
                printf '%s\n' "$SNESDS_STOCK_RAM" "$SNESDS_RUNTIME_DEFS"
            `)
			cmd.Dir = t.TempDir()
			cmd.Env = []string{"PATH=" + os.Getenv("PATH"), "SNESDS_ROOT=" + root}
			if tc.setting != "" {
				cmd.Env = append(cmd.Env, tc.setting)
			}
			out, err := cmd.CombinedOutput()
			if tc.want == "" {
				if err == nil || !strings.Contains(string(out), "SNESDS_STOCK_RAM must be") {
					t.Fatalf("invalid layout accepted or wrong diagnostic: %s, %v", out, err)
				}
				return
			}
			layout, defs, _ := strings.Cut(string(out), "\n")
			if err != nil || layout != tc.want || !strings.Contains(" "+defs+" ", " -DSNESDS_STOCK_RAM="+tc.want+" ") {
				t.Fatalf("layout %q, flags %q, error %v", layout, defs, err)
			}
		})
	}
}

// Exercise trial placement and the strict final link without a cross toolchain.
// The fake compiler records the selected object and rejects a permissive final link.
func TestBuildArm9Fit(t *testing.T) {
	sh, err := exec.LookPath("sh")
	if err != nil {
		t.Skip("platform build scripts require a POSIX shell")
	}
	root, err := filepath.Abs("../..")
	if err != nil {
		t.Fatal(err)
	}
	dir := t.TempDir()
	write := func(name, body string) {
		t.Helper()
		if err := os.WriteFile(filepath.Join(dir, name), []byte(body), 0o755); err != nil {
			t.Fatal(err)
		}
	}
	write("program.json", "{}")
	write("arm-none-eabi-gcc", `#!/bin/sh
case " $* " in
  *" -c "*) exit 0 ;;
  *" -Wl,--emit-relocs,--noinhibit-exec "*) echo trial >> trace ;;
  *--noinhibit-exec*|*--emit-relocs*) exit 3 ;;
  *" placed.o "*) echo final >> trace; exit "${FAIL_LINK:-0}" ;;
  *" seed.o "*) echo legacy >> trace ;;
  *) exit 4 ;;
esac
`)
	write("tool", `#!/bin/sh
case "$1:$2" in
  itcm-objects:seed.txt) echo seed.o ;;
  itcm-objects:build/game/itcm.txt) echo placed.o ;;
  fit:--report) echo fit >> trace; exit "${FAIL_FIT:-0}" ;;
  *) exit 5 ;;
esac
`)
	for _, tc := range []struct {
		name, report, extra, want string
		ok                        bool
	}{
		{"lists only", "", "", "legacy\n", true},
		{"planned", "program.json", "", "trial\nfit\nfinal\n", true},
		{"planner failure", "program.json", "FAIL_FIT=1", "trial\nfit\n", false},
		{"link failure", "program.json", "FAIL_LINK=1", "trial\nfit\nfinal\n", false},
		{"ITCM disabled", "program.json", "SNESDS_NO_ITCM=1", "", false},
		{"missing report", "missing.json", "", "", false},
	} {
		t.Run(tc.name, func(t *testing.T) {
			write("trace", "")
			cmd := exec.Command(sh, filepath.Join(root, "tools/build_arm9.sh"))
			cmd.Dir = dir
			cmd.Env = []string{"PATH=" + dir + ":" + os.Getenv("PATH"), "SNESDS_ROOT=" + root,
				"SNESDS_TOOL=" + filepath.Join(dir, "tool"), "SNESDS_RUNTIME=runtime",
				"SNESDS_PORT_DIR=port", "SNESDS_CORE_LIB=core.a", "SNESDS_ITCM_LIST=seed.txt",
				"SNESDS_FIT_REPORT=" + tc.report}
			if tc.extra != "" {
				cmd.Env = append(cmd.Env, tc.extra)
			}
			out, err := cmd.CombinedOutput()
			trace, readErr := os.ReadFile(filepath.Join(dir, "trace"))
			if (err == nil) != tc.ok || readErr != nil || string(trace) != tc.want {
				t.Fatalf("steps %q, want %q, read %v, build %v: %s", trace, tc.want, readErr, err, out)
			}
		})
	}
}
