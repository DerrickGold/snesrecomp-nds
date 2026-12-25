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

// Stop at the SPC compile so this policy test needs no SDK or linker.
func TestBuildArm7Options(t *testing.T) {
	root, err := filepath.Abs("../..")
	if err != nil {
		t.Fatal(err)
	}
	const opt = "-fno-guess-branch-probability"
	for _, tc := range []struct{ name, setting, want string }{
		{"default", "", opt}, {"empty", "SPC7_OPT=", ""}, {"custom", "SPC7_OPT=-Os", "-Os"},
	} {
		t.Run(tc.name, func(t *testing.T) {
			dir := t.TempDir()
			const gcc = `#!/bin/sh
case " $* " in
  *" -DSNESDS_APU_RECEIPTS=1 "*) ;;
  *) exit 5 ;;
esac
case " $* " in
  *" -DSNESDS_APU_RECEIPTS_FROM="*) exit 6 ;;
  *" -marm "*"spc7.c "*) echo " $* "; exit 7 ;;
  *" -fno-guess-branch-probability "*|*" -Os "*) exit 8 ;;
esac
exit 0
`
			if err := os.WriteFile(filepath.Join(dir, "arm-none-eabi-gcc"), []byte(gcc), 0755); err != nil {
				t.Fatal(err)
			}
			cmd := exec.Command("sh", filepath.Join(root, "tools/build_arm7.sh"))
			cmd.Dir = dir
			cmd.Env = []string{"PATH=" + dir + ":" + os.Getenv("PATH"), "SNESDS_RUNTIME=runtime", "WONDERFUL_TOOLCHAIN=" + dir,
				"SNESDS_CFLAGS=-DSNESDS_APU_RECEIPTS=1 -DSNESDS_APU_RECEIPTS_FROM=42"}
			if tc.setting != "" {
				cmd.Env = append(cmd.Env, tc.setting)
			}
			out, err := cmd.CombinedOutput()
			if err == nil || cmd.ProcessState.ExitCode() != 7 {
				t.Fatalf("unexpected compile: %v: %s", err, out)
			}
			for _, flag := range []string{opt, "-Os"} {
				if strings.Contains(string(out), " "+flag+" ") != (tc.want == flag) {
					t.Errorf("wanted %q for SPC, got %s", tc.want, out)
				}
			}
		})
	}
}

