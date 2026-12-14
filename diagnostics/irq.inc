// Compare the input IRQ at both sides of the VBlank boundary. The ARM7
// switches only between trials. No card writes or console output are timed.
static const unsigned inputModes[] = { LocalGate, LocalBoth, LateInput, QuietInput };
enum { InputPasses = 8, InputRows = 7 };
_Static_assert(COUNT(rows) >= 1500 + COUNT(videoCases)*Trials*(LoadCount-1) +
               COUNT(scans) + InputPasses*COUNT(inputModes)*InputRows, "reserve IRQ timing rows");

static volatile struct {
    unsigned first, copied, last, uploadTicks, restartTicks;
    bool armed, done;
} publish;

static void PublishIrq(void)
{
    if (!publish.armed) return;
    publish.armed=false;
    // Match the split renderer's ordinary OAM and palette transfers on
    // channel 3, keeping the three display streams armed until publication.
    publish.first=REG_VCOUNT;
    const u32 start=Now();
    dmaCopyWords(3,source,OAM,1024);
    dmaCopyWords(3,source+1024,BG_PALETTE,512);
    dmaCopyWords(3,source+1536,SPRITE_PALETTE,512);
    const u32 middle=Now();
    publish.copied=REG_VCOUNT;
    ScanStop(3);
    ScanStart(affine,3);
    publish.restartTicks=Now()-middle;
    publish.last=REG_VCOUNT;
    publish.uploadTicks=middle-start;
    publish.done=true;
}

// Stop at the first check after a burst crosses the chosen line. A slow
// interrupt or shared RAM stall shows up as overshoot at the trailing edge.
static void EdgeReads(const char *name, unsigned line, unsigned mode, unsigned pass)
{
    const volatile u32 *p=work;
    unsigned offset=0, sum=0;
    while (REG_VCOUNT<line-8) {}
    const unsigned first=REG_VCOUNT;
    const u32 start=Now();
    while (REG_VCOUNT<line) {
        for (unsigned j=0; j<32; ++j) sum+=p[(offset+j*8)&4095];
        offset+=32;
    }
    const u32 elapsed=Now()-start;
    const unsigned end=REG_VCOUNT;
    sink=sum;
    Add(name,0,pass,elapsed,first*1000+end,mode,first!=line-8 || end<line || !offset);
}

static bool InputTrial(unsigned mode, unsigned pass)
{
    // Start after both possible input lines. The first refresh measures
    // read bursts alone. The second measures publication in an ARM9 IRQ.
    swiWaitForVBlank();
    while (REG_VCOUNT>=192 && REG_VCOUNT<240) {}
    if (!Switch(mode)) return false;
    while (REG_VCOUNT>=192) {}
    EdgeReads("irq_read160",160,mode,pass);
    EdgeReads("irq_read192",192,mode,pass);
    EdgeReads("irq_read224",InputLine,mode,pass);
    ScanStart(affine,3);
    publish.done=false;
    publish.armed=true;
    while (REG_VCOUNT>=192) {}
    while (REG_VCOUNT<192) {}
    while (REG_VCOUNT>=192 && REG_VCOUNT<240) {}
    publish.armed=false;
    ScanStop(3);
    if (!Switch(Stop)) return false;
    DC_InvalidateRange((void *)INPUT7,32);
    const InputResult keys=*INPUT7;
    const bool local=mode!=LocalGate;
    const unsigned expected=mode==LateInput ? InputLine : 192;
    const bool wrong=keys.mode!=mode || keys.vector>>24!=(local ? 3u : 2u) ||
        keys.shared_ticks==local || keys.calls!=(mode==QuietInput ? 0u : 2u) ||
        (keys.calls && (keys.first<expected || keys.first>=expected+8 ||
                        keys.last<expected || keys.last>=expected+8));
    Add("irq_input",0,pass,keys.ticks*64,keys.calls,mode,wrong);
    const bool late=!publish.done || publish.first<192 || publish.first>199 ||
        publish.copied<publish.first || publish.last<publish.copied || publish.last>258;
    Add("irq_upload",2048,pass,publish.uploadTicks,publish.first*1000+publish.copied,mode,late);
    Add("irq_restart",0,pass,publish.restartTicks,publish.copied*1000+publish.last,mode,late);
    Add("irq_publish",2048,pass,publish.uploadTicks+publish.restartTicks,
        publish.first*1000+publish.last,mode,late || wrong);
    return true;
}

static void InputTiming(bool ready)
{
    if (!ready) return;
    VideoInit();
    memset(source,0,2048);
    DC_FlushRange(source,2048);
    irqSet(IRQ_VBLANK,PublishIrq);
    for (unsigned pass=0; pass<InputPasses; ++pass)
        for (unsigned i=0; i<COUNT(inputModes); ++i) {
            const unsigned mode=inputModes[(i+pass)%COUNT(inputModes)];
            if (!InputTrial(mode,pass)) {
                Add("irq_error",0,pass,0,0,mode,1);
                goto stop;
            }
        }
stop:
    irqSet(IRQ_VBLANK,NULL);
    if (!Switch(Stop)) Add("a7_error",0,0,0,0,sequence,1);
    videoSetMode(MODE_2_2D);
    vramSetBankA(VRAM_A_LCD);
    vramSetBankB(VRAM_B_LCD);
    vramSetBankE(VRAM_E_LCD);
}
