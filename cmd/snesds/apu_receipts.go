package main

import (
	"bytes"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"os"
	"strconv"
	"strings"
)

// Keep in sync with include/snesds_apu_receipts.h. Each CPU owns half a page.
type apuReceiptPage struct {
	Magic, Count, Dropped, Mask, From, To, Scalar, Packets uint32
	Writes                                                 [63]struct {
		RingEnd, PortValue, Frame, Tick uint32
		Target                          uint64
		Ordinal, Reserved               uint32
	}
	Ready    uint32
	Reserved [7]uint32
	Replies  [63]struct {
		RingEnd, PortValue, QueuedTick, AppliedCycle uint32
		ReadTick, ReadCycle, MatchCycle, Flags       uint32
	}
}

func decodeAPUReceipts(data []byte, out, summary io.Writer) error {
	var p apuReceiptPage
	if len(data) != binary.Size(p) {
		return fmt.Errorf("expected one 4096-byte audio receipt page, got %d bytes", len(data))
	}
	if err := binary.Read(bytes.NewReader(data), binary.LittleEndian, &p); err != nil {
		return err
	}
	if p.Magic != 0x31555041 || p.Ready != p.Magic {
		return errors.New("missing APU1 signature on ARM9 or ARM7 (check dump address and both builds)")
	}
	if p.Count > 63 || p.Scalar != p.Count+p.Dropped || p.From > p.To || p.Mask == 0 || p.Mask > 15 {
		return errors.New("invalid audio receipt header")
	}
	var rows bytes.Buffer
	fmt.Fprintln(&rows, "ticket,frame,ring_end,port,value,target_sample,write_tick9,queued_tick7,applied_spc,read_tick7,read_spc,match_spc,status")
	var reads, matches, computed int
	for i, w := range p.Writes[:p.Count] {
		r := p.Replies[i]
		f := r.Flags
		if w.Ordinal != uint32(i+1) || w.PortValue > 0x3ff || w.Frame < p.From || w.Frame > p.To || p.Mask&(1<<(w.PortValue>>8)) == 0 {
			return fmt.Errorf("invalid ARM9 write for ticket %d", i+1)
		}
		// Flags are published after the corresponding fields. A staged
		// write may have no receipt yet, even with a ready ARM7.
		if f != 0 && (f&1 == 0 || r.RingEnd != w.RingEnd || r.PortValue != w.PortValue) {
			return fmt.Errorf("ARM7 receipt does not match ARM9 ticket %d", i+1)
		}
		if f & ^uint32(511) != 0 || f&4 != 0 && f&2 == 0 || f&8 != 0 && f&4 == 0 || f&16 != 0 && f&8 == 0 {
			return fmt.Errorf("invalid receipt flags %#x for ticket %d", f, i+1)
		}
		var status []string
		for bit, label := range []string{"queued", "applied", "read", "match", "proven", "forced", "replaced", "cleared", "computed"} {
			if f&(1<<bit) != 0 {
				status = append(status, label)
			}
		}
		if f == 0 {
			status = append(status, "pending")
		}
		if f&4 != 0 {
			reads++
		}
		if f&8 != 0 {
			matches++
		}
		if f&256 != 0 {
			computed++
		}
		field := func(flag, value uint32) string {
			if f&flag == 0 {
				return ""
			}
			return strconv.FormatUint(uint64(value), 10)
		}
		fmt.Fprintf(&rows, "%d,%d,%d,%d,0x%02x,%d,%d,%s,%s,%s,%s,%s,%s\n", w.Ordinal, w.Frame, w.RingEnd,
			w.PortValue>>8, byte(w.PortValue), w.Target, w.Tick, field(1, r.QueuedTick), field(2, r.AppliedCycle),
			field(4, r.ReadTick), field(4, r.ReadCycle), field(8, r.MatchCycle), strings.Join(status, "|"))
	}
	fmt.Fprintf(summary, "frames=%d..%d mask=%#x writes=%d recorded=%d dropped=%d reads=%d matches=%d computed=%d packet_requests=%d\n",
		p.From, p.To, p.Mask, p.Scalar, p.Count, p.Dropped, reads, matches, computed, p.Packets)
	if _, err := rows.WriteTo(out); err != nil {
		return err
	}
	if p.Dropped != 0 {
		return errors.New("audio receipt window overflowed, narrow the frame range or port mask")
	}
	return nil
}

func apuReceipts(args []string) error {
	if len(args) != 1 {
		return errors.New("usage: snesds apu-receipts FILE")
	}
	data, err := os.ReadFile(args[0])
	if err != nil {
		return err
	}
	return decodeAPUReceipts(data, os.Stdout, os.Stderr)
}
