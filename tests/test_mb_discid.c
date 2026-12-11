/*
 * MusicBrainz DiscID 算法黄金标准测试（HOST_TEST，纯逻辑）。
 *
 * 用 musicbrainz.org/doc/Disc_ID_Calculation 官方示例：
 *   6 轨 CD，LBA 偏移 +150 得到 FrameOffset，discid = 49HHV7Eb8UKF3aQiNmu1GR8vKTY-
 * 另加第二组（8 轨 multi-session 示例去掉数据轨后的 7 轨）：
 *   BPnh1KU.hea1C.KMYWLGZkHJr0w-
 *
 * 目标：验证 toc_mb_discid 输出与 libdiscid 完全一致。
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "toc_reader.h"

static int pass = 0, fail = 0;
#define CHECK(cond, what) do { \
    if (cond) { pass++; printf("  [OK]   %s\n", what); } \
    else      { fail++; printf("  [FAIL] %s\n", what); } \
} while (0)

/* 官方示例 1：6 轨。FrameOffset = LBA + 150，leadout 也在 [0]。 */
static void test_official_6track(void)
{
    CdromToc t;
    char got[29];
    static const uint32_t off[7] = {
        95462,           /* leadout */
        150, 15363, 32314, 46592, 63414, 80489
    };
    int i;

    memset(&t, 0, sizeof t);
    t.first_track = 1;
    t.last_track  = 6;
    t.leadout     = off[0];
    for (i = 1; i <= 6; i++) {
        /* 用 frame 字段承载 offset（测试直接构造，不走 ATAPI） */
        t.tracks[i].offset = off[i];
    }
    toc_mb_discid(&t, got);
    printf("1) 官方 6 轨示例: got=%s\n", got);
    CHECK(strlen(got) == 28, "discid 长度 28");
    CHECK(strcmp(got, "49HHV7Eb8UKF3aQiNmu1GR8vKTY-") == 0,
          "与 libdiscid 官方示例一致");
}

/* 真机样例：宇多田光《Distance》(TOCT-24601, 2001)。
 * 来自 musicbrainz.org/cdtoc/_3FG8UxpFq5658HvdEHAZAZ9Rwc- 的 Full TOC。
 * 真机日志的 FreeDB id 为 b40f180d，与页面登记的 FreeDB 字段一致。
 * 这组数据是"同一张碟两套 discid"的交叉验证。 */
static void test_distance_real(void)
{
    CdromToc t;
    char mb[29], db[9];
    static const uint32_t off[14] = {
        289962,          /* leadout */
        162, 21817, 44952, 69770, 91282, 112025, 133430,
        157380, 181532, 201867, 226277, 248435, 271195
    };
    int i;

    memset(&t, 0, sizeof t);
    t.first_track = 1;
    t.last_track  = 13;
    t.leadout     = off[0];
    for (i = 1; i <= 13; i++) t.tracks[i].offset = off[i];

    toc_discid_str(&t, db);
    printf("3) 《Distance》FreeDB: got=%s (真机日志 b40f180d)\n", db);
    CHECK(strcmp(db, "b40f180d") == 0, "FreeDB id 与真机日志一致");

    toc_mb_discid(&t, mb);
    printf("   《Distance》MusicBrainz: got=%s\n", mb);
    CHECK(strcmp(mb, "_3FG8UxpFq5658HvdEHAZAZ9Rwc-") == 0,
          "MusicBrainz DiscID 与 cdtoc 页面一致");
}

/* 官方示例 2：multi-session 音频部分 7 轨 + 修正后的 leadout。 */
static void test_official_7track(void)
{
    CdromToc t;
    char got[29];
    static const uint32_t off[8] = {
        114574,          /* leadout = 150 + 125824 - 11400 */
        150, 14109, 33586, 53077, 65781, 77892, 99174
    };
    int i;

    memset(&t, 0, sizeof t);
    t.first_track = 1;
    t.last_track  = 7;
    t.leadout     = off[0];
    for (i = 1; i <= 7; i++) t.tracks[i].offset = off[i];

    toc_mb_discid(&t, got);
    printf("2) 官方 multi-session 7 轨示例: got=%s\n", got);
    CHECK(strcmp(got, "BPnh1KU.hea1C.KMYWLGZkHJr0w-") == 0,
          "与 libdiscid 官方 multi-session 示例一致");
}

int main(void)
{
    printf("=== MusicBrainz DiscID 算法测试 ===\n");
    test_official_6track();
    test_official_7track();
    test_distance_real();
    printf("\nRESULT: %d passed, %d failed\n", pass, fail);
    return (fail == 0) ? 0 : 1;
}
