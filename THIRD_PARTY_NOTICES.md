# Third-party notices

The [MIT license](LICENSE) covers original platform work. The following files and dependencies retain their own terms.

## BlocksDS

The linker configuration is adapted from [BlocksDS SDK `sys/crts`](https://github.com/blocksds/sdk/tree/master/sys/crts). The modifications select retail or expanded linker layouts and place ARM7 code, audio and the local wait loop.

- [`arm7/arm7.ld`](arm7/arm7.ld) retains the Free Software Foundation copying notice and the upstream `MPL-2.0 AND FSFAP` identifier.
- [`arm9/ds_arm9_4mb.mem`](arm9/ds_arm9_4mb.mem) and [`arm9/ds_arm9_32mb.mem`](arm9/ds_arm9_32mb.mem) derive from `ds_arm9.mem` under the [Mozilla Public License 2.0](licenses/MPL-2.0.txt).
- The two `arm9/*.specs` files adapt `ds_arm9.specs` to select the platform memory maps. The SDK's [zlib notice](licenses/BlocksDS-zlib.txt) credits Antonio Niño Díaz.

The rest of the toolchain, including libnds and ndstool, is supplied by the developer's BlocksDS installation.

## Portable runtime

The build uses the [snesrecomp-go runtime](https://github.com/DerrickGold/snesrecomp-go/tree/695cd165f2b5305a18440e6f5246403eac9e57e8/runtime) from a separate checkout. Its [notice](https://github.com/DerrickGold/snesrecomp-go/blob/695cd165f2b5305a18440e6f5246403eac9e57e8/runtime/NOTICE.md) and [provenance](https://github.com/DerrickGold/snesrecomp-go/blob/695cd165f2b5305a18440e6f5246403eac9e57e8/runtime/PROVENANCE.md) identify the audio and cartridge implementations and their credits. The portable S-DSP and DSP-1 implementations include work by Eric Tomasso under the [Snaggletooth MIT license](licenses/Snaggletooth-LICENSE.txt). Keep the relevant notices with distributions that include those components.

## Optional melonDS patches

[`patches/melonDS/*.patch`](patches/melonDS/README.md) contains modifications to [melonDS](https://github.com/melonDS-emu/melonDS/tree/8818c4fe2c48790c94bf84d49e91bbd82efe5ebc), copyright the melonDS team and contributors. The patches are provided under the [GNU General Public License version 3](licenses/GPL-3.0.txt) or later. Apply them to a separate emulator checkout. They are outside the DS cartridge build.
