/* 宿主机端到端管线验证：
 *   真实 MusicBrainz 响应（tests/mb_response.json，discid
 *   XzPS7vW.HPHsYemQh0HBUGr8vuU- = Supergrass "In It for the Money"）
 *   → JSON 解析（提取自 src/musicbrainz.c 的线上实现）
 *   → CDInfo → cdinfo_to_amg_album（复刻）→ buildAmgResponse
 *   → 槽位内容校验（对照 AMG 协议逆向结论）
 *   → 真实 JPEG（tests/cover_test.jpg，代替被代理阻断的 CAA 下载）
 *   → buildAmgImageResponse 校验
 *
 * 注意：JSON 解析函数从 src/musicbrainz.c 复制，musciabrainz.c 有改动时
 * 需同步（函数均已标注来源）。buildAmgResponse 直接链接 amg_response.c，
 * 与真机同一份代码。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "musicbrainz.h"
#include "amg_response.h"
#include "formatter.h"

/* ================== 提取自 src/musicbrainz.c（JSON 解析） ================== */

static const char *json_find_value(const char *json, const char *key) {
    char pattern[64];
    int written;
    const char *p;

    if (!json || !key) return NULL;
    written = snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    if (written < 0 || (size_t)written >= sizeof(pattern)) return NULL;

    p = strstr(json, pattern);
    if (!p) return NULL;
    p += strlen(pattern);
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p++ != ':') return NULL;
    while (*p && isspace((unsigned char)*p)) p++;
    return p;
}

static const char *json_skip_string(const char *p) {
    p++;
    while (*p && *p != '"') {
        if (*p == '\\' && p[1]) p++;
        p++;
    }
    return *p ? p + 1 : p;
}

static const char *json_skip_value(const char *p) {
    if (!p) return NULL;
    while (*p && isspace((unsigned char)*p)) p++;

    if (*p == '"') return json_skip_string(p);
    if (*p == '{' || *p == '[') {
        char close = (*p == '{') ? '}' : ']';
        int depth = 0;

        while (*p) {
            if (*p == '"') {
                p = json_skip_string(p);
                continue;
            }
            if (*p == '{' || *p == '[') depth++;
            else if (*p == '}' || *p == ']') {
                depth--;
                if (depth == 0 && *p == close) return p + 1;
            }
            p++;
        }
        return p;
    }
    while (*p && *p != ',' && *p != '}' && *p != ']' &&
           !isspace((unsigned char)*p)) {
        p++;
    }
    return p;
}

static const char *json_toplevel_value(const char *obj, const char *key) {
    char pattern[64];
    int written;
    const char *p;
    size_t pattern_len;

    if (!obj || !key || *obj != '{') return NULL;
    written = snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    if (written < 0 || (size_t)written >= sizeof(pattern)) return NULL;
    pattern_len = (size_t)written;

    p = obj + 1;
    while (*p) {
        const char *key_start, *key_end, *q;
        size_t key_len;

        while (*p && (isspace((unsigned char)*p) || *p == ',')) p++;
        if (*p == '}' || *p == '\0') break;
        if (*p != '"') return NULL;

        key_start = p;
        key_end = json_skip_string(p);
        if (!key_end || key_end == key_start) return NULL;
        key_len = (size_t)(key_end - key_start);

        q = key_end;
        while (*q && isspace((unsigned char)*q)) q++;
        if (*q != ':') return NULL;
        q++;
        while (*q && isspace((unsigned char)*q)) q++;

        if (key_len == pattern_len && memcmp(key_start, pattern, key_len) == 0)
            return q;

        p = json_skip_value(q);
        if (!p) return NULL;
    }
    return NULL;
}

static int json_copy_string(const char *p, char *out, size_t out_size) {
    size_t i = 0;

    if (!p || *p != '"' || !out || out_size == 0) return -1;
    p++;
    while (*p && *p != '"' && i < out_size - 1) {
        out[i++] = *p++;
    }
    out[i] = '\0';
    return (i > 0) ? 0 : -1;
}

