/* 端到端管线：真实 musicbrainz.c（不是副本）+ 真实 MusicBrainz 响应夹具
 * → CDInfo → cdinfo_to_amg_album → buildAmgResponse → 逐槽断言。
 *
 * 夹具是 2026-12-03 从 musicbrainz.org 实抓的原始响应（discid
 * XzPS7vW.HPHsYemQh0HBUGr8vuU- = Supergrass "In It for the Money"）。
 * 真实响应有合成 JSON 造不出的形状，正好是这里要守的：
 *   - release 对象里 `media` 排在 `title`/`id`/`release-events` 之前，
 *     所以必须按顶层键取，全局 strstr 会把 media 里的曲名当成专辑字段；
 *   - release 级**没有** track-count，只有 media[0] 里才有；
 *   - artist 对象里还嵌着 genres[].name，全局搜 "name" 会取到风格 tag。
 * 抓取命令见 tests/tools/README.md。
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "musicbrainz.h"
#include "amg_response.h"

static int pass = 0, fail = 0;

static void check(int ok, const char *what, const char *detail) {
    if (ok) { pass++; printf("  [OK]   %s%s%s\n", what, detail ? ": " : "", detail ? detail : ""); }
    else    { fail++; printf("  [FAIL] %s%s%s\n", what, detail ? ": " : "", detail ? detail : ""); }
}

/* ---------------- 夹具 ---------------- */

static char *load_file(const char *path, long *len_out) {
    FILE *f = fopen(path, "rb");
    if (!f) { printf("FATAL: 缺少夹具 %s\n", path); return NULL; }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = malloc((size_t)n + 1);
    if (!buf) { fclose(f); return NULL; }
    if (fread(buf, 1, (size_t)n, f) != (size_t)n) { free(buf); fclose(f); return NULL; }
    buf[n] = '\0';
    fclose(f);
    if (len_out) *len_out = n;
    return buf;
}

static char *kFuzzy;
static char *kDetail;

/* 传输桩：按 URL 分流回夹具原文，套一层真 HTTP 报文（mb_query 自己切 \r\n\r\n） */
int mb_host_http_get(const char *host, const char *path, char *response,
                     size_t response_size, size_t *total_out) {
    const char *body = NULL;

    (void)host;
    if (strstr(path, "/ws/2/release/") != NULL)     body = kDetail;
    else if (strstr(path, "/ws/2/discid/") != NULL) body = kFuzzy;
    else { *total_out = 0; return -1; }

    int n = snprintf(response, response_size,
                     "HTTP/1.1 200 OK\r\n"
                     "Content-Type: application/json\r\n"
                     "Content-Length: %d\r\n"
                     "\r\n"
                     "%s", (int)strlen(body), body);
    if (n < 0 || (size_t)n >= response_size) { *total_out = 0; return -1; }
    *total_out = (size_t)n;
    return 200;
}

/* ---------------- AMG 槽位读取 ---------------- */

static unsigned le32(const unsigned char *p) {
    return (unsigned)p[0] | ((unsigned)p[1] << 8) |
           ((unsigned)p[2] << 16) | ((unsigned)p[3] << 24);
}

static const unsigned char *slot_ptr(const unsigned char *c, int slot, int *len_out) {
    unsigned off = le32(c + 1 + slot * 4);
    unsigned end = le32(c + 1 + (slot + 1) * 4);
    *len_out = (int)end - (int)off;
    return c + off;
}

