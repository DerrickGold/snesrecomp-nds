// Native translation of the IPL byte-upload loop. Match these opcodes
// and operands against the mapped ROM before using the fast path.
static const uint8_t kIplUploadLoop[] = {
    0x8d, 0x00, 0xe4, 0xf4, 0xd0, 0xfc, 0xe4, 0xf5,
    0xd7, 0x00, 0xcb, 0xf4, 0xfc, 0xd0, 0x02, 0xab,
    0x01, 0x7e, 0xf4, 0xf0, 0xf1, 0x10, 0xfa, 0x2f, 0xdb,
};

// Run straight through the parts of the upload loop that cannot write an
// output port. The caller caps the slice at the next queued input write.
ARM7_UPLOAD static unsigned Spc7IplQuiet(Cpu7 *cpu, uint8_t *ram, uint64_t base, unsigned limit)
{
    unsigned cycles = 0;
    switch (cpu->pc) {
    case 0xffe2: goto movY;
    case 0xffe4: goto readFirst;
    case 0xffe6: goto waitFirst;
    case 0xffe8: goto readData;
    case 0xffea: goto storeData;
    case 0xffee: goto incY;
    case 0xffef: goto testWrap;
    case 0xfff1: goto incPage;
    case 0xfff3: goto compareToken;
    case 0xfff5: goto acceptToken;
    case 0xfff7: goto waitToken;
    case 0xfff9: goto nextBlock;
    default: return 0;
    }
#define IPL_AT(address) do { if (cycles >= limit) { cpu->pc = address; return cycles; } } while (0)
movY:
    cpu->y = cpu->nv = cpu->zv = 0;
    cycles += k_cyc7[0x8d];
readFirst:
    IPL_AT(0xffe4);
    cpu->a = cpu->nv = cpu->zv = IoReadAt(0xf4, base + cycles);
    cycles += k_cyc7[0xe4];
waitFirst:
    IPL_AT(0xffe6);
    cycles += k_cyc7[0xd0];
    if (cpu->zv) {
        cycles += 2u;
        goto readFirst;
    }
readData:
    IPL_AT(0xffe8);
    cpu->a = cpu->nv = cpu->zv = IoReadAt(0xf5, base + cycles);
    cycles += k_cyc7[0xe4];
storeData: {
    IPL_AT(0xffea);
    const uint16_t address = (uint16_t)((ram[0] | (uint16_t)ram[1] << 8) + cpu->y);
    if ((uint16_t)(address - 0xf0u) < 16u) {
        cpu->pc = 0xffea;
        return cycles;
    }
    if (address >= 0xffc0u)
        WriteSlow(address, cpu->a, base + cycles);
    else
        ram[address] = cpu->a;
    cpu->pc = 0xffec;  // The next opcode publishes the acknowledgement.
    return cycles + k_cyc7[0xd7];
}
incY:
    ++cpu->y;
    cpu->nv = cpu->zv = cpu->y;
    cycles += k_cyc7[0xfc];
testWrap:
    IPL_AT(0xffef);
    cycles += k_cyc7[0xd0];
    if (cpu->zv) {
        cycles += 2u;
        goto compareToken;
    }
incPage:
    IPL_AT(0xfff1);
    ++ram[1];
    cpu->nv = cpu->zv = ram[1];
    cycles += k_cyc7[0xab];
compareToken: {
    IPL_AT(0xfff3);
    const uint8_t token = IoReadAt(0xf4, base + cycles);
    cpu->c = cpu->y >= token;
    cpu->nv = cpu->zv = (uint8_t)(cpu->y - token);
    cycles += k_cyc7[0x7e];
}
acceptToken:
    IPL_AT(0xfff5);
    cycles += k_cyc7[0xf0];
    if (!cpu->zv) {
        cycles += 2u;
        goto readData;
    }
waitToken:
    IPL_AT(0xfff7);
    cycles += k_cyc7[0x10];
    if (!(cpu->nv & 0x80u)) {
        cycles += 2u;
        goto compareToken;
    }
nextBlock:
    IPL_AT(0xfff9);
    cpu->pc = 0xffd6;
    return cycles + k_cyc7[0x2f] + 2u;
#undef IPL_AT
}
