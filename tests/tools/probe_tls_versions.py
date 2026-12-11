"""对 musicbrainz.org:443 逐档试握手，看服务器接受哪些 TLS 版本/套件。
判据是服务器的回应：协商成功 -> 报 version/cipher；被拒 -> 报 alert 原文。
注意：客户端侧（OpenSSL 安全级别）也可能拒绝老协议，脚本会把这两种情况分开报。
"""
import socket
import ssl
import sys

HOST = "musicbrainz.org"
PORT = 443

def probe(label, min_v, max_v, ciphers=None, sni=True, timeout=15):
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_NONE
    try:
        ctx.minimum_version = min_v
        ctx.maximum_version = max_v
    except Exception as e:
        return f"{label:34s} 客户端不支持该版本设置: {e}"

    if ciphers:
        try:
            ctx.set_ciphers(ciphers)
        except Exception as e:
            return f"{label:34s} 客户端无法设置套件({ciphers}): {e}"

    try:
        raw = socket.create_connection((HOST, PORT), timeout=timeout)
    except Exception as e:
        return f"{label:34s} TCP 连接失败: {e}"

    try:
        # server_hostname=None 即不发 SNI
        with ctx.wrap_socket(raw, server_hostname=(HOST if sni else None)) as s:
            return f"{label:34s} 成功: {s.version()} / {s.cipher()[0]}"
    except ssl.SSLError as e:
        return f"{label:34s} 失败(SSL): {e.reason or e}"
    except Exception as e:
        return f"{label:34s} 失败: {type(e).__name__}: {e}"
    finally:
        try:
            raw.close()
        except Exception:
            pass

TLS = ssl.TLSVersion
print(f"OpenSSL: {ssl.OPENSSL_VERSION}")
print(f"目标: {HOST}:{PORT}\n")

rows = [
    ("TLS1.3 默认套件",                TLS.TLSv1_3, TLS.TLSv1_3, None, True),
    ("TLS1.2 默认套件",                TLS.TLSv1_2, TLS.TLSv1_2, None, True),
    ("TLS1.2 本项目 3 条白名单套件",     TLS.TLSv1_2, TLS.TLSv1_2,
     "ECDHE-RSA-AES128-GCM-SHA256:ECDHE-RSA-AES256-GCM-SHA384:ECDHE-RSA-AES128-SHA256", True),
    ("TLS1.2 无 SNI",                  TLS.TLSv1_2, TLS.TLSv1_2, None, False),
    ("TLS1.2 仅 RSA 密钥交换（静态）",   TLS.TLSv1_2, TLS.TLSv1_2, "AES128-GCM-SHA256:AES256-GCM-SHA384", True),
    ("TLS1.1 上限（SECLEVEL=0）",       TLS.TLSv1,   TLS.TLSv1_1, "ALL:@SECLEVEL=0", True),
    ("TLS1.0 上限（默认安全级）",        TLS.TLSv1,   TLS.TLSv1,   None, True),
    ("TLS1.0 上限（SECLEVEL=0 全算法）", TLS.TLSv1,   TLS.TLSv1,   "ALL:@SECLEVEL=0", True),
]

for label, mn, mx, cip, sni in rows:
    print(probe(label, mn, mx, cip, sni))