// Exercise trial placement and the strict final link without a cross toolchain.
// The fake compiler records the selected object and rejects a permissive final link.
func arm9TestCommand(t *testing.T, report string, args ...string) *exec.Cmd {
	t.Helper()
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
	write("trace", "")
	write("arm-none-eabi-gcc", `#!/bin/sh
case " $* " in *" -c "*) exit 0 ;; esac
# Every link says whether it is only for measuring.
case " $* " in *" -Wl,--defsym=`+provisionalLink+`=1 "*) echo mark >> trace ;; esac
case " $* " in
  *" -Wl,--emit-relocs,--noinhibit-exec "*) echo trial >> trace; exit "${FAIL_TRIAL:-0}" ;;
  *--noinhibit-exec*|*--emit-relocs*) exit 3 ;;
  *" -Wl,--warn-unresolved-symbols "*) echo unresolved >> trace ;;
  *" placed.o "*" -Wl,--section-ordering-file=build/game/hold.ld "*) echo held >> trace; exit "${FAIL_HELD:-0}" ;;
  *" placed.o "*) echo final >> trace; : > build/game/game.map; exit "${FAIL_LINK:-0}" ;;
  *" seed.o "*) echo legacy >> trace; : > build/game/game.elf ;;
  *) if [ "$SNESDS_NO_ITCM" = 1 ]; then echo plain >> trace; else exit 4; fi ;;
esac
`)
	write("arm-none-eabi-size", "#!/bin/sh\n")
	write("tool", `#!/bin/sh
case "$1:$2" in
  itcm-objects:seed.txt) echo seed.o ;;
  itcm-objects:"$SNESDS_ROOT/itcm_runtime.txt,$SNESDS_ROOT/itcm_compact.txt,$SNESDS_ROOT/itcm_promoted.txt")
    echo promoted >> trace
    echo seed.o ;;
  itcm-objects:build/game/itcm.txt) echo placed.o ;;
  hold-layout:--reference)
    [ "$#" -eq 7 ] && [ "$3:$4:$5:$6:$7" = "$SNESDS_LAYOUT_REFERENCE:--map:build/game/game.map:--output:build/game/hold.ld" ] || exit 5
    echo hold >> trace
    echo '[]'
    exit "${FAIL_HOLD:-0}" ;;
  fit:--final-map)
    [ "$3" = build/game/game.map ] && [ "$4:$5" = --elf:build/game/game.elf ] || exit 5
    shift 5
    if [ "$SNESDS_STOCK_RAM" = 1 ]; then
      [ "$1" = --require-boot-heap ] || exit 5
      shift
    fi
    reported=
    while [ "$#" -gt 0 ]; do
      case "$1:$2" in
        --rom:"$SNESDS_ROM_FILE") echo rom >> trace ;;
        --report:"$SNESDS_FIT_REPORT") reported=1 ;;
        *) exit 5 ;;
      esac
      shift 2
    done
    # The report of a build always goes along.
    if [ -f "$SNESDS_FIT_REPORT" ]; then [ "$reported" = 1 ] || exit 5; fi
    echo final-map >> trace
    echo '{"measured":true}'
    exit "${FAIL_MAP:-0}" ;;
  fit:--report)
    [ "$3" = "$SNESDS_FIT_REPORT" ] || exit 5
    shift
    while [ "$#" -gt 0 ]; do
      [ "$#" -ge 2 ] || exit 5
      case "$1" in
        --rom) [ "$2" = "$SNESDS_ROM_FILE" ] || exit 5; echo rom >> trace ;;
        --packed-plan) plan=$2 ;;
        --packed-check) check=$2 ;;
        --packed-retry) retry=$2 ;;
        --packed-reference) reference=$2 ;;
      esac
      shift 2
    done
    if [ -z "$plan" ]; then
      echo fit >> trace
      echo ordinary
      exit "${FAIL_FIT:-0}"
    fi
    [ "$plan" = build/game/packed-count ] || exit 5
    if [ -z "$check" ]; then
      [ -z "$reference" ] || exit 5
      echo plan >> trace
      echo initial
      result=$PLAN
      rc=${FAIL_PLAN:-0}
    else
      [ "$retry" = "$plan.retry" ] || exit 5
      [ "$reference" = "$SNESDS_FIT_REPORT.fit.json" ] && [ "$(cat "$reference")" = initial ] || exit 5
      echo "check $check" >> trace
      if [ "$check" = 64 ]; then
        echo checked
        result=${CHECK-$check}
        printf '%s' "$RETRY" > "$retry"
      else
        echo rechecked
        eval "result=\${RECHECK_$check-\${RECHECK-\$check}}"
        # A rejected retry may suggest a smaller count again.
        if [ -z "$result" ]; then eval "printf '%s' \"\${NEXT_$check-}\"" > "$retry"; fi
      fi
      rc=${FAIL_CHECK:-0}
    fi
    if [ "$result" != missing ]; then printf '%s' "$result" > "$plan"; fi
    exit "$rc" ;;
  *) exit 5 ;;
esac
`)
	cmd := exec.Command(sh, args...)
	cmd.Dir = dir
	cmd.Env = []string{"PATH=" + dir + ":" + os.Getenv("PATH"), "SNESDS_ROOT=" + root,
		"SNESDS_TOOL=" + filepath.Join(dir, "tool"), "SNESDS_RUNTIME=runtime", "SNESDS_PORT_DIR=port",
		"SNESDS_CORE_LIB=core.a", "SNESDS_ITCM_LIST=seed.txt", "SNESDS_FIT_REPORT=" + report}
	return cmd
}

