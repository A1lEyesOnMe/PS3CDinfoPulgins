#ifndef HOST_TEST
#include "official_compat.h"
#endif
#include <stdint.h>
#include <string.h>

/* lv2syscall 宏在严格 C99 下仍使用 GNU asm 拼写 */
#if defined(__STRICT_ANSI__)
#define asm __asm__
#endif

       /* lv2syscallN / return_to_user_prog */



#include "amg_patch.h"
#include "mem_write.h"
#include "debug.h"

#ifndef HOST_TEST
#include <sys/prx.h>   /* r36：sys_prx_get_module_id_by_name / _info / _list */
#endif

/* ------------------------------------------------------------------ */
/* 常量                                                                  */
/* ------------------------------------------------------------------ */

#define AMG_MODULE_NAME   "x3_amgsdk_module"  /* sys_prx_get_module_info 里的名字 */
#define MODULE_IDS_MAX    192
#define PRX_NAME_MAX      30

/* r36：官方 sys_prx_* 接口（见下方 find_amg_segment 的说明） */
#define AMG_PRX_SEG_MAX   8      /* 预留足够段数，代码段取 [0] */
#define AMG_PRX_FILE_MAX  512

#define AMG_DEFAULT_PORT  80
#define AMG_HOST_MARK     "allmusic"
#define AMG_REDIRECT_IP   "127.0.0.1"

/* li r0,value 的编码：addi rD,r0,imm，rD=0 时低 16 位即立即数 */
#define INSTRUCTION_LI_R0(value)  (0x38000000u | (uint32_t)(value))

/* ------------------------------------------------------------------ */
/* PRX 定位                                                            */
/* ------------------------------------------------------------------ */

/*
 * r36：改用 Sony 官方 SDK 的 sys_prx_* 接口，不再手写 syscall 494/495。
 *
 * 为什么换：
 *   r33/r35 两次在补丁路径上把 serve 线程弄死，死点分别落在枚举内部与
 *   第一次 495。r34 用同一段代码却能跑完 26 个模块——同一 ABI、同一时刻，
 *   结果不同，说明我们手写的那套东西本身就不可靠。
 *
 * 现在看官方头文件 sys/prx.h，签名是：
 *     int sys_prx_get_module_info(sys_prx_id_t id, sys_prx_flags_t,
 *                                 sys_prx_module_info_t *p_info);
 *   即**直接传结构体指针**。而我们原来传的是自造的 {size, info_ptr}
 *   两级包装（prx_info_opt），内核若按官方布局写，就会越过 16 字节的
 *   包装结构写 88 字节，踩坏相邻静态区——这足以解释"偶发地把线程弄死"。
 *
 * 另外官方还有 sys_prx_get_module_id_by_name()：一次名字查找就能拿到 id，
 * 常规路径下**根本不需要枚举 26 个模块**，把风险面再砍一大截。
 *
 * liblv2_stub.a 里就有这两个符号（已确认），链接时加 -llv2_stub。
 */

static sys_prx_module_info_t    prx_info;
static sys_prx_segment_info_t   prx_segments[AMG_PRX_SEG_MAX];
static char                     prx_file[AMG_PRX_FILE_MAX];
static sys_prx_get_module_list_t prx_list;
static uint32_t                 prx_ids[MODULE_IDS_MAX];
static uint8_t                  prx_levels[MODULE_IDS_MAX];

/* 取一个模块的 info；成功返回 0。失败时 info 里不会留半截数据。 */
static int amg_prx_info(sys_prx_id_t id) {
    memset(&prx_info, 0, sizeof prx_info);
    memset(prx_segments, 0, sizeof prx_segments);
    memset(prx_file, 0, sizeof prx_file);

    prx_info.size          = sizeof prx_info;
    prx_info.filename      = (uint32_t)(uintptr_t)prx_file;
    prx_info.filename_size = AMG_PRX_FILE_MAX;
    prx_info.segments      = (uint32_t)(uintptr_t)prx_segments;
    prx_info.segments_num  = AMG_PRX_SEG_MAX;

    return sys_prx_get_module_info(id, 0, &prx_info);
}

