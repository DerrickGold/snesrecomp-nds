#include "snesds_raster_history.h"
#include "snesds_raster_blocks.h"
#include <assert.h>
#include <string.h>
#include <stddef.h>
#include <stdio.h>

#include "snesds_indexed_atlas.h"

#include "snesds_raster_quad.h"
#include "snesds_indexed_layer.h"

static void layers(void) {
    SnesDsRasterQuad q={5,31,5,31,190,192,3};
    SnesDsBackdrop4 h[2];
    assert(SnesDs_Backdrop4(&q,h));
    assert(h->left==1 && h->right==3 && h->top==190 && h->bottom==192 && h->index==3);
    q.lower_left=6;
    assert(!SnesDs_Backdrop4(&q,h));
    q.lower_left=5;
    q.right=q.lower_right=12;
    assert(!SnesDs_Backdrop4(&q,h));

    uint32_t tex[8];
    SnesDsAtlasStrip strips[8];
    SnesDsAtlas4 initial={.pixels=tex,.strips=strips,.limit=8,.capacity=8};
    SnesDsAtlas4 a=initial;
    SrIndexedBlock4 b[4]={0};
    for (unsigned i=0;i<4;++i) {
        b[i].column=1+(i&1);
        b[i].y=190+i/2;
        sr_indexed_write4(&b[i].row,0x33333333,255);
    }
    assert(SnesDs_PlanLayer4(&a,b,4,h,1) && !a.used && !a.count);
    /* A residual cell keeps all eight indices, including the unchanged lanes. */
    for (unsigned lane=0;lane<8;++lane) {
        for (unsigned ink=0;ink<16;++ink) {
            a=initial;
            uint32_t v=0x33333333u^((ink^3u)<<(4*lane));
            sr_indexed_write4(&b[1].row,v,255);
            bool ok=SnesDs_PlanLayer4(&a,b,4,h,1);
            assert(ok==(ink!=0) && a.declined==!ok);
            if (ink && ink!=3) assert(a.count==1 && a.used==1 && tex[0]==v);
        }
        b[1].row.mask=(uint8_t)~(128u>>lane);
        a=initial;
        assert(!SnesDs_PlanLayer4(&a,b,4,h,1) && a.declined);
        a=initial;
        assert(SnesDs_PlanLayer4(&a,b,4,NULL,0) && a.used==4);
    }
    sr_indexed_write4(&b[1].row,0x33333333,255);
    a=initial;
    assert(!SnesDs_PlanLayer4(&a,b,3,h,1) && a.declined);
    a=initial;
    h[1]=h[0];
    assert(!SnesDs_PlanLayer4(&a,b,4,h,2) && a.declined);
    a=initial;
    h[0].bottom=191;
    h[1].top=191;
    assert(SnesDs_PlanLayer4(&a,b,4,h,2) && !a.used);
    a=initial;
    b[1]=b[0];
    assert(!SnesDs_PlanLayer4(&a,b,4,h,2) && a.declined);
    a=initial;
    a.capacity=1;
    b[1].column=2;
    assert(!SnesDs_PlanLayer4(&a,b,4,NULL,0) && a.declined);
}

static void quads(void) {
    SrIndexedRun rows[] = {
        {0,256,192,5,189,9,4,0,0},
        {0,256,192,4,190,11,4,0,0},
        {0,256,192,3,191,13,4,0,0}
    };
    SrIndexedSweep s = {5<<8,13<<8,0xff00,256,8};
    SrRasterCommand c = {SR_RASTER_PAINT,rows,3,&s};
    SnesDsRasterQuad q;
    assert(SnesDs_RasterQuad(&c,&q));
    assert(q.left==6 && q.lower_left==3 && q.right==14 && q.lower_right==17);
    assert(q.top==189 && q.bottom==192 && q.ink==0);
    SnesDsRasterQuad list[3];
    assert(SnesDs_PlanSolidStrips(&c,list,3)==3);
    assert(SnesDs_PlanSolidSweep(&c,list,3)==1 && list[0].lower_right==17);
    assert(!SnesDs_PlanSolidSweep(&c,list,2) && list[0].lower_right==17);
    rows[1].x++;
    assert(!SnesDs_RasterQuad(&c,&q) && q.left==6);
    rows[1].x--;
    rows[1].base++;
    assert(!SnesDs_RasterQuad(&c,&q));
    rows[1].base--;
    c.op=SR_RASTER_READ;
    assert(!SnesDs_RasterQuad(&c,&q));
    c.op=SR_RASTER_PAINT;
    for (unsigned i=0;i<3;++i) rows[i].odd=1;
    assert(sr_raster_sweep_matches(&c) && !SnesDs_RasterQuad(&c,&q));
    assert(!SnesDs_PlanSolidSweep(&c,list,3));
    for (unsigned i=0;i<3;++i) {
        rows[i].odd=0;
        rows[i].x=5+2*i;
        rows[i].count=9;
    }
    s.dleft=s.dright=512;
    assert(sr_raster_sweep_matches(&c) && !SnesDs_RasterQuad(&c,&q));
    assert(SnesDs_PlanSolidSweep(&c,list,3)==3);
    for (unsigned i=0;i<3;++i) {
        assert(list[i].left==rows[i].x && list[i].right==rows[i].x+9 &&
               list[i].top==189+i && list[i].bottom==190+i);
        rows[i].x=0;
        rows[i].count=256;
    }
    s=(SrIndexedSweep){0,255,0,0,0};
    assert(SnesDs_RasterQuad(&c,&q) && q.left==0 && q.right==256);
    rows[0].y++;
    assert(!SnesDs_RasterQuad(&c,&q));
    assert(!SnesDs_RasterQuad(NULL,&q));
}

