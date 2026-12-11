#ifndef HOST_TEST
#include "official_compat.h"
#endif
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include <stdint.h>
     /* SYS_O_* / sysFSStat */
      /* sysLv2Fs* */
#include <sys/prx.h>
    /* sysGetSystemTime */
#include "debug.h"

/*
 * 日志基础设施：/dev_hdd0/tmp/cd_plugin_debug.log 记录运行时行为，
 * 是真机排错与社区问题反馈的主要信息来源。调用点分布在
 * hook_net.c / main.c。调用者由用户决定是否开启屏幕通知（见下），
 */

/*
 * XMB 屏幕通知：调用 VSH 内部的 "notify" 属性消息包装函数（创建 "WBRW"
 * 元素 → 设置 "notify" 属性 → 发送文档；IDA 逆向自 4.93 vsh.self 的
 * sub_1496C8，经 "notify" 字符串引用定位，签名单参数 const char*）。
 *
 *   entry = 0x1496C8，toc = 0x6F5558
 *
 * 调用方式与 hook_net.c 的 trampoline descriptor 相同：构造 24 字节 OPD
 * {entry, toc, 0}，函数指针指向它，编译器按 ELFv1 约定解引用。
 *
 * 4.91 实测复用同一组地址：IDA 逆向 4.91 OFW 的 vsh.self 后，sub_1496C8
 * 的入口、函数机器码（300 字节逐字节一致）、"notify" 字符串 vaddr、
 * 段布局（text 0x10000 / data 0x6C0000）均与 4.93 完全相同，TOC
 * 0x6F5558 落在 data 段同一相对位置。故 4.91 与 4.93 共用此 OPD。
 *
 * 4.92 未单独逆向：它处于已验证的 4.91 / 4.93 之间，推断同一段 vsh 代码
 * 未改动、OPD 相同（用户决定按此推断启用，未在 4.92 真机上验证）。若
 * 4.92 真机弹通知时崩溃，应立刻移除该分支并改用日志调试。
 *
 * 其余固件地址可能漂移，跳错会崩 VSH——只有在
 * /dev_flash/vsh/etc/version.txt 报告 4.91 / 4.92 / 4.93 时才启用
 * （debug_write_env_header 里置位）；其他固件仅写日志、不弹通知。
 */


/* ------------------------------------------------------------------ */
/* 轻量 printf 格式化：不依赖 newlib stdio。
 * VSH 插件的 worker 线程里 vsnprintf/snprintf 会因 stdio 锁（无 TLS）死锁，
 * 实测卡在 debug_log 的 vsnprintf 处。这里手写支持日志用到的格式符：
 * %s %d %u %x %llu %03llu，其余按字面输出。
 * ------------------------------------------------------------------ */
static void mini_append(char *dst, size_t cap, size_t *len, const char *src, size_t n) {
    for (size_t i = 0; i < n && *len + 1 < cap; ++i) dst[(*len)++] = src[i];
    dst[*len] = 0;
}

static void mini_num(char *dst, size_t cap, size_t *len, uint64_t v, int base, int pad) {
    char tmp[24];
    int n = 0;
    static const char *digits = "0123456789abcdef";
    do { tmp[n++] = digits[v % (uint64_t)base]; v /= (uint64_t)base; } while (v);
    /*
     * 补零必须用独立的下标 i 推进：n 是"已生成的位数"，后面还要靠它
     * 倒序取 tmp。原先这里写成 while (n < pad) 却只累加 *len、不动 n，
     * 于是只要 pad > 位数就永远 1 < pad，一路补零把整个缓冲写满，
     * 数字连同后续内容一起被吃掉（%03llu 实测输出 255 个 '0'）。
     */
    for (int i = n; i < pad && *len + 1 < cap; i++) dst[(*len)++] = '0';
    while (n > 0 && *len + 1 < cap) dst[(*len)++] = tmp[--n];
    dst[*len] = 0;
}

