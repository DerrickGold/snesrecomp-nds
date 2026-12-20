package main

import (
	"bytes"
	"encoding/binary"
	"strings"
	"testing"
)

func TestAPUReceipts(t *testing.T) {
	// Build bytes by cache line to check the on-device layout as well
	// as the decoder. Zero is a valid timer tick and ring position.
	data := make([]byte, 4096)
	line := func(n int, words ...uint32) {
		for i, v := range words {
			binary.LittleEndian.PutUint32(data[n*32+i*4:], v)
		}
	}
	line(0, 0x31555041, 2, 0, 8, 20, 21, 2, 1)
	line(1, 0, 0x342, 20, 10, 3, 1, 1)
	line(2, 3, 0x342, 21, 11, 4, 1, 2)
	line(64, 0x31555041)
	line(65, 0, 0x342, 0, 33, 42, 56, 59, 31)
	var out, summary bytes.Buffer
	check := func(data []byte, want string) {
		t.Helper()
		out.Reset()
		summary.Reset()
		err := decodeAPUReceipts(data, &out, &summary)
		if want == "" && err != nil || want != "" && (err == nil || !strings.Contains(err.Error(), want)) {
			t.Fatalf("error %v, want %q", err, want)
		}
	}
	check(data, "")
	if !strings.Contains(out.String(), "1,20,0,3,0x42,4294967299,10,0,33,42,56,59,queued|applied|read|match|proven\n2,21,3,3,0x42,4294967300,11,,,,,,pending\n") ||
		!strings.Contains(summary.String(), "reads=1 matches=1 computed=0 packet_requests=1") {
		t.Fatalf("%s%s", summary.String(), out.String())
	}
	check(data[:4095], "4096")
	line(0, 0x31555041, 2, 5, 8, 20, 21, 7)
	check(data, "overflowed")
	if !strings.Contains(summary.String(), "dropped=5") || !strings.Contains(out.String(), "pending") {
		t.Fatal("lost valid prefix")
	}
	line(66, 0, 0x342, 12, 44, 55, 77, 88, 15)
	check(data, "does not match")
	line(66, 3, 0x342, 12, 44, 55, 77, 88, 9)
	check(data, "flags")
	line(0, 0x31555041, 64)
	check(data, "header")
	line(64, 0)
	check(data, "signature")
}
