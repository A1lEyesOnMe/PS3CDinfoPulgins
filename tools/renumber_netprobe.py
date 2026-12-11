#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""netprobe.c 重构：
   1) 删掉已无效的 L2 门控段（12-08 已证 sys_net_if_ctl 必挂，且与 L3 重复）
   2) 级别整体下移一位：L3->L2, L4->L3, L5->L4, L6->L5（L7 探针另成一文件，占 L6）
   3) 所有 socket 错误改用 sys_net_errno（newlib 的 errno 在 PS3 上不会被设置）
   改前备份到 tests/netprobe/netprobe.c.bak"""
import io, re, sys

P = r"D:\PS3CDinfoPulgins\tests\netprobe\netprobe.c"
text = io.open(P, encoding="utf-8").read()
io.open(P + ".bak", "w", encoding="utf-8").write(text)

# ---- 1. 删除 L2 门控段（从标记行到其 #endif）----
start = text.find("#if NETPROBE_LEVEL >= 2 && NETPROBE_LEVEL < 6")
if start < 0:
    print("FAIL: L2 block not found", file=sys.stderr); sys.exit(1)
end = text.find("#endif", start)
end = text.find("\n", end) + 1
removed = text[start:end]
text = text[:start] + text[end:]
print("removed L2 block, %d bytes" % len(removed))

# ---- 2. 级别下移（先改守卫，再改日志标签，顺序都是降序）----
text = text.replace("#if NETPROBE_LEVEL >= 3 && NETPROBE_LEVEL < 6",
                    "#if NETPROBE_LEVEL >= 2 && NETPROBE_LEVEL < 5")
text = text.replace("#if NETPROBE_LEVEL >= 4", "#if NETPROBE_LEVEL >= 3")
text = text.replace("#if NETPROBE_LEVEL >= 5", "#if NETPROBE_LEVEL >= 4")
text = text.replace("#if NETPROBE_LEVEL >= 6", "#if NETPROBE_LEVEL >= 5")

# 日志标签降序替换
for old, new in (("L6:", "L5:"), ("L5:", "L4:"), ("L4:", "L3:"), ("L3:", "L2:")):
    text = text.replace(old, new)
# 注释里的级别区间说明
text = text.replace("#endif /* L5 */", "#endif /* L4 */")
text = text.replace("#endif /* L4 */\n        }", "#endif /* L3 */\n        }")

# ---- 3. errno -> sys_net_errno ----
before = text.count("(unsigned int)errno")
text = text.replace("(unsigned int)errno", "(unsigned int)sys_net_errno")
print("errno -> sys_net_errno: %d sites" % before)

note = """
/* 2026-12-09：PS3 的 socket 错误码在 sys_net_errno，newlib 的 errno 不会被设置。
 * 此前所有 "FAILED errno=" 日志实际打的是 0 或陈旧值，不可信。 */
"""
anchor = "#define LOG_PATH"
text = text.replace(anchor, note.lstrip("\n") + anchor, 1)

io.open(P, "w", encoding="utf-8").write(text)
print("written", P, len(text), "bytes")
