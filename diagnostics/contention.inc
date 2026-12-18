// Included by arm9.c so the reference and contended runs use the same kernels.
static volatile u32 confirmed;
static u32 sequence;
static void Confirm(u32 value, void *context)
{
    (void)context;
    confirmed = value;
}

static bool Switch(unsigned mode)
{
    const u32 token = (++sequence << 8) | mode;
    const u32 t = Now();
    if (!fifoSendValue32(Control, token)) return false;
    while (confirmed != token)
        if (Now() - t > Hz) return false;
    return true;
}

static bool Publish(unsigned mode, const u32 *words, unsigned count)
{
    // Only one batch is outstanding. Keep the same producer and consumer
    // cache-line ownership as the shared ARM9 audio backend.
    u32 *ring = (u32 *)(SNESDS_SHARED_ARM9 + SNESDS_RING_OFFSET);
    const u32 w = AUDIO->ring_write, index = w & (SNESDS_RING_WORDS-1);
    const u32 first = count < SNESDS_RING_WORDS-index ? count : SNESDS_RING_WORDS-index;
    memcpy(ring+index, words, first*4);
    DC_FlushRange(ring+index, first*4);
    if (count > first) {
        memcpy(ring, words+first, (count-first)*4);
        DC_FlushRange(ring, (count-first)*4);
    }
    AUDIO->ring_write = w + count;
    DC_FlushRange(AUDIO, 32);
    return mode != Notify || fifoSendValue32(Doorbell, 1);
}

static bool Drain(u32 *checks)
{
    const u32 start = Now(), target = AUDIO->ring_write;
    for (;;) {
        DC_InvalidateRange((void *)&AUDIO->ring_read, 64);
        ++*checks;
        if (AUDIO->ring_read == target) return true;
        if (Now()-start > Hz/2) return false;
        swiDelay(2);
    }
}

static bool FinishMode(unsigned mode, unsigned trial, bool active, u32 batches)
{
    if (!Switch(Stop)) return false;
    DC_InvalidateRange((void *)RESULT7, 32);
    const Arm7Result r = *RESULT7;
    const bool bad = r.mode != mode || !r.elapsed || r.elapsed > 0x3ffffffu ||
        (r.main_pc >> 16) != 0x238 || (r.local_pc >> 24) != 3 ||
        (mode == Notify && (r.notifications != batches || r.loops != batches)) ||
        (mode >= Spin && mode != Notify && !r.loops) ||
        (active && (!r.active || r.loops < batches)) || (!active && r.active);
    // Clock7 runs at bus/64. Store all durations in ARM9 bus ticks.
    Add(active ? "a7_work" : "a7_empty",0,trial,r.elapsed*64,r.loops,mode,bad);
    Add(active ? "a7_dsp_work" : "a7_dsp_empty",0,trial,r.dsp*64,r.notifications,mode,bad);
    if (active) Add("a7_pump",0,trial,r.active*64,batches,mode,bad);
    return !bad;
}

// Match the Thumb read pattern in arm9/hw_trace.c, using synthetic data.
typedef struct { u32 frame, pc; } ProbeSample;
static volatile ProbeSample ALIGNED samples[1024];

static __attribute__((noipa,target("thumb"))) u32 TraceReads(unsigned mask)
{
    const u32 start=Now();
    for (unsigned i=0;i<8192;++i)
        (void)samples[(i*4)&mask].pc;
    return Now()-start;
}

static void BusSweep(unsigned mode, unsigned p)
{
    // Untimed warmups bring the small data and instruction loops into cache.
    sink=ArmSmall(p);
    u32 t=Now(), x=ArmSmall(p);
    Add("bus_hot",256,p,Now()-t,65536,mode,x!=p+65536);
    t=Now(); x=ArmFast(p);
    Add("bus_itcm",256,p,Now()-t,65536,mode,x!=p+65536);
    t=Now(); x=ArmLarge(p);
    Add("bus_arm",16384,p,Now()-t,65536,mode,x!=p+65536);
    t=Now(); x=ThumbLarge(p);
    Add("bus_thumb",16384,p,Now()-t,65536,mode,x!=p+65536);
    for (unsigned i=0;i<3;++i) {
        const unsigned bytes=i==0 ? sizeof fast : i==1 ? 1024 : 16384;
        volatile const u32 *ptr=i ? work : fast;
        const u32 mask=bytes/4-1;
        const u32 expected=16384u*(42u+(bytes/32-1)*4u);
        if (i==1) sink=Reads(ptr,mask,8);
        t=Now(); x=Reads(ptr,mask,8);
        Add(i ? "bus_read" : "bus_dtcm",bytes,p,Now()-t,16384,mode,x!=expected);
    }
    Add("bus_trace",1024,p,TraceReads(127),8192,mode,0);
    Add("bus_trace",8192,p,TraceReads(1023),8192,mode,0);
    memset(output,0xff,Page);
    t=Now();
    memcpy(output,source,Page);
    u32 end=Now();
    Add("bus_copy",Page,p,end-t,1,mode,memcmp(output,source,Page)!=0);
    DC_FlushRange(output,Page);
    memset((void *)VRAM_A,0xff,Page);
    t=Now();
    dmaCopyWords(3,output,(void *)VRAM_A,Page);
    end=Now();
    Add("bus_dma",Page,p,end-t,1,mode,memcmp((void *)VRAM_A,source,Page)!=0);
}