static void atlas(void) {
    uint32_t tex[64] = {0};
    SnesDsAtlasStrip strips[5];
    SnesDsAtlas4 a = {.pixels=tex, .strips=strips, .capacity=64, .limit=5};
    for (unsigned i=0; i<30; ++i) assert(SnesDs_AtlasAppend4(&a,i,0,i));
    for (unsigned i=0; i<32; ++i) assert(SnesDs_AtlasAppend4(&a,i,1,30+i));
    assert(a.count==3 && a.used==62 && strips[0].cells==30);
    assert(strips[1].cells==2 && strips[1].texel==240 && strips[1].y==1);
    assert(strips[2].cells==30 && strips[2].texel==256 && strips[2].column==2);
    for (unsigned i=0; i<a.used; ++i) assert(tex[i]==i);
    assert(SnesDs_AtlasAppend4(&a,3,191,0xffffffffu));
    assert(SnesDs_AtlasAppend4(&a,5,191,0));
    assert(!SnesDs_AtlasAppend4(&a,6,191,1) && a.declined);
    assert(a.count==5 && a.used==64 && tex[62]==0xffffffffu && !tex[63]);
    a=(SnesDsAtlas4){.pixels=tex, .strips=strips, .capacity=64, .limit=1};
    assert(SnesDs_AtlasAppend4(&a,0,0,1));
    assert(!SnesDs_AtlasAppend4(&a,2,0,2) && a.declined);
    assert(!SnesDs_AtlasAppend4(&a,1,0,2) && a.used==1);
    a.declined=false;
    assert(!SnesDs_AtlasAppend4(&a,32,0,3));
    a.declined=false;
    assert(!SnesDs_AtlasAppend4(&a,0,192,3));
}

static void commands(void) {
    SnesDsRaster list;
    SnesDsStrip rect[4];
    SnesDsTileRaster p;
    SnesDsTile4 tiles[32];
    SrIndexedRun a[2] = {{0,256,192,0,0,1,4,1,2}, {0,256,192,0,1,1,4,1,2}};
    SrRasterCommand c = {SR_RASTER_PAINT, a, 2,NULL};
    SnesDs_RasterBegin(&list, rect, 4);
    assert(SnesDs_RasterCommand(&list, &c) && list.count == 1 && rect[0].bottom == 1);
    a[1].base = 100;
    assert(!SnesDs_RasterCommand(&list, &c) && list.declined);
    assert(!SnesDs_TileRasterCommand(&(SnesDsTileRaster){0}, &c));
    SnesDs_TileRasterBegin(&p, tiles, 1);
    assert(!SnesDs_TileRasterCommand(&p, &c) && p.declined);
    a[1].base = 0;
    assert(!SnesDs_TileRasterCommand(&p, &c));
    SnesDs_TileRasterBegin(&p, tiles, 1);
    assert(SnesDs_TileRasterCommand(&p, &c) && p.count == 1);
    a[1].x = 8;
    assert(!SnesDs_TileRasterCommand(&p, &c) && p.declined);
    c.op = SR_RASTER_READ;
    SnesDs_TileRasterBegin(&p, tiles, 32);
    SnesDs_RasterBegin(&list, rect, 4);
    assert(!SnesDs_TileRasterCommand(&p, &c) && p.declined);
    assert(!SnesDs_RasterCommand(&list, &c) && list.declined);
    c.op = SR_RASTER_PAINT;
    c.count = 1;
    /* Every pair of edge offsets, either dither parity, overlapping
     * zero writes, the rightmost tile and last visible scanline. */
    for (unsigned y = 190; y < 192; ++y) {
        uint8_t ref[256] = {0};
        SnesDs_TileRasterBegin(&p, tiles, 32);
        for (unsigned x = 0; x < 256; ++x) {
            for (unsigned n = 1; n <= 256 - x; ++n) {
                a[0] = (SrIndexedRun){42,256,192,x,y,n,4,n & 15,x & 15};
                assert(SnesDs_TileRasterCommand(&p, &c));
                for (unsigned k = x; k < x + n; ++k)
                    ref[k] = (k ^ y) & 1 ? a[0].odd : a[0].even;
                for (unsigned k = 0; k < 256; ++k) {
                    unsigned slot = p.index[y >> 3][k >> 3];
                    unsigned v = slot ? tiles[slot - 1].row[y & 7] : 0;
                    assert(((v >> (4 * (k & 7))) & 15) == ref[k]);
                }
            }
        }
    }
    a[0].y = 192;
    assert(!SnesDs_TileRasterCommand(&p, &c));
}