func checkArm9Trace(t *testing.T, cmd *exec.Cmd, want string, ok bool) {
	t.Helper()
	out, err := cmd.CombinedOutput()
	trace, readErr := os.ReadFile(filepath.Join(cmd.Dir, "trace"))
	if (err == nil) != ok || readErr != nil || string(trace) != want {
		t.Fatalf("steps %q, want %q, read %v, build %v: %s", trace, want, readErr, err, out)
	}
	if _, err := os.Stat(filepath.Join(cmd.Dir, "build/game/.fit")); !os.IsNotExist(err) {
		t.Errorf("trial outputs remain: %v", err)
	}
}

func TestBuildArm9Fit(t *testing.T) {
	for _, tc := range []struct {
		name, report, extra, want string
		ok                        bool
		args                      []string
	}{
		{"lists only", "", "", "legacy\nfinal-map\n", true, nil},
		{"no ITCM", "", "SNESDS_NO_ITCM=1", "plain\nfinal-map\n", true, nil},
		{"with ROM", "", "SNESDS_ROM_FILE=game.sfc", "legacy\nrom\nfinal-map\n", true, nil},
		{"planned with ROM", "program.json", "SNESDS_ROM_FILE=game.sfc", "mark\ntrial\nrom\nfit\nfinal\nrom\nfinal-map\n", true, nil},
		{"legacy short heap", "", "FAIL_MAP=1", "legacy\nfinal-map\n", false, nil},
		{"planned", "program.json", "", "mark\ntrial\nfit\nfinal\nfinal-map\n", true, nil},
		{"held", "program.json", "SNESDS_LAYOUT_REFERENCE=x", "mark\ntrial\nfit\nfinal\nhold\nheld\nfinal-map\n", true, nil},
		{"expanded", "", "SNESDS_STOCK_RAM=0", "legacy\n", true, nil},
		{"provisional", "", "SNESDS_ARM9_PROVISIONAL=1", "mark\nlegacy\n", true, nil},
		{"provisional, planned and held", "program.json", "SNESDS_ARM9_PROVISIONAL=1 SNESDS_LAYOUT_REFERENCE=x", "mark\ntrial\nfit\nmark\nfinal\nhold\nmark\nheld\n", true, nil},
		{"invalid stage", "", "SNESDS_ARM9_PROVISIONAL=typo", "", false, nil},
		{"provisional split", "program.json", "SNESDS_ARM9_PROVISIONAL=1", "", false, []string{"--fit-packed-plan"}},
		{"allow unresolved", "program.json", "", "mark\ntrial\nfit\nunresolved\n", true, []string{"--allow-unresolved"}},
		{"planner failure", "program.json", "FAIL_FIT=1", "mark\ntrial\nfit\n", false, nil},
		{"link failure", "program.json", "FAIL_LINK=1", "mark\ntrial\nfit\nfinal\n", false, nil},
		{"ITCM disabled", "program.json", "SNESDS_NO_ITCM=1", "", false, nil},
		{"missing report", "missing.json", "", "", false, nil},
		{"plan without report", "", "", "", false, []string{"--fit-packed-plan"}},
		{"negative", "program.json", "", "", false, []string{"--fit-packed-check=-1"}},
		{"zero", "program.json", "", "", false, []string{"--fit-packed-check=0"}},
		{"overflow", "program.json", "", "", false, []string{"--fit-packed-check=254"}},
		{"mixed", "program.json", "", "", false, []string{"--fit-packed-check=1", "--allow-unresolved"}},
		{"shell", "program.json", "", "", false, []string{"--fit-packed-check=1; true"}},
	} {
		t.Run(tc.name, func(t *testing.T) {
			cmd := arm9TestCommand(t, tc.report, append([]string{"-c", `exec sh "$SNESDS_ROOT/tools/build_arm9.sh" "$@"`, "test"}, tc.args...)...)
			if tc.extra != "" {
				cmd.Env = append(cmd.Env, strings.Split(tc.extra, " ")...)
			}
			checkArm9Trace(t, cmd, tc.want, tc.ok)
		})
	}
}

