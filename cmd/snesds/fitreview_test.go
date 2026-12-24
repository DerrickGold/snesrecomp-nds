package main

import (
	"encoding/json"
	"fmt"
	"math"
	"os"
	"reflect"
	"slices"
	"strconv"
	"strings"
	"testing"

	"github.com/DerrickGold/snesrecomp-nds/armelf"
)

// An image whose routes never ran a function knows nothing about it.
func TestIdleImageIsNoSample(t *testing.T) {
	link := func(hotFast bool, hot int, runs bool) string {
		fills := map[string]int{"base": 5000, "meh": 10}
		if runs {
			fills["hot"] = hot
		}
		l := ranLink(t, fills, testFunction{"base", "a.o", 100, false}, testFunction{"meh", "a.o", 100, false}, testFunction{"hot", "a.o", 100, hotFast})
		return l.train(10)
	}
	list := []candidate{
		{unit: "hot@a.o", function: "hot", member: "a.o", size: 100, raw: 100, fast: true, leaves: true, enters: true},
		{unit: "meh@a.o", function: "meh", member: "a.o", size: 100, raw: 100, enters: true},
	}
	for _, tc := range []struct {
		name          string
		first, second string
		saving        float64
		basis, chosen string
	}{
		{"ran in ITCM of the other", link(true, 0, true), link(false, 0, false), 0, basisITCM, "hot"},
		{"measured in the other", link(false, 5000, true), link(false, 0, false), 500, basisMeasured, "hot"},
		{"measured in the second", link(false, 0, false), link(false, 5000, true), 500, basisMeasured, "hot"},
		{"measured as free in both", link(false, 0, true), link(false, 0, true), 0, basisMeasured, "meh"},
		{"ran nowhere", link(true, 0, false), link(false, 0, false), 0, basisIdle, "meh"},
	} {
		// Two identical links would be the same map.
		second := newTestLink(t).write("copy.map", contents(t, strings.Split(tc.second, "=")[0])+"\n") + "=" + strings.Split(tc.second, "=")[1]
		trained, err := readTrainings([]string{tc.first, second}, false)
		if err != nil {
			t.Fatalf("%s: %v", tc.name, err)
		}
		if saving, basis := trained.estimate("hot@a.o", 100); !near(saving, tc.saving) || basis != tc.basis {
			t.Errorf("%s: %v, %s", tc.name, saving, basis)
		}
		plan, err := trained.choose(list, 1000, 1000+itcmMargin+100, nil)
		if err != nil || strings.Join(chosenNames(plan.Chosen), " ") != tc.chosen {
			t.Errorf("%s: chose %v, %v", tc.name, chosenNames(plan.Chosen), err)
		}
	}
}

func TestTrainingWarnings(t *testing.T) {
	fills := map[string]int{"a": 1000}
	one, two := ranLink(t, fills, testFunction{"a", "a.o", 100, false}), ranLink(t, fills, testFunction{"a", "a.o", 100, false}, testFunction{"b", "a.o", 100, false})
	first := one.mapFile() + "=" + one.profile("r1", 0, 10) + "," + one.profile("r2", 20, 40)
	for _, tc := range []struct{ name, second, want string }{
		{"same routes", two.mapFile() + "=" + two.profile("r1", 0, 10) + "," + two.profile("r2", 20, 40), ""},
		{"other order", two.mapFile() + "=" + two.profile("r2", 20, 40) + "," + two.profile("r1", 0, 10), ""},
		{"one missing", two.mapFile() + "=" + two.profile("r1", 0, 10), "different routes: " + one.path("game.map") + " has r1 0-10, r2 20-40, but " + two.path("game.map") + " has r1 0-10."},
		{"another name", two.mapFile() + "=" + two.profile("r1", 0, 10) + "," + two.profile("r3", 20, 40), "different routes"},
		{"another window", two.mapFile() + "=" + two.profile("r1", 0, 10) + "," + two.profile("late/r2", 21, 41), "different routes"},
	} {
		trained, err := readTrainings([]string{first, tc.second}, false)
		if err != nil {
			t.Fatal(err)
		}
		if got := strings.Join(trained.warnings(), "\n"); tc.want == "" && got != "" || !strings.Contains(got, tc.want) {
			t.Errorf("%s: %q", tc.name, got)
		}
	}
	// A recorded hash means nothing without the ELF.
	one.write("r1/elf.sha256", strings.Repeat("0", 64)+"  game.elf\n")
	trained, err := readTrainings([]string{first}, false)
	if err != nil || len(trained.warnings()) != 1 || !strings.Contains(trained.warnings()[0], "r1/elf.sha256 was not verified") {
		t.Errorf("unverified hash: %v, %v", trained.warnings(), err)
	}
}

