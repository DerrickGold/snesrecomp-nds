// Native translation of the IPL byte-upload loop: the branch at $FFD6, then $FFE3-$FFF9.
// Match these opcodes and operands against the mapped ROM before using the fast path.
static const uint8_t kIplUploadLoop[] = {
    0x10, 0x13,
    0xeb, 0xf4, 0xd0, 0xfc, 0x2f, 0x02, 0xab, 0x01,
    0x7e, 0xf4, 0xd0, 0xe7, 0xe4, 0xf5, 0xcb, 0xf4,
    0xd7, 0x00, 0xfc, 0xd0, 0xf3, 0xf0, 0xef,
};
static inline bool Spc7IplMapped(const uint8_t *ram)
{
    return memcmp(ram + 0xffd6u, kIplUploadLoop, 2) == 0 &&
        memcmp(ram + 0xffe3u, kIplUploadLoop + 2, sizeof kIplUploadLoop - 2u) == 0;
}

// Run straight through the parts of the upload loop that cannot write an
// output port. The caller caps the slice at the next queued input write.
ARM7_UPLOAD static unsigned Spc7IplQuiet(Cpu7 *cpu, uint8_t *ram, uint64_t base, unsigned limit)
{
    unsigned cycles = 0;
    switch (cpu->pc) {
    case 0xffd6: goto oldToken;
    case 0xffe3: goto readFirst;
    case 0xffe5: goto waitFirst;
    case 0xffe7: goto enterLoop;
    case 0xffe9: goto incPage;
    case 0xffeb: goto compareToken;
    case 0xffed: goto acceptToken;
    case 0xffef: goto readData;
    case 0xfff3: goto storeData;
    case 0xfff5: goto incY;
    case 0xfff6: goto testWrap;
    case 0xfff8: goto wrapped;
    default: return 0;
    }
#define IPL_AT(address) do { if (cycles >= limit) { cpu->pc = address; return cycles; } } while (0)
oldToken:
    IPL_AT(0xffd6);
    cycles += k_cyc7[0x10];
    if (!(cpu->nv & 0x80u)) {
        cycles += 2u;
        goto compareToken;
    }
    cpu->pc = 0xffd8;  // A new command.
    return cycles;
readFirst:
    IPL_AT(0xffe3);
    cpu->y = cpu->nv = cpu->zv = IoReadAt(0xf4, base + cycles);
    cycles += k_cyc7[0xeb];
waitFirst:
    IPL_AT(0xffe5);
    cycles += k_cyc7[0xd0];
    if (cpu->zv) {
        cycles += 2u;
        goto readFirst;
    }
enterLoop:
    IPL_AT(0xffe7);
    cycles += k_cyc7[0x2f] + 2u;
    goto compareToken;
storeData: {
    const uint16_t address = (uint16_t)((ram[0] | (uint16_t)ram[1] << 8) + cpu->y);
    if ((uint16_t)(address - 0xf0u) < 16u) return 0;
    if (address >= 0xffc0u)
        WriteSlow(address, cpu->a, base + cycles);
    else
        ram[address] = cpu->a;
    cycles += k_cyc7[0xd7];
}
incY:
    IPL_AT(0xfff5);
    ++cpu->y;
    cpu->nv = cpu->zv = cpu->y;
    cycles += k_cyc7[0xfc];
testWrap:
    IPL_AT(0xfff6);
    cycles += k_cyc7[0xd0];
    if (cpu->zv) {
        cycles += 2u;
        goto compareToken;
    }
wrapped:
    IPL_AT(0xfff8);
    cycles += k_cyc7[0xf0];
    if (cpu->zv) {
        cpu->pc = 0xfffa;
        return cycles;
    }
    cycles += 2u;
incPage:
    IPL_AT(0xffe9);
    ++ram[1];
    cpu->nv = cpu->zv = ram[1];
    cycles += k_cyc7[0xab];
compareToken: {
    IPL_AT(0xffeb);
    const uint8_t token = IoReadAt(0xf4, base + cycles);
    cpu->c = cpu->y >= token;
    cpu->nv = cpu->zv = (uint8_t)(cpu->y - token);
    cycles += k_cyc7[0x7e];
}
acceptToken:
    IPL_AT(0xffed);
    cycles += k_cyc7[0xd0];
    if (cpu->zv) {
        cycles += 2u;
        goto oldToken;
    }
readData:
    IPL_AT(0xffef);
    cpu->a = cpu->nv = cpu->zv = IoReadAt(0xf5, base + cycles);
    cpu->pc = 0xfff1;  // The next opcode publishes the acknowledgement.
    return cycles + k_cyc7[0xe4];
#undef IPL_AT
}
