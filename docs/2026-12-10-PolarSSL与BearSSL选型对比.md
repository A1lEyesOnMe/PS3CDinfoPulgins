# PolarSSL vs BearSSL 选型对比（VSH 插件场景）

- 日期：2026-12-10
- 依据：两边源码实测统计 + 本项目 r21–r26 真机记录 + 上游 `simple-lib-https` 文档
- 前提：仍是 **VSH 插件**（不是独立 homebrew），跑在无 TLS 的裸线程里

---

## 0. 一句话结论

**继续用 PolarSSL，不要换 BearSSL。** 不是因为它更好，而是因为**换库解决不了当前真正的阻塞点**，而且会把已经掌握的那点真机知识清零重来。

但要说清 BearSSL 在技术上确实更干净——它的优势是真实的，只是用在本项目当前的处境上不划算。

---

## 1. 源码实测对比

我按符号实际调用点统计，不是看文档。

### 依赖面

| libc 符号 | PolarSSL 1.3.9 | BearSSL |
|---|---|---|
| `snprintf` | **264** | 0 |
| `memcpy` | 241 | 338 |
| `memset` | 184 | 138 |
| `memcmp` | 84 | 19 |
| `strlen` | 44 | 9 |
| `strcasecmp` | 14 | 0 |
| `time` | 11 | 1 |
| `malloc` / `free` | **5 / 3** | **0 / 0** |
| `sscanf` | **3** | 0（TLS 路径） |
| `memmove` | 2 | 23 |
| `strncasecmp` | 1 | 0 |
| `rand` / `gmtime_r` | 各 1 | 0 |

**这是最能说明问题的表。** PolarSSL 需要 264 处 `snprintf`、3 处 `sscanf`、5 处 `malloc`、14 处 `strcasecmp`——每一个都必须在零 libc 环境里手写实现。

我们为此写了一个 [compat_impl.c](<D:/PS3CDinfoPulgins/src/compat_impl.c>)（约 560 行），里面有：

- 一个 64 KB 静态 arena 分配器（含块头对齐、溢出检查、野指针防护）
- 手写 `sscanf`（支持 `%2d` 宽度——r24 就是栽在这个宽度上）
- 手写 `snprintf`、`strcasecmp`/`strncasecmp`、`strtol`/`strtoul`、ctype 表、`rand`
- 手写 `gmtime_r`

**BearSSL 只要 6 个符号：`memcpy`、`memset`、`memmove`、`memcmp`、`strlen`、`time`。** 这 6 个都是 trivial 的循环，不需要分配器，不需要格式化引擎。

### 关于那 18 处 printf

BearSSL 里搜到的 18 处 `printf`/`sscanf` **全部在 `ec_c25519_*` 的自检代码里**，用于曲线自检的输出。Curve25519 是密钥交换选项，不是 TLS 1.2 客户端的必需路径（我们用 P-256/P-384）。链接器按需拉取对象文件，这部分根本不会进入产物。

PolarSSL 的 3 处 `sscanf` 则**在 x509 证书日期解析的关键路径上**（`x509.c:486,510`），正是 r24 报 `-0x2400 (X509_INVALID_DATE)` 的地方。

### 内存模型

| | PolarSSL | BearSSL |
|---|---|---|
| 动态分配 | 有（arena，我们给了 64 KB） | **零分配** |
| 工作缓冲 | 内部 `malloc` | 调用方提供，`BR_SSL_BUFSIZE_BIDI` ≈ 32.9 KB |
| 证书校验 | 内置，需 `time()` | 可换 vtable（`br_x509_class`），能完全跳过时间校验 |

BearSSL 的 `ioBuffer` 是 `BR_SSL_BUFSIZE_INPUT (16384+325)` + `OUTPUT (16384+85)` ≈ 32.9 KB，由调用方静态提供。这意味着内存是**可预算的固定值**，不是"跑起来才知道峰值"。

我们实测过 PolarSSL 的握手峰值：单级证书 44,976 B，2 级链 49,224 B，超出原定 48 KB 池 72 字节——所以才把 `NP_HEAP_SIZE` 从 48 KB 改到 64 KB。这种"峰值靠实测倒推"的体验，BearSSL 不会有。

### 体积

| | 体积 |
|---|---|
| PolarSSL 官方构建 `libpolarssl_official.a` | 563,592 B（66 个 .o，合计 542,464 B） |
| PolarSSL 实际进 SPRX 的 RX 段 | 约 254 KB（含全部业务代码） |
| BearSSL 上游文档口径 | "约 +80 KB"（相对 cellHttp 基线） |

注意 563 KB 是**静态库总量**，链接器按需拉取。两个数字不能直接比。

---

## 2. 为什么"技术上更好"不等于"现在该换"

### 2.1 当前真正的阻塞点不是 TLS 库

回看 r21–r26 的真实失败点：

| 轮次 | 失败点 | 换 BearSSL 能解决吗 |
|---|---|---|
| r21 | cellHttp `0x80710A06` | 是（但这是固件栈问题，与 PolarSSL 无关） |
| r22 | `connect` EAGAIN 被当成错误 | **否**（业务代码逻辑） |
| r23 | `select` 超时不可写 | **否**（VSH 网络栈行为） |
| r24 | `inet_addr` 给坏地址 | **否**（`official_compat.h` 的解析） |
| r25 | 修复版兼容层首跑，整机挂 | **否**（FS/TOC 时序，TLS 未执行） |
| r26 | 待测（模式 2 隔离） | **否**（已剔除 TLS） |