// A checked link leaves no mark of a sizing pass, even if it fails.
// The linker marks the program itself, and only in a provisional link. A
// record of the final check does not outlive the program that it is for.
func TestBuildArm9ProvisionalMark(t *testing.T) {
	const script = `
export SNESDS_FIT_REPORT=
build() {
  mkdir -p build/game
  : > build/game/game.elf.final
  env "$@" sh "$SNESDS_ROOT/tools/build_arm9.sh" || true
  [ ! -f build/game/game.elf.final ] || echo record >> trace
}
build SNESDS_ARM9_PROVISIONAL=1
build
build SNESDS_NO_ITCM=1 FAIL_MAP=1
`
	checkArm9Trace(t, arm9TestCommand(t, "", "-c", script), "mark\nlegacy\nlegacy\nfinal-map\nplain\nfinal-map\n", true)
}

func TestBuildArm9FitPacked(t *testing.T) {
	const script = `
. "$SNESDS_ROOT/tools/fit_arm9.sh"
attempt=0
build_core() {
  attempt=$((attempt + 1))
  case "$#:$1:$2" in
    0::) echo core >> trace ;;
    2:--experimental-packed-fast-count=64:--experimental-packed-secondary-calls) echo split >> trace ;;
    2:--experimental-packed-fast-count=[1-9]*:--experimental-packed-secondary-calls) echo retry >> trace ;;
    *) exit 9 ;;
  esac
  if [ "$FAIL_CORE" = "$attempt" ]; then return 10; fi
  if [ -n "$SNESDS_FIT_REPORT" ]; then echo '{}' > "$SNESDS_FIT_REPORT"; fi
  count=999 # A callback must not corrupt the requested count.
}
mv() {
    if [ "$FAIL_MOVE" = "$attempt" ]; then return 11; fi
    command mv "$@"
}
if snesds_fit_arm9 build_core; then exit 0; else exit $?; fi
`
	const plan = "core\nmark\ntrial\nplan\n"
	const check = plan + "split\nmark\ntrial\ncheck 64\n"
	const retry = check + "retry\nmark\ntrial\ncheck 32\n"
	const step = retry + "retry\nmark\ntrial\ncheck 31\n"
	const unsplit = "core\nmark\ntrial\nfit\nfinal\nfinal-map\n"
	const fallback = check + unsplit
	const measured = "final\nfinal-map\n"
	for _, tc := range []struct {
		name, extra, want string
		ok                bool
	}{
		{"no report", "SNESDS_FIT_REPORT=", "core\nlegacy\nfinal-map\n", true},
		{"expanded split", "SNESDS_STOCK_RAM=0", check + measured, true},
		{"fallback short heap", "CHECK= FAIL_MAP=1", fallback, false},
		{"no action", "PLAN=", plan + measured, true},
		{"accepted", "", check + measured, true},
		{"rejected", "CHECK=", fallback, true},
		{"retry fits", "CHECK= RETRY=32", retry + measured, true},
		{"retry too big", "CHECK= RETRY=32 RECHECK=", retry + unsplit, true},
		{"step down fits", "CHECK= RETRY=32 RECHECK= NEXT_32=31 RECHECK_31=31", step + measured, true},
		{"step down twice", "CHECK= RETRY=32 RECHECK= NEXT_32=31 NEXT_31=30 RECHECK_30=30", step + "retry\nmark\ntrial\ncheck 30\n" + measured, true},
		{"steps exhausted", "CHECK= RETRY=32 RECHECK= NEXT_32=31", step + unsplit, true},
		{"step count unchanged", "CHECK= RETRY=32 RECHECK= NEXT_32=32", retry, false},
		{"step count increased", "CHECK= RETRY=32 RECHECK= NEXT_32=33", retry, false},
		{"failed step build", "CHECK= RETRY=32 RECHECK= NEXT_32=31 FAIL_CORE=4", retry + "retry\n", false},
		{"retry count unchanged", "CHECK= RETRY=64", check, false},
		{"retry count increased", "CHECK= RETRY=65", check, false},
		{"retry malformed", "CHECK= RETRY=3x", check, false},
		{"retry noncanonical", "CHECK= RETRY=032", check, false},
		{"retry multiline", "CHECK= RETRY=32\n3", check, false},
		{"failed retry build", "CHECK= RETRY=32 FAIL_CORE=3", check + "retry\n", false},
		{"retry recommendation changed", "CHECK= RETRY=32 RECHECK=31", retry, false},
		{"failed retry move", "CHECK= RETRY=32 RECHECK= FAIL_MOVE=3", retry, false},
		{"invalid plan", "PLAN=255", plan, false},
		{"multiple lines", "PLAN=2\n3", plan, false},
		{"missing decision", "PLAN=missing", plan, false},
		{"changed recommendation", "CHECK=63", check, false},
		{"missing check", "CHECK=missing", check, false},
		{"failed core", "FAIL_CORE=1", "core\n", false},
		{"failed regeneration", "FAIL_CORE=2", plan + "split\n", false},
		{"failed fallback", "CHECK= FAIL_CORE=3", check + "core\n", false},
		{"failed plan move", "FAIL_MOVE=1", plan, false},
		{"failed check move", "CHECK= FAIL_MOVE=2", check, false},
		{"failed final map", "FAIL_MAP=1", check + measured, false},
		{"failed trial", "FAIL_TRIAL=1", "core\nmark\ntrial\n", false},
		{"failed plan", "FAIL_PLAN=1", plan, false},
		{"failed check", "FAIL_CHECK=1", check, false},
		{"failed strict link", "FAIL_LINK=1", check + "final\n", false},
		{"held layout", "SNESDS_LAYOUT_REFERENCE=ref.map", check + "final\nhold\nheld\nfinal-map\n", true},
		{"failed hold plan", "SNESDS_LAYOUT_REFERENCE=ref.map FAIL_HOLD=1", check + "final\nhold\n", false},
		{"failed held link", "SNESDS_LAYOUT_REFERENCE=ref.map FAIL_HELD=1", check + "final\nhold\nheld\n", false},
	} {
		t.Run(tc.name, func(t *testing.T) {
			cmd := arm9TestCommand(t, "report file.json", "-c", script)
			cmd.Env = append(cmd.Env, "PLAN=64\n")
			if tc.extra != "" {
				cmd.Env = append(cmd.Env, strings.Split(tc.extra, " ")...)
			}
			for _, suffix := range []string{".fit.json", ".check.json", ".retry.json"} {
				if err := os.WriteFile(filepath.Join(cmd.Dir, "report file.json"+suffix), []byte("stale"), 0600); err != nil {
					t.Fatal(err)
				}
			}
			checkArm9Trace(t, cmd, tc.want, tc.ok)
			if tc.ok && strings.HasSuffix(tc.want, measured) {
				got, err := os.ReadFile(filepath.Join(cmd.Dir, "build/game/fit-final.json"))
				if err != nil || strings.TrimSpace(string(got)) != `{"measured":true}` {
					t.Fatalf("final map output %q, %v", got, err)
				}
			}
			if tc.name == "no report" {
				return
			}
			for suffix, want := range map[string]string{".fit.json": "initial\n", ".check.json": "checked\n", ".retry.json": "rechecked\n"} {
				path := filepath.Join(cmd.Dir, "report file.json"+suffix)
				b, err := os.ReadFile(path)
				var expected bool
				switch suffix {
				case ".fit.json":
					expected = strings.Contains(tc.want, "split\n")
				case ".check.json":
					expected = strings.HasPrefix(tc.want, check+"core\n") || strings.Contains(tc.extra, "RETRY=")
				case ".retry.json":
					// The last rejected retry, whether or not a later step fit.
					expected = strings.HasPrefix(tc.want, retry+"core\n") || strings.HasPrefix(tc.want, step) ||
						strings.HasPrefix(tc.want, retry) && strings.Contains(tc.extra, "NEXT_32=")
				}
				if expected && (err != nil || string(b) != want) || !expected && !os.IsNotExist(err) {
					t.Errorf("%s: %q, err %v, expected %t", path, b, err, expected)
				}
			}
		})
	}
}