func TestScaleLimits(t *testing.T) {
	links := 0
	image := func(shared, own int) string {
		// Another size keeps own apart from the function of the first image.
		links++
		l := ranLink(t, map[string]int{"shared": shared, "own": own}, testFunction{"shared", "a.o", 100, false}, testFunction{"own", "a.o", 40 + 4*links, false})
		return l.train(1)
	}
	first := image(1000, 0)
	for _, tc := range []struct {
		shared, own int
		want        string
	}{
		{1001, 0, ""}, {700, 1, "scale of 1.43"}, {501, 0, "scale of 2.00"}, {1999, 0, "scale of 0.50"},
		{499, 0, "outside 0.5 to 2"}, {2001, 0, "outside 0.5 to 2"}, {1, 0, "outside 0.5 to 2"}, {100000, 0, "outside 0.5 to 2"},
		{1002, 3003, ""}, {1002, 3010, "less than 25%"}, {0, 1, "less than 25%"},
	} {
		trained, err := readTrainings([]string{first, image(tc.shared, tc.own)}, false)
		got := strings.Join(trained.warnings(), "\n")
		if err != nil {
			got = err.Error()
		}
		fails := strings.HasPrefix(tc.want, "outside") || strings.HasPrefix(tc.want, "less")
		if (err != nil) != fails || tc.want == "" && got != "" || !strings.Contains(got, tc.want) {
			t.Errorf("%d and %d: %q", tc.shared, tc.own, got)
		}
	}
}

// A profile that was cut, joined or edited must not pass as a smaller one.
func TestProfileIntegrity(t *testing.T) {
	l := newTestLink(t, testFunction{"main", "a.o", 64, false}, testFunction{"leaf", "a.o", 64, false})
	l.site("main", 2, thumbCall, 5, 200, 100, 70, 0)
	l.site("main", 4, thumbNop, 5, 5, 0, 0, 0)
	l.site("leaf", 0, thumbNop, 5, 5, 0, 0, 0)
	l.edge("main", 2, "leaf", 0, 70)
	image := l.mapFile() + "=" + l.profile("run", 0, 10)
	if _, err := readTraining(image, false); err != nil {
		t.Fatal(err)
	}
	sites, edges := contents(t, l.path("run/sites.csv")), contents(t, l.path("run/edges.csv"))
	rows := strings.SplitAfter(sites, "\n") // header, main+2, main+4, leaf
	columns := strings.Split(strings.TrimSpace(rows[0]), ",")
	with := func(row int, column, value string) string {
		out := slices.Clone(rows)
		fields := strings.Split(strings.TrimSpace(out[row]), ",")
		fields[slices.Index(columns, column)] = value
		out[row] = strings.Join(fields, ",") + "\n"
		return strings.Join(out, "")
	}
	edge := strings.SplitAfter(edges, "\n")
	for _, tc := range []struct{ name, sites, edges, want string }{
		{"jump row cut", rows[0] + rows[2] + rows[3], edges, "which never ran"},
		{"target row cut", rows[0] + rows[1] + rows[2], edges, "which never ran"},
		{"edges cut", sites, edge[0], "do not belong together"},
		{"sites twice", sites + rows[2], edges, "the row is there twice"},
		{"all sites twice", sites + rows[1] + rows[2] + rows[3], edges, "the row is there twice"},
		{"edges twice", sites, edges + edge[1], "the row is there twice"},
		{"negative fill", with(1, "ifill", "-100"), edges, "-100 is not a plausible count"},
		{"negative steps", with(2, "steps", "-1"), edges, "-1 is not a plausible count"},
		{"huge fill", with(1, "ifill", "9000000000000000000"), edges, "not a plausible count"},
		{"huge ledger", with(1, "legacy", "9000000000000000000"), edges, "not a plausible count"},
		{"huge edge", sites, strings.Replace(edges, ",70\n", ",9000000000000000000\n", 1), "not a plausible count"},
		{"edited fill", with(1, "ifill", "101"), edges, "the cycles add up to"},
		{"edited total", with(2, "model", "6"), edges, "the cycles add up to 5, not to 6"},
		{"target fill over fill", with(1, "target_fill", "101"), edges, "101 target_fill of only 100 ifill"},
		{"target fill of one table", with(1, "target_fill", "69"), edges, "69 target_fill at 0x2000002, but 70 in edges.csv"},
		{"jumps of one table", with(1, "jumps", "2"), edges, "2 jumps at 0x2000002, but 1 in edges.csv"},
		{"no steps", with(2, "steps", "0"), edges, "without steps"},
		{"not a number", with(2, "steps", "x"), edges, "invalid syntax"},
		{"no ledger", strings.Replace(sites, "legacy", "other", 1), edges, "no column legacy"},
		{"more fills than time", with(1, "ifill", "300"), edges, "add up to"},
	} {
		l.write("run/sites.csv", tc.sites)
		l.write("run/edges.csv", tc.edges)
		if _, err := readTraining(image, false); err == nil || !strings.Contains(err.Error(), tc.want) {
			t.Errorf("%s: got %v, want %q", tc.name, err, tc.want)
		}
	}
	// The same row in the other phase is another row.
	l.write("run/sites.csv", sites+strings.Replace(rows[2], "frame", "outside", 1))
	l.write("run/edges.csv", edges)
	if _, err := readTraining(image, false); err != nil {
		t.Errorf("two phases: %v", err)
	}
	// Adjustments that hide fills from the ledger of every row.
	fields := strings.Split(strings.TrimSpace(with(1, "ifill", "300")), "\n")
	values := strings.Split(fields[1], ",")
	values[slices.Index(columns, "fetch_adjust")] = "-201"
	l.write("run/sites.csv", fields[0]+"\n"+strings.Join(values, ",")+"\n"+fields[2]+"\n"+fields[3]+"\n")
	if _, err := readTraining(image, false); err == nil || !strings.Contains(err.Error(), "300 cycles of fills in a total of 210") {
		t.Errorf("fills over the total: %v", err)
	}
	l.write("run/sites.csv", sites)
	l.write("run/profile.csv", "start,end,entries\n0,10,9\n")
	if _, err := readTraining(image, false); err == nil || !strings.Contains(err.Error(), "9 of 10 guest frames") {
		t.Errorf("incomplete window: %v", err)
	}
}

