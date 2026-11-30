/* 宿主机端验证新增 AMG 槽位（日期槽 22、时长槽 3/23）。
 * 构建一张带发行日期和各轨时长的 2 轨专辑，然后遍历容器结构打印
 * 槽位偏移供人工核对。
 */
#include <stdio.h>
#include <string.h>
#include "amg_response.h"

static unsigned char scratch[AMG_MIN_SCRATCH_SIZE];
static unsigned char out[AMG_RECOMMENDED_BUF_SIZE];

int main(void) {
    AmgTrack tracks[2] = {
        { "Track One", NULL, 213 },   /* 3:33 */
        { "Track Two", "Guest Artist", 65540 }, /* 钳制 -> 65535 */
    };
    AmgAlbum album = {
        .albumTitle    = "Test Album",
        .albumArtist   = "Test Artist",
        .albumGenre    = "Rock",
        .tracks        = tracks,
        .trackCount    = 2,
        .releaseDate   = "2000-05-12",
        .totalDuration = 4321,
    };

    int len = buildAmgResponse(&album, scratch, sizeof(scratch), out, sizeof(out));
    if (len < 0) { printf("BUILD FAILED\n"); return 1; }
    printf("body length = %d bytes\n", len);

    /* 外层记录：tag 'A' + LE32 长度 + 专辑容器 */
    printf("tag=%c containerLen=%u\n", out[0],
           (unsigned)out[1] | ((unsigned)out[2] << 8) |
           ((unsigned)out[3] << 16) | ((unsigned)out[4] << 24));

    const unsigned char *c = out + 5;      /* 专辑容器：[字段数][偏移...][数据] */
    int count = c[0];
    printf("album field count = %d\n", count);
    /* 偏移是从容器起点算的绝对偏移（含头部） */
    for (int i = 0; i < count; i++) {
        unsigned off_i = c[1 + i * 4] | (c[1 + i * 4 + 1] << 8) |
                         (c[1 + i * 4 + 2] << 16) | (c[1 + i * 4 + 3] << 24);
        unsigned off_n = c[1 + (i + 1) * 4] | (c[1 + (i + 1) * 4 + 1] << 8) |
                         (c[1 + (i + 1) * 4 + 2] << 16) | (c[1 + (i + 1) * 4 + 3] << 24);
        int flen = (int)off_n - (int)off_i;
        if (i == 22 || i == 23 || i == 9 || i == 1 || i == 4 || i == 3) {
            printf("slot %2d len=%3d text=", i, flen);
            if (flen > 0) printf("%s", (const char *)(c + off_i));
            else printf("(absent)");
            printf("\n");
        }
    }

    /* 断言检查 */
    {
        unsigned off22 = c[1 + 22 * 4] | (c[1 + 22 * 4 + 1] << 8);
        const char *slot22 = (const char *)(c + off22);
        if (strcmp(slot22, "2000-05-12") != 0) { printf("FAIL slot22\n"); return 1; }
        printf("slot22 text = %s  OK\n", slot22);

        /* 专辑总时长：槽 23 的 u16 小端 == 4321 */
        unsigned off23 = c[1 + 23 * 4] | (c[1 + 23 * 4 + 1] << 8);
        unsigned v23 = (unsigned)c[off23] | ((unsigned)c[off23 + 1] << 8);
        if (v23 != 4321) { printf("FAIL slot23: %u\n", v23); return 1; }
        printf("slot23 u16 = %u  OK\n", v23);

        /* 逐层深入：专辑槽 15 -> 组 -> 轨道列表 -> track[0] 字段 3 */
        unsigned off15 = c[1 + 15 * 4] | (c[1 + 15 * 4 + 1] << 8);
        const unsigned char *outer = c + off15;             /* 单元素容器 */
        unsigned g = outer[1] | (outer[2] << 8);            /* 组偏移 */
        const unsigned char *grp = outer + g;               /* 3 个字段 */
        unsigned tl = grp[1] | (grp[2] << 8);               /* 轨道列表偏移 */
        const unsigned char *tlist = grp + tl;              /* N 轨容器 */
        int ntr = tlist[0];
        if (ntr != 2) { printf("FAIL track count: %d\n", ntr); return 1; }
        for (int t = 0; t < ntr; t++) {
            unsigned toff = tlist[1 + t * 4] | (tlist[1 + t * 4 + 1] << 8);
            const unsigned char *trk = tlist + toff;        /* 17 字段轨道 */
            unsigned t3 = trk[1 + 3 * 4] | (trk[1 + 3 * 4 + 1] << 8);
            unsigned t3n = trk[1 + 4 * 4] | (trk[1 + 4 * 4 + 1] << 8);
            int f3len = (int)t3n - (int)t3;
            unsigned dur = 0;
            if (f3len == 2)
                dur = (unsigned)trk[t3] | ((unsigned)trk[t3 + 1] << 8);
            unsigned expect = (t == 0) ? 213u : 65535u;
            if (dur != expect) { printf("FAIL track %d duration: %u\n", t, dur); return 1; }
            printf("track %d duration u16 = %u  OK\n", t, dur);
        }
    }
    printf("ALL CHECKS PASSED\n");
    return 0;
}
