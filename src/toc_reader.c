#ifndef HOST_TEST
#include "official_compat.h"
#endif
#include <stdint.h>
#include <string.h>
#include <stdio.h>

#ifndef HOST_TEST
       /* lv2syscallN / return_to_user_prog */



#endif

#include "toc_reader.h"
#include "safe_fmt.h"   /* 真机实证：本文件 snprintf 在 serve 线程死锁，见头注 */

/*
 * 宿主机测试（-DHOST_TEST）只编译纯逻辑部分（toc_format_query /
 * toc_calc_discid），不依赖 LV2 syscall 与 ATAPI；toc_read 仅真机可用。
 */
#ifndef HOST_TEST

/*
 * lv2syscall 宏使用 GNU 的 asm 拼写；本项目以严格 C99
 * 编译，因此在展开这些宏时将它映射到同义的 __asm__。
 */
#if defined(__STRICT_ANSI__)
#define asm __asm__
#define TOC_READER_UNDEFINE_ASM
#endif

/* PS3 GameOS 中的物理 Blu-ray/DVD/CD 光驱。 */
#define BDVD_DEVICE_ID UINT64_C(0x101000000000006)

/* MMC READ TOC/PMA/ATIP 命令及 LV2 ATAPI 传输参数。 */
#define ATAPI_READ_TOC              0x43
#define ATAPI_COMMAND_PACKET_LENGTH 12
#define ATAPI_PIO_DATA_IN           1
#define ATAPI_DIRECTION_READ        1
#define LV2_STORAGE_ATAPI_COMMAND   1

/*
 * 格式 0 的 TOC 最多包含 99 条轨道和一个 lead-out 描述符：
 * 4 字节响应头 + 100 个 8 字节描述符。
 */
#define TOC_HEADER_SIZE     4
#define TOC_DESCRIPTOR_SIZE 8
#define TOC_RESPONSE_SIZE \
    (TOC_HEADER_SIZE + (MAX_TRACKS + 1) * TOC_DESCRIPTOR_SIZE)
#define TOC_LEADOUT_TRACK 0xAA

/*
 * sys_storage_send_device_command() 的 ATAPI 命令块。
 * 该布局由 PS3 LV2 storage 接口定义，不能改变字段顺序或对齐。
 */
typedef struct {
    uint8_t  packet[32];
    uint32_t packet_length;
    uint32_t blocks;
    uint32_t block_size;
    uint32_t protocol;
    uint32_t direction;
    uint32_t unknown;
} __attribute__((packed)) Lv2AtapiCommand;

/*
 * 真机实证（2026-12-06）：两参调用返回 0x8001000D（NOT_YET_AVAILABLE）——
 * fd 其实被当成了第二个参数（mode），真正的 fd 指针位置是垃圾。
 * LV2 syscall 600 的真实原型（PS3HEN lv2/storage.h 注释
 * `storage_open(0x101000000000006, 0, &device_handle, 0); // dev_bdvd`、
 * IRISMAN rawseciso storage.h、Cobra 反编译三方一致）：
 *   sys_storage_open(device_id, mode=0, *fd, flags=0)
 */
static s32 storage_open(uint64_t device_id, s32 *fd) {
    lv2syscall4(SYSCALL_STORAGE_OPEN, device_id,
                (u64)0, (u64)(uintptr_t)fd, (u64)0);
    return_to_user_prog(s32);
}

static s32 storage_close(s32 fd) {
    lv2syscall1(SYSCALL_STORAGE_CLOSE, fd);
    return_to_user_prog(s32);
}

static s32 storage_send_atapi(s32 fd, Lv2AtapiCommand *command,
                              void *buffer) {
    uint64_t tag = 0;
    uint64_t transfer_size;

    transfer_size = (uint64_t)command->blocks * command->block_size;

    lv2syscall7(SYSCALL_STORAGE_SEND_DEVICE_COMMAND,
                (u64)(u32)fd,
                LV2_STORAGE_ATAPI_COMMAND,
                (u64)(uintptr_t)command,
                sizeof(*command),
                (u64)(uintptr_t)buffer,
                transfer_size,
                (u64)(uintptr_t)&tag);
    return_to_user_prog(s32);
}

