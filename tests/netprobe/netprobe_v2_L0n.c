/*
 * netprobe_v2_L0n.c -- L0, raw syscalls, ZERO libc imports.
 *
 * Purpose: the three SELF forms (make_fself / PSL1GHT fself / scetool) all
 * produced no log line, yet the old PS3DK plugin on the same slot logs fine.
 * Two explanations remain:
 *   (a) the module is never started by Cobra, or
 *   (b) module_start runs, but cellFsOpen (libfs stub path) fails silently.
 *
 * This build removes libfs from the path entirely: it writes through the raw
 * lv2 filesystem syscalls that the working plugin itself uses.
 *   syscall 801 = sys_fs_open(path, oflags, &fd, mode, arg, argsize)
 *   syscall 803 = sys_fs_write(fd, buf, len, &written)
 *   syscall 804 = sys_fs_close(fd)
 * (numbers taken from PS3DK ppu/include/sys/file.h)
 *
 * Two files are produced so a partial failure is still visible:
 *   /dev_hdd0/tmp/np_raw_a.log   "A: alive" + r13
 *   /dev_hdd0/tmp/np_raw_b.log   "B: second file"
 *
 * If neither appears -> the module is not being started at all.
 */

#include <stdint.h>
#include <string.h>

/* 不链 libc：自己算长度，并补 crt 需要的 __cxa_atexit，避免导入 sys_libc */
static uint64_t np_len(const char *s) { uint64_t n = 0; while (s[n]) n++; return n; }
int __cxa_atexit(void (*f)(void *), void *a, void *d) { (void)f; (void)a; (void)d; return 0; }

#include <sys/ppu_thread.h>
#include <sys/prx.h>
#include <sys/fs_external.h>

#define LOG_A "/dev_hdd0/tmp/np_raw_a.log"
#define LOG_B "/dev_hdd0/tmp/np_raw_b.log"

/* ---- raw lv2 syscalls ---- */
static inline int64_t np_sc(uint64_t n, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    register uint64_t r11 __asm__("r11") = n;
    register uint64_t r3  __asm__("r3")  = a;
    register uint64_t r4  __asm__("r4")  = b;
    register uint64_t r5  __asm__("r5")  = c;
    register uint64_t r6  __asm__("r6")  = d;
    register uint64_t r7  __asm__("r7")  = e;
    register uint64_t r8  __asm__("r8")  = f;
    __asm__ __volatile__("sc" : "+r"(r3)
                         : "r"(r11), "r"(r4), "r"(r5), "r"(r6), "r"(r7), "r"(r8)
                         : "r9", "r10", "r12", "memory");
    return (int64_t)r3;
}

static int np_open(const char *path, int flags)
{
    int fd = -1;
    int rc = (int)np_sc(801, (uint64_t)(uintptr_t)path, (uint64_t)flags, (uint64_t)(uintptr_t)&fd,
                        (uint64_t)0666, 0, 0);
    return (rc == 0) ? fd : -1;
}

static void np_write_file(const char *path, const char *text)
{
    int fd = np_open(path, CELL_FS_O_WRONLY | CELL_FS_O_CREAT | CELL_FS_O_TRUNC);
    if (fd >= 0) {
        uint64_t written = 0;
        np_sc(803, (uint64_t)fd, (uint64_t)(uintptr_t)text, np_len(text),
              (uint64_t)(uintptr_t)&written, 0, 0);
        np_sc(804, (uint64_t)fd, 0, 0, 0, 0, 0);
    }
}

int module_start(uint64_t arg);
int module_stop(uint64_t arg);

SYS_MODULE_INFO(netprobe_l0raw, 0, 1, 1);
SYS_MODULE_START(module_start);
SYS_MODULE_STOP(module_stop);

int module_start(uint64_t arg)
{
    uint32_t tp;
    (void)arg;

    /* 1) touch both files first: even if everything else dies, the files exist */
    np_write_file(LOG_A, "A: alive\n");
    np_write_file(LOG_B, "B: second file\n");

    /* 2) record r13 (TLS pointer) 鈥?0 means the bare Cobra loader thread */
    __asm__ __volatile__("mr %0, 13" : "=r"(tp));
    {
        char buf[64];
        int i = 0, j = 0;
        char tmp[12];
        uint32_t v = tp;

        buf[i++] = 'A'; buf[i++] = ':'; buf[i++] = ' ';
        buf[i++] = 'r'; buf[i++] = '1'; buf[i++] = '3'; buf[i++] = '=';
        buf[i++] = '0'; buf[i++] = 'x';
        {
            static const char hx[] = "0123456789abcdef";
            int shift;
            for (shift = 28; shift >= 0; shift -= 4) buf[i++] = hx[(v >> shift) & 0xF];
        }
        buf[i++] = '\n';
        buf[i] = 0;
        np_write_file(LOG_A, buf);
    }

    sys_ppu_thread_exit(0);
    return 0;
}

int module_stop(uint64_t arg)
{
    (void)arg;
    np_write_file(LOG_A, "A: module_stop\n");
    sys_ppu_thread_exit(0);
    return 0;
}


