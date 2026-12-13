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
