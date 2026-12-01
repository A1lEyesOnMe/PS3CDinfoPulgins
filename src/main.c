#include <stdio.h>
#include <string.h>

/* PSL1GHT/PS3DK 的 syscall 宏在严格 C99 下用 GNU asm 拼写 */
#if defined(__STRICT_ANSI__)
#define asm __asm__
#endif

#include <sys/prx.h>
#ifdef PS3DK_BUILD
/* VSH 裸线程（无 TLS）上起线程必须用 liblv2prx 的 sys_ppu_thread_create，
 * 它不读 TLS；sysThreadCreate 是 liblv2 封装，在裸线程上会失败。 */
#include <sys/ppu_thread.h>
#else
#include <sys/thread.h>
#endif
#include <lv2/sysfs.h>
#include <ppu-lv2.h>
#include <ppu-types.h>
#include "hook_net.h"
#include "musicbrainz.h"
#include "amg_response.h"
#include "debug.h"

/* ------------------------------------------------------------------ */
/* PRX入口函数声明                                                       */
/*                                                                       */
/* VSH 插件由 Cobra 在内建内核线程上调用 module_start：该线程无 TLS、     */
/* 栈仅 4KB、返回地址是毒化的 0xBADADD00。因此入口只起一个 worker 线程   */
/* 做实际初始化，随后用 syscall 41 结束自己（不能正常 return）。          */
/* ------------------------------------------------------------------ */

s32 _ps3_cd_info_start(size_t args, void *argp);
s32 _ps3_cd_info_stop(size_t args, void *argp);

/* PS3DK/crt 期望的模块入口名；指向我们的实现 */
s32 module_start(size_t args, void *argp) __attribute__((alias("_ps3_cd_info_start")));
s32 module_stop(size_t args, void *argp) __attribute__((alias("_ps3_cd_info_stop")));

/* 用裸 syscall 41 结束 loader 线程（不读 TLS，安全） */
static void exit_loader_thread(int code) {
    lv2syscall1(41, (u64)code);
    __builtin_unreachable();
}

/* ------------------------------------------------------------------ */
/* 日志函数                                                              */
/* ------------------------------------------------------------------ */

/* 用裸 LV2 syscall 写日志，绕开 PS3DK 下行为异常的 sysFs 封装。
 * syscall: 8=open, 9=close, 10=read, 11=write。
 * open(path, flags, mode) -> fd; write(fd, buf, len) -> written。
 * flags: O_WRONLY=1, O_CREAT=0x40, O_APPEND=0x400 (PS3 LV2)。 */
#define PS3_SYS_OPEN  8
#define PS3_SYS_CLOSE 9
#define PS3_SYS_WRITE 11
#define PS3_O_WRONLY  0x001
#define PS3_O_CREAT   0x040
#define PS3_O_APPEND  0x400

/* lv2syscallN 宏在同一函数内多次调用会变量重定义，包成独立函数 */
static s64 raw_syscall3(u64 n, u64 a1, u64 a2, u64 a3) {
    return (s64)lv2syscall3(n, a1, a2, a3);
}
static s64 raw_syscall1(u64 n, u64 a1) {
    return (s64)lv2syscall1(n, a1);
}

static void plugin_log(const char *msg) {
    char line[256];
    size_t n = strlen(msg);
    if (n > sizeof(line) - 2) n = sizeof(line) - 2;
    memcpy(line, msg, n);
    line[n] = '\n';
    line[n + 1] = 0;

    /* 裸 open：r3=path, r4=flags, r5=mode */
    s32 fd = (s32)raw_syscall3(PS3_SYS_OPEN,
                               (u64)(uintptr_t)"/dev_hdd0/tmp/cd_plugin.log",
                               (u64)(PS3_O_WRONLY | PS3_O_CREAT | PS3_O_APPEND),
                               (u64)0666);
    if (fd < 0) return;
    /* 裸 write：r3=fd, r4=buf, r5=len */
    raw_syscall3(PS3_SYS_WRITE, (u64)fd, (u64)(uintptr_t)line, (u64)(n + 1));
    raw_syscall1(PS3_SYS_CLOSE, (u64)fd);
}

