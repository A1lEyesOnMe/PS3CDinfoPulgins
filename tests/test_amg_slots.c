/* 槽位取值契约：轨道字段 3（时长 u16）、专辑结构性槽 6/7/11/28/29、
 * 槽 0 的"存在但空串"语义、coverRefId=0 时图像槽缺席。
 * 这些是 XMB 显示与否的直接依据，改构建器时必须保持。
 */
#include <stdio.h>
#include <string.h>
#include "amg_response.h"

static unsigned char scratch[AMG_MIN_SCRATCH_SIZE];
static unsigned char out[AMG_RECOMMENDED_BUF_SIZE];

static int pass = 0, fail = 0;
#define CHECK(cond, what) do { \
    if (cond) { pass++; printf("  [OK]   %s\n", what); } \
    else      { fail++; printf("  [FAIL] %s\n", what); } \
} while (0)

static unsigned le32(const unsigned char *p) {
    return (unsigned)p[0] | ((unsigned)p[1] << 8) |
           ((unsigned)p[2] << 16) | ((unsigned)p[3] << 24);
}

static const unsigned char *slot_ptr(const unsigned char *c, int slot, int *len) {
    unsigned off = le32(c + 1 + slot * 4);
    unsigned end = le32(c + 1 + (slot + 1) * 4);
    *len = (int)end - (int)off;
    return c + off;
}

/* 取第 idx 轨的容器 */
static const unsigned char *track_at(const unsigned char *c, int idx, int *count) {
    unsigned off15 = le32(c + 1 + 15 * 4);
    const unsigned char *outer = c + off15;
    unsigned g   = outer[1] | (outer[2] << 8);
    const unsigned char *grp = outer + g;
    unsigned tl  = grp[1] | (grp[2] << 8);
    const unsigned char *tlist = grp + tl;
    if (count) *count = tlist[0];
    unsigned o   = le32(tlist + 1 + idx * 4);
    return tlist + o;
}

int main(void) {
    AmgTrack tr[3];
    AmgAlbum a;
    int count = 0, len = 0;

    tr[0].title = "Short";  tr[0].artist = NULL; tr[0].duration = 213;
    tr[1].title = "Longer"; tr[1].artist = NULL; tr[1].duration = 70000;   /* > u16 上限 */
    tr[2].title = "Unknown"; tr[2].artist = NULL; tr[2].duration = 0;      /* 缺省 */

    memset(&a, 0, sizeof a);
    a.albumTitle = "T"; a.albumArtist = "A"; a.albumGenre = "G";
    a.tracks = tr; a.trackCount = 3;
    a.releaseDate = "";        /* 无日期 -> 槽 22 仍是"存在但空串" */
    a.totalDuration = 0;       /* 无总时长 -> 槽 23 发 1（与 upstream 同形） */
    a.coverRefId = 0;

    len = buildAmgResponse(&a, scratch, (int)sizeof scratch, out, (int)sizeof out);
    CHECK(len > 0, "构建成功");
    if (len <= 0) { printf("\nRESULT: %d passed, %d failed\n", pass, fail); return 1; }

    const unsigned char *c = out + 5;

    printf("1) 轨道字段 3（时长）\n");
    {
        const unsigned char *t0 = track_at(c, 0, &count);
        CHECK(count == 3, "轨道数 3");
        int l3 = 0;
        const unsigned char *f3 = slot_ptr(t0, 3, &l3);
        unsigned v = (unsigned)f3[0] | ((unsigned)f3[1] << 8);
        printf("   t0 dur=%us len=%d\n", v, l3);
        CHECK(l3 == 2 && v == 213, "t0 时长 213 且为 u16");
    }
    {
        const unsigned char *t1 = track_at(c, 1, NULL);
        int l3 = 0;
        const unsigned char *f3 = slot_ptr(t1, 3, &l3);
        unsigned v = (unsigned)f3[0] | ((unsigned)f3[1] << 8);
        printf("   t1 dur=%u\n", v);
        CHECK(l3 == 2 && v == 65535, "t1 超 65535 被夹到 65535");
    }
    {
        const unsigned char *t2 = track_at(c, 2, NULL);
        int l3 = 0;
        slot_ptr(t2, 3, &l3);
        CHECK(l3 == 0, "t2 时长未知 -> 字段 3 缺席（不是 0）");
    }

    printf("2) 专辑结构性槽\n");
    {
        int l6 = 0, l7 = 0, l11 = 0, l28 = 0, l29 = 0, l0 = 0, l22 = 0, l23 = 0, l10 = 0;
        const unsigned char *s6  = slot_ptr(c, 6, &l6);
        const unsigned char *s7  = slot_ptr(c, 7, &l7);
        const unsigned char *s11 = slot_ptr(c, 11, &l11);
        const unsigned char *s22 = slot_ptr(c, 22, &l22);
        const unsigned char *s23 = slot_ptr(c, 23, &l23);
        const unsigned char *s28 = slot_ptr(c, 28, &l28);
        const unsigned char *s29 = slot_ptr(c, 29, &l29);
        slot_ptr(c, 0, &l0);
        slot_ptr(c, 10, &l10);

        CHECK(l6 == 2 && s6[0] == 3, "槽 6 = 轨道数 3");
        CHECK(l7 == 2 && s7[0] == 1, "槽 7 = 1");
        CHECK(l11 == 2 && s11[0] == 1, "槽 11 = 1（套装碟数）");
        CHECK(l28 == 2 && s28[0] == 0, "槽 28 = 0（结构性）");
        CHECK(l29 == 2 && s29[0] == 7, "槽 29 = 7（>6 才进曲目视图）");
        CHECK(l0 == 1 && c[le32(c + 1)] == 0, "槽 0 = 单个 NUL（合辑走每轨艺术家）");
        CHECK(l22 == 1 && c[le32(c + 1 + 22 * 4)] == 0, "槽 22 = 空串（不是缺席）");
        CHECK(l23 == 4 && le32(s23) == 1, "槽 23 = u32 值 1（无总时长时与 upstream 一致）");
        CHECK(l10 == 0, "coverRefId=0 -> 槽 10 缺席");
        (void)s22; (void)s23;
    }

    printf("\nRESULT: %d passed, %d failed\n", pass, fail);
    return fail ? 1 : 0;
}
