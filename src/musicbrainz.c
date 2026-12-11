#ifdef HOST_TEST
/* 宿主机测试需要 POSIX 接口（clock_gettime / usleep），glibc 在 -std=c99
 * 下默认隐藏；usleep 在 POSIX.1-2008 里已算过时项，只开 _POSIX_C_SOURCE
 * 不够，还要 _DEFAULT_SOURCE 才会声明。必须在任何系统头之前定义。 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#endif

#ifndef HOST_TEST
#include "official_compat.h"
#endif
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdint.h>
#include <ctype.h>

/* lv2syscall 宏在严格 C99 下使用 GNU asm 拼写——必须在所有 include 之前 */
#if !defined(HOST_TEST) && defined(__STRICT_ANSI__)
#define asm __asm__
#endif

#ifdef HOST_TEST
/*
 * 宿主机测试：不依赖 PS3 头与 PolarSSL。时间与睡眠用 POSIX 替代，
 * HTTP 传输由测试进程提供（mb_host_http_get），其余解析逻辑原样复用。
 */
#ifdef _WIN32
#include <windows.h>
static uint64_t host_now_us(void) {
    LARGE_INTEGER ticks, frequency;
    QueryPerformanceCounter(&ticks);
    QueryPerformanceFrequency(&frequency);
    return (uint64_t)(ticks.QuadPart / frequency.QuadPart) * 1000000ULL
         + (uint64_t)(ticks.QuadPart % frequency.QuadPart) * 1000000ULL / (uint64_t)frequency.QuadPart;
}
#else
#include <time.h>
#include <unistd.h>

static uint64_t host_now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}
#endif
#define sysGetSystemTime() host_now_us()
#else
     /* SYS_O_* */
      /* sysLv2Fs* */
#include <sys/select.h>    /* select 驱动 bio + select(0) 睡眠（真机实证唯一可靠超时） */
#endif

#include "musicbrainz.h"
#include "debug.h"
#include "safe_fmt.h"   /* 真机实证：snprintf/sscanf 在 serve 线程死锁（M6 挂死轮） */
#ifndef HOST_TEST
#include "amg_server.h" /* amg_drain_pending：mb_http_init/mb_http_get 分段落盘用 */
#endif

/* 前向声明：定义在封面下载段（HOST_TEST 下为空实现） */
static void debug_dump_response(const char *tag, const char *resp, size_t total);
static uint64_t mb_now_us(void);
static char *find_last(const char *hay, const char *needle);

#define MB_HTTP_OK                 200
#define MB_HTTP_NOT_FOUND          404
#define MB_HTTP_SERVICE_UNAVAILABLE 503

/* MusicBrainz 端点（传输层据此做 DNS/SNI/Host 头） */
#define MB_HOST     "musicbrainz.org"
#define MB_HOST_IP  "142.132.241.153"   /* 2026-12 实测 A 记录，见 mb_http_get 头注 */
#define MB_PORT     "443"
#define MB_PATH_FMT \
    "/ws/2/discid/%s?fmt=json&inc=artist-credits+genres&cdstubs=no"

#define CACHE_SIZE 8   /* LRU 条目数：由符号地址差恢复（lru_order 32B / 4B） */

/* ------------------------------------------------------------------ */
/* 响应缓冲                                                              */
/* ------------------------------------------------------------------ */

#define RESPONSE_SIZE (48 * 1024)  /* 两段式请求：fuzzy 轻量 ~65KB、
                             * release 详情 ~40KB，均 <128KB */
static char response[RESPONSE_SIZE];

/* 封面下载缓冲（front-250 JPEG 典型 15~80KB，留足余量） */
#define COVER_HTTP_BUF_SIZE (32 * 1024)

/* ------------------------------------------------------------------ */
/* LRU 缓存                                                             */
/* ------------------------------------------------------------------ */

static CDInfo   cache[CACHE_SIZE];
static uint32_t lru_order[CACHE_SIZE];
static uint32_t lru_clock = 0;
static int      http_initialized = 0;

/* ------------------------------------------------------------------ */
/* 限流：MusicBrainz 匿名客户端限制约 1 req/s，超频返回 503              */
/* ------------------------------------------------------------------ */

#define MB_MIN_INTERVAL_US 1100000ULL   /* 1.1 秒 */

static void mb_sleep_us(uint64_t us) {
#ifdef HOST_TEST
#ifdef _WIN32
    Sleep((DWORD)((us + 999ULL) / 1000ULL));
#else
    usleep((useconds_t)us);
#endif
#else
    /* 2026-12-08 真机实证：select(0,...) 在 VSH loader 线程里直接卡死
     * （netprobe 第一版 L0/L1/L2 全部只写出一行）。sys_timer_usleep 同轮实测可用。 */
    sys_timer_usleep(us);
#endif
}

/* 只用于 musicbrainz.org API 的匿名限流；CAA/archive.org/iTunes 等
 * 第三方 CDN 不受此约束，调用方不要对那些主机调 mb_throttle。 */
static uint64_t last_request_us = 0;

