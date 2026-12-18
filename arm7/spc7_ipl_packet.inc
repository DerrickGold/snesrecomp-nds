// Match the steady part of a verified IPL transfer. The previous ACK
// retired, Y is about to advance (or just did), and exactly two writes
// become visible on the same sample. The loop cannot observe a different
// value until its CMP Y,$F4 starts strictly after that sample. No state
// changes until we have proved the entire transaction fits in this grant.
ARM7_UPLOAD static bool TryIplByte(PacketClock *clock, SrApuPacketRequest *state,
                                uint8_t token, uint8_t next, SrApuPacketTiming *timing)
{
    if (!s_rom_readable || !s_live_ports || s_swap.on || s_cpu.p || s_cpu.stopped ||
        !token || s_out[0] != token - 1u || s_in[0] != s_out[0] || s_port_echoes[0] ||
        s_qt - s_qh != 2 || s_next_op - s_now > k_cyc7[0xcb] ||
        clock->phase_step != (16u * SR_APU_PACKET_PHASE_UNIT) / 7u ||
        (!clock->elapsed ? (clock->first_cycles < 2 || clock->first_cycles > 3 ||
                            clock->phase_after_first >= SR_APU_PACKET_PHASE_UNIT)
                         : clock->phase >= SR_APU_PACKET_PHASE_UNIT))
        return false;

    unsigned cmp = (unsigned)(s_next_op - s_now);
    if (s_cpu.pc == 0xffee && s_cpu.y == token - 1u) {
        cmp += k_cyc7[0xfc];  // INC Y
    } else if (s_cpu.pc != 0xffef || s_cpu.y != token || !s_cpu.zv) {
        return false;
    }
    cmp += k_cyc7[0xd0] + 2; // BNE, no page rollover
    const PortWrite7 *data = &s_q[s_qh & (PORTQ - 1u)];
    const PortWrite7 *index = &s_q[(s_qh + 1u) & (PORTQ - 1u)];
    const uint64_t delay = index->visible_after - s_now;
    if (data->port != 1 || index->port != 0 || index->val != token ||
        data->visible_after != index->visible_after || delay > 256)
        return false;
    const uint16_t address = (uint16_t)((s_ram[0] | (uint16_t)s_ram[1] << 8) + token);
    if (address < 0x100u || address >= 0xffc0u) return false;

    // Until the new index is visible each CMP sees Y-1. BEQ falls
    // through and BPL retries. The first success takes BEQ, loads the
    // data byte and stores it before the ACK at $FFEC.
    const unsigned retry = k_cyc7[0x7e] + k_cyc7[0xf0] + k_cyc7[0x10] + 2;
    if (cmp <= delay) cmp += (1u + ((unsigned)delay - cmp) / retry) * retry;
    const unsigned load = cmp + k_cyc7[0x7e] + k_cyc7[0xf0] + 2;
    const unsigned ack = load + k_cyc7[0xe4] + k_cyc7[0xd7];

    // Find the first poll strictly after ACK. Each beat advances 2 or 3
    // cycles, so a <=256-cycle queue delay cannot exhaust the 256 polls.
    // Both the poll and the data beat finish before the branch after INC Y.
    uint64_t phase;
    unsigned polls = (ack * 7u >> 4) + 1u;
    while (PacketSpan(clock, polls - 1u, &phase) > ack) --polls;
    while (PacketSpan(clock, polls, &phase) <= ack) ++polls;
    const unsigned end = PacketSpan(clock, polls + 1u, &phase);

    // Old reads have no pending echo. Delivering a changed index forgets
    // all evidence of earlier F4 reads. Retain the successful reads and
    // ACK through the real port logic, including any other live ports.
    DrainPorts(s_now + cmp);
    (void)IoReadAt(0xf4, s_now + cmp);
    const uint8_t payload = IoReadAt(0xf5, s_now + load);
    s_ram[address] = payload;
    WriteSlow(0xf4, token, s_now + ack);
    ObservePorts(1u);
    s_cpu.c = 1;
    s_cpu.y = token;
    s_cpu.a = s_cpu.nv = s_cpu.zv = payload;
    s_cpu.pc = 0xffee;
    s_next_op = s_now + ack + k_cyc7[0xcb];
    s_now += end;
    if (s_next_op < s_now) {
        s_cpu.nv = s_cpu.zv = ++s_cpu.y;
        s_cpu.pc = 0xffef;
        s_next_op += k_cyc7[0xfc];
    }
    clock->phase = phase;
    clock->elapsed += end;
    timing->polls = polls;
    timing->token_cycle = timing->data_cycle = clock->elapsed;

    // The ACK consumed both ports and drained the queue. Neither write
    // requires a dwell, and the two outputs share a single bus beat.
    const uint64_t sample = state->sample_clock + ((state->dsp_slot + clock->elapsed) >> 5);
    const uint64_t target = sample > state->port_clock ? sample : state->port_clock;
    timing->target[0] = timing->target[1] = target;
    state->last_target[0] = state->last_target[1] = state->port_clock = target;
    state->valid_mask |= 3u;
    ++token;
    state->last_values = (state->last_values & ~0xffffu) | ((uint32_t)next << 8) | token;
    PushPort(1, next, target);
    PushPort(0, token, target);
    return true;
}
