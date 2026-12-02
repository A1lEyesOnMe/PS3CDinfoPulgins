# PS3 CD Info Plugin

一个 PS3 SPRX 插件，让 XMB 显示**音频 CD 的完整信息**——艺术家、专辑名、流派、发行日期、每轨时长，以及**专辑封面**。

XMB 本身有一套在线 CD 信息协议，但其服务器（`dmr.allmusic.com` 的 AMG 服务）早已停运，今天真机插 CD 只能看到 "Track 1"、"Track 2"。本插件 hook XMB 的网络层，用 MusicBrainz 的开放数据**重建**这套协议的响应。

> **当前状态（先读这一段）**
>
> 构建链、PRX 格式、SELF 容器都已打通并本地验证；插件能**被 Cobra 加载、在 VSH 里常驻、XMB 不崩**。
> 写内存的死结有了新突破口：**默认改为 OPD 劫持**——只改函数描述符的第 0 个字（vsh 的 RW 数据段），
> 一个字节都不碰只读 `.text`；OPD 写不进去、且入口序言逐字匹配时才回退旧的序言补丁。
> 但这一版**仍未上机**：CD 信息与封面一次都没有真正显示过。
> 固件侧的逆向结论（通知链路、数据层、封面约束）见 [`docs/FIRMWARE_4.91_CDINFO_RE.md`](docs/FIRMWARE_4.91_CDINFO_RE.md)。

| 项 | 状态 |
| --- | --- |
| 产物 | `ps3_cd_info_plugin.sprx`（约 761KB） |
| 模块名 / 版本 | `ps3_cd_info` / 0.13（SELF attr `0x8000`） |
| 目标固件 | **4.91 系（含 4.92 / 4.93 同版 vsh）**；其它固件会被自检拒装 |
| 运行环境 | Cobra 系 CFW（Evilnat 等）；PS3HEN 未验证 |
| 构建链 | PS3DK v0.31.0（gcc16 + `prx-gen` + `fSELF`） |
| 数据源 | musicbrainz.org（元数据）、coverartarchive.org（封面） |
| 传输 | HTTPS / TLS 1.2，静态链接裁剪版 PolarSSL 1.3.9 |

---

## 现在能做什么、不能做什么

**已经具备（编译层已验证）**

- 生成官方格式 PRX（`e_type=0xffa4`）、合法 SELF 容器，`prx-gen check` 通过，编译 0 warning；
- 以 VSH 插件方式被 Cobra 加载、`module_start` 起独立 worker 线程（带 TLS，不碰裸线程 4KB 栈）、`syscall 41` 退出 loader 线程、常驻；
- 只读自检：解析 `recv_stub`/`send_stub` → OPD → 真函数入口，确认函数体含 `li r11,707` / `710` + `sc`（不对就拒装），再逐字比对入口前 6 条序言（不符只禁用 `.text` 回退）；
- 写原语自检：先往插件自己 `.text` 的 canary 写两个 pattern，两档各验一次，判定并打印可用档位；
- **OPD 劫持**（默认装法）：只把描述符 entry 改指跳板，保留 toc；4 字节对齐写、无中间态、不需要 icache；
  写失败自动回退 `.text` 序言补丁（回退前要求序言逐字匹配）；
- 三档写入 + 每次读回校验；回退路径按"中间态可执行"的顺序落地，中途失败按原值回滚。

**尚未打通（仍未上机）**

- 三个 hook（`netRecv`/`netSend`/`netGetHostByName`）一次都没有在真机装过；
- 因此以下链路全部**未经真机验证**：LV2 storage/ATAPI 读 TOC、MusicBrainz TLS 查询、AMG 响应注入、DNS 重定向、封面写入 mms 并以 `ICON0.PNG` 显示。

---

## 工作原理

XMB 显示一张 CD 的原生链路（逆向自固件模块 `x3_amgsdk.sprx`，4.91 的 vsh/amgsdk 分析产物见 `ida_work/`）：

1. 插 CD 后，XMB 发 CDDB 查询拿基础信息；
2. XMB 的 AMG 客户端向 `dmr.allmusic.com/sdkrequest` 发 **BIN 二进制请求**，拿回 30 槽位的专辑记录；
3. 槽位 10/16/17/24 是**封面引用**，XMB 据此发第二次 BIN 请求取图，`'A'`（Artwork）节里槽位 0 就是 JPEG 字节；
4. 封面写入 mms 数据库，以 `ICON0.PNG` 形式显示。

