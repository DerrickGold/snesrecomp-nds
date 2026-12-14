package main

import (
	"bytes"
	"encoding/csv"
	"strings"
	"testing"
)

func TestVideoTiming(t *testing.T) {
	dir := t.TempDir()
	ref := put(t, dir, "ref.csv", `# snesds-timing-v1,hz,1000000,rows,5
video_scatter_cpu,32,0,64,32,1208209,0
video_scatter_cpu,32,1,128,32,1208210,0
video_scatter_cpu,32,2,900,32,1208002,0
video_scatter_cpu,32,3,100,32,1208210,1
video_scatter_cpu,32,0,16,32,2016017,0
# end
`)
	dev := put(t, dir, "dev.csv", `# snesds-timing-v1,hz,2000000,rows,2
video_scatter_cpu,32,0,384,32,1208210,0
video_scatter_cpu,32,0,100,32,2016192,0
# end
`)
	var b bytes.Buffer
	if err := videoReport(&b, []string{ref, dev}); err != nil {
		t.Fatal(err)
	}
	rows, err := csv.NewReader(&b).ReadAll()
	if err != nil || len(rows) != 3 {
		t.Fatal(err, rows)
	}
	// Blank trial medians are 96 and 192 us per batch. Display trials
	// must stay separate even if all the device samples crossed VBlank.
	if strings.Join(rows[1], ",") != "video_scatter_cpu,blank,32,32,2,2,2.0,3.0,4.0,10.173,1,0,6.0,6.0,6.0,5.086,3.0,2.0" ||
		rows[2][1] != "draw" || rows[2][7] != "0.5" || rows[2][10] != "0" || rows[2][11] != "1" || rows[2][17] != "" {
		t.Fatal(rows)
	}
	b.Reset()
	if err := videoReport(&b, []string{ref}); err != nil {
		t.Fatal(err)
	}
	if !strings.Contains(b.String(), "blank,32,32,2,2,2.0,3.0,4.0,10.173") {
		t.Fatal(b.String())
	}
}

func TestVideoGuards(t *testing.T) {
	dir := t.TempDir()
	for i, text := range []string{
		"refresh,0,0,1,1,1,0\nrefresh,0,1,1,1,1,0",
		"video_map_cpu,8,0,5,1,1208209,0\nvideo_map_cpu,8,0,5,1,1208210,0",
		"video_map_cpu,8,0,5,1,6208209,0\nvideo_map_cpu,8,1,5,1,1208210,0",
	} {
		p := put(t, dir, "probe.csv", "# snesds-timing-v1,hz,1000000,rows,2\n"+text+"\n# end\n")
		if _, err := videoSamples(p); err == nil {
			t.Fatalf("accepted case %d", i)
		}
	}
	for _, args := range [][]string{{"--video", "--summary", "file"}, {"--video"}, {"--scan", "x", "y"}} {
		if compare(args) == nil {
			t.Fatalf("accepted %v", args)
		}
	}
}

func TestScanSelectsLastCompleteReport(t *testing.T) {
	text := `# snesds-timing-v1,hz,1000000,rows,1
# scan-v3,test,trial,flags
# scan,scan_repeat,2,4
scan_repeat,0,2,5,512,199199,1
# end
# snesds-timing-v1,hz,1000000,rows,1
# scan-v3,test,trial,flags
# scan,scan_repeat,3,0
`
	dir := t.TempDir()
	var b bytes.Buffer
	if err := scanReport(&b, put(t, dir, "probe.csv", text)); err != nil {
		t.Fatal(err)
	}
	if b.String() != "test,trial,flags\r\nscan_repeat,2,4\r\n" {
		t.Fatal(b.String())
	}
	if scanReport(&b, put(t, dir, "bad.csv", strings.Replace(text, "# scan,scan_repeat,2", "# scan,scan_repeat,5", 1))) == nil {
		t.Fatal("accepted mismatched details")
	}
}
