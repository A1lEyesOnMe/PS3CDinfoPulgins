# netprobe — 最小出站网络探针

逐级验证 VSH 裸线程能否出站。r1–r19 真机每轮死在"下一个未验证的原语"，
出站 client socket 全网无成功先例。本探针把出站链路拆成 6 级，每级之间写
日志锚点 + 200ms sleep，**真机挂在哪一级，看日志最后一行即可定位**。

## 日志位置

```
/dev_hdd0/tmp/netprobe.log
```

每级追加写。上机前先删掉旧日志（FTP 或文件管理器）：
```
/dev_hdd0/tmp/netprobe.log
```

## 6 级含义与判读

| 级别 | 增加的调用 | 日志最后一行如果是…… | 结论 |
|---|---|---|---|
| L0 | 只加载 + 日志 + 裸 syscall41 退出 | `netprobe: module_start entered` | PRX 能加载（syscall41 后不再有日志属正常） |
| L1 | + `sys_ppu_thread_create` | `L1: before sys_ppu_thread_create` | **线程创建挂死**（loader 首次 create 都失败） |
| | | `L1: create OK` + `L1: worker entered` | 线程正常 |
| L2 | + `sys_net_if_ctl`（webMAN 门控） | `L2: before sys_net_if_ctl` | **这个 syscall 挂死** |
| | | `L2: free_current=<数字>` | syscall 正常，看内存值是否 ≥262144 |
| L3 | + `socket()` | `L3: before socket()` | **建 socket 挂死**（r19 类问题复现） |
| | | `L3: socket OK fd=N` / `socket FAILED errno=N` | 建 socket 有结果；失败看 errno |
| L4 | + `connect()` 到 TARGET_IP:TARGET_PORT | `L4: before connect() to ...` | **connect 挂死** |
| | | `L4: connect OK` / `connect FAILED errno=N` | connect 有返回；errno 区分拒绝/超时/不可达 |
| L5 | + send/recv 明文 HTTP GET + select 5s 超时 | `L5: before send()` / `before recv (select 5s)` | **该调用挂死** |
| | | `L5: send OK bytes=N` / `send FAILED errno=N` | send 有结果 |
| | | `L5: recv OK bytes=N` | 出站全链可用！ |
| | | `L5: recv EOF (peer closed)` | 对端收到请求后断开——recv 能返回，原语没挂 |
| | | `L5: recv TIMEOUT (peer silent, recv primitive OK)` | 对端静默 5 秒——**recv 原语正常**，只是没回包（换 http.server 再测） |
| | | `L5: select FAILED errno=N` | select 本身出错 |

> **L5 的 select 超时是关键加固**：裸 `recv` 在对端静默时会永久挂住 worker，
> 日志停在 `before recv`，无法区分"recv 原语挂死"与"对端只是没回包"。
> 加 5 秒 select 后，TIMEOUT 明确证明 recv 原语能返回、没挂整机。

## 目标地址（重要）

**不要用 MusicBrainz 的 IP（142.132.241.153:80）**——实测该 IP 的 80 端口
对裸 IP 的 HTTP GET 返回空响应（curl 52 Empty reply），L5 测不到收发。

探针默认目标是局域网 `192.168.1.1:80`（网关）。**最佳做法：在 Mac 上开
一个 netcat 监听，让 PS3 连它**——回包 100% 可控，不依赖公网。

**第 1 步：查 Mac 的局域网 IP**（Mac 与 PS3 须在同一局域网）：
```
ifconfig | grep "inet " | grep -v 127.0.0.1
# 通常 en0（Wi-Fi）或 en1，形如 192.168.1.100
```
或在「系统设置 → 网络 → Wi-Fi → 详细信息 → TCP/IP」里看 IP 地址。

**第 2 步：Mac 上开监听**（macOS 自带 BSD `nc`，注意是 `-l 8080`，**没有 `-p`**）：
```
nc -l 8080
```
连上后会显示 PS3 发来的 `GET / HTTP/1.0 ...`。想让它回包，直接敲几个字符
再回车（比如 `HTTP/1.0 200 OK`，Ctrl-D 结束），PS3 的 `recv` 就会拿到数据。

> 若 `nc -l 8080` 提示权限或被占用：换端口（如 18080）；macOS 首次运行
> 可能弹「允许传入连接」对话框，点允许。若防火墙拦截，
> 「系统设置 → 网络 → 防火墙」临时关闭，测完再开。

**备选：用 Python 起一个一定会回包的 HTTP 服务**（Mac 自带 python3，比 nc
更稳，因为 netcat 需要手动敲字符回包）：
```
python3 -m http.server 8080 --bind 0.0.0.0
```
PS3 连上后 `GET /` 会收到目录列表 HTML，L5 的 `recv OK` 几乎必然出现。
这是验证 L5 最省事的方式。

