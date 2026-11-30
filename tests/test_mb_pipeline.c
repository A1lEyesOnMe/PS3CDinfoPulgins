/*
 * 端到端测试：TOC -> MusicBrainz 抓取 -> CDInfo -> AMG 二进制响应。
 *
 * 全部复用插件源码（toc_reader / musicbrainz / formatter / amg_response），
 * 只在宿主机上把传输层换成 curl，验证真机上的同一条数据链路。
 *
 * 宿主机编译运行（无需 PS3 工具链）：
 *   gcc -std=c99 -Wall -Wextra -DHOST_TEST -I./include -o test_mb_pipeline \
 *       tests/test_mb_pipeline.c src/musicbrainz.c src/toc_reader.c \
 *       src/amg_response.c src/formatter.c
 *   ./test_mb_pipeline
 *
 * 传输层默认用系统 curl 真实访问 musicbrainz.org（HTTP/1.1，带回重试）。
 * 无网络或需要可重复结果时，用 MB_FIXTURE 回放录制的响应体：
 *   MB_FIXTURE=tests/fixtures/mb_kind_of_blue.json ./test_mb_pipeline
 *
 * TOC 取自 MusicBrainz 实测数据（Kind of Blue, 1987 CD），
 * release e32a3f0b-1c19-3170-bb1c-650893774744，
 * discid 4kSYpFmYHKYLhncXgoJSsyaY488-（5 轨，leadout 203287）。
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L   /* mkstemp / clock_gettime（glibc 严格 C99 下默认隐藏） */
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>

#include "toc_reader.h"
#include "musicbrainz.h"
#include "formatter.h"
#include "amg_response.h"

static const uint32_t kTocOffsets[] = { 150, 41057, 84242, 108892, 160927 };
static const uint32_t kTocLeadout = 203287;
#define kTocTracks ((int)(sizeof(kTocOffsets) / sizeof(kTocOffsets[0])))

static unsigned char amg_scratch[AMG_MIN_SCRATCH_SIZE];
static unsigned char amg_out[AMG_RECOMMENDED_BUF_SIZE];

/* ------------------------------------------------------------------ */
/* 宿主机传输层：curl 抓取 + 可选 fixture 回放                          */
/* ------------------------------------------------------------------ */

static int compose_response(const char *status_line, FILE *body,
                            char *response, size_t response_size,
                            size_t *total_out) {
    size_t header_len = strlen(status_line);
    size_t body_len;

    if (header_len + 1 >= response_size) return -1;
    memcpy(response, status_line, header_len);
    body_len = fread(response + header_len, 1, response_size - header_len - 1, body);
    response[header_len + body_len] = '\0';
    *total_out = header_len + body_len;
    return 0;
}

int mb_host_http_get(const char *host, const char *path, char *response,
                     size_t response_size, size_t *total_out) {
    char url[1600];
    char body_path[] = "/tmp/mb_http_body_XXXXXX";
    char cmd[2048];
    char status_line[64];
    const char *fixture = getenv("MB_FIXTURE");
    int status = -1;
    int fd;
    FILE *fp;

    *total_out = 0;
    response[0] = '\0';

    /* 离线回放：fixture 只存响应体，头部按 200 合成 */
    if (fixture && fixture[0]) {
        FILE *bf = fopen(fixture, "rb");
        if (!bf) {
            perror("MB_FIXTURE");
            return -1;
        }
        int rc = compose_response("HTTP/1.1 200 OK\r\n\r\n", bf,
                                  response, response_size, total_out);
        fclose(bf);
        return rc == 0 ? 200 : -1;
    }

    fd = mkstemp(body_path);
    if (fd < 0) return -1;
    close(fd);

    snprintf(url, sizeof url, "https://%s%s", host, path);
    snprintf(cmd, sizeof cmd,
             "curl -sS --http1.1 --retry 3 --retry-delay 2 -m 60 "
             "-A 'PS3_CD_Info_Plugin/1.0 (host-test)' "
             "-o '%s' -w '%%{http_code}' '%s' 2>/dev/null",
             body_path, url);

    fp = popen(cmd, "r");
    if (!fp) {
        remove(body_path);
        return -1;
    }
    if (fscanf(fp, "%d", &status) != 1) status = -1;
    pclose(fp);

    if (status <= 0) {
        remove(body_path);
        return -1;
    }

    FILE *bf = fopen(body_path, "rb");
    if (!bf) {
        remove(body_path);
        return -1;
    }
    snprintf(status_line, sizeof status_line, "HTTP/1.1 %d X\r\n\r\n", status);
    int rc = compose_response(status_line, bf, response, response_size, total_out);
    fclose(bf);
    remove(body_path);
    return rc == 0 ? status : -1;
}

