// Drive the VBlank refresh path with ordinary memory in place of DS registers.
#include <assert.h>
#include <stdio.h>
#include "../arm9/video_glide.h"
#define SNESDS_3D_REFRESH 1

typedef struct { int32_t origin, step; } Axis;
typedef struct {
    bool use_tilt, use_game3d;
    Axis tilt_lines;
    struct { Axis columns; } tilt;
} LineTables;
static LineTables front = {.use_tilt = true, .use_game3d = true};
static const LineTables *s_front = &front;
static void (*s_3d_refresh)(bool);
static uint16_t s_oam_stage[512], OAM[512];
static uint32_t s_oam_changed[8];
static int x_scroll, flushes, callbacks, scenes, request = -1;
static uint32_t mode;

static int enterCriticalSection(void) { return 7; }
static void leaveCriticalSection(int irq) { assert(irq == 7); }
static void glFlush(uint32_t m) { ++flushes; mode = m; }
static void WriteTilt(int x, int y, int shear, int slope)
{
    assert(y == 0 && shear == 0 && slope == 0);
    x_scroll = x / 256;
}
#include "../arm9/video_refresh.inc"

static void Draw(bool scene)
{
    ++callbacks;
    if (scene) ++scenes;
    if (request >= 0) SnesDs_VideoHwGlide(request);
}

static void Queue(void)
{
    SnesDs_VideoHwQueue3dSwap(23);
    SnesDs_VideoHwIssue3dSwap();
}

static void Publish(int x)
{
    front.tilt_lines.origin = x * 256;
    s_oam_changed[0] = 1;
    s_oam_stage[1] = OAM[1] = (uint16_t)x;
    x_scroll = x;
    Refresh3d(true);
}

static void Repeat(void)
{
    // An unpublished back buffer must never leak into the repeated frame.
    s_oam_stage[1] = 123;
    x_scroll = front.tilt_lines.origin / 256;
    Refresh3d(false);
}

int main(void)
{
    Queue();
    SnesDs_VideoHwIssue3dSwap();
    assert(flushes == 1 && mode == 23);
    Publish(1);
    SnesDs_VideoHwSet3dRefresh(Draw);
    Queue();
    Repeat();
    assert(callbacks == 1 && !scenes && flushes == 1);
    Publish(2);
    assert(callbacks == 2 && scenes == 1);
    Queue();
    Publish(5);
    assert(OAM[1] == 5 && x_scroll == 5 && scenes == 2);

    request = kGlideWhole / 2;
    Repeat();
    Publish(10);
    Queue();
    Publish(30);
    assert(OAM[1] == 10 && x_scroll == 10);
    Repeat();
    assert(OAM[1] == 20 && x_scroll == 20);
    request = -1;
    Repeat();
    Repeat();
    assert(OAM[1] == 30 && x_scroll == 30);

    request = 0;
    Repeat();
    Publish(40);
    Queue();
    Publish(50);
    assert(OAM[1] == 40 && x_scroll == 40);
    SnesDs_VideoHwSet3dRefresh(NULL);
    Repeat();
    assert(OAM[1] == 50 && x_scroll == 50);
    Queue();
    assert(flushes == 2);

    SnesDs_VideoHwSet3dRefresh(Draw);
    Publish(60);
    Publish(65);
    Queue();
    Publish(70);
    assert(OAM[1] == 65);
    front.use_game3d = false;
    Publish(75);
    assert(OAM[1] == 75 && x_scroll == 75 && !s_glide_obj.count);
    puts("PASS  3D swap fallback, queued scenes, partial glide, repeated scans and layer shutdown");
    return 0;
}
