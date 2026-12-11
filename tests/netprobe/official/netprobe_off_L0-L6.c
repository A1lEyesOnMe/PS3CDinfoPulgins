/*
 * netprobe - 最小出站网络探针（独立 SPRX，逐级验证 VSH 裸线程能否出站）
 *
 * 背景：r1–r19 真机每轮都死在"下一个未验证的原语"上，出站 client socket
 * 至今全网无成功先例。本探针把出站链路拆成 6 级，每级之间写日志锚点 +
 * sleep，真机挂在哪一级，看 /dev_hdd0/tmp/netprobe.log 最后一行即可定位。
 *
 * 用法：改 LEVEL 宏重新编译，或用 makefile 的 make LEVEL=N。
 *   L0 只加载 + 日志 + 裸 syscall41 退出
 *   L1 + 起 worker 线程（sys_ppu_thread_create）
 *   L2 + sys_net_if_ctl 读内核网络内存（webMAN 门控）
 *   L3 + socket() 建 TCP socket
 *   L4 + connect() 到 TARGET_IP:TARGET_PORT（make IP=... PORT=... 可配）
 *   L5 + 发送最小 HTTP GET（明文，不碰 TLS）+ select 超时 recv——验证收发
 *
 * 目标默认 192.168.1.1:80（网关）。推荐在 Mac 上开 `python3 -m http.server
 * 8080 --bind 0.0.0.0` 或 `nc -l 8080`，然后 make LEVEL=5 IP=<Mac IP> PORT=8080。
 *
 * 刻意不用 stdio/snprintf/sscanf：Cobra loader 线程 4KB 栈无 TLS，
 * newlib stdio 锁真机实证必死锁。所有日志用 sysLv2FsWrite 直接写。
 */
#include <stdint.h>
#include <string.h>

#if defined(__STRICT_ANSI__)
#define asm __asm__
#endif

/* ============================================================ */
/*  官方 SDK 4.75 兼容层（PS3DK 取名 → 官方取名）              */
/*  不改动原文件，只替换头文件与几个符号。                    */
/* ============================================================ */
typedef int32_t  s32;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int64_t  s64;

#include <sys/ppu_thread.h>
#include <sys/timer.h>
#include <sys/prx.h>
#include <sys/select.h>
#include <sys/fs_external.h>
#include <cell/fs/cell_fs_file_api.h>

/* 网络头 */
#include <netex/net.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <errno.h>
#include <cell/http.h>

/* 日志原语：PS3DK 6 参 open → 官方 5 参 open */
#define sysLv2FsOpen(p, f, fd, mode, arg, size) \
        cellFsOpen((p), (f), (fd), (arg), (size))
#define sysLv2FsWrite   cellFsWrite
#define sysLv2FsFsync   cellFsFsync
#define sysLv2FsClose   cellFsClose
#define SYS_O_WRONLY    CELL_FS_O_WRONLY
#define SYS_O_CREAT     CELL_FS_O_CREAT
#define SYS_O_APPEND    CELL_FS_O_APPEND

/* 官方 libnet 里这个原语叫 socketselect（同样还有 socketclose）*/
#define select socketselect

/* LEVEL 0 下原文件把 np_log_u32 的定义护在 >=1 里，而 module_stop 又要用它 */
#if NETPROBE_LEVEL < 1
static void np_log_u32(const char *prefix, unsigned int v, const char *suffix);
#endif

/* lv2 裸系统调用（GCC 4.1 没有 __atomic_* 也没有 PS3DK 的 lv2syscall 宏）*/
static u64 p1;
static inline u64 np_syscall(u64 n, u64 a, u64 b, u64 c) {
    register u64 r11 __asm__("r11") = n;
    register u64 r3  __asm__("r3")  = a;
    register u64 r4  __asm__("r4")  = b;
    register u64 r5  __asm__("r5")  = c;
    __asm__ __volatile__("sc" : "+r"(r3)
                         : "r"(r11), "r"(r4), "r"(r5)
                         : "r6","r7","r8","r9","r10","r12","memory");
    return r3;
}
#define lv2syscall1(n, a)       (p1 = np_syscall((u64)(n), (u64)(a), 0, 0))
#define lv2syscall3(n, a, b, c) (p1 = np_syscall((u64)(n), (u64)(a), (u64)(b), (u64)(c)))

