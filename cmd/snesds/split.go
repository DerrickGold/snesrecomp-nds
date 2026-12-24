package main

import (
	"crypto/sha256"
	"flag"
	"fmt"
	"path/filepath"
	"regexp"
	"strings"
)

var entryContext = regexp.MustCompile(`(?m)^  uint32 _entry_context = sr_function_enter\(cpu, [^\n;]+\);\n`)
var nativeGuard = regexp.MustCompile(`(?m)^  if \(\w+\((cpu(?:, _compiled_entry)?)\)\) \{
    RecompReturn _r = \w+\((cpu(?:, _compiled_entry)?)\);
    RecompStackPop\(\);
    return cpu_finish_hle_return\(cpu, _r, _entry_s, _hrv\);
  \}
`)
var entryLocals = regexp.MustCompile(`  (?:uint16 _entry_s = \(uint16\)_entry_context;|` +
	`uint8 _hrv = \(uint8\)\(_entry_context >> 16\);|` +
	`\(void\)_(?:entry_s|hrv|pending_skip);(?:  /\*[^\n]*\*/)?|` +
	`RecompReturn _pending_skip = RECOMP_RETURN_NORMAL;|` +
	`const RecompCompiledEntry _compiled_entry = \{0x[0-9A-Fa-f]+u, [01], [01]\};|` +
	`extern (?:RecompReturn|bool) \w+\(CpuState \*cpu(?:, RecompCompiledEntry source)?\);)\n`)

// Keep activation ownership in the public stub. A fallback must receive the
// existing context and must never push a second activation.
func nativeFirst(name, body string, page, ordinal int) (string, string, error) {
	e := entryContext.FindStringIndex(body)
	g := nativeGuard.FindStringSubmatchIndex(body)
	if e == nil || g == nil || e[0] != strings.IndexByte(body, '\n')+1 || e[1] >= g[0] || body[g[2]:g[3]] != body[g[4]:g[5]] {
		return "", "", fmt.Errorf("%s has no supported native-first entry and guard", name)
	}
	locals := body[e[1]:g[0]]
	if entryLocals.ReplaceAllString(locals, "") != "" {
		return "", "", fmt.Errorf("%s has unrecognized entry state before its native guard", name)
	}
	fallback := "RecompReturn " + pageEntry + name + "(CpuState *cpu, uint32 _entry_context) {\n" + locals + body[g[1]:]
	stub := body[:g[1]] + fmt.Sprintf("  return SnesDs_CodeInvokeFallback(cpu, %du, %du, _entry_context);\n}", page, ordinal)
	return stub, fallback, nil
}

// The token pattern consumes strings and comments intact. Scene copies may
// redirect calls but must preserve public callback and dispatch addresses.
func redirect(body string, renames set, scenes bool) string {
	var out strings.Builder
	off := 0
	for _, span := range cToken.FindAllStringIndex(body, -1) {
		name := body[span[0]:span[1]]
		if !renames[name] || scenes && !strings.HasPrefix(strings.TrimLeft(body[span[1]:], " \r\n\t\v\f"), "(") {
			continue
		}
		out.WriteString(body[off:span[0]])
		out.WriteString(pageEntry)
		off = span[0]
	}
	if off == 0 {
		return body
	}
	out.WriteString(body[off:])
	return out.String()
}

