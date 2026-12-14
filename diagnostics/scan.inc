// Inspect the image produced by engine A, including the effects of the
// write-only affine origins. Capture is never armed in the transfer sweep.
enum ScanCase {
    Fresh, Repeat, AtLimit, PublishMap, Spill, SameDMA, SameCPU,
    BusyDMA, FourChannels, ChangeMap, Inject,
    Load3, Parked, TimerOnly, PollOnly, Vram3, Vram4, Step3, Step4,
    IrqOnly, StatsOnly, Both, Both4,
    Curve, CurveStep, CurveLocal, CurveBoth, CurveLate, CurveVram, CurveWork, CurveFault,
    ScanCases
};
static const char *const scanName[ScanCases] = {
    "scan_fresh", "scan_repeat", "scan_limit", "scan_publish", "scan_spill",
    "scan_same_dma", "scan_same_cpu", "scan_busy", "scan_four",
    "scan_change", "scan_inject", "scan_load", "scan_parked", "scan_timer",
    "scan_poll", "scan_vram3", "scan_vram4", "scan_step3", "scan_step4",
    "scan_irq", "scan_stats", "scan_both", "scan_both4",
    "scan_curve", "scan_curve_step", "scan_curve_local", "scan_curve_both",
    "scan_curve_late", "scan_curve_vram", "scan_curve_work", "scan_curve_fault"
};

enum { ScanPasses = 16, ScanLines = 192, ScanWidth = 256, ScanWords = 7,
       NoRow = 999, NoPixel = 999 };
typedef struct {
    unsigned test, trial, start, end, rearmed;
    unsigned badRows, badPixels, first, last, wrongY, flat, wrongX;
    unsigned oldRows, newRows, mixed, firstNew, lastOld;
    unsigned column, expected, actual, flags, stageTicks;
    unsigned priorMatrix, priorOrigin, priorRow, other;
    u32 badMask[ScanLines/32];
} ScanResult;
static ScanResult scans[ScanPasses*ScanCases];
static unsigned scansUsed;
static u32 ALIGNED nextRows[385*ScanWords];
_Static_assert(sizeof nextRows <= 16*1024, "two raster copies must fit bank G");
_Static_assert(COUNT(rows) >= 1500 + COUNT(videoCases)*Trials*(LoadCount-1) + COUNT(scans),
               "reserve space for all captures");

// Eight tiles per group of eight source rows. Even source pixels identify
// the source Y. Odd pixels encode the horizontal phase and which map was
// fetched. One map swap changes only the generation bit in the odd pixels.
static void ScanTexture(void)
{
    for (unsigned i=2; i<226; ++i) BG_PALETTE[i]=0x2000+i;
    for (unsigned tile=0; tile<192; ++tile) {
        for (unsigned row=0; row<8; ++row) {
            for (unsigned x=0; x<8; ++x)
                source[tile*64 + row*8 + x] = (x&1) ?
                    194 + (tile%8)*4 + x/2 : 2 + (tile/8)*8 + row;
        }
    }
    DC_FlushRange(source,192*64);
    dmaCopyWords(3,source,VideoAddress(TilesB),192*64);
    for (unsigned i=0; i<PlaneBytes; ++i) {
        source[i] = ((i/RowPitch)%24)*8 + i%4;
        output[i] = source[i]+4;
    }
    DC_FlushRange(source,PlaneBytes);
    DC_FlushRange(output,PlaneBytes);
    for (unsigned i=0; i<385; ++i) {
        bg[i*2] = 0;
        bg[i*2+1] = (u32)REG_BG3CNT<<16;
    }
    DC_FlushRange(bg,sizeof bg);
}

// Exercise changes in scale, rotation and both origins. X is even so the
// left pixel identifies Y. Keep all samples within the 192 encoded rows.
static unsigned CurveX(unsigned y) { return 2*((y*5+y/3)&15); }
static unsigned CurveY(unsigned y) { return 18+y-y/5-((y>>2)&1); }
static unsigned CurveA(unsigned y) { return 448-y+(y%5)*11; }
static int CurveC(unsigned y) { return (int)(y*7%31)-15; }

static unsigned ScanMode(enum ScanCase test)
{
    switch (test) {
    case Parked: return Stop;
    case TimerOnly: return SleepTick;
    case PollOnly: return LocalNoTick;
    case IrqOnly: return LocalIrq;
    case StatsOnly: return LocalStats;
    case CurveLate: return LateInput;
    case Both: case Both4: case CurveLocal: case CurveBoth:
    case CurveVram: case CurveWork: case CurveFault: return LocalBoth;
    default: return LocalGate;
    }
}

