// Does a 3D buffer swap reach the screen in the same refresh as the 2D
// changes published with it? The renderer writes the swap command and
// marks its 2D frame pending together. The geometry engine swaps at a
// VBlank, and the VBlank IRQ publishes the 2D frame. Each trial gives both
// the same number: 3D paints it on the left half of the screen and the
// IRQ writes it to the backdrop, visible on the right. Display capture
// then reads back the composited picture of each refresh.
#include <nds/arm9/postest.h>

enum SwapCase { SwapPlain, SwapLoad, SwapHeavy, SwapNext, SwapGame, SwapGameHeavy, SwapMasked, SwapCases };
static const char *const swapName[SwapCases] = {
    "swap_plain", "swap_load", "swap_heavy", "swap_next", "swap_game", "swap_game_heavy", "swap_masked"
};
static const u16 swapPolygons[SwapCases] = { 2, 300, 1500, 300, 300, 1500, 2 };
enum { SwapFrames = 6, SwapTop = 16, SwapBottom = 176, SwapRecords = 560, SwapUnseen = 9, SwapSettle = 4260 };

typedef struct {
    u8 test, flags, seen3d, seen2d;
    u16 target, first, flushed, irq, polyFlush, polyBlank, settled;
    u32 statFlush, statBlank, sendTicks;
} SwapResult;
static SwapResult swaps[SwapRecords];
static unsigned swapsUsed;

static volatile struct {
    u32 blanks, stat;
    u16 colour, irq, polygons, settled, shown[SwapFrames][2];
    bool pending, capture, raster, torn;
    u32 base;
} swapFrame;

// Widely spaced shades. The comparison allows for rounding on the way
// through the geometry engine, the blender and the capture unit.
static inline u16 SwapColour(unsigned id)
{
    return RGB15(4 + id % 5 * 6, 4 + id / 5 % 5 * 6, 16);
}

static inline bool SwapNear(u16 a, u16 b)
{
    for (unsigned shift=0; shift<15; shift+=5) {
        const int d=(int)(a>>shift&31)-(int)(b>>shift&31);
        if (d>2 || d<-2) return false;
    }
    return true;
}

// The four raster streams of a Mode 2 scene: scroll, layer controls and
// display control. The layer is on only inside the game's picture, so
// lines outside it (and all of VBlank) turn the 3D output off.
static void SwapRaster(void)
{
    for (unsigned ch=0; ch<3; ++ch) dmaStopSafe(ch);
    Arm(0,scroll,&REG_BG0HOFS,4);
    Arm(1,bg,&REG_BG0CNT,2);
    Arm(2,display,&REG_DISPCNT,1);
}

static void SwapIrq(void)
{
    const u32 stat=GFX_STATUS;
    const unsigned line=REG_VCOUNT;
    if (swapFrame.pending) {
        // A swap on time finishes as this interrupt starts. Wait at most
        // two lines: a swap still waiting keeps the engine busy all frame.
        const u32 start=Now();
        while (GFX_BUSY && Now()-start<SwapSettle) {}
        swapFrame.settled=GFX_BUSY ? 0xffff : Now()-start;
        swapFrame.polygons=GFX_POLYGON_RAM_USAGE;
        if (swapFrame.raster) {
            // The same small uploads as the game's ordinary publish.
            dmaCopyWords(3,source,OAM,1024);
            dmaCopyWords(3,source+1024,SPRITE_PALETTE,512);
        }
        BG_PALETTE[0]=swapFrame.colour;
        swapFrame.pending=false;
        swapFrame.irq=line;
        swapFrame.stat=stat;
    }
    if (swapFrame.raster) SwapRaster();
    ++swapFrame.blanks;
    if (swapFrame.capture && !(REG_DISPCAPCNT & DCAP_ENABLE)) {
        // The refresh that just ended. Row 96 gives the numbers, the
        // others must agree or the change landed in the middle.
        const unsigned n=swapFrame.blanks-swapFrame.base;
        static const u8 row[3]={SwapTop+8,96,SwapBottom-8};
        u16 left[3], right[3];
        for (unsigned i=0; i<3; ++i) {
            left[i]=VRAM_D[row[i]*256+32]&0x7fff;
            right[i]=VRAM_D[row[i]*256+200]&0x7fff;
        }
        if (n && n<=SwapFrames) {
            swapFrame.shown[n-1][0]=left[1];
            swapFrame.shown[n-1][1]=right[1];
            if (!SwapNear(left[0],left[1]) || !SwapNear(left[2],left[1]) ||
                !SwapNear(right[0],right[1]) || !SwapNear(right[2],right[1]))
                swapFrame.torn=true;
        }
    }
    REG_DISPCAPCNT=DCAP_ENABLE | DCAP_BANK(DCAP_BANK_VRAM_D) |
                   DCAP_SIZE(DCAP_SIZE_256x192) | DCAP_MODE(DCAP_MODE_A) |
                   DCAP_SRC_A(DCAP_SRC_A_COMPOSITED);
    swapFrame.capture=true;
}

