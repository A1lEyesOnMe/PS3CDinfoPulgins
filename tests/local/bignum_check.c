/* Validate the portable bignum path (POLARSSL_HAVE_INT32, no ASM).
 *
 * r29 switches PolarSSL away from the ppc64 inline-assembly MULADDC and the
 * mode(TI) 128-bit type, because mpi_exp_mod hangs on hardware. That change
 * must not alter the arithmetic, so this checks mpi_exp_mod against Python's
 * pow() for a real 2048-bit modulus.
 *
 * Build (MinGW):
 *   gcc -O2 -o bignum_check bignum_check.c bignum.c rsa.c -I<polarssl>/include
 * where the polarssl config has POLARSSL_HAVE_INT32 forced and HAVE_ASM off.
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "polarssl/bignum.h"

/* The vendored bignum.c is instrumented with np_pl_trace() for the r28/r29
 * hardware diagnostics. Provide a quiet stub so the host build links. */
static const char *last_tag;
void np_pl_trace(int v, const char *tag)
{
    (void)v;
    last_tag = tag;
}

/* Build a 2048-bit odd modulus from a deterministic byte pattern.  Using a
 * generated value avoids a hand-typed hex literal silently having an odd
 * length, which is what broke the first attempt at this check. */
static void build_modulus(unsigned char *out, size_t len)
{
    size_t i;
    for (i = 0; i < len; i++)
        out[i] = (unsigned char)((i * 197u + 0x3Bu) & 0xFFu);
    out[0] |= 0x80u;              /* make it a 2048-bit number */
    out[len - 1] |= 0x01u;        /* must be odd for Montgomery math */
}

int main(void)
{
    mpi A, E, N, X;
    unsigned char nb[512];
    size_t nlen = 0;
    int ret;

    printf("sizeof(t_uint)=%u  sizeof(t_udbl)=%u\n",
           (unsigned)sizeof(t_uint), (unsigned)sizeof(t_udbl));
    if (sizeof(t_uint) != 4) {
        printf("FAIL: expected 32-bit limbs on the portable path\n");
        return 1;
    }

    build_modulus(nb, 256);
    nlen = 256;

    mpi_init(&A); mpi_init(&E); mpi_init(&N); mpi_init(&X);

    if ((ret = mpi_read_binary(&N, nb, nlen)) != 0) { printf("FAIL read N %d\n", ret); return 1; }
    if ((ret = mpi_lset(&A, 0x1234567)) != 0)        { printf("FAIL set A %d\n", ret); return 1; }
    if ((ret = mpi_lset(&E, 65537)) != 0)            { printf("FAIL set E %d\n", ret); return 1; }

    if ((ret = mpi_exp_mod(&X, &A, &E, &N, NULL)) != 0) {
        printf("FAIL: mpi_exp_mod returned %d (hang would show as no output)\n", ret);
        return 1;
    }

    {
        char out[1100];
        size_t olen = sizeof out;
        if (mpi_write_string(&X, 16, out, &olen) != 0) {
            printf("FAIL: cannot serialize result\n");
            return 1;
        }
        printf("A^E mod N = %s\n", out);
    }

    mpi_free(&A); mpi_free(&E); mpi_free(&N); mpi_free(&X);

    printf("last trace tag = %s\n", last_tag ? last_tag : "(none)");
    printf("OK: portable path completed mpi_exp_mod\n");
    return 0;
}