func TestSPCBatchingModes(t *testing.T) {
	sh, err := exec.LookPath("sh")
	if err != nil {
		t.Skip("requires a POSIX shell")
	}
	root, err := filepath.Abs("../..")
	if err != nil {
		t.Fatal(err)
	}
	for _, tc := range []struct {
		mode                string
		polls, packets, ipl bool
	}{
		{"", false, false, false}, {"off", false, false, false}, {"polls", true, false, false},
		{"packets", true, true, false}, {"upload", false, true, true}, {"upload-polls", true, true, true},
	} {
		t.Run(tc.mode, func(t *testing.T) {
			cmd := exec.Command(sh, "-ec", `
                . "$SNESDS_ROOT/tools/env.sh"
                printf '%s\n' "$SNESDS_SPC_DEFS" "$SNESDS_RUNTIME_DEFS"
            `)
			cmd.Env = []string{"SNESDS_ROOT=" + root, "SNESDS_SPC_BATCHING=" + tc.mode}
			out, err := cmd.CombinedOutput()
			if err != nil {
				t.Fatal(err, string(out))
			}
			for _, line := range strings.Split(strings.TrimSuffix(string(out), "\n"), "\n") {
				for def, want := range map[string]bool{
					"SNESDS_BATCH_APU_POLLS":      tc.polls,
					"SNESDS_CHUNK_APU_TRANSFERS":  tc.packets,
					"SNESRECOMP_APU_IPL_BYTES":    tc.ipl,
					"SNESRECOMP_REMOTE_APU_POLLS": tc.polls || tc.packets,
				} {
					if strings.Contains(line, "-D"+def+"=1") != want {
						t.Errorf("%s=%t in %q", def, want, line)
					}
				}
			}
		})
	}
}

