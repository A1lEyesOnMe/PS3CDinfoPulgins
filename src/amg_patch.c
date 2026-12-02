#include <stdint.h>
#include <string.h>

/* PSL1GHT 的 syscall 宏在严格 C99 下仍使用 GNU asm 拼写 */
#if defined(__STRICT_ANSI__)
#define asm __asm__
#endif

#include "ps3dk_compat.h"
#include <ppu-lv2.h>
#include <ppu-types.h>

#include "amg_patch.h"
#include "hook_net.h"
#include "debug.h"

/* ------------------------------------------------------------------ */
/* 常量                                                                  */
/* ------------------------------------------------------------------ */

#define AMG_MODULE_NAME   "x3_amgsdk_module"  /* sys_prx_get_module_info 里的名字 */
#define MODULE_IDS_MAX    192
#define PRX_NAME_MAX      30
#define PRX_FILENAME_MAX  512
#define PRX_SEGMENTS_MAX  4

#define AMG_DEFAULT_PORT  80
#define AMG_HOST_MARK     "allmusic"
#define AMG_REDIRECT_IP   "127.0.0.1"

/* li r0,value 的编码：addi rD,r0,imm，rD=0 时低 16 位即立即数 */
#define INSTRUCTION_LI_R0(value)  (0x38000000u | (uint32_t)(value))

/* ------------------------------------------------------------------ */
/* PRX 枚举（自包含布局，不依赖 SDK 结构体 ABI）                          */
/* ------------------------------------------------------------------ */

/*
 * 参考实现（simple-cd-info）在 4.91 上验证过的调用方式：
 *   494 = sys_prx_get_module_list(flags=2, opt)
 *   495 = sys_prx_get_module_info(id, 0, opt)
 * 这里不用 SDK 的 sysPrxModuleList/sysPrxModuleInfo：两者字段宽度随
 * 工具链变化，而内核按 v2 布局（88 字节）无条件写 libent/libstub 四个
 * 字段，直接用本地镜像结构最稳。
 */

typedef struct {
    uint64_t base;
    uint64_t filesz;
    uint64_t memsz;
    uint64_t index;
    uint64_t type;
} PrxSegment;

/* 单线程调用，参数块放静态区，避免 1KB 级的栈占用 */
static struct {
    uint64_t size;
    uint32_t pad, max, count, idlist, unk;
} prx_list_opt;

static uint32_t prx_list_scratch[256];

static struct {
    uint64_t size;
    char     name[PRX_NAME_MAX];
    char     version[2];
    uint32_t modattribute, start_entry, stop_entry, all_segments_num;
    uint32_t filename, filename_size, segments, segments_num;
    uint32_t libent_addr, libent_size, libstub_addr, libstub_size;
} prx_info_blk;

static struct {
    uint64_t size;
    uint32_t info;
    uint32_t pad;
} prx_info_opt;

static char       prx_name[PRX_NAME_MAX];
static char       prx_file[PRX_FILENAME_MAX];
static PrxSegment prx_segments[PRX_SEGMENTS_MAX];

/* 每个 lv2syscall 展开都会声明 p1..p8/scn 并把结果放在 p1，因此一次
 * 调用必须独占一个函数（return_to_user_prog 直接 return p1）。 */
static s32 prx_list_raw(void) {
    lv2syscall2(494, 2, (u64)(uintptr_t)&prx_list_opt);
    return_to_user_prog(s32);
}

static s32 prx_info_raw(s32 id) {
    lv2syscall3(495, (u64)(u32)id, 0, (u64)(uintptr_t)&prx_info_opt);
    return_to_user_prog(s32);
}

static int prx_info_fill(s32 id) {
    memset(&prx_info_opt, 0, sizeof prx_info_opt);
    memset(&prx_info_blk, 0, sizeof prx_info_blk);
    memset(prx_name, 0, sizeof prx_name);
    prx_file[0] = '\0';

    prx_info_opt.size = sizeof prx_info_opt;
    prx_info_opt.info = (uint32_t)(uintptr_t)&prx_info_blk;

    prx_info_blk.size          = sizeof prx_info_blk;
    prx_info_blk.filename      = (uint32_t)(uintptr_t)prx_file;
    prx_info_blk.filename_size = PRX_FILENAME_MAX;
    prx_info_blk.segments      = (uint32_t)(uintptr_t)prx_segments;
    prx_info_blk.segments_num  = PRX_SEGMENTS_MAX;

    if (prx_info_raw(id) < 0) return -1;

    memcpy(prx_name, prx_info_blk.name, PRX_NAME_MAX);
    prx_name[PRX_NAME_MAX - 1] = '\0';
    prx_file[PRX_FILENAME_MAX - 1] = '\0';
    return 0;
}

/*
 * 段 0（代码 + rodata）的运行时地址与文件长度。
 * 模块没加载时返回 0——调用方据此重试。
 */
static uint32_t find_amg_segment(uint32_t *out_size) {
    uint32_t ids[MODULE_IDS_MAX];

    memset(ids, 0, sizeof ids);
    prx_list_opt.size   = sizeof prx_list_opt;
    prx_list_opt.pad    = 0;
    prx_list_opt.max    = MODULE_IDS_MAX;
    prx_list_opt.count  = 0;
    prx_list_opt.idlist = (uint32_t)(uintptr_t)ids;
    prx_list_opt.unk    = (uint32_t)(uintptr_t)prx_list_scratch;

    if (prx_list_raw() < 0) return 0;

    {
        uint32_t count = prx_list_opt.count;
        if (count > MODULE_IDS_MAX) count = MODULE_IDS_MAX;

        for (uint32_t i = 0; i < count; i++) {
            if (prx_info_fill((s32)ids[i]) < 0) continue;
            if (strcmp(prx_name, AMG_MODULE_NAME) != 0) continue;
            if (prx_info_blk.all_segments_num == 0) continue;
            if (prx_segments[0].filesz < 4) continue;

            *out_size = (uint32_t)prx_segments[0].filesz;
            return (uint32_t)prx_segments[0].base;
        }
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

    if (hook_mem_write(amg_selftest_canary, amg_selftest_src,
                       sizeof pattern) != 0) {
        debug_log(DEBUG_LEVEL_ERROR,
                  "amg_patch: self-test FAILED (no working write primitive)");
        return 0;
    }

    debug_log(DEBUG_LEVEL_INFO, "amg_patch: self-test OK (tier=%d)",
              hook_mem_tier());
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
        if (hook_mem_write((void *)(uintptr_t)address, &wanted, sizeof wanted) < 0) {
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
        if (hook_mem_write((void *)(uintptr_t)address, AMG_REDIRECT_IP,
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
        debug_log(DEBUG_LEVEL_ERROR,
                  "amg_patch: no host string (base=0x%x size=0x%x)",
                  (unsigned)segment_base, (unsigned)segment_size);
        return AMG_HOST_NOT_FOUND;
    }
    if (failed > 0) return AMG_WRITE_FAILED;
    return patched;
}
