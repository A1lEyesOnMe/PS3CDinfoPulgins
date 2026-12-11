/* 边界与契约测试：直接链接 src/ 的真实实现（toc_reader.c 走 HOST_TEST，
 * amg_response.c 原样），只测纯逻辑，不用真机。
 * 覆盖：discid 公式、TOC 查询串边界、构建器 arena 越界、图像响应契约。
 * 注意：formatter.c 已随 hook 一起删除，原先的 CDDB/图像报文用例不再适用。
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#ifndef _WIN32
#include <unistd.h>
#include <sys/wait.h>
#endif
#include "toc_reader.h"
#include "amg_response.h"
#include "musicbrainz.h"

static int pass = 0, fail = 0;

/* musicbrainz.c 在 HOST_TEST 下要求测试进程提供传输实现；本测试不联网。 */
int mb_host_http_get(const char *host, const char *path, char *response,
                     size_t response_size, size_t *total_out) {
    (void)host; (void)path; (void)response; (void)response_size;
    if (total_out) *total_out = 0;
    return -1;
}

#define CHECK(cond, what) do { \
    if (cond) { pass++; printf("  [OK]   %s\n", what); } \
    else      { fail++; printf("  [FAIL] %s\n", what); } \
} while (0)

/* ---------------- 1) discid 公式（独立复算） ---------------- */
static uint32_t ds_v(uint32_t n) { uint32_t r = 0; while (n) { r += n % 10; n /= 10; } return r; }

static void test_discid(void) {
    CdromToc t;
    memset(&t, 0, sizeof t);
    t.first_track = 1;
    t.last_track  = 3;
    t.tracks[1].offset = 150;
    t.tracks[2].offset = 15000;
    t.tracks[3].offset = 30000;
    t.leadout = 45000;

    uint32_t expect = ((uint32_t)((ds_v(2) + ds_v(200) + ds_v(400)) % 0xFFu) << 24)
                    | ((uint32_t)(45000u / 75u - 150u / 75u) << 8)
                    | 3u;
    uint32_t got = toc_calc_discid(&t);
    printf("1) discid: got=0x%08x expect=0x%08x\n", got, expect);
    CHECK(got == expect, "discid 与 FreeDB 公式一致");

    char s[9];
    toc_discid_str(&t, s);
    printf("   discid str=%s\n", s);
    CHECK(strlen(s) == 8 && strcmp(s, "08025603") == 0, "discid 字符串为 8 位小写 hex");
}

/* ---------------- 2) toc_format_query 边界 ---------------- */
static void test_toc_query(void) {
    CdromToc t;
    char out[1024];
    int i, rc;

    memset(&t, 0, sizeof t);
    t.first_track = 1; t.last_track = 3;
    for (i = 1; i <= 3; i++) t.tracks[i].offset = 150u * (uint32_t)i;
    t.leadout = 10000;

    rc = toc_format_query(&t, out, sizeof out);
    CHECK(rc > 0 && strncmp(out, "1+3+10000+150+300+450", 21) == 0, "正常 TOC 格式正确");

    CdromToc z; memset(&z, 0, sizeof z);
    CHECK(toc_format_query(&z, out, sizeof out) == -1, "全零 TOC 被拒");
    CHECK(toc_format_query(NULL, out, sizeof out) == -1, "NULL toc 被拒");
    CHECK(toc_format_query(&t, NULL, 16) == -1, "NULL out 被拒");
    CHECK(toc_format_query(&t, out, 0) == -1, "out_size=0 被拒");

    out[0] = 'X';
    CHECK(toc_format_query(&t, out, 8) == -1, "out 空间不足返回 -1");

    CdromToc bad; memset(&bad, 0, sizeof bad);
    bad.first_track = 1; bad.last_track = 2;
    bad.tracks[1].offset = 500; bad.tracks[2].offset = 400; bad.leadout = 900;
    CHECK(toc_format_query(&bad, out, sizeof out) == -1, "偏移非单调被拒");

    CdromToc over; memset(&over, 0, sizeof over);
    over.first_track = 1; over.last_track = 120; over.leadout = 999;
    CHECK(toc_format_query(&over, out, sizeof out) == -1, "last_track>99 被拒");

    /* 99 轨必须能放进 1024 */
    CdromToc big; memset(&big, 0, sizeof big);
    big.first_track = 1; big.last_track = 99; big.leadout = 300000;
    for (i = 1; i <= 99; i++) big.tracks[i].offset = 1000u * (uint32_t)i;
    rc = toc_format_query(&big, out, sizeof out);
    printf("   99 轨查询串长度=%d\n", rc);
    CHECK(rc > 0 && rc < 1024, "99 轨查询串 < 1024 字节");
}

/* ---------------- 3) arena 越界探测 ---------------- */
static unsigned char mem[2048];

static void poison(void) { memset(mem, 0xCD, sizeof mem); }

/* scratch = mem[0..512)，out = mem[600..)：只有 [512,600) 是保护区 */
static int untouched_from(int off) {
    for (int i = off; i < 600; i++) if (mem[i] != 0xCD) return 0;
    return 1;
}