static void grid_match(void) {
    static uint16_t ram[32768];
    SnesDsTile4 storage[2];
    SnesDsTileRaster t;
    SrPpuGrid g = {{1,3,2,2,0,2,1,0},32752,4,0,0,0,0};
    SrIndexedRun r = {0,16,16,8,1,1,4,9,9};
    SrRasterCommand c = {SR_RASTER_PAINT,&r,1,NULL};
    SnesDs_TileRasterBegin(&t, storage, 2);
    assert(SnesDs_TileRasterCommand(&t,&c));
    assert(!SnesDs_TileRasterMatches(&t,&g,ram));
    ram[17]=128;
    ram[25]=32768;
    assert(SnesDs_TileRasterMatches(&t,&g,ram));
    ram[0]=1;  /* An implicit empty tile can disagree too. */
    assert(!SnesDs_TileRasterMatches(&t,&g,ram));
    ram[0]=0;
    g.flip_y=1;
    assert(!SnesDs_TileRasterMatches(&t,&g,ram));
    g.flip_y=0;
    g.word=32767;
    assert(!SnesDs_TileRasterMatches(&t,&g,ram));
    g.word=32752;
    t.index[0][1]=2;
    assert(!SnesDs_TileRasterMatches(&t,&g,ram));
}

static void history_checks(void) {
    static uint16_t ram[32768];
    SrPpuGrid grid = {{0,0,2,2,0,2,1,0},16,4,0,0,0,0};
    SnesDsTile4 tiles[3][2];
    SnesDsTileRaster slots[3];
    for (unsigned i=0; i<3; ++i) SnesDs_TileRasterBegin(&slots[i],tiles[i],2);
    SrTransfer copies[4] = {0};
    SnesDsRasterHistory h = {slots,3,0,copies,4,false};
    SrIndexedRun r = {0,16,16,0,0,1,4,1,1};
    SrRasterCommand c = {SR_RASTER_PAINT,&r,1,NULL};
    ram[16] = 128;
    assert(SnesDs_RasterRecord(&h,&c));
    r.base = 128;
    assert(SnesDs_RasterRecord(&h,&c));
    SnesDs_RasterCopy(&h,32,0,64);
    assert(!SnesDs_RasterResolve(&h,&grid,ram));
    SnesDs_RasterCopy(&h,96,64,64);
    r.base = 0;
    assert(SnesDs_RasterRecord(&h,&c));
    assert(SnesDs_RasterResolve(&h,&grid,ram) == slots);
    ram[75] = 1;
    assert(!SnesDs_RasterResolve(&h,&grid,ram));
    ram[75] = 0;
    c.op = SR_RASTER_READ;
    assert(!SnesDs_RasterRecord(&h,&c));
    assert(SnesDs_RasterResolve(&h,&grid,ram) == slots);
    c.op = SR_RASTER_PAINT;
    r.base = 128;
    assert(SnesDs_RasterRecord(&h,&c));
    assert(!SnesDs_RasterResolve(&h,&grid,ram));
    SnesDs_RasterCopy(&h,32,0,128);
    assert(SnesDs_RasterResolve(&h,&grid,ram) == slots+2);
    sr_transfer_forget(copies,4,88,1);
    assert(!SnesDs_RasterResolve(&h,&grid,ram));
    SnesDs_RasterCopy(&h,32,0,128);
    c.op = SR_RASTER_RESET;
    assert(!SnesDs_RasterRecord(&h,&c));
    assert(!SnesDs_RasterResolve(&h,&grid,ram));
    c.op = SR_RASTER_PAINT;
    r.bits = 8;
    assert(!SnesDs_RasterRecord(&h,&c));
}

