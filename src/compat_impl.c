/*
 * compat_impl.c -- VSH zero-libc runtime for official SDK 4.75.
 * Provides string/formatting functions, certificate date parsing and a
 * statically allocated 64 KB heap. This file is maintained directly in src/.
 */
#include <time.h>
#include <stdint.h>

static int is_leap(long y) { return (y % 4 == 0 && y % 100 != 0) || (y % 400 == 0); }

static const int mdays[12] = {31,28,31,30,31,30,31,31,30,31,30,31};

struct tm *gmtime_r(const time_t *tp, struct tm *out)
{
    long days, secs, y;
    int mo;

    if (!tp || !out) return 0;

    days = (long)(*tp / 86400L);
    secs = (long)(*tp % 86400L);
    if (secs < 0) { secs += 86400L; days--; }

    out->tm_hour = (int)(secs / 3600L); secs %= 3600L;
    out->tm_min  = (int)(secs / 60L);   secs %= 60L;
    out->tm_sec  = (int)secs;
    out->tm_wday = (int)((days + 4) % 7);
    if (out->tm_wday < 0) out->tm_wday += 7;

    y = 1970;
    for (;;) {
        long ylen = is_leap(y) ? 366 : 365;
        if (days < ylen) break;
        days -= ylen;
        y++;
    }
    out->tm_year = (int)(y - 1900);
    out->tm_yday = (int)days;

    for (mo = 0; mo < 12; mo++) {
        int mlen = mdays[mo] + ((mo == 1 && is_leap(y)) ? 1 : 0);
        if (days < mlen) break;
        days -= mlen;
    }
    out->tm_mon  = mo;
    out->tm_mday = (int)days + 1;
    out->tm_isdst = 0;
    return out;
}


/* 官方 errno.h 把 errno 定义成 (*_Geterrno())，实现由 libc 提供。
 * 零 libc 构建下自己给一个存储即可（PRX 内单线程语义足够）。 */
static int g_errno_storage;
int *_Geterrno(void) { return &g_errno_storage; }


/* 零 libc：strtol / _Stoul（PolarSSL 的 x509 时间解析会用到） */
long np_strtol(const char *s, char **end, int base)
{
    long v = 0;
    int neg = 0, any = 0;
    if (!s) return 0;
    while (*s == ' ' || *s == '\t') s++;
    if (*s == '-') { neg = 1; s++; } else if (*s == '+') s++;
    if (base == 0) base = 10;
    for (;;) {
        int d;
        if (*s >= '0' && *s <= '9') d = *s - '0';
        else if (*s >= 'a' && *s <= 'z') d = *s - 'a' + 10;
        else if (*s >= 'A' && *s <= 'Z') d = *s - 'A' + 10;
        else break;
        if (d >= base) break;
        v = v * base + d;
        any = 1;
        s++;
    }
    if (end) *end = (char *)(any ? s : s);
    return neg ? -v : v;
}
long strtol(const char *s, char **end, int base) { return np_strtol(s, end, base); }

/*
 * strtoul：amg_server.c 用它将 FreeDB id 转成缓存 key。
 * 不能复用 np_strtol——那里用 long 累加，8 位十六进制在 32 位 long 上
 * 已经会翻符号；这里按 unsigned long 累加，并在结尾写回 end 指针。
 * 只支持 2..36 的显式基数（调用方固定传 16）与 0（按 10 处理）。
 */
unsigned long strtoul(const char *s, char **end, int base)
{
    unsigned long v = 0;
    int any = 0;
    if (!s) { if (end) *end = (char *)s; return 0; }
    while (*s == ' ' || *s == '\t') s++;
    if (*s == '+') s++;
    if (base == 0) base = 10;
    for (;;) {
        int d;
        if (*s >= '0' && *s <= '9') d = *s - '0';
        else if (*s >= 'a' && *s <= 'z') d = *s - 'a' + 10;
        else if (*s >= 'A' && *s <= 'Z') d = *s - 'A' + 10;
        else break;
        if (d >= base) break;
        /* 溢出按 C 语义饱和到 ULONG_MAX */
        if (v > (~0UL - (unsigned long)d) / (unsigned long)base) {
            v = ~0UL;
            while (*s) s++;
            any = 1;
            break;
        }
        v = v * (unsigned long)base + (unsigned long)d;
        any = 1;
        s++;
    }
    if (end) *end = (char *)s;
    (void)any;
    return v;
}

unsigned long _Stoul(const char *s, char **end, int base)
{
    return (unsigned long)np_strtol(s, end, base);
}


