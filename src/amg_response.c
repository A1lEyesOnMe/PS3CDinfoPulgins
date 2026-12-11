#ifndef HOST_TEST
#include "official_compat.h"
#endif
#include <string.h>
#include <stdint.h>
#include "amg_response.h"

/* 整个构建过程自底向上在调用方提供的 scratch 内存区（arena）中完成，
 * 字段以 (指针, 长度) 对表示；容器会把子字段的字节复制到 arena 的新块里。
 * arena 上只有一个 failed 标志：任何一处溢出都会置位，最终统一返回 -1，
 * 而不是返回一个构建了一半的残缺响应。
 *
 * 注：MAX_TRACKS 统一定义为 amg_response.h 里的 AMG_MAX_TRACKS，
 * 以保证各模块间一致。
 */

/* 各槽位对应的 XMB 显示位置来自上游项目 simple-cd-info（mohasi）的真机
 * 实测：给每个候选槽位写入各自的标记字符串，再从屏幕上读回。本项目尚未
 * 真机测试，这些结论继承自该实测成果：
 *    album 1 -> "Album"   album 4 -> "Artist"（碟图标）   album 9 -> "Genre"
 *    album 11 -> 套装唱片数
 *    track 1 -> "Track"   track 6 子串 2 -> "Artist"（曲目各界面）
 * 其余槽位一概不显示。改动前必须知道两件事：
 * 1. 槽位发空字符串时，XMB 会保留屏幕上已有的内容——所以一个空白可能
 *    是旧值残留，而不是这个槽位没填。
 * 2. 完全留空的槽位（10, 13, 14, 16, 17, 18, 21, 24, 25）一旦写入字符串
 *    会让主机硬锁机——用其中两个不同槽位各试过一次，全都锁死。它们根本
 *    不是文本槽位。
 */

typedef struct { const unsigned char *data; int length; } Field;
typedef struct { unsigned char *buf; int cap, used, failed; } Arena;

static unsigned char *reserveArena(Arena *a, int n)
{
    if (a->failed || a->used + n > a->cap) { a->failed = 1; return 0; }
    unsigned char *p = a->buf + a->used;
    a->used += n;
    return p;
}

static void putLe16(unsigned char *p, uint16_t v)
{
    p[0] = v & 0xFF;
    p[1] = (v >> 8) & 0xFF;
}

static void putLe32(unsigned char *p, uint32_t v)
{
    p[0] = v & 0xFF;
    p[1] = (v >> 8) & 0xFF;
    p[2] = (v >> 16) & 0xFF;
    p[3] = (v >> 24) & 0xFF;
}

static Field emitEmpty(void)
{
    Field f = { 0, 0 };
    return f;
}

/* ASCII 字符串字段，NUL 结尾（解码器复制 length-1 个字节，因此结尾的
 * NUL 必须在场）。
 */
static Field emitStr(Arena *a, const char *s)
{
    int n = (int)strlen(s) + 1;
    unsigned char *p = reserveArena(a, n);
    if (!p) return emitEmpty();
    memcpy(p, s, (size_t)n);
    Field f = { p, n };
    return f;
}

static Field emitI16(Arena *a, uint16_t v)
{
    unsigned char *p = reserveArena(a, 2);
    if (!p) return emitEmpty();
    putLe16(p, v);
    Field f = { p, 2 };
    return f;
}

/*
 * 32 位整数槽。槽 23 在 upstream（唯一真机跑通的实现）里发的是 emitI32，
 * 本项目原先发 emitI16：宽度差一半，若固件按 u32 读就会吃掉后面 2 字节——
 * 槽 24 缺席时那 2 字节恰好是 0（侥幸正确），一旦槽 24 被填成图像容器，
 * 总时长会被读成 65536+X。宽度跟上游对齐，值仍可携带总时长。
 */
static Field emitI32(Arena *a, uint32_t v)
{
    unsigned char *p = reserveArena(a, 4);
    if (!p) return emitEmpty();
    putLe32(p, v);
    Field f = { p, 4 };
    return f;
}

