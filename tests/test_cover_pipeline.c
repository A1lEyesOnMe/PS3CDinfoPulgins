/*
 * 封面获取链路宿主机回归（不联网）：
 *   iTunes Search → mzstatic CDN（CAA 路径已于 r57 移除）、
 *   JPEG 二进制解析（含 JPEG 内出现 \r\n\r\n 的回归）、大小与截断拒绝。
 * 直接包含实现以访问 static 的 fetch_cover_* / cover_copy_jpeg。
 */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE 1
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "../src/musicbrainz.c"

#define MAX_SEEN 24
static char seen[MAX_SEEN][160];
static int  seen_n = 0;
static int  itunes_asked = 0;

/* ---------- 夹具 ---------- */
static unsigned char JPEG[64];
static size_t          JPEG_LEN;
static unsigned char JPEG_WITH_HEADERS[80];
static size_t          JPEG_WITH_HEADERS_LEN;

static void build_jpeg(unsigned char *out, size_t *len, int embed_crlf) {
    size_t n = 0;
    out[n++] = 0xFF; out[n++] = 0xD8;            /* SOI */
    if (embed_crlf) {
        out[n++] = 0x0D; out[n++] = 0x0A;        /* 让天真实现误切 body */
        out[n++] = 0x0D; out[n++] = 0x0A;
    }
    for (int i = 0; i < 24; i++) out[n++] = (unsigned char)(0x40 + i);
    out[n++] = 0xFF; out[n++] = 0xD9;            /* EOI */
    *len = n;
}

static size_t make_response(char *dst, size_t cap, const char *status,
                            const char *headers, const unsigned char *body,
                            size_t body_len) {
    int h = snprintf(dst, cap, "HTTP/1.1 %s\r\n%s\r\n", status, headers);
    size_t need = (size_t)h + body_len;
    if (need > cap) return 0;
    memcpy(dst + h, body, body_len);
    return need;
}

static size_t make_text(char *dst, size_t cap, const char *status,
                        const char *headers, const char *body) {
    return make_response(dst, cap, status, headers, (const unsigned char *)body,
                         strlen(body));
}

static void note_call(const char *host, const char *path) {
    if (seen_n < MAX_SEEN)
        snprintf(seen[seen_n], sizeof seen[0], "%s%s", host, path);
    seen_n++;
}

int mb_host_http_get(const char *host, const char *path, char *response,
                     size_t response_size, size_t *total_out) {
    note_call(host, path);
    *total_out = 0;

    if (strcmp(host, "itunes.apple.com") == 0) {
        itunes_asked = 1;
        *total_out = make_text(response, response_size, "200 OK",
            "Content-Type: text/javascript\r\n",
            "{\"resultCount\":1,\"results\":[{\"artworkUrl100\":"
            "\"https://is1.mzstatic.com/image/thumb/x/100x100bb.jpg\"}]}");
        return 200;
    }
    if (strcmp(host, "is1.mzstatic.com") == 0) {
        *total_out = make_response(response, response_size, "200 OK",
            "Content-Type: image/jpeg\r\n", JPEG, JPEG_LEN);
        return 200;
    }
    *total_out = make_text(response, response_size, "404 Not Found", "", "");
    return 404;
}

static int pass = 0, fail = 0;
#define CHECK(cond, what) do { \
    if (cond) { pass++; printf("  [OK]   %s\n", what); } \
    else      { fail++; printf("  [FAIL] %s\n", what); } \
} while (0)

static CDInfo base_info(void) {
    CDInfo info;
    memset(&info, 0, sizeof info);
    info.valid = 1;
    strcpy(info.artist, "Artist");
    strcpy(info.album, "Album");
    strcpy(info.mbid, "RELEASE1");
    strcpy(info.rgid, "GROUP1");
    return info;
}

static unsigned char out[4096];