func splitPages(f *flag.FlagSet, args []string) error {
	fullDir := f.String("full", "", "original generated banks")
	residentDir := f.String("resident", "", "resident generated banks")
	out := f.String("output", "", "working copy of resident banks")
	part := f.String("partition", "", "partition JSON")
	manifest := f.String("manifest", "", "output link manifest")
	first := f.String("native-first", "", "preserve native guards for listed symbols")
	sceneFile := f.String("scenes", "", "scene copies JSON with exact keys or inclusive key_ranges")
	routes := f.String("scene-routes", "", "output route header")
	if err := parse(f, args, 0); err != nil {
		return err
	}
	if err := required(f, "full", "resident", "output", "partition", "manifest"); err != nil {
		return err
	}
	plan, selected, err := readPartition(*part)
	if err != nil {
		return err
	}
	native, err := words(*first)
	if err != nil {
		return err
	}
	for _, name := range sortedKeys(native) {
		if !selected[name] {
			return fmt.Errorf("native-first entry is missing from the partition: %s", name)
		}
	}
	full, err := readBanks(*fullDir)
	if err != nil {
		return err
	}
	resident := full
	if *residentDir != *fullDir {
		resident, err = readBanks(*residentDir)
		if err != nil {
			return err
		}
	}
	const marker = "#include \"snesrecomp/game/generated_support.h\"\n"
	affected := set{}
	for _, name := range sortedKeys(selected) {
		r, ok := resident.byName[name]
		if !ok || full.byName[name].File == "" {
			return fmt.Errorf("no generated body or resident declaration for %s", name)
		}
		if strings.Contains(full.body(name), "SnesDs_CensusMiss") {
			return fmt.Errorf("cold source for %s contains a census guard", name)
		}
		affected[r.File] = true
	}
	for _, name := range sortedKeys(affected) {
		text, err := read(filepath.Join(*out, name))
		if err != nil {
			return err
		}
		if text != resident.text[name] {
			return fmt.Errorf("output resident source differs for %s", name)
		}
		if !strings.Contains(text, marker) {
			return fmt.Errorf("generated support include missing from %s", name)
		}
	}
	var scenes []scene
	if *sceneFile != "" {
		if err = loadJSON(*sceneFile, &scenes); err != nil {
			return err
		}
	}
	if (len(scenes) > 0) != (*routes != "") {
		return fmt.Errorf("specify a scene manifest and an output route header together")
	}
	all := plan
	var header string
	if len(scenes) > 0 {
		header, err = sceneRoutes(scenes, plan)
		if err != nil {
			return err
		}
		for _, s := range scenes {
			all = append(all, s.Entries)
		}
	}
	var pages []pageDef
	stubs := map[string]string{}
	outputs := map[string]string{}
	for page, names := range all {
		rename := set{}
		var proto strings.Builder
		def := pageDef{}
		for _, name := range names {
			def.Entries = append(def.Entries, pageEntry+name)
			if !native[name] {
				rename[name] = true
				fmt.Fprintf(&proto, "RecompReturn %s%s(CpuState *cpu);\n", pageEntry, name)
			}
		}
		parts := map[string][]string{}
		var order []string
		for ordinal, name := range names {
			file := full.byName[name].File
			body := full.body(name)
			stub := fmt.Sprintf("RecompReturn %s(CpuState *cpu) {\n  return SnesDs_CodeInvoke(cpu, %du, %du);\n}", name, page, ordinal)
			if native[name] {
				if resident.body(name) != body {
					return fmt.Errorf("resident and cold native guards differ for %s", name)
				}
				stub, body, err = nativeFirst(name, body, page, ordinal)
				if err != nil {
					return err
				}
				def.Fallbacks = append(def.Fallbacks, pageEntry+name)
			}
			if _, ok := parts[file]; !ok {
				order = append(order, file)
			}
			parts[file] = append(parts[file], redirect(body, rename, len(scenes) > 0))
			if page < len(plan) {
				stubs[name] = stub
			}
		}
		for i, file := range order {
			stem := fmt.Sprintf("snesds_code_page_%d_%d", page, i)
			outputs[stem+".c"] = full.prefix[file] + proto.String() + strings.Join(parts[file], "\n\n") + "\n"
			def.Objects = append(def.Objects, stem+".o")
		}
		pages = append(pages, def)
	}
	decl := "extern RecompReturn SnesDs_CodeInvoke(CpuState *, unsigned, unsigned);\n"
	if len(native) > 0 {
		decl += "extern RecompReturn SnesDs_CodeInvokeFallback(CpuState *, unsigned, unsigned, uint32);\n"
	}
	// The program calls its pages by number. A name in every source with such
	// calls says which split the numbers are from.
	sum := sha256.New()
	for _, name := range sortedKeys(outputs) {
		fmt.Fprintf(sum, "%s\n%s\n", name, outputs[name])
	}
	for _, name := range sortedKeys(stubs) {
		fmt.Fprintf(sum, "%s\n", stubs[name])
	}
	split := fmt.Sprintf("%s%x", splitName, sum.Sum(nil)[:8])
	for i := range pages {
		pages[i].Split = split
	}
	decl += fmt.Sprintf("__asm__(\".weak %[1]s\\n.set %[1]s, 0\");\n", split)
	// Rebuild each source in one pass, in definition order rather than page order.
	for _, file := range sortedKeys(affected) {
		text := resident.text[file]
		var w strings.Builder
		prev := 0
		for _, e := range resident.entries {
			if e.File != file || !selected[e.Name] {
				continue
			}
			w.WriteString(text[prev:e.Start])
			w.WriteString(stubs[e.Name])
			prev = e.End
		}
		w.WriteString(text[prev:])
		outputs[file] = strings.Replace(w.String(), marker, marker+decl, 1)
	}
	if *routes != "" {
		if err := write(*routes, header); err != nil {
			return err
		}
	}
	for _, name := range sortedKeys(outputs) {
		if err := write(filepath.Join(*out, name), outputs[name]); err != nil {
			return err
		}
	}
	return emitJSON(*manifest, pages)
}
