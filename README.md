# PS3 CD Info Plugin

[中文](#中文) | [English](#english)

---

## 中文

### 这是什么

一个 PS3 SPRX 插件，让 XMB 显示**音频 CD 的完整信息**——艺术家、专辑名、
流派、发行日期、每轨时长，以及**专辑封面**。

XMB 本身有一套在线 CD 信息协议，但其服务器（`dmr.allmusic.com` 的 AMG 服务）
早已停运，所以今天的真机插 CD 只能看到 "Track 1"、"Track 2"。这个插件 hook
了 XMB 的网络层，用 MusicBrainz 的开放数据**重建**这套协议的响应。

| 项目 | 状态 |
| --- | --- |
| 产物 | `ps3_cd_info_plugin.sprx`（526 KB） |
| 数据源 | musicbrainz.org（元数据）、coverartarchive.org（封面） |
| 传输 | HTTPS / TLS 1.2，静态链接裁剪版 PolarSSL 1.3.9 |
| 运行环境 | Evilnat Cobra / Mamba / PS3HEN 等提供 PS3MAPI 的 CFW/HEN |
| 真机测试 | 尚未进行 |

### 工作原理

XMB 显示一张 CD 的原生链路（逆向自固件模块 `x3_amgsdk.sprx`）：

1. 插 CD 后，XMB 发 CDDB 查询拿基础信息；
2. XMB 的 AMG 客户端向 `dmr.allmusic.com/sdkrequest` 发 **BIN 二进制请求**，
   拿回 30 槽位的专辑记录；
3. 记录的槽位 10/16/17/24 是**封面引用**，XMB 据此发第二次 BIN 请求取图，
   `'A'`（Artwork）节里槽位 0 就是 JPEG 字节；
4. 封面写入 mms 数据库，以 `ICON0.PNG` 形式显示。

插件在 VSH 进程内 hook 三个 sys_net 入口（PS3MAPI 写代码页 + trampoline），
在协议链的三个位置注入自己：

| Hook | 拦截什么 | 注入什么 |
| --- | --- | --- |
| `send` | XMB 的 CDDB 查询 / AMG BIN 请求 | 提取触发信号，起后台预取线程 |
| `recv` | 原始响应 | 替换为插件生成的 AMG 二进制 |
| `netGetHostByName` | 对已停运 `dmr.allmusic.com` 的解析 | 重定向到在线 HTTP 服务器，让取图请求能建立连接 |

```mermaid
flowchart LR
    A["XMB 插入 CD<br/>发 CDDB query"] --> B["send hook<br/>起预取线程"]
    B --> C["读物理光驱 TOC (ATAPI)"]
    C --> D["MusicBrainz fuzzy 查询<br/>(TLS 1.2, 后台线程)"]
    D --> E["构建 AMG 专辑响应<br/>槽 10/16/17/24 = 封面引用"]
    D --> F["从 Cover Art Archive<br/>下载封面 JPEG"]
    E --> G["recv hook 替换响应"]
    G --> H["XMB 解析专辑记录"]
    H --> I["XMB 发 BIN 取图请求"]
    I --> J["netGetHostByName hook<br/>把 dmr.allmusic.com 指向可用服务器"]
    J --> K["recv hook 流式回放<br/>伪造图像响应 (slot 0 = JPEG)"]
    K --> L["封面写入 mms → ICON0 显示"]
    H --> M["文本信息显示"]
```

所有耗时操作（DNS、TLS、HTTP）都在后台线程 `cdinfo-mb` 完成；recv hook 只
做 memcpy 级替换，超时或失败一律放行原始数据，不破坏 XMB 原有流程。

### AMG 二进制协议逆向结论

**传输**：`POST http://dmr.allmusic.com/sdkrequest HTTP/1.0`（dev: dmrdev），multipart 表单，
字段名 `data`，二进制体以 `BIN ` 开头；认证用户 `AMG Test User`；服务器由
`/setting/music/cddaServer` 选择；无 UA/TLS，纯 HTTP 1.0。

**容器编码**（解析器 sub_95CC）：`byte[0]=条目数 N`，随后 N+1 个大端 u32 偏移表；
条目 i 数据 = `base+off[i]`，长度 = `off[i+1]-off[i]`。整包大端（sub_8D08 做 bswap16/32）。

**专辑记录 30 槽位（解析器 sub_2D0C，输出结构体）**：

| 槽位 | 类型/解析器 | 结构体偏移 | 推断语义 |
|------|------------|-----------|---------|
| 0,1 | 字符串 | +0, +4 | 专辑名 / 艺术家 |
| 2,3,4,5 | 字符串 | +8,+16,+20,+24 | 其它名称类 |
| 6,7 | 2字节 | +32,+34 | 数值 |
| 8,9 | 字符串 | +36,+40 | |
| **10** | **容器→{u32,u32}×1** | +44 | **图像引用 #1** |
| 11 | 2字节 | +48 | 碟数 |
| 12 | 字符串 | +52 | |
| 13 | 容器→16B×n (sub_28C0: int×4) | +56/60 | 子记录数组 |
| 14 | 容器→24B×n (sub_9FC4: int×6) | +64/68 | 子记录数组 |
| 15 | 容器→嵌套(72B×n sub_5FC4) | +72/76 | 演出者/曲目组 |
| **16** | **容器→{u32,u32}×n** | +80/84 | **图像引用 #2** |
| **17** | **容器→{u32,u32}×n** | +88/92 | **图像引用 #3** |
| 18 | 容器→44B×n (sub_25D0: 9int+3×u16) | +96/100 | **轨道记录** |
| 19,20 | 字符串 | +104,+108 | |
| **21** | **容器→字符串数组** | +112/116 | 标签列表 |
| 22 | 字符串 | +120 | 发行日期 |
| 23 | 2字节 | +128 | 总时长 |
| **24** | **容器→{u32,u32}×n** | +132/136 | **图像引用 #4** |
| **25** | 容器→嵌套(sub_2C20, 72B 块) | +140 | 嵌套子记录 |
| 26,27 | 字符串 | +12,+28 | |
| 28,29 | 2字节 | +126,+124 | |

**封面结论**：slot 10/16/17/24 四个槽位共用同一 8 字节解析器 sub_A184，
每项 = **两个大端 u32 {A, B}** —— 即 AMG 图像资产引用（A=资产/图像 ID，B=类型或尺寸码）。
XMB 上层用该引用二次请求图像；字符串 `ICON0.PNG`、`ICON0_%02d.PNG`、
`Music:Common.thumbnail(+offset+size)` 证明最终封面以 JPEG BLOB 存入 mms 数据库并靠
offset/size 定位。

**图像响应**：HTTP 头之后是分节列表 `[1B 类型][4B 长度][数据]`，类型枚举
`T/A/D/G/N/P/C/O/E`；类型 `'A'`（Artwork）节是一条完整的 30 槽位记录
（复用专辑解析器 sub_40DC），**槽位 0 = JPEG 原始字节**。

### 封面数据源

插件在元数据查询时保存 release MBID，预取线程从 `coverartarchive.org` 取
`front-250`（307 重定向到 archive.org，手动跟随一次，校验 JPEG SOI）。

### 构建与安装

**构建**（推荐 Docker，完整工具链已封装在 `ps3dev-toolchain` 镜像）：

```sh
docker build -t ps3dev-toolchain .
docker run --rm -v "$(pwd):/build" -w /build ps3dev-toolchain make -B
# Git Bash 下也可以: ./docker-build.sh
```

镜像内含 ps3toolchain（PPU/SPU）、PSL1GHT、裁剪版 PolarSSL 1.3.9 与裁剪版
libnet；GNU 源码包预下载于 `tarballs/`（SHA256 已核对）。构建流程为 PPU 交叉
编译 → 链接 `lv2-sprx.o` → strip → `sprxlinker` → `fself`。

**安装**：

1. 复制 `ps3_cd_info_plugin.sprx` 到 `/dev_hdd0/plugins/`；
2. 路径加入 `/dev_hdd0/boot_plugins.txt`；
3. 确认 Cobra/Mamba/PS3HEN 与 PS3MAPI 已启用，重启，插入音频 CD。

不要在 OFW 或无 PS3MAPI 写内存能力的环境加载。

**宿主机验证**（无需 PS3 工具链）：

```sh
gcc -std=c99 -Wall -Wextra -I./include -o test_amg_slots \
    tests/test_amg_slots.c src/amg_response.c
gcc -std=c99 -Wall -Wextra -I./include -o test_amg_cover \
    tests/test_amg_cover.c src/amg_response.c
./test_amg_slots   # 槽位 22/23、轨道时长、容器偏移遍历
./test_amg_cover   # 封面引用槽结构、四槽一致性、图像响应 slot0=JPEG
```

### 排错

日志：`/dev_hdd0/tmp/cd_plugin.log` 与 `cd_plugin_debug.log`。

封面链路的关键日志按序检查：`DNS redirect target resolved` →
`Cover fetched: N bytes` → `AMG BIN request`。

| 现象 | 含义 / 处置 |
| --- | --- |
| 日志不存在 | 插件未被加载，检查 `boot_plugins.txt` 路径 |
| `Failed to install network hook` | PS3MAPI 不可用或 VSH 代码页不可写 |
| `DNS hook failed, cover disabled` | DNS hook 安装失败，文本功能不受影响 |
| `Prefetch not ready (state=0)` | 预取超时，可调大 `PREFETCH_MAX_WAIT_MS`（默认 12s） |
| `Cover not ready (state=2)` | 封面下载失败（无 MBID / CAA 无此专辑 / 网络） |
| TLS 握手失败（-0x....） | 打开 `mb_http_get` 的 `ssl_set_dbg` 排障 |
| 部分唱片查不到 | MusicBrainz 无对应 TOC（404 进负缓存） |
| 启动异常 | 用 CFW/HEN 安全模式启动后移除插件条目 |
| 封面引用引发异常 | `src/musicbrainz.c` 的 `cdinfo_to_amg_album` 中 `coverRefId` 置 0 回退 |

### 模块说明

| 模块 | 职责 |
| --- | --- |
| `src/main.c` | PRX 启停入口 |
| `src/toc_reader.c` | LV2 storage syscall + ATAPI `READ TOC (0x43)`、MSF 解析、FreeDB discid |
| `src/hook_net.c` | send/recv/netGetHostByName 三重 hook、预取线程、AMG phase 状态机、流式回放 |
| `src/musicbrainz.c` | TLS 客户端、fuzzy TOC 查询、手写 JSON 解析、LRU/负缓存、限流、封面下载 |
| `src/amg_response.c` | AMG 专辑/图像响应构建（纯字节操作，宿主机可测） |
| `src/formatter.c` | CDDB 文本回退、HTTP 包装 |
| `src/debug.c` | 日志与 VSH 通知 |
| `tests/` | 宿主机字节级测试 |

### 致谢

- [simple-cd-info](https://codeberg.org/mohasi/ps3-dev)（mohasi）— AMG 格式
  与槽位显示的实测成果，本项目协议工作的地基
- [bucanero/ps3libraries](https://github.com/bucanero/ps3libraries) —
  polarssl/curl 的 PSL1GHT portlibs 构建脚本
- [RPCS3](https://github.com/RPCS3/rpcs3) — 公开 key_vault（4.x SELF 解密
  密钥）与 PS3 系统结构参考
- [MusicBrainz](https://musicbrainz.org/) /
  [Cover Art Archive](https://coverartarchive.org/) — 开放元数据与封面

---

## English

### What is this

A PS3 SPRX plugin that makes XMB display **full audio-CD information** —
artist, album, genre, release date, per-track durations, and the **album
cover**.

XMB ships with an online CD-info protocol, but its server (the AMG service
behind `dmr.allmusic.com`) has been dead for years, so a real console today
only shows "Track 1", "Track 2". This plugin hooks XMB's network layer and
**rebuilds** that protocol's responses from MusicBrainz's open data.

| | |
| --- | --- |
| Artifact | `ps3_cd_info_plugin.sprx` (526 KB) |
| Data sources | musicbrainz.org (metadata), coverartarchive.org (covers) |
| Transport | HTTPS / TLS 1.2, statically linked trimmed PolarSSL 1.3.9 |
| Environment | Evilnat Cobra / Mamba / PS3HEN — any CFW/HEN exposing PS3MAPI |
| Real-hardware testing | not yet |

### How it works

The native pipeline for a CD (recovered from the firmware module
`x3_amgsdk.sprx`):

1. On disc insertion XMB issues a CDDB query for basic info;
2. XMB's AMG client sends a **binary BIN request** to
   `dmr.allmusic.com/sdkrequest` and parses a 30-slot album record;
3. Slots 10/16/17/24 hold **cover references**; XMB issues a second BIN
   request, and the `'A'` (Artwork) section carries a 30-slot record whose
   **slot 0 is the JPEG**;
4. The cover lands in the mms database and renders as `ICON0.PNG`.

Three sys_net hooks (PS3MAPI page write + trampoline) inject at three points:

| Hook | Intercepts | Injects |
| --- | --- | --- |
| `send` | XMB's CDDB query / AMG BIN request | trigger signal, spawns the prefetch worker |
| `recv` | the original response | plugin-built AMG binary |
| `netGetHostByName` | lookups for the dead `dmr.allmusic.com` | redirect to a live HTTP server so the image request can connect |

```mermaid
flowchart LR
    A["XMB inserts CD<br/>sends CDDB query"] --> B["send hook<br/>spawns prefetch worker"]
    B --> C["read physical TOC (ATAPI)"]
    C --> D["MusicBrainz fuzzy lookup<br/>(TLS 1.2, background thread)"]
    D --> E["build AMG album response<br/>slots 10/16/17/24 = cover refs"]
    D --> F["download cover JPEG<br/>from Cover Art Archive"]
    E --> G["recv hook replaces response"]
    G --> H["XMB parses album record"]
    H --> I["XMB issues BIN image request"]
    I --> J["netGetHostByName hook<br/>points dmr.allmusic.com to a live server"]
    J --> K["recv hook streams forged<br/>image response (slot 0 = JPEG)"]
    K --> L["cover into mms → ICON0 shown"]
    H --> M["text info displayed"]
```

All slow work (DNS, TLS, HTTP) happens on the background thread `cdinfo-mb`;
the recv hook only does memcpy-level replacement and always passes original
data through on timeout or failure.

### AMG binary protocol (RE notes)

**Transport**: `POST http://dmr.allmusic.com/sdkrequest HTTP/1.0` (dev: dmrdev),
multipart field `data`, body starts with `BIN `; auth user `AMG Test User`;
server chosen by `/setting/music/cddaServer`; plain HTTP 1.0, no UA/TLS.

**Container encoding** (parser sub_95CC): `byte[0]` = entry count N, then N+1
big-endian u32 offsets; entry i spans `base+off[i]`..`off[i+1]`. Whole payload
big-endian (sub_8D08 does bswap16/32).

**Album record, 30 slots (parser sub_2D0C, output struct)**:

| Slot | Type / parser | Struct offset | Inferred meaning |
|------|--------------|---------------|------------------|
| 0,1 | string | +0, +4 | album name / artist |
| 2,3,4,5 | string | +8,+16,+20,+24 | other name-like |
| 6,7 | 2 bytes | +32,+34 | values |
| 8,9 | string | +36,+40 | |
| **10** | **container→{u32,u32}×1** | +44 | **image ref #1** |
| 11 | 2 bytes | +48 | disc number |
| 12 | string | +52 | |
| 13 | container→16B×n (sub_28C0: int×4) | +56/60 | sub-record array |
| 14 | container→24B×n (sub_9FC4: int×6) | +64/68 | sub-record array |
| 15 | container→nested(72B×n sub_5FC4) | +72/76 | performers / track group |
| **16** | **container→{u32,u32}×n** | +80/84 | **image ref #2** |
| **17** | **container→{u32,u32}×n** | +88/92 | **image ref #3** |
| 18 | container→44B×n (sub_25D0: 9int+3×u16) | +96/100 | **track record** |
| 19,20 | string | +104,+108 | |
| **21** | **container→string array** | +112/116 | label list |
| 22 | string | +120 | release date |
| 23 | 2 bytes | +128 | total length |
| **24** | **container→{u32,u32}×n** | +132/136 | **image ref #4** |
| **25** | container→nested(sub_2C20, 72B block) | +140 | nested sub-record |
| 26,27 | string | +12,+28 | |
| 28,29 | 2 bytes | +126,+124 | |

**Cover conclusion**: slots 10/16/17/24 share the 8-byte parser sub_A184;
each item = **two big-endian u32 {A, B}** — an AMG image asset reference
(A = asset/image ID, B = type or size code). XMB issues a second request with
the reference; strings `ICON0.PNG`, `ICON0_%02d.PNG`,
`Music:Common.thumbnail(+offset+size)` prove the final cover is stored as a
JPEG BLOB in the mms database, located by offset/size.

**Image response**: after the HTTP header, a sectioned list
`[1B type][4B length][data]` with types `T/A/D/G/N/P/C/O/E`; the `'A'`
(Artwork) section carries a complete 30-slot record (parser sub_40DC reused),
**slot 0 = raw JPEG**.

### Cover data source

The plugin saves the release MBID during the metadata lookup; the prefetch
worker fetches `front-250` from `coverartarchive.org` (one manual 307
redirect to archive.org, JPEG SOI verified).

### Build & install

**Build** (Docker recommended, toolchain bundled in the `ps3dev-toolchain`
image):

```sh
docker build -t ps3dev-toolchain .
docker run --rm -v "$(pwd):/build" -w /build ps3dev-toolchain make -B
# Git Bash: ./docker-build.sh
```

The image bundles ps3toolchain (PPU/SPU), PSL1GHT, trimmed PolarSSL 1.3.9 and
trimmed libnet; GNU tarballs pre-seeded in `tarballs/` (SHA256 verified).
Build flow: PPU cross-compile → link `lv2-sprx.o` → strip → `sprxlinker` →
`fself`.

**Install**:

1. Copy `ps3_cd_info_plugin.sprx` to `/dev_hdd0/plugins/`;
2. Add the path to `/dev_hdd0/boot_plugins.txt`;
3. Ensure Cobra/Mamba/PS3HEN with PS3MAPI is enabled, reboot, insert a CD.

Do not load on OFW or without PS3MAPI protected-memory write support.

**Host-side validation**:

```sh
gcc -std=c99 -Wall -Wextra -I./include -o test_amg_slots \
    tests/test_amg_slots.c src/amg_response.c
gcc -std=c99 -Wall -Wextra -I./include -o test_amg_cover \
    tests/test_amg_cover.c src/amg_response.c
./test_amg_slots && ./test_amg_cover
```

### Troubleshooting

Logs: `/dev_hdd0/tmp/cd_plugin.log`, `cd_plugin_debug.log`. Cover pipeline:
check `DNS redirect target resolved` → `Cover fetched` → `AMG BIN request` in
order.

| Symptom | Meaning / fix |
| --- | --- |
| no log file | plugin not loaded; check `boot_plugins.txt` |
| `Failed to install network hook` | PS3MAPI unavailable / VSH pages unwritable |
| `DNS hook failed, cover disabled` | DNS hook failed; text info unaffected |
| `Prefetch not ready (state=0)` | raise `PREFETCH_MAX_WAIT_MS` (default 12 s) |
| `Cover not ready (state=2)` | no MBID / no CAA entry / network |
| TLS failure (-0x....) | enable `ssl_set_dbg` in `mb_http_get` |
| some discs missing | no matching TOC on MusicBrainz (404 negative-cached) |
| boot trouble | safe mode, remove the plugin entry |
| cover trouble | set `coverRefId = 0` in `cdinfo_to_amg_album` (`src/musicbrainz.c`) to fall back |

### Modules

| Module | Role |
| --- | --- |
| `src/main.c` | PRX entry |
| `src/toc_reader.c` | LV2 storage syscall + ATAPI `READ TOC (0x43)`, MSF parsing, FreeDB discid |
| `src/hook_net.c` | send/recv/netGetHostByName hooks, prefetch worker, AMG phase state machine, streamed replay |
| `src/musicbrainz.c` | TLS client, fuzzy TOC lookup, hand-written JSON parsing, LRU/negative caches, rate limit, cover download |
| `src/amg_response.c` | AMG album/image response builders (pure byte ops, host-testable) |
| `src/formatter.c` | CDDB text fallback, HTTP wrapping |
| `src/debug.c` | logging and VSH notify |
| `tests/` | host-side byte-level tests |

### Credits

- [simple-cd-info](https://codeberg.org/mohasi/ps3-dev) by mohasi — AMG format
  and slot-display experiments this plugin is built on
- [bucanero/ps3libraries](https://github.com/bucanero/ps3libraries) — polarssl/
  curl portlibs build scripts
- [RPCS3](https://github.com/RPCS3/rpcs3) — public key_vault (4.x SELF keys)
  and PS3 structure reference
- [MusicBrainz](https://musicbrainz.org/) /
  [Cover Art Archive](https://coverartarchive.org/) — open metadata and covers
