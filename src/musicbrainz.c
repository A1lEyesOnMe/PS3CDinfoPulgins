#ifdef HOST_TEST
/* 宿主机测试需要 POSIX 接口（clock_gettime / usleep），glibc 在 -std=c99
 * 下默认隐藏，这里显式打开；必须在任何系统头之前定义。 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdint.h>
#include <ctype.h>

/* PSL1GHT 的 syscall 宏在严格 C99 下使用 GNU asm 拼写——必须在所有 include 之前 */
#if !defined(HOST_TEST) && defined(__STRICT_ANSI__)
#define asm __asm__
#endif

#ifdef HOST_TEST
/*
 * 宿主机测试：不依赖 PSL1GHT / PolarSSL。时间与睡眠用 POSIX 替代，
 * HTTP 传输由测试进程提供（mb_host_http_get），其余解析逻辑原样复用。
 */
#include <time.h>
#include <unistd.h>

static uint64_t host_now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}
#define sysGetSystemTime() host_now_us()
#else
#include <polarssl/net.h>
#include <polarssl/ssl.h>
#include <polarssl/ctr_drbg.h>
#include <net/net.h>
#include <net/poll.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <errno.h>
#include <sysmodule/sysmodule.h>
#include <lv2/systime.h>
#include <lv2/system.h>
#include <ppu-lv2.h>
#endif

#include "musicbrainz.h"

#define SYS_TIMER_USLEEP_SYSCALL 141

/* HTTP 状态码（原先取自 libhttp 头，现已移除系统 HTTP 栈） */
#define MB_HTTP_OK                 200
#define MB_HTTP_NOT_FOUND          404
#define MB_HTTP_SERVICE_UNAVAILABLE 503

/* MusicBrainz 端点（传输层据此做 DNS/SNI/Host 头） */
#define MB_HOST     "musicbrainz.org"
#define MB_PORT     "443"
#define MB_PATH_FMT \
    "/ws/2/discid/%s?fmt=json&inc=artist-credits+recordings+genres&cdstubs=no"

/* Cover Art Archive（front-250 会 307 到 archive.org，见 mb_fetch_cover） */
#define MB_CAA_HOST "coverartarchive.org"

/* TLS 超时（秒）：连接/握手/收发的总 deadline */
#define MB_TLS_DEADLINE_US (30ULL * 1000 * 1000)

/* ------------------------------------------------------------------ */
/* 响应缓冲                                                              */
/* ------------------------------------------------------------------ */

#define RESPONSE_SIZE (64 * 1024)
static char response[RESPONSE_SIZE];

/* 封面下载缓冲（front-250 JPEG 典型 15~80KB，留足余量） */
#define COVER_HTTP_BUF_SIZE (160 * 1024)

/* ------------------------------------------------------------------ */
/* LRU 缓存                                                             */
/* ------------------------------------------------------------------ */

static CDInfo   cache[CACHE_SIZE];
static uint32_t lru_order[CACHE_SIZE];
static uint32_t lru_clock = 0;
static int      http_initialized = 0;

#ifndef HOST_TEST
static int load_module(int id) {
    s32 result = sysModuleLoad(id);
    if (result == 0 || (u32)result == SYSMODULE_ERR_DUPLICATE) return 0;
    return -1;
}
#endif

/* ------------------------------------------------------------------ */
/* 限流：MusicBrainz 匿名客户端限制约 1 req/s，超频返回 503              */
/* ------------------------------------------------------------------ */

#define MB_MIN_INTERVAL_US 1100000ULL   /* 1.1 秒 */

static uint64_t last_request_us = 0;

static void mb_sleep_us(uint64_t us) {
#ifdef HOST_TEST
    usleep((useconds_t)us);
#else
    /* syscall 141 = sys_timer_usleep，进程级睡眠，不忙等 */
    lv2syscall1(SYS_TIMER_USLEEP_SYSCALL, us);
#endif
}

static void mb_throttle(void) {
    uint64_t now = sysGetSystemTime();

    if (last_request_us != 0 && now > last_request_us) {
        uint64_t elapsed = now - last_request_us;
        if (elapsed < MB_MIN_INTERVAL_US) {
            mb_sleep_us(MB_MIN_INTERVAL_US - elapsed);
        }
    }
    last_request_us = sysGetSystemTime();
}

/* ------------------------------------------------------------------ */
/* 负缓存：查不到的盘（404/无匹配）也记录下来，避免重复打 API            */
/* ------------------------------------------------------------------ */

#define NEG_CACHE_SIZE 16
static uint32_t neg_cache[NEG_CACHE_SIZE];
static int neg_cache_used = 0;

static int neg_cache_has(uint32_t id) {
    for (int i = 0; i < neg_cache_used; i++) {
        if (neg_cache[i] == id) return 1;
    }
    return 0;
}