// profileFit runs fit with a training image of the same program, where every
// function of the core archive runs from main RAM.
func profileFit(t *testing.T, l *testLink, args []string, fills map[string]int, extra ...string) (fitPlan, error) {
	t.Helper()
	list := slices.Clone(l.list)
	for i := range list {
		list[i].fast = list[i].fast && list[i].port()
	}
	trained := ranLink(t, fills, list...)
	run := append(append(slices.Clone(args), "--train", trained.train(10), "--itcm-lib", l.path("core/libcore.a"), "--itcm-output", l.path("itcm.txt")), extra...)
	text, err := captured(t, func() error { return fit(run) })
	var plan fitPlan
	return plan, joinJSON(err, text, &plan)
}

func TestSeedEntriesNeverVanish(t *testing.T) {
	const twin = ".text.scan      0x02100000       0x50 build/game/port/s.o\n"
	fills := map[string]int{"hot": 9000, "open_call": 100, "fast_a": 10}
	for _, entry := range []string{"!scan@s.o", "scan@s.o", "~scan", "?scan"} {
		l, args := fitExample(t)
		// The port has a function and an object of the same names.
		text := l.mapText()
		l.write("game.map", strings.Replace(text, "\n.itcm ", " "+twin+"\n.itcm ", 1))
		l.write("list.txt", entry+"\n~open_call\n~old_call\n")
		plan, err := profileFit(t, l, args, fills)
		if err != nil {
			t.Fatal(err)
		}
		if p := plan.Profile; !slices.Equal(p.Kept, []string{entry}) || p.Fixed != 300 {
			t.Errorf("%s: kept %q, fixed %d", entry, p.Kept, p.Fixed)
		}
		if out := contents(t, l.path("itcm.txt")); !strings.Contains(out, "\n"+entry+"  # kept") {
			t.Errorf("%s: list %s", entry, out)
		}
	}

	// One entry names a function that can move and one that cannot. Both stay,
	// and the entry alone places them.
	l := newTestLink(t, testFunction{"hot", "r.o", 120, false}, testFunction{"two", "p.o", 200, true}, testFunction{"two", "s.o", 80, true})
	m, err := readCodeMap(l.mapText(), false)
	if err != nil {
		t.Fatal(err)
	}
	seed, err := readEntries([]string{l.write("list.txt", "~two\n~gone\n?~maybe\n")})
	if err != nil {
		t.Fatal(err)
	}
	movable := set{"hot@r.o": true, "two@p.o": true, "two@s.o": false}
	list := candidates(m, movable, seed, nil, nil)
	kept, absent := keepEntries(m, movable, seed, list)
	if !slices.Equal(kept, []string{"~two"}) || !slices.Equal(absent, []string{"~gone"}) {
		t.Errorf("kept %q, absent %q", kept, absent)
	}
	trained, err := readTrainings([]string{ranLink(t, map[string]int{"hot": 9000}, testFunction{"hot", "r.o", 120, false}).train(1)}, false)
	if err != nil {
		t.Fatal(err)
	}
	plan, err := trained.choose(list, 80, 80+itcmMargin+300, nil)
	if err != nil {
		t.Fatal(err)
	}
	plan.Kept = kept
	if c := plan.Chosen; len(c) != 1 || c[0].Function != "two" || c[0].Kept != keptShared {
		t.Errorf("chose %+v", c)
	}
	if out := plan.list(); strings.Count(out, "two") != 1 {
		t.Errorf("list %s", out)
	}
	// Code of the port under the same name does not come from the list.
	delete(movable, "two@s.o")
	if kept, _ = keepEntries(m, movable, seed, candidates(m, movable, seed, nil, nil)); kept != nil {
		t.Errorf("kept %q for a function of the port", kept)
	}
}

func TestRequiredMarkMustApply(t *testing.T) {
	l, args := fitExample(t)
	fills := map[string]int{"hot": 9000, "open_call": 100, "fast_a": 10}
	for _, tc := range []struct{ mark, want string }{
		{"!open_call", ""}, {"!scan@s.o", ""}, {"?!hot", ""}, {"!hot", "hot is marked required"},
		{"!nowhere", "nowhere is marked required"}, {"!open_call@other.o", "open_call@other.o is marked required"},
	} {
		_, err := profileFit(t, l, args, fills, "--itcm-marks", l.write("marks.txt", tc.mark+"\n"))
		if tc.want == "" && err != nil || tc.want != "" && (err == nil || !strings.Contains(err.Error(), tc.want)) {
			t.Errorf("%s: %v", tc.mark, err)
		}
	}
}