static void blocks4(void) {
    SnesDsRasterRows rows;
    SnesDsStrip out[512];
    SrIndexedBlock4 blocks[64] = {0};
    uint8_t expected[2][256], seen[2][256];
    unsigned state = 17;
    for (unsigned n = 0; n < 512; ++n) {
        bool transparent = n & 1;
        memset(expected, 255, sizeof expected);
        memset(seen, 255, sizeof seen);
        for (unsigned i = 0; i < 64; ++i) {
            SrIndexedBlock4 *b = &blocks[i];
            b->column = i%32;
            b->y = i/32;
            b->row.mask = (uint8_t)(n/2 + 27*i);
            for (unsigned j = 0; j < 4; ++j) {
                state = state*1664525u + 1013904223u;
                b->row.pair[j] = (uint8_t)(state >> 24);
            }
            for (unsigned j = 0; j < 8; ++j) {
                unsigned c = b->row.pair[j/2] >> (4*(j&1)) & 15;
                if ((b->row.mask & (128u>>j)) && (c || !transparent))
                    expected[b->y][8*b->column+j] = (uint8_t)c;
            }
        }
        assert(SnesDs_RasterBlocks4(&rows,out,512,blocks,64,4096,256,2,transparent));
        assert(rows.list.base==4096 && rows.list.bits==4 && !rows.list.declined);
        for (unsigned i = 0; i < rows.list.count; ++i) {
            SnesDsStrip s = out[i];
            assert(s.top<=s.bottom && s.bottom<2 && s.left<=s.right);
            for (unsigned y = s.top; y <= s.bottom; ++y)
                for (unsigned x = s.left; x <= s.right; ++x) {
                    assert(seen[y][x]==255);
                    seen[y][x]=(uint8_t)SnesDs_RasterIndex(&rows.list,s,x,y);
                }
        }
        assert(!memcmp(seen,expected,sizeof seen));
    }
    for (unsigned i = 0; i < 64; ++i) memset(&blocks[i].row,255,sizeof blocks[i].row);
    assert(SnesDs_RasterBlocks4(&rows,out,1,blocks,64,0,256,2,true));
    assert(rows.list.count==1 && !out[0].left && out[0].right==255 && out[0].bottom==1);
    blocks[1].row.mask=0x7f;
    assert(!SnesDs_RasterBlocks4(&rows,out,1,blocks,64,0,256,2,true) && rows.list.declined);
    blocks[1].column=0;
    assert(!SnesDs_RasterBlocks4(&rows,out,512,blocks,2,0,256,2,true) && rows.list.declined);
    assert(!SnesDs_RasterBlocks4(&rows,out,512,blocks+32,1,0,256,1,true));
    assert(!SnesDs_RasterBlocks4(&rows,out,512,blocks+31,1,0,248,2,true));
    assert(!SnesDs_RasterBlocks4(&rows,out,512,NULL,1,0,256,2,true));
    assert(!SnesDs_RasterBlocks4(&rows,NULL,1,blocks,1,0,256,2,true));
    assert(SnesDs_RasterBlocks4(&rows,NULL,0,NULL,0,0,256,2,true) && !rows.list.count);
}