static int json_parse_tracks(const char *p, CDInfo *out) {
    if (!p || *p != '[') return -1;

    p++;
    out->track_count = 0;

    while (*p && *p != ']' && out->track_count < MAX_TRACKS) {
        const char *track_start = strchr(p, '{');
        if (!track_start || track_start > strstr(p, "]")) break;

        int depth = 1;
        int in_string = 0;
        const char *cursor = track_start + 1;
        while (*cursor && depth > 0) {
            if (*cursor == '"' && *(cursor - 1) != '\\') {
                in_string = !in_string;
            } else if (!in_string) {
                if (*cursor == '{') depth++;
                else if (*cursor == '}') depth--;
            }
            cursor++;
        }
        if (depth != 0) break;

        const char *obj_end = cursor;
        const char *title_ptr = json_find_value(track_start, "title");
        if (!title_ptr || title_ptr >= obj_end || *title_ptr != '"') break;
        title_ptr++;

        size_t i = 0;
        while (*title_ptr && *title_ptr != '"' && i < MAX_TRACK_LEN - 1) {
            out->tracks[out->track_count][i++] = *title_ptr++;
        }
        out->tracks[out->track_count][i] = '\0';

        {
            const char *len_ptr = json_find_value(track_start, "length");
            int ms = 0;
            if (len_ptr && len_ptr < obj_end && *len_ptr >= '0' && *len_ptr <= '9') {
                ms = (int)strtol(len_ptr, NULL, 10);
            }
            out->durations[out->track_count] =
                (ms > 0) ? (uint16_t)(ms / 1000) : 0;
        }

        out->track_count++;
        p = obj_end;
    }
    return (out->track_count > 0) ? 0 : -1;
}

static int json_get_tracks(const char *json, CDInfo *out) {
    return json_parse_tracks(json_find_value(json, "tracks"), out);
}

static int json_get_tracks_from_release(const char *release, CDInfo *out) {
    const char *media = json_toplevel_value(release, "media");
    const char *p;

    if (!media || *media != '[') return -1;
    p = media + 1;
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p != '{') return -1;
    return json_parse_tracks(json_toplevel_value(p, "tracks"), out);
}

static void normalize_release_date(char *s, size_t size) {
    int year = 0, month = 1, day = 1;

    if (!s || s[0] == '\0') return;
    if (sscanf(s, "%4d-%2d-%2d", &year, &month, &day) < 1 || year < 1) {
        s[0] = '\0';
        return;
    }
    if (month < 1 || month > 12) month = 1;
    if (day < 1 || day > 31) day = 1;
    snprintf(s, size, "%04d-%02d-%02d", year, month, day);
}