static void neg_cache_add(uint32_t id) {
    if (neg_cache_has(id)) return;
    if (neg_cache_used < NEG_CACHE_SIZE) {
        neg_cache[neg_cache_used++] = id;
    } else {
        /* 满了就覆盖最旧的（简单的环形覆盖） */
        static int neg_next = 0;
        neg_cache[neg_next] = id;
        neg_next = (neg_next + 1) % NEG_CACHE_SIZE;
    }
}

/*
 * libcurl + PolarSSL（TLS 1.2）传输层。
 * 不再加载固件的 HTTP/HTTPS/SSL 系统模块——其 ssl_service 是 2010 年代实现，
 * 无法与要求 TLS 1.2+SNI 的现代服务器（musicbrainz.org 在 Cloudflare 后面）协商。
 */
static int mb_http_init(void) {
#ifdef HOST_TEST
    http_initialized = 1;
    return 0;
#else
    if (http_initialized > 0) return 0;
    if (http_initialized < 0) return -1;
    http_initialized = -1;

    if (load_module(SYSMODULE_NET) < 0) return -1;
    if (netInitialize() < 0) return -1;

    http_initialized = 1;
    return 0;
#endif
}

void mb_cache_init(void) {
    memset(cache,     0, sizeof(cache));
    memset(lru_order, 0, sizeof(lru_order));
    lru_clock = 0;

    mb_http_init();
}

CDInfo *mb_cache_get(uint32_t discid) {
    for (int i = 0; i < CACHE_SIZE; i++) {
        if (cache[i].valid && cache[i].discid == discid) {
            lru_order[i] = ++lru_clock;
            return &cache[i];
        }
    }
    return NULL;
}

static int lru_evict(void) {
    int oldest_slot = 0;
    uint32_t oldest_time = lru_order[0];
    for (int i = 1; i < CACHE_SIZE; i++) {
        if (!cache[i].valid) return i;
        if (lru_order[i] < oldest_time) {
            oldest_time = lru_order[i];
            oldest_slot = i;
        }
    }
    return oldest_slot;
}

void mb_cache_put(uint32_t discid, const CDInfo *info) {
    for (int i = 0; i < CACHE_SIZE; i++) {
        if (cache[i].valid && cache[i].discid == discid) {
            memcpy(&cache[i], info, sizeof(CDInfo));
            cache[i].discid  = discid;
            cache[i].valid   = 1;
            lru_order[i]     = ++lru_clock;
            return;
        }
    }
    int slot = lru_evict();
    memcpy(&cache[slot], info, sizeof(CDInfo));
    cache[slot].discid = discid;
    cache[slot].valid  = 1;
    lru_order[slot]    = ++lru_clock;
}

/* ------------------------------------------------------------------ */
/* JSON解析                                                              */
/* ------------------------------------------------------------------ */

static const char *json_find_value(const char *json, const char *key) {
    char pattern[64];
    int written;
    const char *p;

    if (!json || !key) return NULL;
    written = snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    if (written < 0 || (size_t)written >= sizeof(pattern)) return NULL;

    p = strstr(json, pattern);
    if (!p) return NULL;
    p += strlen(pattern);
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p++ != ':') return NULL;
    while (*p && isspace((unsigned char)*p)) p++;
    return p;
}

/* 跳过字符串字面量（p 指向起始引号），返回结束引号之后的位置 */
static const char *json_skip_string(const char *p) {
    p++;
    while (*p && *p != '"') {
        if (*p == '\\' && p[1]) p++;
        p++;
    }
    return *p ? p + 1 : p;
}

/* 跳过任意 JSON 值，返回其后的位置 */
static const char *json_skip_value(const char *p) {
    if (!p) return NULL;
    while (*p && isspace((unsigned char)*p)) p++;

    if (*p == '"') return json_skip_string(p);
    if (*p == '{' || *p == '[') {
        char close = (*p == '{') ? '}' : ']';
        int depth = 0;

        while (*p) {
            if (*p == '"') {
                p = json_skip_string(p);
                continue;
            }
            if (*p == '{' || *p == '[') depth++;
            else if (*p == '}' || *p == ']') {
                depth--;
                if (depth == 0 && *p == close) return p + 1;
            }
            p++;
        }
        return p;
    }
    while (*p && *p != ',' && *p != '}' && *p != ']' &&
           !isspace((unsigned char)*p)) {
        p++;
    }
    return p;
}

/*
 * 只扫描对象顶层键，返回 key 对应值的起始位置。
 *
 * MusicBrainz 的 release 对象内部还嵌着 media[].tracks[].recording，
 * 后者同样带 "id" / "title" / "artist-credit" 等同名键，而且 release
 * 的键序不固定（实测 media 排在 id/title 之前）。全局 strstr 取首个
 * 匹配会把艺术家 UUID 和曲名当成专辑字段，因此必须按层级取顶层键。
 */
