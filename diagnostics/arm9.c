// Standalone retail DS probe. Store results in RAM until all timed sections finish.
#include <nds.h>
#include <nds/arm9/cp15.h>
#include <fat.h>
#include <filesystem.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include "contention.h"
#include "../arm9/video_updates.h"

// Reserve the same RAM for the ring and ARM7-private data as the stock port.
extern char *fake_heap_end;
__attribute__((constructor(101))) static void CapHeap(void)
{
    fake_heap_end=(char *)SNESDS_SHARED_ARM9;
}

#define COUNT(a) (sizeof(a)/sizeof((a)[0]))
#define ALIGNED __attribute__((aligned(32)))
enum { Hz = 33513982, Trials = 5, Page = 24576 };
static const struct { unsigned offset, bytes, packed; } pairs[] = {
#include "pairs.inc"
};
asm(".pushsection .rodata\n.balign 32\nfixture: .incbin \"nitro/timing.bin\"\nfixture_end:\n.popsection");
extern const u8 fixture[], fixture_end[];
static u8 ALIGNED source[32768], output[32768];
static u32 ALIGNED work[16384];
static u32 DTCM_BSS fast[512];
static volatile u32 sink, ack;
static unsigned errors, used;
static struct Result {
    const char *test;
    unsigned bytes, pass, ticks, ops, aux, bad;
} rows[4900];
static const char *volume;

static u32 Now(void)
{
    u16 hi, lo;
    do { hi = TIMER_DATA(1); lo = TIMER_DATA(0); } while (hi != TIMER_DATA(1));
    return (u32)hi << 16 | lo;
}

static void Add(const char *name, unsigned size, unsigned trial, unsigned ticks,
                unsigned count, unsigned detail, unsigned bad)
{
    if (used >= COUNT(rows)) { ++errors; return; }
    rows[used++] = (struct Result){name, size, trial, ticks, count, detail, bad};
    if (bad) ++errors;
}

// Same arithmetic, different instruction footprints. No runtime code generation.
#define STREAM(name, mode, instruction, n) \
    __attribute__((noinline, target(mode))) static u32 name##Body(u32 x) { \
        asm volatile(".rept " #n "\n" instruction "\n.endr" : "+l"(x) :: "cc"); \
        return x; \
    } \
    __attribute__((noinline,target(mode))) static u32 name(u32 x) { \
        for (unsigned i = 0; i < 65536 / n; ++i) x=name##Body(x); \
        return x; \
    }
STREAM(ArmSmall, "arm", "add %0,%0,#1", 64)
STREAM(ArmLarge, "arm", "add %0,%0,#1", 4096)
STREAM(ThumbSmall, "thumb", "add %0,#1", 128)
STREAM(ThumbLarge, "thumb", "add %0,#1", 8192)
ITCM_CODE STREAM(ArmFast, "arm", "add %0,%0,#1", 64)

static void Stream(const char *name, unsigned bytes, unsigned pass, u32 (*fn)(u32))
{
    const u32 start = Now();
    u32 value = fn(pass);
    Add(name, bytes, pass, Now()-start, 65536, 0, value != pass+65536);
}

static ITCM_CODE __attribute__((noinline)) u32 Reads(volatile const u32 *p, u32 mask, u32 stride)
{
    u32 x = 0;
    for (unsigned i = 0; i < 16384; ++i) x += p[(i*stride)&mask];
    return x;
}

static void Memory(void)
{
    vramSetBankA(VRAM_A_LCD);
    for (unsigned i = 0; i < COUNT(work); ++i) work[i] = i + 42;
    memcpy(fast, work, sizeof fast);
    memcpy(source, work, sizeof source);
    for (unsigned p = 0; p < Trials; ++p) {
        Stream("arm",256,p,ArmSmall);
        Stream("arm",16384,p,ArmLarge);
        Stream("thumb",256,p,ThumbSmall);
        Stream("thumb",16384,p,ThumbLarge);
        Stream("itcm",256,p,ArmFast);
        for (unsigned i = 0; i < 6; ++i) {
            unsigned bytes = i == 0 ? sizeof fast : (1024u << (i-1));
            for (u32 stride = 1; stride <= 8; stride *= 8) {
                u32 start = Now();
                sink = Reads(i ? work : fast, bytes/4-1, stride);
                Add(i ? "main_read" : "dtcm_read", bytes,p,Now()-start,16384,stride*4,0);
            }
        }
        for (unsigned n = 512; n <= Page; n = n==512 ? 4096 : n==4096 ? Page : Page+1) {
            memset(output,0xff,n);
            u32 start = Now();
            memcpy(output, source, n);
            u32 stop = Now();
            Add("memcpy",n,p,stop-start,1,0,memcmp(output,source,n)!=0);
            start = Now();
            DC_FlushRange(output,n);
            Add("clean_range",n,p,Now()-start,1,0,0);
            memset((void *)VRAM_A,0xff,n);
            start = Now();
            dmaCopyWords(3,output,(void *)VRAM_A,n);
            stop = Now();
            Add("dma_vram",n,p,stop-start,1,0,memcmp((const void *)VRAM_A,source,n)!=0);
            memset((void *)VRAM_A,0xff,n);
            start = Now();
            memcpy((void *)VRAM_A,source,n);
            stop = Now();
            Add("cpu_vram",n,p,stop-start,1,0,memcmp((const void *)VRAM_A,source,n)!=0);
            start = Now();
            memcpy(output, source, n);
            DC_FlushRange(output,n);
            IC_InvalidateRange(output,n);
            Add("page_publish",n,p,Now()-start,1,0,0);
        }
    }
}