插件在 VSH 进程内 hook 三个 sys_net 入口，在协议链的三个位置注入自己：

| Hook | 拦截什么 | 注入什么 |
| --- | --- | --- |
| `send` | XMB 的 CDDB 查询 / AMG BIN 请求 | 提取触发信号，起后台预取线程 |
| `recv` | 原始响应 | 替换为插件生成的 AMG 二进制（按 1:1 字节账目分片） |
| `netGetHostByName` | 对已停运 `dmr.allmusic.com` 的解析 | 重定向到一个在线 HTTP 服务器，让取图请求能建立连接 |

```mermaid
flowchart LR
    A["XMB 插入 CD<br/>发 CDDB query"] --> B["send hook<br/>起预取线程"]
    B --> C["读物理光驱 TOC (ATAPI)<br/>失败则回退解析请求里的 TOC"]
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

所有耗时操作（DNS、TLS、HTTP）都在后台线程 `cdinfo-mb` 完成；recv hook 只做 memcpy 级替换，超时或失败一律放行原始数据，不破坏 XMB 原有流程。

### AMG 协议要点

**传输**：`POST http://dmr.allmusic.com/sdkrequest HTTP/1.0`，multipart 表单，字段名 `data`，二进制体以 `BIN ` 开头；纯 HTTP 1.0，无 UA/TLS。

**容器编码**：`byte[0]` = 条目数 N，随后 N+1 个大端 u32 偏移表；条目 i 数据 = `base+off[i]`，长度 = `off[i+1]-off[i]`。整包大端。

**专辑记录 30 槽位**（关键槽位）：

| 槽位 | 类型 | 语义 |
| --- | --- | --- |
| 0, 1 | 字符串 | 专辑名 / 艺术家 |
| 10, 16, 17, 24 | 容器 → `{u32,u32}×n` | **封面图像引用** |
| 18 | 容器 → 44B×n | 轨道记录 |
| 21 | 容器 → 字符串数组 | 标签列表 |
| 22 | 字符串 | 发行日期 |

**图像响应**：HTTP 头之后是分节列表 `[1B 类型][4B 长度][数据]`；类型 `'A'`（Artwork）是一条完整 30 槽记录，**槽位 0 = JPEG 原始字节**。

更完整的逆向结论见 [`docs/FIRMWARE_4.91_CDINFO_RE.md`](docs/FIRMWARE_4.91_CDINFO_RE.md)（通知链路、promoterStatus 枚举、数据层 schema、封面约束、OPD 段权限证据）。

`ida_work/` 下的可复用材料：

- `dec/`：vsh + 相关模块的解密 ELF；`alldec/`：211 个 vsh 模块的全量解密（静态检索用）；
- `explore_notif.py`、`notify2.py`、`mdimp6_s2.py`、`mms_guard.py`、`mdimp6_cover4.py`：字符串→xref→反编译的脚本模板；
- `find_net_calls.py`（定位 `bl` 到 recv/send 的调用点并回溯 flags）、`sc8.h`（Cobra syscall8 opcode 表）。

> 加载注意：解密产物 `e_type=0xffa4`，IDA 批处理前要改成 `2`；字符串的 IDA 地址不等于文件偏移（`vsh.self` 为 `-0x10000`，`x3_mdimp6` 为 `+0xF0`），查 xref 用错会全部落空。

---

## 构建

**依赖**：PS3DK v0.31.0（Linux PPU 工具链 gcc16 + Linux host tools + Windows SDK 的 PowerPC 库/头/crt，三者都要），以及 PolarSSL 1.3.9 portlib（CI 里现建）。

```bash
export PS3DEV=/opt/ps3dk/ps3dev
export PS3DK_SDK=/opt/ps3dk/ps3-sdk-v0.31.0-windows-x86_64
export PS3DK_TOOLBIN=/opt/ps3dk/ps3-sdk-tools-v0.31.0-linux-x86_64/bin
export PS3DK=$PS3DK_SDK
export PATH=$PS3DEV/bin:$PS3DEV/ppu/bin:$PS3DK_TOOLBIN:$PATH

make -B                              # 默认：完整插件
make -B ENABLE_SAFE_MODE=1           # 安全模式：只做解析+自检，不写任何 VSH 内存
```

