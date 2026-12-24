package main

import (
	"bytes"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func TestRepeatCosts(t *testing.T) {
	d := t.TempDir()
	put := func(name, text string) string {
		file := filepath.Join(d, name)
		if err := os.WriteFile(file, []byte(text), 0600); err != nil {
			t.Fatal(err)
		}
		return file
	}
	code := put("program.c", "")
	report := put("report.json", `{"Version":1,"Processor":"gsu","build":{"generated_sha256":"e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"},"Repeats":[{"Entry":{"PC":5},"Body":[{},{"Action":"plot"}],"CounterBits":16,"CursorBits":16,"Counter":"R12","Cursor":"R1"}]}`)
	put("profile.csv", "start,end,entries,returns,focus_start,focus_size\n10,12,2,2,72,10\n")
	const header = "tick,arg0,arg1,result,model,irq_model,in0,out0,in1,out1,in2,out2\n"
	rows := fmt.Sprintf("11,90,3,2,80,10,5,5,0,65536,%d,%d\n12,90,1,0,7,0,5,5,0,0,0,0\n", 5<<16|3, 5<<16|2)
	var s repeatSummary
	if err := s.load(report, code); err != nil {
		t.Fatal(err)
	}
	put("spans.csv", header+rows)
	var trace bytes.Buffer
	err := s.measure(d, 90, 72, 10, &trace)
	if err != nil || s.Total.Calls != 2 || s.Total.CreditMiss != 1 || s.Total.Pixels != 1 || s.Total.Partial != 1 || s.Total.Model != 87 || s.Total.IRQModel != 10 || !strings.HasSuffix(trace.String(), "5,3,3,0,2,5,2,1\n5,1,0,0,0,5,0,0\nend,2\n") {
		t.Fatal(err, s.Total, trace.String())
	}
	for _, bad := range []string{"", strings.Replace(rows, "90", "91", 1), strings.Replace(rows, ",5,5,", ",7,5,", 1), strings.Replace(rows, "3,2,80", "3,1,80", 1), strings.Replace(rows, "11,90", "15,90", 1)} {
		put("spans.csv", header+bad)
		s = repeatSummary{}
		if err := s.load(report, code); err != nil {
			t.Fatal(err)
		}
		if err := s.measure(d, 90, 72, 10, &trace); err == nil {
			t.Error(bad)
		}
	}
	if s.load(report, put("program.c", "different")) == nil {
		t.Fatal("wrong program")
	}
}
