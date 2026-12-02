#pragma once

#include <stddef.h>

/*
 * 自进程内存写原语（PS3MAPI SET_PROC_MEM / 原生 syscall 201 双档，
 * 每次写入都做读回校验）。amg_patch 用它改 x3_amgsdk 的 host 字符串与
 * 端口立即数——数据写，不碰任何 vsh 代码页。
 * 成功返回 0，两档都失败返回 -1。
 */
int hook_mem_write(void *address, const void *data, size_t size);

/* 最近一次成功写入用的档位：0=未知 1=PS3MAPI 2=native201 3=debug905 */
int hook_mem_tier(void);

/*
 * 初始化网络 hook：挂载 send / recv / netGetHostByName 三个 sys_net 入口。
 * send 拦截 CDDB 查询与 AMG BIN 请求（提取 discid/TOC 并起预取线程），
 * recv 把原始响应替换为插件构造的 AMG 记录，DNS hook 把已停运的
 * dmr.allmusic.com 重定向到在线服务器以便取图请求能建立连接。
 * 写内存走三档兜底：PS3MAPI SET_PROC_MEM（core>=0x0120）→ 原生
 * syscall 201/200（self 进程，不依赖 payload）；两档都不可用则拒装。
 * 目标自检（sc 号 + 入口 6 条序言）不过同样拒装，不写一个字节。
 * PS3HEN 未验证。
 *
 * 在 main.c 的 prx_start 里调用；成功返回 0，失败返回 -1。
 */
int hook_net_init(void);

/*
 * 清理hook，恢复原始函数
 * 在 prx_stop 里调用
 */
void hook_net_cleanup(void);

/*
 * 输出运行状态快照到日志（VERBOSE 级）：三处 hook 状态、DNS 重定向 IP、
 * 当前 discid、缓存槽数、封面缓存。tag 用于区分启动/查询时机。
 */
void hook_net_log_status(const char *tag);