static const char *json_toplevel_value(const char *obj, const char *key) {
    char pattern[64];
    int written;
    const char *p;
    size_t pattern_len;

    if (!obj || !key || *obj != '{') return NULL;
    written = snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    if (written < 0 || (size_t)written >= sizeof(pattern)) return NULL;
    pattern_len = (size_t)written;

    p = obj + 1;
    while (*p) {
        const char *key_start, *key_end, *q;
        size_t key_len;

        while (*p && (isspace((unsigned char)*p) || *p == ',')) p++;
        if (*p == '}' || *p == '\0') break;
        if (*p != '"') return NULL;

        key_start = p;
        key_end = json_skip_string(p);
        if (!key_end || key_end == key_start) return NULL;
        key_len = (size_t)(key_end - key_start);

        q = key_end;
        while (*q && isspace((unsigned char)*q)) q++;
        if (*q != ':') return NULL;
        q++;
        while (*q && isspace((unsigned char)*q)) q++;

        if (key_len == pattern_len && memcmp(key_start, pattern, key_len) == 0)
            return q;

        p = json_skip_value(q);
        if (!p) return NULL;
    }
    return NULL;
}

/* 把 p 指向的 JSON 字符串复制到 out（不做转义解码） */
static int json_copy_string(const char *p, char *out, size_t out_size) {
    size_t i = 0;

    if (!p || *p != '"' || !out || out_size == 0) return -1;
    p++;
    while (*p && *p != '"' && i < out_size - 1) {
        out[i++] = *p++;
    }
    out[i] = '\0';
    return (i > 0) ? 0 : -1;
}

static int json_parse_tracks(const char *p, CDInfo *out) {
    if (!p || *p != '[') return -1;

    /* 跳到 tracks 数组的起始处 */
    p++;

    out->track_count = 0;

    while (*p && *p != ']' && out->track_count < MAX_TRACKS) {
        const char *track_start = strchr(p, '{');
        if (!track_start || track_start > strstr(p, "]")) break;

        int depth = 1;
        int in_string = 0;
        const char *cursor = track_start + 1;
        while (*cursor && depth > 0) {
            if (*cursor == '"' && *(cursor - 1) != '\\') {
                in_string = !in_string;
            } else if (!in_string) {
                if (*cursor == '{') depth++;
                else if (*cursor == '}') depth--;
            }
            cursor++;
        }
        if (depth != 0) break;

        const char *obj_end = cursor;
        const char *title_ptr = json_find_value(track_start, "title");
        if (!title_ptr || title_ptr >= obj_end || *title_ptr != '"') break;
        title_ptr++;

        size_t i = 0;
        while (*title_ptr && *title_ptr != '"' && i < MAX_TRACK_LEN - 1) {
            out->tracks[out->track_count][i++] = *title_ptr++;
        }
        out->tracks[out->track_count][i] = '\0';

        /* 曲目时长：MusicBrainz 的 "length" 为毫秒，AMG 槽位需要秒 */
        {
            const char *len_ptr = json_find_value(track_start, "length");
            int ms = 0;
            if (len_ptr && len_ptr < obj_end && *len_ptr >= '0' && *len_ptr <= '9') {
                ms = (int)strtol(len_ptr, NULL, 10);
            }
            out->durations[out->track_count] =
                (ms > 0) ? (uint16_t)(ms / 1000) : 0;
        }

        out->track_count++;

        p = obj_end;
    }
    return (out->track_count > 0) ? 0 : -1;
}

/* 全局兜底：整包响应里的第一个 tracks 数组 */
static int json_get_tracks(const char *json, CDInfo *out) {
    return json_parse_tracks(json_find_value(json, "tracks"), out);
}

/* 从选定 release 的 media[0].tracks 取曲目，避免与别的 release 错配 */
static int json_get_tracks_from_release(const char *release, CDInfo *out) {
    const char *media = json_toplevel_value(release, "media");
    const char *p;

    if (!media || *media != '[') return -1;
    p = media + 1;
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p != '{') return -1;
    return json_parse_tracks(json_toplevel_value(p, "tracks"), out);
}

/*
 * 把 MusicBrainz 的日期（"2000" / "2000-05" / "2000-05-12"）规范化成
 * "YYYY-MM-DD"。AMG 固件解码器按字符串偏移 0/5/8 读数字且无长度检查，
 * 缺月份/日会解析出乱码（ps3-cddb fact 6），所以缺省补 01。
 */
static void normalize_release_date(char *s, size_t size) {
    int year = 0, month = 1, day = 1;

    if (!s || s[0] == '\0') return;
    if (sscanf(s, "%4d-%2d-%2d", &year, &month, &day) < 1 || year < 1) {
        s[0] = '\0';
        return;
    }
    if (month < 1 || month > 12) month = 1;
    if (day < 1 || day > 31) day = 1;
    snprintf(s, size, "%04d-%02d-%02d", year, month, day);
}

