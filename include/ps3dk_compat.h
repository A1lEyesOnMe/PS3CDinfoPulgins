/*
 * ps3dk_compat.h - PS3DK 原生 API 适配层
 *
 * 只映射在 PS3DK VSH 裸线程环境下行为异常的函数：
 *   PSL1GHT 的 sysFsWrite（走 libsysfs.a）在 PS3DK 下会把换行写成 NUL，
 *   导致日志截断。这里改成 PS3DK 原生的 sysLv2Fs*（header inline 的
 *   LV2 syscall 802/803/808，直接可靠，官方 VSH 样板用的就是它）。
 *
 * 其他函数（sysGetSystemTime / sysGetRandomNumber / sysModuleLoad 等）
 * 在 PS3DK 的 lv2/systime.h / lv2/system.h / sysmodule/ 里已有原生声明，
 * 且工作正常，不做映射。
 */
#ifndef PS3DK_COMPAT_H
#define PS3DK_COMPAT_H

#ifdef PS3DK_BUILD

#include <stdint.h>
#include <stddef.h>
#include <ppu-types.h>

/* lv2/sysfs.h 提供 sysFSStat 类型与 SYS_O_* 标志（其 sysFs* 函数不调用） */
#include <lv2/sysfs.h>
/* sys/file.h 提供 sysLv2FsOpen/Read/Write/Close/Fsync/Stat（inline LV2 syscall） */
#include <sys/file.h>

/* ---- 文件系统：PSL1GHT 名 -> PS3DK 原生 sysLv2Fs* ---- */
/* PSL1GHT sysFsOpen(path,flags,&fd,arg,argsize) 的 arg 语义与 PS3DK 的 mode
 * 不同；PS3DK 第4参是 u32 mode（O_CREAT 时用）。统一传 0666 保证新文件可写。 */
#define sysFsOpen(path, oflags, fd, arg, argsize) \
    sysLv2FsOpen((path), (oflags), (fd), 0666, NULL, 0)
#define sysFsClose(fd)                    sysLv2FsClose(fd)
#define sysFsRead(fd, buf, len, read)     sysLv2FsRead((fd), (buf), (len), (read))
#define sysFsWrite(fd, buf, len, written) sysLv2FsWrite((fd), (buf), (len), (written))
#define sysFsStat(path, st)               sysLv2FsStat((path), (st))

#endif /* PS3DK_BUILD */
#endif /* PS3DK_COMPAT_H */
