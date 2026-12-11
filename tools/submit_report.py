#!/usr/bin/env python3
"""测试机侧：把一次 PS3 实测结果写成智能体可直接消费的结构化报告。

工作Buddy 在测试结束后调用它；报告既有人读的 .md，也有机器读的 .json。
后者是本机智能体（dsh）下一轮改代码的直接输入。

用法：
  python tools/submit_report.py --repo D:\\artifact-repo --build-id <id> \\
      --status fail --checks checks.json --summary "封面槽位 10 没出来" \\
      --evidence shots/slot10.png --log ps3_run.log

checks.json 是数组，每项至少含 name / status / detail：
  [{"name":"插件加载","status":"pass","detail":""},
   {"name":"封面槽位10","status":"fail","detail":"XMB 显示占位图"}]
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


def atomic_write(path, text):
    tmp = path.with_suffix(path.suffix + ".tmp")
    tmp.write_text(text, encoding="utf-8")
    os.replace(tmp, path)


def render_md(report):
    lines = [
        "# 测试报告 %s" % report["build_id"],
        "",
        "- 状态: **%s**" % report["status"],
        "- 时间: %s" % report["finished_at"],
        "- 摘要: %s" % report["summary"],
        "",
        "## 检查项",
        "",
    ]
    for c in report["checks"]:
        lines.append("- [%s] %s — %s" % (
            c.get("status", "unknown"),
            c.get("name", "未命名"),
            c.get("detail", ""),
        ))
    if report["evidence"]:
        lines += ["", "## 证据", ""]
        lines += ["- %s" % e for e in report["evidence"]]
    if report["logs"]:
        lines += ["", "## 日志", "", "```text", report["logs"][-6000:], "```"]
    lines.append("")
    return "\n".join(lines)


def main():
    ap = argparse.ArgumentParser(description="提交 PS3 测试报告")
    ap.add_argument("--repo", required=True, type=Path, help="制品中继目录")
    ap.add_argument("--build-id", required=True, help="被测构建号")
    ap.add_argument("--status", required=True,
                    choices=["pass", "fail", "error"],
                    help="pass=全部通过 fail=功能不符 error=环境/脚本错误")
    ap.add_argument("--checks", required=True,
                    help="检查项 JSON 数组，或指向 .json 文件的路径")
    ap.add_argument("--summary", default="", help="一句话结论")
    ap.add_argument("--evidence", default="", help="证据文件，逗号分隔")
    ap.add_argument("--log", default="", help="日志文本或日志文件路径")
    ap.add_argument("--no-push", action="store_true")
    args = ap.parse_args()

    repo = args.repo.resolve()
    check_arg = args.checks
    p = Path(check_arg)
    if p.is_file():
        check_arg = p.read_text(encoding="utf-8")
    try:
        checks = json.loads(check_arg)
    except ValueError as exc:
        ap.error("--checks 不是合法 JSON: %s" % exc)
    if not isinstance(checks, list):
        ap.error("--checks 必须是数组")

    logs = args.log
    lp = Path(logs)
    if lp.is_file():
        logs = lp.read_text(encoding="utf-8", errors="replace")

    report = {
        "schema": 1,
        "build_id": args.build_id,
        "status": args.status,
        "summary": args.summary,
        "checks": checks,
        "evidence": [e.strip() for e in args.evidence.split(",") if e.strip()],
        "logs": logs,
        "finished_at": datetime.now(timezone.utc).isoformat(),
        "consumed": False,
    }

    reports = repo / "reports"
    reports.mkdir(parents=True, exist_ok=True)
    json_path = reports / ("%s.json" % args.build_id)
    md_path = reports / ("%s.md" % args.build_id)
    atomic_write(json_path, json.dumps(report, ensure_ascii=False, indent=2) + "\n")
    atomic_write(md_path, render_md(report))

    print("报告已写入 %s" % json_path)

    if not args.no_push and is_git_repo(repo):
        run(["git", "-c", "user.name=test-bot",
             "-c", "user.email=test@localhost",
             "add", "reports/"], cwd=str(repo))
        run(["git", "-c", "user.name=test-bot",
             "-c", "user.email=test@localhost",
             "commit", "-m", "report(%s): %s" % (args.build_id, args.status)],
            cwd=str(repo), check=False)
        run(["git", "push"], cwd=str(repo))
        print("已 push 到远端")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception as exc:
        print("提交报告失败: %s" % exc, file=sys.stderr)
        sys.exit(1)