### 产物链（三段，各自可验）

```
src/*.c ──ppu-gcc──▶ build/*.o ──ld (-q, lv2-prx.specs)──▶ ps3_cd_info_plugin.elf   2.1MB 带调试符号
                                                              │ cp + strip --strip-debug
                                                              ▼
                                                          module.elf               686KB
                                                              │ prx-gen build --name ps3_cd_info --version 0.13
                                                              ▼
                                                          module.prx               772KB  官方格式 PRX
                                                              │ prx-gen check（自检段/模块信息/重定位/导入导出）
                                                              │ fSELF
                                                              ▼
                                                          ps3_cd_info_plugin.sprx   761KB  打进机器的是这个
```

- `.elf` / `module.elf` / `module.prx` 是过程件，不入库、不上传（`*.elf`、`*.sprx` 在 `.gitignore` 里；CI 只上传 `.sprx` 与带符号的 `.elf`）。
- `module.prx` 是唯一能用 `readelf` 静态检查的形态：`e_type=0xffa4`、`.rodata.sceModuleInfo`、2 个 PT_LOAD（RX `0x00400005` / RW `0x00600006`）、3558 条重定位、导入 `sys_net`(55) / `cellSysmodule`(8) / `sysPrxForUser`(120+1)。

### 为什么不用 PSL1GHT

PSL1GHT 链（`sprxlinker` + `fself`）产出的 ELF `e_type=0x0002`，Cobra 的 PRX 加载器直接拒；而且它**没有** `.rela.*` 重定位、没有 `.rodata.sceModuleInfo`、8 个 PT_LOAD（含空段与私有段）、`.lib.ent` 为空。只改 `e_type` 不够——要在 PSL1GHT 上补齐这些，等于把 `prx-gen` 重写一遍。两套链最后都用 `fSELF` 封装，所以差别**只在 PRX 这一层**。

---

## 安装

1. 复制 `ps3_cd_info_plugin.sprx` 到 `/dev_hdd0/plugins/`；
2. 路径加入 `/dev_hdd0/boot_plugins.txt`（绝对路径、行尾不能带 CR）；
3. **真断电重启**（`/reboot.ps3` 之类，XMB 软重载不会重新读 `boot_plugins.txt`），确认 Cobra 插件支持已启用；
4. 插入音频 CD。

VSH 插件槽名为 `ps3_cd_info`。

---

## 运行期自检与写原语（本版重点）

### 1. 目标自检（只读，先于任何写入）

4.91 的 `recv`/`send` 实体是 libnet 的两个薄包装（`0x1d674` / `0x1d77c`），体内是 `... -> li r11,707|710 -> sc`，入口前 6 条序言为：

```
stdu r1,-160(r1) / mflr r0 / std r27,120(r1) / std r28,128(r1)
/ std r29,136(r1) / std r30,144(r1)
```

插件先核对 **sc 号**（不对就拒装），再比对 **这 6 个字**——序言不符只意味着"不能回退到 `.text`"，
OPD 装法仍然可用。换固件不会"跳飞"到错误的字节上。

### 2. 写原语：三档，逐档读回

| 档 | 通道 | 条件 |
| --- | --- | --- |
| 1 | PS3MAPI `syscall8(0x7777, 0x0032)` `SET_PROC_MEM` | 需要 `core >= 0x0120`（判据同 `ps3mapi-lib` 的 `has_ps3mapi()`）；探测不到就整档跳过 |
| 2 | 原生 `syscall 201` (`sys_process_write_memory`) | 不依赖任何 payload；插件在 vsh 进程里，目标即自身，LV2 自进程放行 |
| 3 | — | 都不成功则返回失败，**调用方不得继续打补丁** |

写入后一律读回比对：**直接读优先**（目标页只禁写不禁读，读到的就是执行线程将取到的字节），两条读 syscall（`200` / GET_PROC_MEM）作补充。参数序两套不同，注意别抄错：PS3MAPI 是 `(pid, addr, buf, size)`，原生是 `(pid, addr, size, buf)`。

**顺序**：先用插件自己 `.text` 的 canary 证明原语可用（写坏只坏插件自己），再动 vsh——因为**回滚用的是同一个原语**，没证明之前打补丁等于烧掉退路。

