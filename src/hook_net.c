#include <string.h>
#include <stdio.h>
#include <stdlib.h>

/* PSL1GHT 的 syscall 头在严格 C99 下仍使用 GNU asm 拼写。 */
#if defined(__STRICT_ANSI__)
#define asm __asm__
#endif

#include "ps3dk_compat.h"   /* PS3DK 原生 API 映射 */
#include <net/socket.h>
#include <net/net.h>
#include <netdb.h>
#include <lv2/memory.h>
#include <lv2/syscalls.h>
#include <lv2/systime.h>
#include <ppu-lv2.h>
#include <sys/process.h>
#include <sys/thread.h>      /* sysThreadCreate (prefetch worker) */
#include "hook_net.h"
#include "toc_reader.h"
#include "musicbrainz.h"
#include "formatter.h"
#include "amg_response.h"
#include "debug.h"

/* 探针级别由 makefile 的 ENABLE_PROBE_LEVEL 传入；0 = 完整插件 */
#ifndef PS3_PROBE_LEVEL
#define PS3_PROBE_LEVEL 0
#endif

/* ------------------------------------------------------------------ */
/* 全局状态                                                              */
/* ------------------------------------------------------------------ */

typedef ssize_t (*recv_func_t)(int sock, void *buf, size_t len, int flags);
typedef ssize_t (*send_func_t)(int sock, const void *buf, size_t len, int flags);

/*
 * PPU 使用 ELFv1 函数描述符。普通 C 函数指针指向 OPD，而不是直接指向
 * 指令地址；sys_net 的导入桩则保存一个 32 位 OPD 地址。
 */
/*
 * PS3 是 ILP32 ELFv1：函数描述符就是 8 字节 {u32 entry, u32 toc}。
 * 用 24 字节（三个 u64）会同时踩两个坑：
 *  - 编译器通过描述符调用时从 +4 取 toc，读到的是 entry 的高 32 位（0）；
 *  - 直接读 ->toc 时，读到的是下一个描述符。
 * 两者都会让被调函数拿到错误的 r2/TOC，第一次访问全局就崩。
 */
typedef struct {
    uint32_t entry;
    uint32_t toc;
} FunctionDescriptor;

typedef FunctionDescriptor FunctionDescriptor32;

/* sys_net 导入桩符号：PSL1GHT 用 *_stub 后缀，PS3DK 用裸名。
 * 这里用宏统一，构建时按工具链选择。 */
#ifdef PS3DK_BUILD
/* PS3DK libnet.a 的导入桩符号（小写，无 net 前缀） */
extern uint32_t recv_stub;
extern uint32_t send_stub;
extern uint32_t gethostbyname_stub;
#define netRecv_stub          recv_stub
#define netSend_stub          send_stub
#define netGetHostByName_stub gethostbyname_stub
/* PS3DK：桩变量里存的是 OPD 地址（运行时由 loader 填入），取它的值当地址 */
#define NET_RECV_OPD_ADDR     ((uintptr_t)netRecv_stub)
#define NET_SEND_OPD_ADDR     ((uintptr_t)netSend_stub)
#define NET_GHBN_OPD_ADDR     ((uintptr_t)netGetHostByName_stub)
#else
extern uint32_t netRecv_stub;
extern uint32_t netSend_stub;
extern uint32_t netGetHostByName_stub;
/* PSL1GHT：符号本身就在 OPD 位置（{entry,toc,0}） */
#define NET_RECV_OPD_ADDR     ((uintptr_t)&netRecv_stub)
#define NET_SEND_OPD_ADDR     ((uintptr_t)&netSend_stub)
#define NET_GHBN_OPD_ADDR     ((uintptr_t)&netGetHostByName_stub)
#endif

#define SYSCALL8_OPCODE_PS3MAPI         0x7777
#define PS3MAPI_OPCODE_GET_PROC_MEM     0x0031
#define PS3MAPI_OPCODE_SET_PROC_MEM     0x0032
/* 页分配/释放：改用"插件自己的 .text 当跳板"后不再调用，留作备用路径 */
#define PS3MAPI_OPCODE_PROC_PAGE_ALLOC  0x0033
#define PS3MAPI_OPCODE_PROC_PAGE_FREE   0x0034
#define PS3MAPI_OPCODE_GET_CORE_VERSION 0x0011
#define PS3MAPI_OPCODE_SET_ACCESS_KEY   0x2000
#define PS3MAPI_OPCODE_REQUEST_ACCESS   0x2001

/*
 * ps3mapi-lib 的能力判据（其 has_ps3mapi() 即 core >= 此值）。
 * 这台机器的 syscall8(0x7777) 返回 0x00717bd0：高字节 0、不像 LV2 的
 * 0x8001xxxx 错误码，说明 opcode 根本没被接管（Cobra 的 opcode 表见
 * ida_work/sc8.h，里面没有 0x7777）。所以探测不到就整档跳过，不再白试。
 */
#define PS3MAPI_CORE_MINVERSION         0x0120

/*
 * 原生自进程内存读写（ps3mapi-lib 在无 payload 时用的兜底：
 * sys_process_write_memory / sys_process_get_memory）。
 * 插件跑在 vsh 进程里、目标就是自身，LV2 对自进程放行，且是内核侧拷贝，
 * 不受用户页 PTE 的写保护限制——正好覆盖 vsh text 这类 R X 页。
 */
#define LV2_SC_PROC_WRITE_MEM           201
#define LV2_SC_PROC_READ_MEM            200

/*
 * LV2 debug 进程内存写（905/904）。参考实现 simple-cd-info 把它当首选：
 * 部分 CFW 允许它直接写本进程的只读页；被拒时返回 0x80010003，再退到
 * PS3MAPI。参数序与 201 相同：(pid, addr, size, buf)。
 */
#define LV2_SC_DBG_WRITE_MEM            905
#define LV2_SC_DBG_READ_MEM             904


/* 保留旧名，避免改动下方已有调用点 */
#define PS3MAPI_OPCODE_SET_PROCESS_MEM PS3MAPI_OPCODE_SET_PROC_MEM
#define PS3MAPI_OPCODE_GET_PROCESS_MEM PS3MAPI_OPCODE_GET_PROC_MEM

static void *original_recv_entry = NULL;
static void *original_send_entry = NULL;
static void *original_ghbn_entry = NULL;

/*
 * 恢复入口（resume stub）。
 *
 * 这里不再"运行时把原指令写进代码页"——PRX 的 .text 落在 R E 段，PS3MAPI
 * 的 SET_PROC_MEM 写它必然失败（4.91 实机日志的 MISMATCH 就是这个），
 * 原设计只能靠 PROC_PAGE_ALLOCATE 兜底。改成把 6 条原始序言直接编译进
 * 自己的 .text：代码是静态的、装载时可执行，运行时只需往 .data 里的
 * target 字写一个地址。
 *
 * 6 条序言取自 4.91 vsh .text 0x1d674 / 0x1d77c（两者完全相同）：
 *   stdu r1,-160(r1) / mflr r0 / std r27..r30
 * 全部不引用 PC，所以搬到这里原地重放语义等价；r2 由调用方的函数描述符
 * 负责设置（见调用点注释），这里只碰 r11/r12 两个易失寄存器，不碰 r0
 * （r0 里是 LR，原函数要到 0x1d6a0 才把它存进栈帧）。
 *
 * 装 hook 时先按下面 EXPECTED_* 逐字比对入口的 6 个字，不一致就拒装，
 * 因此固件一旦不是这份序言，不会跳到错位的字节上。
 */
__asm__(
    ".pushsection .text,\"ax\",@progbits\n"
    ".balign 16\n"
    "recv_resume:\n\t"
    "stdu 1,-160(1)\n\t"
    "mflr 0\n\t"
    "std 27,120(1)\n\t"
    "std 28,128(1)\n\t"
    "std 29,136(1)\n\t"
    "std 30,144(1)\n\t"
    "lis 11,recv_resume_target@ha\n\t"
    "lwz 12,recv_resume_target@l(11)\n\t"
    "mtctr 12\n\t"
    "bctr\n\t"
    ".balign 16\n"
    "send_resume:\n\t"
    "stdu 1,-160(1)\n\t"
    "mflr 0\n\t"
    "std 27,120(1)\n\t"
    "std 28,128(1)\n\t"
    "std 29,136(1)\n\t"
    "std 30,144(1)\n\t"
    "lis 11,send_resume_target@ha\n\t"
    "lwz 12,send_resume_target@l(11)\n\t"
    "mtctr 12\n\t"
    "bctr\n\t"
    ".popsection\n"
);
extern uint32_t recv_resume[];
extern uint32_t send_resume[];

/* resume stub 的落点：入口 + 24（即第 7 条指令 0x1d68c） */
static uint32_t recv_resume_target __attribute__((used));
static uint32_t send_resume_target __attribute__((used));

/*
 * 静态 OPD 跳板（链接期代码，不写代码页）。
 *
 * 运行时往 .text 写跳板再 icache 刷新只对写者线程有效，其他线程的 L1
 * icache 可能仍看到旧指令，第一次 send/recv 就会跳进垃圾。这里改成静态
 * 代码：只把 OPD[0]（4 字节，原子）指过来，OPD[1] 仍是 vsh 的 TOC。
 * target/toc 放在 .bss，安装前做立即数自检，确认 prx-gen 已正确应用
 * @ha/@l 重定位；不通过就拒绝安装。
 */
static uint32_t opd_recv_target __attribute__((used));
static uint32_t opd_recv_toc    __attribute__((used));
static uint32_t opd_send_target __attribute__((used));
static uint32_t opd_send_toc    __attribute__((used));
static uint32_t opd_ghbn_target __attribute__((used));
static uint32_t opd_ghbn_toc    __attribute__((used));

__asm__(
    ".pushsection .text,\"ax\",@progbits\n"
    ".balign 16\n"
    "opd_jump_recv:\n\t"
    "stdu 1,-48(1)\n\t"
    "mflr 0\n\t"
    "std 0,16(1)\n\t"
    "std 2,24(1)\n\t"
    "lis 2,opd_recv_toc@ha\n\t"
    "lwz 2,opd_recv_toc@l(2)\n\t"
    "lis 12,opd_recv_target@ha\n\t"
    "lwz 12,opd_recv_target@l(12)\n\t"
    "mtctr 12\n\t"
    "bctrl\n\t"
    "ld 2,24(1)\n\t"
    "ld 0,16(1)\n\t"
    "mtlr 0\n\t"
    "addi 1,1,48\n\t"
    "blr\n\t"
    ".balign 16\n"
    "opd_jump_send:\n\t"
    "stdu 1,-48(1)\n\t"
    "mflr 0\n\t"
    "std 0,16(1)\n\t"
    "std 2,24(1)\n\t"
    "lis 2,opd_send_toc@ha\n\t"
    "lwz 2,opd_send_toc@l(2)\n\t"
    "lis 12,opd_send_target@ha\n\t"
    "lwz 12,opd_send_target@l(12)\n\t"
    "mtctr 12\n\t"
    "bctrl\n\t"
    "ld 2,24(1)\n\t"
    "ld 0,16(1)\n\t"
    "mtlr 0\n\t"
    "addi 1,1,48\n\t"
    "blr\n\t"
    ".balign 16\n"
    "opd_jump_ghbn:\n\t"
    "stdu 1,-48(1)\n\t"
    "mflr 0\n\t"
    "std 0,16(1)\n\t"
    "std 2,24(1)\n\t"
    "lis 2,opd_ghbn_toc@ha\n\t"
    "lwz 2,opd_ghbn_toc@l(2)\n\t"
    "lis 12,opd_ghbn_target@ha\n\t"
    "lwz 12,opd_ghbn_target@l(12)\n\t"
    "mtctr 12\n\t"
    "bctrl\n\t"
    "ld 2,24(1)\n\t"
    "ld 0,16(1)\n\t"
    "mtlr 0\n\t"
    "addi 1,1,48\n\t"
    "blr\n\t"
    ".popsection\n"
);
extern uint32_t opd_jump_recv[];
extern uint32_t opd_jump_send[];
extern uint32_t opd_jump_ghbn[];

/* 4.91 上 recv / send 共用的 6 条序言，逐字比对用 */
static const uint32_t net_expected_prologue[6] = {
    0xF821FF61u,  /* stdu  r1,-160(r1) */
    0x7C0802A6u,  /* mflr  r0          */
    0xFB610078u,  /* std   r27,120(r1) */
    0xFB810080u,  /* std   r28,128(r1) */
    0xFBA10088u,  /* std   r29,136(r1) */
    0xFBC10090u,  /* std   r30,144(r1) */
};

/*
 * ghbn 的目标无法静态定位（不是 syscall 包装，prologue 只能在运行时读），
 * 所以这一条不走静态 resume stub，而是运行时把 6 条原指令搬到插件自己
 * .text 里的跳板区 ghbn_trampoline_area。指向 NULL 表示尚未安装。
 */
static uint32_t *ghbn_trampoline_ptr = NULL;

static uint32_t recv_original_instructions[6];
static FunctionDescriptor recv_trampoline_descriptor;

static uint32_t send_original_instructions[6];
static FunctionDescriptor send_trampoline_descriptor;

static uint32_t ghbn_original_instructions[6];
static FunctionDescriptor ghbn_trampoline_descriptor;
static int      dns_hook_active = 0;   /* DNS hook 是可选增强，失败不致命 */

/* null-hook 诊断：存在 /dev_hdd0/tmp/cdinfo_null_hook 时，send hook 只调
 * 原函数后立刻返回，用来隔离 trampoline 调用路径与 hook 本体。 */
static int      null_hook_mode = 0;

/*
 * OPD 劫持状态（recv / send 的首选方案）。
 *
 * 4.91 的 netRecv/netSend 导出 OPD 落在 vsh 的 RW 数据段（PF_W|PF_R），
 * entry 只是描述符里的第 0 个字；把它改指我们的跳板即可，vsh 的 .text
 * 一个字节都不用动，也不需要 icache flush。调用方（x3_amgsdk、libhttp 等）
 * 都经导入桩 -> 同一个 OPD 间址，改一次全局生效。
 *
 * 失败时回退 .text 序言补丁，行为与旧版一致；两套状态靠 *_hook_via_opd
 * 区分，cleanup 必须按各自的方式还原。
 */
static uint32_t *recv_opd = NULL;
static uint32_t *send_opd = NULL;
static uint32_t recv_opd_saved[2] = {0, 0};
static uint32_t send_opd_saved[2] = {0, 0};
static int      recv_hook_via_opd = 0;
static int      send_hook_via_opd = 0;

/* ghbn 同样支持 OPD，但保留原有的"运行时搬序言到插件 .text"回退路径 */
static uint32_t *ghbn_opd = NULL;
static uint32_t ghbn_opd_saved[2] = {0, 0};
static int      ghbn_hook_via_opd = 0;

