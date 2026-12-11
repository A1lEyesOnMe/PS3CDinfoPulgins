/*
 * PS3 CD Info Plugin - VSH 插件入口（官方 SDK 4.75）
 *
 * VSH 插件由 Cobra 在内核创建的裸线程上调用 module_start：
 *   - 无 TLS 区、4KB 栈、返回地址是毒化的 0xBADADD00
 *   - 不能正常 return，必须用 syscall 41 结束 loader 线程
 * 因此入口只做两件事：起一个带 TLS 的 worker 线程，然后裸 syscall 41 退出。
 * 所有实际初始化（日志、缓存、AMG 服务线程）都在 worker 线程上完成。
 */
#ifndef HOST_TEST
#include "official_compat.h"
#endif
#include <stdio.h>
#include <string.h>
#include <stdint.h>

/* 严格 C99 下 syscall 宏需要 GNU asm 拼写 */
#if defined(__STRICT_ANSI__)
#define asm __asm__
#endif

     /* SYS_O_* */
      /* sysLv2Fs* */
       /* lv2syscallN */
#include <sys/prx.h>
#include <sys/timer.h>       /* sys_timer_usleep */
#include <sys/ppu_thread.h>  /* sys_ppu_thread_create, SYS_PPU_THREAD_CREATE_JOINABLE */
#include <sys/process.h>     /* sysProcessGetPid（ENABLE_COBRA_THREAD 时用） */
#include "amg_server.h"
#include "musicbrainz.h"
#include "amg_response.h"
#include "debug.h"

extern void raw_trace(const char *msg);

/*
 * 探针级别（仅用于开机卡死二分，默认 0 = 完整插件）：
 *   0 = 完整插件
 *   1 = module_start 只写日志后退出
 *   2 = 只起 worker 线程（不调 mb_cache_init、不起应答服务）
 *   3 = worker + debug_init + mb_cache_init（不起应答服务）
 *   4 = 同 3，再起应答服务并跑 hook 只读自检（makefile 对 4 级自动加 SAFE_MODE）
 *   5 = 只验写原语：自检跑完即放弃打补丁（等同安全模式），用于隔离"写内存"这一步。
 * 只有 4 级会由 makefile 连带加上 PS3DK_SAFE_MODE（makefile 第 52-68 行）。
 */
#ifndef PS3_PROBE_LEVEL
#define PS3_PROBE_LEVEL 0
#endif

/* 默认关闭：只有 makefile 传 ENABLE_COBRA_THREAD=1 才把此宏定义成 1。
 * 用 #ifndef 包裹，-D 传参自然优先。 */
