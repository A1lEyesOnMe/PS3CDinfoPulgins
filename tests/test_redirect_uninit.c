/* fetch_cover_caa 的 location 未初始化读：用栈污染做行为侧校验。
 * 桩对 coverartarchive.org 回 307 且**不带 Location 头**；判据是桩记录到的
 * 每个主机都必须属于 {coverartarchive.org, itunes.apple.com}——出现第三个
 * 主机说明拿栈垃圾当主机名用了。
 * 确定性复现需 MSan（命令见 tests/tools/README.md）。 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "musicbrainz.h"

#define MAX_CALLS 16
static char seen_host[MAX_CALLS][96];
static int  seen_n = 0;

int mb_host_http_get(const char *host, const char *path, char *response,
                     size_t response_size, size_t *total_out) {
    if (seen_n < MAX_CALLS) {
        snprintf(seen_host[seen_n], sizeof seen_host[0], "%s", host);
        seen_n++;
    }
    (void)path;

    if (strstr(host, "coverartarchive") != NULL) {
        snprintf(response, response_size,
                 "HTTP/1.1 307 Temporary Redirect\r\n"
                 "Server: caa-stub\r\n"
                 "\r\n");
        *total_out = strlen(response);
        return 307;
    }
    snprintf(response, response_size, "HTTP/1.1 404 Not Found\r\n\r\n");
    *total_out = 26;
    return 404;
}

/* 栈污染：放一个"看起来合法"的 URL，让未初始化的 location 有机会读到它 */
static void poison_stack(void) {
    volatile char buf[320];
    const char *src = "http://poison.example.invalid/frame/overlap";
    memset((void *)buf, 'A', sizeof buf);
    memcpy((void *)buf, src, strlen(src));
    buf[strlen(src)] = '\0';
}

int main(void) {
    CDInfo info;
    unsigned char cover[1024];
    int clen = 0;

    memset(&info, 0, sizeof info);
    info.valid = 1;
    strcpy(info.artist, "A");
    strcpy(info.album, "B");
    strcpy(info.mbid, "01234567-89ab-cdef-0123-456789abcdef");

    poison_stack();
    int rc = mb_fetch_cover(&info, cover, (int)sizeof cover - 1, &clen);
    printf("rc=%d（期望 -1：两个源都失败）\n", rc);

    int bad = 0;
    printf("桩记录到的主机：\n");
    for (int i = 0; i < seen_n; i++) {
        int known = (strcmp(seen_host[i], "coverartarchive.org") == 0 ||
                     strcmp(seen_host[i], "itunes.apple.com") == 0);
        printf("  [%s] %s\n", known ? "OK" : "未知", seen_host[i]);
        if (!known) bad = 1;
    }

    if (seen_n == 0) { printf("FAIL: 桩一次都没被调用（用例失效）\n"); return 2; }
    if (bad) { printf("FAIL: 出现了未知主机 => 读了未初始化 location\n"); return 1; }
    printf("ALL PASS\n");
    return 0;
}
