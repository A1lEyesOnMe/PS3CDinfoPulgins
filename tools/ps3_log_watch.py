#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
ps3_log_watch.py — PS3 CD Info Plugin 实时日志滚动查看器

用途
----
把插件写进 /dev_hdd0/tmp/cd_plugin_debug.log 的内容滚动显示出来，
关键事件高亮，并在退出时给出一份结构化摘要（hook 状态、discid、TOC、
元数据/封面缓存等）。

两种取数方式（对应两种真机接入档位）：

  1) 本地文件（L0 文件摆渡，网络不通时用）：
       python ps3_log_watch.py --file cd_plugin_debug.log
     你从 PS3 取回日志文件放在本地，脚本读完即显示摘要后退出。
     若文件还在增长（例如同步工具在写），加 --follow 持续跟随。

  2) webMAN HTTP（L1 直连，网络通了用）：
       python ps3_log_watch.py --host 192.168.1.23
     每 --interval 秒通过 webMAN 的 HTTP 服务读一次日志，只显示新增行，
     等价于准实时 tail -f。

增量读取原理
------------
脚本记录"上次读到第几个字节"。每轮只读该偏移之后的新字节，因此：
  - 同一个文件被追加：只显示新行，不重复刷屏；
  - 文件被替换/截断（你重新取了一份）：检测到大小变小，自动从头开始。

用法示例
--------
  python ps3_log_watch.py --file cd_plugin_debug.log
  python ps3_log_watch.py --file cd_plugin_debug.log --follow
  python ps3_log_watch.py --file cd_plugin_debug.log --tail 40
  python ps3_log_watch.py --host 192.168.1.23 --interval 2
  python ps3_log_watch.py --host 192.168.1.23 --filter 'status|Cover|ERROR'
  python ps3_log_watch.py --file cd_plugin_debug.log --no-color

