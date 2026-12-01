/*
 * ps3dk_compat.h - PS3DK 原生 API 适配层
 *
 * 目标：把源码里沿用的 PSL1GHT 风格调用，映射到 PS3DK 的原生 API。
 * 之所以需要，是因为 PSL1GHT 兼容封装（sysFs 系列、sysGetSystemTime 等）
 * 在 PS3DK 的 VSH 裸线程环境下行为异常：sysFsWrite 会把换行写成 NUL，
 * 导致日志截断、后续调用失败。
 *
 * 官方 PS3DK VSH 插件样板用的是 sysLv2Fs* / sys_time_get_system_time /
 * sys_get_random_number 等原生 API，本适配层就是统一切到这些原生实现。
 *
 * 只在 PS3DK_BUILD 下生效；非 PS3DK 构建保持原样（宿主机测试等）。
 */
#ifndef PS3DK_COMPAT_H
#define PS3DK_COMPAT_H

#ifdef PS3DK_BUILD

#include <stdint.h>
#include <stddef.h>
#include <ppu-types.h>

/* ---- PS3DK 原生头文件 ---- */
/* lv2/sysfs.h 只为拿 sysFSStat 类型与 SYS_O_* 标志（其 sysFs* 函数不调用） */
#include <lv2/sysfs.h>
#include <sys/file.h>          /* sysLv2FsOpen/Read/Write/Close/Fsync/Stat */
#include <sys/sys_time.h>      /* sys_time_get_system_time */
#include <sys/random_number.h> /* sys_get_random_number */
#include <sys/timer.h>         /* sys_timer_usleep */
#include <sys/ppu_thread.h>    /* sys_ppu_thread_create */
#include <sys/lv2_syscall.h>   /* lv2syscall0..8 */
#include <sys/process.h>       /* sysProcessGetPid */
#include <sys/prx.h>

/* ---- 文件系统 API：PSL1GHT 名 -> PS3DK 原生名 ---- */
/* PSL1GHT: sysFsOpen(path, oflags, &fd, NULL, 0)  (5 参数, mode=NULL)
 * PS3DK:   sysLv2FsOpen(path, oflags, &fd, mode, arg, argsize)  (6 参数) */
#define sysFsOpen(path, oflags, fd, mode, arg) \
    sysLv2FsOpen((path), (oflags), (fd), 0, NULL, 0)
#define sysFsClose(fd)          sysLv2FsClose(fd)
#define sysFsRead(fd, buf, len, read)  sysLv2FsRead((fd), (buf), (len), (read))
#define sysFsWrite(fd, buf, len, written) sysLv2FsWrite((fd), (buf), (len), (written))
#define sysFsStat(path, st)     sysLv2FsStat((path), (st))

/* sysFSStat 类型在 PS3DK 是 sysFSStat（sys/file.h），保持一致 */

/* ---- 时间 API ---- */
#define sysGetSystemTime()      sys_time_get_system_time()

/* ---- 随机数 API ---- */
#define sysGetRandomNumber(buf, size) sys_get_random_number((buf), (size))

/* ---- 定时器 syscall 号（PS3DK 用 sys_timer_usleep，宏名保留兼容）---- */
#ifndef SYS_TIMER_USLEEP_SYSCALL
#define SYS_TIMER_USLEEP_SYSCALL 141
#endif

/* ---- O_* 标志：PS3DK 用八进制值（lv2/sysfs.h），这里兜底定义。
 * 关键：SYS_O_CREAT=0100(0x40), TRUNC=01000(0x200), APPEND=02000(0x400)。
 * sys/file.h 通常已包含 lv2/sysfs.h，故用 #ifndef 兜底。 ---- */
#ifndef SYS_O_RDONLY
#define SYS_O_RDONLY  000000
#endif
#ifndef SYS_O_WRONLY
#define SYS_O_WRONLY  000001
#endif
#ifndef SYS_O_CREAT
#define SYS_O_CREAT   000100
#endif
#ifndef SYS_O_APPEND
#define SYS_O_APPEND  002000
#endif
#ifndef SYS_O_TRUNC
#define SYS_O_TRUNC   001000
#endif

#endif /* PS3DK_BUILD */
#endif /* PS3DK_COMPAT_H */