### 3. 装法：OPD 劫持（默认）与 `.text` 回退

4.91 的 `vsh.self` 里，函数体和描述符分居两个权限段：

| 段 | 范围 | 权限 | 内容 |
| --- | --- | --- | --- |
| 0 | `0x10000`–`0x6BBEA8` | `R-X` | 函数体（`netRecv` entry `0x1D674`） |
| 1 | `0x6C0000`–`0x708108` | `RW-` | 导出 OPD 表（`netRecv` OPD `0x6E9620`、`netSend` `0x6E9628`） |

所以默认装法是**改 OPD 的第 0 个字**（entry），第 1 个字（toc）原样保留：
调用方仍按 ELFv1 的 `ld r2, 4(r11)` 拿到 vsh 的 TOC，跳板只需保住 `r2`。
这条路径不写代码页，也就没有"只读页写失败"和"半条跳转"两类问题。

- OPD 写失败（部分 payload 会保护导出表）→ 自动回退 `.text` 序言补丁；
- 回退要求入口 6 条序言逐字匹配，否则拒绝安装（宁可不装，不跳错地址）；
- 三个 hook 各自独立降级，日志里分别标注。

对照开关 `/dev_hdd0/tmp/cdinfo_hook_text_only`：存在时跳过 OPD、强制走序言补丁，
用于真机 A/B，不用重编译。

装成功时日志形如：

```
hook: recv via OPD (vsh .text untouched)
hook: send via OPD (vsh .text untouched)
hook: ghbn via OPD (vsh .text untouched)
=== status[...]: hooks recv=OK send=OK mode=opd dns=opd ... ===
```

---

## 日志与判读

| 文件 | 用途 |
| --- | --- |
| `/dev_hdd0/tmp/cd_plugin.log` | 裸 `sysLv2FsWrite` 追踪（`debug_trace`），不依赖 debug 初始化，早期阶段也能写 |
| `/dev_hdd0/tmp/cd_plugin_debug.log` | 结构化日志（`debug_log`，手写 `mini_vformat`，不碰 stdio 锁） |
| `/dev_hdd0/tmp/cd_plugin_verbose.txt` | 存在即把日志级别提到 VERBOSE |
| `/dev_hdd0/tmp/cdinfo_hook_send_only` | 存在时**只装 send hook**（recv 一侧不动），删文件恢复完整安装 |
| `/dev_hdd0/tmp/cdinfo_hook_text_only` | 存在时**跳过 OPD**，强制走 `.text` 序言补丁（A/B 用） |

正常启动顺序（探针版）：

```
PS3 CD Info Plugin starting...
debug_init: enter / verbose check done / before env header
env: enter / env: done
worker: before mb_cache_init
net: VSH mode, skip sysmodule/netInitialize
Cache initialized
hook: enter
resolve: entry=0x0001d674 toc=0x00705648 insn=f821ff61 7c0802a6
hook: target recv sc=0x2c3 / target send sc=0x2c6
hook: target self-check OK
probe: ps3mapi core=0x…
probe A ps3mapi  rc=0x…  readback=OK|MISMATCH
probe B native201 rc=0x… readback=OK|MISMATCH
probe: write tier=1|2 (ps3mapi|native201)   ← 或 NO working write primitive
hook: OPD preferred
hook: recv via OPD (vsh .text untouched)
hook: send via OPD (vsh .text untouched)
hook: ghbn via OPD (vsh .text untouched)
```

| 现象 | 含义 / 处置 |
| --- | --- |
| `hook: recv/send/ghbn via OPD` | **期望形态**：只写了 RW 数据段，代码页未动 |
| `hook: OPD write failed, fallback to .text` | 该符号的 OPD 也被保护了，走了旧路径；行为不变 |
| `hook: prologue MISMATCH (text fallback disabled)` | 序言不符，只能靠 OPD；若同时 OPD 也失败则该 hook 不装 |
| `mode=opd` / `mode=text` / `dns=opd` | 状态行里的装法自述，和上面的日志必须一致 |
| 没有日志 | 插件没被加载：检查 `boot_plugins.txt`、是否真重启、Cobra 插件支持 |
| `hook: target self-check FAILED` | 不是 4.9x 这份 vsh（或 sys_net 导出被别的 payload 换过）→ 不装，正常 |
| `probe: NO working write primitive` | 两条写通道都不可用：换带 PS3MAPI 的环境（webMAN MOD / Mamba）或检查 CFW |
| `probe B … OK` | **原生 201 可用**，从此不需要 PS3MAPI |
| `probe A … OK` | PS3MAPI 可用；若之前 MISMATCH，说明瓶颈在目标页而非 API |
| `wpm: readback MISMATCH nonzero=… match=…/…` | 写没生效或写歪了：`nonzero=0` 偏"被拦"，部分 `match` 偏"地址/参数错" |
| XMB 卡顿约 12 秒 | 命中 CDDB 路径后在 `prefetch_wait` 有界等待（`PREFETCH_MAX_WAIT_MS`），超时放行原响应 |
| 启动异常 | 用安全模式启动后移除插件条目；或改用 `ENABLE_SAFE_MODE=1` 构建 |