static const char *json_find_release_block(const char *json) {    const char *p = json_find_value(json, "releases");
    if (!p || *p != '[') return NULL;
    p++;
    while (*p && (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t')) p++;
    return (*p == '{') ? p : NULL;
}

/* 在 [start,end) 范围内查找数值型键，如 "track-count":13 */
static int json_find_num_in_range(const char *start, const char *end,
                                  const char *key, int *out) {
    const char *p = start;

    while (p < end) {
        const char *hit = strstr(p, key);
        if (!hit || hit >= end) return -1;

        const char *v = hit + strlen(key);
        while (v < end && isspace((unsigned char)*v)) v++;
        if (v >= end || *v++ != ':') { p = hit + 1; continue; }
        while (v < end && isspace((unsigned char)*v)) v++;
        if (v < end && *v >= '0' && *v <= '9') {
            *out = (int)strtol(v, NULL, 10);
            return 0;
        }
        p = hit + 1;
    }
    return -1;
}

/*
 * 从 releases 数组中挑最合适的 release。
 * 同一 TOC 常匹配多个版本（再版/合辑/不同国家），固定取第一个容易显示错专辑。
 * 规则：优先选 track-count 等于实际轨道数的；否则回退第一个。
 */
static const char *json_pick_release(const char *json, int expected_tracks) {
    const char *p = json_find_release_block(json);
    if (!p) return NULL;

    const char *first = NULL;
    const char *best  = NULL;

    while (*p && *p != ']') {
        const char *obj = strchr(p, '{');
        if (!obj) break;

        int depth = 1;
        int in_string = 0;
        const char *cursor = obj + 1;
        while (*cursor && depth > 0) {
            if (*cursor == '"' && *(cursor - 1) != '\\') {
                in_string = !in_string;
            } else if (!in_string) {
                if (*cursor == '{') depth++;
                else if (*cursor == '}') depth--;
            }
            cursor++;
        }
        if (depth != 0) break;   /* JSON 被截断，放弃后续 */

        const char *obj_end = cursor;
        if (!first) first = obj;

        if (!best && expected_tracks > 0) {
            int track_count = -1;
            if (json_find_num_in_range(obj, obj_end, "track-count",
                                       &track_count) == 0 &&
                track_count == expected_tracks) {
                best = obj;
            }
        }
        p = obj_end;
    }

    return best ? best : first;
}

static int json_get_release_str(const char *release, const char *key,
                                char *out, size_t out_size) {
    if (!release) return -1;
    return json_copy_string(json_toplevel_value(release, key), out, out_size);
}

/*
 * 流派：inc=genres 返回 release 顶层的 genres 数组，
 * 形如 [{"count":5,"name":"jazz"}, ...]。取第一项的 name。
 */
static void json_get_release_genre(const char *release, char *out,
                                   size_t out_size) {
    const char *genres = json_toplevel_value(release, "genres");
    const char *p;

    if (!genres || *genres != '[') return;
    p = genres + 1;
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p != '{') return;
    json_copy_string(json_toplevel_value(p, "name"), out, out_size);
}

/* arr 必须指向 artist-credit 数组的 '[' */
static int json_extract_artist_credit(const char *arr, char *out, size_t out_size) {
    const char *p = arr;
    if (!p || *p != '[') return -1;
    p++;

    int depth = 1;
    int in_string = 0;
    const char *end = p;
    while (*end && depth > 0) {
        if (*end == '"' && *(end - 1) != '\\') {
            in_string = !in_string;
        } else if (!in_string) {
            if (*end == '[') depth++;
            else if (*end == ']') depth--;
        }
        end++;
    }
    if (depth != 0) return -1;

    size_t written = 0;
    const char *item = p;
    while (item < end && written + 1 < out_size) {
        const char *obj_start = strchr(item, '{');
        if (!obj_start || obj_start >= end) break;

        int obj_depth = 1;
        in_string = 0;
        const char *cursor = obj_start + 1;
        while (*cursor && obj_depth > 0 && cursor < end) {
            if (*cursor == '"' && *(cursor - 1) != '\\') {
                in_string = !in_string;
            } else if (!in_string) {
                if (*cursor == '{') obj_depth++;
                else if (*cursor == '}') obj_depth--;
            }
            cursor++;
        }
        if (obj_depth != 0) break;

        const char *obj_end = cursor;
        const char *name_ptr = NULL;
        const char *search = obj_start;
        while (1) {
            const char *next = json_find_value(search, "name");
            if (!next || next >= obj_end || *next != '"') break;
            name_ptr = next + 1;
            search = name_ptr;
        }

        if (!name_ptr) break;

        size_t name_len = 0;
        const char *name_end = name_ptr;
        while (*name_end && *name_end != '"' && name_len < MAX_STR_LEN - 1) {
            name_end++;
            name_len++;
        }

        char name[MAX_STR_LEN];
        if (name_len >= sizeof(name)) name_len = sizeof(name) - 1;
        memcpy(name, name_ptr, name_len);
        name[name_len] = '\0';

        const char *join_ptr = json_find_value(obj_start, "joinphrase");
        char joinphrase[MAX_STR_LEN] = "";
        if (join_ptr && join_ptr < obj_end && *join_ptr == '"') {
            join_ptr++;
            size_t join_len = 0;
            while (*join_ptr && *join_ptr != '"' && join_len < MAX_STR_LEN - 1) {
                joinphrase[join_len++] = *join_ptr++;
            }
            joinphrase[join_len] = '\0';
        }

        size_t to_copy = strlen(name);
        if (written + to_copy + 1 >= out_size) break;
        memcpy(out + written, name, to_copy);
        written += to_copy;
        out[written] = '\0';

        to_copy = strlen(joinphrase);
        if (to_copy > 0) {
            if (written + to_copy + 1 >= out_size) break;
            memcpy(out + written, joinphrase, to_copy);
            written += to_copy;
            out[written] = '\0';
        }

        item = obj_end;
    }

    return (written > 0) ? 0 : -1;
}

#ifndef HOST_TEST
/* ------------------------------------------------------------------ */
/* HTTP请求：裸 PolarSSL 手写 HTTPS（Moonlight 路线）                     */
/* ------------------------------------------------------------------ */

/*
 * TLS 随机源：LV2 sysGetRandomNumber（每次最多 64 字节），
 * 失败回退到系统时间做种子的 LCG。polarssl 默认熵源读 /dev/urandom，
 * PS3 上不存在，因此像 Moonlight 一样整个替换掉。
 */
static int mb_entropy_func(void *data, unsigned char *out, size_t len) {
    unsigned char *p = out;
    (void)data;

    while (len > 0) {
        size_t chunk = len > 64 ? 64 : len;
        if (sysGetRandomNumber(p, chunk) == 0) {
            p += chunk;
            len -= chunk;
        } else {
            static unsigned int seed = 0;
            if (seed == 0) seed = (unsigned int)sysGetSystemTime() | 1;
            while (len--) {
                seed = seed * 1103515245u + 12345u;
                *p++ = (unsigned char)(seed >> 16);
            }
        }
    }
    return 0;
}

/*
 * 限定为 TLS1.2 + ECDHE-RSA + AES 白名单。
 * 注意：TLS_RSA_WITH_* 系列不可用——裁剪 config 时已关闭
 * POLARSSL_KEY_EXCHANGE_RSA_ENABLED，对应套件条目在编译期即被剔除
 * （ssl_ciphersuites.c 的 RSA 区间），填进表里只是无效占位，会被
 * ClientHello 构建静默跳过。保留 3 个 ECDHE_RSA 套件即覆盖
 * Cloudflare（musicbrainz.org）的全部 RSA 证书握手场景。
 */
static const int mb_ciphers[] = {
    TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256,
    TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384,
    TLS_ECDHE_RSA_WITH_AES_128_CBC_SHA256,
    0
};

/*
 * 有界 connect：非阻塞 connect + poll 轮询（Moonlight 同款），
 * 避免 sys_net 阻塞 connect 在不可达网络上挂死几十秒。
 */
static int mb_connect_bounded(int fd, const struct sockaddr_in *addr,
                              int timeout_ms) {
    int nbio = 1;
    setsockopt(fd, SOL_SOCKET, SO_NBIO, &nbio, sizeof nbio);

    int rc = connect(fd, (const struct sockaddr *)addr, sizeof *addr);
    if (rc == 0) {
        nbio = 0;
        setsockopt(fd, SOL_SOCKET, SO_NBIO, &nbio, sizeof nbio);
        return 0;
    }
    if (errno != NET_EINPROGRESS && errno != NET_EWOULDBLOCK && errno != NET_EALREADY) {
        return -1;
    }

    struct pollfd pfd = { fd, POLLOUT, 0 };
    int elapsed = 0;
    while (elapsed < timeout_ms) {
        int pr = poll(&pfd, 1, 100);
        if (pr > 0 && (pfd.revents & POLLOUT)) {
            int err = 0;
            socklen_t errlen = sizeof err;
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &errlen) == 0 &&
                err == 0) {
                nbio = 0;
                setsockopt(fd, SOL_SOCKET, SO_NBIO, &nbio, sizeof nbio);
                return 0;
            }
            return -1;
        }
        if (pr < 0 && errno != NET_EINTR) return -1;
        elapsed += 100;
    }
    return -1;   /* 超时 */
}

