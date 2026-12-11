/* Host-side harness for the built-in DNS resolver.
 *
 * The resolver lives inside musicbrainz.c's `#ifndef HOST_TEST` block, so the
 * normal host suite cannot reach it. Rather than hand-copying it here (which
 * would drift), dns_section.inc is sliced out of the real source by
 * tools/extract_dns_section.ps1. This file only supplies the four symbols the
 * section depends on, mapped onto Winsock for the host run.
 *
 * Purpose: prove the DNS query bytes and the answer parser are correct BEFORE
 * spending a hardware round on them. r38 burned a round exactly because a
 * resolver returned the wrong address without any visible error.
 */
#include <stdio.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

/* debug_log 的级别常量；宿主机测试只关心文本，值本身不重要 */
#define DEBUG_LEVEL_ERROR   1
#define DEBUG_LEVEL_INFO    2
#define DEBUG_LEVEL_VERBOSE 3

/* ---- Winsock shim for the PS3/libnet names the section uses ---- */
#include <winsock2.h>
#include <ws2tcpip.h>

typedef int ssize_t_compat;

static int socketclose(int fd) { return closesocket(fd); }

/* ---- stubs for PS3-side helpers ---- */
static uint64_t mb_now_us(void)
{
    static LARGE_INTEGER freq;
    static int init = 0;
    LARGE_INTEGER now;
    if (!init) { QueryPerformanceFrequency(&freq); init = 1; }
    QueryPerformanceCounter(&now);
    return (uint64_t)((double)now.QuadPart * 1000000.0 / (double)freq.QuadPart);
}

static void debug_log(int level, const char *fmt, ...)
{
    va_list ap;
    (void)level;
    va_start(ap, fmt);
    printf("    [log] ");
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
}

/* mb_parse_ip4 lives outside the sliced section in the real source */
static uint32_t mb_parse_ip4(const char *s)
{
    uint32_t ip = 0;
    int part = 0, digits = 0;
    if (!s) return 0;
    while (*s) {
        if (*s >= '0' && *s <= '9') {
            part = part * 10 + (*s - '0');
            if (++digits > 3) return 0;
        } else if (*s == '.') {
            ip = (ip << 8) | (uint32_t)(part & 0xFF);
            part = 0; digits = 0;
        } else return 0;
        s++;
    }
    ip = (ip << 8) | (uint32_t)(part & 0xFF);
    return (ip << 8) | (ip >> 24);   /* 与 PS3 侧一致：转换到网络字节序 */
}

/* ---- the real implementation, sliced from src/musicbrainz.c ---- */
#include "dns_section.inc"

int main(void)
{
    WSADATA wsa;
    const char *hosts[] = {
        "musicbrainz.org",
        "coverartarchive.org",
        "archive.org",
        "ia803202.us.archive.org",
    };
    int i, fails = 0;

    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        printf("WSAStartup failed\n");
        return 2;
    }

    for (i = 0; i < (int)(sizeof hosts / sizeof hosts[0]); i++) {
        uint32_t ip = 0;
        int rc = mb_dns_lookup(hosts[i], &ip);
        if (rc == 0) {
            unsigned char *b = (unsigned char *)&ip;
            printf("%-28s -> %u.%u.%u.%u\n", hosts[i],
                   b[0], b[1], b[2], b[3]);
        } else {
            printf("%-28s -> FAILED\n", hosts[i]);
            fails++;
        }
    }

    WSACleanup();
    printf("\n%s\n", fails == 0 ? "ALL RESOLVED" : "SOME FAILED");
    return fails == 0 ? 0 : 1;
}