func TestStubReserve(t *testing.T) {
	image := armelf.Image{}
	l := newTestLink(t, testFunction{"arm", "a.o", 100, false}, testFunction{"thumb", "a.o", 100, false}, testFunction{"kept", "a.o", 100, true}, testFunction{"to", "a.o", 100, false})
	m, err := readCodeMap(l.mapText(), false)
	if err != nil {
		t.Fatal(err)
	}
	add := func(from string, kind uint8, target string, at uint32, thumb bool) {
		image.Relocations = append(image.Relocations, armelf.Relocation{Offset: uint32(l.addr[from] + 4), Kind: kind, Address: at, Target: armelf.Symbol{Name: target, Address: at, Thumb: thumb}})
	}
	add("arm", 29, "x", 0x02000100, true)
	add("arm", 29, "x", 0x02000100, true)
	add("arm", 29, "y", 0x02000200, true)
	add("arm", 29, "arm_code", 0x02000300, false)
	add("arm", 28, "called", 0x02000400, true) // BLX
	add("kept", 29, "y", 0x02000200, true)
	add("thumb", 10, "near", 0x02000500, true)
	add("thumb", 10, "far", 0x023f8000, true)
	add("thumb", 2, "data", 0x02000600, true)
	if got, want := itcmStubs(m, image), map[string][]string{"arm@a.o": {"x@2000100", "y@2000200"}, "kept@a.o": {"y@2000200"}, "thumb@a.o": {"far@23f8000"}}; !reflect.DeepEqual(got, want) {
		t.Errorf("stubs %v", got)
	}

	trained, err := readTrainings([]string{ranLink(t, map[string]int{"a": 900, "b": 800, "c": 100}, testFunction{"a", "a.o", 100, false}, testFunction{"b", "a.o", 100, false}, testFunction{"c", "a.o", 100, false}).train(1)}, false)
	if err != nil {
		t.Fatal(err)
	}
	var list []candidate
	for _, name := range []string{"a", "b", "c"} {
		list = append(list, candidate{unit: name + "@a.o", function: name, member: "a.o", size: 100, raw: 100, enters: true})
	}
	list[0].stubs, list[1].stubs = []string{"x", "y"}, []string{"y", "z"}
	for _, tc := range []struct {
		room   int
		fixed  []string
		chosen string
		stubs  int
	}{
		{228, nil, "a b", 28}, {227, nil, "a c", 20}, {119, nil, "b c", 0}, {120, nil, "a", 20}, {220, []string{"y"}, "a c", 20}, {228, []string{"y"}, "a b", 28}, {236, []string{"w"}, "a b", 36},
	} {
		if tc.room == 119 {
			tc.chosen = "c"
		}
		plan, err := trained.choose(list, 0, itcmMargin+tc.room, tc.fixed)
		if got := strings.Join(chosenNames(plan.Chosen), " "); err != nil || got != tc.chosen || plan.Stubs != tc.stubs || plan.Used+plan.Stubs > tc.room {
			t.Errorf("%d bytes: %q with %d of stubs, %v", tc.room, got, plan.Stubs, err)
		}
	}
	list[0].fast, list[0].required = true, true
	if _, err := trained.choose(list, 0, itcmMargin+119, nil); err == nil || !strings.Contains(err.Error(), "need 120 bytes") {
		t.Errorf("required function without room for its stubs: %v", err)
	}
}

// Stubs of the trial are not fixed bytes. The plan counts those it causes.
func TestFitCountsStubs(t *testing.T) {
	l, args := fitExample(t)
	l.write("list.txt", "scan@s.o\n~open_call\n~old_call\n")
	l.jumps, l.stubs = [][2]string{{"old_call", "fast_a"}, {"old_call", "fast_b"}, {"hot", "fast_a"}}, 16
	l.mapFile()
	l.elfFile([2]string{"fast_a", "open_call"})
	plan, err := profileFit(t, l, args, map[string]int{"hot": 9000, "open_call": 100, "fast_a": 10}, "--itcm", "900")
	if err != nil {
		t.Fatal(err)
	}
	if p := plan.Profile; p.Fixed != 0 || p.Used != 620 || p.Stubs != 12 || plan.Fast.Bytes != 632 {
		t.Errorf("fixed %d, used %d, stubs %d, planned %d", p.Fixed, p.Used, p.Stubs, plan.Fast.Bytes)
	}
}

// Without a profile, lists are read only to write one, and fit leaves ??name
// alone, which itcm-objects places. Both were so before there were profiles.
func TestListsWithoutProfile(t *testing.T) {
	l, args := fitExample(t)
	want, err := captured(t, func() error { return fit(append(slices.Clone(args), "--itcm", "1200")) })
	if err != nil {
		t.Fatal(err)
	}
	for _, list := range []string{l.write("bad.txt", "!~both\n"), l.path("missing.txt")} {
		args[len(args)-1] = list
		if got, err := captured(t, func() error { return fit(append(slices.Clone(args), "--itcm", "1200")) }); err != nil || got != want {
			t.Errorf("%s, which nothing uses: %v", list, err)
		}
	}
	if err := fit(append(slices.Clone(args), "--itcm-output", l.path("itcm.txt"))); !os.IsNotExist(err) {
		t.Errorf("missing list: %v", err)
	}
	args[len(args)-1] = l.write("list.txt", "scan@s.o\nopen_call\n?old_call\n??old_call\n")
	if _, err := captured(t, func() error {
		return fit(append(slices.Clone(args), "--itcm", "1200", "--itcm-output", l.path("itcm.txt")))
	}); err != nil {
		t.Fatal(err)
	}
	if out := contents(t, l.path("itcm.txt")); !strings.HasPrefix(out, "scan@s.o\nopen_call\n??old_call\n") {
		t.Errorf("list %q", out)
	}
	for line, want := range map[string]listEntry{
		"??f": {Key: "f", Name: "f", Optional: true, marks: "??"}, "?!f": {Key: "f", Name: "f", Optional: true, Required: true, marks: "?!"},
		"~+f@m.o # x": {Key: "f@m.o", Name: "f", Member: "m.o", Speed: true, Warms: true, marks: "~+"}, "+f": {Key: "f", Name: "f", Warms: true, marks: "+"},
	} {
		if got, ok := parseEntry(line); !ok || got != want {
			t.Errorf("%s: %+v", line, got)
		}
	}
}

