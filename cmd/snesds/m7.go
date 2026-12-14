package main

import (
	"bufio"
	"bytes"
	"encoding/binary"
	"flag"
	"fmt"
	"image"
	"image/color"
	"image/png"
	"io"
	"math"
	"os"
	"path/filepath"
	"strings"
)

const (
	m7Size      = 64 + 192*24
	m7ProbeSize = 64
	m7Screen    = 256 * 192 * 2
	m7Magic     = "M7DSLOG1"
)

type m7Row struct {
	A, B, C, D int16
	X, Y       int32
	Pixels     [4]uint16
}

type m7Frame struct {
	VBlank, Commit, Flags, Entry, Publish, Exit, DMA, Display uint32
	BG3, First, End, Layout, Errors, Clock, Ticks, Keys       uint32
	Rows                                                      [192]m7Row
}

// Later cartridges append a probe after the original row data. Firmware
// can append to an older card without converting existing captures.
type m7Probe struct {
	Kind, Exmem, Expected, Observed uint32
	Fixed, Split                    [4]uint32
	Held, Late                      [2]uint32
}

const m7ProbeFields = "priority,end_control,expected,observed,end_miss,lines_behind,fixed7,fixed7_misses,fixed9,fixed9_misses,split7,split7_misses,split9,split9_misses,held7,held9,late7,late9"

func (p m7Probe) csv() string {
	priority := 9
	if p.Exmem&0x8000 != 0 {
		priority = 7
	}
	control := ",,,,,"
	if p.Kind == 1 || p.Kind == 2 {
		name, lag := "display", ""
		if p.Kind == 2 {
			name = "window"
			tag := p.Observed >> 8 & 63
			switch tag {
			case 0:
				lag = "unknown"
			case 62:
				lag = "62+"
			case 63:
				lag = "0"
			default:
				lag = fmt.Sprint(tag)
			}
		}
		control = fmt.Sprintf(",%s,%04x,%04x,%t,%s", name, p.Expected, p.Observed, p.Expected != p.Observed, lag)
	}
	return fmt.Sprintf(",%d%s,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d", priority, control,
		p.Fixed[0], p.Fixed[1], p.Fixed[2], p.Fixed[3], p.Split[0], p.Split[1], p.Split[2], p.Split[3],
		p.Held[0], p.Held[1], p.Late[0], p.Late[1])
}

