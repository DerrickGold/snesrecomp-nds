// Timed uploads to the same bank mappings and affine layer used by the port.
// Run after Raster(). The top display fetches real tiles but all colours match.
enum VideoTarget { MapA, TilesB, ObjectsE, ObjPalette, SpriteList, Local };
enum VideoMethod { Floor, Store16, Store32, Fill, Copy, Warm, Dma, FlushDma };
enum VideoLoad { Blank = 1, Draw, RasterDraw, AudioDraw, AudioBlank, LoadCount };

enum { MapOffset = 24 * 1024, TileOffset = 176 * 1024, RowPitch = 128,
       ScatterRows = 32, PlaneBytes = 16384, QuietColour = 0x20e2 };

typedef struct {
    const char *name;
    enum VideoTarget target;
    enum VideoMethod method;
    unsigned bytes, spans;
} VideoCase;

#define DENSE(label, target, bytes) \
    {"video_" label "_cpu", target, Copy, bytes, 1}, \
    {"video_" label "_dma", target, Dma, bytes, 1}
#define MAP(bytes) \
    DENSE("map", MapA, bytes), \
    {"video_map_flush_dma", MapA, FlushDma, bytes, 1}
#define SPARSE(bytes) \
    {"video_scatter_cpu", MapA, Copy, bytes, ScatterRows}, \
    {"video_scatter_dma", MapA, Dma, bytes, ScatterRows}, \
    {"video_scatter_flush_dma", MapA, FlushDma, bytes, ScatterRows}
#define STORES(bytes) \
    {"video_store16", MapA, Store16, bytes, 1}, \
    {"video_store32", MapA, Store32, bytes, 1}, \
    {"video_fill", MapA, Fill, bytes, 1}

static const VideoCase videoCases[] = {
    {"video_floor", MapA, Floor, 0, 1},
    {"video_store16", MapA, Store16, 2, 1},
    {"video_store32", MapA, Store32, 4, 1},
    {"video_dtcm16", Local, Store16, 512, 1},
    {"video_dtcm32", Local, Store32, 512, 1},
    STORES(32), STORES(512), STORES(4096), STORES(PlaneBytes),
    MAP(8), MAP(32), MAP(56), MAP(64), MAP(128), MAP(256), MAP(512),
    MAP(1024), MAP(2048), MAP(4096), MAP(PlaneBytes),
    {"video_warm_cpu", MapA, Warm, 8, 1},
    {"video_warm_cpu", MapA, Warm, 56, 1},
    {"video_warm_cpu", MapA, Warm, 64, 1},
    {"video_warm_cpu", MapA, Warm, 512, 1},
    SPARSE(8), SPARSE(32), SPARSE(64),
    DENSE("tiles", TilesB, 4096),
    DENSE("obj", ObjectsE, 4096),
    DENSE("pal", ObjPalette, 512),
    DENSE("oam", SpriteList, 1024),
};
#undef STORES
#undef SPARSE
#undef MAP
#undef DENSE

_Static_assert(COUNT(rows) >= 1500 + COUNT(videoCases)*Trials*(LoadCount-1),
               "reserve space for every video trial");

static void *VideoAddress(enum VideoTarget target)
{
    switch (target) {
    case TilesB: return (u8 *)BG_GFX + TileOffset;
    case ObjectsE: return SPRITE_GFX;
    case ObjPalette: return SPRITE_PALETTE;
    case SpriteList: return OAM;
    case Local: return fast;
    default: return (u8 *)BG_GFX + MapOffset;
    }
}

// Same ARM burst and short tail as the fast resident CopyVideoWords path.
// One call per span, including for the small CPU-only map updates.
static ITCM_CODE __attribute__((noipa)) void VideoCopy(const u32 *src, volatile u32 *dst, unsigned bytes)
{
    unsigned blocks = bytes >> 5;
    if (blocks) {
        __asm__ volatile (
            "1: ldmia %[s]!, {r3-r10}\n\t"
            "stmia %[d]!, {r3-r10}\n\t"
            "subs %[count], %[count], #1\n\t"
            "bne 1b"
            : [s] "+&r"(src), [d] "+&r"(dst), [count] "+&r"(blocks)
            :
            : "r3", "r4", "r5", "r6", "r7", "r8", "r9", "r10", "cc", "memory");
    }
    for (unsigned i=0; i<(bytes & 31)/4; ++i) dst[i] = src[i];
}

// Keep source preparation, VCOUNT reads, comparisons and CSV out of the clock.
// Channel 3 remains available even when all three raster streams are active.
static ITCM_CODE __attribute__((noipa,optimize("no-jump-tables"))) u32 VideoTime(enum VideoMethod how, u32 *dst,
                                                     unsigned bytes, unsigned spans, u32 colour)
{
    const u32 begin = Now();
    switch (how) {
    case Floor: break;
    case Store16:
        for (unsigned i=0; i<bytes/2; ++i) ((volatile u16 *)dst)[i] = colour;
        break;
    case Store32:
        for (unsigned i=0; i<bytes/4; ++i) ((volatile u32 *)dst)[i] = colour;
        break;
    case Fill:
        dmaFillWords(colour, dst, bytes);
        break;
    case Copy: case Warm:
        for (unsigned i=0; i<spans; ++i)
            VideoCopy(work+i*RowPitch/4, dst+i*RowPitch/4, bytes);
        break;
    case FlushDma:
        for (unsigned i=0; i<spans; ++i) DC_FlushRange(work+i*RowPitch/4, bytes);
        // fall through
    case Dma:
        for (unsigned i=0; i<spans; ++i)
            dmaCopyWords(3, work+i*RowPitch/4, dst+i*RowPitch/4, bytes);
        break;
    }
    CP15_DrainWriteBuffer();
    return Now()-begin;
}