/* 当前disc ID（从CDDB请求中提取） */
static char     current_discid[9] = {0};
static char     current_toc[1024] = {0};
static uint8_t  discid_loaded = 0;
static int      current_cddb_socket = -1;

/*
 * current_discid / current_toc 的保护。
 *
 * 写者：vsh 的 send 线程（hooked_send 里解析请求）和 recv 线程（投递后清空）。
 * 读者：prefetch_spawn —— 它同时会被 worker 线程经 respawn 路径调用，
 * 所以读写确实跨线程。两者都是多字节缓冲，裸 memcpy 会拿到撕裂内容，
 * 结果是用半张盘的 discid 去查，注入一首完全无关的专辑。
 * 临界区都很短（一次 1KB memcpy），自旋锁足够。
 */
static volatile int disc_lock = 0;

static void disc_state_lock(void) {
    while (__sync_lock_test_and_set(&disc_lock, 1)) {
        while (disc_lock) { /* 自旋等待持锁者释放 */ }
    }
}

static void disc_state_unlock(void) {
    __sync_lock_release(&disc_lock);
}

/* ------------------------------------------------------------------ */
/* 异步预取：MusicBrainz 查询移出 XMB 的 recv 路径                        */
/* ------------------------------------------------------------------ */

/*
 * 旧行为是在 hooked_recv 里同步调用 mb_query（DNS+TCP+TLS+HTTP，
 * 真机可达数秒），XMB 的 recv 线程被整体卡住。
 * 现在：send hook 拿到 discid 时立即起后台 worker 线程发起查询，
 * worker 完成后把"替换响应"写入 prepared 缓冲并发布；
 * recv hook 只做 memcpy 级替换，未就绪时有界等待（轮询 20ms）。
 */

#define PREFETCH_MAX_WAIT_MS 12000   /* recv 内最长等待，超时放行原始响应 */

static char          worker_discid[9]  = {0};
static char          worker_toc[1024]  = {0};
static volatile int  worker_running    = 0;   /* 单实例保护 */
static volatile int  respawn_pending   = 0;   /* worker 结束后需要补查新碟 */
static volatile int  worker_stop       = 0;   /* 卸载中：worker 尽快收手 */

/* 预取结果（worker 是唯一写者，recv hook 是唯一读者，用 sync 屏障发布） */
static char           prepared_buf[AMG_RECOMMENDED_BUF_SIZE];
static volatile int   prepared_len  = 0;    /* >0: 可注入的响应长度 */
static volatile uint64_t prepared_seq = 0;  /* 结果所属的查询序号 */
static volatile uint64_t query_seq    = 0;  /* 每次新查询递增 */
static volatile int   prepared_state = 0;   /* 0=进行中 1=成功 2=失败 */

/* ------------------------------------------------------------------ */
/* CDDB 注入缓冲（1:1 投递）                                              */
/* ------------------------------------------------------------------ */

/*
 * 调用点审计结论（vsh 4.91 —— 见 ida_work/find_net_calls.py）：
 * 10 个 recv / 13 个 send 调用点里，有 4 个 flags 非 0：
 *   0x290674 recv flags=0x40 (MSG_WAITALL)
 *   0x582324 recv flags=0x82 (MSG_DONTWAIT|MSG_PEEK)，len=1
 *   0x582764 send flags=0x80，len==0（MSG_DONTWAIT）
 *   0x582964 recv flags=0x80，len==0（MSG_DONTWAIT）
 * 其中 0x582324 是 select 前的"有没有数据、是不是 EOF"探针：它 peek 1 个
 * 字节然后直接丢掉。这带来两个必须处理的约束：
 *
 *  1) MSG_PEEK 不消费内核数据，所以注入缓冲的读偏移在 peek 上不能前进，
 *     否则注入响应的字节会被探针一个个吃掉（真机上就是丢首字节、
 *     状态行被打成"TTP/1.0 ..."）。
 *  2) 原始 recv 这一次消费了多少字节(ret)，就必须还回多少字节；
 *     还多了少了都会让调用方的 CDDB 行数 / Content-Length 账目错位，
 *     把原响应剩下的字节当成下一条响应的开头。所以缓冲不足时用 CRLF
 *     补齐（CDDB 客户端跳过空行）。
 */
#ifndef MSG_PEEK
#define MSG_PEEK 0x0002
#endif

static char cddb_resp_buf[AMG_RECOMMENDED_BUF_SIZE];
static int  cddb_resp_len = 0;      /* 待投递字节数 */
static int  cddb_resp_off = 0;      /* 已投递偏移 */
static int  cddb_resp_sock = -1;    /* 持有者 */

/*
 * 从注入缓冲投递一片。orig_ret 是本次原始 recv 实际消费的字节数。
 * peek 时只读不推进。 */
static ssize_t cddb_serve(int sock, void *buf, size_t len, ssize_t orig_ret,
                          int flags) {
    int room = (int)len;
    int avail = cddb_resp_len - cddb_resp_off;
    int n, want, saved;

    if (room <= 0) return 0;
    if (avail <= 0) return 0;
    n = (avail < room) ? avail : room;
    want = n;
    saved = cddb_resp_off;

    /* 还回和消费等量的字节 */
    if (orig_ret > 0 && want < (int)orig_ret) {
        want = ((int)orig_ret < room) ? (int)orig_ret : room;
    }

    memcpy(buf, cddb_resp_buf + cddb_resp_off, (size_t)n);
    for (int i = n; i < want; i++) ((char *)buf)[i] = (i & 1) ? '\n' : '\r';
    cddb_resp_off += n;

    if (flags & MSG_PEEK) {
        cddb_resp_off = saved;          /* peek 不消费 */
    } else if (cddb_resp_off >= cddb_resp_len) {
        cddb_resp_len = 0;
        cddb_resp_off = 0;
        cddb_resp_sock = -1;
    }
    (void)sock;
    return (ssize_t)want;
}


/* ------------------------------------------------------------------ */
/* AMG BIN 请求状态机（封面链路）                                          */
/* ------------------------------------------------------------------ */

/*
 * IDA 逆向结论（x3_amgsdk，见 ida_work/解包成果说明.md）：
 *  - XMB 拿到专辑记录的图像引用（槽位 10/16/17/24）后，向
 *    dmr.allmusic.com 发 "POST http://dmr.allmusic.com/sdkrequest"，
 *    请求体 "BIN " magic + 52 字节头（+0x2F=ID +0x31=类型码）+ TLV。
 *  - dmr.allmusic.com 早已停运：DNS hook 把它重定向到一个仍在线的
 *    HTTP 服务器，连接建立后由 recv hook 流式回放伪造响应。
 *  - 图像响应 = HTTP 头 + 'A' 分节 + 30 槽记录（槽位 0 = JPEG）。
 *
 * phase: ALBUM -> 回专辑响应（含图像引用）-> IMAGE -> 回图像响应（可持续
 * 多次，XMB 可能逐槽取图）-> 换碟时 CDDB/BIN 请求重置回 ALBUM。
 */

#define AMG_PHASE_IDLE  0
#define AMG_PHASE_ALBUM 1
#define AMG_PHASE_IMAGE 2

/* 封面 JPEG 上限。front-250 典型 15~80KB；缓冲末位留 NUL。 */
#define COVER_MAX_SIZE (160 * 1024)

static volatile int   amg_phase        = AMG_PHASE_IDLE;

/*
 * 每个 socket 的待回放状态。
 * 旧实现用单个全局 amg_resp_pending：任意连接的 recv 都会消费它，把伪造
 * 响应投递到错误连接。这里按 fd 直接索引（sys_net 的 fd 很小），每个连接
 * 只读写自己的槽，天然隔离；pending 带时间戳，fd 被复用时陈旧标记超时失效。
 */
#define AMG_FD_MAX 512
/* BIN 请求到对应 recv 通常只有毫秒级延迟；5 秒足够，且能快速淘汰
 * fd 复用留下的陈旧标记，避免影响新连接。 */
#define AMG_PENDING_TTL_US (5ULL * 1000 * 1000)

typedef struct {
    volatile int      pending;      /* 该 fd 有 BIN 请求待回放 */
    volatile uint64_t pending_us;   /* 置位时刻（us） */
} AmgFdState;

static AmgFdState amg_fd_state[AMG_FD_MAX];

/* 流式注入缓冲：同一时刻只归一个 socket（amg_stream_fd）所有 */
static unsigned char  amg_resp_buf[AMG_IMAGE_BUF_SIZE];
static volatile int   amg_resp_len = 0;
static volatile int   amg_resp_off = 0;
static int            amg_stream_fd = -1;   /* 缓冲持有者（原子认领） */
static unsigned char  amg_img_scratch[AMG_IMAGE_SCRATCH_SIZE];

/* 封面（worker 唯一写者；下载完成后 __sync_synchronize 发布） */
static unsigned char  cover_buf[COVER_MAX_SIZE];
static volatile int   cover_len   = 0;
static volatile int   cover_state = 0;   /* 0=未开始 1=就绪 2=失败/无 */

/* 封面单槽缓存：mb_cache 已缓存元数据，这里只缓存 JPEG 本体。
 * key 是 worker_discid，value 就在 cover_buf 里。同一张盘重复插入
 * 命中即跳过 3 跳网络下载；换碟后 discid 不同自然失效，无需显式清除。
 * 只有下载成功才同步更新缓存与 cover_buf，失败不写缓存以便下次重试。 */
static char cached_cover_discid[9] = {0};
static int  cached_cover_len      = 0;

static AmgFdState *amg_fd_slot(int sock) {
    if (sock < 0 || sock >= AMG_FD_MAX) return NULL;
    return &amg_fd_state[sock];
}

/* 该 socket 是否有待回放的 BIN 响应（超时 TTL 视为 fd 复用的陈旧标记） */
static int amg_pending(int sock) {
    AmgFdState *s = amg_fd_slot(sock);
    uint64_t now;

    if (!s || !s->pending) return 0;
    now = sysGetSystemTime();
    if (now > s->pending_us && now - s->pending_us > AMG_PENDING_TTL_US) {
        s->pending = 0;
        return 0;
    }
    return 1;
}

static void amg_pending_set(int sock) {
    AmgFdState *s = amg_fd_slot(sock);
    if (!s) return;
    s->pending_us = sysGetSystemTime();
    s->pending = 1;
}

static void amg_pending_clear(int sock) {
    AmgFdState *s = amg_fd_slot(sock);
    if (s) s->pending = 0;
}

/* 关闭/出错时回收该 fd 的状态；若是缓冲持有者，一并丢弃未发完的分片。 */
static void amg_conn_release(int sock) {
    amg_pending_clear(sock);
    if (amg_stream_fd == sock) {
        amg_resp_len = 0;
        amg_resp_off = 0;
        __sync_lock_test_and_set(&amg_stream_fd, -1);
    }
}

/* ------------------------------------------------------------------ */
/* DNS 重定向                                                             */
/* ------------------------------------------------------------------ */

/*
 * sys_net 的 gethostbyname 被全局 hook：dmr.allmusic.com / dmrdev 的
 * 查询返回重定向 IP（一个仍在的 HTTP 服务器），其余域名透传。
 * IP 由预取 worker 解析 gnudb.gnudb.org 得到（真正的 DNS 查询会命中
 * 原函数，因为域名不匹配）。
 */
#define AMG_DNS_FAKE_HOST      "dmr.allmusic.com"
#define AMG_DNS_FAKE_HOST_DEV  "dmrdev.allmusic.com"
#define AMG_DNS_REDIRECT_NAME  "gnudb.gnudb.org"

static uint32_t       dns_redirect_ip = 0;      /* network byte order */

/*
 * 注意：PS3 sys_net 的 net_hostent 全是 32 位指针字段（u32），因此
 * 伪造结构指向的辅助数组/字符串也必须以 32 位地址被访问——插件静态
 * 数据区位于低 32 位地址空间，直接强转即可。
 */
static uint32_t       dns_addr_ptrs[2];          /* {&ip, NULL} */
static uint32_t       dns_alias_ptrs[1];        /* {NULL} */
static char           dns_name_str[] = "dmr.allmusic.com";
static struct net_hostent dns_redirect_he;

static int prefetch_spawn(void);   /* 前置声明：worker 结束时可能补查 */

static void prefetch_worker(void *arg) {
    uint64_t seq = (uint64_t)(uintptr_t)arg;
    CDInfo info;
    int response_len = -1;
    int cover_ready = 0;
    int cover_bytes = 0;

    static unsigned char amg_scratch[AMG_MIN_SCRATCH_SIZE];

    if (worker_stop) {          /* 刚起线程就被卸载：不再碰任何共享状态 */
        worker_running = 0;
        return;
    }

    /* 解析重定向目标：任何可连 80 端口 HTTP 服务都行，这里用 gnudb。
     * 该查询不匹配 dmr.*，会走原 netGetHostByName。 */
    if (dns_redirect_ip == 0) {
        struct net_hostent *he = netGetHostByName(AMG_DNS_REDIRECT_NAME);
        if (he && he->h_addr_list) {
            /* net_hostent 的字段是 32 位指针，按 u32 语义解引用 */
            uint32_t addr_ref = *(uint32_t *)(uintptr_t)he->h_addr_list;
            if (addr_ref) {
                memcpy(&dns_redirect_ip, (void *)(uintptr_t)addr_ref, 4);
                debug_log(DEBUG_LEVEL_INFO, "DNS redirect target resolved");
            }
        }
    }

    /* 查询时快照：记录本次插碟的 discid/TOC 与缓存命中前状态 */
    hook_net_log_status("query");

    if (mb_query(worker_discid, worker_toc, &info) == 0) {
        /* 先构建到 prepared_buf / cover_buf，但暂不发布（见下方作废检查） */
        response_len = format_amg_response(prepared_buf,
                                           sizeof(prepared_buf), &info,
                                           amg_scratch, sizeof(amg_scratch));
        if (response_len <= 0) {
            debug_log(DEBUG_LEVEL_VERBOSE, "AMG build failed, trying CDDB");
            response_len = format_cddb_response(prepared_buf,
                                                sizeof(prepared_buf), &info);
        }

        /* 封面：MBID 就绪才下载；结果在作废检查通过后才发布。
         * 同一张盘重复插入：命中封面缓存直接复用 cover_buf，省掉 3 跳网络。 */
        if (info.mbid[0]) {
            int clen = 0;
            int cover_ok = 0;
            if (cached_cover_len > 0 &&
                memcmp(cached_cover_discid, worker_discid,
                       sizeof(cached_cover_discid)) == 0) {
                /* 命中：单 worker，cover_buf 仍是本盘 JPEG */
                clen = cached_cover_len;
                cover_ok = 1;
                debug_log(DEBUG_LEVEL_INFO, "Cover cache hit for %s (%d bytes)",
                          worker_discid, clen);
                debug_notify("Cover from cache (%d KB)", clen / 1024);
            } else if (mb_fetch_cover(&info, cover_buf,
                                      COVER_MAX_SIZE - 1, &clen) == 0) {
                cover_buf[clen] = 0;        /* 解码器要求 NUL 在场 */
                memcpy(cached_cover_discid, worker_discid,
                       sizeof(cached_cover_discid));
                cached_cover_len = clen;
                cover_ok = 1;
                debug_log(DEBUG_LEVEL_INFO, "Cover cached for %s (%d bytes)",
                          worker_discid, clen);
            }
            if (cover_ok) {
                cover_bytes = clen;
                cover_ready = 1;
            }
        }
    }

    /*
     * 作废检查：查询/下封面期间若插入了新碟，prefetch_spawn 会递增
     * query_seq。旧盘的元数据和封面都不能发布给新盘，直接丢弃；
     * 那次被挡下的请求置了 respawn_pending，这里用最新的 current_discid
     * 立即补查。
     */
    if (seq != query_seq) {
        prepared_len = 0;
        cover_len = 0;
        __sync_synchronize();
        prepared_state = 2;
        cover_state = 2;
        debug_log(DEBUG_LEVEL_INFO, "Prefetch discarded (disc changed)");
        worker_running = 0;
        if (respawn_pending && !worker_stop) {
            respawn_pending = 0;
            prefetch_spawn();
        }
        return;
    }

    if (worker_stop) {
        /* 卸载中：不发布结果（模块马上要被卸掉），直接收手 */
        debug_log(DEBUG_LEVEL_INFO, "Prefetch aborted (unloading)");
        worker_running = 0;
        return;
    }

    if (response_len > 0) {
        debug_log(DEBUG_LEVEL_INFO, "MB query success: %s - %s (%d tracks)",
                  info.artist, info.album, info.track_count);
        debug_notify("MB: %s - %s", info.artist, info.album);
    } else {
        debug_log(DEBUG_LEVEL_ERROR, "MusicBrainz query failed for %s",
                  worker_discid);
        debug_notify("CD Info: MB query failed");
    }

    if (cover_ready) {
        cover_len = cover_bytes;
        __sync_synchronize();
        cover_state = 1;
        debug_log(DEBUG_LEVEL_INFO, "Cover fetched: %d bytes", cover_bytes);
        debug_notify("Cover OK (%d KB)", cover_bytes / 1024);
    } else {
        __sync_synchronize();
        cover_state = 2;
        debug_log(DEBUG_LEVEL_INFO, "Cover fetch failed");
    }

    prepared_len = (response_len > 0) ? response_len : 0;
    prepared_seq = seq;
    __sync_synchronize();          /* 确保缓冲写入先于状态发布可见 */
    prepared_state = (prepared_len > 0) ? 1 : 2;

    worker_running = 0;
    if (respawn_pending && !worker_stop) {
        respawn_pending = 0;
        prefetch_spawn();
    }
}

