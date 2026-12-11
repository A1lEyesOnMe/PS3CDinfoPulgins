#!/usr/bin/env python3
"""开发机侧：本机智能体（dsh）领取下一份待处理的测试报告。

默认只输出 agent 友好的摘要并打上 ack（防重复处理）；--json 输出原始报告；
--peek 只看不 ack；--list 列出所有未处理报告。

用法：
  python tools/consume_report.py --repo D:\\artifact-repo
  python tools/consume_report.py --repo ... --json
  python tools/consume_report.py --repo ... --list
"""

import argparse
import json
import os
import subprocess
import sys
from datetime import datetime, timezone
from pathlib import Path


def run(cmd, cwd=None, check=True):
    p = subprocess.run(cmd, cwd=cwd, text=True, capture_output=True)
    if check and p.returncode:
        raise RuntimeError(
            "命令失败: %s\n%s\n%s" % (" ".join(cmd), p.stdout, p.stderr)
        )
    return p.returncode, p.stdout.strip(), p.stderr.strip()


def is_git_repo(path):
    rc, out, _ = run(["git", "rev-parse", "--is-inside-work-tree"],
                     cwd=str(path), check=False)
    return rc == 0 and out == "true"


def pending(reports):
    items = []
    for p in sorted(reports.glob("*.json")):
        if p.stem.endswith(".ack"):
            continue
        ack = reports / ("%s.ack" % p.stem)
        if ack.exists():
            continue
        try:
            data = json.loads(p.read_text(encoding="utf-8"))
        except ValueError:
            continue
        if data.get("consumed"):
            continue
        items.append((p, data))
    items.sort(key=lambda x: x[1].get("finished_at", ""))
    return items


def agent_view(data):
    lines = [
        "## 待处理测试报告 %s" % data["build_id"],
        "状态: %s" % data["status"],
        "摘要: %s" % (data.get("summary") or "(无)"),
        "",
        "检查项:",
    ]
    for c in data.get("checks", []):
        lines.append("  [%s] %s — %s" % (
            c.get("status", "unknown"), c.get("name", "未命名"),
            c.get("detail", "")))
    if data.get("evidence"):
        lines += ["", "证据:"] + ["  %s" % e for e in data["evidence"]]
    lines += [
        "",
        "下一步：据此修改代码、重新编译，然后执行 publish_artifact.py "
        "--parent-report %s 发布新构建。" % data["build_id"],
    ]
    return "\n".join(lines)


def main():
    ap = argparse.ArgumentParser(description="领取下一份测试报告")
    ap.add_argument("--repo", required=True, type=Path, help="制品中继目录")
    ap.add_argument("--json", action="store_true", help="输出原始 JSON")
    ap.add_argument("--peek", action="store_true", help="只看不 ack")
    ap.add_argument("--list", action="store_true", help="列出所有未处理报告")
    ap.add_argument("--no-push", action="store_true")
    args = ap.parse_args()

    repo = args.repo.resolve()
    reports = repo / "reports"
    if not reports.is_dir():
        print("没有 reports/ 目录，当前无待处理报告")
        return 0

    items = pending(reports)
    if not items:
        print("没有待处理的测试报告")
        return 0

    if args.list:
        for p, d in items:
            print("%s\t%s\t%s" % (d["build_id"], d["status"],
                                  d.get("summary", "")))
        return 0

    path, data = items[0]
    if args.json:
        print(json.dumps(data, ensure_ascii=False, indent=2))
    else:
        print(agent_view(data))

    if args.peek:
        return 0

    ack = reports / ("%s.ack" % data["build_id"])
    ack.write_text(json.dumps({
        "acked_at": datetime.now(timezone.utc).isoformat(),
        "by": "dsh",
    }, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    print("\n[已标记处理中：%s]" % ack.name)

    if not args.no_push and is_git_repo(repo):
        run(["git", "-c", "user.name=dev-agent",
             "-c", "user.email=dev@localhost",
             "add", "reports/"], cwd=str(repo))
        run(["git", "-c", "user.name=dev-agent",
             "-c", "user.email=dev@localhost",
             "commit", "-m", "chore(report): ack %s" % data["build_id"]],
            cwd=str(repo), check=False)
        run(["git", "push"], cwd=str(repo))
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception as exc:
        print("领取报告失败: %s" % exc, file=sys.stderr)
        sys.exit(1)