// The next header has to repeat what the last one moved in.
func TestHeaderKeepsWarmBodies(t *testing.T) {
	l, args := fitExample(t)
	list := slices.Clone(l.list)
	list[2].fast = true // fast_c, through SNESDS_WARM_fast_c
	trial := newTestLink(t, list...)
	trial.tools()
	for i, a := range args {
		if strings.HasSuffix(a, "game.map") {
			args[i] = trial.mapFile()
		} else if strings.HasSuffix(a, "game.elf") {
			args[i] = trial.elfFile([2]string{"fast_a", "open_call"})
		}
	}
	trained := ranLink(t, map[string]int{"fast_c": 4000, "fast_a": 10}, l.list...).train(10)
	for itcm, warm := range map[string]bool{"1700": true, "1300": false} {
		text, err := captured(t, func() error {
			return fit(append(slices.Clone(args), "--itcm", itcm, "--train", trained, "--cold-header", l.path("fit.h")))
		})
		if err != nil {
			t.Fatal(err, text)
		}
		if h := contents(t, l.path("fit.h")); strings.Contains(h, "SNESDS_WARM_fast_c ~,") != warm || strings.Contains(h, "SNESDS_COLD_fast_c") == warm {
			t.Errorf("%s bytes: %s", itcm, h)
		}
	}
}

// itcm-objects cannot tell two definitions or two objects of one name apart.
func TestPlaceable(t *testing.T) {
	l := newTestLink(t, testFunction{"good", "a.o", 40, false}, testFunction{"twice", "a.o", 40, false}, testFunction{"twice", "a.o", 44, false},
		testFunction{"apart", "a.o", 40, false}, testFunction{"apart", "b.o", 40, false}, testFunction{"lost", "c.o", 40, false})
	lib := l.tools()
	l.write("core/sub/c.o", "")
	got, err := placeable(lib)
	if want := (set{"good@a.o": true, "twice@a.o": false, "apart@a.o": true, "apart@b.o": true, "lost@c.o": false}); err != nil || !reflect.DeepEqual(got, want) {
		t.Errorf("placeable %v, %v", got, err)
	}
}

// Without a sample, sr_call_row competes with its static weight, like bodies.
func TestCallRowWithoutSample(t *testing.T) {
	l := newTestLink(t, testFunction{"fast_a", "p.o", 400, false}, testFunction{"sr_call_row", "r.o", 100, false}, testFunction{"other", "r.o", 100, false}, testFunction{"scan", "s.o", 300, true})
	report := l.write("program.json", `{"version": 1, "routines": [{"function": "a", "fast": "fast_a", "fallback": "", "fast_instructions": 20, "inside": 1, "runs": {"main_loop": 5}}]}`)
	l.tools()
	elf := l.elfFile([2]string{"fast_a", "sr_call_row"})
	args := []string{"--report", report, "--lib", elf, "--map", l.mapFile(), "--elf", elf, "--output", l.path("pages.json"), "--itcm-lists", l.write("list.txt", "~scan\n"), "--itcm", fmt.Sprint(itcmMargin + 450)}
	trained := ranLink(t, map[string]int{"scan": 500}, testFunction{"scan", "s.o", 300, false}, testFunction{"sr_call_row", "r.o", 60, false})
	text, err := captured(t, func() error {
		return fit(append(slices.Clone(args), "--train", trained.train(1), "--itcm-lib", l.path("core/libcore.a"), "--itcm-output", l.path("itcm.txt")))
	})
	var plan fitPlan
	if err = joinJSON(err, text, &plan); err != nil {
		t.Fatal(err)
	}
	if got := chosenNames(plan.Profile.Chosen); !slices.Equal(got, []string{"scan", "sr_call_row"}) {
		t.Errorf("chose %v: %s", got, text)
	}
	if b, _ := json.Marshal(plan.Fast.Enter); string(b) != `[{"name":"sr_call_row","bytes":100,"use":5}]` {
		t.Errorf("enters %s", b)
	}
}

// auditLink is a profile of a function that calls another one five times,
// with the arguments of --train up to the folder.
func auditLink(t *testing.T) (l *testLink, image string) {
	l = newTestLink(t, testFunction{"main", "a.o", 64, false}, testFunction{"leaf", "a.o", 64, false})
	l.site("main", 2, thumbCall, 5, 200, 100, 70, 0)
	l.site("main", 4, thumbNop, 5, 5, 0, 0, 0)
	l.site("leaf", 0, thumbLoad, 5, 25, 0, 0, 20)
	l.edge("main", 2, "leaf", 0, 70)
	l.profile("run", 0, 10)
	return l, l.mapFile() + "," + l.elfFile() + "=" + l.path("run")
}