/* ==================================================================
 * 真实符号实现（PolarSSL 等以外部符号方式引用 memcpy/malloc/printf）。
 * no_libc.h 用宏把它们映射成 nl_*，这里先 undef 再给出真符号。
 * ================================================================== */
#undef memcpy
#undef memset
#undef memchr
#undef strstr
#undef strlen
#undef free
#undef malloc
#undef calloc
#undef realloc

void *np_memcpy_sym(void *d, const void *s, size_t n)
{ unsigned char *a = d; const unsigned char *b = s; while (n--) *a++ = *b++; return d; }
void *memcpy(void *d, const void *s, size_t n) { return np_memcpy_sym(d, s, n); }

void *np_memset_sym(void *d, int c, size_t n)
{ unsigned char *a = d; while (n--) *a++ = (unsigned char)c; return d; }
void *memset(void *d, int c, size_t n) { return np_memset_sym(d, c, n); }

void *memchr(const void *s, int c, size_t n)
{ const unsigned char *p = s; while (n--) { if (*p == (unsigned char)c) return (void *)p; p++; } return 0; }

size_t np_strlen_sym(const char *s) { size_t n = 0; if (!s) return 0; while (s[n]) n++; return n; }
size_t strlen(const char *s) { return np_strlen_sym(s); }

static int np_memcmp(const void *a, const void *b, size_t n);

char *strstr(const char *h, const char *n)
{
    size_t nl;
    if (!h || !n) return 0;
    nl = np_strlen_sym(n);
    if (!nl) return (char *)h;
    while (*h) { if (np_memcmp(h, n, nl) == 0) return (char *)h; h++; }
    return 0;
}

/* ---- 简易堆：静态 arena + 首次适配 + 合并 ---- */
/*
 * 2026-12-10 实测（build/ (host tls_alloc_probe)）：一次完整
 * PolarSSL 握手 + 真实 2 级证书链（叶子 1819B + Gandi 中间 1404B）的
 * 峰值约 49–50 KB，48 KB arena 会差 1–2 KB 分配失败。单次最大分配仍
 * 只有 16717B（SSL_BUFFER_LEN），远低于上游 64 KB 单次硬上限——扩到
 * 64 KB 是"总量"，不是"单次分配"，不触发 VSH 那条约束。
 * 这是 .bss 静态数组，不向 VSH 堆申请，RW 段 296→312 KB，仍在已验证尺度内。
 */
#define NP_HEAP_SIZE (64 * 1024)
static unsigned char np_heap[NP_HEAP_SIZE] __attribute__((aligned(16)));
typedef struct np_blk { size_t size; int free; struct np_blk *next; } np_blk;
#define NP_HEAP_HDR_SIZE ((sizeof(np_blk) + 15u) & ~(size_t)15u)
static np_blk *np_heap_head;
static int np_heap_ready;
static int np_memcmp(const void *a, const void *b, size_t n)
{ const unsigned char *x = a, *y = b; while (n--) { if (*x != *y) return 1; x++; y++; } return 0; }


static void np_heap_init(void)
{
    if (np_heap_ready) return;
    np_heap_head = (np_blk *)np_heap;
    np_heap_head->size = NP_HEAP_SIZE - NP_HEAP_HDR_SIZE;
    np_heap_head->free = 1;
    np_heap_head->next = 0;
    np_heap_ready = 1;
}

void *malloc(size_t n)
{
    np_blk *b;
    size_t aligned;
    const size_t hdr = NP_HEAP_HDR_SIZE;

    if (n == 0) n = 1;
    if (n > (size_t)-1 - 15u) return 0;
    aligned = (n + 15u) & ~(size_t)15u;
    if (aligned > NP_HEAP_SIZE - hdr) return 0;
    if (!np_heap_ready) np_heap_init();

    for (b = np_heap_head; b; b = b->next) {
        if (b->free && b->size >= aligned) {
            size_t remainder = b->size - aligned;
            if (remainder > hdr + 15u) {
                np_blk *s = (np_blk *)((unsigned char *)b + hdr + aligned);
                s->size = remainder - hdr;
                s->free = 1;
                s->next = b->next;
                b->size = aligned;
                b->next = s;
            }
            b->free = 0;
            return (unsigned char *)b + hdr;
        }
    }
    return 0;
}

