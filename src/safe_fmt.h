#ifndef SAFE_FMT_H
#define SAFE_FMT_H

/*
 * VSH 裸线程安全的 snprintf 替代（header-only static inline，
 * 宿主机测试套件的链接清单不用动）。
 *
 * 真机实证（2026-12-06，M6 挂死轮）：serve 线程在 amg_cache_refresh 里
 * 调 toc_discid_str → snprintf → newlib stdio/_REENT 锁死锁 → 整个 VSH
 * 进程挂（ping 通、80/21/8790 应用层全死）。debug.c 与 amg_server.c 早已
 * 各自手写格式化绕开，但 toc_reader.c / musicbrainz.c 的 snprintf/sscanf
 * 从未在真机跑过，本轮第一次执行就踩响。本头文件给它们提供共享实现。
 *
 * 语义与 snprintf 一致：返回值 = 不含 NUL 的"应写长度"，
 * 调用方的 `ret < 0 || (size_t)ret >= size` 截断判断可直接沿用。
 * 支持：%s、%d、%u、%x（含宽度补零、l/ll 修饰）、%%。
 * 未知格式符原样输出 "%字符" 且不消费参数（与 debug.c 行为一致）。
 */
#include <stdarg.h>
#include <stdint.h>
#include <stddef.h>

static inline size_t safe_fmt_put_(char *out, size_t cap, size_t pos, char c) {
    /* pos 饱和在 cap-1，保证末尾 out[pos]='\0' 永远合法 */
    if (pos + 1 < cap) { out[pos] = c; return pos + 1; }
    return pos;
}

static inline size_t safe_fmt_num_(char *out, size_t cap, size_t pos,
                                   int *need, uint64_t v, int base, int pad) {
    char tmp[24];
    int n = 0;
    static const char digits[] = "0123456789abcdef";
    int total;

    do { tmp[n++] = digits[v % (uint64_t)base]; v /= (uint64_t)base; } while (v);
    total = (pad > n) ? pad : n;
    *need += total;
    while (total > n) { pos = safe_fmt_put_(out, cap, pos, '0'); total--; }
    while (n > 0) { pos = safe_fmt_put_(out, cap, pos, tmp[--n]); }
    return pos;
}

static inline int safe_snprintf(char *out, size_t cap, const char *fmt, ...) {
    va_list ap;
    size_t pos = 0;
    int need = 0;
    const char *p;

    va_start(ap, fmt);
    for (p = fmt; *p; p++) {
        int pad, is_long;
        if (*p != '%') { need++; pos = safe_fmt_put_(out, cap, pos, *p); continue; }
        p++;
        if (!*p) break;
        pad = 0;
        while (*p >= '0' && *p <= '9') { pad = pad * 10 + (*p - '0'); p++; }
        is_long = 0;
        if (*p == 'l') { is_long = 1; p++; if (*p == 'l') p++; }
        switch (*p) {
        case 's': {
            const char *s = va_arg(ap, const char *);
            if (!s) s = "(null)";
            for (; *s; s++) { need++; pos = safe_fmt_put_(out, cap, pos, *s); }
            break;
        }
        case 'd': {
            long long v = is_long ? va_arg(ap, long long)
                                  : (long long)va_arg(ap, int);
            uint64_t mag;
            if (v < 0) {
                need++; pos = safe_fmt_put_(out, cap, pos, '-');
                mag = (uint64_t)(-(v + 1)) + 1;   /* 避免 LLONG_MIN 取反溢出 */
                if (pad > 0) pad--;
            } else {
                mag = (uint64_t)v;
            }
            pos = safe_fmt_num_(out, cap, pos, &need, mag, 10, pad);
            break;
        }
        case 'u':
            pos = safe_fmt_num_(out, cap, pos, &need,
                                is_long ? va_arg(ap, unsigned long long)
                                        : (uint64_t)va_arg(ap, unsigned int),
                                10, pad);
            break;
        case 'x':
            pos = safe_fmt_num_(out, cap, pos, &need,
                                is_long ? va_arg(ap, unsigned long long)
                                        : (uint64_t)va_arg(ap, unsigned int),
                                16, pad);
            break;
        case '%':
            need++; pos = safe_fmt_put_(out, cap, pos, '%');
            break;
        default:
            need += 2;
            pos = safe_fmt_put_(out, cap, pos, '%');
            pos = safe_fmt_put_(out, cap, pos, *p);
            break;
        }
    }
    va_end(ap);
    if (cap > 0) out[pos] = '\0';
    return need;
}

#endif /* SAFE_FMT_H */