/*
 * 发起一次 HTTPS GET，返回 HTTP 状态码（传输层失败返回 -1）。
 * 响应（头部+body）整体落入 response 缓冲——调用方用
 * strstr("\r\n\r\n") 分离。TLS1.2 强制 + SNI（Cloudflare 必需）+
 * SSL_VERIFY_NONE（与 curl/PKGi 方案一致：只读元数据，无敏感数据）。
 */
static int mb_http_get(const char *host, const char *path, char *response,
                       size_t response_size, size_t *total_out) {
    static const int recv_timeout_sec = 10;
    static const int connect_timeout_ms = 20000;
    int fd = -1;
    int result = -1;
    int status_code = -1;
    ssl_context ssl;
    ctr_drbg_context ctr_drbg;
    size_t total = 0;
    uint64_t deadline;

    *total_out = 0;
    response[0] = '\0';
    memset(&ssl, 0, sizeof ssl);

    /*
     * TCP 连接 + DNS。
     * netGetHostByName 返回 struct net_hostent（字段是 32 位地址），
     * 不能用 BSD 的 struct hostent 指针接收——两者布局不同，
     * h_addr_list 的偏移不一致，会读到错误地址甚至野指针。
     * 按 u32 语义解引用，与 hook_net.c 的处理保持一致。
     */
    struct net_hostent *he = netGetHostByName(host);
    uint32_t addr_ref;

    if (!he || !he->h_addr_list) return -1;
    addr_ref = *(uint32_t *)(uintptr_t)he->h_addr_list;
    if (!addr_ref) return -1;

    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    struct sockaddr_in serv_addr;
    memset(&serv_addr, 0, sizeof serv_addr);
    serv_addr.sin_family = AF_INET;
    serv_addr.sin_port = htons(443);
    memcpy(&serv_addr.sin_addr, (void *)(uintptr_t)addr_ref,
           sizeof serv_addr.sin_addr);

    struct timeval tv;
    tv.tv_sec = recv_timeout_sec;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);

    if (mb_connect_bounded(fd, &serv_addr, connect_timeout_ms) < 0) {
        close(fd);
        return -1;
    }

    /* TLS 初始化 */
    if (ctr_drbg_init(&ctr_drbg, mb_entropy_func, NULL, NULL, 0) != 0 ||
        ssl_init(&ssl) != 0) {
        close(fd);
        return -1;
    }

    ssl_set_endpoint(&ssl, SSL_IS_CLIENT);
    ssl_set_authmode(&ssl, SSL_VERIFY_NONE);
    ssl_set_rng(&ssl, ctr_drbg_random, &ctr_drbg);
    ssl_set_bio(&ssl, net_recv, &fd, net_send, &fd);
    ssl_set_ciphersuites(&ssl, mb_ciphers);
    ssl_set_min_version(&ssl, SSL_MAJOR_VERSION_3, SSL_MINOR_VERSION_3);
    ssl_set_max_version(&ssl, SSL_MAJOR_VERSION_3, SSL_MINOR_VERSION_3);
    ssl_set_hostname(&ssl, host);   /* SNI——Cloudflare 必需 */
    /* ssl_set_dbg(&ssl, mb_ssl_debug, NULL);  排障时打开 */

    deadline = (uint64_t)sysGetSystemTime() + MB_TLS_DEADLINE_US;
    int ret;
    while ((ret = ssl_handshake(&ssl)) != 0) {
        if (ret != POLARSSL_ERR_NET_WANT_READ &&
            ret != POLARSSL_ERR_NET_WANT_WRITE) {
            goto cleanup;
        }
        if ((uint64_t)sysGetSystemTime() > deadline) goto cleanup;
    }

    /* 手写 HTTP/1.1 GET */
    char request[512];
    int request_len = snprintf(request, sizeof request,
        "GET %s HTTP/1.1\r\n"
        "Host: %s\r\n"
        "User-Agent: PS3_CD_Info_Plugin/1.0 (MusicBrainz)\r\n"
        "Accept: application/json\r\n"
        "Connection: close\r\n\r\n",
        path, host);
    if (request_len < 0 || (size_t)request_len >= sizeof request) {
        goto cleanup;
    }

    size_t written = 0;
    while (written < (size_t)request_len) {
        ret = ssl_write(&ssl, (unsigned char *)request + written,
                        (size_t)request_len - written);
        if (ret == POLARSSL_ERR_NET_WANT_READ ||
            ret == POLARSSL_ERR_NET_WANT_WRITE) {
            if ((uint64_t)sysGetSystemTime() > deadline) goto cleanup;
            continue;
        }
        if (ret <= 0) goto cleanup;
        written += (size_t)ret;
    }

    /* 读响应（头部+body），有界 */
    unsigned char buf[1024];
    while (total < response_size - 1) {
        ret = ssl_read(&ssl, buf, sizeof buf);
        if (ret == POLARSSL_ERR_NET_WANT_READ ||
            ret == POLARSSL_ERR_NET_WANT_WRITE) {
            if ((uint64_t)sysGetSystemTime() > deadline) break;
            continue;
        }
        if (ret <= 0) break;   /* 0=对端关闭（Connection: close） */

        size_t room = response_size - 1 - total;
        size_t chunk = (size_t)ret < room ? (size_t)ret : room;
        memcpy(response + total, buf, chunk);
        total += chunk;
        if (chunk < (size_t)ret) break;   /* 缓冲满 */
    }
    response[total] = '\0';

    if (sscanf(response, "HTTP/%*u.%*u %d", &status_code) != 1) {
        status_code = -1;
    }
    *total_out = total;
    result = 0;