// changed returns a CSV file with other values in one row: "column=value ...".
func changed(text string, row int, changes string) string {
	rows := strings.Split(text, "\n")
	fields := strings.Split(rows[row], ",")
	for _, c := range strings.Fields(changes) {
		name, value, _ := strings.Cut(c, "=")
		fields[slices.Index(strings.Split(rows[0], ","), name)] = value
	}
	rows[row] = strings.Join(fields, ",")
	return strings.Join(rows, "\n")
}

// Every row counts, wherever it is and whatever phase it has.
func TestProfileChecksEveryOpcode(t *testing.T) {
	l, image := auditLink(t)
	_, dir, _ := strings.Cut(image, "=")
	alone := l.path("game.map") + "=" + dir
	sites := contents(t, l.path("run/sites.csv"))
	rows := strings.SplitAfter(sites, "\n") // header, main+2, main+4, leaf
	other := changed(rows[0]+rows[2], 1, fmt.Sprint("phase=outside opcode=", thumbLoad))
	other = strings.SplitAfter(other, "\n")[1]
	same := strings.Replace(rows[2], "frame", "outside", 1)
	arm := strings.SplitAfter(changed(rows[0]+rows[2], 1, "phase=outside thumb=0"), "\n")[1]
	outside := func(op, phase string) string {
		return strings.SplitAfter(changed(rows[0]+rows[2], 1, "pc=117440512 opcode="+op+" phase="+phase), "\n")[1]
	}
	for _, tc := range []struct{ name, sites, elf, noELF string }{
		{"both phases", sites + same, "", ""},
		{"wrong one last", sites + other, "1 of 3 executed instructions differ", "opcode 0x4801 at 0x2000004, which had 0x46c0"},
		{"wrong one first", rows[0] + other + strings.Join(rows[1:], ""), "1 of 3 executed instructions differ", "opcode 0x46c0 at 0x2000004, which had 0x4801"},
		{"wrong one in the same phase", sites + strings.Replace(other, "outside", "frame", 1), "1 of 3 executed instructions differ", "which had 0x46c0"},
		{"wrong one after two", sites + same + strings.Replace(other, "outside", "third", 1), "1 of 3 executed instructions differ", "which had 0x46c0"},
		{"ARM and Thumb", sites + arm, "0x2000004 ran as ARM and as Thumb code", "0x2000004 ran as ARM and as Thumb code"},
		// Code that is not in the link may change, and tells nothing.
		{"other memory", sites + outside("1", "frame") + outside("2", "outside"), "", ""},
	} {
		l.write("run/sites.csv", tc.sites)
		for value, want := range map[string]string{image: tc.elf, alone: tc.noELF} {
			_, err := readTraining(value, false)
			if want == "" && err != nil || want != "" && (err == nil || !strings.Contains(err.Error(), want)) {
				t.Errorf("%s, %s: got %v, want %q", tc.name, value, err, want)
			}
		}
	}

	// What changed there is no direct call, whichever row comes first.
	for _, ops := range [][2]int64{{thumbCall, 1}, {1, thumbCall}} {
		ran := executed{ops: map[[2]int64]int{}, wrong: map[[2]int64]bool{}}
		for _, op := range ops {
			if err := ran.add(nil, 0x07000000, 1, op); err != nil {
				t.Fatal(err)
			}
		}
		if op := ran.ops[[2]int64{0x07000000, 1}]; directCall(true, op) {
			t.Errorf("%#x: counts as the call %#x", ops, op)
		}
	}
}

