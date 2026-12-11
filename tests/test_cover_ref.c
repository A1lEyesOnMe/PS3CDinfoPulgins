/*
 * 封面开关接线测试：AMG_ENABLE_COVER=1 时 cdinfo_to_amg_album 必须把
 * 图像引用槽打开（coverRefId=90001），没有 MBID/RGID 时保持 0。
 * 防止"构建器支持封面、转换器却没接线"这种两处真相问题。
 */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE 1
#include <stdio.h>
#include <string.h>

#include "../src/musicbrainz.c"

int mb_host_http_get(const char *host, const char *path, char *response,
                     size_t response_size, size_t *total_out) {
    (void)host; (void)path; (void)response; (void)response_size;
    if (total_out) *total_out = 0;
    return -1;
}

static int pass = 0, fail = 0;
#define CHECK(cond, what) do { \
    if (cond) { pass++; printf("  [OK]   %s\n", what); } \
    else      { fail++; printf("  [FAIL] %s\n", what); } \
} while (0)

int main(void) {
#if !AMG_ENABLE_COVER
    printf("FAIL: build this suite with -DAMG_ENABLE_COVER=1\n");
    return 2;
#else
    AmgTrack tracks[4];
    AmgAlbum album;
    CDInfo info;

    memset(&info, 0, sizeof info);
    info.valid = 1;
    strcpy(info.artist, "Artist");
    strcpy(info.album, "Album");
    strcpy(info.mbid, "RELEASE1");

    memset(&album, 0, sizeof album);
    cdinfo_to_amg_album(&info, &album, tracks);
    CHECK(album.coverRefId == 90001, "有 release UUID 时打开图像引用槽");

    memset(&info.mbid, 0, sizeof info.mbid);
    memset(&album, 0, sizeof album);
    cdinfo_to_amg_album(&info, &album, tracks);
    CHECK(album.coverRefId == 0, "没有 MBID/RGID 时不发图像引用槽");

    strcpy(info.rgid, "GROUP1");
    memset(&album, 0, sizeof album);
    cdinfo_to_amg_album(&info, &album, tracks);
    CHECK(album.coverRefId == 90001, "仅有 release-group UUID 也能打开引用槽");

    printf("\nRESULT: %d passed, %d failed\n", pass, fail);
    return fail ? 1 : 0;
#endif
}
