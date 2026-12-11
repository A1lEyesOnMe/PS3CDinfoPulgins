# PS3 CD Info Plugin

> **状态（2026-12-11，r48 收尾）**：XMB 显示 CD 信息（专辑/艺术家/曲目）已在 r36 实机确认；
> 封面可下载（21567 B JPEG），BIN 取图应答格式已验证正确。
> **唯一未达成**：封面经 XMB 上屏——这台 PS3 的 XMB 在干净状态下按 △ 不发起 AMG 查询，
> 插件侧所有可解释路径已逐轮排除，详见
> [docs/2026-12-11-项目总览与最终结论.md](docs/2026-12-11-项目总览与最终结论.md)。
>
> 正式发布：**v0.0.4**，`build/ps3_cd_info_plugin.sprx`（356,112 B，**不含封面**）。
> 注意：构建不可字节复现（同尺寸、md5 会变），比对请用大小与行为日志。
>
> 构建：`tools/build_plugin_official.ps1`（发布档：不带 `-EnableCover`）
> （Sony 官方 SDK 4.75；构建前需设 `TMPDIR`/`TMP`/`TEMP`，否则 `ppu-lv2-gcc` 静默 exit=3）


[中文](#中文) | [English](#english)

---

## 中文

### 这是什么

一个 PS3 SPRX 插件，让 XMB 重新显示音频 CD 的**艺术家、专辑名、流派、曲目**，并为未来的封面链路保留完整数据结构。

XMB 自带一套在线 CD 信息协议，但其服务器（`dmr.allmusic.com` 的 AMG 服务）早已停运，今天的真机插 CD 只能看到 "Track 1"、"Track 2"。插件的做法与"拦截网络请求"**不同**：它在本机起一个应答服务，然后只把固件模块 `x3_amgsdk` 里的**两个数据常量**改成指向本机——端口 80 改为 8790、主机名改为 `127.0.0.1`。固件照常发它自己的请求，照常解析回包，显示完全是原生的。

| 项目 | 状态 |
| --- | --- |
| 产物 | `build/ps3_cd_info_plugin.sprx`（356,112 B，v0.0.4，无封面） |
| 工具链 | Sony 官方 SDK 4.75，Windows PowerShell 构建；不再使用 PSL1GHT / Docker |
| 数据源 | musicbrainz.org（元数据）；封面只走 iTunes（Search API + mzstatic CDN） |
| 传输 | 裁剪版 PolarSSL 1.3.9；本地应答为纯 HTTP，监听 127.0.0.1:8790 |
| 固件改动 | 两处**数据**补丁，非代码 hook；需持久 opt-in 文件 |
| 真机测试 | 已验证 TOC→DiscID→MB→AMG→**XMB 显示封面以外的全链**（r36 XMB 已显示专辑/艺术家/曲目）；封面下载与 BIN 应答格式已验证，仅封面上屏未达成 |

### 工作原理

```mermaid
flowchart LR
    A["XMB 插 CD<br/>x3_amgsdk 发 sdkrequest"] --> B["插件读内存机器码<br/>li r0,80 → li r0,8790"]
    B --> C["插件改内存字符串<br/>allmusic... → 127.0.0.1"]
    C --> D["本机监听 8790<br/>recv HTTP 请求"]
    D2["固件按新常量 connect :8790<br/>与 webMAN 占用的 TCP:80 无关"] --> D
    D --> E["读光驱 TOC (ATAPI)<br/>或固定样例模式"]
    E --> F["MusicBrainz DiscID 查询<br/>TLS 1.2 后台"]
    F --> G["构建 30 槽 AMG 专辑记录"]
    G --> H["回固件解析器 sub_2D0C"]
    H --> I["XMB 显示 Album / Artist / Genre / 曲目"]
    G -. "槽 10/16/17/24 封面引用（默认关闭）" .-> J["二次 BIN 取图请求"]
    J -.-> K["'A' 分节 slot0 = JPEG"]
```

关键设计点：

- **先监听，后打补丁。** 补丁一落地固件随时可能查询；此时端口没 bind 会拿到 connection refused，实测整机卡死且日志无任何请求。
- **持久化 opt-in。** 默认不打补丁；必须创建 `/dev_hdd0/cdinfo_patch.txt`。历史上开关放在 `/dev_hdd0/tmp/`，重启即丢，曾导致补丁裸跑挂死开机。
- **写原语自检 opt-in。** 自检本身要发 syscall8 写内存，官方构建下曾让 serve 线程静默消失；现在需显式放 `/dev_hdd0/tmp/cdinfo_selftest` 才执行。失败则一个字节都不写。
- **单线程。** loader 上下文只有第一次 `sys_ppu_thread_create` 能返回，第二次卡死。worker 初始化后直接常驻跑 serve 循环，不再创建线程。
- **FreeDB 8 位 ID 只作缓存/日志标识**；MusicBrainz 查询用从 TOC 独立计算的 28 字符 DiscID。gnudb 的 `DISCID=` 字段值不能直接反查——必须用完整 TOC 做 `cddb query`，其数据库 key 与记录内的 DISCID 不同。

### AMG 二进制协议逆向结论

**传输**：`POST http://dmr.allmusic.com/sdkrequest HTTP/1.0`，multipart 字段名 `data`，二进制体以 `BIN ` 开头；纯 HTTP 1.0，无 UA/TLS。服务器由 `/setting/music/cddaServer` 选择。

**容器编码**（解析器 sub_95CC）：`byte[0]` = 条目数 N，随后 N+1 个大端 u32 偏移表；条目 i 数据 = `base+off[i]`，长度 = `off[i+1]-off[i]`。整包大端（sub_8D08 做 bswap16/32）。

**专辑记录 30 槽位**（解析器 sub_2D0C）：

| 槽位 | 类型 | 作用 |
|---|---|---|
| 0 | 字符串 | 开关而非值：填了让曲目取专辑级 artist，留空取每轨自己的 artist；自身不显示 |
| 1 / 4 / 9 | 字符串 | Album / Artist（碟图标）/ Genre（仅曲目界面） |
| 10, 16, 17, 24 | 容器 | 封面引用 `{u32,u32}`；**填文本会硬锁机**，默认全空 |
| 11 | u16 | Disc Number 后半 |
| 15 | 容器 | 曲目组（轨道列表 + 两个数字） |
| 22 / 23 | 字符串 / 裸字节 | 发行日期 / 总时长；消费者未定位，显示效果零证据 |
| 28 / 29 | u16 | 照抄上游真机验证值 0 / 7；"29 须大于 6"是黑盒经验，4.91 的 x3_amgsdk 里无此判断，详见 §7 |

**轨道记录 17 字段**：field 1 = 曲名，field 6 = 四项字符串组，位置 2 是该轨自己的 artist，field 15/16 必须发 0。

**图像响应**：HTTP 头之后是 `[1B 类型][4B 长度][数据]` 分节列表，类型枚举 `T A D G N P C O E`；`'A'` 节是一条 30 槽记录，**槽位 0 = JPEG 原始字节**。

完整槽位表与证据等级见 [AMG_RECORD_FORMAT.md](docs/AMG_RECORD_FORMAT.md)，逆向过程见 [逆向分析汇总](docs/2026-12-10-逆向分析汇总.md)。

槽位 28/29 已用本地 IDA 独立复核：4.91 的 `sub_2D0C` 只把它们读成两个 i16，并没有任何 ">6" 的比较；上游的"必须大于 6"是黑盒经验，不是固件里的条件。详见 [AMG_RECORD_FORMAT.md §7](docs/AMG_RECORD_FORMAT.md)。

### 构建与安装

**构建**（Windows PowerShell 5.1 / 7）：SDK 与工具链默认位于 `D:\PS3officialSDK\sdk475\cell`、`D:\PS3officialSDK\toolchain\cell`；可用 `CDINFO_SDK_ROOT` / `CDINFO_TC_ROOT` 覆盖。产物统一出到 `build/`。

```powershell
# 固定 AMG 样例 + 离线封面样例（当前产物，下一步上机验证）
powershell.exe -NoProfile -ExecutionPolicy Bypass -File tools/build_plugin_official.ps1 -LookupMode 3 -EnableCover

# 固定 AMG 文字样例（封面关闭，作对照）
powershell.exe -NoProfile -ExecutionPolicy Bypass -File tools/build_plugin_official.ps1 -LookupMode 3

# 完整在线路径（构建成功不等于真机验证通过）
powershell.exe -NoProfile -ExecutionPolicy Bypass -File tools/build_plugin_official.ps1 -LookupMode 0 -EnableCover
```

| 参数 | 默认 | 含义 |
|---|---|---|
| `-LookupMode 0..3` | 0 | 0 完整在线；1 仅 TOC；2 空响应；3 固定 AMG 样例 |
| `-ProbeLevel 0..5` | 0 | 启动二分；4/5 自动启用安全模式 |
| `-SafeMode` | 关 | 只监听，不打固件补丁 |
| `-EnableCover` | 关 | 启用封面引用与取图路径；配合模式 3 使用内置样例，无需网络 |
| `-EnableExtraSlots` | 关 | 扩展 AMG 槽位 22/23，待真机验证 |
| `-CobraThread` | 关 | Cobra 代建线程诊断路径 |

产物在 `build/`，同目录 `build_config.json` 记录档位、时间、大小与 SHA256。每次构建覆盖标准产物，部署前核对配置。编译/链接/打包失败均非零退出。

**安装**：

1. 复制 `ps3_cd_info_plugin.sprx` 到 `/dev_hdd0/plugins/`；
2. 加入 `/dev_hdd0/boot_plugins.txt`；
3. 创建 `/dev_hdd0/cdinfo_enable.txt`（持久总开关，缺失则插件惰性退出）；
4. 确认安全后创建 `/dev_hdd0/cdinfo_patch.txt` 才启用固件数据补丁；
5. 重启，插入音频 CD。需在 XMB 音乐列打开；必要时选 "Get Track Information"。

不要在没有可靠写内存能力的环境启用补丁。救机：FTP 删掉 `cdinfo_patch.txt` 和 `cdinfo_enable.txt` 即可安全重启。

**宿主机验证**：

```powershell
python tests/local/run_host_tests.py
python tests/local/validate_r25_compat.py
```

需要 GCC（Windows 默认 `C:/mingw64/bin/gcc.exe`，可用 `HOST_CC` 指定）。当前结果：模式 0 与模式 3 均通过官方编译链接打包；兼容运行时 8 项通过；宿主机套件 **14/15**，`test_99track` 因 32 KB scratch 容量不足失败，属原有限制（已用迁移前源码复现同样失败）。

### 封面链路（宿主机已验证部分）

**正式发布档不含封面**（封面代码不编译进产物）。需要封面时用 `-EnableCover` 单独构建（实验档），取图顺序见 `src/musicbrainz.c` 的 `mb_fetch_cover()`：

1. iTunes Search（按艺术家 + 专辑名，取首个结果的 `artworkUrl100` 升到 250×250）；
2. mzstatic CDN 取图（同一域名下两次 HTTP）。


宿主机覆盖（`tests/test_cover_pipeline.c`）：**只走 iTunes、不再访问 CAA**、尺寸段升到 250、**JPEG 内含 `\r\n\r\n` 不被误切**、Content-Length 不符/超限、chunked 拒绝、HTML 误响应、缺 EOI 截断、代理双 HTTP 头、缓冲不足干净失败。

同时修掉三处真实缺陷：

- **二进制解析**：原实现用字符串查找切 HTTP body，JPEG 内部出现 `\r\n\r\n` 会切错；改为只扫头部、按 Content-Length 校验，并校验 SOI/EOI。
- **缓存被覆盖**：图像应答原先复用文字 AMG 缓冲，会破坏后续文字响应；改为独立发送。
- **内存预算**：封面缓存从 160 KB 降到 24 KB；图像应答不再复制整张 JPEG，改为「130 B 头 + JPEG」两次裸发。`amg_server.o` 实测 `.bss`：模式 3 纯文字 53,392 B，开封面 78,112 B（+24,720 B）。

新增离线封面样例 `include/amg_test_cover.h`（32×32，791 B JPEG）。`-LookupMode 3 -EnableCover` 时图像引用槽直接指向这张内置图，**不读光驱、不联网**，可单独验证「引用槽 → BIN 请求 → 图像应答」。

> 构建时发现并修复两个隐蔽缺陷：
>
> 1. **封面代码被优化删除**：模式 3 原先从不写 `cover_len`，GCC 判定分支恒假后把整条封面路径连同缓冲一起删掉——表面"构建成功"，产物里却没有封面代码。现已补上样例赋值，并用符号检查确认 `cover_buf`/`cover_head` 真实存在。
> 2. **缺 `strtoul`**：`compat_impl.c` 只提供了 `strtol`/`_Stoul`。模式 3 因 `mb_query` 被 GC 掉而侥幸能链接；一旦开启封面，`amg_server.c` 的 `strtoul` 就被引用，链接报 undefined reference。现已补上按 unsigned long 累加（8 位 hex 在 32 位 long 上会翻符号）的实现，并加 4 条宿主机断言。

三种官方产物：

| 档位 | 文件 | 大小 |
|---|---|---|
| 正式发布 v0.0.4（无封面） | `ps3_cd_info_plugin.sprx` | 356,112 B |
| 模式 3 + 纯文字（对照） | `ps3_cd_info_plugin_plain.sprx` | 338,168 B |
| 模式 0 + 在线封面 | `ps3_cd_info_plugin_live_cover.sprx` | 344,384 B |

**仍未验证（需真机）**：XMB 是否真的发出 BIN 请求、能否正确解码这张 JPEG；24 KB 上限下大封面是否够用；iTunes/mzstatic 域名在 VSH 裸线程里的可达性。

### 排错

日志：`/dev_hdd0/tmp/cd_plugin_debug.log`（**只此一份**，启动/运行时/追踪全写这里）。

| 现象 | 含义 / 处置 |
|---|---|
| 无日志 | 插件未加载，检查 `boot_plugins.txt` 路径是否带前导 `/` |
| `plugin inert: no cdinfo_enable.txt` | 持久总开关缺失，创建它 |
| `selftest skipped (opt-in)` | 正常默认行为；要验写原语才放 `cdinfo_selftest` |
| `write primitive unavailable` | 904/905、PS3MAPI、native201 全失败，不碰固件 |
| `patch disabled (no cdinfo_patch.txt)` | 默认安全态，监听仍在跑 |
| `port 8790 unavailable, giving up` | 端口被占；检查其它服务，或删 LAN flag 只监听回环 |
| `no port constant` / `no host string` | x3_amgsdk 未加载或固件版本不匹配 |
| 插碟后整机卡死 | 补丁先于监听或写原语不可用；先删 `cdinfo_patch.txt` |
| 模式 3 显示不对 | 固定样例只验证字节结构，不代表 XMB 解码正确 |
| TLS 握手失败 | 现有路径为 `SSL_VERIFY_NONE`；固件 cellHttp 握手原因未实机证实 |

### 模块说明

| 模块 | 职责 |
|---|---|
| `src/main.c` | PRX 入口；loader 裸线程转 worker；持久开关与档位判定 |
| `src/amg_patch.c` | 枚举 PRX 定位 `x3_amgsdk`，按指令模式改端口常量、按字符串匹配改主机名 |
| `src/amg_server.c` | 8790 监听、HTTP/BIN 请求解析、respond-first、单线程 serve 循环 |
| `src/mem_write.c` | 写原语分档探测（debug905 → PS3MAPI → native201）与自检 |
| `src/toc_reader.c` | LV2 storage syscall + ATAPI READ TOC、MSF 解析、FreeDB DiscID |
| `src/musicbrainz.c` | TLS 客户端、DiscID 查询、JSON 解析、缓存、限流、封面下载 |
| `src/amg_response.c` | 30 槽 AMG 专辑/图像响应构建（纯字节操作，宿主机可测） |
| `src/compat_impl.c` | 官方 SDK 兼容运行时与零 libc 映射 |
| `src/debug.c` | 文件日志与 VSH 安全通知 |
| `tools/` | 官方构建、签名、诊断及构建产物交接脚本 |
| `docs/`、`upstream/`、`ida_work/` | 实测记录、上游参考与逆向资料 |

### 致谢

- [simple-cd-info](https://codeberg.org/mohasi/ps3-dev)（mohasi）— AMG 格式、槽位实测与"只改数据不改代码"的 HEN 兼容方案
- [bucanero/ps3libraries](https://github.com/bucanero/ps3libraries) — polarssl/curl 的 PSL1GHT portlibs 构建脚本
- [RPCS3](https://github.com/RPCS3/rpcs3) — 公开 key_vault 与 PS3 系统结构参考
- [MusicBrainz](https://musicbrainz.org/) / [Cover Art Archive](https://coverartarchive.org/) / [gnudb](https://gnudb.org/) — 开放元数据与封面

---

## English

### What is this

A PS3 SPRX plugin that restores audio-CD information — artist, album, genre and track titles — on the XMB.

XMB ships with an online CD-info protocol, but its server (the AMG service behind `dmr.allmusic.com`) has been dead for years, so a console today only shows "Track 1", "Track 2". Rather than hooking network calls, this plugin runs a local responder and changes **two data constants** in the firmware module `x3_amgsdk`: port 80 → 8790 and the hostname → `127.0.0.1`. The firmware issues its own request and parses the reply itself, so the display stays native.

| | |
| --- | --- |
| Artifact | `build/ps3_cd_info_plugin.sprx` (356,112 B, v0.0.4, no cover) |
| Toolchain | Sony official SDK 4.75, Windows PowerShell; no PSL1GHT / Docker |
| Data sources | musicbrainz.org (metadata), coverartarchive.org (covers, off by default) |
| Transport | trimmed PolarSSL 1.3.9; local responder is plain HTTP on 127.0.0.1:8790 |
| Firmware changes | two **data** patches, not code hooks; persistent opt-in required |
| Real-hardware testing | load/log/listen/accept/local HTTP/LAN responder and TCP:443 verified; full TOC→MB→AMG→XMB loop still open |

### How it works

```mermaid
flowchart LR
    A["XMB inserts CD<br/>x3_amgsdk sends sdkrequest"] --> B["plugin reads machine code in memory<br/>li r0,80 → li r0,8790"]
    B --> C["plugin rewrites string in memory<br/>allmusic... → 127.0.0.1"]
    C --> D["local listener on 8790<br/>receives HTTP request"]
    D2["firmware connects :8790 using new constants;<br/>unrelated to TCP:80 held by webMAN"] --> D
    D --> E["read disc TOC (ATAPI)<br/>or fixed sample mode"]
    E --> F["MusicBrainz DiscID lookup<br/>TLS 1.2 background"]
    F --> G["build 30-slot AMG album record"]
    G --> H["firmware parser sub_2D0C"]
    H --> I["XMB shows Album / Artist / Genre / tracks"]
    G -. "cover refs slots 10/16/17/24, off by default" .-> J["second BIN image request"]
    J -.-> K["'A' section slot 0 = JPEG"]
```

Key design points:

- **Listen first, patch second.** Once the patch lands the firmware can query at any moment; an unbound port yields connection refused, which was observed to hard-lock the console with no request in the log.
- **Persistent opt-in.** No patch by default; `/dev_hdd0/cdinfo_patch.txt` must exist. An earlier switch under `/dev_hdd0/tmp/` was wiped on reboot, once leaving the patch active and hanging boot.
- **Write-primitive self-test is opt-in.** The test itself issues syscall8 writes and once made the serve thread vanish silently in the official build; `/dev_hdd0/tmp/cdinfo_selftest` enables it. On failure no byte is written.
- **Single thread.** Only the first `sys_ppu_thread_create` returns in the loader context; the worker stays resident in the serve loop.
- The 8-digit FreeDB ID is a cache/log label only. MusicBrainz uses a 28-character DiscID computed from the TOC. A gnudb `DISCID=` value cannot be used to read back directly — its database key differs; query with the full TOC.

### AMG binary protocol (RE notes)

**Transport**: `POST http://dmr.allmusic.com/sdkrequest HTTP/1.0`, multipart field `data`, body starts with `BIN `; plain HTTP 1.0, no UA/TLS.

**Container encoding** (parser sub_95CC): `byte[0]` = entry count N, then N+1 big-endian u32 offsets; entry i spans `base+off[i]`..`off[i+1]`.

**Album record, 30 slots** (parser sub_2D0C):

| Slot | Type | Meaning |
|---|---|---|
| 0 | string | Switch, not a value: filled → tracks use album artist; empty → per-track artist; never displayed |
| 1 / 4 / 9 | string | Album / Artist (disc icon) / Genre (track screens only) |
| 10, 16, 17, 24 | container | Cover refs `{u32,u32}`; **text hard-locks the console**, left empty by default |
| 11 | u16 | Disc Number, second half |
| 15 | container | Track group (track list + two numbers) |
| 22 / 23 | string / raw bytes | Release date / total length; consumer never located, no display evidence |
| 28 / 29 | u16 | Upstream's hardware-verified values 0 / 7; the "must exceed 6" rule is black-box observation, no such check exists in 4.91 x3_amgsdk — see §7 |

**Track record, 17 fields**: field 1 = title, field 6 = group of four strings (position 2 = that track's artist), fields 15/16 must be zero.

**Image response**: after the HTTP header, `[1B type][4B length][data]` sections with types `T A D G N P C O E`; the `'A'` section is a full 30-slot record whose **slot 0 is raw JPEG**.

Full slot table and evidence levels: [AMG_RECORD_FORMAT.md](docs/AMG_RECORD_FORMAT.md); RE trail: [逆向分析汇总](docs/2026-12-10-逆向分析汇总.md).

Slots 28/29 were independently checked in IDA: the 4.91 `sub_2D0C` only reads them as two i16 values and contains no ">6" comparison. The upstream "must exceed 6" rule is a black-box observation, not a firmware condition — see [AMG_RECORD_FORMAT.md §7](docs/AMG_RECORD_FORMAT.md).

### Build & install

**Build** — Windows PowerShell 5.1 / 7. SDK at `D:\PS3officialSDK\sdk475\cell`, toolchain at `D:\PS3officialSDK\toolchain\cell`; override with `CDINFO_SDK_ROOT` / `CDINFO_TC_ROOT`. All outputs go to `build/`.

```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File tools/build_plugin_official.ps1 -LookupMode 3 -EnableCover
powershell.exe -NoProfile -ExecutionPolicy Bypass -File tools/build_plugin_official.ps1 -LookupMode 3
powershell.exe -NoProfile -ExecutionPolicy Bypass -File tools/build_plugin_official.ps1 -LookupMode 0 -EnableCover
```

| Flag | Default | Meaning |
|---|---|---|
| `-LookupMode 0..3` | 0 | 0 online; 1 TOC only; 2 empty response; 3 fixed AMG sample |
| `-ProbeLevel 0..5` | 0 | startup bisection; 4/5 imply safe mode |
| `-SafeMode` | off | listen only, never patch firmware |
| `-EnableCover` | off | cover refs and image path; with mode 3 it uses the built-in sample (no network) |
| `-EnableExtraSlots` | off | slots 22/23, unverified |
| `-CobraThread` | off | Cobra thread diagnostic path |

Artifact and `build_config.json` are in `build/`. Failures exit non-zero.

**Install**:

1. Copy `ps3_cd_info_plugin_official.sprx` to `/dev_hdd0/plugins/`;
2. add it to `/dev_hdd0/boot_plugins.txt`;
3. create `/dev_hdd0/cdinfo_enable.txt` (persistent master switch);
4. only after confirming stability, create `/dev_hdd0/cdinfo_patch.txt` to enable firmware patches;
5. reboot and insert an audio CD; open the Music column, or use "Get Track Information".

Recovery: delete `cdinfo_patch.txt` and `cdinfo_enable.txt` over FTP, then reboot.

**Host-side validation**:

```powershell
python tests/local/run_host_tests.py
python tests/local/validate_r25_compat.py
```

Requires GCC (default `C:/mingw64/bin/gcc.exe`, override with `HOST_CC`). Current result: modes 0 and 3 compile/link/package; 8 compat checks pass; host suite **14/15** — `test_99track` fails because the 32 KB scratch cannot hold the 99-track fixture, a pre-existing limit (reproduced with the pre-migration source).

### Cover pipeline (host-verified parts)

Covers are off by default; enable with `-EnableCover`. `mb_fetch_cover()` uses **iTunes Search only** (CAA chain removed in r57).

Covered on the host (`tests/test_cover_pipeline.c`): iTunes-only path, no CAA access, size segment upgraded to 250, **JPEG containing `\r\n\r\n` not mis-split**, Content-Length mismatch/overflow, chunked rejected, HTML body rejected, truncated JPEG rejected, proxy double-header, clean failure on small buffer.

Three real defects fixed along the way:

- **Binary parsing** — the old code located the body by string search, so `\r\n\r\n` inside a JPEG caused mis-slicing. Now only headers are scanned, Content-Length is enforced, and SOI/EOI are validated.
- **Cache corruption** — the image reply reused the album buffer and could corrupt later text replies. It now sends independently.
- **Memory** — cover cache reduced 160 KB → 24 KB; the image reply is no longer copied whole but sent as a 130-byte header plus the JPEG. Measured `amg_server.o` `.bss`: 53,392 B (mode 3, text only) vs 78,112 B with cover (+24,720 B).

New offline sample `include/amg_test_cover.h` (32×32, 791 B JPEG). With `-LookupMode 3 -EnableCover` the image-ref slots point at this embedded JPEG — **no drive, no network** — isolating "ref slots → BIN request → image reply".

> A subtle trap was found and fixed: mode 3 never wrote `cover_len`, so GCC proved the branch dead and removed the entire cover path and its buffers. The build looked successful while the artifact contained no cover code. Symbol checks now confirm `cover_buf`/`cover_head` are really present.

**仍未验证（需真机）**：XMB 是否真的发出 BIN 请求、能否正确解码这张 JPEG；24 KB 上限下大封面是否够用；iTunes/mzstatic 域名在 VSH 裸线程里的可达性。

Three artifacts:

| Mode | File | Size |
|---|---|---|
| mode 3 + offline cover (default) | `ps3_cd_info_plugin_official.sprx` | 339,904 B |
| mode 3 text only (control) | `ps3_cd_info_plugin_plain.sprx` | 338,168 B |
| mode 0 + online cover | `ps3_cd_info_plugin_live_cover.sprx` | 344,384 B |

Two subtle defects were also found by building:

1. **Cover code silently optimised away** — mode 3 never wrote `cover_len`, so GCC proved the branch dead and removed the cover path and buffers. Now fixed and checked with symbol inspection.
2. **Missing `strtoul`** — `compat_impl.c` only had `strtol`/`_Stoul`. Mode 3 linked by luck because `mb_query` was GC'd; enabling covers referenced `strtoul` in `amg_server.c` and the link failed with an undefined reference. Now implemented with unsigned accumulation (8 hex digits flip sign in 32-bit `long`) plus 4 host assertions.

### Troubleshooting

Logs: `/dev_hdd0/tmp/cd_plugin_debug.log` (single file: startup + runtime + trace).

| Symptom | Meaning / fix |
|---|---|
| no log | plugin not loaded; check for leading `/` in `boot_plugins.txt` |
| `plugin inert: no cdinfo_enable.txt` | create the persistent master switch |
| `selftest skipped (opt-in)` | expected default; add `cdinfo_selftest` only to test writes |
| `write primitive unavailable` | 904/905, PS3MAPI and native201 all failed; firmware untouched |
| `patch disabled (no cdinfo_patch.txt)` | safe default; listener still running |
| `port 8790 unavailable` | port taken; check other services or drop the LAN flag |
| `no port constant` / `no host string` | x3_amgsdk not loaded or firmware mismatch |
| console locks after inserting disc | patch landed before listener, or write primitive failed; delete `cdinfo_patch.txt` |
| mode 3 display wrong | fixture validates byte structure only, not XMB decoding |
| TLS handshake failure | path uses `SSL_VERIFY_NONE`; cellHttp cause not confirmed on hardware |

### Modules

| Module | Role |
|---|---|
| `src/main.c` | PRX entry; loader thread → worker; master switch and stage gating |
| `src/amg_patch.c` | locate `x3_amgsdk` via PRX enumeration; rewrite port constant by instruction pattern and hostname by string match |
| `src/amg_server.c` | listener on 8790, HTTP/BIN parsing, respond-first, single-thread serve loop |
| `src/mem_write.c` | write-primitive tier probe (debug905 → PS3MAPI → native201) and self-test |
| `src/toc_reader.c` | LV2 storage syscall + ATAPI READ TOC, MSF parsing, FreeDB discid |
| `src/musicbrainz.c` | TLS client, DiscID lookup, JSON parsing, caches, rate limit, cover download |
| `src/amg_response.c` | 30-slot album/image response builders (pure byte ops, host-testable) |
| `src/compat_impl.c` | official-SDK compatibility runtime and zero-libc mapping |
| `src/debug.c` | file logging and VSH-safe notification |
| `tools/` | official build, signing, diagnostics and artifact handoff scripts |
| `docs/`, `upstream/`, `ida_work/` | test records, upstream reference and RE material |

### Credits

- [simple-cd-info](https://codeberg.org/mohasi/ps3-dev) by mohasi — AMG format, slot experiments, and the data-only approach that works on HEN
- [bucanero/ps3libraries](https://github.com/bucanero/ps3libraries) — polarssl/curl portlibs scripts
- [RPCS3](https://github.com/RPCS3/rpcs3) — public key_vault and PS3 structure reference
- [MusicBrainz](https://musicbrainz.org/) / [Cover Art Archive](https://coverartarchive.org/) / [gnudb](https://gnudb.org/) — open metadata and covers
