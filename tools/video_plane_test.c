// Host tests for the renderer's actual fixed-colour priority planner.
#include <assert.h>
#include <stdio.h>
#include <string.h>

#define SNESDS_VIDEO_MODE2 1
#define PPU_mode(r) ((r)->bgmode & 7u)
#define PPU_forcedBlank(r) ((r)->inidisp & 0x80u)
#include "../arm9/video_plane.h"

static const uint8_t source[] = {0, 0, 2};
static const bool both[3][2] = {{true, true}, {true, true}};
static const FrameRegs add = {
    .bgmode = 2, .screenEnabled = {0x13}, .cgadsub = 0x23,
    .fixedColor = 31, .window_h = 0xff0000ffu
};

static void rejected(const FrameRegs *regs, int bg, Layering layers,
                     bool has3d, const bool present[3][2])
{
    const Layering before = layers;
    FixedPlane p = PlanFixedPlane(regs, source, 3, bg, true, has3d, &layers, present);
    assert(!p.first && !p.mode2 && !memcmp(&layers, &before, sizeof layers));
}

int main(void)
{
    FrameRegs r[] = {add, {0}, add};
    Layering layers = {.bg = {{2, 0}, {3, 1}}, .obj = {3, 2, 1, 0},
                       .low_layer = {0, 1}, .layer3d = -1};
    // No spare plane, incompatible object math, layer mask on a different
    // row, and an empty BG1 replaced by 3D must all leave priorities intact.
    rejected(r, -1, layers, false, both);
    r[2].cgadsub ^= 0x10;
    rejected(r, 3, layers, false, both);
    r[2] = add;
    r[2].window_h = 0;
    for (unsigned l = 0; l < 5; ++l) {
        if (!(0x13u & (1u << l))) continue;
        r[2].screenWindowed[0] = 1u << l;
        r[2].layer_window_select = 2u << (4u * l);
        rejected(r, 3, layers, false, both);
    }
    r[2] = add;
    const bool empty[3][2] = {{false, false}, {true, false}};
    rejected(r, 3, layers, true, empty);

    // DS 2, 1, 0 would need three distinct priority levels behind the
    // plane. None of the attempted changes may reach the final image.
    const bool low[3][2] = {{true, false}, {false, true}};
    layers = (Layering){.bg = {{0, 0}, {0, 1}}, .low_layer = {0, -1}, .layer3d = 2};
    rejected(r, 3, layers, true, low);

    // BG1 low on DS 2, then 3D on DS 0, then BG2 on DS 1.
    layers.bg[1][1] = 3;
    r[2].window_h = 0x2050;
    r[2].fixedColor = 17;
    FixedPlane p = PlanFixedPlane(r, source, 3, 3, true, true, &layers, low);
    assert(p.mode2 && p.moves && p.first == r);
    assert(layers.bg[0][0] == 2 && layers.layer3d == 3 && layers.bg[1][1] == 3);

    // A mixed frame may still use the original Mode 1 plane, in either
    // order. Mode 2 must never enable a plane it did not reserve.
    layers = (Layering){.low_layer = {-1, -1}, .layer3d = -1};
    for (int row = 0; row <= 2; row += 2) {
        r[0] = r[2] = add;
        r[row].bgmode = 1;
        p = PlanFixedPlane(r, source, 3, 3, false, false, &layers, low);
        assert(p.first == &r[row] && !p.mode2 && !p.moves);
        assert(!FixedWindowLine(&r[2 - row], p.mode2));
    }
    puts("PASS  Mode 2 colour planes, 3D ordering, mixed modes, mask and priority fallbacks");
}