按 Ctrl+C 退出，退出时自动打印摘要。
"""

import argparse
import os
import re
import time
import urllib.error
import urllib.request

# ---------------------------------------------------------------------------
# ANSI 颜色。Windows 10+ 的终端与 Git Bash 都支持；--no-color 可关闭。
# ---------------------------------------------------------------------------
RESET = "\033[0m"
BOLD = "\033[1m"
DIM = "\033[2m"
RED = "\033[91m"
GREEN = "\033[92m"
YELLOW = "\033[93m"
MAGENTA = "\033[95m"
CYAN = "\033[96m"


class Highlighter:
    """按整行内容判定类别并着色，比逐片段替换更可靠。"""

    def __init__(self, enabled=True):
        self.enabled = enabled

    def paint(self, text, color):
        if not self.enabled or not color:
            return text
        return color + text + RESET

    def classify(self, line):
        """返回 (类别名, 颜色)。类别名同时用于摘要统计。"""
        if "[ERROR]" in line or "FAILED" in line or "failed" in line or "FAIL " in line:
            return "error", RED
        if "=== env:" in line:
            return "env", CYAN + BOLD
        if "=== status[" in line:
            return "status", CYAN
        if "TOC read:" in line or "TOC from query:" in line:
            return "toc", YELLOW
        if "discid" in line.lower():
            return "discid", YELLOW
        if "Cover" in line:
            return "cover", GREEN
        if "MB:" in line or "MB query" in line:
            return "mb", MAGENTA
        if line.startswith("NOTIFY:"):
            return "notify", DIM
        return "other", None

    def render(self, line):
        kind, color = self.classify(line)
        if kind in ("env", "status", "error"):
            return self.paint(line, BOLD + (color or ""))
        return self.paint(line, color)

    def short_tag(self, kind):
        return {
            "error": "[!] ",
            "env": "[=] ",
            "status": "[S] ",
            "toc": "[T] ",
            "discid": "[D] ",
            "cover": "[C] ",
            "mb": "[M] ",
        }.get(kind, "")


HL = Highlighter()


class LogSummary:
    """从日志中抽取关键状态，退出时打印。"""

    def __init__(self):
        self.counts = {}
        self.env = None
        self.last_status = None
        self.toc_line = None
        self.mb_line = None
        self.cover_line = None
        self.errors = []

    def feed(self, line):
        kind, _ = HL.classify(line)
        self.counts[kind] = self.counts.get(kind, 0) + 1
        if kind == "env":
            self.env = line.strip()
        elif kind == "status":
            self.last_status = line.strip()
        elif kind == "toc" and self.toc_line is None:
            self.toc_line = line.strip()
        elif kind == "mb":
            self.mb_line = line.strip()
        elif kind == "cover" and self.cover_line is None:
            self.cover_line = line.strip()
        elif kind == "error":
            self.errors.append(line.strip())

    def report(self):
        print("\n" + "=" * 68)
        print("日志摘要")
        print("=" * 68)

        def show(label, value):
            print("  %-10s %s" % (label, value if value else HL.paint("（未出现）", DIM)))

        show("环境", self.env)
        show("TOC", self.toc_line)
        show("discid", self.last_status)
        show("元数据", self.mb_line)
        show("封面", self.cover_line)

        # 从状态行拆出 hook 安装情况，单独判断，省得用户读长串
        if self.last_status:
            m = re.search(r"hooks recv=(\w+) send=(\w+) dns=(\w+)", self.last_status)
            if m:
                ok = all(v == "OK" for v in m.groups())
                verdict = "全部 OK" if ok else "存在 FAIL：hook 未全部装上"
                print("  %-10s %s" % ("hook 总评",
                      HL.paint(verdict, GREEN if ok else RED)))

        err_n = self.counts.get("error", 0)
        print("  %-10s %s" % ("ERROR 数", HL.paint(str(err_n), RED if err_n else GREEN)))
        for e in self.errors[:5]:
            print("      " + HL.paint(e, RED))
        if err_n > 5:
            print("      ... 另有 %d 条" % (err_n - 5))

        total = sum(self.counts.values())
        print("  %-10s %d 行（%s）" % (
            "总行数", total,
            ", ".join("%s=%d" % (k, v) for k, v in sorted(self.counts.items()))))
        print("=" * 68)


def read_local(path, offset, timeout):
    """读本地文件从 offset 起的新内容。返回 (字节行列表, 新偏移)。"""
    if not os.path.isfile(path):
        return [], offset
    size = os.path.getsize(path)
    if size < offset:  # 文件被替换或清空，从头重来
        offset = 0
    if size == offset:
        return [], offset
    with open(path, "rb") as f:
        f.seek(offset)
        data = f.read()
    return data.splitlines(keepends=True), size


def read_http(host, offset, timeout):
    """经 webMAN HTTP 读日志。webMAN 把 PS3 文件系统映射为 HTTP 路径。"""
    url = "http://%s/dev_hdd0/tmp/cd_plugin_debug.log" % host
    try:
        with urllib.request.urlopen(url, timeout=timeout) as resp:
            data = resp.read()
    except (urllib.error.URLError, OSError):
        return [], offset
    if len(data) < offset:  # PS3 上日志被重建
        offset = 0
    if len(data) == offset:
        return [], offset
    return data[offset:].splitlines(keepends=True), len(data)


def decode(raw):
    """日志主体是 ASCII，专辑名可能 UTF-8；GBK 兜底。"""
    if isinstance(raw, str):
        return raw.rstrip("\r\n")
    for enc in ("utf-8", "gbk", "latin-1"):
        try:
            return raw.decode(enc).rstrip("\r\n")
        except UnicodeDecodeError:
            continue
    return raw.decode("utf-8", errors="replace").rstrip("\r\n")


def parse_args():
    p = argparse.ArgumentParser(
        description="PS3 CD Info Plugin 日志滚动查看器",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="本地取文件用 --file；网络通了用 --host。Ctrl+C 退出并打印摘要。")
    src = p.add_mutually_exclusive_group(required=True)
    src.add_argument("--file", metavar="PATH", help="本地日志文件路径（L0 摆渡）")
    src.add_argument("--host", metavar="IP", help="PS3 内网 IP（经 webMAN HTTP 直连）")
    p.add_argument("--interval", type=float, default=2.0,
                   help="HTTP 轮询间隔秒数（默认 2）")
    p.add_argument("--tail", type=int, default=0,
                   help="启动后只显示最后 N 行（默认 0 表示全部）")
    p.add_argument("--filter", metavar="REGEX",
                   help="只显示匹配该正则的行（摘要仍统计全部）")
    p.add_argument("--follow", action="store_true",
                   help="本地文件模式持续跟随新增；默认读完即退出")
    p.add_argument("--no-color", action="store_true", help="关闭 ANSI 颜色")
    return p.parse_args()


def main():
    args = parse_args()
    HL.enabled = not args.no_color
    summary = LogSummary()

    offset = 0
    first = True
    pattern = re.compile(args.filter) if args.filter else None

    print(HL.paint("PS3 CD Info Plugin 日志监视启动", CYAN + BOLD), flush=True)
    if args.file:
        print(HL.paint("  来源: 本地文件 %s" % args.file, DIM), flush=True)
    else:
        print(HL.paint("  来源: HTTP %s/dev_hdd0/tmp/cd_plugin_debug.log" % args.host, DIM),
              flush=True)
    print(HL.paint("  Ctrl+C 退出并打印摘要", DIM), flush=True)

    # 本地模式默认读完即退出；HTTP 模式默认持续跟随
    keep_watching = bool(args.host) or args.follow

    try:
        while True:
            if args.file:
                chunks, offset = read_local(args.file, offset, args.interval)
            else:
                chunks, offset = read_http(args.host, offset, 5)
                if not chunks:
                    print(HL.paint("  ... 等待 PS3 响应", DIM))

            if chunks:
                # --tail：仅在首轮对读到的初始内容截断到最后 N 行
                if first and args.tail and len(chunks) > args.tail:
                    chunks = chunks[-args.tail:]
                for raw in chunks:
                    line = decode(raw)
                    summary.feed(line)
                    if pattern and not pattern.search(line):
                        continue
                    kind, _ = HL.classify(line)
                    prefix = HL.short_tag(kind) if HL.enabled else ""
                    print(prefix + HL.render(line), flush=True)

            first = False
            if not keep_watching:
                break
            time.sleep(args.interval if args.host else 0.5)
    except KeyboardInterrupt:
        pass
    finally:
        summary.report()


if __name__ == "__main__":
    main()