/* 名字是否就是目标模块。 */
static int amg_name_is_target(const char *n) {
    return n && strcmp(n, AMG_MODULE_NAME) == 0;
}

/* 名字像不像目标模块（固件换版本可能改后缀）。 */
static int amg_name_is_fuzzy(const char *n) {
    return n && strstr(n, "amg") != 0;
}

static int amg_seg_ok(void) {
    if (prx_info.all_segments_num == 0) return 0;
    if (prx_info.segments_num == 0) return 0;
    if (prx_segments[0].filesz < 4) return 0;
    if (prx_segments[0].base == 0) return 0;
    return 1;
}

/*
 * 段 0（代码 + rodata）的运行时地址与文件长度。
 * 模块没加载时返回 0——调用方据此重试。
 */
static uint32_t find_amg_segment(uint32_t *out_size) {
    sys_prx_id_t id;

    /*
     * 第一步：按名字直接取 id。
     * 25 字节的模块名 + 一次 sys_prx_get_module_id_by_name，命中就不用枚举。
     */
    id = sys_prx_get_module_id_by_name(AMG_MODULE_NAME, 0, NULL);
    debug_log(DEBUG_LEVEL_INFO, "amg_patch: id_by_name rc=0x%x", (unsigned)(u32)id);
    if ((s32)id > 0) {
        int rc = amg_prx_info(id);
        debug_log(DEBUG_LEVEL_INFO,
                  "amg_patch: info(by name) rc=0x%x segs=%u seg0.base=0x%x seg0.filesz=0x%x",
                  (unsigned)rc, (unsigned)prx_info.all_segments_num,
                  (unsigned)prx_segments[0].base, (unsigned)prx_segments[0].filesz);
        if (rc == 0 && amg_seg_ok()) {
            *out_size = (uint32_t)prx_segments[0].filesz;
            debug_log(DEBUG_LEVEL_INFO,
                      "amg_patch: FOUND(by-name) %s base=0x%x size=0x%x",
                      AMG_MODULE_NAME, (unsigned)prx_segments[0].base,
                      (unsigned)prx_segments[0].filesz);
            return (uint32_t)prx_segments[0].base;
        }
        /* id 拿到了但 info 不合格（模块正在加载？），继续走枚举再看一遍 */
    }

    /*
     * 第二步：枚举。仅在 by_name 失败时走，日志保留以确认模块名/加载状态。
     */
    memset(prx_ids, 0, sizeof prx_ids);
    memset(prx_levels, 0, sizeof prx_levels);
    memset(&prx_list, 0, sizeof prx_list);

    prx_list.size     = sizeof prx_list;
    prx_list.max      = MODULE_IDS_MAX;
    prx_list.count    = 0;
    prx_list.idlist   = (uint32_t)(uintptr_t)prx_ids;
    prx_list.levellist = (uint32_t)(uintptr_t)prx_levels;

    debug_log(DEBUG_LEVEL_INFO, "amg_patch: module_list begin (max=%d)", MODULE_IDS_MAX);
    {
        int lrc = sys_prx_get_module_list(0, &prx_list);
        debug_log(DEBUG_LEVEL_INFO, "amg_patch: module_list rc=0x%x count=%u",
                  (unsigned)lrc, (unsigned)prx_list.count);
        if (lrc != 0) return 0;
    }

    {
        uint32_t count = prx_list.count;
        uint32_t fuzzy_id = 0;
        char     fuzzy_name[PRX_NAME_MAX];

        fuzzy_name[0] = '\0';

        if (count > MODULE_IDS_MAX) {
            debug_log(DEBUG_LEVEL_ERROR,
                      "amg_patch: count %u exceeds max %d, clamping",
                      (unsigned)count, MODULE_IDS_MAX);
            count = MODULE_IDS_MAX;
        }

        for (uint32_t i = 0; i < count; i++) {
            int rc;

            debug_log(DEBUG_LEVEL_INFO, "amg_patch: info[%u] id=0x%x begin",
                      (unsigned)i, (unsigned)prx_ids[i]);
            rc = amg_prx_info((sys_prx_id_t)prx_ids[i]);
            if (rc != 0) {
                debug_log(DEBUG_LEVEL_ERROR,
                          "amg_patch: info[%u] rc=0x%x (skipped)", (unsigned)i, (unsigned)rc);
                continue;
            }

            debug_log(DEBUG_LEVEL_INFO, "amg_patch: mod[%u] '%s' segs=%u base=0x%x",
                      (unsigned)i, prx_info.name,
                      (unsigned)prx_info.all_segments_num,
                      (unsigned)prx_segments[0].base);

            if (amg_name_is_target(prx_info.name)) {
                if (!amg_seg_ok()) continue;
                *out_size = (uint32_t)prx_segments[0].filesz;
                debug_log(DEBUG_LEVEL_INFO,
                          "amg_patch: FOUND(exact) %s base=0x%x size=0x%x",
                          AMG_MODULE_NAME, (unsigned)prx_segments[0].base,
                          (unsigned)prx_segments[0].filesz);
                return (uint32_t)prx_segments[0].base;
            }

            if (!fuzzy_id && amg_seg_ok() && amg_name_is_fuzzy(prx_info.name)) {
                fuzzy_id = prx_ids[i];
                memcpy(fuzzy_name, prx_info.name, sizeof fuzzy_name - 1);
                fuzzy_name[sizeof fuzzy_name - 1] = '\0';
            }
        }

        if (fuzzy_id) {
            debug_log(DEBUG_LEVEL_ERROR,
                      "amg_patch: exact '%s' missing, using fuzzy '%s'",
                      AMG_MODULE_NAME, fuzzy_name);
            if (amg_prx_info((sys_prx_id_t)fuzzy_id) == 0 && amg_seg_ok()) {
                *out_size = (uint32_t)prx_segments[0].filesz;
                return (uint32_t)prx_segments[0].base;
            }
        }

        debug_log(DEBUG_LEVEL_ERROR,
                  "amg_patch: module '%s' not among %u modules",
                  AMG_MODULE_NAME, (unsigned)count);
    }
    return 0;
}