#ifndef NETPROBE_LEVEL
#define NETPROBE_LEVEL 0
#endif

/* 2026-12-09：PS3 的 socket 错误码在 sys_net_errno，newlib 的 errno 不会被设置。
 * 此前所有 "FAILED errno=" 日志实际打的是 0 或陈旧值，不可信。 */
#define LOG_PATH "/dev_hdd0/tmp/netprobe.log"

/*
 * 目标：编译期可配置，默认连局域网网关/PC（局域网最稳、可控回包）。
 *   用法 make LEVEL=5 IP=192.168.1.100 PORT=8080
 * 注意：连 MusicBrainz 的 IP:80 会得到空响应（实测 curl 52 Empty reply），
 * 因为该 IP 的 80 端口不对裸 IP 的 HTTP GET 正常应答——所以探针默认不
 * 用它。L4/L5 只验证 socket/connect/send/recv 原语是否挂整机，不要求
 * 目标返回真实 HTTP 数据，只要对端"会回包"即可（netcat 监听最理想）。
 */
#ifndef TARGET_IP
#define TARGET_IP   "192.168.1.1"   /* 改成你的 PC 或网关 IP */
#endif
#ifndef TARGET_PORT
#define TARGET_PORT 80
#endif
#ifndef TARGET_URL
#define TARGET_URL  "http://192.168.1.7:8080/"
#endif

/* ------------------------------------------------------------------ */
/* 两条加载路径的判别（对齐 PS3DK samples/sprx/vsh-plugin）              */
/*                                                                     */
/*   loader 路径：liblv2 的 sys_prx_start_module 在普通线程上调          */
/*                module_start，线程有 TLS 区、有返回地址；入口直接      */
/*                return 即可，start/stop 的收尾由 liblv2 负责。         */
/*   bare   路径：Cobra 的插件加载器让内核建线程，**没有 TLS 区**、       */
/*                返回地址是毒值，栈只有 4 KiB。入口必须自己用系统       */
/*                调用 41 结束线程；且 module_stop 必须自己发 final      */
/*                stop report（系统调用 482），否则模块永远到不了        */
/*                stopped 状态，卸载会一直等。                          */
/*                                                                     */
/* 我们此前在 module_stop 里只做了 syscall 41，没有发 stop report ——     */
/* 这就是 PS3MAPI unload_slot 从来卸不掉的直接原因。                     */
/* ------------------------------------------------------------------ */
#define NP_POISON_RETURN   0xBADADD00u   /* 插件加载器线程的毒返回地址 */
#define NP_TLS_POINTER_MIN 0x7000ull     /* r13 = TLS 块起点 + 0x7000 */
#define NP_CALLER_BARE     0u
#define NP_CALLER_LOADER   1u

static volatile u32      g_stop;      /* module_stop 置位，worker 轮询 */
static volatile u32      g_caller;    /* NP_CALLER_* of module_start */
static sys_ppu_thread_t  g_worker;
static volatile u32      g_worker_alive;

/* 入口线程有没有可用的 caller？需要能返回的地址 + TLS 区。
 * 插件加载器建的内核线程两样都没有。只读寄存器和返回值，不碰内存。 */
static u32 np_entry_caller(u64 return_address) {
    u64 tp;
    __asm__ __volatile__("mr %0, 13" : "=r"(tp));
    if (return_address == 0 || (return_address & 3) != 0 ||
        (u32)return_address == NP_POISON_RETURN)
        return NP_CALLER_BARE;
    if (tp < NP_TLS_POINTER_MIN || tp > 0xffffffffull)
        return NP_CALLER_BARE;
    return NP_CALLER_LOADER;
}