int main(void) {
    build_jpeg(JPEG, &JPEG_LEN, 0);
    build_jpeg(JPEG_WITH_HEADERS, &JPEG_WITH_HEADERS_LEN, 1);
    printf("fixtures: plain=%u bytes, with-crlf=%u bytes\n",
           (unsigned)JPEG_LEN, (unsigned)JPEG_WITH_HEADERS_LEN);

    /* 1) iTunes-only：Search -> mzstatic，尺寸段升到 250，不碰 CAA */
    {
        CDInfo info = base_info();
        int clen = 0;
        seen_n = 0;
        itunes_asked = 0;
        int rc = mb_fetch_cover(&info, out, (int)sizeof out, &clen);
        CHECK(rc == 0, "iTunes 链路取图成功");
        CHECK(clen == (int)JPEG_LEN && memcmp(out, JPEG, JPEG_LEN) == 0,
              "取回的 JPEG 逐字节一致");
        CHECK(itunes_asked == 1, "确实访问了 iTunes Search");
        {
            int caa_calls = 0, upscaled = 0;
            for (int i = 0; i < seen_n; i++) {
                if (strstr(seen[i], "coverartarchive") || strstr(seen[i], "archive.org"))
                    caa_calls++;
                if (strstr(seen[i], "is1.mzstatic.com") && strstr(seen[i], "250x250bb"))
                    upscaled = 1;
            }
            CHECK(caa_calls == 0, "不再访问 Cover Art Archive（CAA 已移除）");
            CHECK(upscaled, "artworkUrl100 的尺寸段被替换为 250x250bb");
        }
        printf("     calls=%d\n", seen_n);
    }

    /* 2) 与 rgid/mbid 无关：两者为空也能取图 */
    {
        CDInfo info = base_info();
        int clen = 0;
        info.rgid[0] = 0;
        info.mbid[0] = 0;
        seen_n = 0;
        itunes_asked = 0;
        int rc = mb_fetch_cover(&info, out, (int)sizeof out, &clen);
        CHECK(rc == 0 && clen == (int)JPEG_LEN && memcmp(out, JPEG, JPEG_LEN) == 0,
              "rgid/mbid 为空时仍能取图（与 CAA 路径已解耦）");
        CHECK(itunes_asked == 1, "依旧访问 iTunes");
    }


    /* 3) CAA 全 404 → iTunes 兜底，且尺寸段升到 250 */
    {
        CDInfo info = base_info();
        int clen = 0;
        strcpy(info.rgid, "GROUP404");
        strcpy(info.mbid, "RELEASE404");
        seen_n = 0;
        itunes_asked = 0;
        int rc = mb_fetch_cover(&info, out, (int)sizeof out, &clen);
        CHECK(rc == 0 && clen == (int)JPEG_LEN, "iTunes 在第二轮重试下仍能取图");
        CHECK(itunes_asked == 1, "确实访问了 iTunes Search");
        {
            int found = 0;
            for (int i = 0; i < seen_n; i++)
                if (strstr(seen[i], "is1.mzstatic.com") &&
                    strstr(seen[i], "250x250bb")) found = 1;
            CHECK(found, "artworkUrl100 的尺寸段被替换为 250x250bb");
        }
    }

    /* 4) 缓冲过小：必须失败且 out_len 为 0 */
    {
        CDInfo info = base_info();
        int clen = 12345;
        int rc = mb_fetch_cover(&info, out, 8, &clen);
        CHECK(rc == -1 && clen == 0, "cap 不足时返回 -1 且清零 out_len");
    }

    /* 5) Content-Length 与实收不一致：拒绝 */
    {
        char buf[512];
        unsigned char small[8] = { 0xFF, 0xD8, 1, 2, 3, 4, 0xFF, 0xD9 };
        int clen = 99;
        size_t n = make_text(buf, sizeof buf, "200 OK",
                             "Content-Length: 999\r\n", "");
        CHECK(n > 0 && cover_copy_jpeg(buf, n, out, (int)sizeof out, &clen) == -1 &&
              clen == 0, "Content-Length 不符时拒绝");
        n = make_response(buf, sizeof buf, "200 OK", "Content-Length: 8\r\n",
                          small, sizeof small);
        CHECK(n > 0 && cover_copy_jpeg(buf, n, out, 4, &clen) == -1,
              "Content-Length 超过 cap 时拒绝");
    }

    /* 6) chunked 未实现：必须 fail closed */
    {
        char buf[512];
        int clen = 99;
        size_t n = make_text(buf, sizeof buf, "200 OK",
                             "Transfer-Encoding: chunked\r\n", "8\r\nAB\r\n0\r\n\r\n");
        CHECK(cover_copy_jpeg(buf, n, out, (int)sizeof out, &clen) == -1,
              "chunked 响应被明确拒绝");
    }

    /* 7) 非 JPEG（HTML 错误页）拒绝 */
    {
        char buf[512];
        int clen = 99;
        size_t n = make_text(buf, sizeof buf, "200 OK", "",
                             "<html>not an image</html>");
        CHECK(cover_copy_jpeg(buf, n, out, (int)sizeof out, &clen) == -1,
              "HTML 正文不会被当作封面");
    }

    /* 8) 缺 EOI 的截断 JPEG 拒绝 */
    {
        char buf[512];
        int clen = 99;
        size_t n = make_response(buf, sizeof buf, "200 OK", "",
                                 JPEG, JPEG_LEN - 2);
        CHECK(cover_copy_jpeg(buf, n, out, (int)sizeof out, &clen) == -1,
              "缺 EOI 的截断 JPEG 被拒绝");
    }

    /* 9) 代理双头：CONNECT 头之后才是真响应 */
    {
        char buf[1024];
        int clen = 0;
        int h = snprintf(buf, sizeof buf,
            "HTTP/1.1 200 Connection established\r\n\r\n"
            "HTTP/1.1 200 OK\r\nContent-Length: %u\r\n\r\n",
            (unsigned)JPEG_LEN);
        memcpy(buf + h, JPEG, JPEG_LEN);
        size_t n = (size_t)h + JPEG_LEN;
        CHECK(cover_copy_jpeg(buf, n, out, (int)sizeof out, &clen) == 0 &&
              clen == (int)JPEG_LEN, "代理双 HTTP 头被正确跳过");
    }

    /* 10) 全链路失败：返回 -1（含两轮尝试） */
    {
        CDInfo info = base_info();
        int clen = 99;
        strcpy(info.rgid, "GROUP404");
        strcpy(info.mbid, "RELEASE404");
        seen_n = 0;
        itunes_asked = 0;
        int rc = mb_fetch_cover(&info, out, 8, &clen);
        CHECK(rc == -1 && clen == 0, "缓冲不足导致全链路失败时干净返回");
    }

    printf("\nRESULT: %d passed, %d failed\n", pass, fail);
    return fail ? 1 : 0;
}