#ifdef TOC_READER_UNDEFINE_ASM
#undef asm
#undef TOC_READER_UNDEFINE_ASM
#endif

static uint32_t msf_to_frames(uint8_t minute, uint8_t second,
                              uint8_t frame) {
    return ((uint32_t)minute * 60U + (uint32_t)second) * 75U
         + (uint32_t)frame;
}

/*
 * 解析 MMC 格式 0、MSF 地址形式的 READ TOC 响应。
 *
 * 响应头：
 *   [0..1] 数据长度（不含这两个字节）
 *   [2]    第一轨编号
 *   [3]    最后一轨编号
 *
 * 每个 8 字节描述符：
 *   [2]    轨道编号（0xAA 表示 lead-out）
 *   [5..7] 分 / 秒 / 帧（MSF 地址）
 */
static int parse_toc_response(const uint8_t *response, size_t response_size,
                              CdromToc *toc) {
    CdromToc parsed;
    uint8_t found[MAX_TRACKS + 1];
    uint16_t data_length;
    size_t total_length;
    size_t descriptor_count;
    int leadout_found = 0;

    if (!response || !toc || response_size < TOC_HEADER_SIZE) return -1;

    data_length = ((uint16_t)response[0] << 8) | response[1];
    total_length = (size_t)data_length + 2U;
    if (total_length < TOC_HEADER_SIZE || total_length > response_size) {
        return -1;
    }
    if ((total_length - TOC_HEADER_SIZE) % TOC_DESCRIPTOR_SIZE != 0) {
        return -1;
    }

    memset(&parsed, 0, sizeof(parsed));
    memset(found, 0, sizeof(found));

    parsed.first_track = response[2];
    parsed.last_track = response[3];
    if (parsed.first_track == 0 ||
        parsed.first_track > parsed.last_track ||
        parsed.last_track > MAX_TRACKS) {
        return -1;
    }

    descriptor_count = (total_length - TOC_HEADER_SIZE) /
                       TOC_DESCRIPTOR_SIZE;
    for (size_t i = 0; i < descriptor_count; i++) {
        const uint8_t *descriptor =
            response + TOC_HEADER_SIZE + i * TOC_DESCRIPTOR_SIZE;
        uint8_t track_number = descriptor[2];
        uint8_t minute = descriptor[5];
        uint8_t second = descriptor[6];
        uint8_t frame = descriptor[7];
        uint32_t offset;

        if (second >= 60 || frame >= 75) return -1;
        offset = msf_to_frames(minute, second, frame);

        if (track_number == TOC_LEADOUT_TRACK) {
            parsed.leadout = offset;
            leadout_found = 1;
        } else if (track_number >= parsed.first_track &&
                   track_number <= parsed.last_track) {
            parsed.tracks[track_number].minute = minute;
            parsed.tracks[track_number].second = second;
            parsed.tracks[track_number].frame = frame;
            parsed.tracks[track_number].offset = offset;
            found[track_number] = 1;
        }
    }

    if (!leadout_found) return -1;

    for (int track = parsed.first_track; track <= parsed.last_track; track++) {
        if (!found[track]) return -1;
        if (track > parsed.first_track &&
            parsed.tracks[track].offset <= parsed.tracks[track - 1].offset) {
            return -1;
        }
    }

    if (parsed.leadout <= parsed.tracks[parsed.last_track].offset) return -1;

    memcpy(toc, &parsed, sizeof(*toc));
    return 0;
}

/* 真机实证（2026-12-05 M4 轮）：插碟后 sdkrequest 已到达（补丁链路通），
 * 但 toc_read 笼统失败。本轮细分死点：分别记录 storage_open / ATAPI 命令 /
 * 解析三步的返回值。非 0 返回值就是 LV2 错误码（如 0x80010009 = 无碟）。 */