**第 3 步：编译时指定 Mac 的 IP 和端口**：
```
make LEVEL=5 IP=192.168.1.100 PORT=8080
```

L4 只要 connect 有返回（OK 或 FAILED）就证明 syscall 不挂；L5 需要
对端真的回包才能显示 `recv OK`——netcat 收到 HTTP GET 后随便回点东西
（甚至直接断开也会让 recv 返回 0，日志会显示 recv FAILED/EOF，这同样
证明 recv 原语能返回、没挂死）。

日志若出现 `PROBE DONE (worker sleeping)` = 该级全程走完、没挂。

## 上机步骤

1. **从 L0 开始，逐级往上**，不要跳级。每一级：
   - 把对应 `netprobe_L<N>.sprx` 拷到 `/dev_hdd0/plugins/`
   - `boot_plugins.txt` 只留这一行（**先别放其他插件**，隔离变量）：
     ```
     /dev_hdd0/plugins/netprobe_L0.sprx
     ```
   - 删旧日志，重启
   - 等 XMB 出来后 ftp 取 `/dev_hdd0/tmp/netprobe.log`
2. 每级都过（日志有 `PROBE DONE`）→ 升下一级。
3. **任何一级挂死**（XMB 卡住 / 日志停在某 `before` 行）→ 停在那一级，
   记录日志最后一行，不要再往上。

## 安全事项（重要）

- 这是**独立探针 SPRX**，不打任何补丁、不改 vsh 内存、不碰 AMG，唯一副作用是写日志和建 socket。比完整插件安全得多。
- 但 L3/L4 在 VSH 裸线程建 socket 有**挂整机风险**（r19 实证）。挂了需断电重启；因不打补丁，重启即恢复，不会留下持久化破坏。
- **不要在 HEN 上插着盘测**。社区实证：盘在机器里再启用 HEN 会锁机（第 4 轮调研）。先启用 HEN 再测，或纯 CFW。
- 若 L2 的 `free_current` 远小于 262144（0x40000），说明开机内核网络内存池未就绪——这正印证 webMAN 门控的必要性，也解释了为什么裸 socket 会挂。

## 产物

| 文件 | 大小 | sha256 前 16 |
|---|---|---|
| netprobe_L0.sprx | 7280 | f2e0578542ecfb77 |
| netprobe_L1.sprx | 84680 | 1f8df5b08395fbdc |
| netprobe_L2.sprx | 115344 | e62e66070807a7e61 |
| netprobe_L3.sprx | 115904 | 65c5bc4ad47729cdeae73d3a3f |
| netprobe_L4.sprx | 188464 | 1541b9c8844f255818ee |
| netprobe_L5.sprx | 123016 | e8005102387ae6b4d8c6104 |

> 这是 **2026-12-08 18:35 真机修复版**：`np_pause()` 里的 `select(0,...)`
> 在 VSH loader/worker 线程里实测卡死（旧版 L0/L1/L2 全部只写出首行
> `module_start`），改成 `sys_timer_usleep(200000)`；另加 `log2 OK` /
> `pause OK` 两条诊断日志。L2+ 的 connect 目标改为 `192.168.1.7:8080`
> （Mac 监听地址），编译命令带 `IP=192.168.1.7 PORT=8080`。
> 旧版 16:18 产物已失效，勿再用。
> 若你手上的 sprx 哈希对不上，说明是旧版（旧 L4/L5 分别 145856/147840 字节），必须重编。
> 重编方法见下方「重新编译」——目标 IP/端口是编译期参数，Mac 上用 `IP=... PORT=...` 指定。

> L4/L5 含目标地址，用 `make LEVEL=5 IP=... PORT=...` 重编后哈希会变。

重新编译：

```
cd tests/netprobe
make LEVEL=5 IP=192.168.1.100 PORT=8080   # 指定你的 Mac 地址和端口
```

全部 PS3DK v0.31.0 构建，`prx-gen check` OK，fSELF attr=0x8000（Cobra 可加载）。
导入表：L0/L1 只有 `sysPrxForUser`；L2+ 多一条 `sys_net`（门控所需）。

## 重新编译

容器里（需 PS3DK 环境变量）：

```
cd tests/netprobe
make LEVEL=0   # 或 1..5
```

产物按级别命名：`netprobe_L0.sprx` … `netprobe_L5.sprx`，互不覆盖。
`make clean` 清全部。

## 设计说明

- 日志用 `sysLv2FsWrite` 直写，不用 stdio/snprintf——Cobra 裸线程无 TLS，
  newlib stdio 锁真机实证必死锁。
- 时间源不用 `sysGetSystemTime`（r12 首调即挂）；睡眠用 `select(0)`（本环境
  每轮 drain 都在用、实证可用）。
- L5 故意用**明文 HTTP 80 端口**而非 TLS，把"socket 收发"和"TLS 握手"
  两个变量分开。L5 过了再考虑 TLS 探针。