/* 容器布局 = [1 字节字段数 N][ (N+1) 个小端 u32 偏移 ][ 字段数据 ]；
 * 字段 i 占据从容器起点算起的 [offset[i] .. offset[i+1]) 字节。
 */
static Field emitContainer(Arena *a, const Field *fields, int n)
{
    /* 字段数必须非负：下面 putLe32(out + 1, ...) 无条件写 4 字节，
     * 若 n < 0 会得到 header = 1 的"容器"，实际写入越过预留的 1 字节，
     * 覆盖 arena 里后续内容，还会在响应里留下一个谎报的字段数。
     * 这里统一夹紧，调用方不必重复判断。 */
    if (n < 0) n = 0;

    int header = 1 + (n + 1) * 4;
    int dataLen = 0;
    for (int i = 0; i < n; i++) dataLen += fields[i].length;
    int total = header + dataLen;

    unsigned char *out = reserveArena(a, total);
    if (!out) return emitEmpty();

    out[0] = (unsigned char)n;
    int off = header;
    putLe32(out + 1, (uint32_t)off);                              /* 偏移[0] */
    for (int i = 0; i < n; i++) {
        off += fields[i].length;
        putLe32(out + 1 + (i + 1) * 4, (uint32_t)off);
    }

    int w = header;
    for (int i = 0; i < n; i++) {
        memcpy(out + w, fields[i].data, (size_t)fields[i].length);
        w += fields[i].length;
    }

    Field f = { out, total };
    return f;
}

/* 一条 17 字段的轨道记录。字段 1 是曲名，显示为 "Track"。
 * 字段 3 是轨道时长（u16 秒，未知时缺省），显示在曲目列表里。
 * 字段 6 是一个容器，解码器按 4 个子字符串读——它们是四个不同的东西而不是
 * 四份拷贝：第 2 个是本轨道自己的艺术家，专辑级艺术家缺席时 XMB 显示的
 * "Artist" 就是它。第 1 个照旧放曲名；最后两个用途未知，发空。
 * 字段 15 和 16 必须以 int16 存在，否则轨道解码器（固件 0x5FC4 处）拒绝
 * 整张专辑 -> 它们不携带显示数据，所以填 0。
 */
static Field emitTrack(Arena *a, const char *title, const char *artist, int duration)
{
    Field parts[4] = { emitStr(a, title), emitStr(a, artist),
                       emitStr(a, ""),    emitStr(a, "") };
    Field partsObject = emitContainer(a, parts, 4);
    Field partsList   = emitContainer(a, &partsObject, 1);

    Field fields[17];
    memset(fields, 0, sizeof fields);   /* 全零 Field 等价于 emitEmpty() */
    fields[1]  = emitStr(a, title);
    if (duration > 0)
        fields[3] = emitI16(a, (uint16_t)((duration > 65535) ? 65535 : duration));
    fields[6]  = partsList;
    fields[15] = emitI16(a, 0);
    fields[16] = emitI16(a, 0);
    return emitContainer(a, fields, 17);
}

/* 封面图像引用：按 IDA 逆向出的固件结构（x3_amgsdk sub_2D0C 槽位 10/16/17/24）
 * 构建——每个槽是一个容器（条目数 = 项数），每项又是一个容器（两个子槽）：
 *   子槽 0 = 图像集 ID 字节串（XMB 转成整数填进 BIN 请求头 +0x2F）
 *   子槽 1 = 类型码字节串（BIN 请求头 +0x31）
 * ID/类型的数值只影响 XMB 发出的二次请求参数，由 hook 侧统一应答，
 * 这里填一组稳定的十进制占位值。
 */
static Field emitCoverRef(Arena *a)
{
    Field refFields[2] = { emitStr(a, "90001"), emitStr(a, "1") };
    Field refItem = emitContainer(a, refFields, 2);
    return emitContainer(a, &refItem, 1);
}

