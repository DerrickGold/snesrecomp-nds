#ifndef SPC7_IPL_COMPUTED
#define SPC7_IPL_COMPUTED(bytes) ((void)0)
#endif

// Port evidence in three words for the computed upload: the reads and acknowledgements
// as port masks, and the transactions (bits 0-15) and echoes (bits 16-31), four bits a port.
static inline __attribute__((always_inline)) uint32_t PortsBy4(uint32_t mask)
{
    return (mask & 1u) | (mask & 2u) << 3 | (mask & 4u) << 6 | (mask & 8u) << 9;
}

// Bytes of an upload to the IPL loop from byte `first` on, computed instead of
// interpreted: each from the wait for the echo of the current token to the writes of the
// next byte and token. Only the steady state qualifies, with the SPC700 between the echo
// and the compare at $FFF3, the token not yet visible, and exactly the pending data and
// token in the port queue. It stops before the first byte that leaves it, which the caller
// then runs as before, and returns how many it did. Both ways give the same cycles, ARAM,
// registers, ports and port evidence: tools/spc7_transfer_test.c compares them.
// Outside IWRAM every load and store also costs a nonsequential fetch, so the machine stays
// in locals, with times as 32-bit offsets from the start.
#if defined(__GNUC__) && !defined(__clang__)
__attribute__((optimize("Os")))
#endif
ARM7_UPLOAD static unsigned IplBytes(SrApuPacketRequest *state,
    PacketClock *clock, uint8_t token, unsigned first, SrApuPacketReply *reply)
{
    // A scalar store to CONTROL can unmap the IPL between bytes of the same
    // packet. Only ordinary RAM writes are allowed inside the computed run.
    if (!s_rom_readable || !s_live_ports || s_swap.on || s_cpu.p || s_cpu.stopped || s_port_echoes[0] ||
        s_out[0] == token || s_qt - s_qh != 2u)
        return 0;
    const PortWrite7 *q1 = &s_q[s_qh & (PORTQ - 1u)];
    const PortWrite7 *q0 = &s_q[(s_qh + 1u) & (PORTQ - 1u)];
    if (q1->port != 1u || q0->port != 0u || q0->val != token || q1->visible_after != q0->visible_after)
        return 0;
    const uint64_t base = s_now;
    const uint64_t span = 1u << 30;
    if (s_next_op - base >= span || q0->visible_after + span - base >= 2u * span)
        return 0;
    uint32_t ports = 0;  // transactions and echoes
    for (unsigned p = 0; p < 4; ++p) {
        if ((s_port_transactions[p] | s_port_echoes[p]) > 15u) return 0;
        ports |= (uint32_t)s_port_transactions[p] << (4u * p) | (uint32_t)s_port_echoes[p] << (16u + 4u * p);
    }
    uint32_t reads = s_port_reads, ack = s_port_ack;
    if ((reads | ack) > 15u) return 0;

    int32_t visible = (int32_t)(q0->visible_after - base), visible1 = visible;
    int32_t t = (int32_t)(s_next_op - base), now = 0, io = 0;
    uint32_t data = q1->val, in0 = s_in[0], in1 = s_in[1], out0 = s_out[0];
    uint32_t y = s_cpu.y, page = s_ram[1], a = s_cpu.a, c = s_cpu.c, zv = s_cpu.zv, nv = s_cpu.nv;
    uint32_t pc = s_cpu.pc;
    const uint32_t low = s_ram[0];
    uint64_t phase = clock->phase;
    uint32_t elapsed = clock->elapsed;
    const uint64_t step = clock->phase_step;
    uint64_t port_clock = state->port_clock, last1 = state->last_target[1], last0 = state->last_target[0];
    uint32_t valid = state->valid_mask, values = state->last_values;
    const unsigned turn = k_cyc7[0x7e] + k_cyc7[0xf0] + k_cyc7[0x10] + 2u;
    unsigned done = 0;

    for (unsigned i = first; i < state->count; ++i) {
        if (visible1 != visible || now >= (int32_t)(span / 2u)) break;
        // To the compare at $FFF3. Nothing on the way reads a port.
        uint32_t ty = y, tpage = page, tz = zv, tn = nv;
        int32_t tt = t;
        switch (pc) {
        case 0xffee:  // INC Y
            tz = tn = ty = (ty + 1u) & 0xffu;
            tt += k_cyc7[0xfc];
            /* fall through */
        case 0xffef:  // BNE, to INC $01 when Y wrapped
            tt += k_cyc7[0xd0];
            if (tz) {
                tt += 2;
                break;
            }
            /* fall through */
        case 0xfff1:
            tz = tn = tpage = (tpage + 1u) & 0xffu;
            tt += k_cyc7[0xab];
            break;
        case 0xfff5:  // BEQ, not taken
            if (!tz) goto stop;
            tt += k_cyc7[0xf0];
            /* fall through */
        case 0xfff7:  // BPL, taken
            if (tn & 0x80u) goto stop;
            tt += k_cyc7[0x10] + 2;
            break;
        case 0xfff3:
            break;
        default:
            goto stop;
        }

        // The compare reads the old token up to `visible`, once a turn of the loop, and
        // accepts the new one after it. Then MOV A,$F5, MOV [$00]+Y,A and the echo.
        const uint32_t behind = (ty - in0) & 0xffu;
        if (ty != token || !behind || (behind & 0x80u)) goto stop;
        unsigned spins = 0;
        if (tt <= visible) {
            if (visible - tt >= 0x10000) goto stop;
            spins = (unsigned)(visible - tt) / turn + 1u;
        }
        const uint32_t address = ((low | tpage << 8) + ty) & 0xffffu;
        if (address < 2u || address - 0xf0u < 16u || address >= 0xffc0u) goto stop;
        const int32_t echo = tt + (int32_t)(spins * turn) +
            k_cyc7[0x7e] + k_cyc7[0xf0] + 2 + k_cyc7[0xe4] + k_cyc7[0xd7];

        // The CPU polls until a poll ends after the echo, then takes one beat to write.
        uint64_t bphase = phase;
        uint32_t belapsed = elapsed;
        int32_t tnow = now;
        unsigned polls = 1;
        if (!belapsed) {  // the first beat of the packet
            belapsed = clock->first_cycles;
            bphase = clock->phase_after_first;
            tnow += (int32_t)belapsed;
        } else {
            bphase += step;
            const uint32_t cycles = (uint32_t)(bphase >> SR_APU_PACKET_PHASE_BITS);
            bphase &= SR_APU_PACKET_PHASE_UNIT - 1u;
            belapsed += cycles;
            tnow += (int32_t)cycles;
        }
        if (!belapsed) goto stop;
        if (tnow <= echo) {
            // m more beats take floor((bphase + m * step) / 2^51) cycles. Find the
            // fewest that end after the echo, from the guess of 16/7 cycles a beat.
            const uint32_t gap = (uint32_t)(echo - tnow);
            // A poll can wait 256 beats: the cap keeps m * step inside 64 bits.
            uint32_t m = ((gap + 1u) * 7u) >> 4;
            if (m > 256u) m = 256u;
            uint64_t sum = bphase + (uint64_t)m * step;
            if ((uint32_t)(sum >> SR_APU_PACKET_PHASE_BITS) > gap) {
                while (m && (uint32_t)((sum - step) >> SR_APU_PACKET_PHASE_BITS) > gap) {
                    sum -= step;
                    --m;
                }
            } else {
                do {
                    sum += step;
                    ++m;
                } while (m <= 256u && (uint32_t)(sum >> SR_APU_PACKET_PHASE_BITS) <= gap);
            }
            polls += m;
            if (polls > 256u) goto stop;
            const uint32_t cycles = (uint32_t)(sum >> SR_APU_PACKET_PHASE_BITS);
            bphase = sum & (SR_APU_PACKET_PHASE_UNIT - 1u);
            belapsed += cycles;
            tnow += (int32_t)cycles;
        }
        {
            bphase += step;
            const uint32_t cycles = (uint32_t)(bphase >> SR_APU_PACKET_PHASE_BITS);
            bphase &= SR_APU_PACKET_PHASE_UNIT - 1u;
            belapsed += cycles;
            tnow += (int32_t)cycles;
        }

        // Meanwhile the SPC700 goes on: INC Y, BNE, INC $01 when Y wrapped, then the
        // compare with the token it accepted. It runs what starts before the end of the beat.
        uint32_t y2 = ty, page2 = tpage, c2 = 1u, z2 = data, n2 = data;
        uint32_t pc2 = 0xffee;
        int32_t at = echo + k_cyc7[0xcb], io2 = echo;
        bool reread = false;
        while (at < tnow) {
            if (at - echo > 64) goto stop;
            switch (pc2) {
            case 0xffee:
                z2 = n2 = y2 = (y2 + 1u) & 0xffu;
                at += k_cyc7[0xfc];
                pc2 = 0xffef;
                break;
            case 0xffef:
                at += k_cyc7[0xd0];
                if (z2) {
                    at += 2;
                    pc2 = 0xfff3;
                } else {
                    pc2 = 0xfff1;
                }
                break;
            case 0xfff1:
                z2 = n2 = page2 = (page2 + 1u) & 0xffu;
                at += k_cyc7[0xab];
                pc2 = 0xfff3;
                break;
            case 0xfff3:
                io2 = at;
                reread = true;
                c2 = y2 >= token;
                z2 = n2 = (y2 - token) & 0xffu;
                at += k_cyc7[0x7e];
                pc2 = 0xfff5;
                break;
            case 0xfff5:
                if (!z2) goto stop;
                at += k_cyc7[0xf0];
                pc2 = 0xfff7;
                break;
            default:
                if (n2 & 0x80u) goto stop;
                at += k_cyc7[0x10] + 2;
                pc2 = 0xfff3;
                break;
            }
        }

        // The byte goes through. Its port evidence follows the interpreter's order: reads
        // before the token, the token and data arriving, the compare, MOV A,$F5, the echo,
        // a compare after it, and the poll that sees the echo.
        if (spins) {
            reads |= 1u;
            ports |= PortsBy4(reads);
        }
        if (in1 != data) {
            reads &= ~2u;
            ack &= ~2u;
            ports &= ~(0x22222222u | 0xf0u);
        }
        in1 = data;
        reads &= ~1u;  // the token always changes
        ack &= ~1u;
        ports &= ~(0x11111111u | 0xfu);
        in0 = token;
        reads |= 1u;
        ports |= PortsBy4(reads);
        reads |= 2u;
        ports |= PortsBy4(reads) << 1;
        s_ram[address] = (uint8_t)data;
        a = data;
        out0 = ty;
        {
            const uint32_t trans0 = ports & 0xfu;
            ports &= ~0x000f000fu;
            if (reads & 1u) ports |= trans0 << 16 | 1u;
        }
        if (reread) ports |= PortsBy4(reads);
        ack |= (ports >> 16) & 0xfu;
        ports &= ~0x000f0000u;
        y = y2;
        page = page2;
        c = c2;
        zv = z2;
        nv = n2;
        pc = pc2;
        t = at;
        io = io2;
        now = tnow;
        phase = bphase;
        elapsed = belapsed;

        // The writes of the next byte and token, as PacketWrite and PushPort make them.
        // The queue is empty when port 1 is written and holds only that when port 0 is.
        SrApuPacketTiming *timing = &reply->packets[i];
        timing->polls = polls;
        timing->data_cycle = timing->token_cycle = elapsed;
        const uint64_t sample = state->sample_clock + ((state->dsp_slot + elapsed) >> 5);
        const uint32_t value = (uint8_t)state->words[i], next = (token + 1u) & 0xffu;
        const bool hold1 = (valid & 2u) && value != ((values >> 8) & 0xffu) && !(ack & 2u);
        last1 = port_clock = sr_apu_port_deadline(sample, port_clock, last1, hold1,
                                                  state->minimum_dwell, state->maximum_lead);
        valid |= 2u;
        values = (values & ~0xff00u) | value << 8;
        const bool hold0 = (valid & 1u) && next != (values & 0xffu) && !(ack & 1u);
        last0 = port_clock = sr_apu_port_deadline(sample, port_clock, last0, hold0,
                                                  state->minimum_dwell, state->maximum_lead);
        valid |= 1u;
        values = (values & ~0xffu) | next;
        timing->target[1] = last1;
        timing->target[0] = last0;
        const uint64_t slot = (base + (uint32_t)now + 31u) & ~(uint64_t)31u;
        visible1 = (int32_t)((last1 << 5 > slot ? last1 << 5 : slot) - base);
        visible = (int32_t)((last0 << 5 > slot ? last0 << 5 : slot) - base);
        data = value;
        token = (uint8_t)next;
        ++done;
    }

stop:
    if (!done) return 0;
#if SNESDS_APU_RECEIPTS
    // Computed uploads bypass the latch callbacks. Never attribute their
    // reads to a previous command or invent per-byte timestamps.
    CloseLatch(0, SNESDS_RECEIPT_COMPUTED);
    CloseLatch(1, SNESDS_RECEIPT_COMPUTED);
    if (q0->ticket) Receipt(q0->ticket)->flags |= SNESDS_RECEIPT_COMPUTED;
    if (q1->ticket) Receipt(q1->ticket)->flags |= SNESDS_RECEIPT_COMPUTED;
#endif
    s_in[0] = (uint8_t)in0;
    s_in[1] = (uint8_t)in1;
    s_out[0] = (uint8_t)out0;
    s_ram[0xf4] = (uint8_t)out0;
    s_port_reads = (uint8_t)reads;
    s_port_ack = (uint8_t)ack;
    for (unsigned p = 0; p < 4; ++p) {
        s_port_transactions[p] = (uint8_t)((ports >> (4u * p)) & 0xfu);
        s_port_echoes[p] = (uint8_t)((ports >> (16u + 4u * p)) & 0xfu);
    }
    s_cpu.pc = pc;
    s_cpu.a = (uint8_t)a;
    s_cpu.y = (uint8_t)y;
    s_cpu.c = (uint8_t)c;
    s_cpu.zv = (uint8_t)zv;
    s_cpu.nv = (uint8_t)nv;
    s_ram[1] = (uint8_t)page;
    s_next_op = base + (uint32_t)t;
    s_now = base + (uint32_t)now;
    s_t = base + (uint32_t)io;
    clock->phase = phase;
    clock->elapsed = elapsed;
    state->port_clock = port_clock;
    state->last_target[1] = last1;
    state->last_target[0] = last0;
    state->valid_mask = valid;
    state->last_values = values;
    // The queue as PushPort leaves it: the earlier entries were applied, these two wait.
    s_qh += 2u * done;
    s_qt += 2u * done;
    PortWrite7 *w = &s_q[(s_qt - 2u) & (PORTQ - 1u)];
    w->visible_after = base + (uint32_t)visible1;
    w->port = 1u;
    w->val = (uint8_t)data;
    w->number = 0;
#if SNESDS_APU_RECEIPTS
    w->ticket = 0;
#endif
    w = &s_q[(s_qt - 1u) & (PORTQ - 1u)];
    w->visible_after = base + (uint32_t)visible;
    w->port = 0u;
    w->val = token;
    w->number = 0;
#if SNESDS_APU_RECEIPTS
    w->ticket = 0;
#endif
    return done;
}