// The base list of runtime units names nothing that a runtime without the
// wait operation lacks: ports read it into their makefiles as it is, and one
// that does not use the pass has to build against any runtime as before. The
// unit of the wait operation is in a list of its own.
func TestBaseRuntimeListHasNoWaitUnit(t *testing.T) {
	base, err := os.ReadFile("../../runtime-sources.txt")
	if err != nil {
		t.Fatal(err)
	}
	waits, err := os.ReadFile("../../runtime-wait-sources.txt")
	if err != nil {
		t.Fatal(err)
	}
	if strings.Contains(string(base), "wait.c") || strings.TrimSpace(string(waits)) != "src/core/wait.c" {
		t.Fatalf("base list names the wait unit, or its own list is %q", waits)
	}
}

// The switch for waits on a sound port reaches both processors, and with no
// batching mode it brings neither the poll helpers nor the transfers.
func TestAPUWaitsSwitch(t *testing.T) {
	sh, err := exec.LookPath("sh")
	if err != nil {
		t.Skip("requires a POSIX shell")
	}
	root, err := filepath.Abs("../..")
	if err != nil {
		t.Fatal(err)
	}
	defs := func(setting, mode string) (string, error) {
		cmd := exec.Command(sh, "-ec", `. "$SNESDS_ROOT/tools/env.sh"; printf '%s\n%s' "$SNESDS_SPC_DEFS" "$SNESDS_RUNTIME_DEFS"`)
		cmd.Env = []string{"SNESDS_ROOT=" + root, "SNESDS_APU_WAITS=" + setting, "SNESDS_SPC_BATCHING=" + mode}
		out, err := cmd.Output()
		return string(out), err
	}
	const option = "-DSNESDS_APU_WAITS=1"
	for _, mode := range []string{"off", "upload", "polls"} {
		for setting, want := range map[string]int{"": 0, "0": 0, "1": 2} {
			out, err := defs(setting, mode)
			if err != nil || strings.Count(out, option) != want {
				t.Errorf("SNESDS_APU_WAITS=%q, %s: %q, %v", setting, mode, out, err)
			}
			if mode == "off" && (strings.Contains(out, "BATCH_APU_POLLS") || strings.Contains(out, "REMOTE_APU_POLLS")) {
				t.Errorf("SNESDS_APU_WAITS=%q brought the poll helpers: %q", setting, out)
			}
			// The exchange comes with the waits and with nothing else: a
			// cartridge that does not ask for the waits has none of it.
			if strings.Count(out, "-DSNESRECOMP_WAIT_EXCHANGE=1") != want {
				t.Errorf("SNESDS_APU_WAITS=%q, %s: the exchange: %q", setting, mode, out)
			}
		}
	}
	// And it can be left out of a build with the waits.
	cmd := exec.Command(sh, "-ec", `. "$SNESDS_ROOT/tools/env.sh"; printf '%s' "$SNESDS_SPC_DEFS"`)
	cmd.Env = []string{"SNESDS_ROOT=" + root, "SNESDS_APU_WAITS=1", "SNESDS_APU_EXCHANGE=0"}
	if out, err := cmd.Output(); err != nil || !strings.Contains(string(out), option) || strings.Contains(string(out), "WAIT_EXCHANGE") {
		t.Errorf("SNESDS_APU_EXCHANGE=0: %q, %v", out, err)
	}
	if out, err := defs("yes", "off"); err == nil {
		t.Errorf("SNESDS_APU_WAITS=yes was accepted: %q", out)
	}
}