static void test_arena_bounds(void) {
    AmgTrack tr[2] = { { "a", NULL, 1 }, { "b", NULL, 2 } };
    AmgAlbum a;
    int len;

    memset(&a, 0, sizeof a);
    a.albumTitle = "T"; a.albumArtist = "A"; a.albumGenre = "G";
    a.tracks = tr; a.trackCount = 2;
    a.releaseDate = "2020-01-01"; a.totalDuration = 3; a.coverRefId = 0;

    /* 3a) 空专辑 */
    a.trackCount = 0;
    poison();
    len = buildAmgResponse(&a, mem, 512, (unsigned char *)mem + 600, 1024);
    printf("3a) trackCount=0 -> %d\n", len);
    CHECK(len > 0, "trackCount=0 构建成功");
    CHECK(untouched_from(512), "trackCount=0 未越过 scratch 边界");

    /* 3b) 负 trackCount（契约缺口，已夹紧） */
    a.trackCount = -1;
    poison();
    len = buildAmgResponse(&a, mem, 512, (unsigned char *)mem + 600, 1024);
    CHECK(len > 0, "trackCount=-1 返回成功");
    CHECK(untouched_from(512), "trackCount=-1 未越过 scratch 边界");
    if (len > 0) {
        const unsigned char *rec = (const unsigned char *)mem + 600 + 5;
        unsigned off15 = (unsigned)rec[1 + 15 * 4] | ((unsigned)rec[1 + 15 * 4 + 1] << 8);
        const unsigned char *outer = rec + off15;
        unsigned g = (unsigned)outer[1] | ((unsigned)outer[2] << 8);
        const unsigned char *grp = outer + g;
        unsigned tl = (unsigned)grp[1] | ((unsigned)grp[2] << 8);
        const unsigned char *tlist = grp + tl;
        printf("   trackList[0]=%u\n", (unsigned)tlist[0]);
        CHECK(tlist[0] == 0, "trackCount=-1 的轨道列表计数为 0（不被写成 255）");
    }

    /* 3c) tracks=NULL 但 trackCount>0：子进程内验证不崩 */
    a.trackCount = 2;
    a.tracks = NULL;
    printf("3c) tracks=NULL trackCount=2 -> ");
    fflush(stdout);
    {
#ifdef _WIN32
        buildAmgResponse(&a, mem, 512, (unsigned char *)mem + 600, 1024);
        CHECK(1, "tracks=NULL returned without crashing");
#else
        pid_t pid = fork();
        if (pid == 0) {
            buildAmgResponse(&a, mem, 512, (unsigned char *)mem + 600, 1024);
            _exit(0);
        }
        int st = 0;
        waitpid(pid, &st, 0);
        if (WIFSIGNALED(st)) printf("SIGSEGV(sig=%d)\n", WTERMSIG(st));
        else                 printf("返回正常\n");
        CHECK(!WIFSIGNALED(st), "tracks=NULL 未崩溃");
#endif
    }

    /* 3d/3e) 容量不足必须失败 */
    a.tracks = tr;
    CHECK(buildAmgResponse(&a, mem, 512, (unsigned char *)mem + 600, 5) == -1,
          "outCap 极小返回 -1");
    poison();
    len = buildAmgResponse(&a, mem, 16, (unsigned char *)mem + 600, 1024);
    CHECK(len == -1, "scratch 过小返回 -1");
}

/* ---------------- 4) 图像响应契约 ---------------- */
static void test_image(void) {
    unsigned char jpeg[64];
    unsigned char out[512];
    unsigned char scratch[16];
    int rc;

    memset(jpeg, 0xAB, sizeof jpeg);
    jpeg[0] = 0xFF; jpeg[1] = 0xD8;

    /* 契约：jpeg[jpeg_len] 必须是 NUL（解码器按 length-1 复制） */
    jpeg[20] = 0xAB; jpeg[21] = 0xCD;
    rc = buildAmgImageResponse(jpeg, 20, scratch, sizeof scratch, out, sizeof out);
    CHECK(rc == -1, "缺 NUL 尾被拒（调用方须保证 jpeg[jpeg_len]==0）");

    jpeg[40] = 0x00;
    rc = buildAmgImageResponse(jpeg, 40, scratch, sizeof scratch, out, sizeof out);
    CHECK(rc == 5 + 125 + 41, "图像响应长度 = 5+头+数据");

    CHECK(buildAmgImageResponse(jpeg, 40, scratch, sizeof scratch, out,
                                5 + 125 + 41 - 1) == -1, "outCap 差 1 字节返回 -1");
    CHECK(buildAmgImageResponse(jpeg, 0, scratch, sizeof scratch, out, sizeof out) == -1,
          "jpeg_len=0 被拒");
}

int main(void) {
    test_discid();
    test_toc_query();
    test_arena_bounds();
    test_image();
    printf("\nRESULT: %d passed, %d failed\n", pass, fail);
    return fail ? 1 : 0;
}