#ifndef HOST_TEST
#include "debug.h"
#endif

int toc_read(CdromToc *toc) {
    /*
     * LV2 的 storage/ATAPI 缓冲区使用 128 字节对齐，避免在不同固件上
     * 因 DMA 对齐要求导致命令失败。
     */
    /* static（第七轮栈审计）：本帧 2192B，且 toc_read 处在
     * handle_client→cache_refresh 深链上；只被 worker 单线程调用。
     * 128 字节对齐对 static 同样生效。 */
    static uint8_t response[TOC_RESPONSE_SIZE] __attribute__((aligned(128)));
    static Lv2AtapiCommand command __attribute__((aligned(128)));
    s32 fd = -1;
    s32 result;

    if (!toc) return -1;
    memset(toc, 0, sizeof(*toc));
    memset(response, 0, sizeof(response));
    memset(&command, 0, sizeof(command));

    result = storage_open(BDVD_DEVICE_ID, &fd);
    if (result != 0) {
        debug_log(DEBUG_LEVEL_ERROR, "toc_read: storage_open rc=0x%x",
                  (unsigned)result);
        return -1;
    }

    command.packet_length = ATAPI_COMMAND_PACKET_LENGTH;
    /*
     * LV2 把传输长度定义为 blocks * block_size。ATAPI 非扇区命令使用
     * 1 字节块，blocks 即返回缓冲区长度。
     */
    command.blocks = sizeof(response);
    command.block_size = 1;
    command.protocol = ATAPI_PIO_DATA_IN;
    command.direction = ATAPI_DIRECTION_READ;

    command.packet[0] = ATAPI_READ_TOC;
    command.packet[1] = 0x02; /* MSF=1，返回 minute/second/frame 地址。 */
    command.packet[2] = 0x00; /* Format 0：标准 TOC。 */
    command.packet[6] = 0x00; /* 从第一条可用轨道开始。 */
    command.packet[7] = (uint8_t)(sizeof(response) >> 8);
    command.packet[8] = (uint8_t)(sizeof(response) & 0xFF);

    result = storage_send_atapi(fd, &command, response);
    storage_close(fd);
    if (result != 0) {
        debug_log(DEBUG_LEVEL_ERROR, "toc_read: send_device_command rc=0x%x",
                  (unsigned)result);
        return -1;
    }

    result = parse_toc_response(response, sizeof(response), toc);
    if (result != 0) {
        debug_log(DEBUG_LEVEL_ERROR,
                  "toc_read: parse failed head=%02x %02x %02x %02x",
                  response[0], response[1], response[2], response[3]);
    }
    return result;
}

#endif /* !HOST_TEST */

int toc_format_query(const CdromToc *toc, char *out, size_t out_size) {
    int written;

    if (!toc || !out || out_size == 0) return -1;
    out[0] = '\0';

    if (toc->first_track == 0 ||
        toc->last_track < toc->first_track ||
        toc->last_track > MAX_TRACKS ||
        toc->leadout <= toc->tracks[toc->last_track].offset) {
        return -1;
    }

    written = safe_snprintf(out, out_size, "%u+%u+%u",
                       (unsigned int)toc->first_track,
                       (unsigned int)toc->last_track,
                       (unsigned int)toc->leadout);
    if (written < 0 || (size_t)written >= out_size) return -1;

    for (int track = toc->first_track; track <= toc->last_track; track++) {
        size_t remaining;
        int appended;

        if (track > toc->first_track &&
            toc->tracks[track].offset <= toc->tracks[track - 1].offset) {
            out[0] = '\0';
            return -1;
        }

        remaining = out_size - (size_t)written;
        appended = safe_snprintf(out + written, remaining, "+%u",
                            (unsigned int)toc->tracks[track].offset);
        if (appended < 0 || (size_t)appended >= remaining) {
            out[0] = '\0';
            return -1;
        }
        written += appended;
    }

    return written;
}