/* ------------------------------------------------------------------ */
/* AMG 响应解析（与 tests/test_amg_slots.c 相同的容器遍历方式）          */
/* ------------------------------------------------------------------ */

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

static int failures = 0;

static void check(int cond, const char *what) {
    if (cond) {
        printf("  OK   %s\n", what);
    } else {
        printf("  FAIL %s\n", what);
        failures++;
    }
}

static void fill_toc(CdromToc *toc) {
    memset(toc, 0, sizeof(*toc));
    toc->first_track = 1;
    toc->last_track = (uint8_t)kTocTracks;
    toc->leadout = kTocLeadout;
    for (int i = 0; i < kTocTracks; i++) {
        uint32_t f = kTocOffsets[i];
        TrackEntry *t = &toc->tracks[i + 1];
        t->offset = f;
        t->minute = (uint8_t)(f / (75 * 60));
        t->second = (uint8_t)((f / 75) % 60);
        t->frame = (uint8_t)(f % 75);
    }
}

int main(void) {
    CdromToc toc;
    char toc_query[512];
    char discid[9];
    CDInfo info;

    fill_toc(&toc);

    /* ---------- 1. TOC -> 查询参数 ---------- */
    printf("[1] TOC -> MusicBrainz 查询参数\n");
    if (toc_format_query(&toc, toc_query, sizeof toc_query) < 0) {
        printf("FAIL: toc_format_query\n");
        return 1;
    }
    toc_discid_str(&toc, discid);
    printf("  toc      = %s\n", toc_query);
    printf("  discid   = %s (freedb)\n", discid);
    check(strncmp(toc_query, "1+5+203287+150+41057", 20) == 0,
          "fuzzy TOC 格式 FIRST+LAST+LEADOUT+OFFSETS");

    /* ---------- 2. 抓取 MusicBrainz ---------- */
    printf("[2] MusicBrainz 抓取 + JSON 解析（mb_query）\n");
    mb_cache_init();
    if (mb_query(discid, toc_query, &info) != 0) {
        printf("FAIL: mb_query（网络不通可设置 MB_FIXTURE 回放）\n");
        return 1;
    }
    printf("  artist   = %s\n", info.artist);
    printf("  album    = %s\n", info.album);
    printf("  genre    = %s\n", info.genre[0] ? info.genre : "(空)");
    printf("  date     = %s\n", info.release_date);
    printf("  mbid     = %s\n", info.mbid);
    printf("  tracks   = %d\n", info.track_count);
    for (int i = 0; i < info.track_count; i++) {
        printf("    #%02d %-40s %us\n", i + 1, info.tracks[i], info.durations[i]);
    }

    check(info.valid == 1, "CDInfo 有效");
    check(strcmp(info.album, "Kind of Blue") == 0, "专辑名 = Kind of Blue");
    check(info.artist[0] != '\0', "艺术家非空");
    check(info.track_count == kTocTracks, "轨道数与 TOC 一致（5）");
    check(info.mbid[0] != '\0', "release MBID 已提取");
    check(info.release_date[0] != '\0', "发行日期已规范化");

    int titled = 1, timed = 0;
    for (int i = 0; i < info.track_count; i++) {
        if (!info.tracks[i][0]) titled = 0;
        if (info.durations[i] > 0) timed++;
    }
    check(titled, "所有曲名非空");
    check(timed > 0, "至少一轨带时长");

    /* ---------- 3. CDInfo -> AMG 二进制 ---------- */
    printf("[3] CDInfo -> AMG 专辑响应（format_amg_response）\n");
    int len = format_amg_response((char *)amg_out, sizeof amg_out, &info,
                                  amg_scratch, sizeof amg_scratch);
    check(len > 0, "AMG 构建成功");
    if (len <= 0) return 1;
    printf("  amg body = %d bytes\n", len);

    check(amg_out[0] == 'A', "记录 tag = 'A'");
    check((unsigned)le32(amg_out + 1) == (unsigned)(len - 5), "长度字段自洽");

    const unsigned char *album = amg_out + 5;
    check(album[0] == 30, "专辑记录 30 槽位");

    int l1 = 0, l4 = 0, l22 = 0, l23 = 0;
    const char *s1 = (const char *)slot_ptr(album, 1, &l1);
    const char *s4 = (const char *)slot_ptr(album, 4, &l4);
    const char *s22 = (const char *)slot_ptr(album, 22, &l22);
    const unsigned char *p23 = slot_ptr(album, 23, &l23);

    check(l1 > 0 && strcmp(s1, info.album) == 0, "槽 1 = 专辑名");
    check(l4 > 0 && strcmp(s4, info.artist) == 0, "槽 4 = 艺术家");
    check(l22 > 0 && strcmp(s22, info.release_date) == 0, "槽 22 = 发行日期");
    check(l23 == 2 && (unsigned)(p23[0] | (p23[1] << 8)) == info.total_duration,
          "槽 23 = 总时长");

    /* ---------- 4. 解析 AMG 的轨道列表 ---------- */
    printf("[4] AMG 轨道列表回读\n");
    int l15 = 0;
    const unsigned char *outer = slot_ptr(album, 15, &l15);
    const unsigned char *group = outer + le32(outer + 1);
    const unsigned char *tracks = group + le32(group + 1);
    int n = tracks[0];

    check(n == info.track_count, "AMG 轨道列表条数一致");
    if (n == info.track_count) {
        int titles_match = 1, durs_match = 1;
        for (int i = 0; i < n; i++) {
            const unsigned char *trk = tracks + le32(tracks + 1 + i * 4);
            int t1 = 0, t3 = 0;
            const char *title = (const char *)slot_ptr(trk, 1, &t1);
            const unsigned char *dp = slot_ptr(trk, 3, &t3);
            if (t1 <= 0 || strcmp(title, info.tracks[i]) != 0) titles_match = 0;
            if (info.durations[i] > 0 &&
                (t3 != 2 || (unsigned)(dp[0] | (dp[1] << 8)) != info.durations[i])) {
                durs_match = 0;
            }
        }
        check(titles_match, "每轨曲名一致");
        check(durs_match, "每轨时长一致");
    }

    /* ---------- 5. 流派：release 顶层 genres 数组 ---------- */
    printf("[5] 流派解析（genres[0].name）\n");
    {
        CDInfo g;

        /* 第二份 fixture 里 genres 非空，专门覆盖流派解析 */
        setenv("MB_FIXTURE", "tests/fixtures/mb_genre_sample.json", 1);
        memset(&g, 0, sizeof g);
        if (mb_query("deadbeef", "1+1+1000+150", &g) == 0) {
            printf("  album = %s, artist = %s, genre = %s\n",
                   g.album, g.artist, g.genre);
            check(strcmp(g.album, "Genre Album") == 0, "专辑名（genre fixture）");
            check(strcmp(g.genre, "Jazz") == 0, "流派 = Jazz");
            check(g.track_count == 1, "轨道数 = 1");
        } else {
            check(0, "genre fixture mb_query");
        }
    }

    printf(failures ? "\n结果: %d 项失败\n" : "\n结果: 全部通过\n", failures);
    return failures ? 1 : 0;
}
