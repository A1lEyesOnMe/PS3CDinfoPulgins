# Tasks：架构迁移（数据补丁 + 回环 HTTP）

对应 `docs/spec.md`。按顺序执行，每项含验收标准。

## T1 暴露共享写原语
- 文件：`include/hook_net.h`、`src/hook_net.c`
- 内容：新增 `int hook_mem_write(void *address, const void *data, size_t size);`
  声明与包装实现，转发到现有 `write_process_memory`。
- 验收：`grep` 可见声明与实现；hook 安装逻辑未改动；`hook_net_init` 保持可编译。

## T2 新增 x3_amgsdk 补丁模块
- 文件：`include/amg_patch.h`、`src/amg_patch.c`（新建）
- 内容：syscall 494/495 自包含枚举、`amg_patch_locate`、`amg_patch_port`、`amg_patch_host`。
- 验收：
  - 端口扫描严格按 `li r0,80` + `stw r0,32(rA)` 指令对匹配，命中后才写；
  - 主机名只在无 `/` 且长度 ≥ 9 时写入；
  - 所有写入经 `hook_mem_write` 读回校验，失败有错误日志与错误码；
  - `-Wall -Wextra` 零告警。

## T3 新增回环 HTTP 监听
- 文件：`include/amg_server.h`、`src/amg_server.c`（新建）
- 内容：`amg_server_start()` + 补丁重试 + 监听 127.0.0.1:8790 + sdkrequest 应答。
- 验收：
  - 非 sdkrequest 回空 200；sdkrequest 失败（TOC/MB/构建任一失败）也回空 200；
  - 响应为 `HTTP/1.1 200` + `Content-Type: application/octet-stream` + `Content-Length` + AMG 体；
  - `coverRefId` 强制 0；
  - 缓冲全部 static，无大栈分配；连接处理完 shutdown+close。

## T4 切换 main.c 启动路径
- 文件：`src/main.c`
- 内容：worker 不再调用 `hook_net_init()`，改为 `amg_server_start()`；日志更新。
- 验收：全仓库无 `hook_net_init()` 调用点；探针等级分支仍可编译。

## T5 更新构建
- 文件：`makefile`
- 内容：`SOURCES` 增加 `amg_patch.c`、`amg_server.c`。
- 验收：`make info` 列出全部 9 个源文件。

## T6 本地检查
- 命令：逐个 `ppu-gcc -fsyntax-only -std=c99 -Wall -Wextra -I./include ...` 编译新增文件；
  能完整 `make` 则完整构建。
- 验收：无 error；警告为零或已说明原因。

## T7 CI 构建
- 命令：提交并 push 到 main；`git fetch origin ci-build`；`git show FETCH_HEAD:ps3_cd_info_plugin.sprx > ps3_cd_info_plugin.sprx`
- 验收：CI 成功产出 sprx；记录 `.bss` 体积（`ppu-size`/`size` 或 CI 日志）。

## T8 真机验证（用户确认恢复后）
- 步骤：上传插件 + boot_plugins（LF）→ 重启 → 取 `cd_plugin.log` / `cd_plugin_debug.log` → 插 CD 观察。
- 预期日志：模块 base/filesz、两处端口补丁、主机名补丁、`listening on 127.0.0.1:8790`、
  `sdkrequest ... -> N bytes`。
- 验收：XMB 正常进入，音乐列显示专辑/艺术家/曲目；
  **测试后立即删除插件并还原 boot_plugins**。

## T9 失败回退
- 若开机卡死：Evilnat 菜单关 Cobra → 进 XMB → multiMAN 删插件/清 boot_plugins → 重启 → 开 Cobra。
- 验收：系统回到干净状态，日志保留供分析。