static int prefetch_spawn(void) {
    sys_ppu_thread_t tid;

    /*
     * 原子占用单实例位。占不到说明上一次查询仍在跑——期间又插了新碟：
     * 递增 query_seq 作废旧结果，并登记一次补查（worker 结束时会执行）。
     */
    /* 锁内只做快照，锁外做占位/建线程，避免把 sysThreadCreate 关进临界区 */
    {
        char snap_discid[sizeof(current_discid)];
        char snap_toc[sizeof(current_toc)];
        int  snap_loaded;

        disc_state_lock();
        snap_loaded = discid_loaded && current_discid[0];
        memcpy(snap_discid, current_discid, sizeof(snap_discid));
        memcpy(snap_toc, current_toc, sizeof(snap_toc));
        disc_state_unlock();

        if (__sync_lock_test_and_set(&worker_running, 1)) {
            /*
             * 同一张盘的重复请求（XMB 重试 / AMG 补查）：沿用进行中的查询，
             * 不打断也不作废，recv 的序号校验仍能匹配到它的结果。
             */
            if (snap_loaded &&
                memcmp(worker_discid, snap_discid, sizeof(worker_discid)) == 0) {
                return 0;
            }

            /*
             * 期间插入了另一张碟：递增 query_seq 作废旧盘结果，并登记一次
             * 补查（worker 结束时会用最新的 current_discid 执行）。
             */
            query_seq++;
            prepared_len = 0;
            cover_len = 0;
            __sync_synchronize();
            prepared_state = 2;  /* 让正在等待的 recv 立即放行原始响应 */
            cover_state = 2;
            respawn_pending = 1;
            debug_log(DEBUG_LEVEL_INFO, "Prefetch busy, old result invalidated");

            /* worker 可能恰好在标记前结束：补一次检查，避免补查请求丢失 */
            if (!worker_running) {
                respawn_pending = 0;
                return prefetch_spawn();
            }
            return 0;
        }

        if (!snap_loaded) {
            worker_running = 0;
            return -1;
        }

        memcpy(worker_discid, snap_discid, sizeof(worker_discid));
        memcpy(worker_toc, snap_toc, sizeof(worker_toc));
    }
    prepared_state = 0;
    prepared_len = 0;
    cover_state = 0;             /* 新碟：旧封面不可再用 */
    cover_len = 0;
    respawn_pending = 0;
    query_seq++;

    /* 低优先级后台线程，64KB 栈（mb_query 内部缓冲较大） */
    if (sysThreadCreate(&tid, prefetch_worker,
                        (void *)(uintptr_t)query_seq,
                        1500, 64 * 1024, 0, "cdinfo-mb") != 0) {
        __sync_synchronize();
        prepared_state = 2;
        cover_state = 2;
        worker_running = 0;
        return -1;
    }
    /* 用后不 join：否则每次换碟都泄漏一个线程描述符 */
    sysThreadDetach(tid);
    debug_log(DEBUG_LEVEL_INFO, "Prefetch worker started for %s", worker_discid);
    return 0;
}

static void prefetch_wait(uint64_t seq, int max_wait_ms) {
    int waited = 0;

    while (prepared_state == 0 && waited < max_wait_ms) {
        /* syscall 141 = sys_timer_usleep，20ms 粒度轮询 */
        lv2syscall1(141, 20 * 1000);
        waited += 20;
    }
    /* 读侧屏障：worker 是用 __sync_synchronize() 发布状态的，
     * 这边看到状态之后必须同样 sync 一次，才保证随后的 prepared_buf
     * 读取不会被硬件提前到状态可见之前。 */
    __sync_synchronize();
    (void)seq;
}

/* ------------------------------------------------------------------ */
/* 辅助函数                                                              */
/* ------------------------------------------------------------------ */

/*
 * 判断是否是CDDB请求
 * 格式: "cddb query DISCID NTRACKS ..."
 */
static int is_cddb_request(const void *buf, ssize_t len) {
    static const char lower_query[] = "cddb query ";
    static const char upper_query[] = "CDDB query ";
    const uint8_t *bytes = (const uint8_t *)buf;

    if (!buf || len < (ssize_t)(sizeof(lower_query) - 1)) return 0;

    for (ssize_t i = 0;
         i <= len - (ssize_t)(sizeof(lower_query) - 1);
         i++) {
        if (memcmp(bytes + i, lower_query, sizeof(lower_query) - 1) == 0 ||
            memcmp(bytes + i, upper_query, sizeof(upper_query) - 1) == 0) {
            return 1;
        }
    }

    return 0;
}

/*
 * 从CDDB请求中提取disc ID
 * 格式: "cddb query a50d4a0c 13 150 15000 ..."
 */
int parse_cddb_query(const char *request, char *discid_out,
                             size_t discid_out_size,
                             char *toc_out, size_t toc_out_size) {
    if (!request || !discid_out || discid_out_size < 9 ||
        !toc_out || toc_out_size == 0) {
        return -1;
    }

    const char *p = strstr(request, "cddb query ");
    if (!p) p = strstr(request, "CDDB query ");
    if (!p) return -1;

    p += strlen("cddb query ");
    while (*p == ' ') p++;

    size_t i = 0;
    while (*p && *p != ' ' && *p != '\r' && *p != '\n' && i < discid_out_size - 1) {
        discid_out[i++] = *p++;
    }
    discid_out[i] = '\0';
    if (i != 8) return -1;
    for (size_t j = 0; j < 8; j++) {
        char c = discid_out[j];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
              (c >= 'A' && c <= 'F'))) {
            return -1;
        }
    }

    while (*p == ' ') p++;
    char *endptr;
    long track_count = strtol(p, &endptr, 10);
    if (track_count <= 0 || track_count > MAX_TRACKS) return -1;
    p = endptr;

    uint32_t offsets[MAX_TRACKS] = {0};
    for (int idx = 0; idx < track_count; idx++) {
        while (*p == ' ') p++;
        if (!*p || *p == '\r' || *p == '\n') return -1;
        char *next;
        long offset = strtol(p, &next, 10);
        if (next == p || offset < 0 || (uint64_t)offset > UINT32_MAX) {
            return -1;
        }
        if (idx > 0 && (uint32_t)offset <= offsets[idx - 1]) return -1;
        offsets[idx] = (uint32_t)offset;
        p = next;
    }

    /*
     * CDDB 的最后一个字段是从第一轨到 lead-out 的秒数，不是帧偏移。
     * fuzzy TOC 需要绝对帧，因此按 FreeDB 的 disc length 定义还原。
     */
    while (*p == ' ') p++;
    char *next;
    long total_seconds = strtol(p, &next, 10);
    if (next == p || total_seconds <= 0 ||
        (uint64_t)total_seconds > UINT32_MAX / 75U) {
        return -1;
    }
    uint64_t leadout = ((uint64_t)total_seconds +
                        offsets[0] / 75U) * 75U;
    if (leadout > UINT32_MAX ||
        leadout <= offsets[track_count - 1]) {
        return -1;
    }

    int written = snprintf(toc_out, toc_out_size, "1+%ld+%u",
                                track_count, (uint32_t)leadout);
    if (written < 0 || (size_t)written >= toc_out_size) return -1;

    for (int idx = 0; idx < track_count; idx++) {
        size_t remaining = toc_out_size - (size_t)written;
        int appended = snprintf(toc_out + written, remaining, "+%u",
                                offsets[idx]);
        if (appended < 0 || (size_t)appended >= remaining) return -1;
        written += appended;
    }

    return 0;
}

/*
 * 判断是否是CDDB响应
 */
static int is_cddb_response(const void *buf, ssize_t len) {
    static const char *markers[] = {
        "DTITLE=", "TTITLE0=", "210 ", "211 "
    };
    const uint8_t *bytes = (const uint8_t *)buf;

    if (!buf || len < 4) return 0;
    for (size_t marker = 0; marker < sizeof(markers) / sizeof(markers[0]);
         marker++) {
        size_t marker_len = strlen(markers[marker]);
        for (ssize_t i = 0; i <= len - (ssize_t)marker_len; i++) {
            if (memcmp(bytes + i, markers[marker], marker_len) == 0) return 1;
        }
    }
    return 0;
}

static int buffer_contains(const void *buf, ssize_t len, const char *needle) {
    const uint8_t *bytes = (const uint8_t *)buf;
    size_t needle_len;

    if (!buf || !needle || len <= 0) return 0;
    /*
     * 目标请求都很小（CDDB 查询 ~1KB，BIN 请求和 TOC 条件段也 <16KB），
     * 超过阈值必然不是目标——XMB 的大块数据传输（更新下载等）全部经过
     * send hook，不做全缓冲 O(n*m) 扫描，避免可观的 CPU 开销。
     */
    if (len > 16 * 1024) return 0;
    needle_len = strlen(needle);
    if (needle_len == 0 || (size_t)len < needle_len) return 0;

    for (size_t i = 0; i <= (size_t)len - needle_len; i++) {
        if (memcmp(bytes + i, needle, needle_len) == 0) return 1;
    }
    return 0;
}

/*
 * 判断是否是 XMB 的 AMG BIN 请求（x3_amgsdk sub_7310 构建的特征串）。
 * "POST http://dmr.allmusic.com/sdkrequest HTTP/1.0" 是绝对 URI 形式的
 * 强特征，普通 HTTP 客户端不会这样写。
 */
static int is_amg_bin_request(const void *buf, ssize_t len) {
    return buffer_contains(buf, len, "/sdkrequest HTTP/1.0");
}

/*
 * 读取光驱 TOC 并生成查询参数。
 * 结果写调用方的缓冲，不直接碰 current_toc/current_discid ——
 * 那两个是跨线程共享的，必须由一个统一的持锁点写入。
 */
