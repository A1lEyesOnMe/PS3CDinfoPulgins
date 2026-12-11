/*
 * sim_main.c —— 驱动 hook_sim.S 的三个函数，验证
 * "覆盖入口 24 字节 -> hooked -> 经描述符调 resume -> 回 entry+24" 全链路。
 *
 * 必须用 -mabi=elfv1 编译，否则 &vsh_fn 拿到的是代码而不是 .opd 描述符。
 * 构建/运行见 run.sh。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <sys/mman.h>

typedef struct {
    uint64_t entry;
    uint64_t toc;
    uint64_t env;
} Desc;

extern void vsh_fn(void);
extern void hooked(void);
extern void resume(void);
extern uint32_t resume_target;
extern Desc     dsc_resume;

#define PROBE_PAGE 0x50000000UL
#define SENTINEL_TOC 0x1122334455667788ULL

static int fail(const char *what) {
    perror(what);
    return 1;
}

int main(void) {
    Desc *vd = (Desc *)(void *)vsh_fn;   /* 目标（vsh recv）描述符 */
    Desc *hd = (Desc *)(void *)hooked;   /* 本插件 hook 函数描述符 */
    Desc *rd = (Desc *)(void *)resume;   /* 静态 resume stub 描述符 */

    /* .opd 位于可写段：把 vsh_fn 描述符的 TOC 改成一个跟谁都不像的哨兵值，
     * 这样 "resume 前缀必须把目标 TOC 装回来" 才不是巧合。
     * （链接期写成哨兵会让 bfd 报 ".opd is not a regular array" 。）
     * .opd 落在 GNU_RELRO 里，链接后已置只读，得先放开写权限。 */
    long ps = sysconf(_SC_PAGESIZE);
    if (ps <= 0) return fail("sysconf(_SC_PAGESIZE)");
    {
        uintptr_t dp  = (uintptr_t)vd & ~((uintptr_t)ps - 1);
        uintptr_t dend = ((uintptr_t)vd + sizeof(Desc) + (uintptr_t)ps - 1) &
                         ~((uintptr_t)ps - 1);
        if (mprotect((void *)dp, dend - dp, PROT_READ | PROT_WRITE) != 0)
            return fail("mprotect .opd (RELRO)");
    }
    vd->toc = SENTINEL_TOC;

    printf("vd=%p entry=%#llx toc=%#llx\n", (void *)vd,
           (unsigned long long)vd->entry, (unsigned long long)vd->toc);
    printf("hd=%p entry=%#llx toc=%#llx\n", (void *)hd,
           (unsigned long long)hd->entry, (unsigned long long)hd->toc);
    printf("rd=%p entry=%#llx toc=%#llx\n", (void *)rd,
           (unsigned long long)rd->entry, (unsigned long long)rd->toc);

    /* ELFv1 健全性：描述符里的 entry 必须是像样的代码地址，
     * 不是机器码本身（机器码前缀是 0xF821FF61 = 2480 万兆，不像地址）。 */
    if (vd->entry < 0x10000000ULL || vd->entry > 0x20000000ULL) {
        fprintf(stderr, "ABI: vd->entry %#llx looks like code, not an "
                        "address -- rebuild with -mabi=elfv1\n",
                (unsigned long long)vd->entry);
        return 1;
    }
    if (vd->toc != SENTINEL_TOC) {
        fprintf(stderr, "ABI: vd->toc %#llx != sentinel -- descriptor not "
                        "from .opd\n", (unsigned long long)vd->toc);
        return 1;
    }

    void *page = mmap((void *)PROBE_PAGE, 0x1000, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (page != (void *)PROBE_PAGE)
        return fail("mmap probe page");
    *(volatile uint64_t *)(PROBE_PAGE + 0) = vd->toc;   /* expected_toc */

    /* resume 落点 = entry + 24；描述符里的 toc 用目标自己的（哨兵） */
    resume_target    = (uint32_t)vd->entry + 24u;
    dsc_resume.entry = rd->entry;
    dsc_resume.toc   = vd->toc;
    dsc_resume.env   = 0;

    /* 入口跳转：lis r2 / ori r2 / lis r12 / ori r12 / mtctr / bctr，
     * 与 hook_net.c 的 ppc_load_toc_and_jump 相同编码 */
    const uint32_t plugin_toc = 0x12340000u;   /* 故意与目标 TOC 不同 */
    const uint32_t hent       = (uint32_t)hd->entry;
    uint32_t patch[6];
    patch[0] = 0x3C400000u | ((plugin_toc >> 16) & 0xFFFFu);
    patch[1] = 0x60420000u | (plugin_toc & 0xFFFFu);
    patch[2] = 0x3D800000u | ((hent >> 16) & 0xFFFFu);
    patch[3] = 0x618C0000u | (hent & 0xFFFFu);
    patch[4] = 0x7D8903A6u;   /* mtctr r12 */
    patch[5] = 0x4E800420u;   /* bctr      */

    /* 只保护真正覆盖 entry..entry+24 的那一页（或两页），
     * 不要再硬取 0x2000 —— 越出 segment 末尾就是 ENOMEM。 */
    uintptr_t ep  = (uintptr_t)vd->entry;
    uintptr_t pg  = ep & ~((uintptr_t)ps - 1);
    uintptr_t end = (ep + sizeof(patch) + (uintptr_t)ps - 1) &
                    ~((uintptr_t)ps - 1);
    printf("mprotect %#lx..%#lx (%lu bytes)\n", (unsigned long)pg,
           (unsigned long)end, (unsigned long)(end - pg));
    if (mprotect((void *)pg, end - pg, PROT_READ | PROT_WRITE | PROT_EXEC) != 0)
        return fail("mprotect text");

    memcpy((void *)ep, patch, sizeof(patch));
    __builtin___clear_cache((char *)ep, (char *)ep + sizeof(patch));

    /* 像 VSH 那样经描述符调用被打了补丁的入口 */
    Desc call = { vd->entry, vd->toc, 0 };
    int (*fp)(int, int, int, int) = (int (*)(int, int, int, int))(void *)&call;
    int r = fp(1, 2, 3, 4);

    printf("SIM result=%d (expect 10)", r);
    if (r == 10)               printf("  -> OK: patch/hooked/resume/r2/sp all good\n");
    else if (r == -1)          printf("  -> FAIL: r2 not restored (toc check)\n");
    else if (r == -2)          printf("  -> FAIL: stack frame not balanced\n");
    else                       printf("  -> FAIL: args/return path broken\n");
    return r == 10 ? 0 : 2;
}
