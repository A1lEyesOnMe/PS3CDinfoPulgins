"""Check the server accepts the exact trimmed profile we measured.

Trimming BearSSL to one suite / one curve / one hash is only useful if the
target still completes a handshake under that policy. This pins:
  - TLS 1.2 only
  - ECDHE-RSA-AES128-GCM-SHA256 only
  - P-256 curve only
  - RSA certificate chain only (no ECDSA)
"""
import socket
import ssl
import sys

HOSTS = [("musicbrainz.org", 443), ("coverartarchive.org", 443)]


def try_profile(host, port, desc, ctx):
    try:
        with socket.create_connection((host, port), timeout=15) as raw:
            with ctx.wrap_socket(raw, server_hostname=host) as s:
                cert = s.getpeercert()
                ver = s.version()
                cipher = s.cipher()
                pub = ""
                if cert and cert.get("subjectAltName"):
                    pub = "SAN ok"
                print("%-22s %-46s %s %s %s"
                      % (host, desc, ver, cipher[0], pub))
                return True
    except Exception as e:
        print("%-22s %-46s FAIL %s: %s"
              % (host, desc, type(e).__name__, str(e)[:70]))
        return False


for host, port in HOSTS:
    print("\n== %s" % host)
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    ctx.check_hostname = True
    ctx.verify_mode = ssl.CERT_REQUIRED
    ctx.minimum_version = ssl.TLSVersion.TLSv1_2
    ctx.maximum_version = ssl.TLSVersion.TLSv1_2
    ctx.set_ciphers("ECDHE-RSA-AES128-GCM-SHA256")
    try:
        ctx.set_ecdh_curve("prime256v1")
    except Exception as e:
        print("  (curve pin unsupported: %s)" % e)
    try_profile(host, port, "TLS1.2 + ECDHE-RSA-AES128-GCM + P-256", ctx)