int buildAmgImageResponse(const unsigned char *jpeg, int jpeg_len,
                          unsigned char *scratch, int scratchCap,
                          unsigned char *out, int outCap)
{
    /*
     * 图像记录复用专辑记录解析器（固件 sub_40DC：条目数须 > 0x18），
     * 30 个槽位必须全部在场（&& 短路链缺槽即断），只有槽位 0 携带数据：
     * JPEG 原始字节（AMG "字符串"槽实为任意二进制，解码器 memcpy+NUL）。
     *
     * 直接按容器布局写入 out，不经过 arena：若把整张 JPEG 复制进
     * scratch，4KB 的 AMG_IMAGE_SCRATCH_SIZE 装不下真机 15~80KB 的封面，
     * 图像响应会恒构建失败。scratch 参数仅为不改变调用方签名而保留。
     */
    const int data = jpeg_len + 1;             /* JPEG + 结尾 NUL */
    const int total = AMG_IMAGE_HEADER_SIZE - 5 + data;

    (void)scratch;
    (void)scratchCap;

    if (!jpeg || jpeg_len <= 0 || jpeg[jpeg_len] != 0x00) return -1;
    if (5 + total > outCap) return -1;
    if (buildAmgImageHeader(jpeg_len, out, outCap) != AMG_IMAGE_HEADER_SIZE) return -1;
    memcpy(out + AMG_IMAGE_HEADER_SIZE, jpeg, (size_t)data);
    return 5 + total;
}

int buildAmgImageHeader(int jpeg_len, unsigned char *out, int outCap)
{
    const int fields = 30;
    const int header = 1 + (fields + 1) * 4;
    const int data = jpeg_len + 1;
    const int total = header + data;
    unsigned char *record;

    if (!out || jpeg_len <= 0 || outCap < AMG_IMAGE_HEADER_SIZE) return -1;

    out[0] = 'A';
    putLe32(out + 1, (uint32_t)total);

    record = out + 5;
    record[0] = (unsigned char)fields;
    putLe32(record + 1, (uint32_t)header);              /* 偏移[0] */
    for (int i = 1; i <= fields; i++)                   /* 偏移[1..30] */
        putLe32(record + 1 + i * 4, (uint32_t)(header + data));
    return AMG_IMAGE_HEADER_SIZE;
}