---

## 原生链路验收与前置门（逆向结论）

> 依据：[`docs/FIRMWARE_4.91_CDINFO_RE.md`](docs/FIRMWARE_4.91_CDINFO_RE.md)。这些是固件行为，不是本插件的开关。

### 验收只看一个字段：`StorageMedia:Common.stat.promoterStatus`

| 值 | 原生判定 | 对应故障 |
| --- | --- | --- |
| `1` | ONE_DATASET，写库成功 | **注入正确** |
| `3` | 多条候选但自动挑一条 | 应答里塞了多份 dataset |
| `2` | 多条候选（弹选择） | 同上 |
| `4` | 判为无数据集 | 槽位/首末轨/长度不对 |
| `11` | 服务器错误 / 不可解析 | HTTP 封装或头部不对 |
| `9` / `10` | 网络错误 / 接口 down | 传输层没成，压根没进解析 |
| `5` / `6` | EULA 未激活 / 拒绝 | 原生不会发请求 |

成功路径**没有任何 toast**：只有音乐列里出现专辑名、曲目与封面。不要等弹窗。

### 四个前置门（任何一个都会让链路"静默不发作"）

- `/setting/music/cddaEula`：未同意过 → 原生根本不发请求；
- `/setting/net/enable`：0 → 不走网络；
- `/setting/net/httpProxyFlag/Server/Port`：配了代理，请求目标是代理主机，**按域名匹配会全错过**（本插件已按 `/sdkrequest` 路径匹配）；
- `/setting/music/cddaServer`：非 0 → 请求打到 `dmrdev.allmusic.com`。

### 测试卫生

原生对 `promoterStatus ∈ {1, 2, 13}` 的媒体条目**直接跳过、不再发请求**。
成功过一次的碟，重插不会有任何动静——第一判据是"日志里有没有抓到 `/sdkrequest`"，
抓不到先查 EULA / 代理 / 旧记录，再怀疑钩子。每轮测试换碟，或先清掉该 CDDA 记录。

---

## 测试

| 测试 | 内容 |
| --- | --- |
| `tests/sim_hook/run.sh` | qemu-ppc64 用户态仿真「覆盖入口 24 字节 → hooked → 经描述符调 resume → 回 entry+24」全链路，校验 r2 与栈平衡；带两组负向对照（`NEG_TOC` 不装回 TOC、`NEG_SP` 少弹 16 字节栈帧），证明判据真的会失败 |
| `tests/ghbn_prologue_test.c` | `ghbn_prologue_replayable()` 的宿主机单测（分支/blr/填充/序言特征） |
| `tests/test_*.c` | AMG 槽位、99 轨 TOC、封面分节、CDDB 文本等纯逻辑宿主机测试 |

CI（`.github/workflows/build.yml`）跑构建 + `prx-gen check` + 产物格式校验，并把 `.sprx` 推到 `ci-build` 分支方便取回。

---

## 模块

| 模块 | 职责 |
| --- | --- |
| `src/main.c` | VSH 入口：起 worker 线程 + `syscall 41` 退出 loader 线程 |
| `src/hook_net.c` | 三重 hook、自检、三档写原语、预取 worker、AMG phase 状态机、流式回放 |
| `src/toc_reader.c` | LV2 storage syscall + ATAPI `READ TOC (0x43)`、MSF 解析、FreeDB discid |
| `src/musicbrainz.c` | TLS 客户端、fuzzy TOC 查询、手写 JSON 解析、LRU/负缓存、限流、封面下载 |
| `src/amg_response.c` | AMG 专辑/图像响应构建（纯字节操作，宿主机可测） |
| `src/formatter.c` | CDDB 文本回退、HTTP 包装 |
| `src/debug.c` | 无 stdio 的日志/格式化、`debug_trace` 裸追踪 |
| `include/ps3dk_compat.h` | PSL1GHT 名 → PS3DK 原生 `sysLv2Fs*` 映射 |