static void Reply(u32 n, void *user) { (void)user; ack=n; }
static void Ping(void)
{
    fifoSetValue32Handler(FIFO_USER_01,Reply,NULL);
    for (unsigned p=0; p<Trials; ++p) {
        unsigned count=0;
        u32 start=Now();
        for (;count<256;++count) {
            const u32 token=p*256+count+1;
            if (!fifoSendValue32(FIFO_USER_01,token)) break;
            while (ack!=token && Now()-start<Hz/2) {}
            if (ack!=token) break;
        }
        Add("fifo_ping",4,p,Now()-start,count,0,count!=256);
        if (count!=256) break;
    }
}


#include "contention.inc"

// Stream the same register groups as the Mode 7 path. A second table covers
// one missed restart. The last row resets the controls for line zero.
static u32 ALIGNED affine[385*11], scroll[385*4], bg[385*2], display[385];
static void Arm(unsigned ch, u32 *src, volatile void *dest, unsigned words)
{
    for (unsigned i=0;i<words;++i) ((volatile u32 *)dest)[i]=src[i];
    dmaSetParams(ch,src+words,(void *)dest,
                 DMA_ENABLE|DMA_REPEAT|DMA_START_HBL|DMA_32_BIT|DMA_DST_RESET|words);
}
// Poll stable visible lines. Keep the tested stream armed for a second frame
// to check row-zero recovery when a VBlank restart is skipped.
static void CheckLines(const char *name, unsigned p, unsigned channels, unsigned bytes)
{
    while (REG_VCOUNT>=192) {}
    unsigned checked=0,mismatch=0,prior=999;
    const u32 start=Now();
    while (REG_VCOUNT<192) {
        const unsigned y=REG_VCOUNT;
        if (y>=192 || y==prior || (REG_DISPSTAT & DISP_IN_HBLANK)) continue;
        const u32 ctrl=REG_DISPCNT, cnt=REG_BG3CNT;
        if (REG_VCOUNT!=y || (REG_DISPSTAT & DISP_IN_HBLANK)) continue;
        prior=y;
        ++checked;
        if ((channels>=4 && ((ctrl^display[y])&DISPLAY_WIN0_ON)) ||
            (channels>=3 && (cnt&3)!=(y&3))) ++mismatch;
    }
    Add(name,bytes,p,Now()-start,checked,channels,mismatch);
}

static void StartRaster(unsigned words, unsigned channels)
{
    if (channels) Arm(0,affine,words==11 ? &REG_BG2PA : &REG_BG3PA,words);
    if (channels>=2) Arm(1,scroll,&REG_BG0HOFS,4);
    if (channels>=3) Arm(2,bg,&REG_BG0CNT,2);
    if (channels>=4) Arm(3,display,&REG_DISPCNT,1);
}