func TestSoundCPUDeclaration(t *testing.T) {
	sh, err := exec.LookPath("sh")
	if err != nil {
		t.Skip("requires a POSIX shell")
	}
	root, err := filepath.Abs("../..")
	if err != nil {
		t.Fatal(err)
	}
	defs := func(setting string) (string, error) {
		cmd := exec.Command(sh, "-ec", `. "$SNESDS_ROOT/tools/env.sh"; printf %s "$SNESDS_RUNTIME_DEFS"`)
		cmd.Env = []string{"SNESDS_ROOT=" + root, "SNESDS_SOUND_CPU=" + setting}
		out, err := cmd.Output()
		return string(out), err
	}
	const option = " -DSNESRECOMP_LOCAL_APU=0"
	unset, err := defs("")
	if err != nil || strings.Contains(unset, "LOCAL_APU") {
		t.Fatalf("default: %q, %v", unset, err)
	}
	if got, err := defs("any"); err != nil || got != unset {
		t.Errorf("any: %q, %v", got, err)
	}
	if got, err := defs("arm7"); err != nil || strings.Replace(got, option, "", 1) != unset || !strings.Contains(got, option) {
		t.Errorf("arm7: %q, %v", got, err)
	}
	if _, err := defs("arm9"); err == nil {
		t.Error("an unknown processor was accepted")
	}
}

func TestCompactPlacement(t *testing.T) {
	cmd := arm9TestCommand(t, "", "-c", `
        SNESDS_ITCM_LIST="$SNESDS_ROOT/itcm_runtime.txt,$SNESDS_ROOT/itcm_compact.txt"
        export SNESDS_ITCM_LIST
        exec sh "$SNESDS_ROOT/tools/build_arm9.sh"
    `)
	checkArm9Trace(t, cmd, "promoted\nlegacy\nfinal-map\n", true)
}
