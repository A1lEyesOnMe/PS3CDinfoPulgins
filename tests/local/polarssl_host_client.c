/* Reproduce the console's TLS failure on the host.
 *
 * r38 showed, on hardware:
 *     mb: target coverartarchive.org:443  (IP is correct - same host as MB)
 *     mb: handshake err 0xffffb180        (= -0x4E80 = ECP feature unavailable)
 *
 * The IP was right, SNI is set, the CAA certificate is P-256 (which is the only
 * curve PolarSSL is built with here), and a P-256-only Python client connects
 * fine. So the fault is inside our PolarSSL build or its configuration.
 *
 * This program uses the SAME polarssl sources and the SAME config.h as the
 * plugin, but links them against the host's network stack. Zero hardware cost
 * to iterate.
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>

#include <winsock2.h>
#include <ws2tcpip.h>

#include "polarssl/config.h"
#include "polarssl/ssl.h"
#include "polarssl/net.h"
#include "polarssl/entropy.h"
#include "polarssl/ctr_drbg.h"
#include "polarssl/error.h"

/* 与 src/musicbrainz.c 完全相同的白名单 */
static const int mb_ciphers[] = {
    TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256,
    TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384,
    TLS_ECDHE_RSA_WITH_AES_128_CBC_SHA256,
    TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256,
    TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384,
    TLS_ECDHE_ECDSA_WITH_AES_128_CBC_SHA256,
    0
};

static ssl_context ssl;
static entropy_context entropy;
static ctr_drbg_context ctr_drbg;

static int try_host(const char *host, int port, const int *ciphers, const char *label)
{
    int ret, fd = -1;
    char errbuf[256];

    ssl_init(&ssl);
    entropy_init(&entropy);
    if ((ret = ctr_drbg_init(&ctr_drbg, entropy_func, &entropy,
                             (const unsigned char *)"r39", 3)) != 0) {
        printf("  %-22s ctr_drbg_init failed -0x%04x\n", label, (unsigned)-ret);
        return -1;
    }

    ssl_set_endpoint(&ssl, SSL_IS_CLIENT);
    ssl_set_authmode(&ssl, SSL_VERIFY_NONE);
    ssl_set_rng(&ssl, ctr_drbg_random, &ctr_drbg);
    ssl_set_ciphersuites(&ssl, ciphers);
    ssl_set_hostname(&ssl, host);

    ret = net_connect(&fd, host, port);
    if (ret != 0) {
        printf("  %-22s connect failed -0x%04x\n", label, (unsigned)-ret);
        return -1;
    }
    ssl_set_bio(&ssl, net_recv, &fd, net_send, &fd);

    while ((ret = ssl_handshake(&ssl)) != 0) {
        if (ret != POLARSSL_ERR_NET_WANT_READ && ret != POLARSSL_ERR_NET_WANT_WRITE) {
            error_strerror(ret, errbuf, sizeof errbuf);
            printf("  %-22s HANDSHAKE FAIL rc=0x%04x  %s\n",
                   label, (unsigned)(uint32_t)ret, errbuf);
            net_close(fd);
            ssl_free(&ssl);
            return -1;
        }
    }

    printf("  %-22s OK  proto=%s cipher=%s\n", label,
           ssl_get_version(&ssl), ssl_get_ciphersuite(&ssl));
    ssl_close_notify(&ssl);
    net_close(fd);
    ssl_free(&ssl);
    return 0;
}

int main(void)
{
    WSADATA wsa;
    int rc_rsa, rc_ecdsa;

    WSAStartup(MAKEWORD(2, 2), &wsa);

    printf("curve support compiled in:\n");
#ifdef POLARSSL_ECP_DP_SECP256R1_ENABLED
    printf("  SECP256R1 yes\n");
#else
    printf("  SECP256R1 NO\n");
#endif
#ifdef POLARSSL_ECP_DP_SECP384R1_ENABLED
    printf("  SECP384R1 yes\n");
#else
    printf("  SECP384R1 NO\n");
#endif
#ifdef POLARSSL_ECP_DP_SECP521R1_ENABLED
    printf("  SECP521R1 yes\n");
#else
    printf("  SECP521R1 NO\n");
#endif
#ifdef POLARSSL_ECP_DP_BP256R1_ENABLED
    printf("  BP256R1 yes\n");
#else
    printf("  BP256R1 NO\n");
#endif
    printf("\n");

    rc_rsa   = try_host("musicbrainz.org", 443, mb_ciphers, "musicbrainz.org");
    rc_ecdsa = try_host("coverartarchive.org", 443, mb_ciphers, "coverartarchive.org");

    printf("\nsummary: musicbrainz=%s  coverartarchive=%s\n",
           rc_rsa == 0 ? "OK" : "FAIL",
           rc_ecdsa == 0 ? "OK" : "FAIL");

    WSACleanup();
    return 0;
}