/* 系统调用 41：结束本线程，且不经过任何读 TLS 的代码路径。 */
static void __attribute__((noreturn)) np_bare_thread_exit(u64 code) {
    lv2syscall1(41, code);
    for (;;) { }
}

/* ------------------------------------------------------------------ */
/* 日志：纯 sysLv2Fs 写，无 stdio                                       */
/* ------------------------------------------------------------------ */
static void np_log(const char *msg) {
    s32 fd;
    u64 written = 0;
    if (sysLv2FsOpen(LOG_PATH, SYS_O_WRONLY | SYS_O_CREAT | SYS_O_APPEND,
                     &fd, 0666, NULL, 0) == 0) {
        sysLv2FsWrite(fd, msg, strlen(msg), &written);
        sysLv2FsFsync(fd);
        sysLv2FsClose(fd);
    }
}

/* 每步后睡 200ms，给日志落盘与观察留窗口。
 * 注意：原实现用 select(0,...) 做延时，2026-12-08 真机实测在 VSH loader
 * 线程里卡死——L0/L1/L2 全部只写出第一行 module_start 日志。worker 循环
 * 里的 sys_timer_usleep 实证可用，改用它。L5 的 select 用真实 fd，保留。 */
static void np_pause(void) {
    sys_timer_usleep(200000);
}

/* 手写点分十进制 -> 网络序 u32。不用 inet_addr：L4 真机日志停在地址转换
 * 之前（L3 socket OK 后无 L4 日志），怀疑 newlib 的 inet_addr 在 VSH
 * 裸线程里挂住；手写解析只做整数运算，不碰任何库锁或网络原语。 */
#if NETPROBE_LEVEL >= 3
static int g_abort_fd = -1;

/* connect() 在 VSH 裸线程里会无限挂住（r19 类问题）。webMAN 处理卡住的
 * listen socket 时用 sys_net_abort_socket；这里起独立线程，5s 后对该 fd
 * 发 abort，看能否把阻塞中的 connect 唤醒并返回错误。 */
static void np_connect_watchdog(uint64_t arg) {
    (void)arg;
    sys_timer_usleep(5000000);
    np_log("L2: watchdog before sys_net_abort_socket\n");
    sys_net_abort_socket(g_abort_fd, SYS_NET_ABORT_STRICT_CHECK);
    np_log("L2: watchdog after sys_net_abort_socket\n");
    for (;;) sys_timer_usleep(1000000);
}

static unsigned int np_parse_ip(const char *s) {
    unsigned int octets[4] = {0, 0, 0, 0};
    unsigned int n = 0, v = 0;

    while (*s && n < 4) {
        if (*s >= '0' && *s <= '9') {
            v = v * 10 + (unsigned int)(*s - '0');
        } else if (*s == '.') {
            octets[n++] = v & 0xFF;
            v = 0;
        } else {
            break;
        }
        s++;
    }
    if (n < 4) octets[n++] = v & 0xFF;
    return (octets[0] << 24) | (octets[1] << 16) | (octets[2] << 8) | octets[3];
}
#endif

/* 手写无符号整数转日志（不用 stdio，裸线程无 TLS 会死锁）。
 * 用于 errno / free_current / fd 等诊断值。L0 不用，条件编译避免 unused warning。 */
#if NETPROBE_LEVEL >= 1
static void np_log_u32(const char *prefix, unsigned int v, const char *suffix) {
    char buf[48];
    int i = 0, j = 0;
    char tmp[16];

    np_log(prefix);
    if (v == 0) {
        buf[i++] = '0';
    } else {
        while (v > 0) { tmp[j++] = (char)('0' + v % 10); v /= 10; }
        while (j > 0) buf[i++] = tmp[--j];
    }
    for (j = 0; suffix[j]; j++) buf[i++] = suffix[j];
    buf[i] = '\0';
    np_log(buf);
}
#endif /* NETPROBE_LEVEL >= 1 */