void free(void *p)
{
    np_blk *b, *prev;
    unsigned char *payload;
    if (!p || !np_heap_ready) return;
    payload = (unsigned char *)p;
    if (payload < np_heap + NP_HEAP_HDR_SIZE ||
        payload >= np_heap + NP_HEAP_SIZE) return;

    /* Accept only pointers returned by this allocator; ignore foreign/double frees. */
    for (b = np_heap_head; b; b = b->next) {
        if ((unsigned char *)b + NP_HEAP_HDR_SIZE == payload) break;
    }
    if (!b || b->free) return;
    b->free = 1;

    for (prev = np_heap_head; prev && prev->next; ) {
        if (prev->free && prev->next->free) {
            prev->size += NP_HEAP_HDR_SIZE + prev->next->size;
            prev->next = prev->next->next;
        } else {
            prev = prev->next;
        }
    }
}

void *calloc(size_t a, size_t b)
{
    size_t n;
    void *p;
    if (a != 0 && b > (size_t)-1 / a) return 0;
    n = a * b;
    p = malloc(n);
    if (p) np_memset_sym(p, 0, n);
    return p;
}

void *realloc(void *p, size_t n)
{
    void *q;
    size_t old;
    if (!p) return malloc(n);
    if (n == 0) { free(p); return 0; }
    np_blk *b;
    if (!np_heap_ready || (unsigned char *)p < np_heap + NP_HEAP_HDR_SIZE ||
        (unsigned char *)p >= np_heap + NP_HEAP_SIZE) return 0;
    for (b = np_heap_head; b; b = b->next) {
        if ((unsigned char *)b + NP_HEAP_HDR_SIZE == (unsigned char *)p) break;
    }
    if (!b || b->free) return 0;
    old = b->size;
    if (n <= old) return p;
    q = malloc(n);
    if (!q) return 0;
    np_memcpy_sym(q, p, old);
    free(p);
    return q;
}

/* PolarSSL 的调试输出：先给个空实现，避免把完整 printf 拖进来 */
int printf(const char *fmt, ...) { (void)fmt; return 0; }


/* ---- 最小 snprintf：PolarSSL 打证书名时会用到 ----
 * 支持 %s %c %d %i %u %x %X %p %% 与简单宽度/零填充；不支持浮点。 */
#include <stdarg.h>

static int np_utoa(char *out, unsigned long v, int base, int upper)
{
    char tmp[32]; int n = 0, i;
    const char *dg = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    if (v == 0) tmp[n++] = '0';
    while (v) { tmp[n++] = dg[v % (unsigned)base]; v /= (unsigned)base; }
    for (i = 0; i < n; i++) out[i] = tmp[n - 1 - i];
    return n;
}

int np_snprintf_impl(char *buf, size_t cap, const char *fmt, va_list ap)
{
    size_t o = 0;
    const char *p = fmt;
    if (!buf || cap == 0) return 0;
    while (p && *p) {
        if (*p != '%') { if (o + 1 < cap) buf[o] = *p; o++; p++; continue; }
        p++;
        if (*p == '%') { if (o + 1 < cap) buf[o] = '%'; o++; p++; continue; }
        {   /* 简化：忽略宽度/精度标记 */
            while (*p == '-' || *p == '+' || *p == '0' || *p == ' ' || *p == '#' ||
                   (*p >= '0' && *p <= '9')) p++;
            if (*p == 'l') p++;
        }
        if (*p == 's') {
            const char *s = va_arg(ap, const char *);
            if (!s) s = "(null)";
            while (*s) { if (o + 1 < cap) buf[o] = *s; o++; s++; }
        } else if (*p == 'c') {
            char c = (char)va_arg(ap, int);
            if (o + 1 < cap) buf[o] = c; o++;
        } else if (*p == 'd' || *p == 'i') {
            long v = va_arg(ap, int);
            char tmp[32]; int n, i;
            if (v < 0) { if (o + 1 < cap) buf[o] = '-'; o++; v = -v; }
            n = np_utoa(tmp, (unsigned long)v, 10, 0);
            for (i = 0; i < n; i++) { if (o + 1 < cap) buf[o] = tmp[i]; o++; }
        } else if (*p == 'u' || *p == 'x' || *p == 'X' || *p == 'p') {
            unsigned long v = (unsigned long)va_arg(ap, unsigned int);
            char tmp[32]; int n, i;
            int base = (*p == 'u') ? 10 : 16;
            n = np_utoa(tmp, v, base, (*p == 'X'));
            for (i = 0; i < n; i++) { if (o + 1 < cap) buf[o] = tmp[i]; o++; }
        } else if (*p) {
            if (o + 1 < cap) buf[o] = *p; o++;
        }
        p++;
    }
    if (o < cap) buf[o] = 0; else buf[cap - 1] = 0;
    return (int)o;
}

