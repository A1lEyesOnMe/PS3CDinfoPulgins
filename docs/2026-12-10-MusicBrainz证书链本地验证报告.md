# MusicBrainz 证书链本地验证报告

- 日期：2026-12-10
- 范围：仅本地桌面验证，**未操作 PS3，未改动插件代码，未生成上机包**
- 目标：确认 `musicbrainz.org:443` 实际下发的证书类型，判断 cellHttp / PolarSSL 两条路线的可行性
- 环境：Python 3.10 + OpenSSL 1.1.1l + cryptography；网络可直连目标

---

## 1. 为什么要做这次验证

上游 `simple-lib-https/README.md` 第 13–18 行称：PS3 固件的 `cellHttp`/`cellSsl`（OpenSSL 0.9.8 时代）只支持 **RSA** 密码套件，遇到 **ECDSA** 证书会在密码协商阶段失败，报 `0x80710A06`，连证书都看不到；并据此建议插件一律用 cellHttp、不要 link BearSSL。

我们 r21 实机恰好报了 `0x80710A06`。为判断这是不是"ECDSA 导致"，需要对目标站点的真实证书链做本地验证。

同时验证插件硬编码的 `MB_HOST_IP 142.132.241.153` 是否仍然有效。

---

## 2. 测试方法

三个脚本，均在 `tests/local/` 下：

| 脚本 | 场景 |
|---|---|
| `inspect_mb_cert.py` | A) 现代客户端；B) 模拟 PS3：TLS1.2 + RSA-only(ECDHE-RSA 系)；并解析链上每张证书的公钥/签名算法/SAN/有效期 |
| `inspect_mb_cert_legacy.py` | C) 老式纯 RSA 套件(AES128-SHA/AES256-SHA/3DES/RC4，**无 ECDHE**)；D) 默认套件但**不发 SNI** |
| `verify_hardcoded_ip.py` | E) 当前 DNS 解析；F) 完全复刻插件路径：连硬编码 IP + SNI=`musicbrainz.org` |

---

## 3. 实测结果

### 3.1 证书本身

| 字段 | 值 |
|---|---|
| 叶子证书 subject | `*.musicbrainz.org` |
| 叶子公钥 | **RSA 2048-bit** |
| 签名算法 | `sha256WithRSAEncryption` |
| SAN | `*.musicbrainz.org`, `musicbrainz.org` |
| 有效期 | 2026-09-21 → 2027-04-07（当前 2026-12-10，在有效期内） |

**结论：MusicBrainz 下发的是 RSA 证书，不是 ECDSA。** README 描述的 ECDSA-only 场景在本目标上不成立。

### 3.2 六种握手场景

| 场景 | TLS 版本/套件 | 结果 |
|---|---|---|
| A 现代客户端 | TLS1.3 / TLS_AES_256_GCM_SHA384 | 成功，RSA 叶子 |
| B 模拟 PS3 | TLS1.2 / ECDHE-RSA-AES128-GCM-SHA256 | **成功**，RSA 叶子 |
| C 老式纯 RSA（无 ECDHE） | TLS1.2 / AES128-SHA 等 | **失败**：`SSLV3_ALERT_HANDSHAKE_FAILURE` |
| D 无 SNI | TLS1.2 / ECDHE-RSA-AES256-GCM-SHA384 | 成功，RSA 叶子 |
| E DNS | `musicbrainz.org → 142.132.241.153` | 硬编码 IP **与当前 DNS 一致** |
| F 插件真实路径 | 连 IP + SNI，TLS1.3 | 成功，RSA 叶子，SAN 覆盖主机名 |

---

## 4. 分析

### 4.1 README 的 ECDSA 说法对本目标不适用

实测叶子证书是 RSA 2048，连不发 SNI（D）都返回 RSA。因此"Cloudflare 默认 ECDSA 导致 cellHttp 握不上"这个解释，用在 MusicBrainz 上是错的。

### 4.2 真正的门槛是前向保密（ECDHE）

场景 C 显示：**静态 RSA 密钥交换的老套件一律被拒**，服务器直接回 `handshake_failure`；而带 ECDHE 的套件（B/D/F）全部成功。这说明 Cloudflare 侧要求前向保密。

由此对 r21 的 `0x80710A06` 提出一个**新解释**：可能不是 ECDSA，而是 cellHttp 只发老式 RSA 套件、Cloudflare 不收。

> **推断，非实测**：PS3 固件 cellHttp 到底支持哪些套件，本地无法验证。要坐实需查固件或从实机日志反推。标为待查，不作为结论。

### 4.3 硬编码 IP 有效

`142.132.241.153` 与当前 DNS 结果一致，且接受 SNI=`musicbrainz.org`、返回覆盖该主机名的证书。r24 日志里的 `0x8e84f199` 正是这个地址的大端表示，地址和连接本身没问题。

### 4.4 对路线选择的影响

- 上游"插件别用 BearSSL、用 cellHttp"的建议，**对本目标可能是堵的**：如果 cellHttp 发不出 ECDHE，证书是 RSA 也没用。
- **PolarSSL 的方向是对的**：它能协商 ECDHE-RSA，正是 Cloudflare 要求的。问题不在选错库，而在自制运行时的 UB（48KB arena、malloc 重复扣块头、野指针等）。
- 因此不主张换 BearSSL，那会绕远路且违背上游建议；应继续收紧 `compat_impl` 的运行时。

---

## 5. 关键限制与未验证项

1. 所有结果来自桌面 OpenSSL 1.1.1l，**不代表 PS3 固件 cellHttp 的实际套件列表**。
2. `cellHttp` 是否支持 ECDHE-RSA 未验证，4.2 的解释是推断。
3. 证书有效期在本机时间下正常；但插件 `compat_impl` 的 `time()` 恒返回 0，且 r24 的 `-0x2400` 是 DER 日期解析错误。PolarSSL 在 `SSL_VERIFY_NONE` 下是否仍用 `time()` 做有效期比较，**待查源码确认**，本报告不下结论。
4. 本报告不涉及 r25 实机 HTTP/FTP 全挂的原因；那次故障与证书无直接关联，仍需单独定位。

---

## 6. 结论

1. **MusicBrainz 下发 RSA 2048 证书**，ECDSA 假设被否证。
2. **硬编码 IP 与 SNI 配置均正确**，不是连接层问题。
3. **Cloudflare 要求 ECDHE（前向保密）**，老式静态 RSA 套件被拒。
4. r21 `0x80710A06` 的新候选解释：cellHttp 套件过旧（**推断，待实机证实**）。
5. **继续 PolarSSL 路线**；重点修复自制 libc 运行时，而非更换 TLS 库。

---

## 附录：复现命令

```powershell
$py = 'C:\Users\Administrator\AppData\Local\Programs\Python\Python310\python.exe'
& $py tests/local/inspect_mb_cert.py
& $py tests/local/inspect_mb_cert_legacy.py
& $py tests/local/verify_hardcoded_ip.py
```
