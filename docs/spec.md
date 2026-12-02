# Spec：CD 信息注入架构迁移到 simple-cd-info 方案（数据补丁 + 回环 HTTP）

状态：待批准
分支基线：main @ cf43964

## 1. 背景与结论

现有实现依赖对 vsh `send` / `recv` / `netGetHostByName` 的代码 hook（OPD 劫持 +
序言补丁）。真机验证结论：**即使只挂空 hook，XMB 也会在开机阶段卡死**。
simple-cd-info 的源码注释也确认 vsh 代码 detour 会破坏 vsh。

因此架构改为「数据补丁 + 本机 HTTP 服务」：

1. 直接改固件自身模块 `x3_amgsdk_module` 的数据：
   - rodata 中的主机名 `dmr.allmusic.com`（以及 `dmrdev.allmusic.com`）→ `127.0.0.1`；
   - 代码里作为常量的端口 `li r0,80` → `li r0,8790`（按指令对特征匹配，不按固定偏移）。
2. 插件在 `127.0.0.1:8790` 起一个最小 HTTP 监听器，应答 `POST /sdkrequest`。
3. 收到请求时读光驱 TOC（`toc_read`）→ 计算 discid/fuzzy 查询串 →
   `mb_query`（MusicBrainz TLS）→ 构建 AMG 二进制响应 → 以
   `HTTP/1.1 200 + Content-Type: application/octet-stream + Content-Length` 返回。
4. 非 `/sdkrequest` 的请求一律回空 200，避免污染 XMB 其他后台请求。
5. 不修改 `x3_amgsdk` 的代码逻辑（只改一个端口立即数 + 一个字符串），
   不安装任何 OPD/序言 hook。

## 2. 用户约束（必须遵守）

- **保留本项目现有的 AMG 槽位映射**（用户已逆向验证正确），不照抄参考项目的槽位。
- 首次真机测试 `coverRefId = 0`（不填 10/16/17/24），避免触发 BIN 取图链路：
  参考项目明确这些槽写入非图像容器有锁机风险，且我们的图像链路尚未在新架构下验证。
- 不改写插槽常量表，不做无关重构；hook 代码保留在仓库中但默认不安装。

## 3. 架构与数据流

```
XMB (vsh) --gethostbyname("127.0.0.1")--> 内建解析
     |  connect(127.0.0.1:8790)   [端口常量已被补丁改成 8790]
     v
amg_server（插件线程）
     |  accept -> 读请求头 (SO_RCVTIMEO 500ms)
     |  含 "sdkrequest" ?
     |     是 -> toc_read -> toc_discid_str/toc_format_query -> mb_query
     |           -> cdinfo_to_amg_album -> buildAmgResponse -> 包 HTTP 头
     |     否 -> "HTTP/1.0 200 OK\r\nContent-Length: 0\r\n\r\n"
     v
send 全量 -> shutdown -> close
```

## 4. 改动清单（精确到文件/函数）

### 4.1 `include/hook_net.h`

新增声明（并补 `#include <stddef.h>`）：

```c
int hook_mem_write(void *address, const void *data, size_t size);
```

### 4.2 `src/hook_net.c`

在 `write_process_memory()` 之后新增公开包装（不复制逻辑、不改内部实现）：

```c
int hook_mem_write(void *address, const void *data, size_t size) {
    return write_process_memory(address, data, size);
}
```

保留 PS3MAPI/原生 201 双档 + 读回校验 + `flush_instruction_cache` 行为。
`hook_net_init()` 不再被 main 调用（hook 安装代码保留，默认不执行）。

### 4.3 新增 `include/amg_patch.h`

```c
#pragma once
#include <stdint.h>

#define AMG_MODULE_NOT_LOADED  (-1)
#define AMG_PORT_NOT_FOUND     (-2)
#define AMG_HOST_NOT_FOUND     (-3)

/* 返回补丁点数；0 = 已是目标端口（幂等）；负值为上面的错误码 */
int amg_patch_port(uint16_t port);
/* 返回补丁点数；0 = 已是 127.0.0.1（幂等）；负值为错误码 */
int amg_patch_host(void);
/* 诊断用：定位 x3_amgsdk 段 0；成功 0 并回填 base/size，失败 -1 */
int amg_patch_locate(uint32_t *base, uint32_t *size);
```

### 4.4 新增 `src/amg_patch.c`