static void ScanRows(enum ScanCase test)
{
    // HBlank of row 191 installs row zero. A second full copy tolerates
    // exactly one missed restart. The control starts with PB and PD zero.
    for (unsigned i=0; i<385; ++i) {
        const unsigned y=i%ScanLines;
        u32 *a=affine+i*ScanWords, *b=nextRows+i*ScanWords;
        a[0] = 256+191-y;
        a[1] = a[2] = 0;
        a[3] = y<<8;
        a[4] = a[5] = a[6] = 0;
        memcpy(b,a,ScanWords*4);
        b[3] = ((y+8)%ScanLines)<<8;
        if (test==Step3 || test==Step4) {
            // Advance the internal Y by one row even if the next DMA origin
            // is late. The map repeats after 192 rows, including the wrap.
            b[1]=256u<<16;
            b[3]=(y+8)<<8;
        }
        if (test==Inject && y>=80 && y<88) memcpy(b,nextRows+79*ScanWords,ScanWords*4);
        if (test==Inject && y>=112 && y<120) b[0]=128;
        if (test>=Curve) {
            b[0]=CurveA(y);
            b[1]=(u16)CurveC(y);
            b[2]=CurveX(y)<<8;
            b[3]=CurveY(y)<<8;
            if (test==CurveFault && (y==80 || y==112)) {
                b[0]=CurveA(y-1);
                b[1]=(u16)CurveC(y-1);
            }
            if (test==CurveFault && (y==96 || y==112)) {
                b[2]=CurveX(y-1)<<8;
                b[3]=CurveY(y-1)<<8;
            }
        }
    }
    if (test>=Curve && test!=Curve && test!=CurveLocal) {
        for (unsigned i=0; i<385; ++i) {
            u32 *row=nextRows+i*ScanWords;
            SetMode7RowStep(row,i+1<385 && i%ScanLines+1<ScanLines ? row+ScanWords : NULL);
        }
    }
    DC_FlushRange(affine,sizeof nextRows);
    DC_FlushRange(nextRows,sizeof nextRows);
}

static void ScanStop(unsigned channels)
{
    for (unsigned i=0; i<channels; ++i) dmaStopSafe(i);
}

static void ScanStart(u32 *lines, unsigned channels)
{
    Arm(0,lines,&REG_BG3PA,ScanWords);
    Arm(1,scroll,&REG_BG0HOFS,1);
    if (channels == 3) {
        Arm(2,display,BG_PALETTE,1);
    } else {
        Arm(2,bg,&REG_BG0CNT,2);
        Arm(3,work,&REG_DISPCNT,1);
    }
}

// Classify only full-row matches, after scanout. Partial matches can come
// from a single stale register or a write partway through the row.
static bool MatchesCurve(const volatile u16 *pixels, unsigned matrix, unsigned origin)
{
    for (unsigned x=0; x<ScanWidth; ++x) {
        const unsigned sx=CurveX(origin)+(x*CurveA(matrix)>>8);
        const unsigned sy=((int)(CurveY(origin)<<8)+(int)x*CurveC(matrix))>>8;
        const unsigned code=(sx&1) ? 194+((sx>>1)&15) : 2+sy;
        if ((pixels[x]&0x7fff)!=0x2000+code) return false;
    }
    return true;
}