static void mb_throttle(void) {
    uint64_t now = mb_now_us();

    if (last_request_us != 0 && now > last_request_us) {
        uint64_t elapsed = now - last_request_us;
        if (elapsed < MB_MIN_INTERVAL_US) {
            mb_sleep_us(MB_MIN_INTERVAL_US - elapsed);
        }
    }
    last_request_us = mb_now_us();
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
 * 传输层 r9 起 = sys_http 固件模块（cellHttp），PolarSSL 手搓链整体删除。
 * 依据（2026-12-06 第八轮定案）：r1–r8 真机每轮都死在"下一个未验证的
 * 裸 syscall"（close/select/socket/flush 窗口轮换），手搓客户端在 VSH
 * 进程里不可收敛。webMAN-MOD/mamba 生态出网一律走 cellHttp——模块在
 * 自己的内部线程里做 DNS/TLS/IO 且超时内建，worker 只做高层调用，
 * 整类裸 sys_net 客户端问题消失。SPRX 经 libhttp_stub 的 modinfo 声明
 * 依赖，内核加载时自动拉起 sys_http.sprx（automatic module），
 * 不需要 sysModuleLoad（那条路实测死锁，彻底绕开）。
 * 唯一未知：sys_ssl_crypt 能否与 musicbrainz.org（已关 TLS1.0/1.1）
 * 协商 TLS1.2——4.91 固件的 PSN 通路在用 TLS1.2，判断可行，本轮实证。
 */
#ifdef HOST_TEST
static int mb_http_init(void) {
    /* 宿主机测试：传输由测试进程的 mb_host_http_get 提供，无需网络栈 */
    http_initialized = 1;
    return 0;
}
#else
static int mb_http_init(void) {
    /* r13：cellHttp 路线判死（r11/r12 实证 cellHttpInit 首调即挂，
     * 大栈+aligned(128) 池都救不活），传输层回到手搓 PolarSSL。
     * VSH 里 sys_net 已由系统初始化（我们的 listen/accept 每轮实证），
     * 从 Cobra 裸线程再调 sysModuleLoad/netInitialize 死锁（实测），
     * 所以这里什么都不做，只置标志。 */
    if (http_initialized > 0) return 0;
    if (http_initialized < 0) return -1;

    debug_trace("net: using VSH network stack");
    http_initialized = 1;
    return 0;
}
/*
 * r22 探测用：对外暴露一次 HTTPS GET，走的是 mb_http_get 的 PolarSSL 链路。
 * 复用全局 response 缓冲；只在 serve 线程空闲时调用（探测阶段没有并发查询）。
 * 返回 0 = 拿到响应，-1 = 失败；状态码与字节数从出参回传。
 */
/* r22 forward：mb_probe_* 插在 mb_http_get 定义之前，先声明 */
static int mb_http_get(const char *host, const char *path, char *response,
                       size_t response_size, size_t *total_out);



#endif /* HOST_TEST */

void mb_cache_init(void) {
    memset(cache,     0, sizeof(cache));
    memset(lru_order, 0, sizeof(lru_order));
    lru_clock = 0;

    /* r9 真机实证：开机在 worker 里调 cellHttpInit 会卡死 VSH（XMB 只剩
     * 彩带）——sys_http 的初始化不能和 VSH 启动流程并发。这里不再碰
     * cellHttp：mb_query_locked 首查前自带 mb_http_init()（懒初始化），
     * 插碟时 VSH 已就绪，才是安全的调用时机。 */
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

int mb_cache_count(void) {
    int n = 0;
    for (int i = 0; i < CACHE_SIZE; i++) {
        if (cache[i].valid) n++;
    }
    return n;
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
    written = safe_snprintf(pattern, sizeof(pattern), "\"%s\"", key);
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
    written = safe_snprintf(pattern, sizeof(pattern), "\"%s\"", key);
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

/*
 * 按 position 在 release 的 media[] 里定位某个碟的对象，返回对象起止。
 * 用 json_skip_value 按顶层对象遍历，跳过 discs[]/tracks[] 的嵌套。
 * 返回 0 找到（start/end 为对象边界，end 指向对象后的字符）；-1 未找到。
 */
static int json_find_media_by_position(const char *release, int position,
                                       const char **start_out, const char **end_out) {
    const char *media = json_toplevel_value(release, "media");
    const char *p;

    if (!media || *media != '[' || position <= 0) return -1;
    p = media + 1;
    while (*p) {
        const char *obj;
        while (*p && (isspace((unsigned char)*p) || *p == ',')) p++;
        if (*p == ']' || *p == '\0') break;
        if (*p != '{') return -1;

        obj = p;
        p = json_skip_value(obj);
        if (!p) return -1;

        {
            const char *pos = json_toplevel_value(obj, "position");
            if (pos && (int)strtol(pos, NULL, 10) == position) {
                if (start_out) *start_out = obj;
                if (end_out) *end_out = p;
                return 0;
            }
        }
    }
    return -1;
}

/*
 * 从选定 release 的 media[] 取曲目。
 *
 * 关键（2026-12-08 修）：不能固定取 media[0]——多碟套装里插入的可能是
 * 第 2 碟（Bonus 碟）。第一步已从 DiscID 解析出 disc_number，这里按
 * position == disc_number 选对应的 media，保证"碟号"和"曲目"来自同一张碟。
 * position<=0（未知）时回退 media[0]，保持旧行为。
 *
 * 注意：第二步 release 详情响应（inc=recordings）的 media[].discs[] 为空，
 * 无法在这里用 DiscID 匹配，只能靠第一步传下来的 disc_number。
 */
static int json_get_tracks_from_release(const char *release, CDInfo *out,
                                        int position) {
    const char *obj = NULL, *end = NULL;
    const char *media;

    if (position > 0 &&
        json_find_media_by_position(release, position, &obj, &end) == 0 && obj) {
        return json_parse_tracks(json_toplevel_value(obj, "tracks"), out);
    }

    /* 回退：media[0]（旧行为，单碟或 position 未知时） */
    media = json_toplevel_value(release, "media");
    if (!media || *media != '[') return -1;
    media++;
    while (*media && isspace((unsigned char)*media)) media++;
    if (*media != '{') return -1;
    return json_parse_tracks(json_toplevel_value(media, "tracks"), out);
}

/*
 * 从选定 release 的 media[] 取套件信息：碟数 = 顶层对象个数，
 * 当前碟号 = 包含指定 DiscID 的那个 media 的 "position"。
 *
 * 必须按顶层对象遍历（用 json_skip_value 跳过整个 media 对象），
 * 不能数 '{' —— media[].discs[] 和 tracks[] 里还有嵌套对象。
 * 匹配 DiscID 用 media[].discs[].id（MB 28 字符串），全文搜索即可：
 * 同一 release 内不会出现两个相同的 DiscID。
 * 返回 0 成功；失败时 out 保持 0（调用方回退 1）。
 */
static int json_get_disc_info(const char *release, const char *mb_discid,
                              uint8_t *count_out, uint8_t *num_out) {
    const char *media = json_toplevel_value(release, "media");
    const char *p;
    int count = 0;

    if (!media || *media != '[') return -1;
    p = media + 1;
    while (*p) {
        const char *obj;
        while (*p && (isspace((unsigned char)*p) || *p == ',')) p++;
        if (*p == ']' || *p == '\0') break;
        if (*p != '{') return -1;

        obj = p;
        p = json_skip_value(obj);   /* 先算出本对象边界，p 指向下一个 media */
        if (!p) return -1;
        count++;

        /* 该 media 是否含目标 DiscID：只在 [obj, p) 范围内搜。
         * MB 的 media[].discs[].id 是 28 字符 DiscID，同一 release 内不会重复。 */
        if (mb_discid && mb_discid[0] && *num_out == 0) {
            const char *hit = strstr(obj, mb_discid);
            int found = (hit != NULL && hit < p);
            if (found) {
                /* 取顶层 position（用 toplevel 而非全局 strstr：tracks[].position 同名） */
                const char *pos = json_toplevel_value(obj, "position");
                if (pos) {
                    long v = strtol(pos, NULL, 10);
                    if (v > 0 && v < 256) *num_out = (uint8_t)v;
                }
            }
        }
    }
    if (count > 0 && count < 256) *count_out = (uint8_t)count;
    return (count > 0) ? 0 : -1;
}

/*
 * 把 MusicBrainz 的日期（"2000" / "2000-05" / "2000-05-12"）规范化成
 * "YYYY-MM-DD"。AMG 固件解码器按字符串偏移 0/5/8 读数字且无长度检查，
 * 缺月份/日会解析出乱码（ps3-cddb fact 6），所以缺省补 01。
 */
/*
 * 手工解析 "YYYY[-MM[-DD]]"（语义对齐原 sscanf "%4d-%2d-%2d"：
 * 缺省段保留调用方初值 month=1/day=1，年至少 1 位数字）。
 * sscanf 与 snprintf 走同一把 newlib stdio/_REENT 锁——真机实证死锁。
 */
static int mb_parse_date(const char *s, int *year, int *month, int *day) {
    int n, v;
    const char *p = s;
    int got;

    n = 0; v = 0;
    while (*p >= '0' && *p <= '9' && n < 4) { v = v * 10 + (*p - '0'); p++; n++; }
    if (n == 0) return 0;
    *year = v;
    got = 1;
    if (*p == '-') {
        p++; n = 0; v = 0;
        while (*p >= '0' && *p <= '9' && n < 2) { v = v * 10 + (*p - '0'); p++; n++; }
        if (n > 0) {
            *month = v;
            got = 2;
            if (*p == '-') {
                p++; n = 0; v = 0;
                while (*p >= '0' && *p <= '9' && n < 2) { v = v * 10 + (*p - '0'); p++; n++; }
                if (n > 0) { *day = v; got = 3; }
            }
        }
    }
    return got;
}

static void normalize_release_date(char *s, size_t size) {
    int year = 0, month = 1, day = 1;

    if (!s || s[0] == '\0') return;
    if (mb_parse_date(s, &year, &month, &day) < 1 || year < 1) {
        s[0] = '\0';
        return;
    }
    if (month < 1 || month > 12) month = 1;
    if (day < 1 || day > 31) day = 1;
    safe_snprintf(s, size, "%04d-%02d-%02d", year, month, day);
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
    char needle[64];
    int n = safe_snprintf(needle, sizeof(needle), "\"%s\"", key);
    if (n < 0 || (size_t)n >= sizeof(needle)) return -1;

    const char *p = start;
    size_t needle_len = (size_t)n;

    while (p < end) {
        const char *hit = strstr(p, needle);
        if (!hit || hit >= end) return -1;

        const char *v = hit + needle_len;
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
 * 比较两个 release 谁更适合作为本盘元数据来源。
 *
 * 注意：不能拿 CDDB 的 8 位 hex discid 去匹配 MusicBrainz 的
 * media[].discs[].id——后者是 MB 自己算法的 28 字符 base64 串，
 * 两套格式永远对不上，这一路匹配已废弃。
 *
 * 同一 TOC 命中的多个版本 TOC 偏移完全相同，无法区分年份；改用
 * 发行日期选原版。优先级：① 轨道数与插入盘一致；② 发行日期更早；
 * ③ 日期缺失排最后；④ 完全相同时保留先出现的（MBID 序）。
 */
static int release_is_better(const char *cand, int cand_tracks_ok,
                             const char *best, int best_tracks_ok) {
    if (cand_tracks_ok != best_tracks_ok) return cand_tracks_ok;

    char cand_date[16] = {0}, best_date[16] = {0};
    json_copy_string(json_toplevel_value(cand, "date"),
                     cand_date, sizeof(cand_date));
    json_copy_string(json_toplevel_value(best, "date"),
                     best_date, sizeof(best_date));
    normalize_release_date(cand_date, sizeof(cand_date));
    normalize_release_date(best_date, sizeof(best_date));

    /* 空日期排到有日期的后面，避免被字符串比较当成"最早"选中 */
    if (cand_date[0] && !best_date[0]) return 1;
    if (!cand_date[0]) return 0;

    return strcmp(cand_date, best_date) < 0;
}

/*
 * 从 releases 数组中挑最合适的 release。
 * 同一 TOC 常匹配多个版本（再版/合辑/不同国家），固定取第一个容易显示错专辑
 * （GKMC 实测固定取到 2022 十周年版）。用 release_is_better 的规则择优。
 */
static const char *json_pick_release(const char *json, int expected_tracks) {
    const char *p = json_find_release_block(json);
    if (!p) return NULL;

    const char *best = NULL;
    int best_tracks_ok = 0;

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
        int tracks_ok = 0;
        if (expected_tracks > 0) {
            int track_count = -1;
            if (json_find_num_in_range(obj, obj_end, "track-count",
                                       &track_count) == 0 &&
                track_count == expected_tracks) {
                tracks_ok = 1;
            }
        }

        if (!best || release_is_better(obj, tracks_ok, best, best_tracks_ok)) {
            best = obj;
            best_tracks_ok = tracks_ok;
        }
        p = obj_end;
    }

    return best;
}

static int json_get_release_str(const char *release, const char *key,
                                char *out, size_t out_size) {
    if (!release) return -1;
    return json_copy_string(json_toplevel_value(release, key), out, out_size);
}

/*
 * 取 release 顶层 "release-group":{"id":"..."} 的 UUID。
 * 该字段需 inc=release-groups（已在请求 1 加）。release-group 代表整张
 * 专辑而非某个压盘，封面跨地区统一——避免取到带侧标/贴纸的日版封面。
 * 用 json_toplevel_value 两层取，防止 media[].tracks[] 里的同名 id 污染。
 */
static void json_get_release_group_id(const char *release,
                                      char *out, size_t out_size) {
    const char *rg;

    if (!release) return;
    rg = json_toplevel_value(release, "release-group");
    if (!rg || *rg != '{') return;
    json_copy_string(json_toplevel_value(rg, "id"), out, out_size);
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
        /* artist 名必须逐层取：artist-credit[0].artist.name。
         * 不能全局 strstr("name")——inc=genres 时 artist 对象内嵌
         * genres[].name（键序随机），会错把风格 tag 当成艺术家。 */
        const char *artist_val = json_toplevel_value(obj_start, "artist");
        if (artist_val && *artist_val == '{') {
            const char *name_v = json_toplevel_value(artist_val, "name");
            if (name_v && *name_v == '"') name_ptr = name_v + 1;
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
#include "amg_server.h"   /* amg_drain_pending：网络段分段落盘 */
#include <polarssl/net.h>
#include <polarssl/ssl.h>
#include <polarssl/ctr_drbg.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netdb.h>       /* r38：gethostbyname / struct hostent（封面链需要按 host 解析） */
#include <arpa/inet.h>    /* inet_addr */
#include <errno.h>
  /* sys_net_if_ctl + SYS_NET_CC_GET_MEMORY_FREE_CURRENT
                           * webMAN include/init/socket.h 的 wait_for_new_socket
                           * 同款：建 socket 前查内核网络内存，见下方函数。 */
/* ------------------------------------------------------------------ */
/* HTTP 传输：PolarSSL 手搓客户端，r13 重建（路线 B2）                   */
/* ------------------------------------------------------------------ */

/*
 * r11/r12 实证：cellHttpInit 首调即挂（大栈+对齐池均无效）→ 路线 B 死。
 * 本节按 wdcheck_baseline（12-03 骨架）+ r8 全部真机教训重建：
 *   - 硬编码 IP：netGetHostByName 从未被执行过（r7b/r8 都死在 throttle），
 *     属未证实原语；MB 的 A 记录稳定（2026-12 实测 Hetzner）；
 *   - 大对象全 static：r7b 实证 16KB 栈会被 ssl_context 写穿；
 *   - select 驱动 bio：r8 实证 SO_RCVTIMEO/SNDTIMEO 不可靠、SO_NBIO 是
 *     空操作，select 是本环境唯一实证可用的等待原语；
 *   - 纯阻塞 connect：非阻塞要 SO_NBIO（空操作）或 fcntl（未证实），
 *     服务器可达时 connect 亚秒完成，不可达时靠日志分段定位；
 *   - 绝不 close(fd)：M3 实证 close 必挂，每次查询泄漏 1 个 fd 可接受；
 *   - 时间源 mb_now_us()=timebase 寄存器（r12：sysGetSystemTime 首调即挂
 *     是 r7b/r8 真凶）；熵源同理弃用 sysGetRandomNumber（从未执行过，
 *     VERIFY_NONE+只读元数据不需要密码学随机）；
 *   - snprintf/sscanf 真机死锁（M6 实证）→ safe_snprintf + 手工解析。
 */

#define MB_TLS_DEADLINE_US (30ULL * 1000 * 1000)
#define MB_IO_TIMEOUT_SEC  10

/* r38：按 host 解析 IP（带缓存）。
 *
 * r37 曾把封面失败判成"连错服务器"——因为日志里 target 是
 * 142.132.241.153 而请求的是 coverartarchive.org。
 * **那个判断是错的**：r39 实测 coverartarchive.org 与 musicbrainz.org
 * 解析到同一个 IP（MetaBrainz 同机托管），那个 IP 本来就是对的。
 *
 * 真正的错误码是 0xffffb180 = -0x4E80 = POLARSSL_ERR_ECP_FEATURE_UNAVAILABLE，
 * 即"服务端选的椭圆曲线我们的库里没有"（根因见 polarssl config.h 的曲线注释）。
 *
 * 这段按 host 解析仍然保留并且是必要的：封面链最后一跳是
 * iaXXXXXXXX.us.archive.org（按碟变化，与 MetaBrainz 不同机），
 * 硬编码覆盖不了。r38 的探针顺带证明了 vsh 里 gethostbyname 是可用的
 * （它给 coverartarchive.org 返回的正是正确 IP）。
 */
static struct {
    char     host[64];
    uint32_t ip;        /* 网络字节序 */
} mb_dns_cache[6];
static int mb_dns_cache_n = 0;

/* 定义在下方，解析器要先用 */
static uint32_t mb_parse_ip4(const char *s);

/* ------------------------------------------------------------------ */
/* 自带 DNS 解析（UDP，RFC1035 的 A 查询子集）                          */
/* ------------------------------------------------------------------ */

/*
 * 为什么自己写：
 *   r38 实测 libnet 的 gethostbyname("coverartarchive.org") 返回的是
 *   musicbrainz.org 的 IP（142.132.241.153）。这不是"查不到"，而是
 *   **返回了一个错误的地址**——TCP 能连上、TLS 才失败，最容易被误判。
 *   webMAN 用得通是因为它跑在 app 环境；VSH 里这条路不可信。
 *
 * 这里只做一件事：给一个域名，发一个 A 查询，解析出第一个 A 记录。
 * 不做 CNAME 展开（服务器通常已在应答里带上 A 记录），不做重试风暴。
 */
#define MB_DNS_QUERY_TIMEOUT_US (3ULL * 1000 * 1000)
#define MB_DNS_MSG_MAX          512

/* 候选 DNS 服务器：公网两家 + 常见家庭网关 */
static const char *mb_dns_servers[] = {
    "8.8.8.8",
    "1.1.1.1",
    "192.168.1.1",
};

static uint16_t mb_be16(const unsigned char *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static uint32_t mb_be32(const unsigned char *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

/* 把域名编成 DNS 的 label 形式，返回写入长度，失败 0 */
static int mb_dns_encode_qname(unsigned char *buf, int cap, const char *host) {
    int n = 0;
    const char *p = host;

    while (*p) {
        const char *dot = p;
        int len;
        while (*dot && *dot != '.') dot++;
        len = (int)(dot - p);
        if (len <= 0 || len > 63) return 0;
        if (n + 1 + len + 1 >= cap) return 0;
        buf[n++] = (unsigned char)len;
        memcpy(buf + n, p, (size_t)len);
        n += len;
        if (*dot == '.') dot++;
        p = dot;
    }
    if (n + 1 >= cap) return 0;
    buf[n++] = 0;
    return n;
}

/*
 * 在应答里跳过 / 解析一个域名（可能是压缩指针）。
 * 返回跳过后的偏移；*out_name 可为 NULL。
 */
static int mb_dns_skip_name(const unsigned char *msg, int len, int off) {
    int guard = 0;

    while (off < len && guard++ < 128) {
        unsigned char c = msg[off];
        if ((c & 0xC0) == 0xC0) return (off + 2 <= len) ? off + 2 : -1;
        if (c == 0) return off + 1;
        off += 1 + (int)c;
    }
    return -1;
}

/*
 * 发一次 A 查询。成功返回 0 并把网络字节序 IP 写入 *out_ip。
 */
static int mb_dns_lookup(const char *host, uint32_t *out_ip) {
    unsigned char q[MB_DNS_MSG_MAX];
    unsigned char r[MB_DNS_MSG_MAX];
    int qlen, i;
    uint16_t qid = 0x5A37;

    if (!host || !out_ip) return -1;

    memset(q, 0, sizeof q);
    q[0] = (unsigned char)(qid >> 8);
    q[1] = (unsigned char)(qid & 0xFF);
    q[2] = 0x01;                 /* RD = 1 */
    q[5] = 0x01;                 /* QDCOUNT = 1 */
    qlen = 12;
    {
        int n = mb_dns_encode_qname(q + qlen, (int)sizeof q - qlen, host);
        if (n <= 0) return -1;
        qlen += n;
    }
    q[qlen++] = 0x00; q[qlen++] = 0x01;   /* QTYPE  = A  */
    q[qlen++] = 0x00; q[qlen++] = 0x01;   /* QCLASS = IN */

    for (i = 0; i < (int)(sizeof mb_dns_servers / sizeof mb_dns_servers[0]); i++) {
        struct sockaddr_in sa;
        int fd, ret, off, ancount, k;
        uint64_t deadline;

        fd = socket(AF_INET, SOCK_DGRAM, 0);
        if (fd < 0) {
            debug_log(DEBUG_LEVEL_ERROR, "mb: dns socket fd=%d", fd);
            return -1;
        }

        memset(&sa, 0, sizeof sa);
        sa.sin_family = AF_INET;
        sa.sin_port = htons(53);
        sa.sin_addr.s_addr = mb_parse_ip4(mb_dns_servers[i]);

        ret = (int)sendto(fd, q, (size_t)qlen, 0,
                          (struct sockaddr *)&sa, (socklen_t)sizeof sa);
        debug_log(DEBUG_LEVEL_INFO, "mb: dns q %s via %s sendto=%d",
                  host, mb_dns_servers[i], ret);
        if (ret != qlen) { socketclose(fd); continue; }

        deadline = mb_now_us() + MB_DNS_QUERY_TIMEOUT_US;
        for (;;) {
            fd_set rfds;
            struct timeval tv;
            int ready;

            if (mb_now_us() > deadline) { ret = -1; break; }

            FD_ZERO(&rfds);
            FD_SET(fd, &rfds);
            tv.tv_sec = 1;
            tv.tv_usec = 0;
            ready = select(fd + 1, &rfds, NULL, NULL, &tv);
            if (ready < 0) { ret = -1; break; }
            if (ready == 0) continue;

            ret = (int)recvfrom(fd, r, sizeof r, 0, NULL, NULL);
            break;
        }
        socketclose(fd);

        if (ret <= 12) {
            debug_log(DEBUG_LEVEL_ERROR, "mb: dns %s via %s recv=%d",
                      host, mb_dns_servers[i], ret);
            continue;
        }
        if (mb_be16(r) != qid) {
            debug_log(DEBUG_LEVEL_ERROR, "mb: dns %s id mismatch", host);
            continue;
        }
        /* RCODE 必须为 0（NOERROR），且至少 1 条应答 */
        if ((r[3] & 0x0F) != 0) {
            debug_log(DEBUG_LEVEL_ERROR, "mb: dns %s rcode=%d via %s",
                      host, (int)(r[3] & 0x0F), mb_dns_servers[i]);
            continue;
        }
        ancount = mb_be16(r + 6);
        if (ancount <= 0) {
            debug_log(DEBUG_LEVEL_ERROR, "mb: dns %s ancount=0", host);
            continue;
        }

        /* 跳过问题区 */
        off = mb_dns_skip_name(r, ret, 12);
        if (off < 0) continue;
        off += 4;

        /* 扫描应答记录，取第一条 A（先跟随 CNAME 也能到） */
        for (k = 0; k < ancount && off > 0 && off + 10 <= ret; k++) {
            uint16_t type, cls, rdlen;
            int next;

            next = mb_dns_skip_name(r, ret, off);
            if (next < 0) break;
            off = next;
            if (off + 10 > ret) break;

            type  = mb_be16(r + off);
            cls   = mb_be16(r + off + 2);
            rdlen = mb_be16(r + off + 8);
            off += 10;
            if (off + rdlen > ret) break;

            if (type == 1 && cls == 1 && rdlen == 4) {
                uint32_t ip;
                memcpy(&ip, r + off, 4);       /* 已是网络字节序 */
                *out_ip = ip;
                debug_log(DEBUG_LEVEL_INFO,
                          "mb: dns %s = %u.%u.%u.%u via %s (ttl=%u)",
                          host, r[off], r[off + 1], r[off + 2], r[off + 3],
                          mb_dns_servers[i],
                          (unsigned)mb_be32(r + off - 6));
                return 0;
            }
            off += rdlen;
        }
        debug_log(DEBUG_LEVEL_ERROR, "mb: dns %s no A record via %s",
                  host, mb_dns_servers[i]);
    }
    return -1;
}

/*
 * 已知可用 IP 表：命中就不走 DNS。
 *
 * 目的很明确——**保护已经验证过的文字链**。musicbrainz.org 的 IP 从 r24 用到
 * r36 都正常，没理由为了封面把它也放到 DNS 风险里；万一 vsh 里
 * gethostbyname 不可用，文字链也不该被拖垮。
 * 出现在这里的条目都是"曾经真机连通"的，不放猜测值。
 */
static const struct {
    const char *host;
    const char *ip;
} mb_known_ip[] = {
    { "musicbrainz.org",     "142.132.241.153" },
};

static uint32_t mb_resolve_host(const char *host)
{
    uint32_t ip;
    int i;

    if (!host || !host[0]) return 0;

    /* 已经是点分四段就直接用，不走 DNS */
    ip = mb_parse_ip4(host);
    if (ip != 0) return ip;

    /* 已知 IP 优先（文字链的保护） */
    for (i = 0; i < (int)(sizeof mb_known_ip / sizeof mb_known_ip[0]); i++) {
        if (strcmp(mb_known_ip[i].host, host) == 0) {
            ip = mb_parse_ip4(mb_known_ip[i].ip);
            debug_log(DEBUG_LEVEL_INFO, "mb: ip %s -> 0x%x (builtin table)",
                      host, (unsigned)ip);
            return ip;
        }
    }

    /* 缓存命中 */
    for (i = 0; i < mb_dns_cache_n; i++) {
        if (strcmp(mb_dns_cache[i].host, host) == 0) {
            debug_log(DEBUG_LEVEL_INFO, "mb: dns %s -> 0x%x (cached)",
                      host, (unsigned)mb_dns_cache[i].ip);
            return mb_dns_cache[i].ip;
        }
    }

    /*
     * r40：恢复 gethostbyname 为主，手写 DNS 降为备用。
     *
     * r39 那版注释说"gethostbyname 对 coverartarchive.org 返回了 MB 的地址，
     * 说明它只是返回残留缓冲"——**这个判断是错的**：
     * coverartarchive.org 与 musicbrainz.org 本来就同属 MetaBrainz、
     * 解析到同一个 IP（142.132.241.153）。它返回的正是正确答案。
     *
     * 反过来，手写 DNS 这条路在 r39 实测中把 archive.org 解析成了
     * 65.49.26.98；而同一台开发机直连 8.8.8.8 拿到的真值是
     * 207.241.224.2，且 65.49.26.98 的 TCP 虽然能连、TLS 层却是
     * 直接 EOF——不是 archive.org 的节点。
     *
     * 所以顺序改成：libnet 的 gethostbyname（走系统 DNS，最可信）
     *              -> 失败才用手写 UDP 查询（链路可打印，便于现场定位）。
     */
    {
        struct hostent *he = gethostbyname(host);

        if (he && he->h_addr_list && he->h_addr_list[0] &&
            he->h_length == 4 && he->h_addrtype == AF_INET) {
            memcpy(&ip, he->h_addr_list[0], 4);
            debug_log(DEBUG_LEVEL_INFO, "mb: gethostbyname %s -> %u.%u.%u.%u",
                      host, (ip >> 24) & 0xFF, (ip >> 16) & 0xFF,
                      (ip >> 8) & 0xFF, ip & 0xFF);
            goto resolved;
        }
        debug_log(DEBUG_LEVEL_ERROR,
                  "mb: gethostbyname %s failed, falling back to raw DNS", host);
    }

    if (mb_dns_lookup(host, &ip) != 0) {
        debug_log(DEBUG_LEVEL_ERROR,
                  "mb: dns %s FAILED (no A record via builtin resolver)", host);
        return 0;
    }

resolved:
    if (mb_dns_cache_n < (int)(sizeof mb_dns_cache / sizeof mb_dns_cache[0])) {
        strncpy(mb_dns_cache[mb_dns_cache_n].host, host,
                sizeof mb_dns_cache[0].host - 1);
        mb_dns_cache[mb_dns_cache_n].host[sizeof mb_dns_cache[0].host - 1] = '\0';
        mb_dns_cache[mb_dns_cache_n].ip = ip;
        mb_dns_cache_n++;
    }

    debug_log(DEBUG_LEVEL_INFO, "mb: dns %s -> 0x%x", host, (unsigned)ip);
    return ip;
}

static ssl_context     mb_ssl;
static ctr_drbg_context mb_ctr_drbg;
static int             mb_bio_fd = -1;

/* 熵源：TB 时间base 做种的 LCG（零 syscall，见头注） */
/* 2026-12-10 实机（r22/r23）：connect 一直等不到可写 = 目标地址可能是坏的。
 * inet_addr 在 VSH 里从未被验证过（可能是它返回了 INADDR_NONE），
 * 这里自带解析并打印结果，不再依赖 libc。返回网络字节序。 */
static uint32_t mb_parse_ip4(const char *s)
{
    uint32_t ip = 0;
    int part = 0, digits = 0;

    if (!s) return 0;
    while (*s) {
        if (*s >= '0' && *s <= '9') {
            part = part * 10 + (*s - '0');
            digits++;
            if (digits > 3) return 0;
        } else if (*s == '.') {
            ip = (ip << 8) | (uint32_t)(part & 0xFF);
            part = 0; digits = 0;
        } else return 0;
        s++;
    }
    if (digits == 0) return 0;
    ip = (ip << 8) | (uint32_t)(part & 0xFF);
    return ip;                     /* 大端拼装，等价于 htonl 结果 */
}

static int mb_entropy_func(void *data, unsigned char *out, size_t len) {
    static uint64_t seed = 0;
    unsigned char *p = out;
    (void)data;
    if (seed == 0) seed = mb_now_us() ^ 0x9E3779B97F4A7C15ULL;
    while (len--) {
        seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
        *p++ = (unsigned char)(seed >> 33);
    }
    return 0;
}

/*
 * TLS1.2 白名单。
 *
 * r37：必须同时包含 ECDHE_RSA 与 ECDHE_ECDSA——两个源的要求正好相反，
 * 这一点在宿主机上用强制 TLS1.2 实测过：
 *
 *   coverartarchive.org   ECDHE_RSA   -> handshake_failure
 *                         ECDHE_ECDSA -> OK
 *   archive.org           ECDHE_RSA   -> OK
 *                         ECDHE_ECDSA -> handshake_failure
 *
 * 封面链是 coverartarchive.org(307) -> archive.org(302) -> iaXXXXXX.us.archive.org(200)，
 * 前两跳一个只认 ECDSA、一个只认 RSA。只有 RSA 套件时第一跳就失败，
 * 封面永远拿不到；只有 ECDSA 套件时第二跳失败。
 *
 * musicbrainz.org 只认 RSA，所以 RSA 放在前面：服务端取"第一个双方都支持的"，
 * MB 仍走 RSA（已验证可用），CAA 则自动落到 ECDSA 那几条。
 *
 * ECDHE_ECDSA 的密钥交换签名验证走 ecdsa_verify（EC 点运算），不碰
 * mpi_exp_mod，因此不受 r29 那个 ppu64 模幂问题影响。
 */
static const int mb_ciphers[] = {
    /* RSA：musicbrainz.org / archive.org / itunes */
    TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256,
    TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384,
    TLS_ECDHE_RSA_WITH_AES_128_CBC_SHA256,
    /* ECDSA：coverartarchive.org */
    TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256,
    TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384,
    TLS_ECDHE_ECDSA_WITH_AES_128_CBC_SHA256,
    0
};

/*
 * 建 socket 前的内核网络内存门控——照抄 webMAN include/init/socket.h 的
 * wait_for_new_socket()。原理：PS3 的 socket() 要从内核网络协议控制块
 * (PCB) 池分配内存；开机早期 VSH 尚未把这池子备好，此时裸 socket() 会
 * 阻塞/挂整机。webMAN 的所有出站都先查 free_current >= 256KiB 才建 socket，
 * 不足就睡 2 秒重试 10 次。这就是 webMAN 不挂的关键保护，项目此前完全没有。
 *
 * 与 webMAN 的一处差异：webMAN 用 sys_ppu_thread_sleep(2)，本项目改用
 * mb_sleep_us()（select(0)）——后者在本环境每轮 drain 都在用、实证可用，
 * 而 sys_timer_usleep/thread_sleep 在开机路径属未证实原语（见 mb_now_us 注）。
 *
 * 返回 0 = 可以继续建 socket；非 0 = 重试耗尽，放弃本次查询（不挂机）。
 */
#define MB_MIN_KERNEL_FREE   (256 * 1024)
#define MB_SOCK_MAX_TRIES    10
#define MB_SOCK_RETRY_US     (2ULL * 1000 * 1000)

static int mb_wait_for_socket(void) {
    int tries;

    /* 2026-12-08 真机双对照结论：sys_net_if_ctl(GET_MEMORY_FREE_CURRENT) 在
     * VSH 裸线程里必挂（15s/60s 延时、先建 socket、先初始化网络四种变体全挂），
     * 而且这个门控并非必要——移除后 socket() 立刻返回合法 fd 0x40000000。
     * 改成用 socket() 返回值合法性做就绪判据，与 netprobe L7 的 S0 段一致。 */
    for (tries = 0; tries < MB_SOCK_MAX_TRIES; tries++) {
        int probe = socket(AF_INET, SOCK_STREAM, 0);
        if (probe >= 0) {
            socketclose(probe);
            return 0;
        }
        amg_drain_pending();          /* 等待期解 VSH 持锁，别让它干等 */
        sys_timer_usleep(MB_SOCK_RETRY_US);
    }
    debug_log(DEBUG_LEVEL_ERROR, "mb: net stack not ready after %d tries", tries);
    return -1;
}

/* select 驱动的收发 bio（实证唯一可靠超时，见头注）。
 *
 * r27：BIO 是"握手挂死"最可疑的一层——若 select() 本身不返回，外面的
 * 30 秒轮询根本没有机会执行。这里对前若干次调用逐次落盘，把
 * "select 不返回" 与 "握手状态机空转" 区分开。 */
#define MB_BIO_LOG_MAX 16
static int mb_bio_calls = 0;

static int mb_bio_recv(void *ctx, unsigned char *buf, size_t len) {
    int fd = *(const int *)ctx;
    fd_set rfds;
    struct timeval tv;
    int n, sel;
    int tag = (mb_bio_calls < MB_BIO_LOG_MAX) ? ++mb_bio_calls : 0;

    if (tag) debug_log(DEBUG_LEVEL_INFO, "mb: bio recv enter #%d fd=%d len=%u",
                       tag, fd, (unsigned)len);
    FD_ZERO(&rfds);
    FD_SET(fd, &rfds);
    tv.tv_sec = MB_IO_TIMEOUT_SEC;
    tv.tv_usec = 0;
    sel = select(fd + 1, &rfds, NULL, NULL, &tv);
    if (tag) debug_log(DEBUG_LEVEL_INFO, "mb: bio recv select=%d #%d",
                       sel, tag);
    if (sel <= 0)
        return POLARSSL_ERR_NET_CONN_RESET;   /* 1.3.9 裁剪版无 NET_TIMEOUT */
    n = (int)recv(fd, buf, len, 0);
    if (tag) debug_log(DEBUG_LEVEL_INFO, "mb: bio recv n=%d #%d", n, tag);
    if (n < 0) return POLARSSL_ERR_NET_CONN_RESET;   /* 真错误 */
    if (n == 0) return 0;                            /* 干净 EOF：ssl_read 会返回 0 */
    return n;
}

static int mb_bio_send(void *ctx, const unsigned char *buf, size_t len) {
    int fd = *(const int *)ctx;
    fd_set wfds;
    struct timeval tv;
    int n;

    FD_ZERO(&wfds);
    FD_SET(fd, &wfds);
    tv.tv_sec = MB_IO_TIMEOUT_SEC;
    tv.tv_usec = 0;
    if (select(fd + 1, NULL, &wfds, NULL, &tv) <= 0)
        return POLARSSL_ERR_NET_WANT_WRITE;
    n = (int)send(fd, buf, len, 0);
    if (n <= 0) return POLARSSL_ERR_NET_CONN_RESET;
    return n;
}

/* 手工解析状态行 "HTTP/1.1 NNN ..."（sscanf 真机死锁） */
static int mb_parse_status(const char *resp) {
    const char *sp;
    int code = 0, digits = 0;

    if (strncmp(resp, "HTTP/", 5) != 0) return -1;
    sp = strchr(resp, ' ');
    if (!sp) return -1;
    while (sp[1 + digits] >= '0' && sp[1 + digits] <= '9' && digits < 3) {
        code = code * 10 + (sp[1 + digits] - '0');
        digits++;
    }
    return digits == 3 ? code : -1;
}

/*
 * 发起一次 HTTPS GET，返回 HTTP 状态码（传输层失败返回 -1）。
 * 响应（头部+body）整体落入 response——调用方按最后一个 \r\n\r\n 切分。
 */
static int mb_http_get(const char *host, const char *path, char *response,
                       size_t response_size, size_t *total_out) {
    static char request[512];
    static unsigned char rbuf[1024];
    static struct sockaddr_in serv_addr;
    int request_len;
    int fd = -1;
    int result = -1;
    int status_code = -1;
    size_t total = 0, written;
    uint64_t deadline;
    int ret;

    *total_out = 0;
    response[0] = '\0';
    memset(&mb_ssl, 0, sizeof mb_ssl);

    /* r17（2026-12-06 r15/r16 复盘）：本函数内所有 debug_buffer_flush
     * 删除——单线程 worker 里 VSH 的下一个 sdkrequest 若落在
     * "drain 完成→fsOpen" 的微秒缝隙，它持 FS 锁等响应、我们持锁等待
     * 无人在 accept loop → 必死锁（两轮实证死在入口 flush）。整条
     * mb_query 链路零 FS 调用，日志全留缓冲，由 amg_cache_refresh 的
     * out: 段统一落盘；drain 保留（纯 net，解除 VSH 持锁）。 */
    debug_log(DEBUG_LEVEL_INFO, "mb: get %s%s", host, path);
    amg_drain_pending();

    memset(&serv_addr, 0, sizeof serv_addr);
    serv_addr.sin_family = AF_INET;
    serv_addr.sin_port = htons(443);
    /*
     * r38：按**本次请求的 host** 解析，不再一律用 MB_HOST_IP。
     * 封面链最后一跳是 ia*.us.archive.org，与 MetaBrainz 不同机，必须真解析。
     * （注意：coverartarchive.org 与 musicbrainz.org 恰好同 IP，
     *  所以 r37 那次"解析结果看着像 MB 的 IP"其实是正确的。）
     */
    serv_addr.sin_addr.s_addr = mb_resolve_host(host);
    debug_log(DEBUG_LEVEL_INFO, "mb: target %s:%d ip=0x%x",
              host, 443, (unsigned)serv_addr.sin_addr.s_addr);
    if (serv_addr.sin_addr.s_addr == 0) {
        debug_log(DEBUG_LEVEL_ERROR, "mb: cannot resolve %s, abort", host);
        goto cleanup;
    }

    /* webMAN 规范：建 socket 前先过内核网络内存门控（mb_wait_for_socket）。
     * 这一步是 webMAN 不挂的基石，项目此前直接 socket() 跳过了。 */
    if (mb_wait_for_socket() != 0)
        goto cleanup;

    fd = socket(AF_INET, SOCK_STREAM, 0);
    debug_log(DEBUG_LEVEL_INFO, "mb: socket fd=%d", fd);
    amg_drain_pending();
    if (fd < 0) return -1;
    mb_bio_fd = fd;

    /* webMAN connect_to_server_ex 同款：connect 前给 SNDTIMEO 兜底。
     * 项目头注说 SO_*TIMEO "不可靠"——那是指单靠它做 recv 超时；这里按
     * webMAN 用法给 connect 加保险，recv/send 仍由 select BIO 兜底。 */
    {
        struct timeval tv;
        tv.tv_sec = 30;
        tv.tv_usec = 0;
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    }

    /* 2026-12-10 实机（r22）：SDK 里 EAGAIN=35、EINPROGRESS=36；
 * Sony 栈的非阻塞 connect 实际返回 **35 (EAGAIN)**。
 * 之前只按 36 判断，于是 EAGAIN 被当成真失败直接放弃。两个都当"进行中"。 */
#ifndef SYS_NET_EAGAIN
#define SYS_NET_EAGAIN 35
#endif
#ifndef SYS_NET_EINPROGRESS
#define SYS_NET_EINPROGRESS 36
#endif
    {
        /* 2026-12-09 实机（r3）：本环境 socket 默认非阻塞，connect 正常返回
         * EINPROGRESS(35)——这不是失败。要 select 等可写，再取 SO_ERROR。 */
        int crc = connect(fd, (const struct sockaddr *)&serv_addr, sizeof serv_addr);
        if (crc != 0) {
            int e = (int)sys_net_errno;
            if (e == SYS_NET_EAGAIN || e == SYS_NET_EINPROGRESS ||
                e == 35 || e == 36) {
                fd_set wfds;
                struct timeval tv;
                int ready, so_err = 0;
                socklen_t elen = sizeof so_err;

                FD_ZERO(&wfds);
                FD_SET(fd, &wfds);
                tv.tv_sec = 30; tv.tv_usec = 0;
                ready = select(fd + 1, NULL, &wfds, NULL, &tv);
                if (ready <= 0) {
                    /* 超时也取一次 SO_ERROR：区分"连不上"与"等得不够久" */
                    int late_err = 0; socklen_t late_len = sizeof late_err;
                    getsockopt(fd, SOL_SOCKET, SO_ERROR, &late_err, &late_len);
                    debug_log(DEBUG_LEVEL_ERROR,
                              "mb: connect wait rc=%d errno=%d SO_ERROR=%d",
                              ready, (int)sys_net_errno, late_err);
                    goto cleanup;
                }
                debug_log(DEBUG_LEVEL_INFO, "mb: connect in progress (errno=%d), waiting writable", e);
                getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &elen);
                if (so_err != 0) {
                    debug_log(DEBUG_LEVEL_ERROR, "mb: connect SO_ERROR=%d", so_err);
                    goto cleanup;
                }
            } else {
                debug_log(DEBUG_LEVEL_ERROR, "mb: connect fail errno=%d", e);
                goto cleanup;
            }
        }
    }
    debug_log(DEBUG_LEVEL_INFO, "mb: connected");
    {
        struct timeval tv;
        tv.tv_sec = 60;   /* connect 成功后放宽，与 webMAN 一致 */
        tv.tv_usec = 0;
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    }
    /* r27 定点：r25/r26 都停在上面那行之后、下面任何一行之前。
     * 逐段落盘，把"握手挂死"切成可指认的几段。日志是直接写文件的
     * （tlsprobe 阶段不在缓冲模式），所以停在哪个 step 就是死在哪。 */
    debug_log(DEBUG_LEVEL_INFO, "mb: step drain begin");
    amg_drain_pending();
    debug_log(DEBUG_LEVEL_INFO, "mb: step drbg begin");
    if (ctr_drbg_init(&mb_ctr_drbg, mb_entropy_func, NULL, NULL, 0) != 0) {
        debug_log(DEBUG_LEVEL_ERROR, "mb: drbg init failed");
        goto cleanup;
    }
    debug_log(DEBUG_LEVEL_INFO, "mb: step drbg ok, ssl_init begin");
    if (ssl_init(&mb_ssl) != 0) {
        debug_log(DEBUG_LEVEL_ERROR, "mb: ssl_init failed");
        goto cleanup;
    }
    debug_log(DEBUG_LEVEL_INFO, "mb: step ssl_init ok");
    ssl_set_endpoint(&mb_ssl, SSL_IS_CLIENT);
    ssl_set_authmode(&mb_ssl, SSL_VERIFY_NONE);
    ssl_set_rng(&mb_ssl, ctr_drbg_random, &mb_ctr_drbg);
    ssl_set_bio(&mb_ssl, mb_bio_recv, &mb_bio_fd, mb_bio_send, &mb_bio_fd);
    ssl_set_ciphersuites(&mb_ssl, mb_ciphers);
    ssl_set_min_version(&mb_ssl, SSL_MAJOR_VERSION_3, SSL_MINOR_VERSION_3);
    ssl_set_max_version(&mb_ssl, SSL_MAJOR_VERSION_3, SSL_MINOR_VERSION_3);
    ssl_set_hostname(&mb_ssl, host);   /* SNI 必须 */
    debug_log(DEBUG_LEVEL_INFO, "mb: step setup ok, handshake begin");

    deadline = mb_now_us() + MB_TLS_DEADLINE_US;
    /* r27：每轮记录 ret 与状态，观察是否在 WANT_READ 上空转、时间戳是否在走。
     * 最多记 24 轮，避免刷爆日志。 */
    int hs_iter = 0;
    while ((ret = ssl_handshake(&mb_ssl)) != 0) {
        if (ret != POLARSSL_ERR_NET_WANT_READ &&
            ret != POLARSSL_ERR_NET_WANT_WRITE) {
            debug_log(DEBUG_LEVEL_ERROR, "mb: handshake err 0x%x iter=%d",
                      (unsigned)ret, hs_iter);
            goto cleanup;
        }
        if (hs_iter < 24) {
            debug_log(DEBUG_LEVEL_INFO,
                      "mb: hs iter=%d ret=0x%x in_left=%u out_left=%u now=%u",
                      hs_iter, (unsigned)ret,
                      (unsigned)mb_ssl.in_left, (unsigned)mb_ssl.out_left,
                      (unsigned)(mb_now_us() / 1000000ULL));
        }
        hs_iter++;
        if (mb_now_us() > deadline) {
            debug_log(DEBUG_LEVEL_ERROR, "mb: handshake timeout iter=%d", hs_iter);
            goto cleanup;
        }
    }
    debug_log(DEBUG_LEVEL_INFO, "mb: TLS ok");
    amg_drain_pending();

    request_len = safe_snprintf(request, sizeof request,
        "GET %s HTTP/1.1\r\n"
        "Host: %s\r\n"
        "User-Agent: PS3_CD_Info_Plugin/1.0 (MusicBrainz)\r\n"
        "Accept: application/json\r\n"
        "Connection: close\r\n\r\n",
        path, host);
    if (request_len < 0 || (size_t)request_len >= sizeof request) {
        goto cleanup;
    }

    written = 0;
    while (written < (size_t)request_len) {
        ret = ssl_write(&mb_ssl, (unsigned char *)request + written,
                        (size_t)request_len - written);
        if (ret == POLARSSL_ERR_NET_WANT_READ ||
            ret == POLARSSL_ERR_NET_WANT_WRITE) {
            if (mb_now_us() > deadline) goto cleanup;
            continue;
        }
        if (ret <= 0) goto cleanup;
        written += (size_t)ret;
    }

    while (total < response_size - 1) {
        size_t room, chunk;
        ret = ssl_read(&mb_ssl, rbuf, sizeof rbuf);
        if (ret == POLARSSL_ERR_NET_WANT_READ ||
            ret == POLARSSL_ERR_NET_WANT_WRITE) {
            if (mb_now_us() > deadline) break;
            continue;
        }
        if (ret == 0) break;                       /* EOF（Connection: close） */
        /*
         * r30：把"对端正常关闭"与"真错误"分开。
         *
         * r29 实测在读完 301 响应后收到 0xffff8780 = -0x7880
         * = POLARSSL_ERR_SSL_PEER_CLOSE_NOTIFY（服务端 close_notify）。
         * 那是 TLS 层的正常结束，我们却当成错误记了一行 ERROR，现场很容易
         * 误判成握手失败。POLARSSL_ERR_SSL_CONN_EOF 同理。
         * 注意：这类结束必须发生在"已经收到完整报文"之后——响应头里的
         * Content-Length 由 mb_parse_status 之后的逻辑判断，这里只是不再
         * 报 ERROR。若在零字节就收到 close_notify，total 仍为 0，
         * 上层会看到 status<=0 并当失败处理。
         */
        if (ret == POLARSSL_ERR_SSL_PEER_CLOSE_NOTIFY ||
            ret == POLARSSL_ERR_SSL_CONN_EOF) {
            debug_log(DEBUG_LEVEL_INFO,
                      "mb: peer closed (0x%x) after %d bytes", (unsigned)ret, (int)total);
            break;
        }
        if (ret < 0) {                             /* 真错误：记下来再走 */
            debug_log(DEBUG_LEVEL_ERROR, "mb: ssl_read err 0x%x", (unsigned)ret);
            break;
        }
        room = response_size - 1 - total;
        chunk = (size_t)ret < room ? (size_t)ret : room;
        memcpy(response + total, rbuf, chunk);
        total += chunk;
        if (chunk < (size_t)ret) break;
    }
    response[total] = '\0';

    status_code = mb_parse_status(response);
    *total_out = total;
    result = 0;

cleanup:
    /* 用 socketclose 收尾（M3 的挂死是对 newlib close() 的实证，不是 socketclose）；
     * 失败路径上 socket 已不可用时直接跳过。 */
    if (fd >= 0) { socketclose(fd); fd = -1; }
    ssl_free(&mb_ssl);
    ctr_drbg_free(&mb_ctr_drbg);
    debug_log(DEBUG_LEVEL_INFO, "mb: done status=%d bytes=%d",
              status_code, (int)total);
    if (result != 0) {
        response[0] = '\0';
        *total_out = 0;
        return -1;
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

/*
 * mb_query 是不可重入的：内部共享全局 response[128KB]、limit 时间戳、
 * LRU 缓存与负缓存。当前唯一调用方是 amg_server 的监听线程；锁留着是因为
 * 这些状态一旦被第二条线程碰到就是覆盖式错乱（曾经的 prefetch worker 就是
 * 第二条线程，现已随 hook 一起移除），加锁的成本远低于重新排查一次。
 *
 * 串行化用"带睡眠的自旋"：被挡的一方每 1ms 让一次 CPU（syscall 141），
 * 因为持锁侧会做 1.1 秒限流和秒级网络 IO，裸转在双线程 PPU 上纯浪费。
 */
static volatile int mb_busy = 0;

static void mb_lock(void) {
    while (__sync_lock_test_and_set(&mb_busy, 1)) {
        while (mb_busy) mb_sleep_us(1000);
    }
}

static void mb_unlock(void) {
    __sync_lock_release(&mb_busy);
}

static int mb_query_locked(const char *discid_str, const char *toc_query,
                           CDInfo *out, const char *mb_discid) {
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

    /*
     * 请求 1（轻量）：fuzzy toc / discid 查询不带 recordings——只用来
     * 选择 release 拿 mbid。带 recordings 的全量响应实测可超 512KB
     * （22 个 release 全部展开），而曲目详情通过请求 2 按 mbid 精确
     * 获取（单个 release ~40KB），彻底消除截断。
     */
    /* static：mb_query_locked 仅 worker 单线程经 mb_lock 调用（第七轮栈死因） */
    static char path[1300];
    int path_length;
    if (toc_query && toc_query[0]) {
        /* fuzzy TOC：MusicBrainz 支持 /ws/2/discid/-?toc=... */
        /* inc 加 release-groups：响应里每个 release 带 release-group.id，
         * 供封面优先走 /release-group/<id>/front（跨地区统一封面）。
         * 实测只增几个字节，仍在 RESPONSE_SIZE 内。 */
        path_length = safe_snprintf(path, sizeof(path),
                "/ws/2/discid/-?fmt=json&inc=genres+release-groups&cdstubs=no&toc=%s",
                toc_query);
    } else if (mb_discid && mb_discid[0]) {
        /* 标准 DiscID：28 字符 MusicBrainz 格式（对标 libdiscid）。
         * 原先这里传 FreeDB 8 位 hex，API 一律回 "Invalid discid"。 */
        path_length = safe_snprintf(path, sizeof(path),
                "/ws/2/discid/%s?fmt=json&inc=release-groups&cdstubs=no",
                mb_discid);
    } else {
        /* 兼容旧调用：仍用 discid_str（若它是 FreeDB hex 会被 API 拒绝） */
        path_length = safe_snprintf(path, sizeof(path),
                "/ws/2/discid/%s?fmt=json&inc=release-groups&cdstubs=no",
                discid_str);
    }
    if (path_length < 0 || (size_t)path_length >= sizeof(path)) return -1;

    /* 匿名 1 req/s 限流：不足间隔就等齐 */
    mb_throttle();

    size_t total = 0;
    int status_code = mb_http_get(MB_HOST, path, response, sizeof(response), &total);

    /* 503 = 触发限流：等 2 秒重试一次 */
    /*
     * 503 重试 2 次（实测 MB 全局 busy 窗口可超 60 秒，单次重试命中率低）。
     * 时间预算：worker 是后台线程，2+2+2 秒重试不影响 recv 的 12 秒等待上限
     * 太多；依然全部失败则放行原始响应，XMB 走无元数据路径。
     */
    for (int retry = 0;
         status_code == MB_HTTP_SERVICE_UNAVAILABLE && retry < 2;
         retry++) {
        mb_sleep_us(2 * 1000 * 1000);
        last_request_us = mb_now_us();
        status_code = mb_http_get(MB_HOST, path, response, sizeof(response), &total);
    }

    /* 404 = MusicBrainz 没有这张盘：进负缓存，下次直接跳过网络 */
    if (status_code == MB_HTTP_NOT_FOUND) {
        neg_cache_add(id);
        return -1;
    }

    /* 其余非 200（含传输失败）不进负缓存——可能是暂时性故障 */
    if (status_code != MB_HTTP_OK) return -1;
    debug_dump_response("fuzzy", response, total);

    /* find_last：PS3 配了 HTTP 代理时响应含双头（代理 CONNECT 应答 +
     * 真响应），body 必须取最后一个头边界 */
    char *body = find_last(response, "\r\n\r\n");
    if (!body) body = response;
    else body += 4;

    memset(out, 0, sizeof(CDInfo));

    /*
     * 步骤 1：从轻量响应里挑 track-count 与实际轨道数一致的 release，
     * 拿它的 mbid。
     */
    const char *release_block = json_pick_release(body,
                                                  toc_query_track_count(toc_query));
    char picked_mbid[40] = {0};
    char picked_rgid[40] = {0};
    if (release_block) {
        json_get_release_str(release_block, "id", picked_mbid,
                             sizeof(picked_mbid));
        /* 请求 1 带 inc=release-groups，这里一次取出 group UUID。
         * 这一步零新增请求：同一响应体白捡的字段。 */
        json_get_release_group_id(release_block, picked_rgid,
                                  sizeof(picked_rgid));
        /* 套件信息：请求 1 的响应已含 media[]（inc=release-groups 时白捡），
         * 请求 2 的 inc=artist-credits+recordings+genres 不含 media，
         * 所以必须在这里解析。out 在步骤 2 不会被 memset，字段能保留。 */
        json_get_disc_info(release_block, mb_discid,
                           &out->disc_count, &out->disc_number);
    }
    if (!release_block || !picked_mbid[0]) {
        /* 200 但没有 releases/选不出：这张盘确实无元数据，进负缓存 */
        neg_cache_add(id);
        return -1;
    }

    /*
     * 步骤 2：用 mbid 精确取 release 详情（inc=recordings 展开
     * media[].tracks，单个 release 响应 ~40KB，无截断风险）。
     */
    mb_throttle();
    char path2[256];
    path_length = safe_snprintf(path2, sizeof(path2),
                           "/ws/2/release/%s?fmt=json&inc=artist-credits+recordings+genres",
                           picked_mbid);
    if (path_length < 0 || (size_t)path_length >= sizeof(path2)) return -1;

    status_code = mb_http_get(MB_HOST, path2, response, sizeof(response), &total);
    for (int retry = 0;
         status_code == MB_HTTP_SERVICE_UNAVAILABLE && retry < 2;
         retry++) {
        mb_sleep_us(2 * 1000 * 1000);
        last_request_us = mb_now_us();
        status_code = mb_http_get(MB_HOST, path2, response, sizeof(response), &total);
    }
    if (status_code != MB_HTTP_OK) return -1;   /* 刚选中的 release 突然不可用：按失败处理 */
    debug_dump_response("detail", response, total);

    body = find_last(response, "\r\n\r\n");
    if (!body) body = response;
    else body += 4;

    /* release lookup 的响应顶层就是 release 对象本身 */
    release_block = body;
    if (release_block) {
        /* 只读 release 顶层字段：media/tracks 里的同名键（艺术家 UUID、
         * 曲目 title）不能混进来。 */
        json_extract_artist_credit(
            json_toplevel_value(release_block, "artist-credit"),
            out->artist, MAX_STR_LEN);

        json_get_release_str(release_block, "title", out->album, MAX_STR_LEN);
        json_get_release_genre(release_block, out->genre, MAX_STR_LEN);
        /* release UUID：封面下载（Cover Art Archive）回退路径用 */
        json_get_release_str(release_block, "id", out->mbid, sizeof(out->mbid));
        /* release-group UUID：封面优先路径，跨地区统一（步骤 1 白捡） */
        if (picked_rgid[0]) memcpy(out->rgid, picked_rgid, sizeof(out->rgid));
        /* 发行日期：槽位 22 要求完整 "YYYY-MM-DD"（缺省补 01） */
        json_get_release_str(release_block, "date", out->release_date,
                             sizeof(out->release_date));
        normalize_release_date(out->release_date, sizeof(out->release_date));
        /* 按第一步解析出的碟号取对应 media 的曲目（多碟套装插入非第1碟时必需） */
        if (json_get_tracks_from_release(release_block, out, out->disc_number) < 0) {
            json_get_tracks(body, out);   /* 兜底：release 被截断时 */
        }

        /* 专辑总时长 = 各轨之和（AMG 槽位 23） */
        {
            uint32_t total = 0;
            for (int t = 0; t < out->track_count; t++) total += out->durations[t];
            out->total_duration = (total > 0 && total < 65536) ? (uint16_t)total : 0;
        }
    }

    out->discid = id;
    out->valid  = (out->artist[0] && out->album[0] && out->track_count > 0) ? 1 : 0;
    if (!out->valid) return -1;

    mb_cache_put(id, out);
    return 0;
}

/* 对外入口：串行化 + 转发。所有 return 路径都在 wrapper 里统一解锁。 */
int mb_query(const char *discid_str, const char *toc_query, CDInfo *out,
             const char *mb_discid) {
    int rc;

    mb_lock();
    rc = mb_query_locked(discid_str, toc_query, out, mb_discid);
    mb_unlock();
    return rc;
}

void cdinfo_to_amg_album(const CDInfo *info, AmgAlbum *album, AmgTrack *tracks) {
    if (!info || !album || !tracks) return;

    album->albumTitle = info->album;
    album->albumArtist = info->artist;
    album->albumGenre = info->genre[0] ? info->genre : "";
    album->trackCount = info->track_count;
    album->releaseDate = info->release_date[0] ? info->release_date : "";
    album->totalDuration = info->total_duration;
    album->discCount  = info->disc_count;
    album->discNumber = info->disc_number;
    /*
     * 封面引用槽（10/16/17/24）跟 AMG_ENABLE_COVER 走：
     * 关（默认）时置 0 —— 整条 BIN 取图链路零真机，先只跑文字信息；
     * 开了才让 mbid 生效，触发 XMB 二次取图。判据放在这里而不是调用方，
     * 避免"转换器填了、调用方又抹掉"两处真相。
     */
#if AMG_ENABLE_COVER
    album->coverRefId = (info->rgid[0] || info->mbid[0]) ? 90001 : 0;
#else
    album->coverRefId = 0;
#endif

    for (int i = 0; i < info->track_count && i < MAX_TRACKS; i++) {
        tracks[i].title = info->tracks[i];
        tracks[i].artist = NULL;   /* 无合辑数据时回退到专辑艺术家 */
        tracks[i].duration = info->durations[i];
    }
    album->tracks = tracks;
}

/* ------------------------------------------------------------------ */
/* 封面下载（CAA + iTunes 回退链）                                        */
/* ------------------------------------------------------------------ */

/*
 * 查询词 URL 编码：空格 -> '+'，字母数字与 -._~ 保留，其余按 %XX。
 * iTunes 的 Search API 只需这一种编码。
 */
static int cover_copy_jpeg(char *http, size_t total, unsigned char *buf, int cap, int *out_len);
#include "debug.h"

#ifdef HOST_TEST
/*
 * r41：宿主機构建没有日志实现。封面链里加了若干 INFO 诊断，不想为此给每个
 * 宿主機测试目标都链一个日志桩，这里直接空操作。真机路径不受影响。
 */
#define debug_log(...) ((void)0)
#endif


/* HTTP 状态码（原先取自 libhttp 头，现已移除系统 HTTP 栈） */

/* Cover Art Archive（front-250 会 307 到 archive.org，见 mb_fetch_cover） */

/* TLS/超时策略已移入 cellHttp 模块（mb_http_init 的 Conn/Send/Recv 15s） */



/* r12：真机实证 sysGetSystemTime 首次调用即挂（r7b/r8 死窗分析：死点在
 * throttle，socket 从未执行过）；sys_timer_usleep 在开机路径从未跑过
 * （watch 线程未启用），属未证实原语。时间源改读 timebase 寄存器——
 * 纯 CPU 指令零 syscall；睡眠改 select(0)——本环境每轮 drain 都在用、
 * 实证可用。 */
static uint64_t mb_now_us(void) {
#ifdef HOST_TEST
    return host_now_us();
#else
    uint64_t tb;
    __asm__ __volatile__("mfspr %0, 268" : "=r"(tb));
    return tb >> 6;   /* Cell PPU timebase = 64MHz → 微秒 */
#endif
}

#ifdef HOST_TEST
/* 宿主机：last_resp_N.txt 落盘由测试进程负责，这里空实现 */
static void debug_dump_response(const char *tag, const char *resp, size_t total) {
    (void)tag; (void)resp; (void)total;
}
#else
static void debug_dump_response(const char *tag, const char *resp, size_t total) {
    if (debug_get_level() < DEBUG_LEVEL_VERBOSE) return;

    char fn[80];
    safe_snprintf(fn, sizeof(fn), "/dev_hdd0/tmp/mb_resp_%s.txt", tag);
    int fd;
    if (sysLv2FsOpen(fn, SYS_O_WRONLY | SYS_O_CREAT | SYS_O_TRUNC, &fd, 0666, NULL, 0) != 0)
        return;
    uint64_t written;
    sysLv2FsWrite(fd, resp, total, &written);
    sysLv2FsClose(fd);
}
#endif /* HOST_TEST */

/* 找最后一次出现的 needle——经代理的响应含双 HTTP 头（代理的
 * CONNECT 应答 + 真响应），body 切分必须取最后一个 \r\n\r\n，
 * 否则会把第二个 HTTP 头当成 JPEG 数据开头。 */
static char *find_last(const char *hay, const char *needle) {
    char *p = NULL;
    const char *q = hay;
    while ((q = strstr(q, needle)) != NULL) {
        p = (char *)q;
        q++;
    }
    return p;
}

#if AMG_ENABLE_COVER || defined(HOST_TEST)
static void url_encode_term(const char *src, char *dst, size_t dst_size) {
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;

    for (; *src && o + 4 < dst_size; src++) {
        unsigned char ch = (unsigned char)*src;
        if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
            (ch >= '0' && ch <= '9') || ch == '-' || ch == '.' ||
            ch == '_' || ch == '~') {
            dst[o++] = (char)ch;
        } else if (ch == ' ') {
            dst[o++] = '+';
        } else {
            dst[o++] = '%';
            dst[o++] = hex[ch >> 4];
            dst[o++] = hex[ch & 0xF];
        }
    }
    dst[o] = '\0';
}

/*
 * 回退源：iTunes Search API（无需 key，mzstatic CDN 国内可达）。
 * artist+album 搜索专辑，取首个结果的 artworkUrl100 并升到 250x250。
 */


static char cover_http_buf[COVER_HTTP_BUF_SIZE];  /* 封面两源共用（worker 串行） */


/* 原始响应落盘（诊断用，VERBOSE 级）：社区用户报"解析失败"时，
 * /dev_hdd0/tmp/ 下的原始样本是定位协议问题的关键。响应缓冲 RESPONSE_SIZE
 * 为 128KB，足以容纳单条 release 详情，直接全量落盘——采样会丢掉中段，
 * 恰好是定位 JSON 截断/字段错位时最需要看的部分。 */

/* Zero-libc official builds have no strncasecmp; keep a bounded local one. */
static int cover_ci_prefix(const char *line, size_t len, const char *name) {
    size_t i = 0;
    while (name[i]) {
        char a, b;
        if (i >= len) return 0;
        a = line[i]; b = name[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b) return 0;
        i++;
    }
    return 1;
}

/* Binary-safe: only scan headers, never search inside JPEG bytes. */
static int cover_copy_jpeg(char *http, size_t total, unsigned char *buf,
                           int cap, int *out_len) {
    size_t start = 0, end, body, n, i;
    if (out_len) *out_len = 0;
    if (!http || !buf || cap <= 0 || !out_len) return -1;
    for (;;) {
        for (end = start; end + 3 < total; ++end)
            if (memcmp(http + end, "\r\n\r\n", 4) == 0) break;
        if (end + 3 >= total) return -1;
        body = end + 4;
        /* Accept a proxy CONNECT header followed by the origin HTTP header. */
        if (body + 5 <= total && memcmp(http + body, "HTTP/", 5) == 0) {
            start = body;
            continue;
        }
        break;
    }
    n = total - body;
    if (n < 4 || n > (size_t)cap) return -1;
    for (i = start; i < end;) {
        size_t line = i;
        while (i < end && http[i] != '\r') ++i;
        if (cover_ci_prefix(http + line, i - line, "Transfer-Encoding:"))
            return -1; /* Chunk decoding is not implemented: fail closed. */
        if (cover_ci_prefix(http + line, i - line, "Content-Length:")) {
            size_t value = 0, j = line + 15;
            while (j < i && (http[j] == ' ' || http[j] == '\t')) ++j;
            if (j == i) return -1;
            for (; j < i; ++j) {
                unsigned digit = (unsigned)(http[j] - '0');
                if (digit > 9) return -1;
                if (value > (size_t)cap / 10) return -1;
                value = value * 10 + digit;
                if (value > (size_t)cap) return -1;
            }
            if (value != n) return -1;   /* truncated or padded body */
        }
        i += 2;
    }
    if ((unsigned char)http[body] != 0xff || (unsigned char)http[body + 1] != 0xd8)
        return -1;
    /* Allow at most two trailing bytes after the JPEG EOI marker. */
    if (!((total >= 2 && (unsigned char)http[total - 1] == 0xd9 &&
           (unsigned char)http[total - 2] == 0xff) ||
          (total >= 3 && (unsigned char)http[total - 2] == 0xd9 &&
           (unsigned char)http[total - 3] == 0xff) ||
          (total >= 4 && (unsigned char)http[total - 3] == 0xd9 &&
           (unsigned char)http[total - 4] == 0xff))) return -1;
    memcpy(buf, http + body, n);
    *out_len = (int)n;
    return 0;
}

/* r37 封面诊断：最后成功/失败的那一跳与状态码，供上层日志区分失败原因。 */
static int mb_cover_diag = 0;
/* r41：是哪个源、哪一步失败的。CAA 用 hop 表达，iTunes 没有 hop 概念，
 * 只靠 hop/status 分不清"搜索失败"还是"取图失败"，所以单记一个名字。 */
static const char *mb_cover_where = "none";

int mb_cover_last_status(void) { return mb_cover_diag; }
const char *mb_cover_last_where(void) { return mb_cover_where; }

static int fetch_cover_itunes(const CDInfo *info,
                              unsigned char *buf, int cap, int *out_len) {
    char *http_buf = cover_http_buf;

    if (!info || !info->artist[0] || !info->album[0]) return -1;

    char term[256];
    {
        char raw[MAX_STR_LEN + MAX_STR_LEN + 2];
        safe_snprintf(raw, sizeof(raw), "%s %s", info->artist, info->album);
        url_encode_term(raw, term, sizeof(term));
    }

    char path[320];
    int path_len = safe_snprintf(path, sizeof(path),
                            "/search?term=%s&entity=album&limit=1", term);
    if (path_len < 0 || (size_t)path_len >= sizeof(path)) return -1;

    size_t total = 0;
    int status_code = mb_http_get("itunes.apple.com", path, http_buf,
                                  sizeof(cover_http_buf), &total);
    mb_cover_where = "itunes-search";
    mb_cover_diag = status_code;
    if (status_code != MB_HTTP_OK) return -1;

    /* artworkUrl100 是模板 URL，把尺寸段换成 250x250 提高清晰度 */
    const char *url_v = json_find_value(http_buf, "artworkUrl100");
    if (!url_v || *url_v != '"') {
        mb_cover_where = "itunes-no-artwork";
        return -1;
    }

    char art[512];   /* artworkUrl100 实测 ~137 字符，MAX_STR_LEN(128) 会截断 */
    if (json_copy_string(url_v, art, sizeof(art)) != 0) {
        mb_cover_where = "itunes-artwork-parse";
        return -1;
    }

    char *size_seg = strstr(art, "100x100bb");
    if (size_seg) memcpy(size_seg, "250x250bb", 9);

    /* 拆 https://host/path */
    const char *hp = art;
    if (strncmp(hp, "https://", 8) == 0) hp += 8;
    else if (strncmp(hp, "http://", 7) == 0) hp += 7;
    else return -1;

    char host[96];
    const char *slash = strchr(hp, '/');
    if (!slash || (size_t)(slash - hp) >= sizeof(host)) return -1;
    memcpy(host, hp, (size_t)(slash - hp));
    host[slash - hp] = '\0';

    status_code = mb_http_get(host, slash, http_buf, sizeof(cover_http_buf), &total);
    mb_cover_where = "itunes-image";
    mb_cover_diag = status_code;
    if (status_code != MB_HTTP_OK) return -1;

    if (cover_copy_jpeg(http_buf, total, buf, cap, out_len) != 0) {
        mb_cover_where = "itunes-jpeg";
        return -1;
    }
    mb_cover_where = "itunes-ok";
    return 0;
}


/*
 * 封面链式回退：
 *   1) CAA /release-group/<rgid>/front-250 —— 整张专辑的代表封面，跨地区
 *      统一，不会取到带日文侧标/格莱美贴纸的压盘版（TPAB 实测：同一
 *      DiscID 下 6 个 release，group 封面干净、release 封面因地区而异）。
 *   2) CAA /release/<mbid>/front-250 —— 老路径，group 无封面时回退。
 *   3) iTunes Search（mzstatic CDN，无需 key）—— archive.org 不可达时兜底。
 * CAA 两源都会 307 到 archive.org，国内网络常不稳，故整条链做两轮。
 */
/*
 * r41：CAA 是否已被判定为"本机不可达"。
 *
 * r40 实测：coverartarchive.org 第一跳 TLS 正常（307），但第二跳
 * archive.org（207.241.224.2）从这台 PS3 connect 超时、SO_ERROR=0，
 * 两次一致——是网络可达性问题。可 CAA 每跳都要先耗掉一个 connect 超时
 * 窗口，若每次刷新都先走一遍死路，文字刷新会被拖慢几十秒。
 *
 * 所以保留"CAA 优先"这个既有契约（宿主机 cover_pipeline 断言的就是它），
 * 但一旦观测到 CAA 出现传输级失败（status < 0），就把 iTunes 提到前面，
 * 本会话后续刷新不再重走死路。换到能通 archive.org 的网络时，
 * 进程重启后 caa_unreachable 归零，CAA 自然又回到首位。
 *
 * cdinfo_coverprobe 探针在开机时会先跑一次，正好起到"探测并把选择定下来"
 * 的作用，于是第一次真正刷新就已经走对路径。
 */

int mb_fetch_cover(const CDInfo *info, unsigned char *buf, int cap, int *out_len) {
    if (out_len) *out_len = 0;
    if (!info || !buf || cap <= 0 || !out_len) return -1;

    /*
     * r57：封面源只保留 iTunes。
     *
     * Cover Art Archive 链路（coverartarchive.org → archive.org →
     * ia*.us.archive.org）在实测网络下第二跳就连不上，
     * 而且它只认 ECDSA、每次还要先耗一个 connect 超时。
     * 反复实测后取消该路径：iTunes Search API + mzstatic CDN
     * 在 r41/r45/r55 多轮实机上稳定拿到 21567 B JPEG。
     *
     * 网络瞬时性故障仍然普遍，所以保留两轮重试，中间等 2 秒。
     */
    for (int attempt = 0; attempt < 2; attempt++) {
        if (attempt > 0) mb_sleep_us(2 * 1000 * 1000);

        debug_log(DEBUG_LEVEL_INFO, "cover: try itunes (attempt %d)", attempt);
        if (fetch_cover_itunes(info, buf, cap, out_len) == 0) {
            debug_log(DEBUG_LEVEL_INFO, "cover: itunes OK %d bytes", *out_len);
            return 0;
        }
        debug_log(DEBUG_LEVEL_INFO, "cover: itunes failed (where=%s status=0x%x)",
                  mb_cover_last_where(), (unsigned)mb_cover_last_status());
    }
    return -1;
}
#endif /* AMG_ENABLE_COVER || defined(HOST_TEST) */