- 自包含 PRX 枚举（不依赖 SDK 结构体 ABI，照搬参考实现已验证的布局）：
  - `prx_list(ids, max, &count)`：`lv2syscall2(494, 2, &opt)`，
    opt = `{u64 size; u32 pad, max, count, idlist, unk;}`，`unk` 指向栈内 256 项 scratch。
  - `prx_info(id, name, file, segs, segsMax, &segsCount)`：`lv2syscall3(495, id, 0, &opt)`，
    info 为 88 字节 v2 布局 `{u64 size; char name[30]; char version[2];
    u32 modattribute,startEntry,stopEntry,allSegmentsNum,filename,filenameSize,
    segments,segmentsNum,libentAddr,libentSize,libstubAddr,libstubSize;}`，
    opt = `{u64 size; u32 info, pad;}`。
  - 校验 `name == "x3_amgsdk_module"`（30 字节内比较，先清零再取值）。
- `amg_patch_locate()`：枚举模块，命中后返回 `segments[0].base / filesz`（段 0 = 代码 + rodata）。
- `amg_patch_port(port)`：
  - 遍历 `words = filesz/4`；命中条件：`code[i+2]` 为 `stw r0,32(rA)`
    （opcode 36、RS=0、低 16 位=32），且 `code[i]` 为 `0x38000050`（li r0,80）或目标值。
  - 只写仍是 80 的站点，写入 `0x38000000 | port`；每次写后由 `hook_mem_write` 读回校验。
  - 找不到站点返回 `AMG_PORT_NOT_FOUND`；写失败记日志并返回已成功数（可能为 0）。
- `amg_patch_host()`：
  - 在段内逐字节搜 `"allmusic"`；回退到字符串起始（前一个 `\0` 之后）。
  - 长度要求 ≥ 9（`"127.0.0.1"` 9 字符 + 原 NUL 恰好容纳 10 字节写入）；
    含 `'/'` 视为 URL 跳过；已以 `"127.0.0.1"` 开头则跳过。
  - 写入 `"127.0.0.1\0"`（10 字节，读回校验）。
- 日志：使用 `debug_log(DEBUG_LEVEL_INFO/ERROR, ...)` 输出模块名、base/filesz、
  每个站点地址与结果；失败原因必须可区分（未加载 / 无特征 / 写失败）。

### 4.5 新增 `include/amg_server.h`

```c
#pragma once
/* 起监听线程：先重试补丁 x3_amgsdk，再绑定 127.0.0.1:8790 并常驻 accept。
 * 在 main.c 的 plugin_worker 中调用；返回值仅表示线程是否创建成功。 */
int amg_server_start(void);
```

### 4.6 新增 `src/amg_server.c`

- 常量：`AMG_LISTEN_PORT 8790`、`PATCH_TRIES 30`、`PATCH_RETRY_US 2000000`、
  请求缓冲 2048、响应体缓冲 `AMG_RECOMMENDED_BUF_SIZE`、scratch `AMG_MIN_SCRATCH_SIZE`、
  HTTP 头预留 `AMG_HTTP_HEADER_MAX`（这些缓冲全部 static，线程栈仅 16KB）。
- 线程入口 `amg_server_thread(uint64_t)`：
  1. 循环 `amg_patch_port(AMG_LISTEN_PORT)`：`AMG_MODULE_NOT_LOADED` 时每 2s 重试，最多 30 次；
     成功后调一次 `amg_patch_host()`。两者结果写 `debug_log`/`debug_trace`。
  2. `open_listener()`：`socket(AF_INET, SOCK_STREAM, 0)` → `bind` 到
     `INADDR_LOOPBACK:8790` → `listen(fd, 4)`；失败每 2s 重试，最多 30 次。
  3. accept 循环：对每个 client 设 `SO_RCVTIMEO = {0, 500ms}`，循环 `recv` 到
     ≤0 或缓冲满；判断 `memmem`-等价实现查找 `"sdkrequest"`。
     - 命中：`build_live_response()`。
     - 未命中或构建失败：回 `"HTTP/1.0 200 OK\r\nContent-Length: 0\r\n\r\n"`。
     - `send_all()` 循环发送；`shutdown(client, SHUT_RDWR)`；`close(client)`。
- `build_live_response(buf, cap)`：
  1. `CdromToc toc; if (toc_read(&toc) != 0) return -1;`
  2. `toc_discid_str(&toc, discid)` + `toc_format_query(&toc, query, sizeof query)`。
  3. `CDInfo info; if (mb_query(discid, query, &info) != 0) return -1;`
  4. `cdinfo_to_amg_album(&info, &album, tracks); album.coverRefId = 0;`
     （首测关闭封面引用；`buildAmgResponse` 直接使用，不经过 `format_amg_response`，
     因为后者会重新填入 `coverRefId`。）
  5. `buildAmgResponse(&album, scratch, sizeof scratch, body, sizeof body)`。
  6. 头：`HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: N\r\n\r\n`；
     用 `snprintf(buf, AMG_HTTP_HEADER_MAX, ...)` 写头，体紧随其后（`buf + header_len`）。
  7. 逗号/日志：`debug_log(DEBUG_LEVEL_INFO, "sdkrequest -> %d bytes (%d tracks)")`。