static bool Transactions(unsigned mode, unsigned p)
{
    static u32 packet[64*4];
    u32 batches=0, checks=0;
    if (!Switch(mode)) return false;
    // Transport floor. No ports change and the SPC clock must stand still.
    const u32 observe=(u32)SNESDS_MSG_OBSERVE<<28, before=AUDIO->spc_cycles_lo;
    u32 ackTicks=0, ackMax=0;
    for (unsigned i=0;i<64;++i) {
        const u32 start=Now();
        if (!Publish(mode,&observe,1) || !Drain(&checks)) return false;
        const u32 elapsed=Now()-start;
        ackTicks+=elapsed;
        if (elapsed>ackMax) ackMax=elapsed;
        ++batches;
    }
    Add("ipc_ack",4,p,ackTicks,batches,mode,before!=AUDIO->spc_cycles_lo);
    Add("ipc_ack_max",4,p,ackMax,checks,mode,0);
    // Always send 64 distinct port writes and 8192 SPC cycles. Change only
    // how many writes we publish per round trip. Check every batch's echo.
    for (unsigned group=1;group<=64;group*=8) {
        const u32 initial=AUDIO->spc_cycles_lo;
        u32 total=0, longest=0, publish=0, polls=0, completed=0;
        for (unsigned i=0;i<64;i+=group) {
            for (unsigned j=0;j<group;++j) {
                packet[4*j]=((u32)SNESDS_MSG_PORT<<28)|(i+j+1);
                packet[4*j+1]=packet[4*j+2]=0;
                packet[4*j+3]=((u32)SNESDS_MSG_RUN<<28)|128;
            }
            const u32 start=Now();
            if (!Publish(mode,packet,group*4)) return false;
            publish+=Now()-start;
            if (!Drain(&polls)) return false;
            const u32 elapsed=Now()-start;
            total+=elapsed;
            if (elapsed>longest) longest=elapsed;
            if ((AUDIO->spc_ports&255)!=(i+group) ||
                AUDIO->spc_cycles_lo-initial!=(i+group)*128) return false;
            ++completed;
        }
        batches+=completed;
        Add("ipc_total",group*16,p,total,completed,mode,0);
        Add("ipc_publish",group*16,p,publish,completed,mode,0);
        Add("ipc_wait",group*16,p,total-publish,polls,mode,0);
        Add("ipc_max",group*16,p,longest,1,mode,0);
    }

    // Independent ARM9 memory work while the SPC interpreter is active.
    const u32 cycles=65536, run=((u32)SNESDS_MSG_RUN<<28)|cycles;
    const u32 initial=AUDIO->spc_cycles_lo;
    if (!Publish(mode,&run,1)) return false;
    u32 t=Now(), x=Reads(work,4095,8), elapsed=Now()-t;
    DC_InvalidateRange((void *)&AUDIO->ring_read,32);
    const bool pending=AUDIO->ring_read!=AUDIO->ring_write;
    Add("bus_spc",16384,p,elapsed,16384,mode,x!=16384u*(42+511*4));
    t=Now();
    if (!Drain(&checks) || AUDIO->spc_cycles_lo-initial!=cycles) return false;
    Add("ipc_tail",4,p,Now()-t,pending,mode,0);
    return FinishMode(mode,p,true,batches+1);
}

static bool Contention(void)
{
    fifoSetValue32Handler(Control,Confirm,NULL);
    // Initialize only with ARM7 parked. Keep the two ownership domains clean.
    memset(AUDIO,0,sizeof *AUDIO);
    // Lend VRAM C as the game does. The ARM7 copies its upload code there when it sees the header.
    vramSetBankC(VRAM_C_ARM7_0x06000000);
    AUDIO->magic=SNESDS_SHARED_MAGIC;
    AUDIO->spc_live_ports=1;
    DC_FlushRange(AUDIO,sizeof *AUDIO);
    // Tiny silent SPC loop at $0200. MOV A,$F4 / MOV $F4,A / BRA $0200.
    const u32 boot[]={
        (u32)SNESDS_MSG_RESET<<28, ((u32)SNESDS_MSG_DATA<<28)|0x200, 6,
        0xf4c4f4e4, 0xfa2f, (u32)SNESDS_MSG_UPLOAD<<28, 0x200, 0
    };
    u32 checks=0;
    if (!Switch(Notify) || !Publish(Notify,boot,COUNT(boot)) || !Drain(&checks) ||
        !Switch(Stop)) return false;
    for (unsigned p=0;p<Trials;++p) {
        // Rotate to vary the distance from the most recent VBlank.
        for (unsigned i=0;i<ModeCount-1;++i) {
            const unsigned mode=1+(i+3*p)%(ModeCount-1);
            if (!Switch(mode)) return false;
            BusSweep(mode,p);
            if (!FinishMode(mode,p,false,0)) return false;
            if (mode>=GameNoTick && !Transactions(mode,p)) return false;
        }
    }
    return true;
}