int main(void) {
    CDInfo info;
    AmgAlbum album;
    AmgTrack tracks[AMG_MAX_TRACKS];
    static unsigned char scratch[AMG_MIN_SCRATCH_SIZE];
    static unsigned char out[AMG_RECOMMENDED_BUF_SIZE];

    printf("=== 真实夹具端到端：MB JSON -> CDInfo -> AMG ===\n");

    kFuzzy  = load_file("fixtures/mb_discid_XzPS7vW.json", NULL);
    kDetail = load_file("fixtures/mb_release_96f6f90e.json", NULL);
    if (!kFuzzy || !kDetail) return 2;

    mb_cache_init();

    /* 1) 真实 mb_query：fuzzy 用真 TOC 串（与 amg_server 同形），详情按 mbid */
    int rc = mb_query("375a6b09",
                      "1+12+194380+182+14125+28597+42825+64082+79645+101830+"
                      "121095+134332+146570+163127+181777", &info, NULL);
    check(rc == 0, "mb_query 返回 0", NULL);
    if (rc != 0) { printf("\nRESULT: %d passed, %d failed\n", pass, fail); return 1; }

    printf("\n1) CDInfo:\n   artist=%s\n   album=%s\n   genre=%s\n   date=%s\n   mbid=%s\n   tracks=%d total=%us\n",
           info.artist, info.album, info.genre, info.release_date, info.mbid,
           info.track_count, info.total_duration);

    /* 顶层键取值：这三条正是"media 排在前面"的守门断言 */
    check(strcmp(info.album, "In It for the Money") == 0,
          "album 取自 release 顶层 title（不是 media 里的曲名）", info.album);
    check(strcmp(info.artist, "Supergrass") == 0,
          "artist 取自 artist-credit[0].artist.name（不是 genres[].name）", info.artist);
    check(strcmp(info.genre, "pop rock") == 0, "genre 取自 genres[0].name", info.genre);
    check(strcmp(info.release_date, "1997-04-21") == 0,
          "按发行日期选中最早版（1997-04-21，而非 1997-05-06/1997）", info.release_date);
    check(strcmp(info.mbid, "96f6f90e-d831-4f37-bf72-ce2982e459fb") == 0, "mbid = 选中 release 的 UUID", info.mbid);
    check(info.track_count == 12, "track_count 取自 media[0].tracks", NULL);
    check(strcmp(info.tracks[0], "In It for the Money") == 0, "track0 title", info.tracks[0]);
    check(info.durations[0] == 185, "track0 185906ms -> 185s", NULL);
    check(info.total_duration > 0, "total_duration 已计算", NULL);

    /* 2) 缓存命中 */
    {
        CDInfo n2;
        memset(&n2, 0, sizeof n2);
        check(mb_query("375a6b09", NULL, &n2, NULL) == 0 && n2.track_count == 12,
              "同 discid 二次查询命中缓存", NULL);
    }

    /* 3) CDInfo -> AMG */
    cdinfo_to_amg_album(&info, &album, tracks);
    int len = buildAmgResponse(&album, scratch, (int)sizeof scratch, out, (int)sizeof out);
    check(len > 0, "buildAmgResponse 成功", NULL);
    if (len <= 0) { printf("\nRESULT: %d passed, %d failed\n", pass, fail); return 1; }
    printf("\n2) AMG body: %d bytes\n", len);

    const unsigned char *c = out + 5;
    check(out[0] == 'A' && c[0] == 30, "tag 'A' + 30 槽", NULL);

    int l1 = 0, l4 = 0, l9 = 0, l22 = 0, l23 = 0, l10 = 0;
    const unsigned char *s1  = slot_ptr(c, 1, &l1);
    const unsigned char *s4  = slot_ptr(c, 4, &l4);
    const unsigned char *s9  = slot_ptr(c, 9, &l9);
    const unsigned char *s22 = slot_ptr(c, 22, &l22);
    const unsigned char *s23 = slot_ptr(c, 23, &l23);
    slot_ptr(c, 10, &l10);

    check(l1 > 1 && strcmp((const char *)s1, info.album) == 0, "槽 1 = 专辑名", (const char *)s1);
    check(l4 > 1 && strcmp((const char *)s4, info.artist) == 0, "槽 4 = 艺术家", (const char *)s4);
    check(l9 > 1 && strcmp((const char *)s9, info.genre) == 0, "槽 9 = 流派", (const char *)s9);
    check(l22 == 1 && s22[0] == 0,
          "槽 22 发空串（AMG_SCI_COMPAT=1：sci 规格，日期不上屏）", NULL);
    check(l23 == 4 && le32(s23) == 1,
          "槽 23 发 u32 值 1（AMG_SCI_COMPAT=1：sci 规格）", NULL);
    check(l10 == 0, "槽 10 缺席（封面链路未开）", NULL);

    {
        unsigned off15 = le32(c + 1 + 15 * 4);
        const unsigned char *outer = c + off15;
        unsigned g = outer[1] | (outer[2] << 8);
        const unsigned char *grp = outer + g;
        unsigned tl = grp[1] | (grp[2] << 8);
        const unsigned char *tlist = grp + tl;
        check(tlist[0] == 12, "槽 15 轨道数 12", NULL);
    }

    printf("\nRESULT: %d passed, %d failed\n", pass, fail);
    free(kFuzzy);
    free(kDetail);
    return fail ? 1 : 0;
}
