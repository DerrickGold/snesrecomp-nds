#!/usr/bin/env python3
"""Set the run of an SA-1 smoke cartridge (arm9/sa1/sa1_main.c) without rebuilding it.

    sa1_options.py IN.nds OUT.nds [--mode N] [--slice N] [--route N] [--frames N] [--digest 0|1] [--present 0|1] [--off 0|1] [--variants N]

Mode is a sum of: 1 parked waits, 2 compiled programs, 4 windows, 8 waits kept over returns,
16 digest of every access, 32 no decoding of ROM beyond the tables of the stepper, 64 the scheduler
refreshes the console's memory by itself (compiled programs, a runtime with the clock per block)."""
import argparse
import struct
import sys

MAGIC = struct.pack('<II', 0x53413152, 0x554e4f50)
FIELDS = ('mode', 'slice', 'route', 'frames', 'digest', 'present', 'off', 'variants')


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('source')
    parser.add_argument('output')
    for name in FIELDS:
        parser.add_argument('--' + name, type=lambda v: int(v, 0))
    args = parser.parse_args()
    data = bytearray(open(args.source, 'rb').read())
    at = data.find(MAGIC)
    if at < 0 or data.find(MAGIC, at + 1) >= 0:
        sys.exit('sa1_options: the cartridge must hold the options block exactly once')
    values = list(struct.unpack_from('<8I', data, at + 8))
    for i, name in enumerate(FIELDS):
        if getattr(args, name) is not None:
            values[i] = getattr(args, name)
    struct.pack_into('<8I', data, at + 8, *values)
    open(args.output, 'wb').write(data)
    print(' '.join(f'{n}={v}' for n, v in zip(FIELDS, values)))


if __name__ == '__main__':
    main()
