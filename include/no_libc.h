/*
 * no_libc.h -- 让 PRX 带上零 libc 依赖的最小替代实现
 *
 * 背景（2026-12-09 实机）：
 *   链接 -lc_stub 会让模块声明导入 sys_libc；VSH 里没有这个模块，
 *   sys_prx_start_module 解析导入失败 → module_start 永不执行，
 *   表现与"插件没被加载"完全一致（三种签名、两套链接参数都救不回来）。
 *   上游 simple-cd-info 用 -nodefaultlibs + -fno-builtin-* 规避，导入表里
 *   只剩 sysPrxForUser / sys_fs / sys_net。
 *
 * 用法：
 *   1) 编译加 -nodefaultlibs -fno-builtin-printf -fno-builtin-sprintf
 *              -fno-builtin-snprintf -fno-builtin-vsnprintf
 *   2) 链接不要带 -lc_stub
 *   3) 需要这些函数的 TU 里 #include "no_libc.h"（放最前或放最后都行，
 *      但必须在调用点之前可见）
 *
 * 注意：只为 PRX 体积/导入表服务，不做边界检查优化；参数语义与 C 标准一致。
 */
#ifndef NO_LIBC_H
#define NO_LIBC_H

#include <stddef.h>
#include <stdint.h>

/* ---- string.h 子集 ---- */
static inline size_t nl_strlen(const char *s)
{
    size_t n = 0;
    if (!s) return 0;
    while (s[n]) n++;
    return n;
}

static inline int nl_strcmp(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

static inline int nl_strncmp(const char *a, const char *b, size_t n)
{
    while (n && *a && *a == *b) { a++; b++; n--; }
    if (!n) return 0;
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

static inline char *nl_strcpy(char *d, const char *s)
{
    char *r = d;
    while ((*d++ = *s++) != 0) { }
    return r;
}

static inline char *nl_strncpy(char *d, const char *s, size_t n)
{
    char *r = d;
    while (n && *s) { *d++ = *s++; n--; }
    while (n) { *d++ = 0; n--; }
    return r;
}

static inline char *nl_strchr(const char *s, int c)
{
    while (*s) { if (*s == (char)c) return (char *)s; s++; }
    return (c == 0) ? (char *)s : 0;
}

/* ---- 内存操作 ---- */
static inline void *nl_memcpy(void *d, const void *s, size_t n)
{
    unsigned char *dp = (unsigned char *)d;
    const unsigned char *sp = (const unsigned char *)s;
    while (n--) *dp++ = *sp++;
    return d;
}

static inline void *nl_memmove(void *d, const void *s, size_t n)
{
    unsigned char *dp = (unsigned char *)d;
    const unsigned char *sp = (const unsigned char *)s;
    if (dp == sp || n == 0) return d;
    if (dp < sp) { while (n--) *dp++ = *sp++; }
    else {
        dp += n; sp += n;
        while (n--) *--dp = *--sp;
    }
    return d;
}

static inline void *nl_memset(void *d, int c, size_t n)
{
    unsigned char *dp = (unsigned char *)d;
    while (n--) *dp++ = (unsigned char)c;
    return d;
}

static inline int nl_memcmp(const void *a, const void *b, size_t n)
{
    const unsigned char *x = (const unsigned char *)a;
    const unsigned char *y = (const unsigned char *)b;
    while (n--) { if (*x != *y) return (int)*x - (int)*y; x++; y++; }
    return 0;
}

static inline char *nl_strstr(const char *h, const char *n)
{
    size_t nl;
    if (!h || !n) return 0;
    nl = nl_strlen(n);
    if (nl == 0) return (char *)h;
    while (*h) {
        if (nl_strncmp(h, n, nl) == 0) return (char *)h;
        h++;
    }
    return 0;
}

static inline void *nl_memchr(const void *s, int c, size_t n)
{
    const unsigned char *p = (const unsigned char *)s;
    while (n--) { if (*p == (unsigned char)c) return (void *)p; p++; }
    return 0;
}

static inline char *nl_strrchr(const char *s, int c)
{
    const char *last = 0;
    while (*s) { if (*s == (char)c) last = s; s++; }
    if (c == 0) return (char *)s;
    return (char *)last;
}

static inline char *nl_strcat(char *d, const char *s)
{
    char *r = d;
    while (*d) d++;
    while ((*d++ = *s++) != 0) { }
    return r;
}

/* ---- crt 需要，但 PRX 里没有析构需求 ---- */
static inline int nl_cxa_atexit(void (*func)(void *), void *arg, void *dso)
{
    (void)func; (void)arg; (void)dso;
    return 0;
}

/* 把这些名字直接映射掉，源码不用改 */
#define strlen  nl_strlen
#define strcmp  nl_strcmp
#define strncmp nl_strncmp
#define strcpy  nl_strcpy
#define strncpy nl_strncpy
#define strchr  nl_strchr
#define memcpy  nl_memcpy
#define memmove nl_memmove
#define memset  nl_memset
#define memcmp  nl_memcmp
#define strstr  nl_strstr
#define memchr  nl_memchr
#define strrchr nl_strrchr
#define strcat  nl_strcat
#define __cxa_atexit nl_cxa_atexit

#endif /* NO_LIBC_H */