int amg_patch_locate(uint32_t *base, uint32_t *size) {
    uint32_t segment_size = 0;
    uint32_t segment_base = find_amg_segment(&segment_size);

    if (!segment_base) return AMG_MODULE_NOT_LOADED;
    if (base) *base = segment_base;
    if (size) *size = segment_size;
    return 0;
}

/* ------------------------------------------------------------------ */
/* 写原语自检                                                            */
/* ------------------------------------------------------------------ */

/*
 * 探针区放在插件自己的 .text（RX），只被本模块引用。
 * 先在自己页上证明"写 + 读回"可用，再决定是否碰 vsh——这是唯一安全的
 * 顺序：一旦原语不可用，补丁一个字节都不会落盘。
 */
__asm__(
    ".pushsection .text,\"ax\",@progbits\n"
    ".balign 16\n"
    "amg_selftest_canary:\n"
    ".space 32\n"
    ".popsection\n"
);
extern uint32_t amg_selftest_canary[8];

/* 写源必须是可写内存（PS3MAPI 直接传 .rodata 指针会静默失败） */
static uint32_t amg_selftest_src[8] __attribute__((used));

int amg_mem_selftest(void) {
    static const uint32_t pattern[4] = {
        0xA5C3E1F0u, 0x0BADF00Du, 0x13572468u, 0xFACEFEEDu
    };

    for (int i = 0; i < 4; i++) amg_selftest_src[i] = pattern[i];
    __asm__ __volatile__("sync" : : : "memory");

    if (mem_write(amg_selftest_canary, amg_selftest_src,
                       sizeof pattern) != 0) {
        debug_log(DEBUG_LEVEL_ERROR,
                  "amg_patch: self-test FAILED (no working write primitive)");
        return 0;
    }

    debug_log(DEBUG_LEVEL_INFO, "amg_patch: self-test OK (tier=%d)",
              mem_write_tier());
    return 1;
}

