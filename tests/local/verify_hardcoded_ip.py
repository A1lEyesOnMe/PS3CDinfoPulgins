"""Verify the exact path our plugin uses: connect to the HARDCODED IP with
SNI=musicbrainz.org, and compare with current DNS resolution.

Our src/musicbrainz.c uses MB_HOST_IP 142.132.241.153:443 with TLS SNI set
to the hostname. If that IP is stale, or serves a different cert, the
hardware TLS symptoms have a much simpler explanation than PolarSSL.
"""
import socket
import ssl
from cryptography import x509
from cryptography.hazmat.primitives.asymmetric import rsa, ec

HOST = "musicbrainz.org"
IP = "142.132.241.153"


def keydesc(der):
    c = x509.load_der_x509_certificate(der)
    pk = c.public_key()
    if isinstance(pk, rsa.RSAPublicKey):
        k = "RSA %d-bit" % pk.key_size
    elif isinstance(pk, ec.EllipticCurvePublicKey):
        k = "EC %s (%d-bit)" % (pk.curve.name, pk.key_size)
    else:
        k = type(pk).__name__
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
    return k, c.signature_algorithm_oid._name, cn, dns


print("=== current DNS resolution ===")
try:
    infos = socket.getaddrinfo(HOST, 443, socket.AF_INET)
    addrs = sorted({i[4][0] for i in infos})
    print("  %s -> %s" % (HOST, ", ".join(addrs)))
    print("  hardcoded IP %s in DNS result: %s" % (IP, IP in addrs))
except Exception as e:
    print("  DNS failed: %s" % e)

print("\n=== plugin path: connect %s, SNI=%s ===" % (IP, HOST))
ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
ctx.check_hostname = False
ctx.verify_mode = ssl.CERT_NONE
ctx.minimum_version = ssl.TLSVersion.TLSv1_2
ctx.maximum_version = ssl.TLSVersion.TLSv1_3
raw = socket.create_connection((IP, 443), timeout=10)
s = ctx.wrap_socket(raw, server_hostname=HOST)
print("  connected IP   : %s" % IP)
print("  negotiated     : %s  cipher=%s" % (s.version(), s.cipher()[0]))
k, sig, cn, dns = keydesc(s.getpeercert(binary_form=True))
print("  leaf subject   : %s" % cn)
print("  leaf key       : %s" % k)
print("  leaf signature : %s" % sig)
print("  leaf SAN       : %s" % (", ".join(dns) or "-"))
print("  cert covers host: %s" % (HOST in dns or any(
    d.endswith(".musicbrainz.org") for d in dns)))
s.close()