int buildAmgResponse(const AmgAlbum *album, unsigned char *scratch,
                     int scratchCap, unsigned char *out, int outCap)
{
    Arena a = { scratch, scratchCap, 0, 0 };

    int trackCount = album->trackCount;
    if (trackCount > AMG_MAX_TRACKS) trackCount = AMG_MAX_TRACKS;
    if (trackCount < 0) trackCount = 0;
    /* 契约补口：trackCount > 0 但 tracks 为 NULL 时原本直接解引用，实测 SIGSEGV。
     * 空专辑按 0 轨处理，比让调用方自己去判更不容易踩到。 */
    if (trackCount > 0 && !album->tracks) trackCount = 0;

    const char *albumArtist = album->albumArtist ? album->albumArtist : "";
    const char *albumTitle  = album->albumTitle  ? album->albumTitle  : "";
    const char *albumGenre  = album->albumGenre  ? album->albumGenre  : "";

    /* 字段 15 = 一个组记录，包住轨道数组外加两个数字。
     * 第一个是本碟在套装中的碟号，显示为 XMB "Disc Number" 的前半；
     * 从 MusicBrainz media[].position 取（disc_number），未知时回退 1。
     * 第二个没有在任何界面显示过，而且两者都不决定轨道列表大小——
     * 列表自带计数——以前在这里填轨道数只会让 XMB 把碟显示成 "30 of 30"。
     */
    Field trackFields[AMG_MAX_TRACKS];
    for (int i = 0; i < trackCount; i++)
        trackFields[i] = emitTrack(&a, album->tracks[i].title,
                                   (album->tracks[i].artist && album->tracks[i].artist[0])
                                       ? album->tracks[i].artist : albumArtist,
                                   album->tracks[i].duration);
    Field trackList   = emitContainer(&a, trackFields, trackCount);
    uint16_t disc_no = (album->discNumber > 0 && album->discNumber < 65536)
                           ? (uint16_t)album->discNumber : 1;
    Field groupFields[3] = { trackList, emitI16(&a, disc_no),
                             emitI16(&a, (uint16_t)((album->totalDuration > 0 && album->totalDuration < 65535)
                                                        ? album->totalDuration : trackCount)) };
    Field group       = emitContainer(&a, groupFields, 3);
    Field field15     = emitContainer(&a, &group, 1);

    /* album = 30 字段容器。present-but-empty 的字符串槽位带一个孤立 NUL；
     * 未使用的列表/数组槽位则真正空缺；int16 槽位（28/29）是结构性的，
     * 29 > 6 才会进入曲目视图。XMB 显示的槽位是 1（Album）、4（Artist）、
     * 9（Genre）和 11（套装碟数）。槽位 0 是开关而不是值：它的内容从不
     * 显示，但填上它会让曲目界面整张碟取槽位 4 的艺术家，留空则各曲目取
     * 自己的艺术家。我们留空，合辑才能每轨显示正确的艺术家。
     * 碟图标本身仍读槽位 4——两层同时生效。
     */
    Field af[30];
    memset(af, 0, sizeof af);   /* 全零 Field 等价于 emitEmpty() */
    static const int nulSlots[] = { 0, 2, 3, 5, 8, 12, 19, 20, 22, 26, 27 };
    for (unsigned k = 0; k < sizeof nulSlots / sizeof nulSlots[0]; k++)
        af[nulSlots[k]] = emitStr(&a, "");
    af[1]  = emitStr(&a, albumTitle);
    af[4]  = emitStr(&a, albumArtist);
    af[6]  = emitI16(&a, (uint16_t)trackCount);
    af[7]  = emitI16(&a, 1);
    af[9]  = emitStr(&a, albumGenre);
    /* 槽 11 = 套装碟数（"Disc Number" 后半），从 MB media[] 长度取；
     * 未知时回退 1（与 upstream 硬编码行为一致）。 */
    af[11] = emitI16(&a, (album->discCount > 0 && album->discCount < 65536)
                            ? (uint16_t)album->discCount : 1);
    af[15] = field15;
    /* 槽位 22：发行日期。逆向实证（docs/AMG_RECORD_FORMAT.md）：22 与 1/4/9 同为
     * **字符串槽**（sub_9EBC → sub_9DAC 拷成 NUL 副本），日期串与空串在格式上都合法。
     * 但"按 0/5/8 解析年/月/日"的消费者没定位，显示效果零证据，所以默认只发空串
     * （与 upstream 逐字节一致，它把 22 也放在 nulSlots）；第三阶段才开日期。
     */
#if AMG_ENABLE_EXTRA_SLOTS
    if (album->releaseDate && album->releaseDate[0])
        af[22] = emitStr(&a, album->releaseDate);
#endif
    /* 槽位 23：同样是裸字节槽（sub_95CC 只给 ptr/len），解码器不约束宽度，
     * u16/u32 语法都合法。upstream 恒发 u32 = 1，默认照抄；第三阶段才换总时长。 */
#if AMG_ENABLE_EXTRA_SLOTS
    af[23] = emitI32(&a, (album->totalDuration > 0 && album->totalDuration < 65536)
                            ? (uint32_t)album->totalDuration : 1u);
#else
    af[23] = emitI32(&a, 1u);
#endif
    af[28] = emitI16(&a, 0);
    af[29] = emitI16(&a, 7);

    /* 槽位 10/16/17/24：封面图像引用（固件容器槽，勿填文本——上游实测
     * 填入文本会锁机）。coverRefId > 0 时填充，触发 XMB 二次 BIN 取图请求。 */
    if (album->coverRefId > 0) {
        Field coverRef = emitCoverRef(&a);
        af[10] = coverRef;
        af[16] = coverRef;
        af[17] = coverRef;
        af[24] = coverRef;
    }

    Field albumContainer = emitContainer(&a, af, 30);

    if (a.failed) return -1;

    int body = 5 + albumContainer.length;
    if (body > outCap) return -1;
    out[0] = 'A';
    putLe32(out + 1, (uint32_t)albumContainer.length);
    memcpy(out + 5, albumContainer.data, (size_t)albumContainer.length);
    return body;
}