static void CheckCapture(ScanResult *r)
{
    const volatile u16 *pixels=VRAM_D;
    unsigned prev=0;
    r->first=r->last=r->firstNew=r->lastOld=NoRow;
    r->column=NoPixel;
    for (unsigned y=0; y<ScanLines; ++y) {
        const bool curve=r->test>=Curve;
        const unsigned sy=curve ? CurveY(y) : (y+(r->rearmed ? 8 : 0))%ScanLines;
        const unsigned origin=pixels[0]&0x7fff;
        const unsigned count=r->badPixels;
        bool old=false, fresh=false;
        // Compute the expected identity/scale from the display row, never
        // from the DMA table under test (the fault injection edits that table).
        for (unsigned x=0; x<ScanWidth; ++x) {
            const unsigned sx=curve ? CurveX(y)+(x*CurveA(y)>>8) : x*(447-y)>>8;
            const unsigned py=curve ? ((int)(sy<<8)+(int)x*CurveC(y))>>8 : (int)sy;
            const unsigned expected=0x2000+((sx&1) ? 194+((sx>>1)&15) : 2+py);
            const unsigned actual=pixels[x]&0x7fff;
            // Decode the observed map independently of the expected X. A
            // stretched row can shift every generation marker to a new X.
            const bool isNew=actual>=0x20d2 && actual<0x20e2;
            if (isNew) fresh=true;
            if (actual>=0x20c2 && actual<0x20d2) old=true;
            if (actual!=expected+(isNew ? 16 : 0)) {
                if (!r->badPixels) {
                    r->first=y;
                    r->column=x;
                    r->expected=expected;
                    r->actual=actual;
                }
                ++r->badPixels;
                r->last=y;
            }
        }
        if (r->badPixels!=count) {
            ++r->badRows;
            r->badMask[y/32] |= 1u<<(y%32);
            if (curve) {
                const bool matrix=y && MatchesCurve(pixels,y-1,y);
                const bool originOnly=y && MatchesCurve(pixels,y,y-1);
                const bool both=y && MatchesCurve(pixels,y-1,y-1);
                if (matrix+originOnly+both!=1) ++r->other;
                else if (matrix) ++r->priorMatrix;
                else if (originOnly) ++r->priorOrigin;
                else ++r->priorRow;
            }
            if (origin!=0x2002+sy) {
                ++r->wrongY;
                if (y && origin==prev) ++r->flat;
            } else ++r->wrongX;
        }
        if (fresh && r->firstNew==NoRow) r->firstNew=y;
        if (old) r->lastOld=y;
        if (fresh && old) ++r->mixed;
        else if (fresh) ++r->newRows;
        else if (old) ++r->oldRows;
        prev=origin;
        pixels+=ScanWidth;
    }
    // Positive controls must be detected. Deliberate faults are never
    // counted as hardware faults, but missing one invalidates the test.
    if (r->test==Inject) {
        if (r->badRows!=16 || r->flat!=8 || r->wrongX!=8 ||
            r->first!=80 || r->last!=119) r->flags|=4;
    } else if (r->test==CurveFault) {
        // A stale horizontal matrix can corrupt a line even with correct
        // automatic advance. Column zero is correct on the first bad row.
        if (r->badRows!=3 || r->first!=80 || r->last!=112 || !r->column ||
            r->priorMatrix!=1 || r->priorOrigin!=1 || r->priorRow!=1) r->flags|=4;
    } else if (r->badPixels) r->flags|=4;
    if (r->test==ChangeMap) {
        if (!r->oldRows || !r->newRows || r->firstNew<r->start ||
            r->firstNew>r->end+1 || r->lastOld>r->end+1) r->flags|=8;
    } else if (r->test==PublishMap ? r->newRows!=ScanLines : r->oldRows!=ScanLines) {
        r->flags|=8;
    }
}

static void ScanTrial(enum ScanCase test, unsigned pass, bool audio)
{
    ScanResult *r=&scans[scansUsed++];
    *r=(ScanResult){.test=test, .trial=pass};
    const bool matrix=test>=Load3;
    const bool stage=test==Vram3 || test==Vram4 || test==CurveVram;
    const unsigned channels=(test==FourChannels || test==Vram4 || test==Step4 || test==Both4) ? 4 : 3;
    const bool during=test==SameDMA || test==SameCPU || test==BusyDMA || test==ChangeMap;
    const bool transfer=during || test==Spill || test==PublishMap;
    const unsigned line=during ? (test==ChangeMap ? 80 : 16+8*pass) :
                        test==AtLimit ? 258 : test==Spill ? 262 : 199;
    const unsigned cycles=8192;
    const u32 initial=AUDIO->spc_cycles_lo;
    bool submitted=false;
    ScanRows(test);
    u32 *next=nextRows;
    if (stage) {
        // Isolate DMA 0's source. The other channel tables stay in main RAM.
        next=(u32 *)VRAM_G;
        const u32 t=Now();
        dmaCopyWords(3,nextRows,next,sizeof nextRows);
        r->stageTicks=Now()-t;
        if (memcmp(nextRows,next,sizeof nextRows)!=0) r->flags|=32;
    }
    dmaFillWords(0,VRAM_D,ScanWidth*ScanLines*2);
    dmaCopyWords(3,source,VideoAddress(MapA),PlaneBytes);
    if (matrix || test==FourChannels) {
        // Give paired controls the same starting line. Sweep the phase
        // relative to the 1 kHz timer instead of synchronizing every trial.
        const unsigned mode=ScanMode(test);
        swiWaitForVBlank();
        while (REG_VCOUNT>=192 && REG_VCOUNT<200+pass) {}
        if (!audio || !Switch(mode)) r->flags|=16;
    }
    swiWaitForVBlank();
    ScanStart(affine,channels);
    swiWaitForVBlank();
    // Observe the second refresh. Leave the front table running during
    // uploads. Publishing a new table moves the expected origin by 8 rows.
    REG_DISPCAPCNT=DCAP_ENABLE | DCAP_BANK(DCAP_BANK_VRAM_D) |
                   DCAP_SIZE(DCAP_SIZE_256x192) | DCAP_MODE(DCAP_MODE_A) |
                   DCAP_SRC_A(DCAP_SRC_A_COMPOSITED);
    if (during) {
        while (REG_VCOUNT>=192) {}
        if (test==BusyDMA && audio) {
            const u32 run=((u32)SNESDS_MSG_RUN<<28)|cycles;
            while (REG_VCOUNT<line-1) {}
            submitted=Publish(LocalGate,&run,1);
        }
    }
    while (REG_VCOUNT<line && (REG_VCOUNT<192)==during) {}
    r->start=REG_VCOUNT;
    const u32 start=Now();
    if (transfer) {
        const void *map=(test==ChangeMap || test==PublishMap) ? output : source;
        if (test==SameCPU) VideoCopy(map,VideoAddress(MapA),PlaneBytes);
        else dmaCopyWords(3,map,VideoAddress(MapA),PlaneBytes);
    }
    // The renderer publishes only up to line 258. Spill intentionally
    // starts an unchanged upload outside its normal admission window.
    if (!during && test!=Repeat && test!=Spill) {
        const unsigned y=REG_VCOUNT;
        if (y>=192 && y<=258) {
            ScanStop(channels);
            ScanStart(next,channels);
            r->rearmed=1;
        }
    }
    const unsigned elapsed=Now()-start;
    r->end=REG_VCOUNT;
    if (r->start!=line || (r->rearmed && r->end<192) ||
        (test==Spill && r->end>=192) || (during && r->end>=192) ||
        (!during && test!=Repeat && test!=Spill && !r->rearmed)) r->flags|=1;
    if (!during) while (REG_VCOUNT>=192) {}
    if (test==CurveWork && audio) {
        const u32 run=((u32)SNESDS_MSG_RUN<<28)|cycles;
        while (REG_VCOUNT<16+8*pass) {}
        submitted=Publish(LocalBoth,&run,1);
    }
    if (matrix || test==FourChannels || test==BusyDMA) {
        // Keep the ARM9 reading fresh main-RAM cache lines until VBlank.
        const volatile u32 *p=work;
        u32 sum=0, offset=0;
        while (REG_VCOUNT<192) {
            sum+=p[offset];
            offset=(offset+8)&(COUNT(work)-1);
        }
        sink=sum;
    }
    while (REG_VCOUNT<192) {}
    ScanStop(channels);
    if (REG_DISPCAPCNT & DCAP_ENABLE) {
        r->flags|=2;
        REG_DISPCAPCNT=0;
    }
    if (test==BusyDMA || test==CurveWork) {
        u32 checks=0;
        if (!submitted || !Drain(&checks) || AUDIO->spc_cycles_lo-initial!=cycles)
            r->flags|=16;
    }
    if (ScanMode(test)!=LocalGate && audio && !Switch(LocalGate))
        r->flags|=16;
    CheckCapture(r);
    Add(scanName[test],transfer ? PlaneBytes : 0,pass,elapsed,r->badPixels,
        r->start*1000+r->end,r->flags!=0);
}