## 2026-12-08 真机首轮结果（PS3 192.168.1.9）

- 用户给出的 `192.168.1.10` 实际不在线；真机是 `192.168.1.9`
  （webMANftpd 1.47.48，匿名 FTP，HTTP 80 可用）。Mac 侧为 `192.168.1.7`。
- **旧版探针全部停在首行**：L0/L1/L2 日志都只有 `netprobe: module_start entered`。
  根因是 `np_pause()` 的 `select(0,...)` 在 VSH 线程里卡死，不是线程/网络原语。
  改成 `sys_timer_usleep` 后已修复。
- **L0 通过**：模块能加载，日志含 `module_start/log2 OK/pause OK`。
- **L1 通过**：`sys_ppu_thread_create` 正常，出现 `L1: worker entered` 与
  `PROBE DONE (worker sleeping)`。
- **L2 门控 syscall 不可用，已摘除（这是 L2 的解法）**：
  `sys_net_if_ctl(GET_MEMORY_FREE_CURRENT)` 在 VSH 裸线程里必挂，日志停在
  `L2: before sys_net_if_ctl`。对照 webMAN 源码发现该门控只在 FTP 客户端
  登录后的 PASV 阶段、由已运行很久且已 recv 过控制 socket 的线程调用，
  并非开机阶段可复用原语。实测排除法：15 s 延时、60 s 延时、
  先建 socket 种子、先 `sys_net_initialize_network()` 全部仍挂；
  `cellNetCtlInit()` 还要求 `sysModuleLoad(CELL_SYSMODULE_NETCTL)`（项目实测死锁）。
  所有挂死都只挂 worker，整机 ping/FTP/HTTP 正常，无需断电。
- **关键证据**：先建 socket 再查门控时，日志出现 `L2: seed socket OK fd=1073741824`
  （即 0x40000000），证明 **`socket()` 在 VSH 裸线程里完全可用**，门控不是
  建 socket 的必要条件。L2 已改为直接验证 socket，移除 `sys_net_if_ctl`。
- **L2 修复版通过**：日志有 `L2: socket OK fd=1073741824`、
  `L2: gate skipped (sys_net_if_ctl hangs in VSH thread)` 和 `PROBE DONE`。
  也就是说 L0/L1/L2 全通，L3（socket）实际上已被 L2 顺带证明。
- **L3 通过**：`socket OK fd=1073741825` + `PROBE DONE`。
- **L4 是硬死点**：先卡在地址转换——已用手写 `np_parse_ip()` 替代
  `inet_addr()`（后者在裸线程挂住）；随后日志能推进到
  `L4: before connect() to ...`，但 `connect()` 本身无限挂住。
  验证过：目标改成 Mac `192.168.1.7:8080` 或网关 `192.168.1.1:80` 都挂；
  Mac 侧 8080 已监听且防火墙关闭，SYN 未到达；预置
  `SO_SNDTIMEO=30s` 无效；另起线程 5s 后 `sys_net_abort_socket()` 也挂住。
  整机 ping/FTP/HTTP 始终正常，只挂 worker。**L5 因此无法有效测试。**
- **路线 1 已证伪**：把 worker 线程改成 webMAN 参数（prio 0x400、栈 6KB、
  `SYS_PPU_THREAD_CREATE_JOINABLE`），并在 connect 前做本地
  `bind/listen/select(0)/accept` 暖机（全部 rc=0），`connect()` 仍挂在同一行。
  说明不是线程参数或 sys_net 线程上下文预热问题。证据
  `ps3_netprobe_backup/netprobe_L4_warmup_hang.log`。
- **路线 2（PRX 结构对比）结果**：webMAN 的 `webftp_server.sprx` 是官方
  scetool 签名的 SELF（flags=0x000a），无法直接提取 PRX 导入表；从其
  makefile 看它链接 `-lnet_stub` 及大量 VSH export stub，源码里**没有**
  `netInitialize` / `cellNetCtlInit` / `sysModuleLoad` 调用。我们这边：
  PS3DK 的 `libnet.a` 与 `libnet_stub.a` 大小/内容一致；从 PRX 导入表
  dump 出 55 个 `sys_net` NID 并按官方算法反查，`connect` = `0x64f66d35`
  与官方一致，`socket`/`bind`/`listen`/`accept`/`inet_addr`/`setsockopt`/
  `sys_net_if_ctl`/`sys_net_abort_socket` 均正确。**结论：NID 与链接库不是
  差异点**；剩余差异只在 SELF 形态（0x000a vs Cobra 0x8000）与 VSH export
  依赖，无法从静态对比进一步定位。
