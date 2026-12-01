#pragma once
#include <stdint.h>

/* AMG 格式常量 —— 各模块共用 */
#define AMG_MAX_TRACKS 99   /* 红皮书音频 CD 最多 99 轨 */
#define AMG_MIN_BUF_SIZE 256
/*
 * 容量按最坏情况实测校准（99 轨 × 63 字符曲名 + 127 字符曲目艺术家 +
 * 封面引用）：输出 ≈ 37KB，scratch 峰值 ≈ 254KB —— 原因是 emitContainer
 * 的复制语义：轨道数据在 轨道容器→trackList→group→field15→album 中
 * 每层完整复制一份，共 5 份。scratch 必须容纳峰值；160KB 在长名称下
 * 会构建失败并回退 CDDB 文本，故取 256KB。
 */
#define AMG_MIN_SCRATCH_SIZE (256 * 1024)
#define AMG_RECOMMENDED_BUF_SIZE (48 * 1024)
/* 图像响应构建直接写入输出缓冲，不再使用 scratch；常量保留给调用方传参 */
#define AMG_IMAGE_SCRATCH_SIZE (4 * 1024)
#define AMG_IMAGE_BUF_SIZE (192 * 1024)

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
