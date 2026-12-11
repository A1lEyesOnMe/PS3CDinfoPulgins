#!/usr/bin/env python3
"""开发机收尾：把构建好的 SPRX 发布到制品中继。

中继可以是普通目录，也可以是 Git 仓库（推荐）。发布内容：
  <repo>/artifacts/<build_id>.sprx   不可变产物，文件名自带构建号
  <repo>/artifacts/manifest.json     唯一事实源，含 SHA-256

用法：
  python tools/publish_artifact.py --repo D:\\artifact-repo
  python tools/publish_artifact.py --sprx D:\\...\\plugin.sprx --repo ... --no-push

环境变量 ARTIFACT_REPO 可替代 --repo。
"""

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
from datetime import datetime, timezone
from pathlib import Path

HERE = Path(__file__).resolve().parent
PROJECT = HERE.parent
DEFAULT_SPRX = PROJECT / "ps3_cd_info_plugin.sprx"


def run(cmd, cwd=None, check=True):
    p = subprocess.run(cmd, cwd=cwd, text=True, capture_output=True)
    if check and p.returncode:
        raise RuntimeError(
            "命令失败: %s\n%s\n%s" % (" ".join(cmd), p.stdout, p.stderr)
        )
    return p.returncode, p.stdout.strip(), p.stderr.strip()


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def atomic_write(path, text):
    tmp = path.with_suffix(path.suffix + ".tmp")
    tmp.write_text(text, encoding="utf-8")
    os.replace(tmp, path)


def source_short_sha():
    rc, out, _ = run(["git", "rev-parse", "--short=8", "HEAD"],
                     cwd=str(PROJECT), check=False)
    return out if rc == 0 else "unknown"


def is_git_repo(path):
    rc, out, _ = run(["git", "rev-parse", "--is-inside-work-tree"],
                     cwd=str(path), check=False)
    return rc == 0 and out == "true"


def main():
    ap = argparse.ArgumentParser(description="发布 SPRX 到制品中继")
    ap.add_argument("--sprx", type=Path, default=DEFAULT_SPRX,
                    help="构建产物路径")
    ap.add_argument("--repo", type=Path,
                    default=Path(os.environ.get("ARTIFACT_REPO", ""))
                    if os.environ.get("ARTIFACT_REPO") else None,
                    help="制品中继目录（Git 仓库或普通目录）")
    ap.add_argument("--no-push", action="store_true",
                    help="只写文件，不做 git commit/push")
    ap.add_argument("--parent-report", default="",
                    help="这次构建是针对哪份测试报告的修订（闭环溯源用）")
    args = ap.parse_args()

    if not args.repo:
        ap.error("必须给 --repo 或设置环境变量 ARTIFACT_REPO")
    sprx = args.sprx.resolve()
    repo = args.repo.resolve()

    if not sprx.is_file():
        ap.error("找不到构建产物: %s" % sprx)
    repo.mkdir(parents=True, exist_ok=True)
    artifacts = repo / "artifacts"
    artifacts.mkdir(exist_ok=True)
    (repo / "results").mkdir(exist_ok=True)

    digest = sha256_file(sprx)
    size = sprx.stat().st_size
    build_id = "%s-%s" % (
        datetime.now(timezone.utc).strftime("%Y%m%d-%H%M%S"),
        source_short_sha(),
    )
    file_name = "%s.sprx" % build_id
    target = artifacts / file_name

    # 同内容重复发布：直接指向已有清单，不制造新构建号
    old_manifest = artifacts / "manifest.json"
    if old_manifest.is_file():
        try:
            old = json.loads(old_manifest.read_text(encoding="utf-8"))
            if old.get("sha256") == digest and (artifacts / old.get("file", "")).is_file():
                # 字节没变但可能是针对新报告的确认发布：仍要更新溯源字段，
                # 否则闭环链断在这里。
                if args.parent_report and old.get("parent_report") != args.parent_report:
                    old["parent_report"] = args.parent_report
                    atomic_write(old_manifest,
                                 json.dumps(old, ensure_ascii=False, indent=2) + "\n")
                    print("内容未变化，已把 parent_report 更新为 %s"
                          % args.parent_report)
                else:
                    print("内容未变化，沿用已有构建 %s" % old.get("build_id"))
                return 0
        except (ValueError, OSError):
            pass

    shutil.copy2(sprx, target)
    manifest = {
        "build_id": build_id,
        "file": file_name,
        "sha256": digest,
        "size": size,
        "source_sha": source_short_sha(),
        "parent_report": args.parent_report,
        "target": "4.91 OFW / Cobra",
        "built_at": datetime.now(timezone.utc).isoformat(),
    }
    tmp = old_manifest.with_suffix(".json.tmp")
    tmp.write_text(json.dumps(manifest, ensure_ascii=False, indent=2) + "\n",
                   encoding="utf-8")
    os.replace(tmp, old_manifest)

    print("已发布 %s  (%d bytes, sha256=%s)" % (build_id, size, digest[:16]))

    if not args.no_push and is_git_repo(repo):
        run(["git", "-c", "user.name=artifact-bot",
             "-c", "user.email=artifact@localhost",
             "add", "artifacts/"], cwd=str(repo))
        run(["git", "-c", "user.name=artifact-bot",
             "-c", "user.email=artifact@localhost",
             "commit", "-m", "chore(artifact): publish %s" % build_id],
            cwd=str(repo), check=False)
        run(["git", "push"], cwd=str(repo))
        print("已 push 到远端")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception as exc:
        print("发布失败: %s" % exc, file=sys.stderr)
        sys.exit(1)