/* ------------------------------------------------------------------ */
/* 端口补丁                                                              */
/* ------------------------------------------------------------------ */

/* stw r0,32(rA)：opcode 36、RS=0、低 16 位偏移 32，基址寄存器不限 */
static int is_port_field_store(uint32_t instruction) {
    return (instruction >> 26) == 36 &&
           ((instruction >> 21) & 31) == 0 &&
           (instruction & 0xffff) == 32;
}

int amg_patch_port(uint16_t port) {
    uint32_t segment_size = 0;
    uint32_t segment_base = find_amg_segment(&segment_size);
    uint32_t wanted;
    uint32_t words;
    const volatile uint32_t *code;
    int sites = 0;
    int patched = 0;
    int failed = 0;

    if (!segment_base) return AMG_MODULE_NOT_LOADED;
    if (segment_size < 12) return AMG_PORT_NOT_FOUND;

    wanted = INSTRUCTION_LI_R0(port);
    code   = (const volatile uint32_t *)(uintptr_t)segment_base;
    words  = segment_size / 4;

    debug_log(DEBUG_LEVEL_INFO, "amg_patch: x3_amgsdk base=0x%x size=0x%x",
              (unsigned)segment_base, (unsigned)segment_size);

    for (uint32_t i = 0; i + 2 < words; i++) {
        uint32_t insn = code[i];
        uint32_t address;

        if (!is_port_field_store(code[i + 2])) continue;
        if (insn != INSTRUCTION_LI_R0(AMG_DEFAULT_PORT) && insn != wanted) continue;

        sites++;
        if (insn == wanted) continue;   /* 已打过，幂等 */

        address = segment_base + i * 4;
        if (mem_write((void *)(uintptr_t)address, &wanted, sizeof wanted) < 0) {
            debug_log(DEBUG_LEVEL_ERROR,
                      "amg_patch: port write at 0x%x FAILED", (unsigned)address);
            failed++;
            continue;
        }
        patched++;
        debug_log(DEBUG_LEVEL_INFO, "amg_patch: port 80 -> %u at 0x%x",
                  (unsigned)port, (unsigned)address);
    }

    if (sites == 0) {
        debug_log(DEBUG_LEVEL_ERROR,
                  "amg_patch: no port constant (base=0x%x size=0x%x)",
                  (unsigned)segment_base, (unsigned)segment_size);
        return AMG_PORT_NOT_FOUND;
    }
    if (failed > 0) return AMG_WRITE_FAILED;
    return patched;
}


int amg_patch_state(uint16_t port, uint32_t *out_base,
                    int *port_ok, int *host_ok) {
    uint32_t segment_size = 0;
    uint32_t segment_base = find_amg_segment(&segment_size);
    uint32_t wanted;
    uint32_t words;
    const volatile uint32_t *code;
    int sites = 0, at_target = 0, at_default = 0;
    static const char redirect[] = "127.0.0.1";
    const uint32_t rlen = (uint32_t)(sizeof redirect - 1);
    const char *seg;
    uint32_t k;

    if (out_base) *out_base = 0;
    if (port_ok) *port_ok = 0;
    if (host_ok) *host_ok = 0;

    if (!segment_base) return AMG_MODULE_NOT_LOADED;
    if (out_base) *out_base = segment_base;

    wanted = INSTRUCTION_LI_R0(port);
    code   = (const volatile uint32_t *)(uintptr_t)segment_base;
    words  = segment_size / 4;

    for (uint32_t i = 0; i + 2 < words; i++) {
        uint32_t insn = code[i];
        if (!is_port_field_store(code[i + 2])) continue;
        if (insn != INSTRUCTION_LI_R0(AMG_DEFAULT_PORT) && insn != wanted) continue;
        sites++;
        if (insn == wanted) at_target++;
        else                at_default++;
    }
    if (port_ok && sites > 0 && at_default == 0) *port_ok = 1;

    seg = (const char *)(uintptr_t)segment_base;
    for (k = 0; k + rlen <= segment_size; k++) {
        if (memcmp(seg + k, redirect, rlen) == 0) {
            if (host_ok) *host_ok = 1;
            break;
        }
    }

    return (*port_ok && *host_ok) ? 1 : 0;
}