**六轮里没有一轮的根因是"PolarSSL 这个库不行"。** r22 是业务判断，r23 是网络栈特性，r24 是地址解析，r25 是存储锁时序。换成 BearSSL，这些坑一个都不少，还要重新踩 BearSSL 自己的坑。

### 2.2 上游明确反对在插件里用 BearSSL

`simple-lib-https/README.md:58-60` 原文：

> It adds roughly 80 KB, so it is opt-in and **apps-only** — a plugin that wants http keeps the free cellHttp backend and never links this.

这是上游作者基于他自己的真机经验给的定位。我们这个项目是 VSH 插件，正落在"never links this"的范围里。

### 2.3 换库等于把已掌握的真机知识清零

我们目前手上有的、用真机换来的东西：

- PolarSSL 完整握手的**实际分配峰值**（96 块 / 44,976 B，2 级链 49,224 B）
- 证书日期解析的具体失败形式（`%2d` 宽度）与修复
- 哪些 libc 函数被调用、各自多少处
- `POLARSSL_*` 裁剪配置（52 项宏注释、曲线只留 SECP256R1、3 个源码补丁）

换成 BearSSL 后，这些全部作废，要从"这个调用在这个环境挂不挂"重新开始。而 r1–r26 的教训正是：**在这台机器上，每一个未验证原语都可能挂整机**。

### 2.4 BearSSL 也有它自己的未知

- `BR_USE_UNIX_TIME` 同样要 `time()`（虽然可以关掉，用自定义 vtable）
- `br_ssl_client_init_full` 需要 trust anchors 数组，要准备证书根
- T0 编译器生成的代码（`.t0` 文件）在旧 GCC 下是否能正常编译，未验证
- 它在**独立 app** 里工作正常，不代表在 VSH 裸线程里正常

最后这条是关键。上游所有 BearSSL 成功案例都是 `apps/`（独立进程，有完整 libc 和 TLS），没有一个是在 VSH 插件里跑的。

---

## 3. 我的建议

### 短期（r26–r28）：不动库

1. r26 用模式 2 + 安全模式隔离，确认基础链路
2. r27 开模式 1（加 TOC）
3. r28 再回到模式 0，验证 PolarSSL 握手能否走完
4. **只有在 r28 确认"PolarSSL 本身在 VSH 里就是握不上手"时，才考虑换库**

### 什么时候该换

给出明确的换库触发条件，避免凭感觉决策：

| 条件 | 说明 |
|---|---|
| PolarSSL 握手在真机稳定返回某个**不可修复的**错误 | 且该错误归因于库本身（如密码套件根本协商不上） |
| 我们需要的曲线/套件 PolarSSL 1.3.9 不支持 | 且补丁成本高于换库 |
| 自定义运行时的缺陷反复出现且无法收敛 | 例如分配器问题持续消耗轮次 |

**如果走到这一步，首选不是 BearSSL，而是"插件退化为纯本地应答器"**——即路线 A（宿主侧预取），让 TLS 彻底离开 VSH 进程。这是风险最低的方案。

### 如果真要换，优先级

1. **插件退化为本地应答 + PC 侧取图** —— 零 TLS，最稳
2. **保留 PolarSSL** —— 已有真机知识资产
3. **换 BearSSL** —— 技术上更干净，但等于重开一局

---

## 4. 一张表总结

| 维度 | PolarSSL 1.3.9 | BearSSL | 谁赢 |
|---|---|---|---|
| 零 libc 依赖面 | 264 snprintf / 3 sscanf / 5 malloc | 6 个 trivial 符号 | **BearSSL 大胜** |
| 内存可预测性 | 峰值靠实测 | 固定 32.9 KB 缓冲 | **BearSSL** |
| 证书时间校验 | 内置，需正确 sscanf | 可换 vtable 跳过 | **BearSSL** |
| 本项目真机知识 | 已积累 r22–r25 | 零 | **PolarSSL** |
| 上游背书（插件场景） | 无（自制 libc 无背书） | **明确反对** | 都不好 |
| 换库成本 | 0（在用） | 重开一局 | **PolarSSL** |
| 解决当前阻塞点 | 不适用 | **不能** | 平 |

**结论：现在不换。** 技术上 BearSSL 确实更干净——如果这个项目从零开始，我会选 BearSSL。但我们已经在一半的路上，而挡路的东西跟库的选择无关。

---

## 5. 证据等级

| 结论 | 证据 |
|---|---|
| PolarSSL 264 处 snprintf、3 处 sscanf、5 处 malloc | **源码统计**（`portlibs/scripts/polarssl-1.3.9/library/*.c`） |
| BearSSL 零 malloc、TLS 路径零 sscanf | **源码统计**（`simple-lib-https/bearssl/src/**/*.c`） |
| BearSSL printf 18 处全在 curve25519 自检 | **源码定位**（逐文件行号确认） |
| PolarSSL sscanf 在 x509 日期路径 | **源码定位**（`x509.c:486,510`） |
| 握手峰值 44,976 / 49,224 B | **本项目实测**（`build\_tmp/tls_alloc_probe`） |
| r21–r26 失败点归属 | **真机记录**（`docs/2026-12-10-实机测试两天总结.md`） |
| BearSSL apps-only | **上游文档**（`simple-lib-https/README.md:58-60`） |
| BearSSL 在 VSH 插件中未经验证 | **推断**（上游无此案例，我们也未测） |