/* ------------------------------------------------------------------ */
/* 逐级探针 body                                                       */
/* ------------------------------------------------------------------ */
#if NETPROBE_LEVEL >= 1
static void np_worker(uint64_t arg) {
    (void)arg;

    np_log("L1: worker entered\n");
    np_pause();


#if NETPROBE_LEVEL >= 2 && NETPROBE_LEVEL < 5
    {
        int fd = -1;
        np_log("L2: before socket()\n");
        np_pause();
        fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd >= 0) {
            np_log_u32("L2: socket OK fd=", (unsigned int)fd, "\n");
        } else {
            np_log("L2: socket FAILED errno=");
            np_log_u32("", (unsigned int)sys_net_errno, "\n");
        }
        np_pause();

#if NETPROBE_LEVEL >= 3
        if (fd >= 0) {
            struct sockaddr_in addr;
            int rc;
            /* 路线1b：webMAN 的 FTP 客户端线程在 connect 前已做过 socket I/O。
             * 这里先在本线程做一次 bind/listen/非阻塞 accept 暖机，
             * 看是否能初始化 sys_net 线程上下文、让后面的 connect 返回。 */
            {
                int ws = socket(AF_INET, SOCK_STREAM, 0);
                struct sockaddr_in wa;
                fd_set rfds;
                struct timeval tv0;
                int ready;
                np_log("L2: warmup socket/listen begin\n");
                np_pause();
                memset(&wa, 0, sizeof wa);
                wa.sin_family = AF_INET;
                wa.sin_port = htons(0);
                wa.sin_addr.s_addr = np_parse_ip("127.0.0.1");
                np_log_u32("L2: warmup socket fd=", (unsigned int)ws, "\n");
                np_log_u32("L2: warmup bind rc=",
                           (unsigned int)bind(ws, (const struct sockaddr *)&wa,
                                              sizeof wa), "\n");
                np_log_u32("L2: warmup listen rc=",
                           (unsigned int)listen(ws, 1), "\n");
                FD_ZERO(&rfds);
                FD_SET(ws, &rfds);
                tv0.tv_sec = 0;
                tv0.tv_usec = 0;
                ready = select(ws + 1, &rfds, NULL, NULL, &tv0);
                np_log_u32("L2: warmup select ready=", (unsigned int)ready, "\n");
                if (ready > 0) {
                    int c = accept(ws, NULL, NULL);
                    np_log_u32("L2: warmup accept fd=", (unsigned int)c, "\n");
                }
                np_pause();
            }

            np_log("L2: before addr setup\n");
            np_pause();
            memset(&addr, 0, sizeof addr);
            addr.sin_family = AF_INET;
            addr.sin_port = htons(TARGET_PORT);
            addr.sin_addr.s_addr = np_parse_ip(TARGET_IP);
            np_log("L2: addr ready\n");
            np_pause();
            {
                /* webMAN connect_to_server_ex() 原样：connect 前先给 socket
                 * 装 30s 发送超时，否则裸线程 connect 会无限挂住。 */
                struct timeval tv;
                int so_rc;
                tv.tv_sec = 30;
                tv.tv_usec = 0;
                np_log("L2: before setsockopt SO_SNDTIMEO\n");
                np_pause();
                so_rc = setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
                np_log_u32("L2: setsockopt SO_SNDTIMEO rc=", (unsigned int)so_rc, "\n");
                np_pause();
            }
            np_log("L2: before connect() to ");
            np_log(TARGET_IP);
            np_log("\n");
            np_pause();
            g_abort_fd = fd;
            {
                sys_ppu_thread_t wtid;
                int wrc = sys_ppu_thread_create(&wtid, np_connect_watchdog, 0,
                                                2000, 0x10000, 0, "np_abortwd");
                np_log_u32("L2: watchdog create rc=", (unsigned int)wrc, "\n");
            }
            np_pause();
            rc = connect(fd, (const struct sockaddr *)&addr, sizeof addr);
            if (rc == 0) {
                np_log("L2: connect OK\n");
            } else {
                np_log("L2: connect FAILED errno=");
                np_log_u32("", (unsigned int)sys_net_errno, "\n");
            }
            np_pause();

#if NETPROBE_LEVEL >= 4
            if (rc == 0) {
                static const char req[] =
                    "GET / HTTP/1.0\r\nHost: musicbrainz.org\r\n\r\n";
                char rbuf[256];
                int got;
                np_log("L2: before send()\n");
                np_pause();
                got = (int)send(fd, req, sizeof req - 1, 0);
                if (got > 0) {
                    np_log_u32("L2: send OK bytes=", (unsigned int)got, "\n");
                } else {
                    np_log("L2: send FAILED errno=");
                    np_log_u32("", (unsigned int)sys_net_errno, "\n");
                }
                np_pause();

                /*
                 * recv 必须带超时：对端（netcat/http.server）静默不发数据时，
                 * 裸 recv 会永久挂住 worker，日志停在 before recv —— 无法区分
                 * "recv 原语挂死"和"对端只是没回包"。select 5s 超时后明确写
                 * TIMEOUT，证明 recv 原语本身能返回、没挂整机。
                 */
                np_log("L2: before recv (select 5s)\n");
                np_pause();
                {
                    fd_set rfds;
                    struct timeval tv;
                    int ready;
                    FD_ZERO(&rfds);
                    FD_SET(fd, &rfds);
                    tv.tv_sec = 5;
                    tv.tv_usec = 0;
                    ready = select(fd + 1, &rfds, NULL, NULL, &tv);
                    if (ready > 0) {
                        got = (int)recv(fd, rbuf, sizeof rbuf - 1, 0);
                        if (got > 0) {
                            np_log_u32("L2: recv OK bytes=", (unsigned int)got, "\n");
                        } else if (got == 0) {
                            np_log("L2: recv EOF (peer closed)\n");
                        } else {
                            np_log("L2: recv FAILED errno=");
                            np_log_u32("", (unsigned int)sys_net_errno, "\n");
                        }
                    } else if (ready == 0) {
                        np_log("L2: recv TIMEOUT (peer silent, recv primitive OK)\n");
                    } else {
                        np_log("L2: select FAILED errno=");
                        np_log_u32("", (unsigned int)sys_net_errno, "\n");
                    }
                }
                np_pause();
            }
#endif /* L3 */
        }
#endif /* L4 */
    }