static void Raster(unsigned words, unsigned channels)
{
    memset(affine,0,sizeof affine);
    memset(scroll,0,sizeof scroll);
    for (unsigned i=0;i<385;++i) {
        const unsigned line=i%192;
        display[i]=MODE_2_2D | ((line&1) ? DISPLAY_WIN0_ON : 0);
        bg[2*i]=line&3;
        bg[2*i+1]=(line&3)<<16;
        if (words) affine[i*words]=0x100;
    }
    DC_FlushRange(affine,sizeof affine);
    DC_FlushRange(scroll,sizeof scroll);
    DC_FlushRange(bg,sizeof bg);
    DC_FlushRange(display,sizeof display);
    for (unsigned p=0;p<Trials;++p) {
        swiWaitForVBlank();
        u32 start=Now();
        unsigned entry=REG_VCOUNT;
        StartRaster(words,channels);
        const u32 arm_ticks=Now()-start;
        const unsigned end=REG_VCOUNT;
        const unsigned bytes=4*(words+(channels>=2?4:0)+(channels>=3?2:0)+(channels>=4?1:0));
        Add("raster_arm",bytes,p,arm_ticks,channels,entry*1000+end,entry<192||end<192);
        CheckLines("raster_lines",p,channels,bytes);
        CheckLines("raster_repeat",p,channels,bytes);
        for (unsigned ch=0;ch<channels;++ch) dmaStopSafe(ch);
        swiWaitForVBlank();
        StartRaster(words,channels);
        while (REG_VCOUNT>=192) {}
        start=Now();
        unsigned loops=0;
        const volatile u32 *ptr=work;
        u32 x=0;
        while (REG_VCOUNT<192) {
            for (unsigned i=0;i<32;++i) x+=ptr[(loops+i*8)&4095];
            loops+=32;
        }
        const u32 elapsed=Now()-start;
        sink=x;
        for (unsigned ch=0;ch<channels;++ch) dmaStopSafe(ch);
        Add("raster_reads",bytes,p,elapsed,loops,channels,0);
    }
}

#include "video.inc"
#include "scan.inc"
#include "irq.inc"
#include "swap.inc"

static void Cadence(void)
{
    // Wait for each visible-to-blank edge, using the same timer as every
    // other measurement. Polling costs a few ticks on the sampled boundary.
    swiWaitForVBlank();
    while (REG_VCOUNT>=192) {}
    while (REG_VCOUNT<192) {}
    u32 previous=Now();
    for (unsigned i=0;i<Trials;++i) {
        while (REG_VCOUNT>=192) {}
        u32 visible=Now();
        while (REG_VCOUNT<192) {}
        u32 end=Now();
        Add("refresh",0,i,end-previous,1,visible-previous,0);
        previous=end;
    }
}

static bool ReadAt(FILE *f, unsigned pos, unsigned n)
{
    return fseek(f,(long)pos,SEEK_SET)==0 && fread(source,1,n,f)==n;
}

static void Pairs(FILE *f, bool nitro)
{
    for (unsigned p=0;p<Trials;++p) {
        for (unsigned j=0;j<COUNT(pairs);++j) {
            const unsigned i=(j*5+p)%COUNT(pairs);
            const unsigned n=pairs[i].bytes, offset=pairs[i].offset, size=pairs[i].packed;
            // Alternate order to reduce file positioning bias.
            for (unsigned k=0;k<2;++k) {
                const bool lz=(k+p)%2;
                const unsigned bytes=lz?size:n;
                const unsigned pos=offset+(lz?n:0);
                memset(source,0,sizeof source);
                memset(output,0,sizeof output);
                const u32 start=Now();
                const bool ok=ReadAt(f,pos,bytes);
                const u32 dt=Now()-start;
                // Check every compressed byte before invoking the BIOS.
                const bool bad=!ok || memcmp(source,fixture+pos,bytes)!=0;
                if (!lz) {
                    Add(nitro?"nitro_raw":"fat_raw",n,p,dt,1,size,bad);
                    continue;
                }
                Add(nitro?"nitro_packed":"fat_packed",n,p,dt,1,size,bad);
                if (bad) continue;
                const u32 t=Now();
                swiDecompressLZSSWram(source,output);
                const u32 decode=Now()-t;
                const bool wrong=memcmp(output,fixture+offset,n)!=0;
                Add("bios_lz10",n,p,decode,1,size,wrong);
                Add(nitro?"nitro_lz_total":"fat_lz_total",n,p,dt+decode,1,size,wrong);
            }
        }
    }
}

static void Storage(bool nitro, bool fat)
{
    FILE *f=nitro ? fopen("nitro:/timing.bin","rb") : NULL;
    if (f) { Pairs(f,true); fclose(f); }
    else printf("NitroFS unavailable\n");
    if (!fat) return;
    // Only remove a temporary file created by this run.
    char path[48];
    for (unsigned i=0;i<100;++i) {
        snprintf(path,sizeof path,"%s:/sdpr%04u.tmp",volume,i);
        FILE *probe=fopen(path,"rb");
        if (probe) { fclose(probe); continue; }
        if (errno!=ENOENT) break;
        f=fopen(path,"wb");
        if (!f) break;
        const unsigned bytes=(uintptr_t)fixture_end-(uintptr_t)fixture;
        const u32 start=Now();
        bool ok=fwrite(fixture,1,bytes,f)==bytes;
        if (fclose(f)!=0) ok=false;
        Add("fat_write_close",bytes,0,Now()-start,1,0,!ok);
        if (ok) {
            f=fopen(path,"rb");
            if (f) { Pairs(f,false); fclose(f); }
            else ++errors;
        }
        if (remove(path)!=0) ++errors;
        return;
    }
    printf("Scratch file unavailable\n");
}