// Small triangles behind the marker: geometry work with little fill.
static void SwapFiller(unsigned count)
{
    glBegin(GL_TRIANGLES);
    glColor(RGB15(31,0,0));
    for (unsigned i=0; i<count; ++i) {
        const int x=-4000+(int)(i*37%120)*32, y=-3900+(int)(i*53%190)*40;
        glVertex3v16(x,y,2048);
        glVertex3v16(x+64,y,2048);
        glVertex3v16(x,y+64,2048);
    }
    glEnd();
}

static void SwapScene(unsigned polygons, u16 colour)
{
    // The port's order and state. No swap or texture command here.
    glViewport(0,0,255,191);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    GFX_TEX_FORMAT=0;
    glPolyFmt(POLY_CULL_NONE | POLY_ALPHA(31) | POLY_ID(1));
    SwapFiller(polygons-2);
    glBegin(GL_TRIANGLES);
    glColor(colour);
    glVertex3v16(-4096,-4096,-2048);
    glVertex3v16(0,-4096,-2048);
    glVertex3v16(0,4096,-2048);
    glVertex3v16(-4096,-4096,-2048);
    glVertex3v16(0,4096,-2048);
    glVertex3v16(-4096,4096,-2048);
    glEnd();
}

static void SwapTrial(enum SwapCase test, unsigned line)
{
    static unsigned id;
    if (swapsUsed==COUNT(swaps)) { ++errors; return; }
    SwapResult *r=&swaps[swapsUsed++];
    *r=(SwapResult){.test=test,.target=line};
    const u16 colour=SwapColour(++id);
    const bool raster=test==SwapGame || test==SwapGameHeavy;
    const volatile u32 *p=work;
    u32 sum=0, offset=0;
    swapFrame.raster=raster;
    swapFrame.torn=false;
    if (!raster) {
        // The IRQ no longer restarts the streams, so end them here.
        for (unsigned ch=0; ch<3; ++ch) dmaStopSafe(ch);
        REG_BG0HOFS=0;
        REG_BG0CNT=0;
        REG_DISPCNT=MODE_0_3D;
    }
    for (unsigned i=0; i<2; ++i) swiWaitForVBlank();

    // Come round to the line from the one before it, never halfway along.
    const unsigned before=(line+262)%263;
    while (REG_VCOUNT!=before) {}
    unsigned ime=0;
    if (test==SwapMasked) {
        // Control: hold off the VBlank IRQ across the edge. The swap then
        // waits a refresh while the delayed IRQ still publishes the 2D.
        while (REG_VCOUNT!=188) {}
        ime=enterCriticalSection();
    }
    while (REG_VCOUNT!=line) {}
    swapFrame.base=swapFrame.blanks;
    for (unsigned i=0; i<SwapFrames; ++i) swapFrame.shown[i][0]=swapFrame.shown[i][1]=0;
    r->first=REG_VCOUNT;
    const u32 start=Now();
    SwapScene(swapPolygons[test],colour);
    r->sendTicks=Now()-start;

    const unsigned irq=enterCriticalSection();
    r->flushed=REG_VCOUNT;
    r->statFlush=GFX_STATUS;
    r->polyFlush=GFX_POLYGON_RAM_USAGE;
    glFlush(0);
    swapFrame.colour=colour;
    swapFrame.pending=true;
    leaveCriticalSection(irq);
    if (test==SwapMasked) leaveCriticalSection(ime);
    // The next scene can start before the swap: its commands must wait.
    if (test==SwapNext) SwapFiller(300);

    while (swapFrame.blanks-swapFrame.base<SwapFrames) {
        if (!raster) continue;
        for (unsigned i=0; i<32; ++i) { sum+=p[offset]; offset=(offset+8)&(COUNT(work)-1); }
    }
    sink=sum;
    r->irq=swapFrame.irq;
    r->statBlank=swapFrame.stat;
    r->polyBlank=swapFrame.polygons;
    r->settled=swapFrame.settled;
    r->seen3d=r->seen2d=SwapUnseen;
    for (unsigned i=SwapFrames; i-->0;) {
        if (SwapNear(swapFrame.shown[i][0],colour)) r->seen3d=i;
        if (SwapNear(swapFrame.shown[i][1],colour)) r->seen2d=i;
    }
    if (swapFrame.torn) r->flags|=1;
    if (r->seen3d==SwapUnseen || r->seen2d==SwapUnseen) r->flags|=2;
    // The control has to show the slip, or the check itself is broken.
    if (test==SwapMasked && r->seen3d!=r->seen2d+1) r->flags|=4;
    const unsigned lag=r->flags&2 ? 99 : (unsigned)(r->seen3d-r->seen2d)&255u;
    Add(swapName[test],swapPolygons[test],line,r->sendTicks,lag,r->flushed*1000+r->irq,r->flags!=0);
}

static __attribute__((noinline)) s32 SoftDivide(s32 a, s32 b) { return a/b; }