#endif /* L3 */

#if NETPROBE_LEVEL >= 5
    {
        /* 路线 C：照抄 mohasi/simple-cd-info lookup.c 的 httpGet()。
         * 关键：不调 cellHttpInit / cellHttpsInit——VSH 已初始化 HTTP 栈。 */
        CellHttpClientId client = 0;
        CellHttpTransId trans = 0;
        CellHttpUri uri;
        size_t sent = 0, got = 0;
        int rc, status = -1;
        char buf[256];

        /* 手工构造 URI：cellHttpUtilParseUri 在 VSH 裸线程会挂住，
         * 而 CellHttpUri 只是几个指针 + port，直接填即可。 */
        memset(&uri, 0, sizeof uri);
        uri.scheme = "http";
        uri.hostname = TARGET_IP;
        uri.path = "/";
        uri.port = TARGET_PORT;
        np_log("L2: URI built manually (no util parse)\n");
        np_pause();

        np_log("L2: before cellHttpCreateClient\n");
        np_pause();
        rc = cellHttpCreateClient(&client);
        np_log_u32("L2: cellHttpCreateClient rc=", (unsigned int)rc, "\n");
        np_pause();
        if (rc == 0 && client) {
            cellHttpClientSetConnTimeout(client, 10 * 1000 * 1000);
            cellHttpClientSetRecvTimeout(client, 10 * 1000 * 1000);
            np_log("L2: before cellHttpCreateTransaction\n");
            np_pause();
            rc = cellHttpCreateTransaction(&trans, client,
                                           CELL_HTTP_METHOD_GET, &uri);
            np_log_u32("L2: cellHttpCreateTransaction rc=", (unsigned int)rc, "\n");
            np_pause();
            if (rc == 0 && trans) {
                np_log("L2: before cellHttpSendRequest\n");
                np_pause();
                rc = cellHttpSendRequest(trans, NULL, 0, &sent);
                np_log_u32("L2: cellHttpSendRequest rc=", (unsigned int)rc, "\n");
                np_pause();
                if (rc == 0) {
                    rc = cellHttpResponseGetStatusCode(trans, &status);
                    np_log_u32("L2: status rc=", (unsigned int)rc, "\n");
                    np_log_u32("L2: HTTP status=", (unsigned int)status, "\n");
                    np_pause();
                    np_log("L2: before cellHttpRecvResponse\n");
                    np_pause();
                    rc = cellHttpRecvResponse(trans, buf, sizeof buf - 1, &got);
                    np_log_u32("L2: cellHttpRecvResponse rc=", (unsigned int)rc, "\n");
                    np_log_u32("L2: recv bytes=", (unsigned int)got, "\n");
                    np_pause();
                }
                np_log("L2: before cellHttpDestroyTransaction\n");
                cellHttpDestroyTransaction(trans);
                np_pause();
            }
            np_log("L2: before cellHttpDestroyClient\n");
            cellHttpDestroyClient(client);
            np_pause();
        }
    }
