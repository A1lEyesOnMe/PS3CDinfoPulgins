#pragma once

#include <stddef.h>

/*
 * 自进程内存写原语。唯一调用方是 amg_patch.c（改 x3_amgsdk 的 host 字符串与
 * 端口立即数）——纯数据写，不碰 vsh 代码页。
 *
 * 三档按固定顺序尝试，每次写入都读回校验，谁成功用谁：
 *   1) LV2 debug 905（904 读）—— 部分 CFW 允许，被拒时返回 0x80010003
 *   2) PS3MAPI SET_PROC_MEM（GET 读）—— core>=0x0120 才试，未探测到整档跳过
 *   3) 原生 syscall 201（200 读）—— 不依赖任何 payload，自进程由 LV2 放行
 * 成功返回 0；三档都失败返回 -1，调用方不得再动补丁。
 */
int mem_write(void *address, const void *data, size_t size);

/* 最近一次成功写入用的档位：0=未知 1=PS3MAPI 2=native201 3=debug905 */
int mem_write_tier(void);
