#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include <stdint.h>
#include <sys/prx.h>
#include <lv2/sysfs.h>
#include <ppu-lv2.h>
#include <lv2/syscalls.h>
#include <lv2/systime.h>
#include "debug.h"

/*
 * 日志基础设施：/dev_hdd0/tmp/cd_plugin_debug.log 记录运行时行为，
 * 是真机排错与社区问题反馈的主要信息来源。调用点分布在
 * hook_net.c / main.c。调用者由用户决定是否开启屏幕通知（见下），
 * 未开启时 debug_notify 的内容仍写入日志。
 */

/*
 * XMB 屏幕通知：调用 VSH 内部的 "notify" 属性消息包装函数（创建 "WBRW"
 * 元素 → 设置 "notify" 属性 → 发送文档；IDA 逆向自 4.93 vsh.self 的
 * sub_1496C8，经 "notify" 字符串引用定位，签名单参数 const char*）。
 *
 *   entry = 0x1496C8，toc = 0x6F5558（均为 4.93 专用值，跨固件会漂移）
 *
 * 调用方式与 hook_net.c 的 trampoline descriptor 相同：构造 24 字节 OPD
 * {entry, toc, 0}，函数指针指向它，编译器按 ELFv1 约定解引用。
 *
 * 这两个地址跨固件会漂移，因此只有在 /dev_flash/vsh/etc/version.txt
 * 报告 4.93 时才启用（debug_write_env_header 里置位）；其他固件仅写
 * 日志、不弹通知。多固件支持需运行时按特征/NID 定位后再扩展。
 */
static struct {
    uint64_t entry;
    uint64_t toc;
    uint64_t env;
} vsh_notify_desc = { 0x1496C8, 0x6F5558, 0 };

typedef int (*vsh_notify_t)(const char *text);

static int debug_level = DEBUG_LEVEL_INFO;
static int debug_initialized = 0;
/* 仅当固件版本与硬编码 OPD 匹配时才允许调用 VSH notify（见文件头注释） */
static int vsh_notify_enabled = 0;

/* 插件版本（环境摘要头用，随发布更新） */
#define PLUGIN_VERSION "0.0.8"

/*
 * 环境摘要头：每次插件启动写一次。社区反馈兼容性问题时，这份摘要
 * 能免掉用户手动描述固件版本/插件版本/hook 状态。
 * 固件版本读 /dev_flash/vsh/etc/version.txt 首行（release:04.9300: 格式），
 * 零依赖、无需 PS3MAPI。机型与 CFW/HEN 类型留给用户在问题报告里注明。
 */
static void debug_write_env_header(void) {
    char fw[32] = "unknown";
    int fd;
    if (sysFsOpen("/dev_flash/vsh/etc/version.txt", SYS_O_RDONLY, &fd, NULL, 0) == 0) {
        char buf[64];
        uint64_t nread = 0;
        if (sysFsRead(fd, buf, sizeof(buf) - 1, &nread) == 0 && nread > 0) {
            buf[nread] = '\0';
            /* "release:04.9300:" -> "4.93" */
            char *p = strstr(buf, "release:");
            if (p) {
                p += 8;
                int i = 0;
                while (p[i] && p[i] != ':' && i < (int)sizeof(fw) - 1) i++;
                p[i] = '\0';
                /* "04.9300" -> "4.93"：去掉前导零和尾随零 */
                char *e = p + strlen(p);
                while (e > p && e[-1] == '0') *(--e) = '\0';
                while (p[0] == '0' && p[1] != '.' && p[1] != '\0') p++;
                snprintf(fw, sizeof(fw), "%s", p);
            }
        }
        sysFsClose(fd);
    }

    /*
     * notify 的 entry/toc 是 4.93 专用地址，其他固件（或地址漂移的 CFW）
     * 跳过去会直接崩 VSH。只有版本完全匹配才启用；其余固件只写日志。
     */
    vsh_notify_enabled = (strcmp(fw, "4.93") == 0);

    debug_log(DEBUG_LEVEL_INFO,
              "=== env: plugin=%s, fw=%s, notify=%s ===",
              PLUGIN_VERSION, fw,
              vsh_notify_enabled ? "enabled(4.93)" : "disabled");
}

void debug_init(int level) {
    debug_level = level;
    debug_initialized = 1;

    /* 写一条初始化日志 */
    sysFSStat st;
    if (sysFsStat("/dev_hdd0/tmp", &st) == 0) {
        int fd;
        if (sysFsOpen("/dev_hdd0/tmp/cd_plugin_debug.log",
                      SYS_O_WRONLY | SYS_O_CREAT | SYS_O_APPEND, &fd, NULL, 0) == 0) {
            const char *msg = "[DEBUG] Debug system initialized\n";
            uint64_t written;
            sysFsWrite(fd, msg, strlen(msg), &written);
            sysFsClose(fd);
        }
    }

    debug_write_env_header();

    if (debug_level >= DEBUG_LEVEL_INFO) {
        debug_notify("CD Info Plugin %s ready", PLUGIN_VERSION);
    }
}

int debug_get_level(void) {
    return debug_level;
}

void debug_set_level(int level) {
    debug_level = level;
}

void debug_notify(const char *format, ...) {
    if (!debug_initialized || debug_level == DEBUG_LEVEL_NONE) return;

    char text[256];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);

    /* XMB 屏幕通知（单参数 notify 包装，OPD 见文件头注释）。
     * 固件版本不匹配时只写日志，绝不跳硬编码地址。 */
    if (vsh_notify_enabled) {
        ((vsh_notify_t)(uintptr_t)&vsh_notify_desc)(text);
    }

    /* 屏幕通知的同时写进日志，保证排错信息不丢 */
    debug_log(DEBUG_LEVEL_INFO, "NOTIFY: %s", text);
}

void debug_notify_icon(const char *text, int icon_type) {
    if (!debug_initialized || debug_level == DEBUG_LEVEL_NONE) return;

    /* 图标类型影响通知的外观 */
    /* 0=信息 1=警示 2=好友 等 */
    (void)icon_type;  /* 留待后续实现 */

    debug_notify("%s", text);
}

void debug_log(int level, const char *format, ...) {
    if (!debug_initialized || level > debug_level) return;

    char text[512];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);

    /* 写入调试日志（行首带开机秒数，便于把日志与用户操作对齐） */
    int fd;
    if (sysFsOpen("/dev_hdd0/tmp/cd_plugin_debug.log",
                  SYS_O_WRONLY | SYS_O_CREAT | SYS_O_APPEND, &fd, NULL, 0) == 0) {
        char log_line[640];
        const char *level_str = (level == DEBUG_LEVEL_ERROR) ? "ERROR" :
                               (level == DEBUG_LEVEL_INFO) ? "INFO" : "VERBOSE";
        uint64_t us = sysGetSystemTime();
        snprintf(log_line, sizeof(log_line), "[%llu.%03llu][%s] %s\n",
                 us / 1000000ULL, (us / 1000ULL) % 1000ULL,
                 level_str, text);
        uint64_t written;
        sysFsWrite(fd, log_line, strlen(log_line), &written);
        sysFsClose(fd);
    }
}