/* FreeDB校验和辅助函数 */
static uint32_t cddb_sum(uint32_t n) {
    uint32_t ret = 0;
    while (n > 0) {
        ret += n % 10;
        n   /= 10;
    }
    return ret;
}

/* 计算FreeDB disc ID */
uint32_t toc_calc_discid(const CdromToc *toc) {
    uint32_t checksum = 0;
    
    for (int i = toc->first_track; i <= toc->last_track; i++) {
        checksum += cddb_sum(toc->tracks[i].offset / 75);
    }
    
    uint32_t total_secs =
        toc->leadout / 75 - toc->tracks[toc->first_track].offset / 75;
    
    uint32_t track_count =
        (uint32_t)(toc->last_track - toc->first_track + 1);
    
    return ((checksum % 0xFF) << 24)
         | (total_secs        << 8)
         |  track_count;
}

/* 格式化为8位hex字符串 */
void toc_discid_str(const CdromToc *toc, char out[9]) {
    uint32_t id = toc_calc_discid(toc);
    safe_snprintf(out, 9, "%08x", id);
}

/* ------------------------------------------------------------------ */
/* MusicBrainz DiscID（对标 musicbrainz.org/doc/Disc_ID_Calculation）    */
/* ------------------------------------------------------------------ */

/*
 * 内置 mini SHA-1（RFC 3174）。自包含、零依赖，真机与 HOST_TEST 通用。
 * 不用 PolarSSL 的 sha1.h 是为了让这段纯逻辑在宿主机测试里也能跑——
 * musicbrainz.c 的 TLS 链在 HOST_TEST 下整条被裁掉，toc_reader 不能依赖它。
 */
typedef struct {
    uint32_t h[5];
    uint8_t  block[64];
    uint32_t used;
    uint64_t total;
} MiniSha1;

static uint32_t ms1_rol(uint32_t v, int n)
{
    return (v << n) | (v >> (32 - n));
}

static void ms1_transform(MiniSha1 *s, const uint8_t *p)
{
    uint32_t w[80];
    uint32_t a, b, c, d, e, t;
    int i;

    for (i = 0; i < 16; i++)
        w[i] = ((uint32_t)p[i*4] << 24) | ((uint32_t)p[i*4+1] << 16) |
               ((uint32_t)p[i*4+2] << 8) | (uint32_t)p[i*4+3];
    for (i = 16; i < 80; i++)
        w[i] = ms1_rol(w[i-3] ^ w[i-8] ^ w[i-14] ^ w[i-16], 1);

    a = s->h[0]; b = s->h[1]; c = s->h[2]; d = s->h[3]; e = s->h[4];
    for (i = 0; i < 80; i++) {
        uint32_t f;
        uint32_t k;
        if (i < 20)      { f = (b & c) | ((~b) & d);      k = 0x5A827999u; }
        else if (i < 40) { f = b ^ c ^ d;                 k = 0x6ED9EBA1u; }
        else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDCu; }
        else             { f = b ^ c ^ d;                 k = 0xCA62C1D6u; }
        t = ms1_rol(a, 5) + f + e + k + w[i];
        e = d; d = c; c = ms1_rol(b, 30); b = a; a = t;
    }
    s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d; s->h[4] += e;
}

static void ms1_init(MiniSha1 *s)
{
    s->h[0] = 0x67452301u; s->h[1] = 0xEFCDAB89u; s->h[2] = 0x98BADCFEu;
    s->h[3] = 0x10325476u; s->h[4] = 0xC3D2E1F0u;
    s->used = 0; s->total = 0;
}

static void ms1_update(MiniSha1 *s, const uint8_t *data, uint32_t len)
{
    s->total += len;
    while (len) {
        uint32_t n = 64 - s->used;
        if (n > len) n = len;
        memcpy(s->block + s->used, data, n);
        s->used += n; data += n; len -= n;
        if (s->used == 64) {
            ms1_transform(s, s->block);
            s->used = 0;
        }
    }
}