#endif /* L6 */

    np_log("PROBE DONE (worker sleeping)\n");
    while (!g_stop) {
        sys_timer_usleep(1000000);
    }
    np_log("worker: stop seen, exiting\n");
    /* worker 是 sys_ppu_thread_create 建的普通线程（有 TLS），
     * 所以走 liblv2 的 exit 是正确的。 */
    sys_ppu_thread_exit(0);
}
#endif /* NETPROBE_LEVEL >= 1 */

/* ------------------------------------------------------------------ */
/* module_start / module_stop                                          */
/* ------------------------------------------------------------------ */

/* final stop report：系统调用 482 (_sys_prx_stop_module)，command 2、
 * result 0，把模块从 stopping 推到 stopped，之后才可卸载。
 * 选项块五字：size(0x28)、command、stop entry、result、第二个 entry。
 * liblv2 的 sys_prx_stop_module 会在 module_stop 返回后发同一份报告，
 * 所以 loader 路径上不能再发一次。 */
struct np_stop_option {
    u64 size;
    u64 cmd;
    u64 entry;
    u64 res;
    u64 entry2;
};

static s32 np_report_stopped(void) {
    struct np_stop_option opt = { sizeof(opt), 2, 0, 0, 0 };
    s32 id;

    {   /* 461: _sys_prx_get_module_id_by_address，模块内任意地址即可 */
        lv2syscall1(461, (u64)(uintptr_t)&g_stop);
        id = (s32)p1;
    }
    if (id < 0) {
        np_log_u32("stop: module id FAILED rc=", (unsigned int)id, "\n");
        return id;
    }
    {
        lv2syscall3(482, (u64)(u32)id, 0, (u64)(uintptr_t)&opt);
        np_log_u32("stop: report_stopped rc=", (unsigned int)(s32)p1, "\n");
        return (s32)p1;
    }
}

s32 _ps3_netprobe_start(size_t args, void *argp);
s32 _ps3_netprobe_stop(size_t args, void *argp);

s32 module_start(size_t args, void *argp) __attribute__((alias("_ps3_netprobe_start")));
s32 module_stop(size_t args, void *argp) __attribute__((alias("_ps3_netprobe_stop")));

