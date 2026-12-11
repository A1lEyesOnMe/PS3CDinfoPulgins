#ifndef HOST_TEST
#include "official_compat.h"
#endif
#include <string.h>
#include <stdint.h>
#include <stddef.h>

/* 严格 C99 下 lv2syscall 宏需要 GNU asm 拼写 */
#if defined(__STRICT_ANSI__)
#define asm __asm__
#endif

       /* lv2syscallN / return_to_user_prog */


#include <sys/process.h>   /* sysProcessGetPid */

#include "mem_write.h"
#include "debug.h"

/*
 * 从 hook_net.c 抽出的写原语。原先它埋在编排 hook 的那个文件里，导致
 * amg_patch 必须通过 hook_net.h 才拿得到——删 hook 就删不动。抽出来之后
 * 写原语与 hook 互不依赖。
 *
 * 参数序陷阱：PS3MAPI 是 (pid, addr, buf, size)，原生 201/200 与 debug 905/904
 * 是 (pid, addr, size, buf)，两者相反，抄的时候别顺手改错。
 */

#define SYSCALL8_OPCODE_PS3MAPI         0x7777
#define PS3MAPI_OPCODE_GET_PROC_MEM     0x0031
#define PS3MAPI_OPCODE_SET_PROC_MEM     0x0032
#define PS3MAPI_OPCODE_GET_CORE_VERSION 0x0011

/*
 * ps3mapi-lib 的能力判据（其 has_ps3mapi() 即 core >= 此值）。
 * 本机 syscall8(0x7777) 实测返回 0x00717bd0：高字节 0、不像 LV2 的 0x8001xxxx
 * 错误码，说明 opcode 根本没被接管，所以探测不到就整档跳过，不再白试。
 */
#define PS3MAPI_CORE_MINVERSION         0x0120

#define LV2_SC_PROC_WRITE_MEM           201
#define LV2_SC_PROC_READ_MEM            200
#define LV2_SC_DBG_WRITE_MEM            905
#define LV2_SC_DBG_READ_MEM             904

/* 验证通过的档位：0=未知 1=PS3MAPI 2=native201 3=debug905 */
static int write_tier = 0;

/* ------------------------------------------------------------------ */
/* icache 刷新                                                          */
/* ------------------------------------------------------------------ */

/*
 * 写代码/rodata 之后必须刷 icache，否则别的线程可能继续取旧指令。
 * dcbst→sync→icbi→isync 是 PPC 上的标准序列。
 */
static void flush_instruction_cache(void *address, size_t size) {
    uint8_t *p = (uint8_t *)address;

    for (size_t offset = 0; offset < size; offset += sizeof(uint32_t)) {
        __asm__ __volatile__("dcbst 0, %0" : : "r"(p + offset) : "memory");
    }
    __asm__ __volatile__("sync" : : : "memory");
    for (size_t offset = 0; offset < size; offset += sizeof(uint32_t)) {
        __asm__ __volatile__("icbi 0, %0" : : "r"(p + offset) : "memory");
    }
    __asm__ __volatile__("isync" : : : "memory");
}

/* ------------------------------------------------------------------ */
/* PS3MAPI 探测                                                         */
/* ------------------------------------------------------------------ */

/*
 * PS3MAPI 调用统一走 return_to_user_prog：lv2syscallN 宏把返回值放进 r3（p1），
 * 官方 API 用该宏取出。直接读 p1 属宏内部变量越界访问，碰巧可用但依赖编译器实现。
 */
static int ps3mapi_get_core_version(void) {
    lv2syscall3(8, SYSCALL8_OPCODE_PS3MAPI,
                PS3MAPI_OPCODE_GET_CORE_VERSION, 0);
    return_to_user_prog(int);
}

/*
 * 核心版本只探一次并缓存。这一行必须出现在真机日志里：它是"到底有没有
 * PS3MAPI"的唯一判据，比 SET 的返回值可靠（返回值在无接管时是垃圾）。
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

/* ------------------------------------------------------------------ */
/* 六条 syscall 包装                                                    */
/* ------------------------------------------------------------------ */

/*
 * pid 必须先取到局部变量再发 syscall8：sysProcessGetPid() 本身也是 lv2syscall
 * 宏，直接嵌进 lv2syscall6 的参数里会让内层 sc 覆盖外层已摆好的 r3（0x7777），
 * SET 实际变成 syscall8(opcode=pid)，内核不认，返回 0 但一个字节都不写。
 * 原生 201 同一个坑会退化成 ESRCH。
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

/* ------------------------------------------------------------------ */
/* 读回校验                                                            */
/* ------------------------------------------------------------------ */

