/*
 * release-group UUID 解析测试（HOST_TEST，离线 fixture）。
 *
 * 验证：mb_query 步骤 1（discid 响应）能取到 release-group.id，
 * 且不被 media[].tracks[].id / recording.id 这些嵌套同名字段污染。
 *
 * 关键背景：封面优先走 CAA /release-group/<rgid>/front-250（跨地区统一
 * 标准封面），该 UUID 只在步骤 1 的 discid 响应里（inc=release-groups），
 * 步骤 2 的 release 详情响应不带。所以必须在步骤 1 取。
 *
 * fixture 来自真实 MusicBrainz 响应（TPAB，DiscID 6SaIdKSZ...）：
 *   rg_fixture.json = discid 响应精简版，含人为嵌套假 id 干扰
 *   rg_detail.json  = release 详情原样
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#define HOST_TEST_IMPL
#include "musicbrainz.h"

static int pass = 0, fail = 0;
#define CHECK(cond, what) do { \
    if (cond) { pass++; printf("  [OK]   %s\n", what); } \
    else      { fail++; printf("  [FAIL] %s\n", what); } \
} while (0)

static char *slurp(const char *fn, size_t *len) {
    FILE *f = fopen(fn, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = (char *)malloc((size_t)n + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t got = fread(buf, 1, (size_t)n, f);
    fclose(f);
    buf[got] = '\0';
    if (len) *len = got;
    return buf;
}

/* mock：按调用序喂 discid fixture → release 详情 fixture → 封面响应 */
int mb_host_http_get(const char *host, const char *path, char *response,
                     size_t response_size, size_t *total_out) {
    const char *fn = NULL;
    char *data;
    size_t n;

    if (strstr(host, "musicbrainz.org")) {
        if (strstr(path, "/ws/2/discid/")) fn = "rg_fixture.json";
        else if (strstr(path, "/ws/2/release/")) fn = "rg_detail.json";
    }
    if (!fn) return 404;
    data = slurp(fn, &n);
    if (!data) return -1;
    if (n > response_size - 1) n = response_size - 1;
    memcpy(response, data, n);
    response[n] = '\0';
    free(data);
    *total_out = n;
    return 200;
}

int main(void) {
    CDInfo info;
    static const char *EXPECT_RGID = "d9103c72-3807-4378-9ce7-b6f3e8fdd547";
    static const char *EXPECT_MBID = "d86cb2dd-39f5-4e51-a886-c165a63df493";
    static const char *FAKE_NESTED = "11111111-1111-1111-1111-111111111111";

    printf("=== rgid 解析测试（离线 fixture，TPAB）===\n\n");
    mb_cache_init();

    /* 缓存 key 用 FreeDB hex（步骤 1 的 strtoul），任意值即可 */
    int rc = mb_query("6SaIdKSZ", NULL, &info, EXPECT_RGID);
    printf("mb_query rc=%d\n", rc);
    printf("  artist = %s\n  album  = %s\n", info.artist, info.album);
    printf("  mbid   = %s\n  rgid   = %s\n", info.mbid, info.rgid);
    printf("  tracks = %d\n", info.track_count);

    CHECK(rc == 0, "mb_query 成功");
    CHECK(strcmp(info.rgid, EXPECT_RGID) == 0, "rgid = 真实 release-group UUID");
    CHECK(strcmp(info.rgid, FAKE_NESTED) != 0, "rgid 未被嵌套 track id 污染");
    CHECK(strcmp(info.mbid, EXPECT_MBID) == 0, "mbid 仍正确（回退路径保留）");
    CHECK(info.valid == 1, "CDInfo.valid");

    printf("\nRESULT: %d passed, %d failed\n", pass, fail);
    return fail ? 1 : 0;
}
