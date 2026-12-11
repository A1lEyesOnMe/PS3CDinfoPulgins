#include <stdio.h>
#include <string.h>
#include "amg_test_fixture.h"

static unsigned le32(const unsigned char *p) {
    return (unsigned)p[0] | ((unsigned)p[1] << 8) |
           ((unsigned)p[2] << 16) | ((unsigned)p[3] << 24);
}

static const unsigned char *field(const unsigned char *container, int index,
                                  unsigned *length) {
    unsigned start = le32(container + 1 + index * 4);
    unsigned end = le32(container + 1 + (index + 1) * 4);
    *length = end - start;
    return container + start;
}

int main(void) {
    static unsigned char scratch[AMG_MIN_SCRATCH_SIZE];
    static unsigned char out[AMG_RECOMMENDED_BUF_SIZE];
    int len = buildAmgResponse(&amg_test_distance_album, scratch,
                               (int)sizeof scratch, out, (int)sizeof out);
    unsigned n, field_len;
    const unsigned char *album, *title, *track_slot, *track_group;
    const unsigned char *track_list, *first_track, *first_title;

    if (strcmp(AMG_TEST_FREEDB_ID, "b40f180d") != 0 || len <= 0 || out[0] != 'A') {
        fprintf(stderr, "fixture identity or AMG build failed\n");
        return 1;
    }
    if (le32(out + 1) != (unsigned)(len - 5)) {
        fprintf(stderr, "AMG record length mismatch\n");
        return 1;
    }

    album = out + 5;
    title = field(album, 1, &field_len);
    if (field_len != strlen("Distance") + 1 || strcmp((const char *)title, "Distance") != 0) {
        fprintf(stderr, "album title mismatch\n");
        return 1;
    }

    track_slot = field(album, 15, &field_len);
    if (field_len == 0) return 1;
    track_group = track_slot + le32(track_slot + 1);
    track_list = track_group + le32(track_group + 1);
    n = track_list[0];
    if (n != 13) {
        fprintf(stderr, "expected 13 tracks, got %u\n", n);
        return 1;
    }
    first_track = track_list + le32(track_list + 1);
    first_title = field(first_track, 1, &field_len);
    if (strcmp((const char *)first_title, "Wait & See ~Risk~") != 0) {
        fprintf(stderr, "first track mismatch\n");
        return 1;
    }

    printf("ALL TESTS PASSED: AMG fixture %s: %s, %u tracks, %d bytes\n",
           AMG_TEST_FREEDB_ID, amg_test_distance_album.albumTitle, n, len);
    return 0;
}
