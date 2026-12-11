/* 扩展规格回归：用 -DAMG_ENABLE_EXTRA_SLOTS=1 编译，验证槽 22 发日期串、槽 23 发 u32 总时长。
 * 这两槽的显示效果尚无取证，默认关；本用例保证"打开开关时行为不漂"。
 */
#include <stdio.h>
#include <string.h>
#include "amg_response.h"

#if !AMG_ENABLE_EXTRA_SLOTS
#error "本用例必须用 -DAMG_ENABLE_EXTRA_SLOTS=1 编译"
#endif

static unsigned char scratch[AMG_MIN_SCRATCH_SIZE];
static unsigned char out[AMG_RECOMMENDED_BUF_SIZE];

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

int main(void) {
    AmgTrack tr = { "T1", NULL, 100 };
    AmgAlbum a;
    int len, l22 = 0, l23 = 0;

    memset(&a, 0, sizeof a);
    a.albumTitle = "T"; a.albumArtist = "A"; a.albumGenre = "G";
    a.tracks = &tr; a.trackCount = 1;
    a.releaseDate = "1997-04-21";
    a.totalDuration = 431;
    a.coverRefId = 0;

    len = buildAmgResponse(&a, scratch, (int)sizeof scratch, out, (int)sizeof out);
    if (len <= 0) { printf("FAIL build %d\n", len); return 1; }

    const unsigned char *c = out + 5;
    const unsigned char *s22 = slot_ptr(c, 22, &l22);
    const unsigned char *s23 = slot_ptr(c, 23, &l23);

    int ok = 1;
    if (!(l22 == 11 && strcmp((const char *)s22, "1997-04-21") == 0)) {
        printf("FAIL slot22 len=%d val='%s'\n", l22, (const char *)s22);
        ok = 0;
    }
    if (!(l23 == 4 && le32(s23) == 431)) {
        printf("FAIL slot23 len=%d val=%u\n", l23, le32(s23));
        ok = 0;
    }
    printf("slot22='%s' len=%d  slot23=%u len=%d\n",
           (const char *)s22, l22, le32(s23), l23);
    printf(ok ? "ALL PASSED\n" : "FAILED\n");
    return ok ? 0 : 1;
}
