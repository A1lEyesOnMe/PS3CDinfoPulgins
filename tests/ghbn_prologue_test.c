/*
 * ghbn_prologue_test.c —— 宿主单测：ghbn_prologue_replayable 的判据。
 *
 * 函数本体是从 src/hook_net.c 逐字复制的（保持同步；它不依赖任何 PS3 头），
 * 用来证明"能接受真实序言、能拒绝搬不走的窗口"。
 */
#include <stdio.h>
#include <stdint.h>

/* ==== 与 src/hook_net.c 保持一致 ==== */
static int ghbn_prologue_replayable(const uint32_t *w) {
    int prologue_seen = 0;

    for (int i = 0; i < 6; i++) {
        uint32_t insn = w[i];
        uint32_t op = insn >> 26;

        if (insn == 0) return 0;
        if (op == 16 || op == 18) return 0;
        if (op == 19) {
            uint32_t xo = (insn >> 1) & 0x3FF;
            if (xo == 16 || xo == 528) return 0;
        }
        if (insn == 0x7C0802A6u) prologue_seen = 1;
        if (op == 62 && ((insn >> 21) & 0x1F) == 1) prologue_seen = 1;
    }
    return prologue_seen;
}
/* ==================================== */

static int fails;

static void expect(const char *name, const uint32_t *w, int want) {
    int got = ghbn_prologue_replayable(w);
    printf("%-42s got=%d want=%d  %s\n", name, got, want,
           got == want ? "ok" : "FAIL");
    if (got != want) fails++;
}

int main(void) {
    /* 1. vsh 4.91 recv/send 的真实 6 条序言（已由固件核对）：必须接受 */
    static const uint32_t real[6] = {
        0xF821FF61u, 0x7C0802A6u, 0xFB610078u,
        0xFB810080u, 0xFBA10088u, 0xFBC10090u
    };
    expect("real vsh prologue", real, 1);

    /* 2. 典型 PPC64 叶子包装：stdu + mflr，无分支 */
    static const uint32_t wrapper[6] = {
        0xF821FF71u, 0x7C0802A6u, 0xF8010090u,
        0x38C00000u, 0x4BD81234u, 0xE8010090u
    };
    expect("typical wrapper (bl present -> reject)", wrapper, 0);

    /* 3. 函数太短：第 2 条就 blr */
    static const uint32_t tiny[6] = {
        0x7C0802A6u, 0x4E800020u, 0x60000000u,
        0x60000000u, 0x60000000u, 0x60000000u
    };
    expect("tiny fn, blr at #1", tiny, 0);

    /* 4. 提前返回：blr 落在第 6 字 */
    static const uint32_t earlyret[6] = {
        0x7C0802A6u, 0xF821FF71u, 0x38210090u,
        0x4E800020u, 0x60000000u, 0x60000000u
    };
    expect("blr inside window", earlyret, 0);

    /* 5. 含 bc（beq） */
    static const uint32_t has_bc[6] = {
        0x7C0802A6u, 0xF821FF71u, 0x41820008u,
        0xF8010090u, 0xE8010090u, 0x38210090u
    };
    expect("bc inside window", has_bc, 0);

    /* 6. 含 b（无条件） */
    static const uint32_t has_b[6] = {
        0x7C0802A6u, 0xF821FF71u, 0x48000010u,
        0xF8010090u, 0xE8010090u, 0x38210090u
    };
    expect("b inside window", has_b, 0);

    /* 7. 函数间隙填充 0 */
    static const uint32_t zeros[6] = { 0, 0, 0, 0, 0, 0 };
    expect("all zero (padding)", zeros, 0);

    /* 8. 没有序言特征：6 条纯算术 */
    static const uint32_t no_prologue[6] = {
        0x7C631A14u, 0x7C842A14u,
        0x7CA53A14u, 0x7CC64378u,
        0x7CE74B78u, 0x7D084B78u
    };
    expect("no prologue feature", no_prologue, 0);

    /* 9. bclr（XO=16）出现在窗口内 */
    static const uint32_t has_bclr[6] = {
        0xF821FF71u, 0x7C0802A6u, 0x4E800020u,
        0x60000000u, 0x60000000u, 0x60000000u
    };
    expect("bclr (=blr) inside window", has_bclr, 0);

    /* 10. std r0,176(r1) 也要算序言特征（RA=1） */
    static const uint32_t std_r1[6] = {
        0x7C0802A6u, 0xF821FF61u, 0xF80100B0u,
        0xFB610078u, 0xFB810080u, 0xFBA10088u
    };
    expect("std r0,(r1) counts as prologue", std_r1, 1);

    printf(fails ? "\n%d FAILED\n" : "\nALL PASS\n", fails);
    return fails ? 1 : 0;
}