static void Scanout(bool audioReady)
{
    scansUsed=0;
    VideoInit();
    vramSetBankD(VRAM_D_LCD);
    vramSetBankG(VRAM_G_LCD);
    ScanTexture();
    for (unsigned i=0; i<385; ++i) work[i]=MODE_1_2D | DISPLAY_BG3_ACTIVE;
    DC_FlushRange(work,385*4);
    const bool audio=audioReady && Switch(LocalGate);
    for (unsigned pass=0; pass<ScanPasses; ++pass) {
        for (unsigned i=0; i<ScanCases; ++i)
            ScanTrial((i+pass)%ScanCases,pass,audio);
    }
    if (!Switch(Stop)) Add("a7_error",0,0,0,0,sequence,1);
    videoSetMode(MODE_2_2D);
    BG_PALETTE[0]=0;
    vramSetBankA(VRAM_A_LCD);
    vramSetBankB(VRAM_B_LCD);
    vramSetBankE(VRAM_E_LCD);
}

static void SaveScans(FILE *f)
{
    fprintf(f,"# scan-v3,test,trial,start,end,rearmed,bad_rows,bad_pixels,first,last,"
              "wrong_y,repeated_y,x_only,old,new,mixed,first_new,last_old,x,expected,actual,flags,stage_ticks,bad_lines,"
              "prior_matrix,prior_origin,prior_row,other_curve\n");
    for (unsigned i=0; i<scansUsed; ++i) {
        const ScanResult *r=&scans[i];
        fprintf(f,"# scan,%s,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,",
                scanName[r->test],r->trial,r->start,r->end,r->rearmed,r->badRows,r->badPixels,
                r->first,r->last,r->wrongY,r->flat,r->wrongX,r->oldRows,r->newRows,
                r->mixed,r->firstNew,r->lastOld,r->column,r->expected,r->actual,r->flags,r->stageTicks);
        for (unsigned y=0; y<ScanLines; ++y)
            if (r->badMask[y/32] & (1u<<(y%32)))
                fprintf(f,"%s%u",y==r->first ? "" : "|",y);
        fprintf(f,",%u,%u,%u,%u\n",r->priorMatrix,r->priorOrigin,r->priorRow,r->other);
    }
}
