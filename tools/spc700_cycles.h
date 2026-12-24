/* SPC700 cycles per opcode, transcribed from public hardware documentation and
 * not from this project's interpreters: the instruction chart at
 * https://wiki.superfamicom.org/spc700-reference, checked against the opcode
 * tables of https://problemkaputt.de/fullsnes.htm. Both agree on every opcode
 * they time. They print "?" for SLEEP and STOP; the 3 used here is from the
 * wiki's command table. Rows are the high digit of the opcode. */
#ifndef SPC700_CYCLES_H
#define SPC700_CYCLES_H

#include <stdint.h>

/* [0]: the branch is not taken, or the opcode is no branch. [1]: taken. */
static const uint8_t k_spc700_cycles[2][256] = {
{
     2,  8,  4,  5,  3,  4,  3,  6,  2,  6,  5,  4,  5,  4,  6,  8,
     2,  8,  4,  5,  4,  5,  5,  6,  5,  5,  6,  5,  2,  2,  4,  6,
     2,  8,  4,  5,  3,  4,  3,  6,  2,  6,  5,  4,  5,  4,  5,  4,
     2,  8,  4,  5,  4,  5,  5,  6,  5,  5,  6,  5,  2,  2,  3,  8,
     2,  8,  4,  5,  3,  4,  3,  6,  2,  6,  4,  4,  5,  4,  6,  6,
     2,  8,  4,  5,  4,  5,  5,  6,  5,  5,  4,  5,  2,  2,  4,  3,
     2,  8,  4,  5,  3,  4,  3,  6,  2,  6,  4,  4,  5,  4,  5,  5,
     2,  8,  4,  5,  4,  5,  5,  6,  5,  5,  5,  5,  2,  2,  3,  6,
     2,  8,  4,  5,  3,  4,  3,  6,  2,  6,  5,  4,  5,  2,  4,  5,
     2,  8,  4,  5,  4,  5,  5,  6,  5,  5,  5,  5,  2,  2, 12,  5,
     3,  8,  4,  5,  3,  4,  3,  6,  2,  6,  4,  4,  5,  2,  4,  4,
     2,  8,  4,  5,  4,  5,  5,  6,  5,  5,  5,  5,  2,  2,  3,  4,
     3,  8,  4,  5,  4,  5,  4,  7,  2,  5,  6,  4,  5,  2,  4,  9,
     2,  8,  4,  5,  5,  6,  6,  7,  4,  5,  5,  5,  2,  2,  6,  3,
     2,  8,  4,  5,  3,  4,  3,  6,  2,  4,  5,  3,  4,  3,  4,  3,
     2,  8,  4,  5,  4,  5,  5,  6,  3,  4,  5,  4,  2,  2,  4,  3,
},
{
     2,  8,  4,  7,  3,  4,  3,  6,  2,  6,  5,  4,  5,  4,  6,  8,
     4,  8,  4,  7,  4,  5,  5,  6,  5,  5,  6,  5,  2,  2,  4,  6,
     2,  8,  4,  7,  3,  4,  3,  6,  2,  6,  5,  4,  5,  4,  7,  4,
     4,  8,  4,  7,  4,  5,  5,  6,  5,  5,  6,  5,  2,  2,  3,  8,
     2,  8,  4,  7,  3,  4,  3,  6,  2,  6,  4,  4,  5,  4,  6,  6,
     4,  8,  4,  7,  4,  5,  5,  6,  5,  5,  4,  5,  2,  2,  4,  3,
     2,  8,  4,  7,  3,  4,  3,  6,  2,  6,  4,  4,  5,  4,  7,  5,
     4,  8,  4,  7,  4,  5,  5,  6,  5,  5,  5,  5,  2,  2,  3,  6,
     2,  8,  4,  7,  3,  4,  3,  6,  2,  6,  5,  4,  5,  2,  4,  5,
     4,  8,  4,  7,  4,  5,  5,  6,  5,  5,  5,  5,  2,  2, 12,  5,
     3,  8,  4,  7,  3,  4,  3,  6,  2,  6,  4,  4,  5,  2,  4,  4,
     4,  8,  4,  7,  4,  5,  5,  6,  5,  5,  5,  5,  2,  2,  3,  4,
     3,  8,  4,  7,  4,  5,  4,  7,  2,  5,  6,  4,  5,  2,  4,  9,
     4,  8,  4,  7,  5,  6,  6,  7,  4,  5,  5,  5,  2,  2,  8,  3,
     2,  8,  4,  7,  3,  4,  3,  6,  2,  4,  5,  3,  4,  3,  4,  3,
     4,  8,  4,  7,  4,  5,  5,  6,  3,  4,  5,  4,  2,  2,  6,  3,
},
};

/* Bytes of a conditional branch, whose last byte is the offset. Otherwise 0. */
static unsigned spc700_branch_bytes(unsigned opcode) {
    if ((opcode & 0x1fu) == 0x10u || opcode == 0xfeu) return 2u;
    if ((opcode & 0x0fu) == 0x03u || opcode == 0x2eu || opcode == 0xdeu ||
        opcode == 0x6eu) return 3u;
    return 0u;
}

#endif