static const char *json_find_release_block(const char *json) {
    const char *p = json_find_value(json, "releases");
    if (!p || *p != '[') return NULL;
    p++;
    while (*p && (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t')) p++;
    return (*p == '{') ? p : NULL;
}

static int json_find_num_in_range(const char *start, const char *end,
                                  const char *key, int *out) {
    const char *p = start;

    while (p < end) {
        const char *hit = strstr(p, key);
        if (!hit || hit >= end) return -1;

        const char *v = hit + strlen(key);
        while (v < end && isspace((unsigned char)*v)) v++;
        if (v >= end || *v++ != ':') { p = hit + 1; continue; }
        while (v < end && isspace((unsigned char)*v)) v++;
        if (v < end && *v >= '0' && *v <= '9') {
            *out = (int)strtol(v, NULL, 10);
            return 0;
        }
        p = hit + 1;
    }
    return -1;
}

static const char *json_pick_release(const char *json, int expected_tracks) {
    const char *p = json_find_release_block(json);
    if (!p) return NULL;

    const char *first = NULL;
    const char *best  = NULL;

    while (*p && *p != ']') {
        const char *obj = strchr(p, '{');
        if (!obj) break;

        int depth = 1;
        int in_string = 0;
        const char *cursor = obj + 1;
        while (*cursor && depth > 0) {
            if (*cursor == '"' && *(cursor - 1) != '\\') {
                in_string = !in_string;
            } else if (!in_string) {
                if (*cursor == '{') depth++;
                else if (*cursor == '}') depth--;
            }
            cursor++;
        }
        if (depth != 0) break;

        const char *obj_end = cursor;
        if (!first) first = obj;

        if (!best && expected_tracks > 0) {
            int track_count = -1;
            if (json_find_num_in_range(obj, obj_end, "track-count",
                                       &track_count) == 0 &&
                track_count == expected_tracks) {
                best = obj;
            }
        }
        p = obj_end;
    }

    return best ? best : first;
}

static int json_get_release_str(const char *release, const char *key,
                                char *out, size_t out_size) {
    if (!release) return -1;
    return json_copy_string(json_toplevel_value(release, key), out, out_size);
}

static void json_get_release_genre(const char *release, char *out,
                                   size_t out_size) {
    const char *genres = json_toplevel_value(release, "genres");
    const char *p;

    if (!genres || *genres != '[') return;
    p = genres + 1;
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p != '{') return;
    json_copy_string(json_toplevel_value(p, "name"), out, out_size);
}

/* arr 必须指向 artist-credit 数组的 '[' */
static int json_extract_artist_credit(const char *arr, char *out, size_t out_size) {
    const char *p = arr;
    if (!p || *p != '[') return -1;
    p++;

    int depth = 1;
    int in_string = 0;
    const char *end = p;
    while (*end && depth > 0) {
        if (*end == '"' && *(end - 1) != '\\') {
            in_string = !in_string;
        } else if (!in_string) {
            if (*end == '[') depth++;
            else if (*end == ']') depth--;
        }
        end++;
    }
    if (depth != 0) return -1;

    size_t written = 0;
    const char *item = p;
    while (item < end && written + 1 < out_size) {
        const char *obj_start = strchr(item, '{');
        if (!obj_start || obj_start >= end) break;

        int obj_depth = 1;
        in_string = 0;
        const char *cursor = obj_start + 1;
        while (*cursor && obj_depth > 0 && cursor < end) {
            if (*cursor == '"' && *(cursor - 1) != '\\') {
                in_string = !in_string;
            } else if (!in_string) {
                if (*cursor == '{') obj_depth++;
                else if (*cursor == '}') obj_depth--;
            }
            cursor++;
        }
        if (obj_depth != 0) break;

        const char *obj_end = cursor;
        const char *name_ptr = NULL;
        const char *search = obj_start;
        while (1) {
            const char *next = json_find_value(search, "name");
            if (!next || next >= obj_end || *next != '"') break;
            name_ptr = next + 1;
            search = name_ptr;
        }

        if (!name_ptr) break;

        size_t name_len = 0;
        const char *name_end = name_ptr;
        while (*name_end && *name_end != '"' && name_len < MAX_STR_LEN - 1) {
            name_end++;
            name_len++;
        }

        char name[MAX_STR_LEN];
        if (name_len >= sizeof(name)) name_len = sizeof(name) - 1;
        memcpy(name, name_ptr, name_len);
        name[name_len] = '\0';

        const char *join_ptr = json_find_value(obj_start, "joinphrase");
        char joinphrase[MAX_STR_LEN] = "";
        if (join_ptr && join_ptr < obj_end && *join_ptr == '"') {
            join_ptr++;
            size_t join_len = 0;
            while (*join_ptr && *join_ptr != '"' && join_len < MAX_STR_LEN - 1) {
                joinphrase[join_len++] = *join_ptr++;
            }
            joinphrase[join_len] = '\0';
        }

        size_t to_copy = strlen(name);
        if (written + to_copy + 1 >= out_size) break;
        memcpy(out + written, name, to_copy);
        written += to_copy;
        out[written] = '\0';

        to_copy = strlen(joinphrase);
        if (to_copy > 0) {
            if (written + to_copy + 1 >= out_size) break;
            memcpy(out + written, joinphrase, to_copy);
            written += to_copy;
            out[written] = '\0';
        }

        item = obj_end;
    }

    return (written > 0) ? 0 : -1;
}

/* ================== 复刻 mb_query 的解析段（无网络环境） ================== */

static int host_parse_response(const char *body, const char *discid_str,
                               int expected_tracks, CDInfo *out) {
    memset(out, 0, sizeof(CDInfo));

    const char *release_block = json_pick_release(body, expected_tracks);
    if (!release_block) return -1;

    json_extract_artist_credit(
        json_toplevel_value(release_block, "artist-credit"),
        out->artist, MAX_STR_LEN);

    json_get_release_str(release_block, "title", out->album, MAX_STR_LEN);
    json_get_release_genre(release_block, out->genre, MAX_STR_LEN);
    json_get_release_str(release_block, "id", out->mbid, sizeof(out->mbid));
    json_get_release_str(release_block, "date", out->release_date,
                         sizeof(out->release_date));
    normalize_release_date(out->release_date, sizeof(out->release_date));
    if (json_get_tracks_from_release(release_block, out) < 0) {
        json_get_tracks(body, out);
    }

    {
        uint32_t total = 0;
        for (int t = 0; t < out->track_count; t++) total += out->durations[t];
        out->total_duration = (total > 0 && total < 65536) ? (uint16_t)total : 0;
    }

    out->discid = (uint32_t)strtoul(discid_str, NULL, 16);
    out->valid = (out->artist[0] && out->album[0] && out->track_count > 0) ? 1 : 0;
    return out->valid ? 0 : -1;
}

/* 复刻 src/musicbrainz.c 的 cdinfo_to_amg_album */
void cdinfo_to_amg_album(const CDInfo *info, AmgAlbum *album, AmgTrack *tracks) {
    album->albumTitle = info->album;
    album->albumArtist = info->artist;
    album->albumGenre = info->genre[0] ? info->genre : "";
    album->trackCount = info->track_count;
    album->releaseDate = info->release_date[0] ? info->release_date : "";
    album->totalDuration = info->total_duration;
    album->coverRefId = info->mbid[0] ? 90001 : 0;

    for (int i = 0; i < info->track_count && i < MAX_TRACKS; i++) {
        tracks[i].title = info->tracks[i];
        tracks[i].artist = NULL;
        tracks[i].duration = info->durations[i];
    }
    album->tracks = tracks;
}

/* ================== 校验辅助 ================== */

static unsigned le32(const unsigned char *p) {
    return (unsigned)p[0] | ((unsigned)p[1] << 8) |
           ((unsigned)p[2] << 16) | ((unsigned)p[3] << 24);
}

static const unsigned char *slot_ptr(const unsigned char *c, int slot,
                                     int *len_out) {
    unsigned off = le32(c + 1 + slot * 4);
    unsigned end = le32(c + 1 + (slot + 1) * 4);
    *len_out = (int)end - (int)off;
    return c + off;
}

static int checks_passed = 0;
static int checks_failed = 0;

static void check(int ok, const char *what, const char *detail) {
    if (ok) { checks_passed++; printf("  [OK]   %s%s%s\n", what, detail ? ": " : "", detail ? detail : ""); }
    else    { checks_failed++; printf("  [FAIL] %s%s%s\n", what, detail ? ": " : "", detail ? detail : ""); }
}

/* ================== main ================== */

int main(void) {
    printf("=== Host pipeline test: MB response -> CDInfo -> AMG ===\n");
    printf("discid: XzPS7vW.HPHsYemQh0HBUGr8vuU- (Supergrass, In It for the Money)\n\n");

    /* 1) 读真实响应 */
    FILE *jf = fopen("mb_response.json", "rb");
    if (!jf) { printf("FATAL: mb_response.json missing\n"); return 1; }
    fseek(jf, 0, SEEK_END);
    long jlen = ftell(jf);
    fseek(jf, 0, SEEK_SET);
    char *body = malloc((size_t)jlen + 1);
    size_t rn = fread(body, 1, (size_t)jlen, jf);
    body[rn] = '\0';
    fclose(jf);
    printf("1) MB response loaded: %ld bytes\n\n", jlen);

    /* 2) 解析 → CDInfo */
    CDInfo info;
    int pr = host_parse_response(body, "FF01FF01", 0, &info);  /* 直查路径无 toc，expected=0 */
    check(pr == 0, "parse MB response -> CDInfo", pr == 0 ? "valid" : "invalid");
    check(info.valid == 1, "CDInfo.valid", "1");
    printf("\n2) CDInfo parsed:\n");
    printf("   artist       : %s\n", info.artist);
    printf("   album        : %s\n", info.album);
    printf("   genre        : %s\n", info.genre);
    printf("   release date : %s\n", info.release_date);
    printf("   mbid         : %s\n", info.mbid);
    printf("   tracks       : %d\n", info.track_count);
    printf("   total (sec)  : %u\n", info.total_duration);
    for (int i = 0; i < info.track_count && i < 5; i++)
        printf("     trk %02d: %s (%us)\n", i + 1, info.tracks[i], info.durations[i]);
    if (info.track_count > 5) printf("     ... (%d more)\n", info.track_count - 5);

    /* 关键断言 */
    check(strcmp(info.artist, "Supergrass") == 0, "artist", info.artist);
    check(strcmp(info.album, "In It for the Money") == 0, "album", info.album);
    check(info.track_count == 12, "track count", "12");
    check(strcmp(info.release_date, "1997-04-21") == 0, "release date", info.release_date);
    check(info.mbid[0] != '\0', "mbid present", info.mbid);

    /* 3) CDInfo -> AMG 专辑响应 */
    printf("\n3) AMG album response:\n");
    static unsigned char scratch[AMG_MIN_SCRATCH_SIZE];
    static unsigned char out[AMG_RECOMMENDED_BUF_SIZE];
    AmgAlbum album;
    AmgTrack tracks[MAX_TRACKS];
    cdinfo_to_amg_album(&info, &album, tracks);

    int alen = buildAmgResponse(&album, scratch, sizeof(scratch), out, sizeof(out));
    check(alen > 0, "buildAmgResponse", NULL);
    printf("   response body: %d bytes\n", alen);
    if (alen <= 0) { printf("\nRESULT: %d passed, %d failed\n", checks_passed, checks_failed); return 1; }

    const unsigned char *c = out + 5;
    check(c[0] == 30, "album container slot count", "30");

    int l1 = 0, l4 = 0, l9 = 0, l22 = 0, l10 = 0;
    const char *s1  = (const char *)slot_ptr(c, 1, &l1);
    const char *s4  = (const char *)slot_ptr(c, 4, &l4);
    const char *s9  = (const char *)slot_ptr(c, 9, &l9);
    const char *s22 = (const char *)slot_ptr(c, 22, &l22);
    const unsigned char *s10 = slot_ptr(c, 10, &l10);

    check(l1 > 1 && strcmp(s1, info.album) == 0, "slot 1 (album title)", s1);
    check(l4 > 1 && strcmp(s4, info.artist) == 0, "slot 4 (artist)", s4);
    if (info.genre[0])
        check(l9 > 1 && strcmp(s9, info.genre) == 0, "slot 9 (genre)", s9);
    else
        check(l9 <= 1, "slot 9 (genre absent in MB data)", "");
    check(l22 > 1 && strcmp(s22, info.release_date) == 0, "slot 22 (release date)", s22);
    {
        unsigned v23 = (unsigned)c[le32(c + 1 + 23 * 4)] |
                       ((unsigned)c[le32(c + 1 + 23 * 4) + 1] << 8);
        char buf[32];
        snprintf(buf, sizeof buf, "%us", v23);
        check(v23 == info.total_duration, "slot 23 (album length)", buf);
    }
    check(l10 > 0, "slot 10 (cover ref present)", "yes");
    if (l10 > 0) {
        const unsigned char *item = s10 + le32(s10 + 1);
        int idl = 0, tyl = 0;
        const char *id = (const char *)slot_ptr(item, 0, &idl);
        const char *ty = (const char *)slot_ptr(item, 1, &tyl);
        char buf[64];
        snprintf(buf, sizeof buf, "id='%s' type='%s'", id, ty);
        check(strcmp(id, "90001") == 0 && strcmp(ty, "1") == 0,
              "slot 10 ref payload", buf);
    }

    /* 轨道组：槽 15 -> group -> track list -> 最后一轨 */
    {
        unsigned off15 = le32(c + 1 + 15 * 4);
        const unsigned char *outer = c + off15;
        unsigned g = outer[1] | (outer[2] << 8);
        const unsigned char *grp = outer + g;
        unsigned tl = grp[1] | (grp[2] << 8);
        const unsigned char *tlist = grp + tl;
        int ntr = tlist[0];
        char buf[32];
        snprintf(buf, sizeof buf, "%d tracks", ntr);
        check(ntr == info.track_count, "slot 15 track group", buf);
        if (ntr > 0) {
            unsigned off0 = tlist[1] | (tlist[2] << 8);
            const unsigned char *trk0 = tlist + off0;
            unsigned t1 = trk0[1 + 1 * 4] | ((unsigned)trk0[1 + 1 * 4 + 1] << 8);
            check(trk0[t1] != '\0',
                  "track 0 title", (const char *)(trk0 + t1));
        }
    }

    /* 4) 图像响应（真实 JPEG 输入） */
    printf("\n4) AMG image response:\n");
    FILE *cf = fopen("cover_test.jpg", "rb");
    if (!cf) { printf("  cover_test.jpg missing, skipping\n"); checks_failed++; }
    else {
        fseek(cf, 0, SEEK_END);
        long clen = ftell(cf);
        fseek(cf, 0, SEEK_SET);
        static unsigned char jpeg[AMG_IMAGE_BUF_SIZE];
        size_t jn = fread(jpeg, 1, sizeof jpeg - 1, cf);
        jpeg[jn] = 0;   /* NUL 尾（解码器要求） */
        fclose(cf);
        printf("   input JPEG: %ld bytes (real file, stand-in for CAA download)\n", clen);

        static unsigned char img_out[AMG_IMAGE_BUF_SIZE];
        static unsigned char img_scratch[AMG_IMAGE_SCRATCH_SIZE];
        int ilen = buildAmgImageResponse(jpeg, (int)jn, img_scratch,
                                         sizeof(img_scratch), img_out,
                                         sizeof(img_out));
        check(ilen > 0, "buildAmgImageResponse", NULL);
        if (ilen > 0) {
            printf("   response body: %d bytes\n", ilen);
            check(img_out[0] == 'A', "image tag", "'A'");
            const unsigned char *ic = img_out + 5;
            check(ic[0] == 30, "image record slot count", "30");
            int jlen2 = 0;
            const unsigned char *jp = slot_ptr(ic, 0, &jlen2);
            check(jlen2 == (int)jn + 1 && jp[0] == 0xFF && jp[1] == 0xD8,
                  "slot 0 = JPEG bytes", NULL);
            int allslots = 1;
            for (int s = 1; s < 30; s++) {
                int sl = 0; slot_ptr(ic, s, &sl);
                if (sl != 0) allslots = 0;
            }
            check(allslots, "slots 1-29 present but empty (&&-chain)", NULL);
        }
    }

    printf("\nRESULT: %d passed, %d failed\n", checks_passed, checks_failed);
    free(body);
    return (checks_failed == 0) ? 0 : 1;
}