cleanup:
    ssl_free(&ssl);
    ctr_drbg_free(&ctr_drbg);
    if (fd >= 0) close(fd);
    if (result != 0) {
        response[0] = '\0';
        *total_out = 0;
        return (status_code >= 100) ? status_code : -1;
    }
    return status_code;
}

#else /* HOST_TEST */

/*
 * 宿主机传输：由测试进程提供实现（tests/test_mb_pipeline.c 用系统 curl
 * 抓取）。契约与真机版本一致——返回 HTTP 状态码，response 里是完整的
 * HTTP 报文（头部 + body），供 mb_query 用 \r\n\r\n 切分。
 */
int mb_host_http_get(const char *host, const char *path, char *response,
                     size_t response_size, size_t *total_out);

static int mb_http_get(const char *host, const char *path, char *response,
                       size_t response_size, size_t *total_out) {
    return mb_host_http_get(host, path, response, response_size, total_out);
}

#endif /* HOST_TEST */

/*
 * 从 toc_query 中解析实际轨道数。
 * 格式: "FIRST+LAST+LEADOUT+OFFSET1+..."，第二个字段是 LAST。
 */
static int toc_query_track_count(const char *toc_query) {
    if (!toc_query || !toc_query[0]) return 0;

    const char *p = strchr(toc_query, '+');
    if (!p) return 0;
    p++;

    long tracks = strtol(p, NULL, 10);
    if (tracks <= 0 || tracks > MAX_TRACKS) return 0;
    return (int)tracks;
}