/* 裸线程安全的整数日志：手写 hex，不调用 snprintf/newlib */
static void plugin_log_hex(const char *tag, uint64_t value) {
    char buf[32];
    int i = 0;
    buf[i++] = '0'; buf[i++] = 'x';
    int started = 0;
    for (int shift = 60; shift >= 0; shift -= 4) {
        unsigned nibble = (unsigned)((value >> shift) & 0xF);
        if (nibble || started || shift == 0) {
            buf[i++] = (nibble < 10) ? (char)('0' + nibble) : (char)('a' + nibble - 10);
            started = 1;
        }
    }
    buf[i] = 0;
    /* tag + hex 拼接到静态缓冲（单线程启动路径，安全） */
    static char line[64];
    int j = 0;
    for (const char *p = tag; *p && j < 56; ++p) line[j++] = *p;
    for (int k = 0; k < i && j < 62; ++k) line[j++] = buf[k];
    line[j] = 0;
    plugin_log(line);
}

/* ------------------------------------------------------------------ */
/* PRX启动函数                                                           */
/* ------------------------------------------------------------------ */

/* 后台 worker：在带 TLS 的正常线程上做实际初始化。
 * VSH loader 线程无 TLS/4KB 栈，不能在里面跑 newlib/stdio。 */
#ifdef PS3DK_BUILD
static void plugin_worker(uint64_t arg) {
    (void)arg;
#else
static void plugin_worker(void *arg) {
    (void)arg;
#endif

    plugin_log("worker: entered");
    plugin_log("PS3 CD Info Plugin starting...");

    /* 初始化调试系统（默认INFO级别） */
    debug_init(DEBUG_LEVEL_INFO);
    debug_notify("CD Info Plugin: Starting...");

    /* 初始化缓存 */
    mb_cache_init();
    plugin_log("Cache initialized");
    debug_log(DEBUG_LEVEL_VERBOSE, "Cache initialized");

    /* 安装网络hook。
     * SAFE_MODE：PS3DK 首次真机验证时跳过内存打补丁（写错地址会崩 XMB），
     * 只验证加载+线程+日志链路。定义 PS3DK_SAFE_MODE 即启用。 */
#ifdef PS3DK_SAFE_MODE
    plugin_log("SAFE_MODE: skip network hook install");
    plugin_log("Plugin started successfully (SAFE_MODE)");
#else
    if (hook_net_init() < 0) {
        plugin_log("ERROR: Failed to install network hook");
        debug_notify("CD Info Plugin: Hook FAILED!");
        debug_log(DEBUG_LEVEL_ERROR, "Failed to install network hook");
        return;
    }
    plugin_log("Network hook installed");
    debug_notify("CD Info Plugin: Ready!");
    debug_log(DEBUG_LEVEL_INFO, "Network hook installed successfully");

    /* 启动状态快照：hook/DNS/缓存一次性打全，便于真机排错 */
    hook_net_log_status("startup");

    plugin_log("Plugin started successfully");
#endif

    /* worker 常驻：hook 需要它保持存活，进入休眠循环 */
    for (;;) {
        lv2syscall1(141, (u64)(1000000));  /* sys_timer_usleep 1s */
    }
}

s32 _ps3_cd_info_start(size_t args, void *argp) {
    (void)args;
    (void)argp;

    /* 入口探针：确认 module_start 是否真的被调用 */
    plugin_log("module_start: entered");

    /* VSH loader 线程只起 worker，然后裸 syscall 41 结束自己。
     * 模块保持 resident 由内核在 join 后完成。 */
#ifdef PS3DK_BUILD
    /* liblv2prx 的版本：无 TLS 安全，入口签名 void(uint64_t) */
    plugin_log("before sys_ppu_thread_create");
    sys_ppu_thread_t tid;
    int rc = sys_ppu_thread_create(&tid, plugin_worker, 0, 2000, 0x4000,
                                   SYS_PPU_THREAD_CREATE_JOINABLE, "cd_info_worker");
    plugin_log("after sys_ppu_thread_create");
    plugin_log_hex("sys_ppu_thread_create rc=", (uint64_t)(int64_t)rc);
#else
    sysThreadCreate(NULL, plugin_worker, 0, 1000, 0x4000, 0, "cd_info_worker");
#endif
    exit_loader_thread(SYS_PRX_RESIDENT);
    return SYS_PRX_RESIDENT; /* unreachable */
}

/* ------------------------------------------------------------------ */
/* PRX停止函数                                                           */
/* ------------------------------------------------------------------ */

s32 _ps3_cd_info_stop(size_t args, void *argp) {
    (void)args;
    (void)argp;

    /* VSH loader 线程无 TLS/小栈；只记录并用裸 syscall 41 结束自己。
     * 插件设计为常驻，完整清理随整机断电完成。 */
    plugin_log("PS3 CD Info Plugin stopping...");
    exit_loader_thread(SYS_PRX_STOP_OK);
    return SYS_PRX_STOP_OK; /* unreachable */
}
