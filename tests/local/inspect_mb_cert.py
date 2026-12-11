"""Inspect the certificate musicbrainz.org actually serves.

Two handshakes:
  A) modern client (TLS1.2/1.3, all suites)  -> what a normal browser sees
  B) PS3-like client (TLS1.2 only, RSA-only suites) -> whether Cloudflare
     falls back to an RSA leaf that cellHttp could authenticate.

The PS3 cellHttp/cellSsl stack is OpenSSL 0.9.8-era and only authenticates
with RSA cipher suites; an ECDSA (EC public key) leaf makes it fail at
cipher negotiation with 0x80710A06 before a cert is ever validated.
"""
import socket
import ssl
from cryptography import x509
from cryptography.hazmat.primitives.asymmetric import rsa, ec, dsa

HOST = "musicbrainz.org"
PORT = 443
# TLS1.2 RSA-authenticated suites only (no ECDSA, no TLS1.3, no PSK/anon).
RSA_SUITES = ":".join([
    "ECDHE-RSA-AES128-GCM-SHA256",
    "ECDHE-RSA-AES256-GCM-SHA384",
    "ECDHE-RSA-AES128-SHA",
    "ECDHE-RSA-AES256-SHA",
    "AES128-GCM-SHA256",
    "AES256-GCM-SHA384",
    "AES128-SHA",
    "AES256-SHA",
])
# The IP our plugin hardcodes; use SNI_HOST for TLS but connect to IP.
IP = "142.132.241.153"


def describe(der, label):
    c = x509.load_der_x509_certificate(der)
    pk = c.public_key()
    if isinstance(pk, rsa.RSAPublicKey):
        key = "RSA %d-bit" % pk.key_size
    elif isinstance(pk, ec.EllipticCurvePublicKey):
        key = "EC %s (%d-bit)" % (pk.curve.name, pk.key_size)
    elif isinstance(pk, dsa.DSAPublicKey):
        key = "DSA %d-bit" % pk.key_size
    else:
        key = type(pk).__name__
    sig = c.signature_algorithm_oid._name
    try:
        cn = c.subject.get_attributes_for_oid(x509.NameOID.COMMON_NAME)[0].value
    except IndexError:
        cn = c.subject.rfc4514_string()[:60]
    try:
        san = c.extensions.get_extension_for_oid(
            x509.ExtensionOID.SUBJECT_ALTERNATIVE_NAME).value
        dns = san.get_values_for_type(x509.DNSName)
    except Exception:
        dns = []
    print("  [%s] subject=%s" % (label, cn))
    print("        public_key=%s   signature=%s" % (key, sig))
    print("        SAN=%s" % (", ".join(dns[:4]) or "-"))
    print("        not_before=%s  not_after=%s" % (c.not_valid_before, c.not_valid_after))
    return key


def handshake(label, minv, maxv, ciphers=None):
    print("\n=== %s ===" % label)
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_NONE
    ctx.minimum_version = minv
    ctx.maximum_version = maxv
    if ciphers:
        ctx.set_ciphers(ciphers)
    raw = socket.create_connection((HOST, PORT), timeout=10)
    s = ctx.wrap_socket(raw, server_hostname=HOST)
    print("  negotiated: %s  cipher=%s" % (s.version(), s.cipher()[0]))
    der = s.getpeercert(binary_form=True)
    key = describe(der, "leaf")
    try:
        chain = s.get_unverified_chain() or []
    except Exception:
        chain = []
    for i, cert in enumerate(chain):
        if cert.to_der() != der:
            describe(cert.to_der(), "chain%d" % (i + 1))
    s.close()
    return key


def main():
    print("target=%s  hardcoded_ip=%s" % (HOST, IP))
    k1 = handshake("A: modern client", ssl.TLSVersion.TLSv1_2, ssl.TLSVersion.TLSv1_3)
    try:
        k2 = handshake("B: PS3-like TLS1.2 + RSA-only suites",
                       ssl.TLSVersion.TLSv1_2, ssl.TLSVersion.TLSv1_2,
                       ciphers=RSA_SUITES)
        print("\nPS3-style handshake SUCCEEDED with leaf key: %s" % k2)
    except Exception as e:
        print("\nPS3-style handshake FAILED: %s: %s" % (type(e).__name__, e))
    print("\n--- verdict hint ---")
    print("If the RSA-only leaf key is RSA, cellHttp may have a path; if it is EC,")
    print("cellHttp cannot authenticate it and 0x80710A06 is expected.")


if __name__ == "__main__":
    main()
