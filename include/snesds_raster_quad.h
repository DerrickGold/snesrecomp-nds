#ifndef SNESDS_RASTER_QUAD_H
#define SNESDS_RASTER_QUAD_H

#include "snesrecomp/raster.h"

/* Pixel-space vertices, clockwise from upper left. Bottom and right
 * are exclusive. A sweep here means consecutive opaque indexed writes.
 * A transparent palette index, a blend, a window or a depth test needs
 * a separate visibility decision by the caller. */
typedef struct SnesDsRasterQuad {
    uint16_t left, right, lower_left, lower_right;
    uint8_t top, bottom, ink;
} SnesDsRasterQuad;

/* Fit a Y-major edge to integer pixel boundaries. A falling edge's
 * first sample is one pixel left of its top vertex. For an edge of
 * H rows and 0 < |dx| <= H, the last sample moves |dx|-1 pixels.
 * Check every interior sample. Decline if rounding the reciprocal to
 * 18 bits could change a decision, even when one model would match. */
static inline bool SnesDs_RasterEdge(const SrIndexedRun *r, unsigned n,
                                     bool right, uint16_t *top, uint16_t *bottom) {
    if (!n || n > 16) return false;
    unsigned a = r[0].x + (right ? r[0].count : 0u);
    unsigned b = r[n-1].x + (right ? r[n-1].count : 0u);
    bool falling = b < a;
    unsigned d = (falling ? a-b : b-a) + (a != b);
    if (d > n || a + falling > 256 || b + (b > a) > 256) return false;
    /* For n <= 16, a reciprocal truncation changes the unrounded
     * coordinate by less than 16*16/2^18 < 1/n. Only exact ties
     * need attention. Powers of two have exact reciprocals, and
     * the 45-degree case has a dedicated exact increment. */
    unsigned rem = 0, x = a;
    bool check_tie = d != n && d && (n & (n - 1));
    for (unsigned i = 1; i < n; ++i) {
        rem += d;
        if (rem >= n) {
            rem -= n;
            if (check_tie && !rem) return false;
            if (falling) --x; else ++x;
        }
        if (x != r[i].x + (right ? r[i].count : 0u)) return false;
    }
    *top = (uint16_t)(a + falling);
    *bottom = (uint16_t)(b + (b > a));
    return true;
}

/* Internal fit after validating surface, extent and ink. */
static inline bool SnesDs_FitQuad(const SrIndexedRun *r, unsigned n, SnesDsRasterQuad *out) {
    SnesDsRasterQuad q;
    if (!SnesDs_RasterEdge(r, n, false, &q.left, &q.lower_left) ||
        !SnesDs_RasterEdge(r, n, true, &q.right, &q.lower_right) ||
        q.left >= q.right || q.lower_left >= q.lower_right) return false;
    q.top = (uint8_t)r->y;
    q.bottom = (uint8_t)(r->y + n);
    q.ink = r->even;
    *out = q;
    return true;
}

/* A single solid sweep may lower to a sloping quad. Require the whole
 * footprint to fit. The caller can use this on independently built
 * commands as well as the runtime stream. */
static inline bool SnesDs_CanDrawSolid(const SrRasterCommand *cmd) {
    if (!cmd || cmd->op != SR_RASTER_PAINT || !cmd->runs || !cmd->sweep ||
        !cmd->count || cmd->count > 16) return false;
    const SrIndexedRun *r = cmd->runs;
    return r->width == 256 && r->y + cmd->count <= 192 && r->even == r->odd &&
        (r->bits == 2 || r->bits == 4 || r->bits == 8) && r->even < (1u << r->bits);
}

static inline bool SnesDs_RasterQuad(const SrRasterCommand *cmd, SnesDsRasterQuad *out) {
    return out && SnesDs_CanDrawSolid(cmd) && cmd->count >= 2 &&
        sr_raster_sweep_matches(cmd) && SnesDs_FitQuad(cmd->runs, cmd->count, out);
}

/* For use inside a version 2 raster sink. The producer has established
 * sr_raster_sweep_matches before lending this command. Validate first
 * if the command came from any other source. Each output covers at
 * least one complete scanline. Reserve worst-case capacity in advance
 * so a decline cannot expose a partial draw. */
static inline unsigned SnesDs_PlanSolidStrips(const SrRasterCommand *cmd,
        SnesDsRasterQuad *out, unsigned capacity) {
    if (!out || !SnesDs_CanDrawSolid(cmd) || cmd->count > capacity) return 0;
    const SrIndexedRun *r = cmd->runs;
    unsigned n = cmd->count;
    unsigned used = 0;
    for (unsigned i = 0; i < n;) {
        unsigned a = r[i].x, width = r[i].count;
        unsigned start = i++;
        while (i < n && r[i].x == a && r[i].count == width) ++i;
        SnesDsRasterQuad q;
        q.left = q.lower_left = (uint16_t)a;
        q.right = q.lower_right = (uint16_t)(a + width);
        q.top = (uint8_t)(r->y + start);
        q.bottom = (uint8_t)(r->y + i);
        q.ink = r->even;
        out[used++] = q;
    }
    return used;
}

/* When vertex count matters, first try to cover the same discrete rows
 * with one quad. Otherwise use the cheaper strip planner directly.
 * Same validated-command and capacity contract as above. */
static inline unsigned SnesDs_PlanSolidSweep(const SrRasterCommand *cmd,
        SnesDsRasterQuad *out, unsigned capacity) {
    if (!out || !SnesDs_CanDrawSolid(cmd) || cmd->count > capacity) return 0;
    if (cmd->count > 1 && SnesDs_FitQuad(cmd->runs, cmd->count, out)) return 1;
    return SnesDs_PlanSolidStrips(cmd, out, capacity);
}
#endif