s32 _ps3_netprobe_start(size_t args, void *argp) {
    u32 caller = np_entry_caller((u64)(uintptr_t)__builtin_return_address(0));
    (void)args;
    (void)argp;

    g_caller = caller;
    np_log(caller == NP_CALLER_BARE
           ? "netprobe: module_start entered (bare path: no TLS, 4K stack)\n"
           : "netprobe: module_start entered (loader path)\n");
    np_log("netprobe: log2 OK\n");       /* 诊断：确认第二次写日志可用 */
    np_pause();
    np_log("netprobe: pause OK\n");      /* 诊断：确认 200ms 暂停可用 */

#if NETPROBE_LEVEL >= 1
    {
        int rc;
        np_log("L1: before sys_ppu_thread_create\n");
        np_pause();
        /* 路线1：对齐 webMAN 网络线程参数（THREAD_PRIO=0x400,
         * THREAD_STACK_SIZE_WEB_SERVER=6KB=0x1800, JOINABLE）。
         * 原值 2000/64KB/NORMAL 下 socket 可用但 connect 挂死。 */
        /* simple-cd-info 的 serveThread：prio 0x400 + 16KB 栈。
         * 6KB（webMAN 监听线程值）下 cellHttpUtilParseUri 会挂住。
         * 改 JOINABLE 是为了 module_stop 能 join 到 worker 结束，
         * 否则 stop report 会在 worker 还活着的时候发出。 */
        rc = sys_ppu_thread_create(&g_worker, np_worker, 0, 0x400, 0x4000,
                                   SYS_PPU_THREAD_CREATE_JOINABLE,
                                   "netprobe_worker");
        if (rc == 0) {
            g_worker_alive = 1;
            np_log("L1: create OK (JOINABLE)\n");
        } else {
            np_log("L1: create FAILED rc=");
            np_log_u32("", (unsigned int)rc, "\n");
        }
        np_pause();
        /* 诊断：create 是否真的返回了。放在 200ms 之后，
         * 与上面两条立即日志隔开——如果只有这条出现，说明
         * create 返回了但紧随其后的写日志丢了；两条都没有说明
         * create 在 bare 线程上不返回。 */
        np_log("L1: after create (post-pause probe)\n");
    }
#endif

    /* bare 路径：没有 caller、没有 TLS，return 会跳到毒返回地址，
     * 必须自己用系统调用 41 结束线程。loader 路径：正常返回。 */
    if (caller == NP_CALLER_BARE)
        np_bare_thread_exit((u64)SYS_PRX_RESIDENT);
    return SYS_PRX_RESIDENT;
}

s32 _ps3_netprobe_stop(size_t args, void *argp) {
    u32 caller = np_entry_caller((u64)(uintptr_t)__builtin_return_address(0));
    (void)args;
    (void)argp;

    np_log("netprobe: module_stop entered\n");

    g_stop = 1;
    if (g_worker_alive) {
        u64 wexit = 0;
        /* sys_ppu_thread_join 是裸系统调用，两条路径都可用。 */
        int rc = sys_ppu_thread_join(g_worker, &wexit);
        np_log_u32("netprobe: join rc=", (unsigned int)rc, "\n");
        np_log_u32("netprobe: worker exit=", (unsigned int)wexit, "\n");
    }

    if (caller == NP_CALLER_BARE) {
        /* 插件加载器不会替我们发 stop report，不发就永远卸不掉。 */
        (void)np_report_stopped();
        np_bare_thread_exit((u64)SYS_PRX_STOP_OK);
    }
    return SYS_PRX_STOP_OK;
}

/* ---- LEVEL 0 时原文件不定义 np_log_u32，补一个回退 ---- */
#if NETPROBE_LEVEL < 1
static void np_log_u32(const char *prefix, unsigned int v, const char *suffix) {
    char buf[64]; int i = 0, j = 0; char tmp[16];
    while (prefix && prefix[i] && i < 40) { buf[i] = prefix[i]; i++; }
    if (v == 0) { buf[i++] = '0'; }
    else { while (v > 0) { tmp[j++] = (char)('0' + v % 10); v /= 10; }
           while (j > 0) { buf[i++] = tmp[--j]; } }
    if (suffix) { j = 0; while (suffix[j] && i < 60) { buf[i++] = suffix[j++]; } }
    buf[i] = 0;
    np_log(buf);
}
#endif

/* ---- 官方模块导出段（prx-fixup 要求）---- */
SYS_MODULE_INFO( netprobe, 0, 1, 1 );
SYS_MODULE_START( module_start );
SYS_MODULE_STOP( module_stop );