// A card can lose power during an append. Only process blocks with a
// matching footer. A later complete capture can follow an incomplete one.
func m7Decode(data []byte, w, warnings io.Writer, rows bool, images string) error {
	le := binary.LittleEndian
	const prefix = "capture,marker,frames_before,vblank,commit,flags,entry,publish,exit,dma,display,bg3,brightness,first,end,layout,staged_errors,tick,irq_ticks,keys," + m7ProbeFields
	if rows {
		fmt.Fprintln(w, prefix+",line,pa,pb,pc,pd,x,y,pixel0,pixel80,pixel160,pixel240")
	} else {
		fmt.Fprintln(w, prefix+",min_scale,max_scale,zero_rows,overflow_rows,step_mismatches,angle_deg")
	}
	events, skipped := 0, 0
	for len(data) >= 40 {
		i := bytes.Index(data, []byte(m7Magic))
		if i < 0 || len(data)-i < 40 {
			break
		}
		skipped += i
		data = data[i:]
		n, marker, pic := le.Uint32(data[12:]), le.Uint32(data[16:]), le.Uint32(data[28:])
		stride := le.Uint32(data[8:])
		if (stride != m7Size && stride != m7Size+m7ProbeSize) || n == 0 || n > 4096 || (pic != 0 && pic != m7Screen) {
			skipped++
			data = data[1:]
			continue
		}
		end := 32 + int(n)*int(stride)
		footer := end + int(pic)
		if len(data) < footer+8 || string(data[footer:footer+4]) != "M7ND" || le.Uint32(data[footer+4:]) != marker {
			skipped++
			data = data[1:]
			continue
		}
		events++
		if images != "" && pic != 0 {
			file := filepath.Join(images, fmt.Sprintf("capture-%03d.png", events))
			if err := m7Image(file, data[end:footer]); err != nil {
				return err
			}
		}
		r := bytes.NewReader(data[32:end])
		for j := int(n) - 1; j >= 0; j-- {
			var f m7Frame
			if err := binary.Read(r, le, &f); err != nil {
				return err
			}
			if f.First > 192 || f.End > 192 {
				return fmt.Errorf("capture %d: invalid field bounds", events)
			}
			head := fmt.Sprintf("%d,%d,%d,%d,%d,%d,%d,%d,%d,%x,%08x,%04x,%04x,%d,%d,%d,%d,%d,%d,%x", events, marker, j, f.VBlank, f.Commit, f.Flags, f.Entry, f.Publish, f.Exit, f.DMA, f.Display, f.BG3&65535, f.BG3>>16, f.First, f.End, f.Layout, f.Errors, f.Clock, f.Ticks, f.Keys)
			if stride == m7Size {
				head += strings.Repeat(",", strings.Count(m7ProbeFields, ",")+1)
			} else {
				var p m7Probe
				if err := binary.Read(r, le, &p); err != nil {
					return err
				}
				head += p.csv()
			}
			if f.Flags&128 == 0 || f.End <= f.First {
				if !rows {
					fmt.Fprintln(w, head+",,,,,,")
				}
				continue
			}
			zero, overflow, bad := 0, 0, 0
			lo, hi := math.Inf(1), 0.0
			for k := f.First; k < f.End; k++ {
				p := f.Rows[k]
				if rows {
					fmt.Fprintf(w, "%s,%d,%d,%d,%d,%d,%d,%d", head, k, p.A, p.B, p.C, p.D, p.X, p.Y)
					if f.Flags&16 != 0 {
						fmt.Fprintf(w, ",%04x,%04x,%04x,%04x\n", p.Pixels[0], p.Pixels[1], p.Pixels[2], p.Pixels[3])
					} else {
						fmt.Fprintln(w, ",,,,")
					}
					continue
				}
				scale := math.Hypot(float64(p.A), float64(p.C)) / 256
				lo = math.Min(lo, scale)
				hi = math.Max(hi, scale)
				if scale == 0 {
					zero++
				}
				if p.X != p.X<<4>>4 || p.Y != p.Y<<4>>4 {
					overflow++
				}
				// Only the incremental layout has to reach the next origin unaided.
				if f.Flags&2 != 0 && k+1 < f.End {
					q := f.Rows[k+1]
					if ((p.X+int32(p.B)-q.X)|(p.Y+int32(p.D)-q.Y))&0x0fffffff != 0 {
						bad++
					}
				}
			}
			if !rows {
				mid := f.Rows[(f.First+f.End)/2]
				fmt.Fprintf(w, "%s,%.5f,%.5f,%d,%d,%d,%.3f\n", head, lo, hi, zero, overflow, bad, math.Atan2(float64(mid.C), float64(mid.A))*180/math.Pi)
			}
		}
		data = data[footer+8:]
	}
	if events == 0 {
		return fmt.Errorf("no complete Mode 7 captures")
	}
	if skipped+len(data) > 0 {
		fmt.Fprintf(warnings, "Skipped %d bytes outside complete captures\n", skipped+len(data))
	}
	return nil
}

func m7Image(path string, data []byte) error {
	pic := image.NewRGBA(image.Rect(0, 0, 256, 192))
	component := func(v uint16) uint8 { return uint8((v & 31) * 255 / 31) }
	for i := 0; i < 256*192; i++ {
		v := binary.LittleEndian.Uint16(data[i*2:])
		pic.SetRGBA(i%256, i/256, color.RGBA{component(v), component(v >> 5), component(v >> 10), 255})
	}
	f, err := os.OpenFile(path, os.O_WRONLY|os.O_CREATE|os.O_EXCL, 0600)
	if err != nil {
		return err
	}
	err = png.Encode(f, pic)
	if closeErr := f.Close(); err == nil {
		err = closeErr
	}
	return err
}

func m7Report(args []string) error {
	fs := flag.NewFlagSet("m7-report", flag.ContinueOnError)
	rows := fs.Bool("rows", false, "emit per-line coefficients, origins and captured pixels")
	images := fs.String("images", "", "new directory for marker images")
	if err := fs.Parse(args); err != nil {
		return err
	}
	if fs.NArg() != 1 {
		return fmt.Errorf("usage: m7-report [--rows] [--images NEW_DIR] FILE")
	}
	data, err := os.ReadFile(fs.Arg(0))
	if err != nil {
		return err
	}
	if *images != "" {
		if err := os.Mkdir(*images, 0700); err != nil {
			return err
		}
	}
	w := bufio.NewWriter(os.Stdout)
	if err := m7Decode(data, w, os.Stderr, *rows, *images); err != nil {
		return err
	}
	return w.Flush()
}
