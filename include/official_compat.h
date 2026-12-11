/*
 * official_compat.h 鈥斺€?瀹樻柟 SDK 4.75 鍏煎灞傦紙PS3DK / psl1ght 鍚?鈫?瀹樻柟鍚嶏級
 *
 * 鍙湪 src_official/ 閲屼娇鐢紱鍘熷 src/ 涓嶅姩銆? * 鏄犲皠鍘熷垯锛氳兘涓€瀵逛竴娲剧敓鐨勭洿鎺?#define锛涘畼鏂规病鏈夌殑灏辩敤瑁?sc 鍐呰仈琛ャ€? */
#ifndef OFFICIAL_COMPAT_H
#define OFFICIAL_COMPAT_H

#include <stdint.h>
#include <stddef.h>

typedef int32_t  s32;
typedef uint32_t u32;
typedef int64_t  s64;
typedef uint64_t u64;
typedef uint16_t u16;
typedef uint8_t  u8;
typedef int16_t  s16;
typedef int8_t   s8;

#include <sys/ppu_thread.h>
#include <sys/timer.h>
#include <sys/prx.h>
#include <sys/time.h>      /* struct timeval 蹇呴』鍏堜簬 sys/select.h */
#include <sys/select.h>
#include <sys/sys_time.h>
#include <sys/fs_external.h>
#include <sys/random_number.h>
#include <sys/process.h>
#include <cell/fs/cell_fs_file_api.h>
#include <cell/sysmodule.h>
#include <netex/net.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <errno.h>
#include <netex/errno.h>   /* sys_net_errno 在这里，不在 newlib 的 errno.h */

/* ---- 鏂囦欢绯荤粺锛歴ysLv2Fs* / sysFs*(psl1ght) 鈫?cellFs* ---- */
/* PS3DK 鐨?open 鏄?6 鍙傦紙绗?4 鍙備负 mode锛夛紝瀹樻柟鏄?5 鍙傦紙鏃?mode锛夈€?*/
#define sysLv2FsOpen(p, f, fd, mode, arg, size) cellFsOpen((p), (f), (fd), (arg), (size))
#define sysLv2FsWrite  cellFsWrite
#define sysLv2FsRead   cellFsRead
#define sysLv2FsClose  cellFsClose
#define sysLv2FsFsync  cellFsFsync
#define sysLv2FsStat   cellFsStat
#define sysLv2FsMkdir  cellFsMkdir
#define sysLv2FsUnlink cellFsUnlink
#define sysLv2FsRename cellFsRename

#define sysFsOpen(p, f, fd, arg, size) sysLv2FsOpen((p), (f), (fd), 0666, (arg), (size))
#define sysFsClose  sysLv2FsClose
#define sysFsRead   sysLv2FsRead
#define sysFsWrite  sysLv2FsWrite
#define sysFsStat   sysLv2FsStat

#define SYS_O_RDONLY    CELL_FS_O_RDONLY
#define SYS_O_WRONLY    CELL_FS_O_WRONLY
#define SYS_O_RDWR      CELL_FS_O_RDWR
#define SYS_O_CREAT     CELL_FS_O_CREAT
#define SYS_O_TRUNC     CELL_FS_O_TRUNC
#define SYS_O_APPEND    CELL_FS_O_APPEND
#define SYS_FS_TYPE_DIR CELL_FS_TYPE_DIR

/* psl1ght 鍚嶏細sysFSStat 鈫?瀹樻柟 cellFsStat */
#define sysFSStat       CellFsStat
#define sysFSStat_t     CellFsStat

/* lv2 瑁?syscall 鍙凤紙psl1ght 澶撮噷鏄灇涓撅紝瀹樻柟鍙兘鑷煡琛級 */
#define SYSCALL_STORAGE_OPEN                 600
#define SYSCALL_STORAGE_CLOSE                601
#define SYSCALL_STORAGE_READ                 602
#define SYSCALL_STORAGE_WRITE                603
#define SYSCALL_STORAGE_SEND_DEVICE_COMMAND  604
#define SYSCALL_STORAGE_GET_DEVICE_INFO      605

/* ---- 瀹樻柟 netex 澶存病澹版槑杩欎袱涓紝鑷繁澹版槑锛坙ibnet_stub 閲屾湁瀹炵幇锛?--- */
extern int sys_net_if_ctl(int id, int op, void *arg, int size);
extern int sys_net_errno_value(void);

/* ---- select 鍦ㄥ畼鏂?libnet 閲屽彨 socketselect ---- */
#define select socketselect

/* ---- 瑁?lv2 绯荤粺璋冪敤锛圥S3DK 鐨?lv2syscallN 缁撴灉钀藉湪 p1锛涜繖閲屼繚鎸佷竴鑷达級---- */
u64 p1;
/* 2026-12-09 实机定位：原实现只摆到 r7，lv2syscall6/7 的末两个参数被丢掉，
 * 导致 syscall8 形状错误、写原语自检卡死。这里补到 r10（最多 8 个参数）。 */