static void ms1_final(MiniSha1 *s, uint8_t digest[20])
{
    uint64_t bits = s->total * 8ULL;
    uint8_t  pad = 0x80u;
    uint8_t  tail[8];
    int i;

    ms1_update(s, &pad, 1);
    pad = 0;
    while (s->used != 56) ms1_update(s, &pad, 1);
    for (i = 0; i < 8; i++) tail[i] = (uint8_t)(bits >> (56 - 8*i));
    ms1_update(s, tail, 8);

    for (i = 0; i < 5; i++) {
        digest[i*4]   = (uint8_t)(s->h[i] >> 24);
        digest[i*4+1] = (uint8_t)(s->h[i] >> 16);
        digest[i*4+2] = (uint8_t)(s->h[i] >> 8);
        digest[i*4+3] = (uint8_t)(s->h[i]);
    }
}

/*
 * MusicBrainz 变体 Base64：标准字母表的 + / 换成 . _，且不使用 = padding，
 * 不足处用 '-' 补齐（libdiscid src/base64.c 的 rfc822_binary）。
 * 20 字节输入 → 恰好 28 字符输出，无 padding 字符出现。
 */
static void mb_base64(const uint8_t *src, int srclen, char *dst)
{
    static const char v[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._";
    int i, o = 0;
    int remaining = srclen;

    for (i = 0; remaining > 0; i += 3) {
        uint8_t b0 = src[i];
        uint8_t b1 = (remaining > 1) ? src[i+1] : 0;
        uint8_t b2 = (remaining > 2) ? src[i+2] : 0;

        dst[o++] = v[b0 >> 2];
        dst[o++] = v[((b0 << 4) + (b1 >> 4)) & 0x3f];
        dst[o++] = (remaining > 1) ? v[((b1 << 2) + (b2 >> 6)) & 0x3f] : '-';
        dst[o++] = (remaining > 2) ? v[b2 & 0x3f] : '-';

        remaining -= 3;
        if (remaining < 0) remaining = 0;
    }
    dst[o] = '\0';
}

/* 把 v 写成 width 位大写 hex ASCII（文档要求 %02X/%08X 的大写形式）。
 * 不用 safe_snprintf：它的 %x 只出小写，%X 在共享格式化器里未实现。 */
static void mb_hex_upper(char *dst, uint32_t v, int width)
{
    static const char U[] = "0123456789ABCDEF";
    char tmp[8];
    int n = 0;
    int i;

    do { tmp[n++] = U[v & 0xf]; v >>= 4; } while (n < width);
    for (i = 0; i < width; i++) dst[i] = (i < n) ? tmp[n - 1 - i] : '0';
    dst[width] = '\0';
}

int toc_mb_discid(const CdromToc *toc, char out[29])
{
    MiniSha1 sha;
    uint8_t digest[20];
    char hex[16];
    int i;

    if (!toc || !out) return -1;

    /* 文档算法：first(1B) + last(1B) + 100 个 4B 帧偏移（i=0..99）。
     * FrameOffset[0] = leadout，[1..N] = 各轨偏移，其余补 0。
     * 每项转大写 hex ASCII 后逐个喂给 SHA-1，共 2+2+100*8 = 804 字符。 */
    ms1_init(&sha);
    mb_hex_upper(hex, toc->first_track, 2);
    ms1_update(&sha, (const uint8_t *)hex, 2);
    mb_hex_upper(hex, toc->last_track, 2);
    ms1_update(&sha, (const uint8_t *)hex, 2);

    for (i = 0; i <= 99; i++) {
        uint32_t off = (i == 0) ? toc->leadout
                     : ((i <= toc->last_track) ? toc->tracks[i].offset : 0);
        mb_hex_upper(hex, off, 8);
        ms1_update(&sha, (const uint8_t *)hex, 8);
    }
    ms1_final(&sha, digest);
    mb_base64(digest, 20, out);
    return (int)strlen(out);
}
