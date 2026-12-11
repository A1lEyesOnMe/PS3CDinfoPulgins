#!/usr/bin/env python3
"""家中测试机：从制品中继拉取、校验、原子替换 SPRX，并回写测试结果。

这是整条链路的 owner —— 开发机只发布，这里决定什么时候拉、拉哪一版、
验不验得过、测不测、失败要不要回滚。

用法：
  python tools/pull_artifact.py --repo D:\\artifact-repo --out D:\\ps3-test\\
      --hook "D:\\ps3-test\\load_to_ps3.cmd"

  --once     只跑一轮（配合 WorkBuddy 定时自动化）
  --loop     常驻轮询，配合 --interval 秒数
  --no-git   中继是普通目录，不执行 git pull / push
  --hook     拿到新 SPRX 后执行的命令；退出码 0 视为测试通过。
             环境变量：ARTIFACT_PATH / BUILD_ID / SHA256 / RESULT_PATH
"""

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
import time
from datetime import datetime, timezone
from pathlib import Path


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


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


def acquire_lock(out):
    lock = out / ".lock"
    stamp = lock / "owner.json"
    if lock.exists():
        try:
            age = time.time() - json.loads(stamp.read_text(encoding="utf-8"))["time"]
        except (ValueError, OSError, KeyError):
            age = 1e9
        if age < 900:
            return None
        shutil.rmtree(lock, ignore_errors=True)
    lock.mkdir(parents=True)
    stamp.write_text(json.dumps({
        "pid": os.getpid(),
        "time": time.time(),
    }), encoding="utf-8")
    return lock


def release_lock(lock):
    if lock:
        shutil.rmtree(lock, ignore_errors=True)


def load_json(path, default):
    try:
        return json.loads(path.read_text(encoding="utf-8"))
    except (ValueError, OSError):
        return default


def save_json(path, obj):
    tmp = path.with_suffix(path.suffix + ".tmp")
    tmp.write_text(json.dumps(obj, ensure_ascii=False, indent=2) + "\n",
                   encoding="utf-8")
    os.replace(tmp, path)


def one_round(repo, out, hook, use_git):
    lock = acquire_lock(out)
    if lock is None:
        print("已有另一轮在跑，跳过")
        return 0

    try:
        if use_git and is_git_repo(repo):
            run(["git", "pull", "--ff-only"], cwd=str(repo))

        manifest_path = repo / "artifacts" / "manifest.json"
        if not manifest_path.is_file():
            print("中继上没有 manifest.json")
            return 0
        manifest = load_json(manifest_path, {})
        build_id = manifest.get("build_id")
        want_sha = manifest.get("sha256")
        want_size = manifest.get("size")
        rel = manifest.get("file")
        if not all([build_id, want_sha, want_size, rel]):
            print("manifest 字段不全，拒绝")
            return 1

        state_path = out / "state.json"
        state = load_json(state_path, {})
        if (state.get("build_id") == build_id and
                state.get("status") == "ok" and
                (out / "current.sprx").is_file()):
            print("构建 %s 已验证通过，跳过" % build_id)
            return 0

        src = repo / "artifacts" / rel
        if not src.is_file():
            print("产物缺失: %s" % src)
            return 1

        staging = out / ".staging"
        staging.mkdir(exist_ok=True)
        staged = staging / ("%s.sprx" % build_id)
        shutil.copy2(src, staged)

        got_sha = sha256_file(staged)
        got_size = staged.stat().st_size
        if got_sha != want_sha or got_size != want_size:
            print("校验失败: sha=%s size=%d（期望 %s / %d）" %
                  (got_sha, got_size, want_sha, want_size))
            staged.unlink(missing_ok=True)
            return 1

        current = out / "current.sprx"
        backup = out / "last_good.sprx"
        if current.is_file():
            shutil.copy2(current, backup)
        os.replace(staged, current)
        print("已就位 %s -> %s" % (build_id, current))

        hook_rc, hook_out, hook_err = 0, "", ""
        if hook:
            env = os.environ.copy()
            env.update({
                "ARTIFACT_PATH": str(current),
                "BUILD_ID": str(build_id),
                "SHA256": got_sha,
            })
            p = subprocess.run(hook, shell=True, text=True, capture_output=True,
                               env=env, cwd=str(out))
            hook_rc, hook_out, hook_err = p.returncode, p.stdout, p.stderr

        status = "ok" if hook_rc == 0 else "failed"
        if hook_rc != 0 and backup.is_file():
            shutil.copy2(backup, current)   # 失败回滚到 last-known-good
            print("钩子失败，已回滚到 last_good.sprx")

        result = {
            "build_id": build_id,
            "sha256": got_sha,
            "status": status,
            "hook_rc": hook_rc,
            "stdout": hook_out[-4000:],
            "stderr": hook_err[-4000:],
            "tested_at": datetime.now(timezone.utc).isoformat(),
        }
        result_dir = repo / "results"
        result_dir.mkdir(exist_ok=True)
        result_path = result_dir / ("%s.json" % build_id)
        save_json(result_path, result)
        env_result = result_path
        (out / "last_result.json").write_text(
            json.dumps(result, ensure_ascii=False, indent=2) + "\n",
            encoding="utf-8")

        if use_git and is_git_repo(repo):
            run(["git", "-c", "user.name=test-bot",
                 "-c", "user.email=test@localhost",
                 "add", "results/"], cwd=str(repo))
            run(["git", "-c", "user.name=test-bot",
                 "-c", "user.email=test@localhost",
                 "commit", "-m", "test(%s): %s" % (build_id, status)],
                cwd=str(repo), check=False)
            run(["git", "push"], cwd=str(repo))

        save_json(state_path, {
            "build_id": build_id,
            "sha256": got_sha,
            "status": status,
            "updated_at": datetime.now(timezone.utc).isoformat(),
        })
        print("结果: %s (详见 %s)" % (status, env_result))
        return 0 if status == "ok" else 2

    finally:
        release_lock(lock)


def main():
    ap = argparse.ArgumentParser(description="拉取并校验制品中继里的 SPRX")
    ap.add_argument("--repo", required=True, type=Path, help="制品中继目录")
    ap.add_argument("--out", required=True, type=Path, help="本地验收目录")
    ap.add_argument("--hook", default="", help="拿到新 SPRX 后执行的命令")
    ap.add_argument("--interval", type=int, default=300, help="轮询间隔秒")
    ap.add_argument("--once", action="store_true", help="只跑一轮")
    ap.add_argument("--no-git", action="store_true", help="中继不是 Git 仓库")
    args = ap.parse_args()

    repo = args.repo.resolve()
    out = args.out.resolve()
    if not repo.is_dir():
        ap.error("中继目录不存在: %s" % repo)
    out.mkdir(parents=True, exist_ok=True)
    result_dir = repo / "results"
    result_dir.mkdir(exist_ok=True)

    if args.once:
        return one_round(repo, out, args.hook, not args.no_git)

    while True:
        try:
            one_round(repo, out, args.hook, not args.no_git)
        except Exception as exc:
            print("拉取异常: %s" % exc, file=sys.stderr)
        time.sleep(args.interval)


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception as exc:
        print("拉取失败: %s" % exc, file=sys.stderr)
        sys.exit(1)
