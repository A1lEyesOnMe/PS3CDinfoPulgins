/* 极限容量验证：99 轨（红皮书上限）+ 封面引用，构建必须成功。
 * 对应 P0 修复：scratch/输出缓冲扩容前的版本会在 ~30 轨以上溢出。 */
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

    /* 抽查最后一轨的标题是否完整落地 */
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

    /* ---------- 极限长度：99 轨 × 63 字符曲名 + 127 字符曲目艺术家 ---------- */
    {
        static AmgTrack ltracks[99];
        static char ltitles[99][64];
        static char lartists[99][128];
        static char lalbum[128];
        static char lalbumartist[128];

        memset(lartists, 'A', sizeof lartists);
        memset(lalbum, 'B', sizeof lalbum);
        memset(lalbumartist, 'C', sizeof lalbumartist);
        lalbum[sizeof lalbum - 1] = '\0';
        lalbumartist[sizeof lalbumartist - 1] = '\0';
        for (int i = 0; i < 99; i++) {
            memset(ltitles[i], 'T', sizeof ltitles[i]);
            ltitles[i][sizeof ltitles[i] - 1] = '\0';
            lartists[i][sizeof lartists[i] - 1] = '\0';
            ltracks[i].title = ltitles[i];
            ltracks[i].artist = lartists[i];
            ltracks[i].duration = 300;
        }

        AmgAlbum worst = {
            .albumTitle    = lalbum,
            .albumArtist   = lalbumartist,
            .albumGenre    = "Noise",
            .tracks        = ltracks,
            .trackCount    = 99,
            .releaseDate   = "2020-01-01",
            .totalDuration = 29700,
            .coverRefId    = 90001,
        };
        int wlen = buildAmgResponse(&worst, scratch, sizeof(scratch),
                                    out, sizeof(out));
        if (wlen <= 0) {
            printf("FAIL: worst-case 99-track build returned %d\n", wlen);
            return 1;
        }
        printf("worst-case 99-track build: %d bytes  OK\n", wlen);
    }

    printf("ALL PASSED\n");
    return 0;
}