static inline u64 np_syscall(u64 n, u64 a, u64 b, u64 c, u64 d, u64 e, u64 f, u64 g)
{
    register u64 r11 __asm__("r11") = n;
    register u64 r3  __asm__("r3")  = a;
    register u64 r4  __asm__("r4")  = b;
    register u64 r5  __asm__("r5")  = c;
    register u64 r6  __asm__("r6")  = d;
    register u64 r7  __asm__("r7")  = e;
    register u64 r8  __asm__("r8")  = f;
    register u64 r9  __asm__("r9")  = g;
    __asm__ __volatile__("sc" : "+r"(r3)
                         : "r"(r11), "r"(r4), "r"(r5), "r"(r6), "r"(r7), "r"(r8), "r"(r9)
                         : "r10", "r12", "memory");
    return r3;
}
#define lv2syscall0(n)             (p1 = np_syscall((u64)(n), 0, 0, 0, 0, 0, 0, 0))
#define lv2syscall1(n, a)          (p1 = np_syscall((u64)(n), (u64)(a), 0, 0, 0, 0, 0, 0))
#define lv2syscall2(n, a, b)       (p1 = np_syscall((u64)(n), (u64)(a), (u64)(b), 0, 0, 0, 0, 0))
#define lv2syscall3(n, a, b, c)    (p1 = np_syscall((u64)(n), (u64)(a), (u64)(b), (u64)(c), 0, 0, 0, 0))
#define lv2syscall4(n, a, b, c, d) (p1 = np_syscall((u64)(n), (u64)(a), (u64)(b), (u64)(c), (u64)(d), 0, 0, 0))

/* ---- 杩涚▼ pid锛氬畼鏂?sys/process.h 娌℃湁渚挎嵎灏佽锛岃蛋 syscall 1 ---- */
#define sysProcessGetPid() ((u32)lv2syscall0(1), (u32)p1)

/* ---- 鏃堕棿 / 鐔?---- */
#define sysGetSystemTime(sec, nsec) sys_time_get_current_time((sec), (nsec))
#define sysGetRandomNumber(buf, size) sys_get_random_number((buf), (size))

/* ---- 绾跨▼锛歱sl1ght 鐨?sysThreadCreate 鏄?5 鍙?---- */
#define sysThreadCreate(tid, entry, arg, prio, stack) \
    sys_ppu_thread_create((tid), (entry), 0, (prio), (stack), 0, "cdi-th")

/* ---- 妯″潡鍔犺浇锛氬畼鏂圭敤 cellSysmodule* ---- */
#define sysModuleLoad(id)   cellSysmoduleLoadModule((id))
#define sysModuleUnload(id) cellSysmoduleUnloadModule((id))

/* ---- inet_addr 鍦?VSH 閲岃嚜韬細鎸傦紙12-08 瀹炶瘉锛夛紝鎹㈡垚鎵嬪啓瑙ｆ瀽 ---- */
static inline u32 np_parse_ip(const char *s)
{
    u32 parts[4] = {0, 0, 0, 0};
    int idx = 0;
    while (*s && idx < 4) {
        if (*s >= '0' && *s <= '9') parts[idx] = parts[idx] * 10 + (u32)(*s - '0');
        else if (*s == '.') idx++;
        s++;
    }
    return parts[0] | (parts[1] << 8) | (parts[2] << 16) | (parts[3] << 24);
}
#define inet_addr np_parse_ip

/* GCC 4.1 娌℃湁杩欎簺鍐呭缓 */
#ifndef __builtin_unreachable
#define __builtin_unreachable() for (;;) { }
#endif

#endif /* OFFICIAL_COMPAT_H */

/* psl1ght cell/libnet.h 閲岀殑闂ㄦ帶甯搁噺锛坵ebMAN 鐢ㄥ畠璇诲唴鏍哥綉缁滃唴瀛樺墿浣欓噺锛夈€? * 娉ㄦ剰锛?2-08 鐪熸満宸茶瘉 sys_net_if_ctl 鍦?VSH 瑁哥嚎绋嬮噷蹇呮寕涓旈潪蹇呰锛? * 姝ｅ紡鏋勫缓搴旀妸鏁翠釜闂ㄦ帶鍒犳帀锛岃繖閲屽彧淇濊瘉鑳界紪璇戙€?*/
#define SYS_NET_CC_GET_MEMORY_FREE_CURRENT 0

#define lv2syscall5(n,a,b,c,d,e)     (p1 = np_syscall((u64)(n),(u64)(a),(u64)(b),(u64)(c),(u64)(d),(u64)(e),0,0))
#define lv2syscall6(n,a,b,c,d,e,f)   (p1 = np_syscall((u64)(n),(u64)(a),(u64)(b),(u64)(c),(u64)(d),(u64)(e),(u64)(f),0))
#define lv2syscall7(n,a,b,c,d,e,f,g) (p1 = np_syscall((u64)(n),(u64)(a),(u64)(b),(u64)(c),(u64)(d),(u64)(e),(u64)(f),(u64)(g)))