int snprintf(char *buf, size_t cap, const char *fmt, ...)
{
    va_list ap; int r;
    va_start(ap, fmt);
    r = np_snprintf_impl(buf, cap, fmt, ap);
    va_end(ap);
    return r;
}


/* ---- strcasecmp / strncasecmp ---- */
static int np_lower(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }

int strcasecmp(const char *a, const char *b)
{
    while (*a && np_lower((unsigned char)*a) == np_lower((unsigned char)*b)) { a++; b++; }
    return np_lower((unsigned char)*a) - np_lower((unsigned char)*b);
}

int strncasecmp(const char *a, const char *b, size_t n)
{
    while (n && *a && np_lower((unsigned char)*a) == np_lower((unsigned char)*b)) { a++; b++; n--; }
    if (!n) return 0;
    return np_lower((unsigned char)*a) - np_lower((unsigned char)*b);
}


/* ---- time()：不校验证书，返回 0 即可 ---- */
time_t time(time_t *t) { if (t) *t = (time_t)0; return (time_t)0; }

/* ---- ctype 表（newlib 语义：指针指向表头+1）---- */
#define NP_CT_U 0x01
#define NP_CT_L 0x02
#define NP_CT_D 0x04
#define NP_CT_S 0x08
#define NP_CT_P 0x10
#define NP_CT_C 0x20
#define NP_CT_X 0x40

static char np_ctype[257];
const char *__ctype_ptr = np_ctype + 1;
const char *__ctype_ptr__ = np_ctype + 1;

static void __attribute__((constructor)) np_ctype_fill(void)
{
    int i;
    for (i = 0; i < 257; i++) np_ctype[i] = 0;
    for (i = 0; i < 128; i++) {
        char f = 0;
        if (i < 32 || i == 127) f |= NP_CT_C;
        if (i >= 'A' && i <= 'Z') f |= NP_CT_U | NP_CT_X;
        if (i >= 'a' && i <= 'z') f |= NP_CT_L | NP_CT_X;
        if (i >= '0' && i <= '9') f |= NP_CT_D | NP_CT_X;
        if (i == ' ' || (i >= 9 && i <= 13)) f |= NP_CT_S;
        if (i > 32 && i < 127 && !(f & (NP_CT_D | NP_CT_U | NP_CT_L))) f |= NP_CT_P;
        np_ctype[i + 1] = f;
    }
}

/* ---- sscanf：只支持 PolarSSL 解析 ASN.1 时间用到的形式（数字与 %c）---- */
int sscanf(const char *s, const char *fmt, ...)
{
    va_list ap;
    int assigned = 0;
    if (!s || !fmt) return 0;
    va_start(ap, fmt);
    while (*fmt) {
        if (*fmt == '%') {
            int width = 0, cnt = 0, suppress = 0;
            fmt++;
            if (*fmt == '*') { suppress = 1; fmt++; }
            while (*fmt >= '0' && *fmt <= '9') {
                if (width > 100000) { va_end(ap); return assigned; }
                width = width * 10 + (*fmt - '0');
                fmt++;
            }
            if (*fmt == 'l') fmt++;
            if (*fmt == 'd' || *fmt == 'i' || *fmt == 'u') {
                int v = 0, sign = 1;
                while (*s == ' ' || *s == '\t') s++;
                if (*s == '-' || *s == '+') { if (*s == '-') sign = -1; s++; }
                while (*s >= '0' && *s <= '9' && (width == 0 || cnt < width)) {
                    v = v * 10 + (*s - '0'); s++; cnt++;
                }
                if (cnt == 0) break;
                if (!suppress) {
                    int *out = va_arg(ap, int *);
                    *out = v * sign;
                    assigned++;
                }
            } else if (*fmt == 'x' || *fmt == 'X') {
                unsigned v = 0;
                int d;
                while (width == 0 || cnt < width) {
                    if (*s >= '0' && *s <= '9') d = *s - '0';
                    else if (*s >= 'a' && *s <= 'f') d = *s - 'a' + 10;
                    else if (*s >= 'A' && *s <= 'F') d = *s - 'A' + 10;
                    else break;
                    v = v * 16u + (unsigned)d; s++; cnt++;
                }
                if (cnt == 0) break;
                if (!suppress) {
                    unsigned *out = va_arg(ap, unsigned *);
                    *out = v;
                    assigned++;
                }
            } else if (*fmt == 'c') {
                if (!*s) break;
                if (!suppress) {
                    char *out = va_arg(ap, char *);
                    *out = *s;
                    assigned++;
                }
                s++;
            } else if (*fmt == 's') {
                char *out = suppress ? 0 : va_arg(ap, char *);
                while (*s && *s != ' ' && *s != '\t' &&
                       (width == 0 || cnt < width)) {
                    if (out) *out++ = *s;
                    s++; cnt++;
                }
                if (cnt == 0) break;
                if (!suppress) { *out = 0; assigned++; }
            } else if (*fmt == '%') {
                if (*s != '%') break;
                s++;
            } else {
                break;
            }
            fmt++;
        } else {
            if (*fmt == ' ' || *fmt == '\t') {
                while (*s == ' ' || *s == '\t') s++;
                fmt++;
                continue;
            }
            if (*s != *fmt) break;
            s++; fmt++;
        }
    }
    va_end(ap);
    return assigned;
}