---

## 已知限制

- **仅 4.9x**：目标入口地址、sc 号、序言都是按 4.91 vsh 核对过的；其它固件会拒装（安全，但没功能）。
- **尚未上机**：OPD 劫持已实现并本地编译验证，但没在真机跑过；能不能装上仍取决于实测。
- **OPD 可能被保护**：部分 payload 会 protect 导出表，此时自动回退 `.text`；两条都失败则该 hook 不装。
- **直接 `bl` 调用不受 hook 影响**：影响面比改函数体小，这是刻意的。
- **PS3HEN 未验证**：HEN 的运行时补丁可能改变 hook 目标。
- 封面链路要求能连 `gnudb.gnudb.org`（作为 DNS 重定向的落地服务器）与 `coverartarchive.org`。
- MusicBrainz 无对应 TOC 的唱片会走 404 负缓存，只显示 CDDB 文本。

---

## 致谢

- [simple-cd-info](https://codeberg.org/mohasi/ps3-dev)（mohasi）— AMG 格式与槽位显示的实测成果，本项目协议工作的地基
- [bucanero/ps3libraries](https://github.com/bucanero/ps3libraries) — polarssl portlibs 构建脚本
- [bucanero/ps3mapi-lib](https://github.com/bucanero/ps3mapi-lib) — PS3MAPI 调用形状与原生 201/200 兜底路径的依据
- [PS3DK](https://github.com/FirebirdTA01/PS3DK) — 官方格式 PRX 构建链（`prx-gen` / `fSELF`）
- [RPCS3](https://github.com/RPCS3/rpcs3) — 公开 key_vault 与 PS3 结构参考
- [MusicBrainz](https://musicbrainz.org/) / [Cover Art Archive](https://coverartarchive.org/) — 开放元数据与封面

---

# English

A PS3 SPRX plugin that makes XMB show **full audio-CD information** — artist, album, genre, release date, per-track durations, and the **album cover**. XMB's own online CD-info service (AMG at `dmr.allmusic.com`) has been dead for years; this plugin hooks XMB's network layer and rebuilds those responses from MusicBrainz data.

> **Status.** Build chain, PRX format and SELF container are done and verified locally: the plugin loads under Cobra, stays resident in VSH, and XMB does not crash. The memory-write deadlock has a way out: the default install is now an **OPD hijack** — only descriptor word 0 (in vsh's RW data segment) is rewritten, so the read-only `.text` is never touched; the old prologue patch is used only as a fallback when the OPD write fails *and* the prologue matches verbatim. The hook still has **not** been installed on real hardware, so CD info and covers have never actually been displayed. Firmware-side findings (notification chain, data layer, cover constraints) live in [`docs/FIRMWARE_4.91_CDINFO_RE.md`](docs/FIRMWARE_4.91_CDINFO_RE.md).

| Item | Value |
| --- | --- |
| Artifact | `ps3_cd_info_plugin.sprx` (~761 KB) |
| Module / version | `ps3_cd_info` / 0.13 (SELF attr `0x8000`) |
| Target firmware | 4.91 family (4.92 / 4.93 share the same vsh); other firmware is refused by the self-check |
| Runtime | Cobra-based CFW (Evilnat etc.); PS3HEN unverified |
| Toolchain | PS3DK v0.31.0 (gcc16 + `prx-gen` + `fSELF`) |
| Data | musicbrainz.org, coverartarchive.org |
| Transport | HTTPS / TLS 1.2, trimmed statically linked PolarSSL 1.3.9 |

**How it works.** On disc insertion XMB sends a CDDB query, then a binary BIN request to `dmr.allmusic.com/sdkrequest` and parses a 30-slot album record; slots 10/16/17/24 are cover references, and the follow-up BIN request returns an `'A'` section whose slot 0 is the JPEG. The plugin hooks `send` (detect request, spawn prefetch), `recv` (replace the response, 1:1 byte accounting) and `netGetHostByName` (redirect the dead host to a live HTTP server). All slow work happens on a background thread; on timeout or failure the original data always passes through.

**Build.** Requires PS3DK v0.31.0 (Linux PPU toolchain, Linux host tools, Windows SDK for the platform-independent PowerPC libs) plus the PolarSSL 1.3.9 portlib. Set `PS3DEV`, `PS3DK_SDK`, `PS3DK_TOOLBIN`, `PS3DK` and run `make -B`; `make -B ENABLE_SAFE_MODE=1` builds a read-only variant that never writes VSH memory. The chain is `.elf -> module.elf -> module.prx (prx-gen, e_type=0xffa4, module info, relocations) -> .sprx (fSELF)`. PSL1GHT cannot be used for this: its output keeps `e_type=0x0002`, has no `.rela.*` and no `.rodata.sceModuleInfo`, so Cobra rejects it.

**Install.** Copy the `.sprx` to `/dev_hdd0/plugins/`, add the path to `/dev_hdd0/boot_plugins.txt` (absolute path, no CR), then do a real power cycle — a soft XMB reload does not re-read the list.

**Self-checks and the write primitive.** Before touching anything, the plugin resolves `recv_stub`/`send_stub` to their OPD and real entry, verifies the body contains `li r11,707|710` + `sc`, and cross-checks the descriptor, then proves a write primitive on a canary inside its own `.text` (two tiers: PS3MAPI `SET_PROC_MEM` when `core >= 0x0120`, then native `syscall 201`, every write verified by direct read-back).

Installation then prefers the **OPD hijack**: only descriptor word 0 is pointed at the jump stub while word 1 (the TOC) is preserved, so callers still load the vsh TOC per ELFv1 and no code page is written. If that write fails, the plugin falls back to patching the entry prologue — only when the first six words match the known 4.91 sequence — writing `[1..5]` first and `[0]` last so the intermediate state stays executable. Each of the three hooks degrades independently. `/dev_hdd0/tmp/cdinfo_hook_text_only` forces the `.text` path for on-device A/B testing.

**Logs.** `/dev_hdd0/tmp/cd_plugin.log` (raw trace), `cd_plugin_debug.log` (structured), `cd_plugin_verbose.txt` (force VERBOSE), `cdinfo_hook_send_only` (install the send hook only), `cdinfo_hook_text_only` (skip OPD, force prologue patching). The status line reports `mode=opd|text` and `dns=opd|text|FAIL`.

**Native acceptance.** The firmware field `StorageMedia:Common.stat.promoterStatus` is the only real verdict: `1` = accepted, `3`/`2` = multiple datasets, `4` = no dataset, `11` = server/parse error, `9`/`10` = transport failure. A successful promotion shows **no toast** — only the album/track list and cover appear. Four settings gate the whole path (`/setting/music/cddaEula`, `/setting/net/enable`, the HTTP proxy pair, `/setting/music/cddaServer`), and the native promoter skips any disc already at status `1`, `2` or `13`, so re-inserting the same disc issues no request at all.

**Tests.** `tests/sim_hook/run.sh` runs the full patch -> hooked -> resume chain under qemu-ppc64 with two negative controls; host tests cover the ghbn prologue heuristic, AMG slots, 99-track TOCs and the CDDB text path. CI builds, runs `prx-gen check` and publishes the `.sprx` to the `ci-build` branch.

**Known limits.** 4.91-only by design; the hook is not installed yet; the OPD table may be protected by some payloads (auto-fallback to `.text`, and if both fail the hook is skipped); direct `bl` callers bypass the hook by design; PS3HEN unverified; the cover path needs `gnudb.gnudb.org` and `coverartarchive.org` reachable.

**Credits.** [simple-cd-info](https://codeberg.org/mohasi/ps3-dev) (AMG format), [bucanero/ps3libraries](https://github.com/bucanero/ps3libraries) (polarssl portlib), [bucanero/ps3mapi-lib](https://github.com/bucanero/ps3mapi-lib) (PS3MAPI call shapes and the native 201/200 fallback), [PS3DK](https://github.com/FirebirdTA01/PS3DK), [RPCS3](https://github.com/RPCS3/rpcs3) (key vault and structure reference), [MusicBrainz](https://musicbrainz.org/) / [Cover Art Archive](https://coverartarchive.org/).
