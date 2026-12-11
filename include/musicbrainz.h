#pragma once
#include <stdint.h>
#include "amg_response.h"

/* MAX_TRACKS 沿用 amg_response.h 的 AMG_MAX_TRACKS；toc_reader.h 可能已定义 */
#ifndef MAX_TRACKS
#define MAX_TRACKS    AMG_MAX_TRACKS
#endif
#define MAX_STR_LEN   128
#define MAX_TRACK_LEN 64
#define CACHE_SIZE    8

/* 存储一张CD的完整字段 */
typedef struct {
    char     artist[MAX_STR_LEN];
    char     album[MAX_STR_LEN];
    char     genre[MAX_STR_LEN];      /* 流派，MusicBrainz可获取 */
    char     tracks[MAX_TRACKS][MAX_TRACK_LEN];
    char     release_date[16];        /* "YYYY-MM-DD"（AMG槽位22要求完整格式），无则空 */
    char     mbid[40];                /* release UUID，封面下载用；无则空 */
    char     rgid[40];                /* release-group UUID，封面优先用它（
                                       * 跨地区统一的标准封面，避免取到带
                                       * 日文侧标/贴纸的压盘版）；无则空 */
    uint16_t durations[MAX_TRACKS];   /* 每轨时长秒数（AMG track槽位3），0=未知 */
    uint16_t total_duration;          /* 专辑总秒数（AMG槽位23），0=未知 */
    uint8_t  disc_count;              /* 套装碟数（AMG专辑槽11）；0=未知→回退1 */
    uint8_t  disc_number;             /* 当前碟号（AMG track槽"Disc Number"前半）；0=未知→回退1 */
    uint8_t  track_count;
    uint32_t discid;
    uint8_t  valid;  /* 0=空槽 1=有效数据 */
} CDInfo;

/*
 * 初始化缓存，清空所有槽位
 * 在 main.c 的 plugin_worker 里调用一次（早于任何查询）
 */
void mb_cache_init(void);

/*
 * 查缓存，找到返回指针，未命中返回NULL
 */
CDInfo *mb_cache_get(uint32_t discid);

/*
 * 写入缓存，LRU淘汰最久未用的槽位
 */
void mb_cache_put(uint32_t discid, const CDInfo *info);

/*
 * 当前有效缓存槽数（诊断快照用）
 */
int mb_cache_count(void);

/*
 * 通过disc ID查询MusicBrainz API
 * 成功把结果写入out并返回0，失败返回-1
 * discid_str: CDDB discid 或其他可用占位符字符串
 * toc_query: 可选的TOC字符串，例如 "1+13+200000+150+15000+..."
 */
/*
 * 通过 disc ID 查询 MusicBrainz API。
 * discid_str: FreeDB 格式 id（8 位 hex），仅作内部缓存 key，不发给 API。
 * toc_query:  可选的 TOC 串（"1+13+leadout+..."），优先走 fuzzy TOC 查询。
 * mb_discid: 可选的 MusicBrainz DiscID（28 字符，toc_mb_discid() 生成）。
 *            当 toc_query 为空时用 /ws/2/discid/<mb_discid> 查询；
 *            传 NULL 则回退用 discid_str（兼容旧调用，但 API 会报 Invalid discid）。
 * 成功把结果写入 out 并返回 0，失败返回 -1。
 */
int mb_query(const char *discid_str, const char *toc_query, CDInfo *out,
             const char *mb_discid);

/*
 * 将CDInfo转换为AmgAlbum格式，用于构建AMG二进制响应
 * 转换后的指针指向CDInfo内部的缓冲区，不需要额外内存
 */
void cdinfo_to_amg_album(const CDInfo *info, AmgAlbum *album, AmgTrack *tracks);

/*
 * 获取专辑封面，链式回退：
 *   1) CAA /release-group/<rgid>/front-250 —— 整张专辑代表封面，跨地区
 *      统一（无侧标/贴纸）
 *   2) CAA /release/<mbid>/front-250 —— 老路径回退
 *   3) iTunes Search API（artist+album 搜索，mzstatic CDN；无需 key）
 * CAA 两源都 307 到 archive.org，国内网络常不可达。
 * 成功返回 0，JPEG 数据写入 buf（带 NUL 尾），长度写入 *out_len；
 * 两个源都失败返回 -1。
 */
int mb_fetch_cover(const CDInfo *info, unsigned char *buf, int cap, int *out_len);
/* r37：封面链失败诊断——最后处理的那一跳、以及该跳的 HTTP 状态码
 * （负值 = TLS/传输层失败，常见于套件不匹配）。 */
int mb_cover_last_status(void);
/* r41：是哪个源、哪一步失败的（CAA 用 hop 表达，iTunes 没有 hop 概念）。 */
const char *mb_cover_last_where(void);