static void mini_vformat(char *out, size_t cap, const char *fmt, va_list ap) {
    size_t len = 0;
    out[0] = 0;
    for (const char *p = fmt; *p && len + 1 < cap; ++p) {
        if (*p != '%') { out[len++] = *p; continue; }
        ++p;
        if (!*p) break;
        int pad = 0;
        while (*p >= '0' && *p <= '9') { pad = pad * 10 + (*p - '0'); ++p; }
        int is_long = 0;
        if (*p == 'l') { is_long = 1; ++p; if (*p == 'l') ++p; }  /* %lu / %llu */
        char c = *p;
        switch (c) {
        case 's': {
            const char *s = va_arg(ap, const char *);
            if (!s) s = "(null)";
            mini_append(out, cap, &len, s, strlen(s));
            break;
        }
        case 'd': {
            int v = va_arg(ap, int);
            /* 负数取绝对值要放大到 64 位：-INT_MIN 仍是 INT_MIN，
             * 实测 %d 收到 INT_MIN 会打成 -18446744071562067968。 */
            uint64_t mag = (v < 0) ? (uint64_t)(-(int64_t)v) : (uint64_t)v;
            if (v < 0 && len + 1 < cap) out[len++] = '-';
            mini_num(out, cap, &len, mag, 10, pad);
            break;
        }
        case 'u':
            mini_num(out, cap, &len,
                     is_long ? va_arg(ap, uint64_t) : (uint64_t)va_arg(ap, unsigned int),
                     10, pad);
            break;
        case 'x':
            mini_num(out, cap, &len,
                     is_long ? va_arg(ap, uint64_t) : (uint64_t)va_arg(ap, unsigned int),
                     16, pad);
            break;
        /*
         * %p 显式支持：默认分支只吐一个字符、不消费参数，一旦有人写
         * "%p %s" 后面的 %s 就会把指针当字符串解引用（实测 SIGSEGV）。
         * 指针宽度在本平台固定 64 位，按十六进制打出即可。
         */
        case 'p':
            mini_append(out, cap, &len, "0x", 2);
            mini_num(out, cap, &len, (uint64_t)(uintptr_t)va_arg(ap, void *), 16, 0);
            break;
        /*
         * %% 必须单独处理：默认分支现在会原样吐回 "%+字符"，若不拦下来，
         * "100%%" 会打成 "100%%" 而不是 printf 语义的 "100%"。
         */
        case '%':
            if (len + 1 < cap) out[len++] = '%';
            break;
        default:
            /* 未知格式符：吐字符本身并原样保留 '%'，参数是否错位由调用方负责 */
            if (len + 1 < cap) out[len++] = '%';
            if (len + 1 < cap) out[len++] = c;
            break;
        }
    }
    out[len] = 0;
}

/*
 * 缓冲模式（2026-12-06 M6 第三轮定案；r17 扩展到 debug_trace）：
 * 缓存刷新期间 VSH 会再发 sdkrequest 并持 FS 锁同步等响应，任何直写
 * 日志的 sysLv2FsOpen 都与它互等 → 整机挂（r15/r16 两轮实证死在
 * mb_http_get 入口的 flush fsOpen）。开启后 debug_log/debug_trace 只把
 * 行拼进内存，debug_buffer_flush 一次性落盘。32KB：mb 链路日志 +
 * 冷却/查询期 drain 的 req dump（每条 sdkrequest ~1.6KB）都装得下。
 */
static int  dbg_buf_mode = 0;
static char dbg_buf[8192];
static int  dbg_buf_len  = 0;

/* ------------------------------------------------------------------ */
/* 原生追踪探针：直接用 sysLv2FsWrite 写 cd_plugin_debug.log，不依赖 debug 状态，
 * 也不引用 VSH 内部函数。用于定位 VSH 裸线程环境下的阻塞点。           */
