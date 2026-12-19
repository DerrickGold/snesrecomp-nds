// Places between two published frames, for a 3D layer that is drawn again at
// every refresh (SNESDS_3D_REFRESH). A game that moves its picture only every
// few refreshes shows a step of the 3D scene at each of them, so what belongs
// to the scene has to take the same steps: the tilted background and sprites
// that follow an object. Independent of DS registers for host checks.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { kGlideWhole = 4096, kGlideWrap = 512 * 256, kGlideJump = 48 * 256 };

// A background as two straight lines (video_mode2.h): what line 0 shows at the
// left edge and the steps per line and per pixel, all in 1/256 pixels.
typedef struct { int32_t x, y, shear, slope; } GlidePlace;
// to: where the move ends, the place of the last published frame.
typedef struct { GlidePlace from, to, shown; bool on; } GlideBackground;

// Keep origins in one copy of the 512-pixel map. Accumulating unwrapped
// positions would overflow during a long scroll or repeated half-map jumps.
static inline int32_t GlideDelta(int32_t v, int32_t w)
{
    return (int32_t)(((uint32_t)v - (uint32_t)w + kGlideWrap / 2) & (kGlideWrap - 1)) - kGlideWrap / 2;
}

static inline int32_t GlideOrigin(int32_t a, int32_t b, int32_t part)
{
    // The shortest distance times the fraction is at most 65536 * 4096.
    return (a + ((GlideDelta(b, a) * part) >> 12)) & (kGlideWrap - 1);
}

static inline int32_t GlideBetween(int32_t a, int32_t b, int32_t part)
{
    return (int32_t)(a + ((((int64_t)b - a) * part) >> 12));
}

static inline void GlideShow(GlideBackground *g, int32_t part)
{
    g->shown.x = GlideOrigin(g->from.x, g->to.x, part);
    g->shown.y = GlideOrigin(g->from.y, g->to.y, part);
    g->shown.shear = GlideBetween(g->from.shear, g->to.shear, part);
    g->shown.slope = GlideBetween(g->from.slope, g->to.slope, part);
}

// A frame with the background at p was published. scene: with a new 3D scene,
// so a move from the place on screen begins. Else the running move ends there.
static inline void GlideArrive(GlideBackground *g, GlidePlace p, bool scene)
{
    p.x &= kGlideWrap - 1;
    p.y &= kGlideWrap - 1;
    if (!g->on) {
        g->from = g->to = g->shown = p;
        g->on = true;
        return;
    }
    const int32_t dx = GlideDelta(p.x, g->to.x), dy = GlideDelta(p.y, g->to.y);
    g->to = p;
    if (dx > kGlideJump || dx < -kGlideJump || dy > kGlideJump || dy < -kGlideJump) {
        g->from = p;  // another place, not a move
    } else if (scene) {
        g->from = g->shown;
    }
}

// Sprites that moved by at most 32 pixels and changed nothing else.
enum { kGlideSprites = 16, kGlideSpriteStep = 32 };
typedef struct {
    int16_t from[2], to[2], shown[2];  // x, y
    uint16_t attr0, attr1;             // without the position
    uint8_t index;
} GlideSprite;
typedef struct {
    GlideSprite sprite[kGlideSprites];
    uint16_t was[128][3];  // attributes of the last published frame
    unsigned count;
    bool on;
} GlideObj;

enum { kGlideDisabled = 1 << 9 };  // ATTR0_DISABLED, without rotation

static inline int GlideSpriteX(uint16_t attr1) { return (int)(attr1 & 0x1ffu) - (attr1 & 0x100u ? 512 : 0); }
static inline int GlideSpriteY(uint16_t attr0) { return (int)(attr0 & 0xffu) - ((attr0 & 0xffu) >= 192u ? 256 : 0); }

// Only positions were overridden. With no new publication the back buffer
// may already contain another frame, so restore the last published values.
static inline void GlideObjRestore(const GlideObj *g, volatile uint16_t *oam, const uint16_t *published)
{
    for (unsigned k = 0; k < g->count; ++k) {
        const unsigned i = g->sprite[k].index;
        const uint16_t *src = published ? published + i * 4 : g->was[i];
        oam[i * 4] = src[0];
        oam[i * 4 + 1] = src[1];
    }
}

// A frame with the sprites in `oam` (four halfwords each) was published.
static inline void GlideObjArrive(GlideObj *g, const uint16_t *oam, bool scene)
{
    GlideSprite next[kGlideSprites];
    unsigned count = 0, prior = 0;
    for (unsigned i = 0; i < 128; ++i, oam += 4) {
        uint16_t *was = g->was[i];
        const uint16_t a = oam[0], b = oam[1], c = oam[2];
        const bool same = was[0] == a && was[1] == b && was[2] == c;
        // Both lists follow OAM order. Keep a stationary target only while
        // the sprite is still catching up, freeing its slot once it arrives.
        const GlideSprite *old = prior < g->count && g->sprite[prior].index == i ? &g->sprite[prior++] : NULL;
        if (same && (!old || (old->shown[0] == old->to[0] && old->shown[1] == old->to[1]))) continue;
        if (g->on && count < kGlideSprites && !(a & kGlideDisabled) && was[2] == c &&
            !((was[0] ^ a) & 0xff00u) && !((was[1] ^ b) & 0xfe00u)) {
            const int x = GlideSpriteX(b), y = GlideSpriteY(a);
            const int dx = x - GlideSpriteX(was[1]), dy = y - GlideSpriteY(was[0]);
            if (dx <= kGlideSpriteStep && dx >= -kGlideSpriteStep && dy <= kGlideSpriteStep && dy >= -kGlideSpriteStep) {
                GlideSprite *s = &next[count++];
                *s = (GlideSprite){{(int16_t)(x - dx), (int16_t)(y - dy)}, {(int16_t)x, (int16_t)y}, {0, 0},
                                   (uint16_t)(a & 0xff00u), (uint16_t)(b & 0xfe00u), (uint8_t)i};
                if (old) {
                    const bool run = !scene;  // the running move goes on to the new end
                    s->from[0] = run ? old->from[0] : old->shown[0];
                    s->from[1] = run ? old->from[1] : old->shown[1];
                }
                s->shown[0] = old ? old->shown[0] : s->from[0];
                s->shown[1] = old ? old->shown[1] : s->from[1];
            }
        }
        was[0] = a;
        was[1] = b;
        was[2] = c;
    }
    for (unsigned k = 0; k < count; ++k) g->sprite[k] = next[k];
    g->count = count;
    g->on = true;
}

static inline void GlideObjShow(GlideObj *g, int32_t part)
{
    for (unsigned k = 0; k < g->count; ++k) {
        GlideSprite *s = &g->sprite[k];
        for (unsigned i = 0; i < 2; ++i)
            s->shown[i] = (int16_t)(s->from[i] + (((s->to[i] - s->from[i]) * part + kGlideWhole / 2) >> 12));
    }
}
