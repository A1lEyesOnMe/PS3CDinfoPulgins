import io, re, sys

src = r"D:\PS3CDinfoPulgins\tests\netprobe\netprobe.c"
dst = r"D:\PS3CDinfoPulgins\_ab\netprobe_off.c"

text = io.open(src, encoding="utf-8").read().replace("\r\n", "\n")

old_inc = """#include <lv2/sysfs.h>
#include <sys/file.h>
#include <sys/ppu_thread.h>
#include <sys/timer.h>
#include <sys/prx.h>
#include <ppu-lv2.h>
#include <sys/lv2_syscall.h>

/* \u7f51\u7edc\u5934 */
#include <netinet/in.h>
#include <arpa/inet.h>
#include <errno.h>
#include <netex/errno.h>   /* sys_net_errno */
#include <cell/libnet.h>
#include <sys/select.h>
#include <cell/http.h>
"""

new_inc = """/* ============================================================ */
/*  \u5b98\u65b9 SDK 4.75 \u517c\u5bb9\u5c42\uff08PS3DK \u53d6\u540d \u2192 \u5b98\u65b9\u53d6\u540d\uff09              */
/*  \u4e0d\u6539\u52a8\u539f\u6587\u4ef6\uff0c\u53ea\u66ff\u6362\u5934\u6587\u4ef6\u4e0e\u51e0\u4e2a\u7b26\u53f7\u3002                    */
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

/* \u7f51\u7edc\u5934 */
#include <netex/net.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <errno.h>
#include <cell/http.h>

/* \u65e5\u5fd7\u539f\u8bed\uff1aPS3DK 6 \u53c2 open \u2192 \u5b98\u65b9 5 \u53c2 open */
#define sysLv2FsOpen(p, f, fd, mode, arg, size) \\
        cellFsOpen((p), (f), (fd), (arg), (size))
#define sysLv2FsWrite   cellFsWrite
#define sysLv2FsFsync   cellFsFsync
#define sysLv2FsClose   cellFsClose
#define SYS_O_WRONLY    CELL_FS_O_WRONLY
#define SYS_O_CREAT     CELL_FS_O_CREAT
#define SYS_O_APPEND    CELL_FS_O_APPEND

/* \u5b98\u65b9 libnet \u91cc\u8fd9\u4e2a\u539f\u8bed\u53eb socketselect\uff08\u540c\u6837\u8fd8\u6709 socketclose\uff09*/
#define select socketselect

/* LEVEL 0 \u4e0b\u539f\u6587\u4ef6\u628a np_log_u32 \u7684\u5b9a\u4e49\u62a4\u5728 >=1 \u91cc\uff0c\u800c module_stop \u53c8\u8981\u7528\u5b83 */
#if NETPROBE_LEVEL < 1
static void np_log_u32(const char *prefix, unsigned int v, const char *suffix);
#endif

/* lv2 \u88f8\u7cfb\u7edf\u8c03\u7528\uff08GCC 4.1 \u6ca1\u6709 __atomic_* \u4e5f\u6ca1\u6709 PS3DK \u7684 lv2syscall \u5b8f\uff09*/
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
"""

if old_inc not in text:
    print("include block not matched", file=sys.stderr)
    sys.exit(1)

text = text.replace(old_inc, new_inc, 1)

# GCC 4.1 没有 __builtin_unreachable
text = text.replace("__builtin_unreachable();", "for (;;) { }")

# GCC 4.1 没有 C11 __atomic_*；这两个位点只是单线程标志，直读直写足够
text = text.replace("while (!__atomic_load_n(&g_stop, __ATOMIC_ACQUIRE)) {",
                    "while (!g_stop) {")
text = text.replace("__atomic_store_n(&g_stop, 1, __ATOMIC_RELEASE);",
                    "g_stop = 1;")

# 官方链路要求 .rodata.sceModuleInfo 段（PS3DK 是由 prx-gen 后处理生成的）
text += """
/* ---- LEVEL 0 \u65f6\u539f\u6587\u4ef6\u4e0d\u5b9a\u4e49 np_log_u32\uff0c\u8865\u4e00\u4e2a\u56de\u9000 ---- */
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

/* ---- \u5b98\u65b9\u6a21\u5757\u5bfc\u51fa\u6bb5\uff08prx-fixup \u8981\u6c42\uff09---- */
SYS_MODULE_INFO( netprobe, 0, 1, 1 );
SYS_MODULE_START( module_start );
SYS_MODULE_STOP( module_stop );
"""


# 其余 PS3DK 专有符号
subs = {
    "sys_ppu_thread_create": "sys_ppu_thread_create",  # 同名，无需改
}
io.open(dst, "w", encoding="utf-8").write(text)
print("wrote", dst, len(text), "bytes")