// The profiler counts the columns of a rule at one place, so no real profile
// breaks it.
func TestProfileInvariants(t *testing.T) {
	l, image := auditLink(t)
	const header = "phase,pc,thumb,block,kind,reads,stores,rmiss,wmiss,store_bus\n"
	pc, leaf := l.addr["main"], l.addr["leaf"]
	data := header + fmt.Sprintf("frame,%d,1,0,cached,5,2,0,0,0\nframe,%d,1,0,dtcm,0,3,0,0,0\n", pc+2, pc+2) +
		fmt.Sprintf("frame,%d,1,0,cached,5,5,0,0,0\nframe,%d,1,256,cached,5,5,1,0,0\n", pc+4, leaf)
	tables := map[string]string{"sites": contents(t, l.path("run/sites.csv")), "edges": contents(t, l.path("run/edges.csv")), "data": data}
	read := func(over map[string]string) error {
		for name, text := range tables {
			if s, ok := over[name]; ok {
				text = s
			}
			l.write("run/"+name+".csv", text)
		}
		_, err := readTraining(image, false)
		return err
	}
	if err := read(nil); err != nil {
		t.Fatal(err)
	}
	// Row 1 of sites is the call and row 2 a NOP. Edges has one row.
	for _, tc := range []struct{ name, sites, edges, data, want string }{
		{"more jumps than steps", "jumps=6", "count=6", "", "6 jumps of only 5 steps"},
		{"fills without a jump", "jumps=0 refill_base=0", "count=0 refill_base=0", "", "1 target_miss without jumps"},
		{"edge without a jump", "", "count=0", "", "a target without jumps"},
		{"more jumps to targets", "", "count=2", "", "1 jumps at 0x2000002, but 2 in edges.csv"},
		{"skipped", "skipped=6", "", "", "6 skipped of only 5 steps"},
		{"switches over jumps", "switches=2", "", "", "2 switches of only 1 jumps"},
		{"switches of one table", "switches=1", "", "", "1 switches at 0x2000002, but 0 in edges.csv"},
		{"switches of the targets", "", "target_thumb=0", "", "0 switches at 0x2000002, but 1 in edges.csv"},
		{"misses over fetches", "imiss=9", "", "", "9 imiss of only 7 fetches"},
		{"target misses over misses", "target_miss=3", "", "", "3 target_miss of only 2 imiss"},
		{"fill without a miss", "imiss=0 target_miss=0 target_fill=0", "target_fill=0 target_miss=0", "", "100 ifill without imiss"},
		{"target fill without a miss", "target_miss=0", "", "", "70 target_fill without target_miss"},
		{"target fill of an edge without a miss", "", "target_miss=0", "", "70 target_fill without target_miss"},
		{"target misses of one table", "", "target_miss=2", "", "1 target_miss at 0x2000002, but 2 in edges.csv"},
		{"refills of one table", "", "refill_base=3", "", "2 refill_base at 0x2000002, but 3 in edges.csv"},
		{"refills without a jump", "jumps=0 target_miss=0 target_fill=0", "", "", "2 refill_base without jumps"},
		{"data misses over reads", "rmiss=6", "", "", "6 rmiss of only 5 reads"},
		{"data fill without a miss", "rfill=9", "", "", "9 rfill without rmiss"},
		{"write misses over stores", "wmiss=6", "", "", "6 wmiss of only 5 stores"},
		{"bus time without stores", "stores=0 store_adjust=0 store_bus=4", "", "", "4 store_bus without stores"},
		{"store time without stores", "stores=0", "", "", "1 store_adjust without stores"},
		{"read time without reads", "reads=0 read_adjust=2", "", "", "2 read_adjust without reads"},
		{"fetch time without fetches", "fetches=0 imiss=0 target_miss=0 target_fill=0 ifill=0", "", "", "-1 fetch_adjust without fetches"},
		{"odd address", "pc=33554435", "", "", "is no address of an instruction"},
		{"ARM address", "thumb=0", "", "", "is no address of an instruction"},
		{"third state", "thumb=2", "", "", "with thumb 2 is no address"},
		{"address over 32 bits", "pc=4294967296", "", "", "is no address of an instruction"},
		{"odd target", "", "target=33554497", "", "is no address of an instruction"},
		{"odd source", "", "pc=33554435", "", "is no address of an instruction"},
		{"long opcode", "opcode=65536", "", "", "opcode 0x10000 is too long"},
		{"accesses of one table", "", "", "reads=4", "5 reads at 0x2000002, but 4 in data.csv"},
		{"stores of one table", "", "", "stores=1", "5 stores at 0x2000002, but 4 in data.csv"},
		{"misses of one table", "", "", "rmiss=1", "0 rmiss at 0x2000002, but 1 in data.csv"},
		{"write misses of one table", "", "", "wmiss=1", "0 wmiss at 0x2000002, but 1 in data.csv"},
		{"misses over reads of a block", "", "", "rmiss=6", "6 rmiss of only 5 reads"},
		{"write misses over stores of a block", "", "", "wmiss=3", "3 wmiss of only 2 stores"},
		{"bus time without stores to a block", "", "", "stores=0 store_bus=1", "1 store_bus without stores"},
		{"bus time of one table", "", "", "store_bus=1", "0 store_bus at 0x2000002, but 1 in data.csv"},
		{"misses outside the cache", "", "", "kind=itcm rmiss=1", "cache misses in itcm memory"},
		{"unknown memory", "", "", "kind=vram", "is no kind of memory"},
		{"access of nothing", "", "", "pc=33554440", "do not belong together"},
		{"odd access", "", "", "pc=33554435", "is no address of an instruction"},
	} {
		over := map[string]string{}
		for name, change := range map[string]string{"sites": tc.sites, "edges": tc.edges, "data": tc.data} {
			if change != "" {
				over[name] = changed(tables[name], 1, change)
			}
		}
		if s, ok := over["sites"]; ok {
			over["sites"] = balanced(s)
		}
		if err := read(over); err == nil || !strings.Contains(err.Error(), tc.want) {
			t.Errorf("%s: got %v, want %q", tc.name, err, tc.want)
		}
	}
	stray := data + fmt.Sprintf("frame,%d,1,0,cached,5,0,0,0,0\n", pc+8)
	for want, text := range map[string]string{"a row for 0x2000008, which never ran": stray, "the row is there twice": data + strings.SplitAfter(data, "\n")[1],
		"do not belong together": header, "has no column kind": strings.Replace(data, "kind", "sort", 1), "is empty": ""} {
		if err := read(map[string]string{"data": text}); err == nil || !strings.Contains(err.Error(), want) {
			t.Errorf("data.csv: got %v, want %q", err, want)
		}
	}
	// The saving does not come from data.csv.
	if err := os.Remove(l.path("run/data.csv")); err != nil {
		t.Fatal(err)
	}
	if _, err := readTraining(image, false); err != nil {
		t.Errorf("without data.csv: %v", err)
	}
}

