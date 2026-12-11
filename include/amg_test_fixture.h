#pragma once

#include "amg_response.h"

/* Offline AMG integration fixture for the physical test disc.
 * FreeDB id b40f180d maps to Utada Hikaru's 13-track Distance (TOCT-24601).
 * The 28-character MusicBrainz DiscID is intentionally not needed here: this
 * mode exercises AMG encoding and XMB decoding only, with no TOC or network.
 */
#define AMG_TEST_FREEDB_ID "b40f180d"

static const AmgTrack amg_test_distance_tracks[] = {
    { "Wait & See ~Risk~", NULL, 288 },
    { "Can You Keep A Secret?", NULL, 308 },
    { "DISTANCE", NULL, 330 },
    { "Sunglasses", NULL, 286 },
    { "Drama", NULL, 276 },
    { "Eternally", NULL, 285 },
    { "Addicted To You [UP-IN-HEAVEN MIX]", NULL, 319 },
    { "For You", NULL, 322 },
    { "Kettobase!", NULL, 271 },
    { "Parody", NULL, 325 },
    { "Time Limit", NULL, 295 },
    { "Kotoba ni Naranai Kimochi", NULL, 303 },
    { "HAYATOCHI-REMIX", NULL, 250 }
};

static const AmgAlbum amg_test_distance_album = {
    .albumTitle = "Distance",
    .albumArtist = "Utada Hikaru",
    .albumGenre = "",
    .tracks = amg_test_distance_tracks,
    .trackCount = 13,
    .releaseDate = "2001-03-28",
    .totalDuration = 0,
    .discCount = 1,
    .discNumber = 1,
    .coverRefId = 0
};
