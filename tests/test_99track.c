/* 极限容量验证：99 轨（红皮书上限）+ 封面引用，构建必须成功。
 * 也验证最后一轨标题完整落地（arena 的 5 份复制语义不能截断尾部）。 */
#include <stdio.h>
#include <string.h>
#include "amg_response.h"

static unsigned char scratch[AMG_MIN_SCRATCH_SIZE];
static unsigned char out[AMG_RECOMMENDED_BUF_SIZE];

int main(void) {
    AmgTrack tracks[99];
    static char titles[99][32];

    for (int i = 0; i < 99; i++) {
        snprintf(titles[i], sizeof titles[i], "Track %d", i + 1);
        tracks[i].title = titles[i];
        tracks[i].artist = NULL;
        tracks[i].duration = 180 + i;
    }

    AmgAlbum a = {
        .albumTitle    = "Extreme Album",
        .albumArtist   = "Stress Artist",
        .albumGenre    = "Noise",
        .tracks        = tracks,
        .trackCount    = 99,
        .releaseDate   = "2020-01-01",
        .totalDuration = 1000,
        .coverRefId    = 90001,
    };

    int len = buildAmgResponse(&a, scratch, sizeof(scratch), out, sizeof(out));
    if (len <= 0) {
        printf("FAIL: 99-track build returned %d\n", len);
        return 1;
    }
    printf("99-track build: %d bytes  OK\n", len);

    const unsigned char *c = out + 5;
    unsigned off15 = (unsigned)c[1 + 15 * 4] | ((unsigned)c[1 + 15 * 4 + 1] << 8);
    const unsigned char *outer = c + off15;
    unsigned g = outer[1] | (outer[2] << 8);
    const unsigned char *grp = outer + g;
    unsigned tl = grp[1] | (grp[2] << 8);
    const unsigned char *tlist = grp + tl;
    int ntr = tlist[0];
    if (ntr != 99) { printf("FAIL: track count %d\n", ntr); return 1; }

    unsigned off98 = tlist[1 + 98 * 4] | ((unsigned)tlist[1 + 98 * 4 + 1] << 8);
    const unsigned char *trk = tlist + off98;
    unsigned t1 = trk[1 + 1 * 4] | ((unsigned)trk[1 + 1 * 4 + 1] << 8);
    const char *last_title = (const char *)(trk + t1);
    if (strcmp(last_title, "Track 99") != 0) {
        printf("FAIL: last track title '%s'\n", last_title);
        return 1;
    }
    printf("last track title = %s  OK\n", last_title);
    printf("ALL PASSED\n");
    return 0;
}