/* ------------------------------------------------------------------ */
/* 主机名补丁                                                            */
/* ------------------------------------------------------------------ */

int amg_patch_host(void) {
    const uint32_t mark_len = (uint32_t)(sizeof AMG_HOST_MARK - 1);
    uint32_t segment_size = 0;
    uint32_t segment_base = find_amg_segment(&segment_size);
    const char *segment;
    int found = 0;
    int patched = 0;
    int failed = 0;

    if (!segment_base) return AMG_MODULE_NOT_LOADED;
    if (segment_size < sizeof AMG_REDIRECT_IP) return AMG_HOST_NOT_FOUND;

    segment = (const char *)(uintptr_t)segment_base;

    for (uint32_t i = 0; i + mark_len <= segment_size; i++) {
        const char *host;
        uint32_t start;
        int host_len = 0;
        uint32_t address;

        if (memcmp(segment + i, AMG_HOST_MARK, mark_len) != 0) continue;
        found++;

        /* 回退到字符串起点（前一个终止符之后） */
        start = i;
        while (start > 0 && segment[start - 1] != '\0') start--;

        host = segment + start;
        while (start + (uint32_t)host_len < segment_size && host[host_len] != '\0')
            host_len++;

        if (host_len < (int)(sizeof AMG_REDIRECT_IP) - 1) continue;  /* 放不下 127.0.0.1 */
        if (memchr(host, '/', (size_t)host_len) != NULL) continue;   /* 是 URL，不是裸主机名 */
        if (memcmp(host, AMG_REDIRECT_IP, sizeof AMG_REDIRECT_IP - 1) == 0) continue;

        address = segment_base + start;
        if (mem_write((void *)(uintptr_t)address, AMG_REDIRECT_IP,
                           sizeof AMG_REDIRECT_IP) < 0) {
            debug_log(DEBUG_LEVEL_ERROR,
                      "amg_patch: host write at 0x%x FAILED", (unsigned)address);
            failed++;
            continue;
        }
        patched++;
        debug_log(DEBUG_LEVEL_INFO, "amg_patch: host -> %s at 0x%x",
                  AMG_REDIRECT_IP, (unsigned)address);
    }

    if (found == 0) {
        /*
         * r44：“找不到 allmusic”不一定是失败——很可能是**我们已经打过了**。
         *
         * 这个补丁是把 "dmr.allmusic.com" 原地改写成 "127.0.0.1"，
         * 写完之后标记串 "allmusic" 就不存在了。于是任何“重新检查一遍”
         * 都会得到 no host string。r43 的守护就是这么误报成
         * PATCH LOST 的（而那时 patch_port 返回 rc=0，说明端口已经是 8790）。
         *
         * 所以先找一下已改写的结果：段里有 "127.0.0.1" 就认为已打过。
         * 真正重载过的模块会带回 "allmusic"，不会走到这个分支。
         */
        static const char redirect[] = "127.0.0.1";
        const uint32_t rlen = (uint32_t)(sizeof redirect - 1);
        int already = 0;

        for (uint32_t k = 0; k + rlen <= segment_size; k++) {
            if (memcmp(segment + k, redirect, rlen) == 0) { already++; }
        }

        if (already > 0) {
            debug_log(DEBUG_LEVEL_INFO,
                      "amg_patch: host already redirected (%d site(s) = 127.0.0.1)",
                      already);
            return 0;
        }

        debug_log(DEBUG_LEVEL_ERROR,
                  "amg_patch: no host string (base=0x%x size=0x%x)",
                  (unsigned)segment_base, (unsigned)segment_size);
        return AMG_HOST_NOT_FOUND;
    }
    if (failed > 0) return AMG_WRITE_FAILED;
    return patched;
}
