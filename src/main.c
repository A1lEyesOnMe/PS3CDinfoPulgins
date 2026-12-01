/*
 * PS3 CD Info Plugin - VSH 插件入口（PS3DK 原生）
 *
 * VSH 插件由 Cobra 在内核创建的裸线程上调用 module_start：
 *   - 无 TLS 区、4KB 栈、返回地址是毒化的 0xBADADD00
 *   - 不能正常 return，必须用 syscall 41 结束 loader 线程
 * 因此入口只做两件事：起一个带 TLS 的 worker 线程，然后裸 syscall 41 退出。
 * 所有实际初始化（日志、缓存、网络 hook）都在 worker 线程上完成。
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>

/* 严格 C99 下 syscall 宏需要 GNU asm 拼写 */
#if defined(__STRICT_ANSI__)
#define asm __asm__
#endif

#include "ps3dk_compat.h"   /* PS3DK 原生 API 映射 */
#include <sys/prx.h>
#include <sys/timer.h>       /* sys_timer_usleep */
#include <sys/ppu_thread.h>  /* sys_ppu_thread_create, SYS_PPU_THREAD_CREATE_JOINABLE */
#include "hook_net.h"
#include "musicbrainz.h"
#include "amg_response.h"
#include "debug.h"

/* ------------------------------------------------------------------ */
/* 模块入口声明                                                         */
/* ------------------------------------------------------------------ */

s32 _ps3_cd_info_start(size_t args, void *argp);
s32 _ps3_cd_info_stop(size_t args, void *argp);

/* liblv2prx 的 crt 提供弱 module_start/module_stop，用 alias 覆盖为我们的实现 */
s32 module_start(size_t args, void *argp) __attribute__((alias("_ps3_cd_info_start")));
s32 module_stop(size_t args, void *argp) __attribute__((alias("_ps3_cd_info_stop")));

/* ------------------------------------------------------------------ */
/* 启动日志（用 PS3DK 原生 sysLv2FsWrite，worker 线程有 TLS 可用）       */
/* ------------------------------------------------------------------ */

static void plugin_log(const char *msg) {
    s32 fd;
    u64 written = 0;
    char line[512];
    size_t n = strlen(msg);
    if (n > sizeof(line) - 2) n = sizeof(line) - 2;
    memcpy(line, msg, n);
    line[n] = '\n';

    if (sysLv2FsOpen("/dev_hdd0/tmp/cd_plugin.log",
                     SYS_O_WRONLY | SYS_O_CREAT | SYS_O_APPEND,
                     &fd, 0666, NULL, 0) == 0) {
        sysLv2FsWrite(fd, line, n + 1, &written);
        sysLv2FsFsync(fd);
        sysLv2FsClose(fd);
    }
}

/* ------------------------------------------------------------------ */
/* worker 线程：带 TLS，执行实际初始化                                   */
/* ------------------------------------------------------------------ */

static void plugin_worker(uint64_t arg) {
    (void)arg;

    plugin_log("PS3 CD Info Plugin starting...");

#ifdef PS3DK_SAFE_MODE
    /* SAFE_MODE：debug_init 读 /dev_flash + VSH notify 跳转，在 VSH 裸线程环境
     * 有阻塞/崩溃风险，先跳过，只验证 worker 常驻与后续链路。 */
    plugin_log("SAFE_MODE: debug_init skipped");
#else
    /* 初始化调试系统（默认 INFO 级别） */
    debug_init(DEBUG_LEVEL_INFO);
    debug_notify("CD Info Plugin: Starting...");
#endif

#ifndef PS3DK_SAFE_MODE
    /* 初始化缓存（内部会 sysModuleLoad(NET) + netInitialize，VSH 环境有阻塞风险） */
    mb_cache_init();
    plugin_log("Cache initialized");
    debug_log(DEBUG_LEVEL_VERBOSE, "Cache initialized");
#else
    plugin_log("SAFE_MODE: mb_cache_init skipped");
#endif

#ifdef PS3DK_SAFE_MODE
    /* 首轮真机验证：跳过内存打补丁（写错地址会崩 XMB），只验证加载+线程+日志 */
    plugin_log("SAFE_MODE: network hook skipped");
#else
    /* 安装网络 hook */
    if (hook_net_init() < 0) {
        plugin_log("ERROR: Failed to install network hook");
        debug_notify("CD Info Plugin: Hook FAILED!");
        debug_log(DEBUG_LEVEL_ERROR, "Failed to install network hook");
        return;
    }
    plugin_log("Network hook installed");
    debug_notify("CD Info Plugin: Ready!");
    debug_log(DEBUG_LEVEL_INFO, "Network hook installed successfully");

    /* 启动状态快照 */
    hook_net_log_status("startup");
#endif

    plugin_log("Plugin started successfully");

    /* worker 常驻：hook 需要它保持存活，1 秒休眠循环 */
    for (;;) {
        sys_timer_usleep(1000000);
    }
}

/* ------------------------------------------------------------------ */
/* module_start / module_stop                                           */
/* ------------------------------------------------------------------ */

s32 _ps3_cd_info_start(size_t args, void *argp) {
    (void)args;
    (void)argp;

    sys_ppu_thread_t tid;
    int rc = sys_ppu_thread_create(&tid, plugin_worker, 0, 2000, 0x4000,
                                   SYS_PPU_THREAD_CREATE_JOINABLE, "cd_info_worker");
    (void)rc;

    /* 裸 syscall 41 结束 loader 线程（不读 TLS），模块保持 resident */
    lv2syscall1(41, (u64)SYS_PRX_RESIDENT);
    __builtin_unreachable();
    return SYS_PRX_RESIDENT;
}

s32 _ps3_cd_info_stop(size_t args, void *argp) {
    (void)args;
    (void)argp;

    /* 常驻插件：stop 时同样裸 syscall 41 退出 loader 线程 */
    lv2syscall1(41, (u64)SYS_PRX_STOP_OK);
    __builtin_unreachable();
    return SYS_PRX_STOP_OK;
}