#ifndef PS3_USE_COBRA_THREAD
#define PS3_USE_COBRA_THREAD 0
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

    if (sysLv2FsOpen("/dev_hdd0/tmp/cd_plugin_debug.log",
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

/*
 * 持久总开关：/dev_hdd0/cdinfo_enable.txt 不存在时 worker 直接退出，
 * 插件整体惰性（PRX 仍被加载、起线程、写一行日志，其余什么都不做）。
 * 真机教训：tmp 下的护栏重启即丢，一个杀开机的构建 = 每次重启都要
 * 实体恢复模式救机；总开关放持久路径，救回后 FTP 删文件即可安全重启。
 */
#define CDINFO_ENABLE_FLAG "/dev_hdd0/cdinfo_enable.txt"

static int cdinfo_enabled(void) {
    s32 fd;

    if (sysLv2FsOpen(CDINFO_ENABLE_FLAG, SYS_O_RDONLY, &fd, 0, NULL, 0) != 0)
        return 0;
    sysLv2FsClose(fd);
    return 1;
}

static void plugin_worker(uint64_t arg) {
    (void)arg;

    plugin_log("PS3 CD Info Plugin starting...");
    if (!cdinfo_enabled()) {
        plugin_log("plugin inert: no " CDINFO_ENABLE_FLAG);
        return;     /* 线程退出；模块仍 resident，无任何副作用 */
    }
#if PS3_PROBE_LEVEL >= 3
    probe_log("PROBE L3: worker entered\n");
#endif

    /* 初始化调试系统（已改为 VSH 安全：无 flash 读取、无 VSH notify 跳转） */
    plugin_log("worker entered");
    debug_init(DEBUG_LEVEL_INFO);
#if PS3_PROBE_LEVEL >= 3
    probe_log("PROBE L3: debug_init done\n");
#endif

    /* 初始化缓存（网络栈由 VSH 提供，这里只置内部标志）——加探针定位阻塞点 */
    /*
     * r12 二分：/dev_hdd0/tmp/cdinfo_nocache 存在则跳过缓存初始化。
     * r11 实机确认「部署重启后 XMB 立刻彩带，但 HTTP 与心跳全活」，
     * 说明冻结与 serve 线程无关，嫌疑落在 worker 起来后到监听之间的动作，
     * 其中只有 mb_cache_init 一项。用这个开关把它单独摘出来。
     */
    if (amg_flag_exists("/dev_hdd0/tmp/cdinfo_nocache")) {
        debug_trace("worker: nocache -> skipped mb_cache_init");
    } else {
        debug_trace("worker: before mb_cache_init");
        mb_cache_init();
        debug_trace("worker: after mb_cache_init");
        plugin_log("Cache initialized");
    }
#if PS3_PROBE_LEVEL >= 3
    probe_log("PROBE L3: mb_cache_init done\n");
#endif

    /* 初始化全部完成；本线程随后常驻执行 serve 循环（见下） */
    plugin_log("Plugin started successfully");
#if PS3_PROBE_LEVEL >= 3
    probe_log("PROBE L3: entering resident loop\n");
#endif

    /*
     * 单线程合并（2026-12-06）：本轮实证 loader 上下文只有**第一次**
     * sys_ppu_thread_create 能返回（serve 建成功且在跑，watch 的第二次
     * create 卡死，worker 从未被创建、两份日志 404）。栈尺寸假设被否。
     * 最终形态：worker 初始化完成后直接常驻执行 serve 循环（accept/
     * recv/裸发/TOC），不再创建任何线程——彻底绕开多 create 死路。
     * TOC 观察线程（amg_watch_thread）停用：周期轮询的 storage_open
     * 无超时，单线程里会卡死 accept；TOC 改为 sdkrequest 到达时读一次。
     */
    debug_log(DEBUG_LEVEL_INFO, "worker: entering serve loop (single-thread)");
    amg_serve_thread(0);

    /* serve 正常不返回；万一退出（无监听等），1 秒休眠循环维持模块常驻 */
    for (;;) {
        if (amg_stop) {
            debug_log(DEBUG_LEVEL_INFO, "worker: stop requested, exiting");
            sys_ppu_thread_exit(0);
        }
        sys_timer_usleep(1000 * 1000);
    }
}

/* ------------------------------------------------------------------ */
/* 可选：用 Cobra syscall8 opcode 0x6E03 让内核代建 worker 线程           */
/* ------------------------------------------------------------------ */

/*
 * 背景（真机证据链见 module_start 下方注释）：本机 loader 裸线程上下文里
 * sys_ppu_thread_create 只有第一次可靠；若某台机器连首次 create 都卡死，
 * 需要一条不依赖用户态 create 的备选路径。
 *
 * Cobra 8.2+ 提供 syscall8 opcode 0x6E03 = PROC_CREATE_THREAD，由内核
 * payload 在指定 pid 进程里调用 sys_ppu_thread_create 建线程。参数形状
 * 取自 webMAN-MOD include/ps3mapi/ps3mapi_payload.h:3-7（真机实测）：
 *
 *   system_call_8(8, 0x6E03, pid, &tid, entry(OPD), arg, prio, stack, name)
 *
 * - entry 是 ELFv1 的 OPD 地址：C 函数名 decay 后正是函数指针/OPD，
 *   故直接传 plugin_worker（webMAN 传手工 OPD 数组是因其入口是裸代码）。
 * - pid 必须先落到局部变量：sysProcessGetPid() 本身展开成 lv2syscall，
 *   嵌进外层 lv2syscall8 参数会让内层 sc 覆盖外层已摆好的 r3（同
 *   mem_write.c 的注释陷阱）。
 * - 仅 Cobra 8.2+ 支持；老 Cobra / HEN 上 opcode 不存在会返回非 0，
 *   调用方据此回退到 sys_ppu_thread_create。
 *
 * 默认关闭：需 make ENABLE_COBRA_THREAD=1 才编译进产物。真机零验证。
 */
#if PS3_USE_COBRA_THREAD
#define SYSCALL8_OPCODE_PROC_CREATE_THREAD 0x6E03

/* 单独一个函数承载 lv2syscall8：return_to_user_prog 是 return 语句 */
static int cobra_create_thread_raw(u64 pid, u64 tid_ptr, u64 entry,
                                   u64 arg, u64 prio, u64 stack, u64 name_ptr)
{
    lv2syscall8(8, SYSCALL8_OPCODE_PROC_CREATE_THREAD,
                pid, tid_ptr, entry, arg, prio, stack, name_ptr);
    return_to_user_prog(int);
}
#endif /* PS3_USE_COBRA_THREAD */

/* worker 线程栈。
 *
 * r27 更正：这里原先传的是 0x4000（16 KB），而下面 r11 的注释写的是
 * "0x4000→0x10000" —— 注释描述的扩容从未落到代码里，README 也照抄成
 * "64 KB 栈"，两处都是错的。r27 按当时的设计意图改为 0x10000。
 *
 * 依据：PPU 反汇编实测 PolarSSL 握手调用链单帧合计约 4–7 KB
 * （mpi_exp_mod 1872、aes_setkey_enc 2288、rsa_rsassa_pkcs1_v15_verify 1232…），
 * 叠上 worker→serve→mb_http_get 自身帧后离 16 KB 余量不多；r11 也正是
 * 因为 cellHttp 栈帧超过 16 KB 才决定扩容。TLS 握手是全程最深的一条调用链，
 * 给它 64 KB 更稳妥。 */
#define CDINFO_WORKER_STACK 0x10000

/* 创建 worker 线程：默认走已实证的 sys_ppu_thread_create；
 * ENABLE_COBRA_THREAD=1 时先试 Cobra 内核代建，失败自动回退。 */
static int spawn_worker(sys_ppu_thread_t *tid)
{
    int rc;
#if PS3_USE_COBRA_THREAD
    u64 pid = (u64)(u32)sysProcessGetPid();

    rc = cobra_create_thread_raw(pid, (u64)(uintptr_t)tid,
                                 (u64)(uintptr_t)plugin_worker,
                                 0, 0x400, CDINFO_WORKER_STACK,
                                 (u64)(uintptr_t)"cd_info_worker");
    if (rc == 0) {
        plugin_log("worker thread created via Cobra opcode 0x6E03");
        return 0;
    }
    plugin_log("Cobra 0x6E03 failed; fallback to sys_ppu_thread_create");
#endif
    rc = sys_ppu_thread_create(tid, plugin_worker, 0, 0x400, CDINFO_WORKER_STACK,
                               0, "cd_info_worker");
    return rc;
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
    for (;;) { }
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
    for (;;) { }
    return SYS_PRX_RESIDENT;
#else
    /*
     * 真机证据链（2026-12-06，三轮迭代收敛）：
     * 1. worker（create 出来的线程）再调 create 永不返回——JOINABLE 与
     *    flags=0 两轮皆卡；
     * 2. loader 上下文挪到 module_start 建 3 线程（栈全 0x4000、prio 2000、
     *    flags=0）：serve（第 1 个 create）正常在跑——8790 回干净 200；
     *    但两份日志 404 = worker（第 3 个 create）从未执行，即第 2 个
     *    create（watch）就没返回。**loader 也只有第一次 create 能返回**，
     *    栈尺寸假设被否。
     * 结论：本 CFW/固件组合下 sys_ppu_thread_create 每线程只可靠一次。
     * 最终形态 = 单线程合并：loader 只建 worker（历史唯一被证明能返回且
     * 能跑的创建，M2–M4 全链日志实证），worker 初始化后直接常驻跑 serve
     * 循环，不再创建任何线程。prio 2000 / 栈 0x4000 / flags=0 不变。
     */
    sys_ppu_thread_t tid;
    /* r11：栈 0x4000→0x10000。r9/r10 两轮 worker 都死在第一个 cellHttp
     * 调用上（r9 开机、r10 查询期，共同点=16KB 栈调 sys_http），webMAN
     * 生态碰网络的线程都是 0x10000 级——cellHttp 内部栈帧远超 16KB 是
     * 当前头号嫌疑。create 本身不受栈尺寸影响（第一次 create 已实证）。 */
    int rc = spawn_worker(&tid);
    (void)rc;

    /* 裸 syscall 41 结束 loader 线程（不读 TLS），模块保持 resident */
    lv2syscall1(41, (u64)SYS_PRX_RESIDENT);
    for (;;) { }
    return SYS_PRX_RESIDENT;
#endif
}

s32 _ps3_cd_info_stop(size_t args, void *argp) {
    (void)args;
    (void)argp;

    /*
     * 常驻插件：stop 时裸 syscall 41 退出 loader 线程。
     * 只做数据补丁、不装 hook，所以没有需要回滚的 vsh 状态——重启即恢复。
     * （若将来恢复 hook，这里必须补 debug_set_level(NONE) + 摘 hook；
     *  那条路径跑在无 TLS 的 4KB loader 栈上，实测峰值已占 3KB/4KB。）
     */
    /* r9 实机：卸载瞬间 serve 线程仍在循环里，直接走 syscall 41 会把 VSH 拖挂。
     * 先请求停止、给线程 300 ms 收拾，再关监听口，然后才交还控制权。 */
    debug_log(DEBUG_LEVEL_INFO, "stop: enter");
    amg_stop = 1;
    sys_timer_usleep(300 * 1000);
    amg_close_listener();
    sys_timer_usleep(100 * 1000);
    debug_log(DEBUG_LEVEL_INFO, "stop: leaving");
    lv2syscall1(41, (u64)SYS_PRX_STOP_OK);
    for (;;) { }
    return SYS_PRX_STOP_OK;
}

/* ---- 官方模块导出段（prx-fixup 要求）---- */
SYS_MODULE_INFO( ps3_cd_info, 0, 1, 1 );
SYS_MODULE_START( module_start );
/* r16：对齐上游 simple-cd-info —— 它明确不注册 _stop（常驻插件，掉电即清）。
   我们之前注册的 module_stop 在 r10/r11 从未被调用，挂着反而多一条未知路径。 */