/* ------------------------------------------------------------------ */
void debug_trace(const char *msg) {
    s32 fd;
    u64 written = 0;
    char line[512];
    size_t n = strlen(msg);
    if (n > sizeof(line) - 2) n = sizeof(line) - 2;
    memcpy(line, msg, n);
    line[n] = '\n';
    if (dbg_buf_mode) {
        /* r17：刷新窗口内 trace 也不碰 FS（见上注） */
        if (dbg_buf_len + (int)n + 1 < (int)sizeof dbg_buf) {
            memcpy(dbg_buf + dbg_buf_len, line, n + 1);
            dbg_buf_len += (int)n + 1;
        }
        return;
    }
    if (sysLv2FsOpen("/dev_hdd0/tmp/cd_plugin_debug.log",
                     SYS_O_WRONLY | SYS_O_CREAT | SYS_O_APPEND,
                     &fd, 0666, NULL, 0) == 0) {
        sysLv2FsWrite(fd, line, n + 1, &written);
        sysLv2FsFsync(fd);
        sysLv2FsClose(fd);
    }
}

static int debug_level = DEBUG_LEVEL_INFO;
static int debug_initialized = 0;
/* 仅当固件版本与硬编码 OPD 匹配时才允许调用 VSH notify（见文件头注释） */

/* 插件版本（环境摘要头用，随发布更新） */
#define PLUGIN_VERSION "0.0.4"

/*
 * 环境摘要头：每次插件启动写一次。社区反馈兼容性问题时，这份摘要
 * 能免掉用户手动描述固件版本/插件版本/hook 状态。
 * 固件版本读 /dev_flash/vsh/etc/version.txt 首行（release:04.9300: 格式），
 * 零依赖、无需 PS3MAPI。机型与 CFW/HEN 类型留给用户在问题报告里注明。
 */
static void debug_write_env_header(void) {
    debug_trace("env: enter");
    /*
     * VSH 插件运行在 Cobra 内核创建的裸线程上：这里读 /dev_flash 的固件版本
     * 不可靠（VSH 下该路径常不可访问，实测会阻塞），且随后跳进 VSH 内部的
     * notify OPD 更危险（裸线程无 TLS，跳错地址直接崩 XMB）。
     * 因此在 VSH 插件模式下：固件探测与屏幕通知一律禁用，只保留日志。
     * 固件/机型信息改由用户在问题报告里注明即可，不影响核心功能。
     */

    debug_log(DEBUG_LEVEL_INFO,
              "=== env: plugin=%s, notify=disabled (VSH safe), level=%s ===",
              PLUGIN_VERSION,
              debug_level >= DEBUG_LEVEL_VERBOSE ? "VERBOSE" :
              debug_level >= DEBUG_LEVEL_INFO ? "INFO" :
              debug_level >= DEBUG_LEVEL_ERROR ? "ERROR" : "NONE");
    debug_trace("env: done");
}

/*
 * 运行时切 VERBOSE：/dev_hdd0/tmp/cd_plugin_verbose.txt 存在即用 VERBOSE。
 * 真机调试无需重编译/刷 SPRX——放个空文件、重载插件即可。文件不存在时
 * 保持调用方传入的级别（正常发布为 INFO）。
 */
static int debug_verbose_requested(void) {
    sysFSStat st;
    return (sysLv2FsStat("/dev_hdd0/tmp/cd_plugin_verbose.txt", &st) == 0);
}

