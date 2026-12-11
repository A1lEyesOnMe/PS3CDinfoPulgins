/* 封面链路的两个构建器：
 * 1. buildAmgResponse 的图像引用槽（10/16/17/24）——单项容器，项是 {ID 串, 类型串}；
 *    coverRefId=0 时四槽必须缺席。
 * 2. buildAmgImageResponse —— 'A' 分节 + 30 槽记录，槽 0 = JPEG 字节。
 */
#include <stdio.h>
#include <string.h>
#include "amg_response.h"

static unsigned char scratch[AMG_MIN_SCRATCH_SIZE];
static unsigned char out[AMG_RECOMMENDED_BUF_SIZE];
static unsigned char img_out[AMG_IMAGE_BUF_SIZE];
static unsigned char img_scratch[AMG_MIN_SCRATCH_SIZE];

static unsigned le32(const unsigned char *p) {
    return (unsigned)p[0] | ((unsigned)p[1] << 8) |
           ((unsigned)p[2] << 16) | ((unsigned)p[3] << 24);
}

static const unsigned char *slot_ptr(const unsigned char *c, int slot,
                                     int *len_out) {
    unsigned off = le32(c + 1 + slot * 4);
    unsigned end = le32(c + 1 + (slot + 1) * 4);
    *len_out = (int)end - (int)off;
    return c + off;
}

int main(void) {
    /* ---------- 1. 专辑响应的图像引用槽 ---------- */
    AmgTrack tracks[1] = { { "Track One", NULL, 200 } };
    AmgAlbum album = {
        .albumTitle  = "T", .albumArtist = "A", .albumGenre = "R",
        .tracks = tracks, .trackCount = 1,
        .coverRefId = 90001,
    };

    int len = buildAmgResponse(&album, scratch, sizeof(scratch), out, sizeof(out));
    if (len < 0) { printf("FAIL album build\n"); return 1; }
    const unsigned char *c = out + 5;
    if (c[0] != 30) { printf("FAIL field count %d\n", c[0]); return 1; }

    int ref_len = 0;
    const unsigned char *ref = slot_ptr(c, 10, &ref_len);
    if (ref_len <= 0) { printf("FAIL slot10 absent\n"); return 1; }
    if (ref[0] != 1) { printf("FAIL ref item count %d\n", ref[0]); return 1; }
    const unsigned char *item = ref + le32(ref + 1);
    if (item[0] != 2) { printf("FAIL item subfield count %d\n", item[0]); return 1; }
    int id_len = 0, ty_len = 0;
    const char *id_str = (const char *)slot_ptr(item, 0, &id_len);
    const char *ty_str = (const char *)slot_ptr(item, 1, &ty_len);
    if (strcmp(id_str, "90001") != 0) { printf("FAIL id '%s'\n", id_str); return 1; }
    if (strcmp(ty_str, "1") != 0) { printf("FAIL type '%s'\n", ty_str); return 1; }
    printf("slot10 ref: id='%s' type='%s'  OK\n", id_str, ty_str);

    int l16 = 0, l17 = 0, l24 = 0;
    slot_ptr(c, 16, &l16);
    slot_ptr(c, 17, &l17);
    slot_ptr(c, 24, &l24);
    if (l16 != ref_len || l17 != ref_len || l24 != ref_len) {
        printf("FAIL slots 16/17/24 differ\n"); return 1;
    }
    printf("slots 10/16/17/24 identical  OK\n");

    album.coverRefId = 0;
    len = buildAmgResponse(&album, scratch, sizeof(scratch), out, sizeof(out));
    if (len < 0) { printf("FAIL album build 2\n"); return 1; }
    c = out + 5;
    slot_ptr(c, 10, &ref_len);
    if (ref_len != 0) { printf("FAIL slot10 present without cover\n"); return 1; }
    printf("no-cover slots absent  OK\n");

    /* ---------- 2. 图像响应 ---------- */
    static unsigned char jpeg[64];
    memset(jpeg, 0xAB, sizeof jpeg);
    jpeg[0] = 0xFF; jpeg[1] = 0xD8;
    jpeg[sizeof jpeg - 1] = 0x00;                /* NUL 尾（协议要求） */

    int ilen = buildAmgImageResponse(jpeg, (int)sizeof jpeg - 1,
                                     img_scratch, sizeof(img_scratch),
                                     img_out, sizeof(img_out));
    if (ilen < 0) { printf("FAIL image build\n"); return 1; }
    if (img_out[0] != 'A') { printf("FAIL image tag\n"); return 1; }
    unsigned rec_len = le32(img_out + 1);
    const unsigned char *ic = img_out + 5;
    if (ic[0] != 30) { printf("FAIL image field count %d\n", ic[0]); return 1; }

    int jlen = 0;
    const unsigned char *jp = slot_ptr(ic, 0, &jlen);
    if (jlen != (int)sizeof jpeg) { printf("FAIL jpeg slot len %d\n", jlen); return 1; }
    if (jp[0] != 0xFF || jp[1] != 0xD8) { printf("FAIL jpeg SOI\n"); return 1; }
    if (jp[jlen - 1] != 0x00) { printf("FAIL jpeg NUL tail\n"); return 1; }
    for (int s = 1; s < 30; s++) {
        int sl = 0;
        slot_ptr(ic, s, &sl);
        if (sl != 0) { printf("FAIL image slot %d not empty\n", s); return 1; }
    }
    if (5 + (int)rec_len != ilen) { printf("FAIL length mismatch\n"); return 1; }
    printf("image response: %d bytes, slot0=%d bytes jpeg  OK\n", ilen, jlen);

    /* ---------- 3. 拆分发送：头 + JPEG 必须与整体构建逐字节一致 ---------- */
    {
        static unsigned char head_only[AMG_IMAGE_HEADER_SIZE];
        int h = buildAmgImageHeader((int)sizeof jpeg - 1, head_only,
                                    (int)sizeof head_only);
        if (h != AMG_IMAGE_HEADER_SIZE) { printf("FAIL header build %d\n", h); return 1; }
        if (memcmp(head_only, img_out, AMG_IMAGE_HEADER_SIZE) != 0) {
            printf("FAIL split header differs from whole response\n"); return 1;
        }
        printf("split send: header=%d bytes then jpeg body  OK\n", h);

        if (buildAmgImageHeader(0, head_only, (int)sizeof head_only) != -1) {
            printf("FAIL zero-length header accepted\n"); return 1;
        }
        if (buildAmgImageHeader(10, head_only, AMG_IMAGE_HEADER_SIZE - 1) != -1) {
            printf("FAIL small header buffer accepted\n"); return 1;
        }
        printf("split send: invalid args rejected  OK\n");
    }

    printf("ALL TESTS PASSED\n");
    return 0;
}