// balanced makes the cycles of the first row add up again.
func balanced(sites string) string {
	rows := strings.Split(sites, "\n")
	names, fields := strings.Split(rows[0], ","), strings.Split(rows[1], ",")
	sum := 0
	for _, name := range strings.Fields("ifill rfill " + ledgerColumns) {
		n, _ := strconv.Atoi(fields[slices.Index(names, name)])
		sum += n
	}
	return changed(sites, 1, fmt.Sprintf("model=%d", sum))
}

func TestProfileNamesAreUnique(t *testing.T) {
	l, image := auditLink(t)
	for _, name := range []string{"profile", "sites", "edges"} {
		file := "run/" + name + ".csv"
		text := contents(t, l.path(file))
		rows := strings.Split(strings.TrimSpace(text), "\n")
		column, _, _ := strings.Cut(rows[0], ",")
		for i := range rows {
			rows[i] += "," + map[bool]string{true: column, false: "0"}[i == 0]
		}
		l.write(file, strings.Join(rows, "\n")+"\n")
		if _, err := readTraining(image, false); err == nil || !strings.Contains(err.Error(), "has two columns "+column) {
			t.Errorf("%s: %v", name, err)
		}
		l.write(file, text)
	}
	got, err := readTraining(image, false)
	if err != nil {
		t.Fatal(err)
	}
	l.write("run/elf.sha256", got.info.ELFHash+"  game.elf\n"+strings.Repeat("0", 64)+"  game.elf\n")
	if _, err := readTraining(image, false); err == nil || !strings.Contains(err.Error(), "expected one SHA-256 line") {
		t.Errorf("two hashes: %v", err)
	}
}

// Sums of floating point numbers depend on their order, so no result may
// follow the order of a map.
func TestTrainingIsRepeatable(t *testing.T) {
	var list []testFunction
	fills := [2]map[string]int{{}, {}}
	for i := range 28 {
		name := fmt.Sprintf("f%02d", i)
		list = append(list, testFunction{name, "a.o", 40 + 4*(i%5), false})
		fills[0][name], fills[1][name] = 1000+i*i*37, 1100+i*i*31
	}
	first := ranLink(t, fills[0], list...)
	other := slices.Clone(list)
	other = append(other, testFunction{"extra", "a.o", 40, false})
	second := ranLink(t, fills[1], other...)
	values := []string{first.train(7), second.train(7)}
	var want string
	for i := range 40 {
		trained, err := readTrainings(values, false)
		if err != nil {
			t.Fatal(err)
		}
		var movable []candidate
		for _, f := range list {
			movable = append(movable, candidate{unit: f.name + "@a.o", function: f.name, member: "a.o", size: f.size, raw: f.size, enters: true})
		}
		plan, err := trained.choose(movable, 0, itcmMargin+700, nil)
		if err != nil {
			t.Fatal(err)
		}
		text, err := json.Marshal(plan)
		if err != nil {
			t.Fatal(err)
		}
		got := fmt.Sprintf("%x %s\n%s", math.Float64bits(trained[1].info.Scale), text, plan.list())
		if i == 0 {
			want = got
		} else if got != want {
			t.Fatalf("run %d differs:\n%s\n%s", i, got, want)
		}
	}
}

// The total of the first image decides whether two images can be compared.
func TestScaleAddsInOrder(t *testing.T) {
	image := func(savings ...float64) trainImage {
		out := trainImage{code: codeMap{units: map[string]*codeUnit{}}, saving: map[string]float64{}, routes: []route{{fills: map[string]*unitFills{}}}}
		for i, s := range savings {
			name := string(rune('a' + i))
			out.code.units[name], out.saving[name] = &codeUnit{key: name, size: 40}, s
			out.routes[0].fills[name] = &unitFills{steps: 1}
		}
		return out
	}
	// By name, each 3 vanishes next to the large number and the total is 0.
	// In other orders it is up to 13, and 1 is less than a quarter of that.
	const large = 1 << 55
	for range 60 {
		if err := (training{image(1, large, 3, 3, 3, 3, -large), image(1)}).scale(); err != nil {
			t.Fatal(err)
		}
	}
}

// Sections that a map lists at one address keep the order of the file, and
// .itcm comes before .text.
func TestCodeMapIsRepeatable(t *testing.T) {
	var b strings.Builder
	for _, output := range []string{".text", ".itcm"} {
		fmt.Fprintf(&b, "%s           0x02000000     0x100\n", output)
		for i := range 20 {
			fmt.Fprintf(&b, " %s.f%d\n                0x02000000       0x10 build/game/x.o\n", output, i)
		}
		b.WriteString("\n")
	}
	var want []codeSection
	for i := range 40 {
		m, err := readCodeMap(b.String(), false)
		if err != nil {
			t.Fatal(err)
		}
		if i == 0 {
			want = m.sections
			if len(want) != 40 || !want[0].fast || want[0].function != "f0" {
				t.Fatalf("sections %+v", want[:1])
			}
		} else if !slices.Equal(m.sections, want) {
			t.Fatalf("run %d has another order", i)
		}
	}
}
