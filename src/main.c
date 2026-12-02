/*
 * PS3 CD Info Plugin - VSH 插件入口（PS3DK 原生）
 *
 * VSH 插件由 Cobra 在内核创建的裸线程上调用 module_start：
 *   - 无 TLS 区、4KB 栈、返回地址是毒化的 0xBADADD00
 *   - 不能正常 return，必须用 syscall 41 结束 loader 线程
 * 因此入口只做两件事：起一个带 TLS 的 worker 线程，然后裸 syscall 41 退出。
 * 所有实际初始化（日志、缓存、AMG 服务线程）都在 worker 线程上完成。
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
#include "amg_server.h"
#include "musicbrainz.h"
#include "amg_response.h"
#include "debug.h"

/*
 * 探针级别（仅用于开机卡死二分，默认 0 = 完整插件）：
 *   0 = 完整插件
 *   1 = module_start 只写日志后退出
 *   2 = 只起 worker 线程（不调 mb_cache_init、不装 hook）
 *   3 = worker + debug_init + mb_cache_init（不装 hook）
 *   4 = 同 3，再跑 hook 只读自检（配合 ENABLE_PROBE_LEVEL=4 自动加 SAFE_MODE）
 */
#ifndef PS3_PROBE_LEVEL
#define PS3_PROBE_LEVEL 0
#endif

#if PS3_PROBE_LEVEL >= 1
static void probe_log(const char *msg);
#endif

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

#if PS3_PROBE_LEVEL == 0 || PS3_PROBE_LEVEL >= 3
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
#if PS3_PROBE_LEVEL >= 3
    probe_log("PROBE L3: worker entered\n");
#endif

    /* 初始化调试系统（已改为 VSH 安全：无 flash 读取、无 VSH notify 跳转） */
    debug_init(DEBUG_LEVEL_INFO);
    debug_notify("CD Info Plugin: Starting...");
#if PS3_PROBE_LEVEL >= 3
    probe_log("PROBE L3: debug_init done\n");
#endif

    /* 初始化缓存（内部 sysModuleLoad(NET) + netInitialize）——加探针定位阻塞点 */
    debug_trace("worker: before mb_cache_init");
    mb_cache_init();
    debug_trace("worker: after mb_cache_init");
    plugin_log("Cache initialized");
#if PS3_PROBE_LEVEL >= 3
    probe_log("PROBE L3: mb_cache_init done\n");
#endif

#if PS3_PROBE_LEVEL == 0 || PS3_PROBE_LEVEL >= 4
    /*
     * 不再安装任何 vsh 代码 hook：改为给固件 x3_amgsdk 打两处数据补丁，
     * 并在 127.0.0.1:8790 起监听应答 AMG 查询（补丁重试与 accept 都在
     * 该线程内完成，本函数不阻塞）。
     */
    if (amg_server_start() < 0) {
        plugin_log("amg_server_start failed");
    } else {
        plugin_log("AMG server thread started");
    }
#else
    plugin_log("PROBE L3: amg_server_start skipped");
    probe_log("PROBE L3: amg_server_start skipped\n");
#endif
#if PS3_PROBE_LEVEL >= 3
    probe_log("PROBE: amg_server_start returned\n");
#endif
    debug_log(DEBUG_LEVEL_INFO, "AMG server stage done");

    plugin_log("Plugin started successfully");
#if PS3_PROBE_LEVEL >= 3
    probe_log("PROBE L3: entering resident loop\n");
#endif

    /* worker 常驻：AMG 监听线程独立运行，这里只维持模块不被回收，1 秒休眠循环 */
    for (;;) {
        sys_timer_usleep(1000000);
    }
}
#endif /* PS3_PROBE_LEVEL == 0 || >= 3 */

/* ------------------------------------------------------------------ */
/* 最小存在性探针（PS3_PROBE_LEVEL 1/2）                                */
/* ------------------------------------------------------------------ */

/*
 * 1 = 只在 module_start 写一行日志后退出（验证 PRX 加载本身）。
 * 2 = 额外起一个 worker 线程，只写日志 + 常驻循环；不调 mb_cache_init、
 *     不装 hook（验证 worker 线程本身）。
 *
 * 刻意不用栈缓冲、不用 stdio：Cobra 的 loader 线程是 4KB 栈且无 TLS。
 */
#if PS3_PROBE_LEVEL >= 1
static void probe_log(const char *msg) {
    s32 fd;
    u64 written = 0;

    if (sysLv2FsOpen("/dev_hdd0/tmp/cd_probe.log",
                     SYS_O_WRONLY | SYS_O_CREAT | SYS_O_APPEND,
                     &fd, 0666, NULL, 0) == 0) {
        sysLv2FsWrite(fd, msg, strlen(msg), &written);
        sysLv2FsFsync(fd);
        sysLv2FsClose(fd);
    }
}
#endif

#if PS3_PROBE_LEVEL == 2
static void probe_worker(uint64_t arg) {
    (void)arg;
    probe_log("PROBE L2: worker entered (no net, no hook)\n");
    for (;;) {
        sys_timer_usleep(1000000);
    }
}
#endif

/* ------------------------------------------------------------------ */
/* module_start / module_stop                                           */
/* ------------------------------------------------------------------ */

s32 _ps3_cd_info_start(size_t args, void *argp) {
    (void)args;
    (void)argp;

#if PS3_PROBE_LEVEL == 1
    probe_log("PROBE L1: module_start entered (log-only build)\n");
    lv2syscall1(41, (u64)SYS_PRX_RESIDENT);
    __builtin_unreachable();
    return SYS_PRX_RESIDENT;
#elif PS3_PROBE_LEVEL == 2
    {
        sys_ppu_thread_t tid;
        int rc = sys_ppu_thread_create(&tid, probe_worker, 0, 2000, 0x4000,
                                       SYS_PPU_THREAD_CREATE_JOINABLE,
                                       "cd_probe_worker");
        (void)rc;
    }
    probe_log("PROBE L2: module_start created worker\n");
    lv2syscall1(41, (u64)SYS_PRX_RESIDENT);
    __builtin_unreachable();
    return SYS_PRX_RESIDENT;
#else
    sys_ppu_thread_t tid;
    int rc = sys_ppu_thread_create(&tid, plugin_worker, 0, 2000, 0x4000,
                                   SYS_PPU_THREAD_CREATE_JOINABLE, "cd_info_worker");
    (void)rc;

    /* 裸 syscall 41 结束 loader 线程（不读 TLS），模块保持 resident */
    lv2syscall1(41, (u64)SYS_PRX_RESIDENT);
    __builtin_unreachable();
    return SYS_PRX_RESIDENT;
#endif
}

s32 _ps3_cd_info_stop(size_t args, void *argp) {
    (void)args;
    (void)argp;

    /* 常驻插件：stop 时同样裸 syscall 41 退出 loader 线程 */
    lv2syscall1(41, (u64)SYS_PRX_STOP_OK);
    __builtin_unreachable();
    return SYS_PRX_STOP_OK;
}