- 并发：单线程顺序处理即可（固件一次只发一个查询）；不引入新锁。
- 失败必须"优雅"：任何一步失败都回空 200，绝不让连接悬挂。

### 4.7 `src/main.c`

- 删除 `hook_net_init()` 调用与 `hook_net.h` 依赖（保留 include 亦可，但不能调用安装）。
- worker 顺序：`debug_init` → `mb_cache_init` → `amg_server_start()` → 常驻循环。
- 日志：`plugin_log("amg server thread started")`；线程创建失败写错误日志。
- 探针等级（`PS3_PROBE_LEVEL`）语义保持：≥3 时同样打印阶段日志。

### 4.8 `makefile`

`SOURCES` 增加 `$(SRC_DIR)/amg_patch.c`、`$(SRC_DIR)/amg_server.c`。

## 5. 明确不做

- 不安装 send/recv/ghbn hook；不写 vsh 代码页（`hook_net_init` 不调用）。
- 不改 AMG 槽位表、不改 `amg_response.c` 的布局。
- 不实现 BIN 图像应答（首测 `coverRefId=0`）；后续单独迭代。
- 不引入 CDDB/gnudb 依赖（继续用 MusicBrainz）。
- 不动 CI 配置、不改插件加载方式。

## 6. 验证

### 6.1 本地

- `make`（PSL1GHT 路径，`-DPS3DK_BUILD` 可能缺 PS3DK 头，故以
  `ppu-gcc -fsyntax-only -std=c99 -I./include -I/usr/local/ps3dev/ppu/include -I... ` 
  单独检查新增两个 .c）语法与 `-Wall -Wextra` 零告警为下限。
- 若本地工具链无法完整链 PS3DK，以 CI 构建为最终判据。

### 6.2 CI

- push 到 main 触发 `.github/workflows/build.yml`，约 1~2 分钟；`git fetch origin ci-build`
  取 `ps3_cd_info_plugin.sprx`。

### 6.3 真机（用户恢复完成后执行）

1. 上传 `ps3_cd_info_plugin.sprx` 到 `/dev_hdd0/plugins/`，`boot_plugins.txt` 只保留
   `/dev_hdd0/plugins/webftp_server.sprx` + 本插件（LF 换行）。
2. 重启，观察 `/dev_hdd0/tmp/cd_plugin.log` 与 `cd_plugin_debug.log`：
   - 出现 `x3_amgsdk` base/filesz；
   - 出现 `lookup port 80 -> 8790 at 0x...`（两处站点）；
   - 出现 `amg host -> 127.0.0.1 at 0x...`；
   - 出现 `listening on 127.0.0.1:8790`。
3. 插入音频 CD，进音乐列：日志出现 `sdkrequest N bytes -> ...`，XMB 显示专辑/艺术家/曲目。
4. **每次测试结束立即**删除插件并清空 `boot_plugins.txt`，再重启。
5. 若 XMB 卡死：Evilnat 菜单关闭 Cobra（跳过 boot plugins）→ 进 XMB 用 multiMAN
   删插件与 boot_plugins → 重启 → 恢复 Cobra。

### 6.4 回滚

- 补丁只改 `x3_amgsdk` 的 1 个立即数与若干主机名字符串，重启即恢复；
  插件不写 vsh 代码页，因此不存在"半装 hook"的不可恢复状态。

## 7. 风险

| 风险 | 影响 | 缓解 |
|---|---|---|
| `native syscall 201` 无法写 x3_amgsdk rodata | 补丁失败，走原 80 端口 → webMAN 抢答，专辑无信息 | 写后读回校验并详记日志；失败时插件仍只起监听器，不崩溃 |
| 固件版本不同，指令特征不匹配 | 端口未改 | 拒绝写入并记 `no port constant found`；不盲写 |
| `mb_query` TLS 耗时 > XMB 超时 | 专辑不显示 | 已有限流与负缓存；失败回空 200，不锁机 |
| 静态缓冲过大（~300KB .bss） | 加载失败 | 与现有 hook 版缓冲规模相当；CI 构建后确认 .bss 段大小 |
| 端口 8790 被占用 | 监听失败 | 重试 30 次并记日志；不占用 80 |

## 8. 需要批准的点

1. 采用上述 8 项文件改动（新增 `amg_patch.[ch]`、`amg_server.[ch]`）。
2. 首测固定 `coverRefId = 0`（封面链路下一轮再做）。
3. 真机测试窗口由用户确认恢复完成后开始。
