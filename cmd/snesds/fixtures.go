package main

import (
	"fmt"
	"os"
	"strings"
)

// The timing ROM is a calibration artifact. Keep the original MT19937 stream,
// including its single-word array seed and little-endian word order.
type fixtureStream struct {
	state [624]uint32
	index int
}

func seededFixture() *fixtureStream {
	r := &fixtureStream{index: 624}
	a := &r.state
	a[0] = 19650218
	for i := 1; i < len(a); i++ {
		x := a[i-1]
		a[i] = 1812433253*(x^(x>>30)) + uint32(i)
	}
	i := 1
	for pass := 0; pass < 2; pass++ {
		for range len(a) - pass {
			x := a[i-1]
			x ^= x >> 30
			if pass == 0 {
				a[i] = (a[i] ^ (x * 1664525)) + 1211
			} else {
				a[i] = (a[i] ^ (x * 1566083941)) - uint32(i)
			}
			i++
			if i == len(a) {
				a[0] = a[len(a)-1]
				i = 1
			}
		}
	}
	a[0] = 1 << 31
	return r
}

func (r *fixtureStream) next() uint32 {
	a := &r.state
	if r.index == len(a) {
		for i := range a {
			x := a[i]&0x80000000 | a[(i+1)%624]&0x7fffffff
			a[i] = a[(i+397)%624] ^ (x >> 1)
			if x&1 == 1 {
				a[i] ^= 0x9908b0df
			}
		}
		r.index = 0
	}
	x := a[r.index]
	r.index++
	x ^= x >> 11
	x ^= x << 7 & 0x9d2c5680
	x ^= x << 15 & 0xefc60000
	return x ^ (x >> 18)
}

func pad(data []byte, alignment int) []byte {
	return append(data, make([]byte, (-len(data))&(alignment-1))...)
}

// Encode literal bytes followed by distance-256 copies for the BIOS LZ10 test.
func timingPair(r *fixtureStream, size, prefix int) ([]byte, []byte) {
	raw := make([]byte, size)
	for i := 0; i < prefix; i += 4 {
		le.PutUint32(raw[i:], r.next())
	}
	for i := prefix; i < size; i++ {
		raw[i] = raw[i-256]
	}
	packed := le.AppendUint32(nil, uint32(size<<8|0x10))
	for i := 0; i < size; {
		flag := len(packed)
		packed = append(packed, 0)
		for bit := 7; bit >= 0 && i < size; bit-- {
			n := min(18, size-i)
			if i < prefix || n < 3 {
				packed = append(packed, raw[i])
				i++
				continue
			}
			packed[flag] |= 1 << bit
			packed = append(packed, byte(n-3)<<4, 255)
			i += n
		}
	}
	return raw, pad(packed, 4)
}

func fixtureData() ([]byte, string) {
	var data []byte
	var rows strings.Builder
	r := seededFixture()
	for _, size := range []int{4096, 24576} {
		for _, ratio := range []int{1, 4, 7} {
			raw, packed := timingPair(r, size, size*ratio/8)
			fmt.Fprintf(&rows, "    {%d, %d, %d},\n", len(data), size, len(packed))
			data = pad(append(append(data, raw...), packed...), 512)
		}
	}
	return data, rows.String()
}

func fixtures(args []string) error {
	if len(args) != 0 {
		return fmt.Errorf("fixtures takes no arguments")
	}
	if err := os.Mkdir("nitro", 0755); err != nil {
		return err
	}
	data, rows := fixtureData()
	if err := os.WriteFile("nitro/timing.bin", data, 0644); err != nil {
		return err
	}
	return write("pairs.inc", rows)
}
