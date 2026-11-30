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
    uint16_t durations[MAX_TRACKS];   /* 每轨时长秒数（AMG track槽位3），0=未知 */
    uint16_t total_duration;          /* 专辑总秒数（AMG槽位23），0=未知 */
    uint8_t  track_count;
    uint32_t discid;
    uint8_t  valid;  /* 0=空槽 1=有效数据 */
} CDInfo;

/*
 * 初始化缓存，清空所有槽位
 * 在 main.c 的 prx_start 里调用一次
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
 * 通过disc ID查询MusicBrainz API
 * 成功把结果写入out并返回0，失败返回-1
 * discid_str: CDDB discid 或其他可用占位符字符串
 * toc_query: 可选的TOC字符串，例如 "1+13+200000+150+15000+..."
 */
int mb_query(const char *discid_str, const char *toc_query, CDInfo *out);

/*
 * 将CDInfo转换为AmgAlbum格式，用于构建AMG二进制响应
 * 转换后的指针指向CDInfo内部的缓冲区，不需要额外内存
 */
void cdinfo_to_amg_album(const CDInfo *info, AmgAlbum *album, AmgTrack *tracks);

/*
 * 从 Cover Art Archive 下载专辑封面到内存。
 * https://coverartarchive.org/release/<mbid>/front-250 （自动跟随一次重定向）
 * 成功返回 JPEG 字节数写入 *out_len，buf 返回 JPEG 数据；失败返回 -1。
 * 走 HTTP 时（重定向到 archive.org 的 http 地址）同样支持。
 */
int mb_fetch_cover(const char *mbid, unsigned char *buf, int cap, int *out_len);