int main(void) {
    blocks4();
    history_checks();
    grid_match();
    quads();
    atlas();
    layers();
    commands();
    SnesDsRaster plan;
    SnesDsStrip buf[2];
    SrIndexedRun r = {0, 256, 192, 4, 10, 2, 4, 6, 0};
    SnesDs_RasterBegin(&plan, buf, 2);
    assert(SnesDs_RasterAppend(&plan, SR_RASTER_EMPTY, NULL) && !plan.count);
    assert(SnesDs_RasterAppend(&plan, SR_RASTER_RUN, &r));
    r.x = 6;
    assert(SnesDs_RasterAppend(&plan, SR_RASTER_RUN, &r));
    r.x = 4; r.count = 4; r.y++;
    assert(SnesDs_RasterAppend(&plan, SR_RASTER_RUN, &r));
    assert(plan.count == 1 && buf[0].left == 4 && buf[0].right == 7 && buf[0].ink == 6 &&
           buf[0].top == 10 && buf[0].bottom == 11);
    r.x = 8;
    assert(SnesDs_RasterAppend(&plan, SR_RASTER_RUN, &r) && plan.count == 2);
    r.odd = 1;
    assert(!SnesDs_RasterAppend(&plan, SR_RASTER_RUN, &r) && plan.declined);
    assert(!SnesDs_RasterAppend(&plan, SR_RASTER_EMPTY, NULL));
    SnesDs_RasterBegin(&plan, buf, 2);
    assert(SnesDs_RasterAppend(&plan, SR_RASTER_RUN, &r));
    r.base++;
    assert(!SnesDs_RasterAppend(&plan, SR_RASTER_RUN, &r));
    SnesDs_RasterBegin(&plan, buf, 2);
    assert(!SnesDs_RasterAppend(&plan, SR_RASTER_UNSUPPORTED, NULL));
    SnesDs_RasterBegin(&plan, buf, 2);
    r.x = 0; r.count = 256; r.y = 191; r.even = r.odd = 0;
    assert(SnesDs_RasterAppend(&plan, SR_RASTER_RUN, &r) && buf[0].right == 255 && buf[0].ink == 0);
    r.y++;
    assert(!SnesDs_RasterAppend(&plan, SR_RASTER_RUN, &r));
    SnesDs_RasterBegin(&plan, buf, 2);
    r.y = 0; r.bits = 8;
    assert(!SnesDs_RasterAppend(&plan, SR_RASTER_RUN, &r));
    _Static_assert(sizeof(SnesDsStrip)==5, "strip budget changed");
    for (unsigned ink=0; ink<256; ++ink) {
        SnesDs_RasterBegin8(&plan, buf, 2);
        r.y=0; r.even=r.odd=(uint8_t)ink;
        assert(SnesDs_RasterAppend(&plan, SR_RASTER_RUN, &r));
        r.y++;
        assert(SnesDs_RasterAppend(&plan, SR_RASTER_RUN, &r));
        assert(plan.count==1 && buf[0].ink==ink && buf[0].bottom==1);
        assert(SnesDs_RasterIndex(&plan,buf[0],0,0)==ink);
        assert(SnesDs_RasterIndex(&plan,buf[0],0,1)==ink);
        r.odd^=1;
        assert(!SnesDs_RasterAppend(&plan, SR_RASTER_RUN, &r) && plan.declined);
    }
    SnesDs_RasterBegin8(&plan, buf, 2);
    r.bits=4; r.even=r.odd=2;
    assert(!SnesDs_RasterAppend(&plan, SR_RASTER_RUN, &r));
    SnesDs_RasterBegin(&plan, buf, 2);
    r.odd=9;
    assert(SnesDs_RasterAppend(&plan, SR_RASTER_RUN, &r));
    assert(SnesDs_RasterIndex(&plan,buf[0],1,1)==2);
    assert(SnesDs_RasterIndex(&plan,buf[0],0,1)==9);
    SnesDsRasterRows rows;
    SnesDs_RasterRowsBegin(&rows,buf,2,true);
    r.bits=8; r.even=r.odd=243; r.count=1;
    for (unsigned y=0;y<192;y++) {
        r.y=y;
        r.x=0;
        assert(SnesDs_RasterRowsAppend(&rows,&r));
        r.x=255;
        assert(SnesDs_RasterRowsAppend(&rows,&r));
    }
    assert(rows.list.count==2 && buf[0].bottom==191 && buf[1].bottom==191);
    assert(!SnesDs_RasterRowsAppend(&rows,&r) && rows.list.declined);
    SnesDs_RasterRowsBegin(&rows,buf,2,true);
    r.y=3;
    assert(SnesDs_RasterRowsAppend(&rows,&r));
    r.y=5;
    assert(SnesDs_RasterRowsAppend(&rows,&r) && rows.list.count==2);
    r.y=4;
    assert(!SnesDs_RasterRowsAppend(&rows,&r));
    SnesDs_RasterRowsBegin(&rows,buf,2,false);
    r.bits=2; r.even=3; r.odd=1; r.x=4; r.count=10; r.y=7;
    assert(SnesDs_RasterRowsAppend(&rows,&r));
    r.y++; r.count=9;
    assert(SnesDs_RasterRowsAppend(&rows,&r) && rows.list.count==2);
    r.x=12;
    assert(!SnesDs_RasterRowsAppend(&rows,&r));
    SnesDs_RasterRowsBegin(&rows,buf,1,true);
    r.bits=8; r.x=0; r.even=r.odd=0;
    assert(SnesDs_RasterRowsAppend(&rows,&r));
    r.y++; r.even=r.odd=255;
    assert(!SnesDs_RasterRowsAppend(&rows,&r) && rows.list.declined);
    assert(!SnesDs_RasterRowsAppend(&rows,&r));
    puts("Raster plan checks passed");
}