/* 任一读路径命中即算写入成功（避免"写成功但某条读不可用"被误判成失败）。 */
static int readback_matches(void *address, const void *data, size_t size) {
    const uint8_t *cur = (const uint8_t *)(uintptr_t)address;
    uint8_t native_buf[64];
    uint8_t api_buf[64];
    size_t n = size > sizeof(native_buf) ? sizeof(native_buf) : size;
    int nonzero = 0, match = 0;

    /* 直接读最可信：目标页本来就只禁写不禁读，读到就是执行线程会取到的字节，
     * 且不依赖任何 syscall，所以排在两条读 syscall 之前。 */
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
    /* 诊断：区分"完全没写进去"（全 0/全 FF）与"写了但内容错"（参数序/地址偏差） */
    for (size_t i = 0; i < n; i++) {
        if (cur[i]) nonzero++;
        if (cur[i] == ((const uint8_t *)data)[i]) match++;
    }
    debug_log(DEBUG_LEVEL_ERROR, "wpm: readback MISMATCH nonzero=%d match=%d/%d",
              nonzero, match, (int)n);
    return -1;
}

/* ------------------------------------------------------------------ */
/* 对外入口                                                            */
/* ------------------------------------------------------------------ */

int mem_write(void *address, const void *data, size_t size) {
    s32 rc;

    if (!address || !data) return -1;
    if (size == 0) return 0;

    /*
     * r32：每一档在调用前都留 INFO 级日志。
     *
     * r31 实测 selftest 只有 "selftest begin"、没有 rc，serve 线程静默死亡，
     * 但**当时三档写原语一行日志都没有**（它们原本是 VERBOSE 级），
     * 于是完全不知道是卡在哪一档。这里把"即将调用哪一档"先落盘，
     * 之后盘上最后一行就能指认——和 r27 给 BIO 加逐次日志是同一个手法。
     */
    debug_log(DEBUG_LEVEL_INFO, "wpm: try debug905 addr=0x%x size=%u",
              (unsigned)(uintptr_t)address, (unsigned)size);
    rc = dbg_write_mem(address, data, size);
    debug_log(DEBUG_LEVEL_INFO, "wpm: debug905 returned rc=0x%x", (u32)rc);
    if (readback_matches(address, data, size) == 0) {
        write_tier = 3;
        debug_log(DEBUG_LEVEL_INFO, "wpm: OK via debug905 rc=0x%x", (u32)rc);
        flush_instruction_cache(address, size);
        return 0;
    }
    debug_log(DEBUG_LEVEL_INFO, "wpm: debug905 ineffective rc=0x%x", (u32)rc);

    /*
     * PS3MAPI 只在 core 版本探测通过时尝试：本机 nonCobra webMAN 没有 0x7777
     * 处理器，开机期反复调用会让整机卡死，因此未探测到就整档跳过。
     */
    debug_log(DEBUG_LEVEL_INFO, "wpm: probe ps3mapi core version");
    if (ps3mapi_available()) {
        debug_log(DEBUG_LEVEL_INFO, "wpm: try ps3mapi");
        rc = ps3mapi_write_mem(address, data, size);
        debug_log(DEBUG_LEVEL_INFO, "wpm: ps3mapi returned rc=0x%x", (u32)rc);
        if (readback_matches(address, data, size) == 0) {
            write_tier = 1;
            debug_log(DEBUG_LEVEL_INFO, "wpm: OK via ps3mapi rc=0x%x", (u32)rc);
            flush_instruction_cache(address, size);
            return 0;
        }
        debug_log(DEBUG_LEVEL_INFO, "wpm: ps3mapi ineffective rc=0x%x",
                  (u32)rc);
    } else {
        debug_log(DEBUG_LEVEL_INFO, "wpm: ps3mapi unavailable, skipped");
    }

    debug_log(DEBUG_LEVEL_INFO, "wpm: try native201 pid=0x%x",
              (u32)sysProcessGetPid());
    rc = native_write_mem(address, data, size);
    debug_log(DEBUG_LEVEL_INFO, "wpm: native201 returned rc=0x%x", (u32)rc);
    if (readback_matches(address, data, size) == 0) {
        write_tier = 2;
        debug_log(DEBUG_LEVEL_INFO, "wpm: OK via native201 rc=0x%x", (u32)rc);
        flush_instruction_cache(address, size);
        return 0;
    }
    debug_log(DEBUG_LEVEL_ERROR, "wpm: native201 ineffective rc=0x%x pid=0x%x",
              (u32)rc, (u32)sysProcessGetPid());

    debug_trace("wpm: FAILED on all tiers");
    return -1;
}

int mem_write_tier(void) {
    return write_tier;
}