int mb_query(const char *discid_str, const char *toc_query, CDInfo *out) {
    if (!discid_str || !discid_str[0] || !out) return -1;
    if (mb_http_init() < 0) return -1;

    uint32_t id = (uint32_t)strtoul(discid_str, NULL, 16);

    /* 命中负缓存：这张盘确定查不到，不打网络 */
    if (neg_cache_has(id)) return -1;

    CDInfo *cached = mb_cache_get(id);
    if (cached) {
        memcpy(out, cached, sizeof(CDInfo));
        return 0;
    }

    char path[1300];
    int path_length;
    if (toc_query && toc_query[0]) {
        path_length = snprintf(path, sizeof(path),
                "/ws/2/discid/-?fmt=json&inc=artist-credits+recordings+genres&cdstubs=no&toc=%s",
                toc_query);
    } else {
        path_length = snprintf(path, sizeof(path),
                "/ws/2/discid/%s?fmt=json&inc=artist-credits+recordings+genres&cdstubs=no",
                discid_str);
    }
    if (path_length < 0 || (size_t)path_length >= sizeof(path)) return -1;

    /* 匿名 1 req/s 限流：不足间隔就等齐 */
    mb_throttle();

    size_t total = 0;
    int status_code = mb_http_get(MB_HOST, path, response, sizeof(response), &total);

    /* 503 = 触发限流：等 2 秒重试一次 */
    if (status_code == MB_HTTP_SERVICE_UNAVAILABLE) {
        mb_sleep_us(2 * 1000 * 1000);
        last_request_us = sysGetSystemTime();
        status_code = mb_http_get(MB_HOST, path, response, sizeof(response), &total);
    }

    /* 404 = MusicBrainz 没有这张盘：进负缓存，下次直接跳过网络 */
    if (status_code == MB_HTTP_NOT_FOUND) {
        neg_cache_add(id);
        return -1;
    }

    /* 其余非 200（含传输失败）不进负缓存——可能是暂时性故障 */
    if (status_code != MB_HTTP_OK) return -1;

    char *body = strstr(response, "\r\n\r\n");
    if (!body) body = response;
    else body += 4;

    memset(out, 0, sizeof(CDInfo));

    /* 从多个匹配的 release 里挑 track-count 与实际轨道数一致的 */
    const char *release_block = json_pick_release(body,
                                                  toc_query_track_count(toc_query));
    if (release_block) {
        /* 只读 release 顶层字段：media/tracks 里的同名键（艺术家 UUID、
         * 曲目 title）不能混进来。 */
        json_extract_artist_credit(
            json_toplevel_value(release_block, "artist-credit"),
            out->artist, MAX_STR_LEN);

        json_get_release_str(release_block, "title", out->album, MAX_STR_LEN);
        json_get_release_genre(release_block, out->genre, MAX_STR_LEN);
        /* release UUID：封面下载（Cover Art Archive）必需 */
        json_get_release_str(release_block, "id", out->mbid, sizeof(out->mbid));
        /* 发行日期：槽位 22 要求完整 "YYYY-MM-DD"（缺省补 01） */
        json_get_release_str(release_block, "date", out->release_date,
                             sizeof(out->release_date));
        normalize_release_date(out->release_date, sizeof(out->release_date));
        if (json_get_tracks_from_release(release_block, out) < 0) {
            json_get_tracks(body, out);   /* 兜底：release 被截断时 */
        }

        /* 专辑总时长 = 各轨之和（AMG 槽位 23） */
        {
            uint32_t total = 0;
            for (int t = 0; t < out->track_count; t++) total += out->durations[t];
            out->total_duration = (total > 0 && total < 65536) ? (uint16_t)total : 0;
        }
    } else {
        /* 200 但没有 releases：这张盘确实无元数据，进负缓存 */
        neg_cache_add(id);
    }

    out->discid = id;
    out->valid  = (out->artist[0] && out->album[0] && out->track_count > 0) ? 1 : 0;
    if (!out->valid) return -1;

    mb_cache_put(id, out);
    return 0;
}

