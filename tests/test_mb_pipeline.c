/* HOST_TEST 管线测试：真实网络下的 mb_query + mb_fetch_cover 全链路。
 *
 * 编译（宿主机，无 PS3 工具链）：
 *   gcc -DHOST_TEST -std=c99 -Wall -I../include -o test_mb_pipeline \
 *       test_mb_pipeline.c ../src/musicbrainz.c
 *
 * 传输层用系统 curl（-i 含 HTTP 头，不跟随重定向——让 mb_fetch_cover 的
 * 手动重定向逻辑被真实测试）。archive.org 在本地网络不可达时，CAA 步骤
 * 会真实失败并回退到 iTunes，正好验证回退链。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HOST_TEST_IMPL
#include "musicbrainz.h"

/* musicbrainz.c 在 HOST_TEST 下要求测试进程提供此传输实现 */
int mb_host_http_get(const char *host, const char *path, char *response,
                     size_t response_size, size_t *total_out) {
    /*
     * popen 在 Windows 下经 cmd.exe 执行，多引号段命令（如 -A "UA"）会被
     * CRT 的引号重组搞坏，URL 里的 & 就会裸露被 cmd 当作命令分隔符截断。
     * 因此这里保持单引号段（只包 URL），UA 省略。
     */
    /* Clash Verge 7897 (socks5h): MB global rate limit is per-IP, going
     * through the node exit avoids the busy fallback seen on direct
     * connection; archive.org (CAA 307 target) is unreachable directly.
     * The request goes through a .bat file: MinGW popen runs cmd.exe and
     * long command strings get their quotes re-assembled at the cmd
     * argument layer - URL paths can be split (7-byte truncation seen).
     * Lines inside a .bat are interpreted as-is and are stable. */
    {
        FILE *bf = fopen("_mbcurl.bat", "wb");
        if (!bf) return -1;
        fprintf(bf, "@echo off\r\n");
        fprintf(bf, "curl -sS -i --max-time 25 -x socks5h://127.0.0.1:7897 "
                    "\"https://%s%s\" 2>&1\r\n", host, path);
        fclose(bf);
    }

    *total_out = 0;
    response[0] = '\0';

    FILE *p = popen("_mbcurl.bat", "rb");
    if (!p) return -1;
    size_t n = fread(response, 1, response_size - 1, p);
    int rc = pclose(p);
    response[n] = '\0';
    *total_out = n;
    (void)rc;

    /* 空响应 = 传输失败 */
    if (n == 0) return -1;

    /* 从状态行提取真实状态码 */
    int code = 200;
    if (sscanf(response, "HTTP/%*u.%*u %d", &code) != 1) code = 200;
    fprintf(stderr, "[http] %s%s -> %d bytes, status %d\n",
            host, path, (int)n, code);

    /* 落盘以便离线重放分析 */
    {
        static int resp_idx = 0;
        char fn[64];
        snprintf(fn, sizeof(fn), "last_resp_%02d.txt", resp_idx++);
        FILE *df = fopen(fn, "wb");
        if (df) { fwrite(response, 1, n, df); fclose(df); }
    }

    return code;
}

int main(int argc, char **argv) {
    /*
     * 用法：test_mb_pipeline [discid] [toc]
     *   discid = "-" 时走 fuzzy TOC 路径（真机行为：discid 参数传 "-"，
     *   TOC 以 toc= 参数提供）。
     *   toc 格式 = "FIRST+LAST+LEADOUT+OFFSET1+OFFSET2+..."
     */
    const char *discid   = (argc > 1) ? argv[1] : "XzPS7vW.HPHsYemQh0HBUGr8vuU-";
    const char *toc      = (argc > 2) ? argv[2] : NULL;
    /* 第 3 参数缺省时用第 1 参数：argv[1] 通常就是 28 字符 MB DiscID，
     * 这样单参数运行即走标准 /ws/2/discid/<mb_discid> 路径。 */
    const char *mb_discid = (argc > 3) ? argv[3] : discid;

    printf("=== HOST_TEST pipeline: mb_query + mb_fetch_cover (real network) ===\n\n");

    mb_cache_init();

    CDInfo info;
    printf("1) mb_query(discid=%s, toc=%s, mb_discid=%s):\n",
           discid, toc ? toc : "(none)", mb_discid ? mb_discid : "(none)");
    if (mb_query(discid, toc, &info, mb_discid) != 0) {
        printf("   FAIL: mb_query failed\n");
        return 1;
    }
    printf("   artist : %s\n", info.artist);
    printf("   album  : %s\n", info.album);
    printf("   genre  : %s\n", info.genre);
    printf("   date   : %s\n", info.release_date);
    printf("   mbid   : %s\n", info.mbid);
    printf("   rgid   : %s\n", info.rgid);
    printf("   tracks : %d (total %us)\n", info.track_count, info.total_duration);

    printf("\n2) mb_fetch_cover (CAA -> iTunes fallback):\n");
    printf("   pre-fetch check: artist='%s' album='%s' genre='%s'\n",
           info.artist, info.album, info.genre);
    static unsigned char cover[160 * 1024];
    int clen = 0;
    int rc = mb_fetch_cover(&info, cover, (int)sizeof(cover) - 1, &clen);
    if (rc == 0) {
        int is_jpeg = (clen > 3 && cover[0] == 0xFF && cover[1] == 0xD8);
        printf("   OK: %d bytes, JPEG=%s\n", clen, is_jpeg ? "yes" : "NO");
        if (!is_jpeg) return 1;
    } else {
        printf("   FAIL: rc=%d (both sources failed)\n", rc);
        return 1;
    }

    printf("\nRESULT: PASS\n");
    return 0;
}