/* ---- rand / srand（PolarSSL 的 ctr_drbg 自检会用到）---- */
static unsigned long np_rand_seed = 12345;
void srand(unsigned int s) { np_rand_seed = s; }
int rand(void)
{
    np_rand_seed = np_rand_seed * 1103515245UL + 12345UL;
    return (int)((np_rand_seed >> 16) & 0x7FFF);
}


/* ==================================================================
 * raw_trace：完全不依赖 debug.c 的落盘追踪。
 * 用裸 lv2 syscall 801/803/804 直接写 /dev_hdd0/tmp/serve_trace.log，
 * 绕开所有日志封装与缓冲，用来定位 serve 线程到底走到哪一步。
 * ================================================================== */
#define NP_TRACE_PATH "/dev_hdd0/tmp/serve_r7.log"
#define NP_O_WRONLY 0x0001
#define NP_O_CREAT  0x0200
#define NP_O_APPEND 0x1000

static long np_sys(uint64_t n, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    register uint64_t r11 __asm__("r11") = n;
    register uint64_t r3 __asm__("r3") = a;
    register uint64_t r4 __asm__("r4") = b;
    register uint64_t r5 __asm__("r5") = c;
    register uint64_t r6 __asm__("r6") = d;
    register uint64_t r7 __asm__("r7") = e;
    register uint64_t r8 __asm__("r8") = f;
    __asm__ __volatile__("sc" : "+r"(r3)
        : "r"(r11), "r"(r4), "r"(r5), "r"(r6), "r"(r7), "r"(r8)
        : "r9", "r10", "r12", "memory");
    return (long)r3;
}

void raw_trace(const char *msg)
{
    int fd = -1;
    uint64_t written = 0;
    unsigned long n = 0;
    if (!msg) return;
    while (msg[n]) n++;
    if (np_sys(801, (uint64_t)(uintptr_t)NP_TRACE_PATH,
               NP_O_WRONLY | NP_O_CREAT | NP_O_APPEND,
               (uint64_t)(uintptr_t)&fd, (uint64_t)0666, 0, 0) != 0) return;
    if (fd < 0) return;
    np_sys(803, (uint64_t)fd, (uint64_t)(uintptr_t)msg, (uint64_t)n, (uint64_t)(uintptr_t)&written, 0, 0);
    np_sys(804, (uint64_t)fd, 0, 0, 0, 0, 0);
}

void raw_trace_u32(const char *prefix, unsigned int v)
{
    char buf[64];
    char tmp[12];
    int i = 0, j = 0;
    while (prefix && prefix[i] && i < 40) { buf[i] = prefix[i]; i++; }
    if (v == 0) buf[i++] = '0';
    else { while (v) { tmp[j++] = (char)('0' + v % 10); v /= 10; }
           while (j) buf[i++] = tmp[--j]; }
    buf[i++] = '\n';
    buf[i] = 0;
    raw_trace(buf);
}

/* ------------------------------------------------------------------
 * np_pl_trace -- r28 诊断钩子（PolarSSL 内部埋点接这里）
 *
 * PolarSSL 的 ssl_cli.c / rsa.c / bignum.c 在关键步骤调用它。r27 已把死点
 * 收窄到"首次 ssl_handshake 内部、第 6 次 BIO recv(333B) 之后"，这层埋点
 * 用来指认具体是哪一步：client_state / skx_verify_begin / rsa_verify_enter /
 * expmod_begin / expmod_end / skx_verify_ok。
 *
 * 走 debug_log（直接写文件、不做缓冲），所以停在哪个 tag 就是死在哪一步。
 * tag 用固定短串，v 是附带的数值（state 号、sig_len、返回码）。
 * ------------------------------------------------------------------ */
extern void debug_log(int level, const char *format, ...);

void np_pl_trace(int v, const char *tag)
{
    debug_log(2, "pl: %s v=%d", tag ? tag : "?", v);
}