# tests/tools

开发与验证脚本，全部在 `ps3dk-build` 容器里跑，路径一律用容器内绝对路径（`/build` = 本仓库根）。

> **状态**：`tests/` 用例已在 2026-12-03 重建，共 6 个套件全绿、用例构建 0 warning。
> 丢失项与不可重建项（`hook_sim.S`、旧管线测试、真实 MB 响应与封面夹具）见
> `docs/cleanup/2026-12-03/MANIFEST.md` 的"待恢复"段；`sim_hook` 与 hook 一起废弃。

| 脚本 | 作用 | 何时用 |
| --- | --- | --- |
| `_baseline_build.sh` | 规范交叉构建：设好 PS3DK 五件套 env，`make -B`，打印 warning 计数与告警明细 | 每次改完代码；要求 `rc=0` 且 `warning+error=0` |
| `_verify_artifact.sh` | 确认产物干净：warning 行数、`prx-gen check` 结果、SPRX 体积 | 构建后立刻跑 |
| `_matrix.sh` | 构建矩阵：默认 / 安全模式 / 探针 2–5 / `ENABLE_PROBE_ONLY`，全部要求 0 warning | 动过条件编译或 makefile 之后 |
| `_host_tests.sh` | 跑全套宿主机用例（6 个套件），逐套件报 rc 与 warning 数 | 每次改完代码 |
| `_warnshow.sh` | 把上一次 `_host_tests.sh` 各套件的 warning 原文打出来 | 只看告警时 |
| `_metrics.sh` | 从 `/tmp/build.log` 摘 import 数、段体积、重定位数 | 出报告要量化数据时 |

约定：

- 脚本幂等，自己会 `rm -rf build`，可直接重跑。
- 判据硬编码在脚本里，红了就是真回归，别绕过。
- 产物（`build/`、`*.elf`、`*.sprx`）已在 `.gitignore` 里。