void debug_init(int level) {
    debug_trace("debug_init: enter");
    /* 标记文件优先于传入级别，仅向上提升，不降低调用方显式设定的级别 */
    if (debug_verbose_requested() && level < DEBUG_LEVEL_VERBOSE) {
        level = DEBUG_LEVEL_VERBOSE;
    }
    debug_trace("debug_init: verbose check done");
    debug_level = level;
    debug_initialized = 1;

    /* 写一条初始化日志 */
    sysFSStat st;
    if (sysLv2FsStat("/dev_hdd0/tmp", &st) == 0) {
        int fd;
        if (sysLv2FsOpen("/dev_hdd0/tmp/cd_plugin_debug.log",
                      SYS_O_WRONLY | SYS_O_CREAT | SYS_O_APPEND, &fd, 0666, NULL, 0) == 0) {
            const char *msg = "[DEBUG] Debug system initialized\n";
            uint64_t written;
            sysLv2FsWrite(fd, msg, strlen(msg), &written);
            sysLv2FsClose(fd);
        }
    }

    debug_trace("debug_init: before env header");
    debug_write_env_header();
    debug_trace("debug_init: after env header");

    if (debug_level >= DEBUG_LEVEL_INFO) {
        debug_log(DEBUG_LEVEL_INFO, "CD Info Plugin %s ready", PLUGIN_VERSION);
    }
    debug_trace("debug_init: done");
}

int debug_get_level(void) {
    return debug_level;
}

void debug_set_level(int level) {
    debug_level = level;
}


/* debug_buffer_begin/flush：缓冲状态变量定义在 debug_trace 上方（r17）。 */
void debug_buffer_begin(void) {
    dbg_buf_len  = 0;
    dbg_buf_mode = 1;
}

void debug_buffer_flush(void) {
    dbg_buf_mode = 0;
    if (dbg_buf_len <= 0) return;

    int fd;
    if (sysLv2FsOpen("/dev_hdd0/tmp/cd_plugin_debug.log",
                     SYS_O_WRONLY | SYS_O_CREAT | SYS_O_APPEND,
                     &fd, 0666, NULL, 0) == 0) {
        uint64_t written = 0;
        sysLv2FsWrite(fd, dbg_buf, (size_t)dbg_buf_len, &written);
        sysLv2FsFsync(fd);
        sysLv2FsClose(fd);
    }
    dbg_buf_len = 0;
}

void debug_log(int level, const char *format, ...) {
    if (!debug_initialized || level > debug_level) return;

    /* 99 轨 TOC 串约 700 字节，留足余量。用 mini 格式化器避免 newlib stdio
     * 的锁（VSH 裸线程无 TLS 会在 vsnprintf 死锁）。 */
    /* static（第七轮栈审计）：本帧 2384B 会叠加在任何调用者深度上；
     * loader 建 worker 后不再调 debug_log（只剩 probe_log+syscall41），
     * 运行期唯一调用方是 worker 单线程。 */
    static char text[1024];
    va_list args;
    va_start(args, format);
    mini_vformat(text, sizeof(text), format, args);
    va_end(args);

    static char log_line[1200];
    size_t len = 0;
    const char *level_str = (level == DEBUG_LEVEL_ERROR) ? "ERROR" :
                           (level == DEBUG_LEVEL_INFO) ? "INFO" : "VERBOSE";
    mini_append(log_line, sizeof(log_line), &len, "[", 1);
    mini_append(log_line, sizeof(log_line), &len, level_str, strlen(level_str));
    mini_append(log_line, sizeof(log_line), &len, "] ", 2);
    mini_append(log_line, sizeof(log_line), &len, text, strlen(text));
    mini_append(log_line, sizeof(log_line), &len, "\n", 1);

    if (dbg_buf_mode) {
        if (dbg_buf_len + (int)len < (int)sizeof dbg_buf) {
            memcpy(dbg_buf + dbg_buf_len, log_line, len);
            dbg_buf_len += (int)len;
        }
        return;
    }

    int fd;
    if (sysLv2FsOpen("/dev_hdd0/tmp/cd_plugin_debug.log",
                     SYS_O_WRONLY | SYS_O_CREAT | SYS_O_APPEND,
                     &fd, 0666, NULL, 0) == 0) {
        uint64_t written = 0;
        sysLv2FsWrite(fd, log_line, len, &written);
        sysLv2FsFsync(fd);
        sysLv2FsClose(fd);
    }
}
