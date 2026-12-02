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

#ifndef PS3_PROBE_ONLY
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

    /* 初始化调试系统（已改为 VSH 安全：无 flash 读取、无 VSH notify 跳转） */
    debug_init(DEBUG_LEVEL_INFO);
    debug_notify("CD Info Plugin: Starting...");

    /* 初始化缓存（内部 sysModuleLoad(NET) + netInitialize）——加探针定位阻塞点 */
    debug_trace("worker: before mb_cache_init");
    mb_cache_init();
    debug_trace("worker: after mb_cache_init");
    plugin_log("Cache initialized");

    /* 安装网络 hook（探针版：只解析地址、不写内存，确认安全后再启用打补丁） */
    if (hook_net_init() < 0) {
        plugin_log("hook_net_init returned <0 (probe mode)");
        /* 探针阶段不 return，继续走到 started，便于观察完整链路 */
    } else {
        plugin_log("Network hook installed");
    }
    debug_log(DEBUG_LEVEL_INFO, "Network hook stage done");

    plugin_log("Plugin started successfully");

    /* worker 常驻：hook 需要它保持存活，1 秒休眠循环 */
    for (;;) {
        sys_timer_usleep(1000000);
    }
}
#endif /* !PS3_PROBE_ONLY */

/* ------------------------------------------------------------------ */
/* 最小存在性探针（ENABLE_PROBE_ONLY）                                   */
/* ------------------------------------------------------------------ */

/*
 * 只证明"插件被 Cobra 加载、module_start 能执行"，然后立刻返回 resident。
 * 不起 worker、不调 mb_cache_init、不装任何 hook——用来隔离"插件存在本身"
 * 是否会导致 XMB 卡在开机动画。
 *
 * 刻意不用栈缓冲、不用 stdio：Cobra 的 loader 线程是 4KB 栈且无 TLS。
 */
#ifdef PS3_PROBE_ONLY
static void probe_log_once(void) {
    static const char msg[] =
        "PROBE: ps3_cd_info module_start entered (log-only build)\n";
    s32 fd;
    u64 written = 0;

    if (sysLv2FsOpen("/dev_hdd0/tmp/cd_probe.log",
                     SYS_O_WRONLY | SYS_O_CREAT | SYS_O_APPEND,
                     &fd, 0666, NULL, 0) == 0) {
        sysLv2FsWrite(fd, msg, sizeof(msg) - 1, &written);
        sysLv2FsFsync(fd);
        sysLv2FsClose(fd);
    }
}
#endif

/* ------------------------------------------------------------------ */
/* module_start / module_stop                                           */
/* ------------------------------------------------------------------ */

s32 _ps3_cd_info_start(size_t args, void *argp) {
    (void)args;
    (void)argp;

#ifdef PS3_PROBE_ONLY
    probe_log_once();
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