static bool Save(void)
{
    char path[64];
    snprintf(path,sizeof path,"%s:/snesds-timing.csv",volume);
    FILE *f=fopen(path,"a");
    if (!f) return false;
    fprintf(f,"# snesds-timing-v1,hz,%d,rows,%u,flagged,%u\n",Hz,used,errors);
    fprintf(f,"# arm7-v2,1,sleep,2,spin,3,game_no_tick,4,game,5,main_gate,6,local_gate,7,fifo\n");
    fprintf(f,"# scan-loads-v1,ARM7 gates,affine VRAM G,vertical step\n");
    fprintf(f,"# irq-v1,%u,main,%u,local,%u,input224,%u,quiet\n",
            LocalGate,LocalBoth,LateInput,QuietInput);
    fprintf(f,"# video-v3,1,blank,2,draw,3,raster_draw,4,audio_draw,5,audio_blank\n");
    fprintf(f,"# cp15,control,%08x,icache,%08x,dcache,%08x,buffer,%08x,itcm,%08x,dtcm,%08x\n",
            (unsigned)CP15_GetControl(),(unsigned)CP15_GetInstructionCachable(),
            (unsigned)CP15_GetDataCachable(),(unsigned)CP15_GetDataBufferable(),
            (unsigned)CP15_GetITCM(),(unsigned)CP15_GetDTCM());
    for (unsigned i=0;i<8;++i) fprintf(f,"# region,%u,%08x\n",i,(unsigned)CP15_GetRegion(i));
    SaveScans(f);
    SaveSwaps(f);
    fprintf(f,"test,bytes,trial,ticks,operations,detail,errors\n");
    for (unsigned i=0;i<used;++i) {
        const struct Result *r=rows+i;
        fprintf(f,"%s,%u,%u,%u,%u,%u,%u\n",r->test,r->bytes,r->pass,r->ticks,r->ops,r->aux,r->bad);
    }
    fprintf(f,"# end\n");
    bool success=!ferror(f);
    return fclose(f)==0 && success;
}

int main(void)
{
    // Keep the text in bank H, like the game. The ARM7 borrows bank C later.
    videoSetModeSub(MODE_0_2D);
    vramSetBankH(VRAM_H_SUB_BG);
    consoleInit(NULL,0,BgType_Text4bpp,BgSize_T_256x256,15,0,false,true);
    videoSetMode(MODE_2_2D);
    REG_WININ=REG_WINOUT=0x3f3f;
    TIMER_CR(0)=TIMER_CR(1)=0;
    TIMER_DATA(0)=TIMER_DATA(1)=0;
    TIMER_CR(1)=TIMER_ENABLE|TIMER_CASCADE;
    TIMER_CR(0)=TIMER_ENABLE|TIMER_DIV_1;
    volume=isDSiMode()?"sd":"fat";
    const bool nitro=nitroFSInit(NULL);
    const bool fat=fatInit(2,false);
    do {
        consoleClear();
        printf("SNESDS timing v3.3 3D\n\n");
        used=errors=scansUsed=swapsUsed=0;
        for (unsigned i=0; i<4; ++i) swiWaitForVBlank();
        scanKeys();
        if (keysHeld() & KEY_R) {
            // R held: only the 3D checks, in under two minutes.
            printf("3D and 2D publication only\n");
            Swaps(Contention());
            goto done;
        }
        printf("CPU, memory and VRAM\n");
        Memory();
        printf("ARM7 FIFO\n");
        Ping();
        printf("ARM7 contention and SPC\n");
        const bool audioReady=Contention();
        if (!audioReady) {
            Switch(Stop);
            Add("a7_error",0,0,0,0,sequence,1);
            printf("ARM7 check failed\n");
        }
        printf("HBlank and DMA\n");
        Cadence();
        Raster(0,0);
        Raster(4,1);
        Raster(4,4);
        Raster(5,4);
        Raster(11,4);
        printf("Video uploads\n");
        Video(audioReady);
        printf("Checking affine pixels\n");
        Scanout(audioReady);
        printf("Checking VBlank and input IRQs\n");
        InputTiming(audioReady);
        printf("Checking 3D and 2D publication\n");
        Swaps(audioReady);
        printf("Storage and BIOS LZ10\n");
        Storage(nitro,fat);
done:
        printf("%u rows, %u flagged\n",used,errors);
        if (fat && Save()) printf("\nSaved to card root\nsnesds-timing.csv\n");
        else printf("\nSave failed. Check DLDI.\n");
        printf("\nA to repeat, or power off.\n");
        do { swiWaitForVBlank(); scanKeys(); } while (!(keysDown() & KEY_A));
    } while (1);
}