void cdinfo_to_amg_album(const CDInfo *info, AmgAlbum *album, AmgTrack *tracks) {
    if (!info || !album || !tracks) return;

    album->albumTitle = info->album;
    album->albumArtist = info->artist;
    album->albumGenre = info->genre[0] ? info->genre : "";
    album->trackCount = info->track_count;
    album->releaseDate = info->release_date[0] ? info->release_date : "";
    album->totalDuration = info->total_duration;
    /* MBID 就绪说明封面可从 CAA 下载 → 填图像引用槽，触发 XMB 的 BIN 取图；
     * 置 0 即回到无封面行为（真机异常时的快速回退开关）。 */
    album->coverRefId = info->mbid[0] ? 90001 : 0;

    for (int i = 0; i < info->track_count && i < MAX_TRACKS; i++) {
        tracks[i].title = info->tracks[i];
        tracks[i].artist = NULL;   /* 无合辑数据时回退到专辑艺术家 */
        tracks[i].duration = info->durations[i];
    }
    album->tracks = tracks;
}

/* ------------------------------------------------------------------ */
/* 封面下载（Cover Art Archive）                                          */
/* ------------------------------------------------------------------ */

/*
 * CAA 的 front-250 是 307 重定向到 archive.org 的存储节点，mb_http_get
 * 不跟随重定向，这里手动跟随一次。Location 一律是 https（ia*.archive.org）。
 * 非重定向状态码或没有 Location 头时，直接把首次响应当作最终结果处理。
 */
int mb_fetch_cover(const char *mbid, unsigned char *buf, int cap, int *out_len) {
    /* 静态缓冲：调用方（prefetch worker）单实例，避免大缓冲压线程栈 */
    static char http_buf[COVER_HTTP_BUF_SIZE];

    if (!mbid || !mbid[0] || !buf || cap <= 0 || !out_len) return -1;
    if (mb_http_init() < 0) return -1;

    char path[96];
    int path_length = snprintf(path, sizeof(path),
                               "/release/%s/front-250", mbid);
    if (path_length < 0 || (size_t)path_length >= sizeof(path)) return -1;

    mb_throttle();
    size_t total = 0;
    int status_code = mb_http_get(MB_CAA_HOST, path, http_buf,
                                  sizeof(http_buf), &total);
    *out_len = 0;

    char location[320];
    int have_redirect = 0;
    if (status_code == 301 || status_code == 302 ||
        status_code == 307 || status_code == 308) {
        /* 从响应头抠 Location */
        char *header_end = strstr(http_buf, "\r\n\r\n");
        if (header_end) {
            char *loc = strstr(http_buf, "Location: ");
            if (!loc) loc = strstr(http_buf, "location: ");
            if (loc && loc < header_end) {
                loc += strlen("Location: ");
                size_t i = 0;
                while (loc[i] && loc[i] != '\r' && loc[i] != '\n' &&
                       i < sizeof(location) - 1) {
                    location[i] = loc[i];
                    i++;
                }
                location[i] = '\0';
                have_redirect = 1;
            }
        }
    }

    if (have_redirect) {
        /* 解析 https://host/path —— 保险起见 http:// 也按 https 连 */
        const char *hp = location;
        if (strncmp(hp, "https://", 8) == 0) hp += 8;
        else if (strncmp(hp, "http://", 7) == 0) hp += 7;
        else return -1;

        char host[96];
        const char *slash = strchr(hp, '/');
        if (!slash || (size_t)(slash - hp) >= sizeof(host)) return -1;
        memcpy(host, hp, (size_t)(slash - hp));
        host[slash - hp] = '\0';

        mb_throttle();
        status_code = mb_http_get(host, slash, http_buf,
                                  sizeof(http_buf), &total);
    }

    /* 非 200 视为无封面（404 = 该 release 没有 coverart） */
    if (status_code != MB_HTTP_OK) return -1;

    char *body = strstr(http_buf, "\r\n\r\n");
    if (!body) return -1;
    body += 4;

    int jpeg_len = (int)(total - (size_t)(body - http_buf));
    if (jpeg_len <= 0 || jpeg_len > cap) return -1;

    /* 校验 JPEG magic（防拿错内容） */
    if (jpeg_len < 3 || body[0] != (char)0xFF || body[1] != (char)0xD8) {
        return -1;
    }

    memcpy(buf, body, (size_t)jpeg_len);
    *out_len = jpeg_len;
    return 0;
}
