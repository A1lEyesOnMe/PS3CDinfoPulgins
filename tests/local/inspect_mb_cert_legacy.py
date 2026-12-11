"""Third probe: the two conditions closest to a 0.9.8-era cellHttp client:
  C) only legacy RSA suites (plain RSA, no ECDHE/GCM, no forward secrecy)
  D) no SNI at all -- a raw TLS client that just connects to an IP.
If both still surface an RSA leaf, cellHttp has a real path to MusicBrainz.
"""
import socket
import ssl
from cryptography import x509
from cryptography.hazmat.primitives.asymmetric import rsa, ec

HOST = "musicbrainz.org"
LEGACY_RSA = ":".join(["AES128-SHA", "AES256-SHA", "DES-CBC3-SHA", "RC4-SHA"])


def keykind(der):
    pk = x509.load_der_x509_certificate(der).public_key()
    if isinstance(pk, rsa.RSAPublicKey):
        return "RSA %d-bit" % pk.key_size
    if isinstance(pk, ec.EllipticCurvePublicKey):
        return "EC %s" % pk.curve.name
    return type(pk).__name__


def probe(label, ciphers, sni):
    print("\n=== %s ===" % label)
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_NONE
    ctx.minimum_version = ssl.TLSVersion.TLSv1_2
    ctx.maximum_version = ssl.TLSVersion.TLSv1_2
    ctx.set_ciphers(ciphers)
    raw = socket.create_connection((HOST, 443), timeout=10)
    try:
        s = ctx.wrap_socket(raw, server_hostname=(HOST if sni else None))
        print("  cipher=%s" % s.cipher()[0])
        print("  leaf key=%s" % keykind(s.getpeercert(binary_form=True)))
        s.close()
        return True
    except Exception as e:
        print("  FAILED: %s: %s" % (type(e).__name__, e))
        try:
            raw.close()
        except Exception:
            pass
        return False


print("target=%s" % HOST)
probe("C: legacy RSA-only suites, with SNI", LEGACY_RSA, True)
probe("D: default suites, NO SNI (raw IP-style connect)", "DEFAULT", False)
