/*
 * 套件碟数/碟号解析测试（HOST_TEST，离线 fixture）。
 *
 * 验证 json_get_disc_info(release, discid) 能从步骤1的 discid 响应里：
 *   - disc_count  = media[] 顶层对象个数（套装共几碟）
 *   - disc_number = 含目标 DiscID 的 media 的 position（当前是第几碟）
 *
 * fixture: mb_discid_cffbNN4j.json（Kendrick Lamar《good kid, m.A.A.d city》
 * Deluxe 双碟版，DiscID cffbNN4jpTVBWnLJO2kz7_RJJsM-），真实 API 响应。
 * 该 release 的 media[] = [CD(12轨, position=1), CD Bonus(3轨, position=2)]。
 *
 * 关键：必须按顶层对象遍历，不能数 '{' —— media[].discs[] 里还有嵌套对象。
 */
/* 必须在任何系统头之前定义：musicbrainz.c 的 HOST_TEST 段用
 * clock_gettime/usleep，glibc 在 -std=c99 下默认隐藏它们。 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

/* 直接包含实现，访问 static 的 json_get_disc_info / json_toplevel_value。
 * 本测试不发 HTTP，只需提供桩满足链接。 */
#include "../src/musicbrainz.c"

int mb_host_http_get(const char *host, const char *path, char *response,
                     size_t response_size, size_t *total_out) {
    (void)host; (void)path; (void)response; (void)response_size; (void)total_out;
    return -1;   /* 不会被调用 */
}

static int pass = 0, fail = 0;
#define CHECK(cond, what) do { \
    if (cond) { pass++; printf("  [OK]   %s\n", what); } \
    else      { fail++; printf("  [FAIL] %s\n", what); } \
} while (0)

static char *slurp(const char *fn, size_t *len) {
    FILE *f = fopen(fn, "rb");
    char *buf;
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    *len = (size_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    buf = (char *)malloc(*len + 1);
    if (!buf) { fclose(f); return NULL; }
    if (fread(buf, 1, *len, f) != *len) { free(buf); fclose(f); return NULL; }
    buf[*len] = 0;
    fclose(f);
    return buf;
}

int main(void) {
    size_t len = 0;
    char *json = slurp("fixtures/mb_discid_cffbNN4j.json", &len);
    const char *body, *release;
    uint8_t count = 0, num = 0;
    int rc;

    printf("== 套件碟数/碟号解析 ==\n");
    CHECK(json != NULL, "fixture 载入");
    if (!json) return 1;

    /* 模拟 mb_query_locked 里的 body 提取（HTTP 头边界） */
    body = strstr(json, "\r\n\r\n");
    body = body ? body + 4 : json;
    release = json_pick_release(body, 12);   /* 实际 12 轨 */
    CHECK(release != NULL, "json_pick_release 选中 release");
    if (!release) { free(json); return 1; }

    rc = json_get_disc_info(release, "cffbNN4jpTVBWnLJO2kz7_RJJsM-",
                            &count, &num);
    CHECK(rc == 0, "json_get_disc_info 返回 0");
    CHECK(count == 2, "disc_count == 2（双碟套装）");
    CHECK(num == 1, "disc_number == 1（当前碟是第1碟）");

    /* 错误 DiscID：count 仍应解析，num 保持 0（调用方回退 1） */
    count = 0; num = 0;
    rc = json_get_disc_info(release, "NOSUCHDISCIDXXXXXXXXXXXXXXXXXXXXXX",
                            &count, &num);
    CHECK(rc == 0, "未知 DiscID：仍能数出碟数");
    CHECK(count == 2, "未知 DiscID：disc_count 仍为 2");
    CHECK(num == 0, "未知 DiscID：disc_number 保持 0（回退1）");
    free(json);

    /* 第二夹具：插入的是第2碟（Bonus 4轨），不是 media[0] 的12轨。
     * 验证碟号和曲目来自同一张碟——这是本次修复的核心回归。 */
    printf("\n== 多碟套装插入第2碟（DiscID 3qgUASVs...）==\n");
    json = slurp("fixtures/mb_discid_3qgUASVs.json", &len);
    CHECK(json != NULL, "第二 fixture 载入");
    if (!json) { printf("RESULT: %d passed, %d failed\n", pass, fail); return fail ? 1 : 0; }
    body = strstr(json, "\r\n\r\n");
    body = body ? body + 4 : json;
    release = json_pick_release(body, 12);
    CHECK(release != NULL, "第二 fixture 选中 release");
    if (release) {
        count = 0; num = 0;
        rc = json_get_disc_info(release, "3qgUASVs_t6.yzP2yjqkC5ZhuRY-",
                                &count, &num);
        CHECK(rc == 0 && count == 2, "disc_count == 2");
        CHECK(num == 2, "disc_number == 2（插入的是第2碟 Bonus）");

        /* 用 release 详情响应（第二步）按 position=2 取曲目 */
        free(json);
        json = slurp("fixtures/mb_release_3qgUASVs.json", &len);
        body = strstr(json, "\r\n\r\n");
        body = body ? body + 4 : json;
        CDInfo ci; memset(&ci, 0, sizeof ci);
        rc = json_get_tracks_from_release(body, &ci, num);
        CHECK(rc == 0, "按 position=2 取曲目成功");
        CHECK(ci.track_count == 4, "取到第2碟的 4 轨（不是 media[0] 的 12 轨）");
        CHECK(strcmp(ci.tracks[0], "Sherane a.k.a Master Splinter’s Daughter") != 0,
              "第1轨不是主碟曲目");
    }
    printf("RESULT: %d passed, %d failed\n", pass, fail);
    return fail ? 1 : 0;
}
