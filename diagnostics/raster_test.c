#include "snesds_raster.h"
#include <assert.h>
#include <stddef.h>
#include <stdio.h>

int main(void) {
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