- **路线 A（运行时动态加载）也失败**：用 webMAN PS3MAPI
  `/vshplugin.ps3mapi?load_slot=2&prx=/dev_hdd0/plugins/netprobe_g4wu.sprx`
  在 XMB 已完全启动后动态加载 L4（slot 2 显示 `netprobe`，加载成功），
  `connect()` 仍挂在 `L4: before connect() to ...`，看门狗同样挂住。
  说明不是"开机加载路径/加载时机"的问题。挂起线程导致 PS3MAPI 的
  `unload_slot=2` 无法卸载，需重启清除。证据
  `ps3_netprobe_backup/netprobe_L4_dynamic_load_hang.log`。
- **重要发现（2026-12-08 晚）**：上游 simple-cd-info 源码已下载到
  `upstream/ps3-dev/plugins/simple-cd-info/`。它**确实出站 HTTP**，但走的是
  `cellHttp*` API（`src/lookup.c: httpGet()`），并且**不调 `cellHttpInit`**
  ——注释原文："reusing vsh's http stack (no init, no pools - the XMB already
  carved them)"。线程参数为 prio `0x400`、栈 16KB、detached。调用发生在
  serve 线程收到 `sdkrequest` 之后（`prx.c:116-117`），不是开机瞬间。
  这解释了项目此前 `cellHttpInit` 首调挂死、转而走裸 socket 的弯路。
- **L6 复现实验失败**：按上游形式新增 L6 探针（无 init、手工构造
  `CellHttpUri`、纯 cellHttp、无裸 socket），分别用 PS3MAPI 动态加载和
  boot_plugins 开机加载测试，均挂在 `L6: before cellHttpCreateClient`；
  加 `cellHttpInit(64KB pool)` 则挂在 init 本身。NID 反查正确。
  差异指向工具链：`prx-gen` 不支持 modinfo 模块依赖声明，官方 SDK 编译的
  上游 SPRX 能加载 `sys_http` 相关模块，PS3DK 构建的 PRX 不行。
  上游发布页有预编译 `simple-cd-info.sprx`（已下载验证可获取）。
  证据：`ps3_netprobe_backup/netprobe_L6_cellhttp_hang.log`。
- **决定性证据（上游预编译版真机日志）**：PS3 的 `/dev_hdd0/tmp/dbg.txt`
  曾记录（`191-3541f8d` 版本）：
  ```
  [cdi] listening on :8790 - AMG host redirected to 127.0.0.1
  [cdi] toc: tracks=10 leadout=215086
  [cdi] live: no gnudb match for 820b310a
  [cdi] sdkrequest(no data) 480 bytes -> empty 200
  ```
  `toc` 到 `live: no gnudb match` 相隔约 1.4 秒，说明 `httpGet()` 的
  gnudb QUERY 请求**成功发出并收到 HTTP 200 响应**，只是该盘不在库里。
  结论：**这台 PS3 的 VSH 完全可以用 cellHttp 出站**；失败的是我们用
  PS3DK/prx-gen 构建的 PRX（缺 modinfo 依赖），不是平台限制。
  预编译版也通过 PS3MAPI slot 2 动态加载过，启动日志正常；PS3MAPI 的
  unload 对它也无效，最终靠重启清除内存补丁。
- **官方 SDK 构建可行性评估（2026-12-08）**：当前 Docker/Mac 环境里
  **没有** `ppu-lv2-gcc`、wine、scetool；所谓
  `ps3-sdk-v0.31.0-windows-x86_64` 目录只是 PS3DK 的头文件/库，不是
  Sony SDK，无法用它复现上游 vcxproj 的构建。PS3 dev_flash 里的官方 PRX
  都是加密 SELF，看不到依赖段格式；PSDevWiki 也没有记录依赖列表结构。
  结论：**路线 1 在本环境不可行**，继续硬做需要拿到官方 SDK/scetool，
  或长期逆向依赖格式，且每次错误尝试都可能挂整机。
  上游仓库的 `apps/cell-stream` 是独立 homebrew，其出站 HTTP/加密连接
  工作正常，可作为"独立进程联网"方案的现成参考。
- 构建注意：Docker 无法再挂载含中文的 `/Volumes/微PE工具箱/...` 路径
  （`mkdir /host_mnt/微PE工具箱: file exists`）。 workaround：把
  `docker-build.sh` / `docker-build-mac.sh` / `tests/netprobe` 复制到
  `/tmp/ps3build/PS3CDinfoPulgins/` 这类纯 ASCII 路径下构建，产物再拷回。
- 测试后已把 PS3 的 `boot_plugins.txt` 恢复为原始内容（仅 webftp_server.sprx）
  并重启，避免残留挂起线程。证据日志：`ps3_netprobe_backup/` 下的
  `netprobe_L2_hang.log`、`netprobe_L2_delay_hang.log`、
  `netprobe_L2_netinit_hang.log`、`netprobe_L2_socket_seed.log`、
  `netprobe_L2_fixed.log`。