static int load_disc_query_from_drive(char *discid_out, size_t discid_cap,
                                      char *toc_out, size_t toc_cap) {
    CdromToc toc;

    if (!discid_out || discid_cap < 9 || !toc_out || toc_cap < 2) return -1;
    if (toc_read(&toc) < 0) return -1;
    if (toc_format_query(&toc, toc_out, toc_cap) < 0) return -1;

    toc_discid_str(&toc, discid_out);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Hook函数                                                              */
/* ------------------------------------------------------------------ */

/*
 * 拦截send，提取disc ID
 */
static ssize_t hooked_send(int sock, const void *buf, size_t len, int flags) {
    /*
     * null-hook 诊断：只调原函数后立刻返回。不分配 1280 字节栈缓冲、
     * 不做任何扫描，用来区分"trampoline 调原函数"与"hook 本体"。
     */
    if (null_hook_mode) {
        return ((send_func_t)&send_trampoline_descriptor)(sock, buf, len, flags);
    }

    char request[1280];

    /* 先调用原始send */
    ssize_t ret =
        ((send_func_t)&send_trampoline_descriptor)(sock, buf, len, flags);

    /* 检查是否是CDDB请求 */
    if (ret > 0 && is_cddb_request(buf, ret)) {
        size_t request_size = (size_t)ret;

        /* 新的 CDDB 查询：该 fd 上任何旧的 AMG 回放标记都已失效
         * （PS3 会复用 fd，避免把上一张盘的响应投递给新连接） */
        amg_pending_clear(sock);

        if (request_size >= sizeof(request)) request_size = sizeof(request) - 1;
        memcpy(request, buf, request_size);
        request[request_size] = '\0';

        discid_loaded = 0;
        memset(current_discid, 0, sizeof(current_discid));
        memset(current_toc, 0, sizeof(current_toc));

        debug_log(DEBUG_LEVEL_VERBOSE, "CDDB request intercepted on socket %d", sock);
        debug_notify("CD detected! Reading TOC...");

        /* 换碟：上一张盘可能还有未投递完的注入尾巴，直接丢弃。
         * 免得 fd 号复用后把旧响应灌进新连接。 */
        cddb_resp_len = 0;
        cddb_resp_off = 0;
        cddb_resp_sock = -1;
        /* 换碟：下一次 BIN 请求重新按"专辑"处理。
         * 没有这一步，amg_phase 一旦进入 IMAGE 就再也不会回到 ALBUM，
         * 第二张碟若不走 CDDB 直接发 BIN，会被当成取图请求回封面。 */
        amg_phase = AMG_PHASE_IDLE;

        /*
         * 优先读取物理光驱；CFW 未开放 sys_storage / ATAPI 读取失败时，
         * 回退用 XMB 自己生成的 CDDB 请求参数。
         * 两条路都先写临时缓冲，再在锁内一次性提交到共享状态。
         */
        {
            char tmp_discid[sizeof(current_discid)];
            char tmp_toc[sizeof(current_toc)];
            int  got = -1;

            memset(tmp_discid, 0, sizeof(tmp_discid));
            memset(tmp_toc, 0, sizeof(tmp_toc));

            if (load_disc_query_from_drive(tmp_discid, sizeof(tmp_discid),
                                           tmp_toc, sizeof(tmp_toc)) == 0) {
                got = 0;
                debug_log(DEBUG_LEVEL_INFO, "TOC read from drive: discid=%s toc=%s",
                          tmp_discid, tmp_toc);
                debug_notify("TOC read: %s", tmp_discid);
            } else if (parse_cddb_query(request, tmp_discid, sizeof(tmp_discid),
                                        tmp_toc, sizeof(tmp_toc)) == 0) {
                got = 0;
                debug_log(DEBUG_LEVEL_INFO,
                          "TOC parsed from CDDB query: discid=%s toc=%s",
                          tmp_discid, tmp_toc);
                debug_notify("TOC from query: %s", tmp_discid);
            } else {
                debug_log(DEBUG_LEVEL_ERROR, "Failed to load TOC");
                debug_notify("CD Info: TOC read FAILED!");
            }

            if (got == 0) {
                disc_state_lock();
                memcpy(current_discid, tmp_discid, sizeof(current_discid));
                memcpy(current_toc, tmp_toc, sizeof(current_toc));
                discid_loaded = 1;
                current_cddb_socket = sock;
                disc_state_unlock();
            }
        }

        /* discid 就绪立即起后台查询——充分利用 send 到 recv 之间的时间窗 */
        if (discid_loaded) prefetch_spawn();
    }

    /* XMB 的 AMG BIN 请求（封面链路）：只标记该 socket，推进状态机 */
    if (ret > 0 && is_amg_bin_request(buf, ret)) {
        amg_pending_set(sock);   /* 只有该 fd 的下一次 recv 会回放 */
        if (amg_phase == AMG_PHASE_IDLE) {
            /* XMB 未走 CDDB 而直接要 AMG：这里补触发预取 */
            amg_phase = AMG_PHASE_ALBUM;
            {
                char tmp_discid[sizeof(current_discid)];
                char tmp_toc[sizeof(current_toc)];

                memset(tmp_discid, 0, sizeof(tmp_discid));
                memset(tmp_toc, 0, sizeof(tmp_toc));
                if (load_disc_query_from_drive(tmp_discid, sizeof(tmp_discid),
                                               tmp_toc, sizeof(tmp_toc)) == 0) {
                    disc_state_lock();
                    memcpy(current_discid, tmp_discid, sizeof(current_discid));
                    memcpy(current_toc, tmp_toc, sizeof(current_toc));
                    discid_loaded = 1;
                    current_cddb_socket = sock;
                    disc_state_unlock();
                }
            }
            prefetch_spawn();
            debug_log(DEBUG_LEVEL_INFO, "AMG BIN request (album phase), sock=%d", sock);
        } else {
            debug_log(DEBUG_LEVEL_VERBOSE, "AMG BIN request phase=%d, sock=%d",
                      amg_phase, sock);
        }
    }

    return ret;
}

/* ------------------------------------------------------------------ */
/* DNS 重定向 hook                                                       */
/* ------------------------------------------------------------------ */

/*
 * sys_net 的 netGetHostByName 是 PS3 唯一的 DNS 入口（没有 BSD 风格的
 * gethostbyname 原生导出），XMB 与本插件共用，全局 hook 只此一处：
 * 仅对 dmr.allmusic.com / dmrdev 返回重定向 hostent，其余域名透传原始
 * 实现。dmr.allmusic.com 已停运，没有这一层 XMB 的取图请求在 DNS 层就
 * 失败，封面链路无从谈起。
 */
static struct net_hostent *hooked_gethostbyname(const char *name) {
    typedef struct net_hostent *(*ghbn_func_t)(const char *name);

    if (name && (strcmp(name, AMG_DNS_FAKE_HOST) == 0 ||
                 strcmp(name, AMG_DNS_FAKE_HOST_DEV) == 0)) {
        if (dns_redirect_ip != 0) {
            debug_log(DEBUG_LEVEL_VERBOSE, "DNS redirect %s", name);
            return &dns_redirect_he;
        }
        /* 重定向 IP 未就绪：透传（必然失败，XMB 走无封面路径，安全） */
    }
    return ((ghbn_func_t)&ghbn_trampoline_descriptor)(name);
}

/*
 * hostent 是插件侧静态构造的：IP 指向 dns_redirect_ip（worker 写入后
 * __sync 发布），结构字段本身只读，无并发问题。
 */
static void dns_redirect_hostent_init(void) {
    dns_addr_ptrs[0] = (uint32_t)(uintptr_t)&dns_redirect_ip;
    dns_addr_ptrs[1] = 0;
    dns_alias_ptrs[0] = 0;
    dns_redirect_he.h_name      = (u32)(uintptr_t)dns_name_str;
    dns_redirect_he.h_aliases   = (u32)(uintptr_t)dns_alias_ptrs;
    dns_redirect_he.h_addrtype  = AF_INET;
    dns_redirect_he.h_length    = 4;
    dns_redirect_he.h_addr_list = (u32)(uintptr_t)dns_addr_ptrs;
}

/* ------------------------------------------------------------------ */
/* AMG 响应流式回放                                                        */
/* ------------------------------------------------------------------ */

/*
 * 每次 BIN 请求（send hook 命中）只给该 socket 置 pending；下一次同一
 * socket 的 recv 开始回放，超出调用方缓冲的部分在后续 recv 里分片给出。
 * 共享缓冲同一时刻只归一个 socket（amg_stream_fd）；其他连接即使也带
 * pending，也只放行原始响应，既不消费也不覆盖别人的分片。
 * 失败一律放行原始响应，让 XMB 走正常失败路径。
 */
static ssize_t amg_stream_response(int sock, void *buf, size_t len,
                                   ssize_t orig_ret, int flags) {
    const int is_peek = (flags & MSG_PEEK) != 0;
    int peek_saved_off = 0;

    /* 继续给本 socket 的分片（只有缓冲持有者能读） */
    if (amg_stream_fd == sock && amg_resp_len > 0 && amg_resp_off < amg_resp_len) {
        int avail = amg_resp_len - amg_resp_off;
        int n = ((int)len < avail) ? (int)len : avail;
        peek_saved_off = amg_resp_off;
        memcpy(buf, amg_resp_buf + amg_resp_off, (size_t)n);
        amg_resp_off += n;
        if (amg_resp_off >= amg_resp_len && !is_peek) {
            amg_resp_len = 0;
            amg_resp_off = 0;
            __sync_lock_test_and_set(&amg_stream_fd, -1);
        }
        /* peek 探针（vsh 0x582324，1 字节 MSG_PEEK|MSG_DONTWAIT）拿到就扔，
         * 不能让它推进偏移，否则注入响应会被逐字节吃掉。 */
        if (is_peek) amg_resp_off = peek_saved_off;
        return (ssize_t)n;
    }

    /* 别的连接正在回放：绝不读或覆盖它的缓冲，放行原始数据 */
    if (amg_stream_fd != -1) return orig_ret;

    /* 原子认领缓冲，避免两个连接同时构造 */
    if (__sync_val_compare_and_swap(&amg_stream_fd, -1, sock) != -1)
        return orig_ret;

    if (!amg_pending(sock)) {
        amg_conn_release(sock);
        return orig_ret;
    }
    amg_pending_clear(sock);

    if (amg_phase == AMG_PHASE_ALBUM) {
        uint64_t want_seq = query_seq;
        prefetch_wait(want_seq, PREFETCH_MAX_WAIT_MS);
        if (prepared_state != 1 || prepared_seq != want_seq ||
            prepared_len <= 0) {
            amg_phase = AMG_PHASE_IDLE;
            debug_log(DEBUG_LEVEL_ERROR, "AMG album response not ready");
            amg_conn_release(sock);
            return orig_ret;
        }
        /* x3_amgsdk 自带 HTTP 解析（sub_72A4 找 CRLF 空行），需要包体 */
        int header_len = snprintf((char *)amg_resp_buf, AMG_HTTP_HEADER_MAX,
                                  "HTTP/1.0 200 OK\r\n"
                                  "Content-Type: application/octet-stream\r\n"
                                  "Content-Length: %d\r\n"
                                  "Connection: close\r\n\r\n",
                                  prepared_len);
        if (header_len < 0 || header_len >= AMG_HTTP_HEADER_MAX ||
            header_len + prepared_len > (int)sizeof(amg_resp_buf)) {
            amg_phase = AMG_PHASE_IDLE;
            amg_conn_release(sock);
            return orig_ret;
        }
        memcpy(amg_resp_buf + header_len, prepared_buf, (size_t)prepared_len);
        amg_resp_len = header_len + prepared_len;
        amg_resp_off = 0;
        __sync_synchronize();
        amg_phase = AMG_PHASE_IMAGE;   /* 专辑回完，等待取图请求 */
    } else if (amg_phase == AMG_PHASE_IMAGE) {
        int waited = 0;
        while (cover_state == 0 && waited < PREFETCH_MAX_WAIT_MS) {
            lv2syscall1(141, 20 * 1000);
            waited += 20;
        }
        if (cover_state != 1 || cover_len <= 0) {
            debug_log(DEBUG_LEVEL_ERROR, "Cover not ready (state=%d)",
                      cover_state);
            amg_conn_release(sock);
            return orig_ret;   /* 保持 IMAGE：XMB 可能逐槽多次请求 */
        }
        int total = format_amg_image_response(
            (char *)amg_resp_buf, sizeof(amg_resp_buf),
            cover_buf, cover_len, amg_img_scratch, sizeof(amg_img_scratch));
        if (total <= 0) {
            debug_log(DEBUG_LEVEL_ERROR, "Image response build failed");
            amg_conn_release(sock);
            return orig_ret;
        }
        amg_resp_len = total;
        amg_resp_off = 0;
    } else {
        amg_conn_release(sock);
        return orig_ret;
    }

    /* 给出第一片 */
    {
        int avail = amg_resp_len - amg_resp_off;
        int n = ((int)len < avail) ? (int)len : avail;
        memcpy(buf, amg_resp_buf + amg_resp_off, (size_t)n);
        amg_resp_off += n;
        if (!is_peek && amg_resp_off >= amg_resp_len) {
            amg_resp_len = 0;
            amg_resp_off = 0;
            __sync_lock_test_and_set(&amg_stream_fd, -1);
        } else if (is_peek) {
            amg_resp_off = 0;      /* peek：下一轮的正式 recv 从第 0 字节开始 */
        }
        debug_log(DEBUG_LEVEL_VERBOSE, "AMG response %d bytes (first %d)",
                  amg_resp_len, n);
        return (ssize_t)n;
    }
}

/*
 * 拦截recv，替换CDDB响应
 */
static ssize_t hooked_recv(int sock, void *buf, size_t len, int flags) {
    /* 先调用原始recv */
    ssize_t ret =
        ((recv_func_t)&recv_trampoline_descriptor)(sock, buf, len, flags);

    /*
     * 上一轮注入还没投递完：优先续传。
     * 必须放在 ret<=0 之前 —— 原响应比我们的替换短时，最后一轮 ret 会是 0
     * （对端关闭），提前 return 0 会把我们的尾巴截断。
     */
    if (cddb_resp_len > 0 && cddb_resp_off < cddb_resp_len &&
        sock == cddb_resp_sock) {
        return cddb_serve(sock, buf, len, ret, flags);
    }

    if (ret <= 0) {
        /*
         * 只在对端关闭（ret==0）时回收该 fd 的 AMG 状态。
         * 负值通常是超时/EAGAIN（XMB 可能用非阻塞或 SO_RCVTIMEO 轮询）：
         * 此时回收会吞掉已置位的 BIN pending 和进行中的分片，导致封面
         * 响应丢失。陈旧状态由 pending 的 5 秒 TTL 兜底过期。
         */
        if (ret == 0) amg_conn_release(sock);
        return ret;
    }

    /* AMG BIN 通道（封面链路）：只响应本 socket 自己的请求/分片 */
    if (sock == amg_stream_fd || amg_pending(sock)) {
        return amg_stream_response(sock, buf, len, ret, flags);
    }

    if (sock != current_cddb_socket) return ret;
    if (!is_cddb_response(buf, ret)) return ret;
    if (!buffer_contains(buf, ret, ".\r\n")) return ret;

    /* 检查是否已获取disc ID */
    if (!discid_loaded || !current_discid[0]) {
        return ret;  /* 没有disc ID，返回原始数据 */
    }

    /*
     * 查询已由 send hook 交给后台 worker；这里只等结果。
     * 典型情况下 send->recv 的时间窗足够 worker 完成（DNS/TLS 已并行），
     * 等待接近 0；最坏情况受 mb_http_get 的 10 秒超时保护，不会无限卡住。
     * 等待超时或 worker 失败时放行原始 CDDB 响应，不破坏 XMB 行为。
     */
    uint64_t want_seq = query_seq;
    prefetch_wait(want_seq, PREFETCH_MAX_WAIT_MS);
    if (prepared_state != 1 || prepared_seq != want_seq) {
        debug_log(DEBUG_LEVEL_ERROR, "Prefetch not ready (state=%d), passing through",
                  prepared_state);
        return ret;
    }
    int response_len = prepared_len;
    /*
     * 只校验注入缓冲容量。不能拿本次 recv 的 len 当上限：一次 recv 的
     * 缓冲通常只有 1~4KB，而 AMG 记录可能几十 KB，多出来的部分正是由
     * cddb_serve() 按 1:1 账目分片投递的。按 len 拒绝会让大专辑永远
     * 走回原始响应。
     */
    if (response_len <= 0 || response_len > (int)sizeof(cddb_resp_buf)) {
        debug_log(DEBUG_LEVEL_ERROR, "Prepared response too large: %d > %d",
                  response_len, (int)sizeof(cddb_resp_buf));
        return ret;
    }

    /* 挂到注入缓冲，按 1:1 规则投递第一片（不再直接 memcpy 到 buf，
     * 否则 response_len != ret 时调用方的字节账目会错位） */
    memcpy(cddb_resp_buf, prepared_buf, (size_t)response_len);
    cddb_resp_len  = response_len;
    cddb_resp_off  = 0;
    cddb_resp_sock = sock;

    /* 本轮结果已消费，重置 disc 状态等待下一张盘 */
    prepared_state = 0;
    disc_state_lock();
    discid_loaded = 0;
    current_cddb_socket = -1;
    current_discid[0] = '\0';
    current_toc[0] = '\0';
    disc_state_unlock();

    /*
     * 专辑响应（含封面图像引用）已交给 XMB：接下来它会向
     * dmr.allmusic.com 发 BIN 取图请求（send hook 负责置 pending）。
     */
    __sync_synchronize();
    amg_phase = AMG_PHASE_IMAGE;

    {
        ssize_t served = cddb_serve(sock, buf, len, ret, flags);
        return (served > 0) ? served : ret;
    }
}

/* ------------------------------------------------------------------ */
/* PowerPC指令编码                                                        */
/* ------------------------------------------------------------------ */

/*
 * 生成加载立即数到寄存器并跳转的指令序列。
 * lis r12, hi
 * ori r12, r12, lo
 * mtctr r12
 * bctr
 */
static void ppc_load_and_jump(uint32_t *code, void *target) {
    uint64_t addr = (uint64_t)(uintptr_t)target;
    uint32_t hi = (addr >> 16) & 0xFFFF;
    uint32_t lo = addr & 0xFFFF;
    
    code[0] = 0x3D800000 | hi;        /* lis r12, hi */
    code[1] = 0x618C0000 | lo;        /* ori r12, r12, lo */
    code[2] = 0x7D8903A6;             /* mtctr r12 */
    code[3] = 0x4E800420;             /* bctr */
}

/*
 * 从共享 sys_net 导出跳入本插件时，r2 仍是 sys_net 的 TOC。
 * 先切换到 hooked_* 所属模块的 TOC，再跳转到其真实代码地址。
 */
static void ppc_load_toc_and_jump(uint32_t *code, void *target,
                                  uint64_t toc) {
    uint64_t addr = (uint64_t)(uintptr_t)target;

    code[0] = 0x3C400000 | ((toc >> 16) & 0xFFFF);  /* lis r2, toc@h */
    code[1] = 0x60420000 | (toc & 0xFFFF);          /* ori r2,r2,toc@l */
    code[2] = 0x3D800000 | ((addr >> 16) & 0xFFFF); /* lis r12, fn@h */
    code[3] = 0x618C0000 | (addr & 0xFFFF);         /* ori r12,r12,fn@l */
    code[4] = 0x7D8903A6;                           /* mtctr r12 */
    code[5] = 0x4E800420;                           /* bctr */
}

static void flush_instruction_cache(void *address, size_t size) {
#ifndef HOST_TEST
    uint8_t *p = (uint8_t *)address;

    for (size_t offset = 0; offset < size; offset += sizeof(uint32_t)) {
        __asm__ __volatile__("dcbst 0, %0" : : "r"(p + offset) : "memory");
    }
    __asm__ __volatile__("sync" : : : "memory");
    for (size_t offset = 0; offset < size; offset += sizeof(uint32_t)) {
        __asm__ __volatile__("icbi 0, %0" : : "r"(p + offset) : "memory");
    }
    __asm__ __volatile__("isync" : : : "memory");
#else
    (void)address;
    (void)size;
#endif
}

/*
 * 解析 sys_net 导入桩 -> 真实函数入口。
 *
 * PSL1GHT：netRecv_stub 符号直接指向 OPD {entry,toc,0}，直接解引用即可。
 *
 * PS3DK：recv_stub 是 .data.sceFStub 段里的 4 字节 OBJECT（GLOBAL, size=4），
 * 不是代码桩。LV2 加载 PRX 时把该变量填成真实 sys_net 函数 OPD 的地址，
 * 因此变量值本身就是 OPD 指针，直接解引用取 entry/toc 即可。
 *
 * 历史误区（已废弃）：曾以为 recv_stub 指向 .sceStub.text 的桩函数代码，
 * 试图模拟 lis/lwz 手工解 OPD。实测证明变量值就是 OPD 地址，
 * 一次解引用即可，解出的 entry（如 0x1d674）处是有效函数序言。
 */
static int resolve_net_export(uint32_t stub,
                              void **entry_out, uint64_t *toc_out) {
    const FunctionDescriptor32 *descriptor;

    if (!stub || !entry_out || !toc_out) return -1;
    /* stub = recv_stub 变量的值 = OPD 地址；转成指针解引用 */
    descriptor = (const FunctionDescriptor32 *)(uintptr_t)stub;
    if (!descriptor->entry || !descriptor->toc) return -1;

    *entry_out = (void *)(uintptr_t)descriptor->entry;
    *toc_out = descriptor->toc;

#ifdef PS3DK_BUILD
    /* 探针：打印解析出的 entry/toc 及 entry 处前 2 条指令，验证地址合法性。
     * recv_stub 实测指向 OPD {entry,toc,0}（entry=0x1d674, toc=0x705648）。 */
    {
        char m[160];
        int n = 0;
        const char *p = "resolve: entry=0x";
        while (*p) m[n++] = *p++;
        uint64_t v = (uint64_t)(uintptr_t)*entry_out;
        for (int s = 28; s >= 0; s -= 4) {
            unsigned nib = (unsigned)((v >> s) & 0xF);
            m[n++] = nib < 10 ? (char)('0' + nib) : (char)('a' + nib - 10);
        }
        p = " toc=0x";
        while (*p) m[n++] = *p++;
        v = *toc_out;
        for (int s = 28; s >= 0; s -= 4) {
            unsigned nib = (unsigned)((v >> s) & 0xF);
            m[n++] = nib < 10 ? (char)('0' + nib) : (char)('a' + nib - 10);
        }
        p = " insn=";
        while (*p) m[n++] = *p++;
        const uint32_t *insn = (const uint32_t *)(uintptr_t)*entry_out;
        for (int w = 0; w < 2; ++w) {
            uint32_t iv = insn[w];
            for (int s = 28; s >= 0; s -= 4) {
                unsigned nib = (unsigned)((iv >> s) & 0xF);
                m[n++] = nib < 10 ? (char)('0' + nib) : (char)('a' + nib - 10);
            }
            m[n++] = ' ';
        }
        m[n] = 0;
        debug_trace(m);
    }
#endif
    return 0;
}

/*
 * ghbn 的序言只能在运行时读到 —— sys_net 躺在 SCE 加密的 dev_flash 分区里，
 * 不像 vsh 那样能静态反汇编，所以没法写死 6 个字比对。
 * 退一步检查"这 24 字节能不能被原样搬到别的页上执行"：
 *
 *  1) 不能含分支（bc/b/bl/bclr/bcctr）：搬走后相对位移全部失效；
 *  2) 不能含 blr：说明函数体不足 24 字节，entry+24 会跳进隔壁函数；
 *  3) 不能含 0x00000000：函数间隙填充，解出来不是指令；
 *  4) 至少含一条序言特征（mflr r0，或对 r1 的 64 位 store）。
 *
 * 宁严勿宽：判不过就只是不装 DNS hook（封面链路降级），
 * 比跳飞一条 vsh 线程好。
 */
static int ghbn_prologue_replayable(const uint32_t *w) {
    int prologue_seen = 0;

    for (int i = 0; i < 6; i++) {
        uint32_t insn = w[i];
        uint32_t op = insn >> 26;

        if (insn == 0) return 0;                 /* 填充 */
        if (op == 16 || op == 18) return 0;      /* bc / b, bl */
        if (op == 19) {
            uint32_t xo = (insn >> 1) & 0x3FF;
            if (xo == 16 || xo == 528) return 0; /* bclr / bcctr，含 blr */
        }
        if (insn == 0x7C0802A6u) prologue_seen = 1;                 /* mflr r0 */
        if (op == 62 && ((insn >> 21) & 0x1F) == 1) prologue_seen = 1; /* 对 r1 的 64 位 store（RA=1） */
    }
    return prologue_seen;
}
static int hex_u32(char *dst, uint32_t v) {
    static const char digits[] = "0123456789abcdef";
    char tmp[8];
    int n = 0, w = 0;
    do { tmp[n++] = digits[v & 0xF]; v >>= 4; } while (v);
    while (n > 0) dst[w++] = tmp[--n];
    return w;
}

/*
 * PS3MAPI 调用统一走 return_to_user_prog：lv2syscallN 宏把 syscall 返回值
 * 放进 r3（p1），官方 API 用该宏取出。直接读 p1 属宏内部变量越界访问，
 * 虽然碰巧可用但依赖编译器实现，这里改为标准写法。
 */
static int ps3mapi_get_core_version(void) {
    lv2syscall3(8, SYSCALL8_OPCODE_PS3MAPI,
                PS3MAPI_OPCODE_GET_CORE_VERSION, 0);
    return_to_user_prog(int);
}

/* ------------------------------------------------------------------ */
/* 写原语：三档 + 上机自检                                                */
/* ------------------------------------------------------------------ */

/*
 * PS3MAPI 核心版本只探一次并缓存，判据与 ps3mapi-lib 的 has_ps3mapi() 一致。
 * 这一行必须出现在真机日志里：它是"到底有没有 PS3MAPI"的唯一判据，
 * 比 SET 的返回值可靠（返回值在无接管时是垃圾）。
 */
static int ps3mapi_core_version = 0;
static int ps3mapi_core_probed  = 0;

static int ps3mapi_core(void) {
    if (!ps3mapi_core_probed) {
        ps3mapi_core_probed = 1;
        ps3mapi_core_version = ps3mapi_get_core_version();
        debug_log(DEBUG_LEVEL_INFO, "probe: ps3mapi core=0x%x (need>=0x%x)",
                  (u32)ps3mapi_core_version, (u32)PS3MAPI_CORE_MINVERSION);
    }
    return ps3mapi_core_version;
}

static int ps3mapi_available(void) {
    return ps3mapi_core() >= PS3MAPI_CORE_MINVERSION;
}

/*
 * PS3MAPI 档：参数序与 ps3mapi-lib 原文一致 (pid, addr, buf, size)。
 *
 * 注意：先把 pid 取到局部变量，再发 syscall8。sysProcessGetPid() 本身也是
 * lv2syscall 宏，直接嵌进 lv2syscall6 的参数里会让内层 sc 覆盖外层已经
 * 摆好的 r3（0x7777），SET 实际变成 syscall8(opcode=pid) —— 内核不认，
 * 返回 0 但一个字节都不写。原生 201 同一个坑会退化成 ESRCH。
 */
static s32 ps3mapi_write_mem(void *address, const void *data, size_t size) {
    u64 pid = (u64)(u32)sysProcessGetPid();
    lv2syscall6(8, SYSCALL8_OPCODE_PS3MAPI, PS3MAPI_OPCODE_SET_PROC_MEM,
                pid, (u64)(uintptr_t)address,
                (u64)(uintptr_t)data, (u64)size);
    return_to_user_prog(s32);
}

static s32 ps3mapi_read_mem(void *address, void *buf, size_t size) {
    u64 pid = (u64)(u32)sysProcessGetPid();
    lv2syscall6(8, SYSCALL8_OPCODE_PS3MAPI, PS3MAPI_OPCODE_GET_PROC_MEM,
                pid, (u64)(uintptr_t)address,
                (u64)(uintptr_t)buf, (u64)size);
    return_to_user_prog(s32);
}

/*
 * 原生档：syscall 201/200。注意参数序是 (pid, addr, size, buf)——
 * 与 PS3MAPI 的 (pid, addr, buf, size) 相反，抄的时候别顺手改错。
 */
static s32 native_write_mem(void *address, const void *data, size_t size) {
    u64 pid = (u64)(u32)sysProcessGetPid();
    lv2syscall4(LV2_SC_PROC_WRITE_MEM, pid,
                (u64)(uintptr_t)address, (u64)size, (u64)(uintptr_t)data);
    return_to_user_prog(s32);
}

static s32 native_read_mem(void *address, void *buf, size_t size) {
    u64 pid = (u64)(u32)sysProcessGetPid();
    lv2syscall4(LV2_SC_PROC_READ_MEM, pid,
                (u64)(uintptr_t)address, (u64)size, (u64)(uintptr_t)buf);
    return_to_user_prog(s32);
}

/* debug 档：905/904，参数序同 201（pid, addr, size, buf） */
static s32 dbg_write_mem(void *address, const void *data, size_t size) {
    u64 pid = (u64)(u32)sysProcessGetPid();
    lv2syscall4(LV2_SC_DBG_WRITE_MEM, pid,
                (u64)(uintptr_t)address, (u64)size, (u64)(uintptr_t)data);
    return_to_user_prog(s32);
}

static s32 dbg_read_mem(void *address, void *buf, size_t size) {
    u64 pid = (u64)(u32)sysProcessGetPid();
    lv2syscall4(LV2_SC_DBG_READ_MEM, pid,
                (u64)(uintptr_t)address, (u64)size, (u64)(uintptr_t)buf);
    return_to_user_prog(s32);
}

/*
 * 读回校验：两条读路径都试，任一命中即算写入成功。
 * （避免"写用 PS3MAPI 成功、但 200 不可用"这种组合被误判成失败。）
 */
static int readback_matches(void *address, const void *data, size_t size) {
    const uint8_t *cur = (const uint8_t *)(uintptr_t)address;
    uint8_t native_buf[64];
    uint8_t api_buf[64];
    size_t n = size > sizeof(native_buf) ? sizeof(native_buf) : size;
    int nonzero = 0, match = 0;

    /*
     * 直接读最可信：目标页在 vsh 进程里本来就只禁写不禁读（R X 段），
     * 我们读到的就是执行线程接下来会取到的字节，而且不依赖任何 syscall，
     * 所以它排在两条读 syscall 之前。
     */
    if (memcmp(cur, data, n) == 0) return 0;

    memset(native_buf, 0, sizeof(native_buf));
    if (native_read_mem(address, native_buf, n) == 0 &&
        memcmp(native_buf, data, n) == 0) {
        return 0;
    }
    memset(native_buf, 0, sizeof(native_buf));
    if (dbg_read_mem(address, native_buf, n) == 0 &&
        memcmp(native_buf, data, n) == 0) {
        return 0;
    }
    if (ps3mapi_available()) {
        memset(api_buf, 0, sizeof(api_buf));
        if (ps3mapi_read_mem(address, api_buf, n) == 0 &&
            memcmp(api_buf, data, n) == 0) {
            return 0;
        }
    }
    /* 诊断：区分"完全没写进去"(全 0/全 FF) 与"写了但内容错"（参数序/地址偏差）。
     * 计数取直接读到的那份，它反映的就是内存现状。 */
    for (size_t i = 0; i < n; i++) {
        if (cur[i]) nonzero++;
        if (cur[i] == ((const uint8_t *)data)[i]) match++;
    }
    debug_log(DEBUG_LEVEL_ERROR, "wpm: readback MISMATCH nonzero=%d match=%d/%d",
              nonzero, match, (int)n);
    return -1;
}

/*
 * 上机自检：第一笔写入花在插件自己的 .text 上。
 *
 * 为什么必须先自检：回滚依赖同一个写原语。如果写不进去却已经把 vsh 的
 * 24 字节改成跳板，那就既跑不起来也退不回去，只能重启。所以顺序只能是
 * "先用自己页证明原语可用 -> 再动 vsh"，自检不过就一个字节都不碰。
 *
 * .text 是 AX 段，与 hook 目标页同类；探针区只在本插件内，写坏了也只是
 * 插件自己出问题，重启即恢复。注意这里不能用普通赋值去"清零"探针区
 * （R X 页上用户态 store 会触发 DSI），只用两档写原语去写它。
 */
__asm__(
    ".pushsection .text,\"ax\",@progbits\n"
    ".balign 16\n"
    "write_probe_canary:\n"
    ".space 32\n"
    ".popsection\n"
);
extern uint32_t write_probe_canary[8];

/*
 * 第二块探针：普通可写数据（.bss）。
 *
 * OPD 劫持的目标是 vsh 的 RW 数据段（描述符），与插件 .text 的 RX 权限
 * 不同：某些 payload 会允许写 RW、静默丢弃 RX 的写入。只用 .text 探针
 * 会把"OPD 完全可用"误判成"没有任何写原语"。非 static 是为了不让编译器
 * 把读回当成常量折叠成 0。
 */
uint32_t write_probe_canary_rw[8] __attribute__((used));

/*
 * PS3MAPI SET_PROC_MEM 的写源缓冲。
 *
 * 实测：直接传 .rodata 里的 static const 指针，syscall8 返回 0 但目标
 * 一个字节都不变；同一地址从 PC 侧（webMAN 的 PS3MAPI 服务端）写却成功。
 * 服务端的源缓冲是普通可写内存，因此这里改用插件 .bss 里的可写缓冲。
 * （不要用 sys_memory_allocate：在 VSH 的 worker 线程里调用会卡住。）
 */
uint32_t write_probe_payload[6] __attribute__((used));

/* 验证通过的档位：0=未知 1=PS3MAPI 2=native201 */
static int write_tier = 0;

/* .text（RX）探针是否可写。OPD 劫持只需要写 vsh 的 RW 段；
 * 只有回退到序言补丁时才需要写 vsh 的 RX 代码页。 */
static int text_write_ok = 0;

/* ghbn 跳板：同样放在自己的 .text（原先是 PROC_PAGE_ALLOCATE 分配的页）。 */
__asm__(
    ".pushsection .text,\"ax\",@progbits\n"
    ".balign 16\n"
    "ghbn_trampoline_area:\n"
    ".space 64\n"
    ".popsection\n"
);
extern uint32_t ghbn_trampoline_area[16];


static int write_primitive_self_test(void) {
    static const uint32_t pat_api[6] = {
        0x11223344u, 0x55667788u, 0x99AABBCCu,
        0xDDEEFF00u, 0x0BADF00Du, 0xC0FFEE11u
    };
    static const uint32_t pat_native[6] = {
        0xCAFEBABEu, 0xDEADBEEFu, 0x1234ABCDu,
        0x5678EF01u, 0x0F1E2D3Cu, 0xA5A5A5A5u
    };
    int api_text_ok = 0, api_rw_ok = 0;
    int native_text_ok = 0, native_rw_ok = 0;

    /* 写源放在插件 .bss 的可写缓冲里（普通 RW 页，不调用内存分配） */
    uint32_t *src = write_probe_payload;
    memcpy(src, pat_api, sizeof(pat_api));
    __asm__ __volatile__("sync" : : : "memory");

    debug_log(DEBUG_LEVEL_INFO, "probe: pid=0x%x rw_canary=0x%x src=0x%x",
              (u32)sysProcessGetPid(),
              (u32)(uintptr_t)write_probe_canary_rw,
              (u32)(uintptr_t)src);

    /*
     * 先验 RW（.bss）：OPD 劫持实际写的就是 vsh 的 RW 段。
     * L5 探针只做这一项，并且完全跳过 RX（.text）——上一版整包在
     * text 探针前后卡死 XMB，需要单独隔离。
     */
    if (ps3mapi_available()) {
        debug_trace("probe A rw begin");
        s32 rc_rw = ps3mapi_write_mem(write_probe_canary_rw,
                                      (const void *)src,
                                      sizeof(pat_api));
        api_rw_ok = (readback_matches(write_probe_canary_rw, pat_api,
                                      sizeof(pat_api)) == 0);
        debug_trace("probe A rw end");
        debug_log(DEBUG_LEVEL_INFO, "probe A ps3mapi rw rc=0x%x %s",
                  (u32)rc_rw, api_rw_ok ? "OK" : "MISMATCH");

#if PS3_PROBE_LEVEL != 5
        debug_trace("probe A text begin");
        s32 rc_text = ps3mapi_write_mem(write_probe_canary,
                                        (const void *)src,
                                        sizeof(pat_api));
        api_text_ok = (readback_matches(write_probe_canary, pat_api,
                                        sizeof(pat_api)) == 0);
        debug_trace("probe A text end");
        debug_log(DEBUG_LEVEL_INFO, "probe A ps3mapi text rc=0x%x %s",
                  (u32)rc_text, api_text_ok ? "OK" : "MISMATCH");
#endif
    } else {
        debug_trace("probe A skipped: no PS3MAPI");
    }

    /* B 档：原生 201，同样先 RW */
    {
        if (src) {
            memcpy(src, pat_native, sizeof(pat_native));
            __asm__ __volatile__("sync" : : : "memory");
        }
        debug_trace("probe B rw begin");
        s32 rc_rw = native_write_mem(write_probe_canary_rw,
                                     (const void *)src,
                                     sizeof(pat_native));
        native_rw_ok = (readback_matches(write_probe_canary_rw, pat_native,
                                         sizeof(pat_native)) == 0);
        debug_trace("probe B rw end");
        debug_log(DEBUG_LEVEL_INFO, "probe B native201 rw rc=0x%x %s",
                  (u32)rc_rw, native_rw_ok ? "OK" : "MISMATCH");

#if PS3_PROBE_LEVEL != 5
        debug_trace("probe B text begin");
        s32 rc_text = native_write_mem(write_probe_canary,
                                       (const void *)src,
                                       sizeof(pat_native));
        native_text_ok = (readback_matches(write_probe_canary, pat_native,
                                           sizeof(pat_native)) == 0);
        debug_trace("probe B text end");
        debug_log(DEBUG_LEVEL_INFO, "probe B native201 text rc=0x%x %s",
                  (u32)rc_text, native_text_ok ? "OK" : "MISMATCH");
#endif
    }

    /* OPD 路线优先：以 RW 探针为准 */
    if (api_rw_ok)          write_tier = 1;
    else if (native_rw_ok)  write_tier = 2;

    text_write_ok = (api_text_ok || native_text_ok);

    /* RW 都写不进但 RX 可写：仍可走 .text 回退补丁 */
    if (write_tier == 0 && text_write_ok)
        write_tier = api_text_ok ? 1 : 2;

    if (write_tier == 0) {
        debug_trace("probe: NO working write primitive -- refuse to touch vsh");
        return -1;
    }
    debug_log(DEBUG_LEVEL_INFO, "probe: write tier=%d (%s) text=%s",
              write_tier, write_tier == 1 ? "ps3mapi" : "native201",
              text_write_ok ? "yes" : "no");
    return 0;
}


/*
 * 写内存：三档依次尝试，逐档读回校验，谁成功用谁。
 *
 *   1) LV2 debug 905      —— 部分 CFW 允许，被拒时返回 0x80010003；
 *   2) PS3MAPI SET_PROC_MEM —— 不做 core 版本预检：webMAN/HEN 的 sc8
 *      处理器可能比本插件晚就绪，核心版本探测会拿到 0，直接试写 + 读回
 *      才是唯一可信判据（写失败只是一次无副作用的 syscall）；
 *   3) 原生 syscall 201   —— 不依赖任何 payload，自进程由 LV2 放行。
 *
 * 三档全失败返回 -1，调用方不得再动补丁。
 */
static int write_process_memory(void *address, const void *data, size_t size) {
    s32 rc;

    if (!address || !data) return -1;
    if (size == 0) return 0;

    rc = dbg_write_mem(address, data, size);
    if (readback_matches(address, data, size) == 0) {
        write_tier = 3;
        debug_log(DEBUG_LEVEL_VERBOSE, "wpm: OK via debug905 rc=0x%x", (u32)rc);
        flush_instruction_cache(address, size);
        return 0;
    }
    debug_log(DEBUG_LEVEL_VERBOSE, "wpm: debug905 ineffective rc=0x%x", (u32)rc);

    /*
     * PS3MAPI 只在 core 版本探测通过时尝试：实测本机 nonCobra webMAN 没有
     * 0x7777 处理器，开机期反复调用会让整机卡死，因此未探测到就整档跳过。
     */
    if (ps3mapi_available()) {
        rc = ps3mapi_write_mem(address, data, size);
        if (readback_matches(address, data, size) == 0) {
            write_tier = 1;
            debug_log(DEBUG_LEVEL_VERBOSE, "wpm: OK via ps3mapi rc=0x%x", (u32)rc);
            flush_instruction_cache(address, size);
            return 0;
        }
        debug_log(DEBUG_LEVEL_VERBOSE, "wpm: ps3mapi ineffective rc=0x%x",
                  (u32)rc);
    }

    rc = native_write_mem(address, data, size);
    if (readback_matches(address, data, size) == 0) {
        write_tier = 2;
        debug_log(DEBUG_LEVEL_VERBOSE, "wpm: OK via native201 rc=0x%x", (u32)rc);
        flush_instruction_cache(address, size);
        return 0;
    }
    debug_log(DEBUG_LEVEL_ERROR, "wpm: native201 ineffective rc=0x%x pid=0x%x",
              (u32)rc, (u32)sysProcessGetPid());

    debug_trace("wpm: FAILED on all tiers");
    return -1;
}

/*
 * 对外暴露的写原语。数据补丁（amg_patch.c）只需要写 x3_amgsdk 的 rodata
 * 和代码常量，不走插件内部的补丁/回滚逻辑，因此直接转发到这里。
 */
int hook_mem_write(void *address, const void *data, size_t size) {
    return write_process_memory(address, data, size);
}

/* 当前生效的写入档位：0=未知 1=PS3MAPI 2=native201 3=debug905 */
int hook_mem_tier(void) {
    return write_tier;
}

/*
 * 打入口补丁时的写入顺序：让"中间态"本身也仍可执行。
 *
 * 这 6 条指令会被活线程随时执行，4 字节写入做不到原子，只能挑一个中间态
 * 不致命的顺序：
 *   打补丁：先写 [1..5]，最后写 [0]。
 *       中间态 = 原 stdu r1,-160(r1) + 我们的 r2/r12/mtctr/bctr；
 *       此时若有线程进来，它能跑通（只是多占一个栈帧）。
 *   回滚：先写回 [0]，再写回 [1..5]。
 *       中间态 = 原 stdu + 原后续指令，等价于"还没打过"。
 * 反过来写会出现"原 stdu 之后接半条跳转"，那才是真会崩的形态。
 */
static int patch_entry_code(void *entry, const uint32_t code[6],
                            const uint32_t *restore) {
    if (!entry) return -1;

    /* 先写 [1..5]，全部落地后再写 [0] */
    for (int i = 1; i < 6; i++) {
        uint32_t *dst = (uint32_t *)entry + i;
        if (write_process_memory(dst, &code[i], sizeof(uint32_t)) < 0) {
            goto fail;
        }
    }
    __asm__ __volatile__("sync" : : : "memory");
    if (write_process_memory(entry, &code[0], sizeof(uint32_t)) < 0) {
        goto fail;
    }
    flush_instruction_cache(entry, 6 * sizeof(uint32_t));
    return 0;

fail:
    /*
     * 半装状态是最危险的：入口前几条已经是跳转、后面还是原指令。
     * 此时先用原值把 [0] 盖回（入口立刻退回原 stdu），再逐条恢复 [1..5]。
     * 恢复本身用的还是同一个原语，可能同样失败——那就只能靠重启，
     * 但无论如何不要停在"入口是半条跳转"的形态上。
     */
    if (restore) {
        (void)write_process_memory(entry, &restore[0], sizeof(uint32_t));
        for (int i = 1; i < 6; i++) {
            (void)write_process_memory((uint32_t *)entry + i, &restore[i],
                                       sizeof(uint32_t));
        }
        flush_instruction_cache(entry, 6 * sizeof(uint32_t));
        debug_trace("patch: partial failure, original words restored");
    }
    return -1;
}

/*
 * 打 OPD 入口补丁：只改描述符的第 0 个字（entry），第 1 个字（toc）保留 vsh 原值。
 * 4 字节对齐写入是原子的，调用方不会读到 entry/toc 不匹配的中间态。
 */
static int patch_opd_entry(uint32_t *opd, uint32_t new_entry, uint32_t *saved) {
    uint32_t cur;

    if (!opd) return -1;
    cur = opd[0];                     /* 同进程直读，描述符一定可读 */
    if (saved) *saved = cur;
    if (cur == new_entry) return 0;

    if (write_process_memory(opd, &new_entry, sizeof(new_entry)) < 0) {
        (void)write_process_memory(opd, &cur, sizeof(cur));
        return -1;
    }
    __asm__ __volatile__("sync" : : : "memory");
    return 0;
}

/*
 * 安装 OPD 跳板：写入 target/toc → 自检跳板立即数 → 原子改 OPD[0]。
 */
static int stub_immediates_ok(const uint32_t *stub,
                              const uint32_t *toc_word,
                              const uint32_t *target_word) {
    uint32_t toc = (uint32_t)(uintptr_t)toc_word;
    uint32_t tgt = (uint32_t)(uintptr_t)target_word;

    return ((stub[4] & 0xFFFFu) == (((toc + 0x8000u) >> 16) & 0xFFFFu) &&
            (stub[5] & 0xFFFFu) == (toc & 0xFFFFu) &&
            (stub[6] & 0xFFFFu) == (((tgt + 0x8000u) >> 16) & 0xFFFFu) &&
            (stub[7] & 0xFFFFu) == (tgt & 0xFFFFu) &&
            stub[8] == 0x7D8903A6u &&   /* mtctr r12 */
            stub[9] == 0x4E800421u &&   /* bctrl */
            stub[10] == 0xE8410018u &&  /* ld r2,24(r1) */
            stub[14] == 0x4E800020u);   /* blr */
}

static int install_opd_stub(uint32_t *opd, uint32_t *stub,
                            uint32_t target, uint32_t toc,
                            uint32_t *target_word, uint32_t *toc_word,
                            uint32_t *saved) {
    *target_word = target;
    *toc_word = toc;
    __asm__ __volatile__("sync" : : : "memory");

    if (!stub_immediates_ok(stub, toc_word, target_word)) {
        debug_trace("hook: OPD stub relocation self-check FAILED");
        return -1;
    }
    return patch_opd_entry(opd, (uint32_t)(uintptr_t)stub, saved);
}

/* ------------------------------------------------------------------ */
/* Hook安装/卸载                                                          */
/* ------------------------------------------------------------------ */

/*
 * 安装hook
 */
/*
 * 运行状态快照（诊断用）：一次日志里打全 hook 安装状态、DNS 重定向 IP、
 * 当前 discid、元数据/封面缓存。tag 区分启动与查询时机。DNS IP 是网络
 * 字节序（network byte order），按字节拆开打印成人可读的点分十进制。
 */
void hook_net_log_status(const char *tag) {
    const unsigned char *ipb = (const unsigned char *)&dns_redirect_ip;
    debug_log(DEBUG_LEVEL_INFO,
              "=== status[%s]: hooks recv=%s send=%s mode=%s dns=%s, dns_ip=%u.%u.%u.%u, "
              "discid=%s, toc=%s, mb_cache=%d/%d, cover_cache=%s ===",
              tag ? tag : "?",
              original_recv_entry ? "OK" : "FAIL",
              original_send_entry ? "OK" : "FAIL",
              (recv_hook_via_opd || send_hook_via_opd) ? "opd"
                  : ((original_recv_entry || original_send_entry) ? "text" : "-"),
              dns_hook_active ? (ghbn_hook_via_opd ? "opd" : "text") : "FAIL",
              ipb[0], ipb[1], ipb[2], ipb[3],
              current_discid[0] ? current_discid : "(none)",
              current_toc[0] ? current_toc : "(none)",
              mb_cache_count(), CACHE_SIZE,
              cached_cover_len > 0 ? "yes" : "no");
}

/*
 * 校验 hook 目标确实是预期的 net 系统调用包装。
 *
 * 4.91 OFW 里 recv/send 的实体是 libnet 的两个薄包装（不是 direct stub）：
 *   recv(s,buf,len,flags) -> extsw/clrldi 归一化参数 -> li r11,707 -> sc
 *   send(s,buf,len,flags) -> 同上                       -> li r11,710 -> sc
 * 707 = sys_net_bnet_recvfrom、710 = sys_net_bnet_sendto；第 5/6 参数
 * （sockaddr/addrlen）固定为 0，这正是 BSD recv()/send() 的语义。
 *
 * 因此目标函数体内必然出现 "li r11,imm" 紧接 "sc" 的序列。若解析出的
 * 入口里找不到这个序列、或号码对不上，说明导出台账与本固件不符——此时
 * 绝不能打补丁：跳到错误的函数体会直接带崩 VSH。故只跳过、不改内存。
 */
#define SYS_NET_RECVFROM_4_91  707   /* 0x2C3 */
#define SYS_NET_SENDTO_4_91    710   /* 0x2C6 */
#define NET_WRAPPER_SCAN_WORDS  64   /* 0x1d674 起 sc 在第 39 个字，留余量 */

static int detect_net_syscall(const uint32_t *code, int max_words) {
    if (!code || max_words < 3) return -1;
    for (int i = 0; i + 2 < max_words; i++) {
        /* li r11,imm : opcode 14 / RT=11 / RA=0 */
        if ((code[i] & 0xFFFF0000u) != 0x39600000u) continue;
        /* sc 紧随其后，中间最多允许一条参数整形指令。
         * 4.91 实体是 li r11,N / stw / sc（间隔 1 条），故查 1..2。 */
        for (int k = 1; k <= 2; k++) {
            if (code[i + k] == 0x44000002u) {
                int imm = (int)(code[i] & 0xFFFFu);
                return imm >= 0x8000 ? imm - 0x10000 : imm;
            }
        }
    }
    return -1;
}

/* 打印 "tag=0xNN" 形式的诊断行，避免依赖 snprintf 的格式化开销。 */
static void trace_addr(const char *tag, uint64_t v) {
    char m[96];
    int n = 0;
    while (*tag && n < 40) m[n++] = *tag++;
    const char *p = "0x";
    while (*p) m[n++] = *p++;
    for (int s = 28; s >= 0; s -= 4) {
        unsigned nib = (unsigned)((v >> s) & 0xF);
        m[n++] = nib < 10 ? (char)('0' + nib) : (char)('a' + nib - 10);
    }
    m[n] = 0;
    debug_trace(m);
}

/*
 * 阶段 1 开关：/dev_hdd0/tmp/cdinfo_hook_send_only 存在时只装 send hook。
 *
 * 分阶段上机的理由：send 只做"识别 CDDB/BIN 请求 + 起 worker"，判错最多
 * 少一次预取；recv 一旦判错，XMB 那条线程会在 prefetch_wait 里等最多
 * 12 秒（PREFETCH_MAX_WAIT_MS），表现为可感知的卡顿。所以先用 send-only
 * 证明"补丁真的装上、XMB 活得很好"，再上 recv。删文件即恢复完整安装。
 */
static int hook_send_only = 0;

static int hook_send_only_requested(void) {
    sysFSStat st;

    return (sysFsStat("/dev_hdd0/tmp/cdinfo_hook_send_only", &st) == 0);
}

/*
 * 对照开关：/dev_hdd0/tmp/cdinfo_hook_text_only 存在时跳过 OPD，强制走
 * .text 序言补丁。用于真机 A/B——同一个包，只删建文件就能换装法，
 * 不必重编；两种装法的日志分别以 "(vsh .text untouched)" 和 "(text)" 结尾。
 */
static int hook_text_only_requested(void) {
    sysFSStat st;

    return (sysFsStat("/dev_hdd0/tmp/cdinfo_hook_text_only", &st) == 0);
}

int hook_net_init(void) {
    const FunctionDescriptor *hooked_recv_descriptor =
        (const FunctionDescriptor *)(void *)hooked_recv;
    const FunctionDescriptor *hooked_send_descriptor =
        (const FunctionDescriptor *)(void *)hooked_send;
    uint64_t recv_toc;
    uint64_t send_toc;
    uint32_t recv_hook_jump[6];
    uint32_t send_hook_jump[6];
    int prologue_ok;
    int hook_text_only;

    /* 允许 cleanup 之后重新 init */
    worker_stop = 0;
    respawn_pending = 0;
    worker_running = 0;
    dns_hook_active = 0;
    recv_hook_via_opd = 0;
    send_hook_via_opd = 0;
    recv_opd = NULL;
    send_opd = NULL;
    recv_opd_saved[0] = recv_opd_saved[1] = 0;
    send_opd_saved[0] = send_opd_saved[1] = 0;
    ghbn_hook_via_opd = 0;
    ghbn_opd = NULL;
    ghbn_opd_saved[0] = ghbn_opd_saved[1] = 0;

    debug_trace("hook: enter");

    if (resolve_net_export(netRecv_stub, &original_recv_entry, &recv_toc) < 0 ||
        resolve_net_export(netSend_stub, &original_send_entry, &send_toc) < 0) {
        debug_trace("hook: resolve_net_export FAILED");
        original_recv_entry = NULL;
        original_send_entry = NULL;
        return -1;
    }

    /*
     * 目标自检，两道关：
     *   1) 体内必须分别是 recvfrom(707) / sendto(710) —— 确认打的是对的功能；
     *   2) 入口前 6 条必须逐字等于 net_expected_prologue —— static resume stub
     *      里烧死的就是这 6 条，字节不符就会跳到错位处。
     * 只读不写；任一条不过就拒装，绝不把 VSH 的无关代码换成跳板。
     */
    {
        int recv_sc = detect_net_syscall((const uint32_t *)original_recv_entry,
                                         NET_WRAPPER_SCAN_WORDS);
        int send_sc = detect_net_syscall((const uint32_t *)original_send_entry,
                                         NET_WRAPPER_SCAN_WORDS);
        trace_addr("hook: target recv sc=", (uint64_t)(uint32_t)recv_sc);
        trace_addr("hook: target send sc=", (uint64_t)(uint32_t)send_sc);
        if (recv_sc != SYS_NET_RECVFROM_4_91 || send_sc != SYS_NET_SENDTO_4_91) {
            /* 常见原因：非 4.91 固件、或 sys_net 导出被其它 payload 换过 */
            debug_trace("hook: target self-check FAILED, refuse to patch");
            original_recv_entry = NULL;
            original_send_entry = NULL;
            return -1;
        }
        /*
         * 序言比对只对"回退到 .text 方案"有意义：那条路会把 6 条原指令
         * 静态重放，字节不符就会跳到错位处。OPD 方案不动代码页，不需要
         * 这份序言，但保留比对结果作为回退前的闸门。
         */
        prologue_ok = (memcmp(original_recv_entry, net_expected_prologue,
                              sizeof(net_expected_prologue)) == 0 &&
                       memcmp(original_send_entry, net_expected_prologue,
                              sizeof(net_expected_prologue)) == 0);
        if (!prologue_ok) {
            debug_trace("hook: prologue MISMATCH (text fallback disabled)");
        }
        debug_trace("hook: target self-check OK (recv=707 send=710)");
    }

    /*
     * 解析 OPD 指针：netRecv_stub 这个 4 字节槽里存的就是导出 OPD 地址。
     * 再核一遍描述符内容与 resolve 的结果一致，避免被其它 payload 换过。
     */
    recv_opd = (uint32_t *)NET_RECV_OPD_ADDR;
    send_opd = (uint32_t *)NET_SEND_OPD_ADDR;
    if (!recv_opd || !send_opd ||
        recv_opd[0] != (uint32_t)(uintptr_t)original_recv_entry ||
        send_opd[0] != (uint32_t)(uintptr_t)original_send_entry) {
        debug_trace("hook: OPD self-check FAILED");
        recv_opd = NULL;
        send_opd = NULL;
        original_recv_entry = NULL;
        original_send_entry = NULL;
        return -1;
    }
    trace_addr("hook: recv opd=", (uint64_t)(uint32_t)(uintptr_t)recv_opd);
    trace_addr("hook: send opd=", (uint64_t)(uint32_t)(uintptr_t)send_opd);

#ifdef PS3DK_SAFE_MODE
    /* 安全模式：解析 + 目标自检完成后即返回，不写任何 VSH 内存。
     * 用于排查 hook 是否导致 XMB 崩溃——若开此模式 XMB 稳定，
     * 则说明问题在写内存/打补丁阶段，而非插件初始化本身。
     * 自检只读代码，仍会打日志（recv/send 的 sc 号），可据此判断
     * 解析出的目标对不对。 */
    debug_trace("hook: SAFE MODE - skip patching (no memory writes)");
    return -1;
#endif

    /*
     * 阶段 0：先用插件自己的 .text 证明写原语可用。
     * 卸载回滚依赖同一个原语，没证明之前绝不动 vsh 的代码页。
     */
    if (write_primitive_self_test() < 0) {
        original_recv_entry = NULL;
        original_send_entry = NULL;
        return -1;
    }

#if PS3_PROBE_LEVEL == 5
    /* L5 只验证 RW 写原语：拿到结果就退出，绝不安装 hook */
    debug_trace("probe L5: RW write probe done, skip patching");
    original_recv_entry = NULL;
    original_send_entry = NULL;
    return -1;
#endif

    hook_send_only = hook_send_only_requested();
    if (hook_send_only) {
        debug_trace("hook: SEND-ONLY mode, recv left untouched");
    }
    {
        sysFSStat st;
        null_hook_mode = (sysFsStat("/dev_hdd0/tmp/cdinfo_null_hook", &st) == 0);
        if (null_hook_mode) {
            debug_trace("hook: NULL-HOOK test mode (call original, return)");
        }
    }
    hook_text_only = hook_text_only_requested();
    debug_trace(hook_text_only ? "hook: TEXT-ONLY forced (OPD skipped)"
                               : "hook: OPD preferred");

    /* 探针：打印解析出的入口地址与 PID，确认后再启用写内存。
     * 只观察、不写；原指令要到构造 trampoline 时才读。 */
    {
        char m[128];
        int n = 0;
        const char *p = "hook: recv_entry=0x";
        while (*p) m[n++] = *p++;
        uint64_t v = (uint64_t)(uintptr_t)original_recv_entry;
        for (int s = 60; s >= 0; s -= 4) {
            unsigned nib = (unsigned)((v >> s) & 0xF);
            m[n++] = nib < 10 ? (char)('0' + nib) : (char)('a' + nib - 10);
        }
        p = " send_entry=0x";
        while (*p) m[n++] = *p++;
        v = (uint64_t)(uintptr_t)original_send_entry;
        for (int s = 60; s >= 0; s -= 4) {
            unsigned nib = (unsigned)((v >> s) & 0xF);
            m[n++] = nib < 10 ? (char)('0' + nib) : (char)('a' + nib - 10);
        }
        m[n] = 0;
        debug_trace(m);
    }
    {
        char m[96];
        int n = 0;
        const char *p = "hook: pid=0x";
        while (*p) m[n++] = *p++;
        uint64_t v = (uint64_t)(u32)sysProcessGetPid();
        for (int s = 28; s >= 0; s -= 4) {
            unsigned nib = (unsigned)((v >> s) & 0xF);
            m[n++] = nib < 10 ? (char)('0' + nib) : (char)('a' + nib - 10);
        }
        m[n] = 0;
        debug_trace(m);
    }
    debug_trace("hook: addresses OK, proceed to patch");
    /* PSL1GHT 下这几个描述符是 32 位值；PS3DK gcc16 里符号地址可能是
     * 64 位（高 32 位非零），但 PPC 实际只用低 32 位构造跳转，故只检查非零。 */
    if (!hooked_recv_descriptor->entry || !hooked_recv_descriptor->toc ||
        !hooked_send_descriptor->entry || !hooked_send_descriptor->toc) {
        debug_trace("hook: hooked descriptor invalid");
        original_recv_entry = NULL;
        original_send_entry = NULL;
        return -1;
    }

    /* ===== Hook recv ===== */
    debug_trace("hook: stage recv");

    /* 两种装法共用下面这些前提：
     *
     * A) OPD 劫持（首选）：只改描述符 entry，代码页原封不动，调用原函数
     *    时描述符直接指向 entry，不需要重放序言。
     * B) .text 序言补丁（回退）：覆盖 entry 起 6 条指令（4.91 为
     *    stdu r1,-160(r1) / mflr r0 / std r27..r30），这些指令不引用 PC，
     *    recv_resume 里静态重放语义等价；全 vsh 内也没有 b/bl 落在
     *    [entry, entry+24) 之内，不会跳进被改字节的中间。
     *
     * 两个函数体都依赖 r2（共享助手 0x18aac 开头就是 lwz r9,-28684(r2)），
     * 所以"调用原函数"必须走函数描述符（&recv_trampoline_descriptor）：
     * PPC64 ELFv1 的调用序列会 ld r2 from descriptor+8。不要改成裸函数指针。
     */

    /* 原始指令只用于"回退 .text 方案"时的静态重放与卸载回滚 */
    memcpy(recv_original_instructions, original_recv_entry,
           sizeof(recv_original_instructions));

    if (hook_send_only) {
        /* 没装 recv：相关状态必须一起清掉，否则 status/cleanup 会以为装着 */
        original_recv_entry = NULL;
        recv_trampoline_descriptor.entry = 0;
        recv_trampoline_descriptor.toc = 0;
        recv_resume_target = 0;
        recv_hook_via_opd = 0;
    } else {
        /* 回退用的运行时代码（仅 .text 方案需要；OPD 方案不用跳板） */
        ppc_load_toc_and_jump(recv_hook_jump,
                              (void *)(uintptr_t)hooked_recv_descriptor->entry,
                              hooked_recv_descriptor->toc);

        /*
         * 方案 A（首选）：直接把 OPD 描述符改成 {hooked_recv, 插件 TOC}。
         * 调用方按 ELFv1 从 OPD[1] 取 r2，因此 entry 和 toc 必须一起更新；
         * 只改 entry 会让 hooked_recv 用 vsh 的 TOC 访问插件全局，必崩。
         */
        recv_trampoline_descriptor.entry = (uint32_t)(uintptr_t)original_recv_entry;
        recv_trampoline_descriptor.toc = (uint32_t)recv_toc;
        recv_resume_target = 0;
        __asm__ __volatile__("sync" : : : "memory");

        if (!hook_text_only &&
            install_opd_stub(recv_opd, opd_jump_recv,
                             hooked_recv_descriptor->entry,
                             hooked_recv_descriptor->toc,
                             &opd_recv_target, &opd_recv_toc,
                             &recv_opd_saved[0]) == 0) {
            recv_hook_via_opd = 1;
            debug_trace("hook: recv via OPD (vsh .text untouched)");
        } else {
            /* 方案 B：回退 .text 序言补丁（需要序言逐字匹配 + RX 可写） */
            if (!prologue_ok || !text_write_ok) {
                debug_trace("hook: OPD write failed and no text fallback");
                original_recv_entry = NULL;
                original_send_entry = NULL;
                return -1;
            }
            debug_trace("hook: OPD write failed, fallback to .text prologue");
            recv_resume_target = (uint32_t)(uintptr_t)original_recv_entry +
                                 (uint32_t)sizeof(recv_original_instructions);
            recv_trampoline_descriptor.entry = (uint32_t)(uintptr_t)recv_resume;
            recv_trampoline_descriptor.toc = recv_toc;
            __asm__ __volatile__("sync" : : : "memory");
            if (patch_entry_code(original_recv_entry, recv_hook_jump,
                                 recv_original_instructions) < 0) {
                original_recv_entry = NULL;
                original_send_entry = NULL;
                return -1;
            }
            debug_trace("hook: recv entry patched (text)");
        }
    }

    /* ===== Hook send ===== */
    debug_trace("hook: stage send");

    memcpy(send_original_instructions, original_send_entry,
           sizeof(send_original_instructions));
    ppc_load_toc_and_jump(send_hook_jump,
                          (void *)(uintptr_t)hooked_send_descriptor->entry,
                          hooked_send_descriptor->toc);

    /* 与 recv 同样的策略：先 OPD，失败再回退 .text */
    send_trampoline_descriptor.entry = (uint32_t)(uintptr_t)original_send_entry;
    send_trampoline_descriptor.toc = (uint32_t)send_toc;
    send_resume_target = 0;
    __asm__ __volatile__("sync" : : : "memory");

    /* 安全探针：用无效 fd 走一遍"经描述符调原函数"，期望返回 -1。
     * 不建立连接、不发送数据；如果这里就崩，说明描述符/TOC 不对，先别装 hook。 */
    {
        char dummy = 0;
        ssize_t trc = ((send_func_t)&send_trampoline_descriptor)(-1, &dummy, 1, 0);
        debug_log(DEBUG_LEVEL_INFO, "probe: trampoline send rc=%d", (int)trc);
    }

    if (!hook_text_only &&
        install_opd_stub(send_opd, opd_jump_send,
                         hooked_send_descriptor->entry,
                         hooked_send_descriptor->toc,
                         &opd_send_target, &opd_send_toc,
                         &send_opd_saved[0]) == 0) {
        send_hook_via_opd = 1;
        debug_trace("hook: send via OPD (vsh .text untouched)");
    } else {
        int send_text_ok = 0;
        if (prologue_ok && text_write_ok) {
            debug_trace("hook: OPD send write failed, fallback to .text");
            send_resume_target = (uint32_t)(uintptr_t)original_send_entry +
                                 (uint32_t)sizeof(send_original_instructions);
            send_trampoline_descriptor.entry = (uint32_t)(uintptr_t)send_resume;
            send_trampoline_descriptor.toc = (uint32_t)send_toc;
            __asm__ __volatile__("sync" : : : "memory");
            send_text_ok = (patch_entry_code(original_send_entry, send_hook_jump,
                                             send_original_instructions) == 0);
        }
        if (!send_text_ok) {
            /* 回滚已装上的 recv（按它实际使用的方式还原），并把两侧
             * trampoline 状态一并还原，不要留下半装状态 */
            if (original_recv_entry) {
                if (recv_hook_via_opd) {
                    (void)write_process_memory(recv_opd, recv_opd_saved,
                                               sizeof(recv_opd_saved));
                    recv_hook_via_opd = 0;
                } else {
                    (void)patch_entry_code(original_recv_entry,
                                           recv_original_instructions, NULL);
                }
            }
            original_recv_entry = NULL;
            original_send_entry = NULL;
            recv_trampoline_descriptor.entry = 0;
            recv_trampoline_descriptor.toc = 0;
            send_trampoline_descriptor.entry = 0;
            send_trampoline_descriptor.toc = 0;
            recv_resume_target = 0;
            send_resume_target = 0;
            debug_trace("hook: send patch FAILED, recv rolled back");
            return -1;
        }
        debug_trace("hook: send entry patched (text)");
    }

    /* ===== Hook gethostbyname（DNS 重定向，封面链路必需；失败可降级） ===== */
    {
        const FunctionDescriptor *hooked_ghbn_descriptor =
            (const FunctionDescriptor *)(void *)hooked_gethostbyname;
        uint64_t ghbn_toc;
        uint32_t ghbn_hook_jump[6];
        uint32_t ghbn_trampoline_code[10];
        int ghbn_ok = 0;

        dns_redirect_hostent_init();

        /* 诊断开关：只验证 send/recv 时跳过 ghbn hook，便于隔离崩溃源。
         * ghbn 块是 hook_net_init 的最后一段，这里直接 return 0 即可。 */
        {
            sysFSStat st;
            if (sysFsStat("/dev_hdd0/tmp/cdinfo_no_ghbn", &st) == 0) {
                debug_trace("hook: ghbn skipped by switch");
                debug_log(DEBUG_LEVEL_INFO, "DNS hook skipped by switch");
                return 0;
            }
        }

        if (resolve_net_export(netGetHostByName_stub,
                               &original_ghbn_entry, &ghbn_toc) == 0 &&
            hooked_ghbn_descriptor->entry &&
            hooked_ghbn_descriptor->toc &&
            ((uintptr_t)original_ghbn_entry & 3) == 0) {
            ghbn_opd = (uint32_t *)NET_GHBN_OPD_ADDR;

            ppc_load_toc_and_jump(ghbn_hook_jump,
                                  (void *)(uintptr_t)hooked_ghbn_descriptor->entry,
                                  hooked_ghbn_descriptor->toc);

            /* 同 recv/send：描述符先指向真实入口，再改 OPD */
            ghbn_trampoline_descriptor.entry =
                (uint32_t)(uintptr_t)original_ghbn_entry;
            ghbn_trampoline_descriptor.toc = (uint32_t)ghbn_toc;
            
            __asm__ __volatile__("sync" : : : "memory");


            if (!hook_text_only && ghbn_opd &&
                ghbn_opd[0] == (uint32_t)(uintptr_t)original_ghbn_entry &&
                install_opd_stub(ghbn_opd, opd_jump_ghbn,
                                 hooked_ghbn_descriptor->entry,
                                 hooked_ghbn_descriptor->toc,
                                 &opd_ghbn_target, &opd_ghbn_toc,
                                 &ghbn_opd_saved[0]) == 0) {
                ghbn_hook_via_opd = 1;
                ghbn_ok = 1;
                debug_trace("hook: ghbn via OPD (vsh .text untouched)");
            } else if (text_write_ok && ghbn_prologue_replayable(
                           (const uint32_t *)original_ghbn_entry)) {
                /*
                 * 回退：目标不是 syscall 包装、序言只能在运行时读，
                 * 把 6 条原指令搬到插件自己的 .text（AX）跳板区再重放。
                 */
                memcpy(ghbn_original_instructions, original_ghbn_entry,
                       sizeof(ghbn_original_instructions));
                memcpy(ghbn_trampoline_code, ghbn_original_instructions,
                       sizeof(ghbn_original_instructions));
                ppc_load_and_jump(&ghbn_trampoline_code[6],
                                  (char *)original_ghbn_entry +
                                  sizeof(ghbn_original_instructions));
                if (write_process_memory(ghbn_trampoline_area,
                                         ghbn_trampoline_code,
                                         sizeof(ghbn_trampoline_code)) == 0) {
                    ghbn_trampoline_ptr = ghbn_trampoline_area;
                    ghbn_trampoline_descriptor.entry =
                        (uint32_t)(uintptr_t)ghbn_trampoline_ptr;
                    ghbn_trampoline_descriptor.toc = (uint32_t)ghbn_toc;
                    __asm__ __volatile__("sync" : : : "memory");
                    if (patch_entry_code(original_ghbn_entry, ghbn_hook_jump,
                                         ghbn_original_instructions) == 0) {
                        ghbn_ok = 1;
                        debug_trace("hook: ghbn entry patched (text)");
                    }
                } else {
                    debug_trace("hook: ghbn trampoline write FAILED");
                }
            } else {
                /* 序言不可重放：把 6 个字打出来，方便对照真机 dump。
                 * 拒装只降级封面链路，不影响 CD 信息本体。 */
                const uint32_t *w = (const uint32_t *)original_ghbn_entry;
                char m[160];
                int n = 0;
                const char *pre = "ghbn prologue refuse: ";
                while (*pre >= ' ' && *pre <= '~') m[n++] = *pre++;
                for (int i = 0; i < 6 && n < 140; i++) {
                    n += hex_u32(&m[n], w[i]);
                    m[n++] = ' ';
                }
                m[n] = 0;
                debug_trace(m);
            }

            if (ghbn_ok) {
                dns_hook_active = 1;
                debug_log(DEBUG_LEVEL_INFO, "DNS hook installed");
            } else {
                original_ghbn_entry = NULL;
            }
        } else {
            original_ghbn_entry = NULL;
        }
        if (!dns_hook_active) {
            debug_log(DEBUG_LEVEL_ERROR, "DNS hook failed, cover disabled");
        }
    }

    return 0;
}

/*
 * 卸载hook
 */
void hook_net_cleanup(void) {
    /*
     * 卸载必须和安装严格反序：ghbn -> send -> recv。
     * 反过来（先摘 recv）会让仍在跑的 send hook 在 recv 已恢复后
     * 还能触发一次预取，产生一个没有读者、只往共享缓冲里写的 worker。
     */

    /* 1. 先让 worker 收手，再动代码和状态 */
    worker_stop = 1;
    respawn_pending = 0;
    for (int waited = 0; worker_running && waited < 3000; waited += 20) {
        lv2syscall1(141, 20 * 1000);   /* sys_timer_usleep */
    }
    if (worker_running) {
        /* 卡在 DNS/TLS/HTTP 里超时时间内出不来：这里无法强杀，
         * 只能记录。模块卸载由 loader 负责，调用方应避免在这种情况下卸载。 */
        debug_log(DEBUG_LEVEL_ERROR,
                  "Cleanup: prefetch worker still running, unload unsafe");
    }
    worker_running = 0;

    /* 2. 恢复 gethostbyname（按实际装法：OPD 写回原 entry，或写回原指令） */
    if (original_ghbn_entry) {
        if (ghbn_hook_via_opd) {
            (void)patch_opd_entry(ghbn_opd, ghbn_opd_saved[0], NULL);
        } else {
            (void)patch_entry_code(original_ghbn_entry,
                                   ghbn_original_instructions, NULL);
        }
        ghbn_hook_via_opd = 0;
        original_ghbn_entry = NULL;
    }
    ghbn_opd = NULL;
    ghbn_opd_saved[0] = ghbn_opd_saved[1] = 0;
    dns_hook_active = 0;
    ghbn_trampoline_ptr = NULL;
    ghbn_trampoline_descriptor.entry = 0;
    ghbn_trampoline_descriptor.toc = 0;
    

    /* 3. 恢复 send */
    if (original_send_entry) {
        if (send_hook_via_opd) {
            (void)patch_opd_entry(send_opd, send_opd_saved[0], NULL);
        } else {
            (void)patch_entry_code(original_send_entry, send_original_instructions, NULL);
        }
        send_hook_via_opd = 0;
        original_send_entry = NULL;
    }

    /* 4. 恢复 recv */
    if (original_recv_entry) {
        if (recv_hook_via_opd) {
            (void)patch_opd_entry(recv_opd, recv_opd_saved[0], NULL);
        } else {
            (void)patch_entry_code(original_recv_entry, recv_original_instructions, NULL);
        }
        recv_hook_via_opd = 0;
        original_recv_entry = NULL;
    }
    recv_opd = NULL;
    send_opd = NULL;
    recv_opd_saved[0] = recv_opd_saved[1] = 0;
    send_opd_saved[0] = send_opd_saved[1] = 0;
    recv_trampoline_descriptor.entry = 0;
    recv_trampoline_descriptor.toc = 0;
    send_trampoline_descriptor.entry = 0;
    send_trampoline_descriptor.toc = 0;
    recv_resume_target = 0;
    send_resume_target = 0;

    disc_state_lock();
    discid_loaded = 0;
    current_cddb_socket = -1;
    memset(current_discid, 0, sizeof(current_discid));
    memset(current_toc, 0, sizeof(current_toc));
    disc_state_unlock();

    /* AMG 封面链路状态复位 */
    amg_phase = AMG_PHASE_IDLE;
    amg_resp_len = 0;
    amg_resp_off = 0;
    __sync_lock_test_and_set(&amg_stream_fd, -1);
    cddb_resp_len = 0;
    cddb_resp_off = 0;
    cddb_resp_sock = -1;
    for (int i = 0; i < AMG_FD_MAX; i++) {
        amg_fd_state[i].pending = 0;
        amg_fd_state[i].pending_us = 0;
    }
    cover_state = 0;
    cover_len = 0;
    dns_redirect_ip = 0;

    /* 作废任何未消费的预取结果（worker 若在跑，其结果会因序号不匹配被丢弃） */
    query_seq++;
    prepared_state = 0;
    prepared_len = 0;
    respawn_pending = 0;
}