static void VideoInit(void)
{
    vramSetBankA(VRAM_A_MAIN_BG_0x06000000);
    vramSetBankB(VRAM_B_MAIN_BG_0x06020000);
    vramSetBankE(VRAM_E_MAIN_SPRITE);
    for (unsigned i=0; i<256; ++i) BG_PALETTE[i]=QuietColour;
    dmaFillWords(0,VideoAddress(MapA),PlaneBytes);
    dmaFillWords(0,VideoAddress(TilesB),PlaneBytes);
    // Seven words of affine/window registers, one of scroll, one of palette.
    // Reuse the two-frame buffers once the earlier raster checks have stopped.
    memset(affine,0,sizeof affine);
    for (unsigned i=0; i<COUNT(display); ++i) {
        affine[i*7] = 256;
        affine[i*7+1] = 256u<<16;
        affine[i*7+3] = (i%192)<<8;
        scroll[i] = i & 255;
        display[i] = QuietColour * 0x10001u;
    }
    DC_FlushRange(affine,sizeof affine);
    DC_FlushRange(scroll,sizeof scroll);
    DC_FlushRange(display,sizeof display);
    REG_BG3CNT = BG_RS_128x128 | BG_MAP_BASE(MapOffset/2048) |
                 BG_TILE_BASE(TileOffset/16384) | BG_WRAP_ON;
    REG_BG3PA = REG_BG3PD = 256;
    REG_BG3PB = REG_BG3PC = 0;
    REG_BG3X = REG_BG3Y = 0;
    videoSetMode(MODE_1_2D | DISPLAY_BG3_ACTIVE);
}

static void VideoTrial(const VideoCase *c, unsigned pass, enum VideoLoad mode)
{
    const bool blank = mode == Blank || mode == AudioBlank;
    const bool raster = mode >= RasterDraw;
    const u32 sentinel = 0x700d700d, pattern = (0x1281u+pass)*0x10001u;
    u32 *dst = VideoAddress(c->target);
    const unsigned extent = (c->spans-1)*RowPitch + c->bytes;
    // Check gaps between rows plus one word just beyond short copies. Never
    // extend a write past the last palette or OAM entry.
    const unsigned words = (extent+3)/4 + (c->target == MapA && extent < PlaneBytes);
    for (unsigned i=0; i<words; ++i) {
        ((volatile u32 *)dst)[i] = sentinel;
        work[i] = (pattern + 0x03150507u*i) & 0x3fff3fffu;
    }
    DC_FlushRange(work,words*4);
    swiWaitForVBlank();
    if (raster) {
        Arm(0,affine,&REG_BG3PA,7);
        Arm(1,scroll,&REG_BG0HOFS,1);
        Arm(2,display,BG_PALETTE,1);
    } else {
        REG_BG3X = REG_BG3Y = 0;
    }
    if (!blank) while (REG_VCOUNT>=192) {}
    // Touch one word per source cache line. A stale DMA source must fail
    // readback, even when the previous trial used the same transfer size.
    if (c->method == FlushDma || c->method == Warm) {
        for (unsigned i=0; i<c->spans; ++i)
            for (unsigned j=0; j<c->bytes; j+=32)
                ((volatile u32 *)work)[(i*RowPitch+j)/4] ^= 0x01000100u;
    }
    CP15_DrainWriteBuffer();
    const unsigned target = blank ? 208 : 16;
    // Never wait through a second scanout with incrementing HBlank sources.
    while (REG_VCOUNT < target && (REG_VCOUNT >= 192) == blank) {}
    const unsigned begin = REG_VCOUNT;
    const u32 dt = VideoTime(c->method,dst,c->bytes,c->spans,pattern);
    const unsigned end = REG_VCOUNT;
    if (raster) for (unsigned ch=0; ch<3; ++ch) dmaStopSafe(ch);

    unsigned bad = !dt || dt >= Hz/64 || (begin>=192)!=blank ||
                   (end>=192)!=blank || end<begin;
    for (unsigned i=0; i<words; ++i) {
        const unsigned index = c->spans == 1 ? 4*i : (4*i)%RowPitch;
        u32 expected = sentinel;
        if (index < c->bytes) {
            expected = c->method <= Fill ? pattern : work[i];
            if (c->bytes == 2) expected = (expected & 0xffff) | (sentinel & 0xffff0000);
        }
        if (((volatile const u32 *)dst)[i] != expected) ++bad;
    }
    Add(c->name,c->bytes,pass,dt,c->spans,mode*1000000u+begin*1000u+end,bad);
}

static void Video(bool audioReady)
{
    VideoInit();
    for (unsigned pass=0; pass<Trials; ++pass) {
        printf("  Upload pass %u/%u\n",pass+1,Trials);
        for (unsigned i=0; i<LoadCount-1; ++i) {
            const unsigned mode = 1+(i+pass)%(LoadCount-1);
            const bool audio = mode == AudioDraw || mode == AudioBlank;
            if (audio && (!audioReady || !Switch(LocalGate))) {
                Add("a7_error",0,pass,0,0,sequence,1);
                Switch(Stop);
                audioReady=false;
                continue;
            }
            for (unsigned j=0; j<COUNT(videoCases); ++j)
                VideoTrial(&videoCases[(j+7*pass)%COUNT(videoCases)],pass,mode);
            if (audio && !Switch(Stop)) {
                Add("a7_error",0,pass,0,0,sequence,1);
                audioReady=false;
            }
        }
    }
    videoSetMode(MODE_2_2D);
    BG_PALETTE[0]=0;
    vramSetBankA(VRAM_A_LCD);
    vramSetBankB(VRAM_B_LCD);
    vramSetBankE(VRAM_E_LCD);
}
