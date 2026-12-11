#pragma once
#include <stdint.h>

/* AMG 格式常量 —— 各模块共用 */
#define AMG_MAX_TRACKS 99   /* 红皮书音频 CD 最多 99 轨 */
/*
 * 容量按实测校准（2026-12-03，tests/test_arena_demand.c 二分实测最小 scratch）：
 *   99 轨 × 32 字符曲名 → 115 KB；99 轨 × 63 字符（MAX_TRACK_LEN 上限）→ 157 KB
 *   12 轨 × 32 字符 → 14 KB；1 轨 → 1.5 KB
 * emitContainer 的复制语义让轨道数据在 轨道容器→trackList→group→field15→album
 * 五层各存一份，所以 scratch 必须容纳峰值。取 192 KB 是给 157 KB 最坏值留 22%
 * 余量；原来取 256 KB 是早期估算偏大，属于白占 .bss（vsh 侧内存本就紧张）。
 */
#define AMG_MIN_SCRATCH_SIZE (32 * 1024)
#define AMG_RECOMMENDED_BUF_SIZE (16 * 1024)
/* 图像响应构建直接写入输出缓冲，不再使用 scratch；常量保留给调用方传参 */
#define AMG_IMAGE_SCRATCH_SIZE (4 * 1024)
#define AMG_IMAGE_BUF_SIZE (192 * 1024)

/* AMG 应答的 HTTP 头上限（Content-Length 最多 5 位数，128 字节足够）。
 * 原先定义在 formatter.h，随 formatter 一起移除后挪到这里——它本来就是
 * 响应格式的一部分，只是被 HTTP 报文包装函数用过。 */
#define AMG_HTTP_HEADER_MAX 128

/*
 * 槽位填充的三段式开关，默认都关 = 严格按 upstream simple-cd-info 真机验证过的形态。
 *
 * AMG_ENABLE_COVER（默认 0）—— 第二阶段
 *   1 = 让 mbid 生效，填图像引用槽 10/16/17/24，触发 XMB 二次 BIN 取图。
 *   这条链路（容器槽 + 图像应答）至今零真机，必须在文字信息确认可识别后再开。
 *
 * AMG_ENABLE_EXTRA_SLOTS（默认 0）—— 第三阶段
 *   1 = 槽 22 发 "YYYY-MM-DD"、槽 23 发 u32 总时长。
 *   逆向只确证到"22 是字符串槽、23 是裸字节槽"（docs/AMG_RECORD_FORMAT.md），
 *   下游消费者始终没定位，显示效果零证据，所以放在最后试。
 *
 * 关着的时候：槽 22 发"存在但空串"、槽 23 发 u32 值 1、10/16/17/24 全缺，
 * 与 upstream 的 514 字节形态逐字节一致。
 *
 * 三条硬边界（见 §7）：字符串槽可发文本；裸槽只能发小整数或容器；
 * count 必须是 30，"空串"与"缺席"不是一回事。
 *
 * 打开方式：make AMG_ENABLE_COVER=1 / make AMG_ENABLE_EXTRA_SLOTS=1
 */
#ifndef AMG_ENABLE_COVER
#define AMG_ENABLE_COVER 0
#endif
#ifndef AMG_ENABLE_EXTRA_SLOTS
#define AMG_ENABLE_EXTRA_SLOTS 0
#endif

/* 从纯文本的专辑/轨道元数据构建 AMG "get track info" 响应体。
 * 字节格式即固件 x3_amgsdk 解码器所期望的格式；纯字节构建、无平台依赖，
 * 因此也能在宿主机上编译运行用于验证。
 */

typedef struct {
    const char *title;      /* 曲名，显示在 XMB 音乐列 */
    const char *artist;     /* 曲级艺术家（合辑用）；NULL = 用专辑艺术家 */
    int         duration;   /* 轨道时长秒数；<=0 则槽位 3 缺省 */
} AmgTrack;

typedef struct {
    const char     *albumTitle;
    const char     *albumArtist;
    const char     *albumGenre;   /* CDDB 记录里常缺；缺时发空 */
    const AmgTrack *tracks;
    int             trackCount;
    const char     *releaseDate;  /* 专辑槽位 22 的 "YYYY-MM-DD"；NULL/空 = 缺省 */
    int             totalDuration; /* 专辑槽位 23 的总时长（秒）；<=0 = 缺省 */
    int             discCount;     /* 套装碟数（槽 11）；0 = 未知 → 回退 1 */
    int             discNumber;    /* 当前碟号（field15 组前半）；0 = 未知 → 回退 1 */
    /*
     * 封面引用开关（>0 时填充槽位 10/16/17/24）。
     * IDA 逆向（x3_amgsdk sub_2D0C）：这四个槽是"图像引用"容器，每项
     * 解码为 {ID 字节串, 类型字节串}；XMB 拿到后会向 dmr.allmusic.com 发
     * BIN 图像请求（请求头 +0x2F=ID +0x31=类型）。0 = 全部留空，行为与
     * 旧版本一致（上游 simple-cd-info 已验证该留空行为安全）。
     */
    int             coverRefId;
} AmgAlbum;

/* 构建响应体（'A' 专辑记录：tag + 4 字节小端长度 + 专辑容器）写入
 * out[0..outCap)。scratch[0..scratchCap) 是嵌套容器的工作区
 * （需比输出大几 KB）。
 * 返回响应体长度，放不下返回 -1。
 */
int buildAmgResponse(const AmgAlbum *album, unsigned char *scratch, int scratchCap,
                     unsigned char *out, int outCap);

/*
 * 构建 AMG 图像响应（XMB 二次取图请求的应答）。
 * 结构 = 'A' 分节头 + 一条完整的 30 槽位专辑记录（144 字节布局），
 * 槽位 0 就是 JPEG 原始字节（固件 sub_40DC 用同一个解析器复原图像记录，
 * sub_B80 的输出数组取记录 +0 即图像数据指针）。
 * jpeg[jpeg_len] 之外必须再有一个 0x00（解码器按 length-1 复制并要求 NUL
 * 在场，与所有字符串槽位一致）。
 * scratch/scratchCap 已不再使用（构建过程直接写入 out），仅为接口兼容保留。
 * 返回响应体长度，放不下返回 -1。
 */
int buildAmgImageResponse(const unsigned char *jpeg, int jpeg_len,
                          unsigned char *scratch, int scratchCap,
                          unsigned char *out, int outCap);

/*
 * 只构建图像响应的 130 字节头（'A' 分节头 + 30 槽记录头/偏移表），
 * 图像数据由调用方随后直接发送（JPEG 之后必须紧跟那个 0x00）。
 * 让内存紧张的真机不必为整张 JPEG 再留一块应答缓冲。
 * 返回 130；jpeg_len<=0 返回 -1。out 至少 130 字节。
 */
#define AMG_IMAGE_HEADER_SIZE (5 + 1 + 31 * 4)
int buildAmgImageHeader(int jpeg_len, unsigned char *out, int outCap);