// Costs of the hardware the native renderer could use for its transforms.
static void GeometryCosts(void)
{
    enum { Triangles = 300, Points = 256 };
    static const m4x3 turn={{4096,0,0, 0,4096,0, 0,0,4096, 16,0,0}};
    for (unsigned p=0; p<Trials; ++p) {
        while (GFX_BUSY) {}
        u32 start=Now();
        SwapFiller(Triangles);
        Add("gx_send",Triangles,p,Now()-start,Triangles*3,0,0);
        while (GFX_BUSY) {}
        Add("gx_done",Triangles,p,Now()-start,Triangles*3,0,0);
        glMatrixMode(GL_MODELVIEW);
        glLoadIdentity();
        start=Now();
        for (unsigned i=0; i<Points; ++i) glMultMatrix4x3(&turn);
        while (GFX_BUSY) {}
        Add("gx_matrix",48,p,Now()-start,Points,0,0);
        glLoadIdentity();
        while (GFX_BUSY) {}
        s32 sum=0;
        start=Now();
        for (unsigned i=0; i<Points; ++i) {
            PosTest((v16)i,(v16)(i*2),(v16)(i*3));
            sum+=PosTestXresult()+PosTestYresult()+PosTestZresult();
        }
        const u32 tested=Now()-start;
        Add("gx_point",6,p,tested,Points,0,sum!=(s32)(6*Points*(Points-1)/2));
        sum=0;
        start=Now();
        for (unsigned i=1; i<=Points; ++i) sum+=div32((s32)(i<<20),(s32)(i*3+1));
        const u32 hard=Now()-start;
        const s32 expected=sum;
        sum=0;
        start=Now();
        for (unsigned i=1; i<=Points; ++i) sum+=SoftDivide((s32)(i<<20),(s32)(i*3+1));
        const u32 soft=Now()-start;
        Add("divide_hardware",4,p,hard,Points,0,sum!=expected);
        Add("divide_software",4,p,soft,Points,0,sum!=expected);
    }
}

static void Swaps(bool audioReady)
{
    static const u16 edge[]={186,188,189,190,191,192,193,194,195,198,206,212,213,214,215,216,218,261,262};
    swapsUsed=0;
    vramSetBankD(VRAM_D_LCD);
    memset(source,0,2048);
    for (unsigned i=0; i<1024; i+=8) source[i+1]=2;  // every sprite off
    DC_FlushRange(source,2048);
    memset(scroll,0,sizeof scroll);
    memset(bg,0,sizeof bg);
    for (unsigned i=0; i<COUNT(display); ++i) {
        const unsigned line=i%192;
        display[i]=line>=SwapTop && line<SwapBottom ? MODE_0_3D : MODE_0_2D;
    }
    DC_FlushRange(scroll,sizeof scroll);
    DC_FlushRange(bg,sizeof bg);
    DC_FlushRange(display,sizeof display);
    REG_BG0CNT=0;
    REG_BG0HOFS=0;
    powerOn(POWER_3D_CORE | POWER_MATRIX);
    GFX_CONTROL=0;
    GFX_CLEAR_COLOR=0;
    GFX_CLEAR_DEPTH=0x7fff;
    videoSetMode(MODE_0_3D);
    swapFrame.blanks=0;
    swapFrame.pending=swapFrame.capture=swapFrame.raster=false;
    irqSet(IRQ_VBLANK,SwapIrq);
    for (unsigned test=0; test<SwapCases; ++test) {
        const bool game=test==SwapGame || test==SwapGameHeavy;
        bool audio=false;
        printf("  %s\n",swapName[test]);
        if (game && audioReady) {
            audio=Switch(LocalBoth);
            if (!audio) Add("a7_error",0,0,0,0,sequence,1);
        }
        if (test==SwapMasked) {
            for (unsigned line=193; line<=200; ++line) SwapTrial(test,line);
            continue;
        }
        for (unsigned line=0; line<263; line+=5) SwapTrial(test,line);
        for (unsigned i=0; i<COUNT(edge); ++i) SwapTrial(test,edge[i]);
        if (audio && !Switch(Stop)) Add("a7_error",0,0,0,0,sequence,1);
    }
    irqSet(IRQ_VBLANK,NULL);
    for (unsigned ch=0; ch<3; ++ch) dmaStopSafe(ch);
    swiWaitForVBlank();
    REG_DISPCAPCNT=0;
    GeometryCosts();
    videoSetMode(MODE_2_2D);
    BG_PALETTE[0]=0;
}

static void SaveSwaps(FILE *f)
{
    fprintf(f,"# swap-v1,test,line,first,flush_line,irq_line,shown_3d,shown_2d,flags,"
              "send_ticks,gx_at_flush,gx_at_blank,polygons_at_flush,polygons_at_blank,settle_ticks\n");
    for (unsigned i=0; i<swapsUsed; ++i) {
        const SwapResult *r=&swaps[i];
        fprintf(f,"# swap,%s,%u,%u,%u,%u,%u,%u,%u,%u,%08x,%08x,%u,%u,%u\n",swapName[r->test],r->target,
                r->first,r->flushed,r->irq,r->seen3d,r->seen2d,r->flags,
                (unsigned)r->sendTicks,(unsigned)r->statFlush,(unsigned)r->statBlank,
                r->polyFlush,r->polyBlank,r->settled);
    }
}
