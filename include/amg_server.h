#pragma once

#include <stdint.h>

/*
 * 回环 HTTP 监听器：接住固件 x3_amgsdk 的 AMG 查询，用 CD TOC + MusicBrainz
 * 现场构建 AMG 二进制响应。
 *
 * 启动顺序（在 main.c 的 plugin_worker 里调用）：
 *   1) 等 XMB 稳定（15 秒）；
 *   2) 在插件自己的 .text canary 上做一次写原语自检，失败则绝不碰 vsh；
 *   3) 给 x3_amgsdk 打两处数据补丁（host -> 127.0.0.1、port -> 8790）；
 *      补丁默认关闭，建持久 flag /dev_hdd0/cdinfo_patch.txt 才打（tmp 重启即清空，不能放护栏）；
 *   4) 绑定 127.0.0.1:8790 并常驻 accept。
 * 注意第 3、4 步的实际顺序是**先监听再打补丁**：补丁一旦落地，固件随时可能
 * 发起查询，此时端口还没 bind 就会拿到 connection refused（该客户端对此没有
 * 可靠处理，实测会整机卡死）。
 * 只应答含 "sdkrequest" 的请求；其他请求回空 200，避免污染 XMB 的
 * 其他后台 HTTP 请求。
 *
 * 真机教训（2026-12-06 定案）：本环境 sys_ppu_thread_create 每个线程只
 * 可靠成功一次——loader 建 3 线程时第 2 个 create 即不返回（serve 活、
 * worker 从未创建）；worker 再建线程同样卡死。因此**单线程合并**：
 * loader 只建 worker，worker 初始化完成后直接调用 amg_serve_thread 常驻
 * （作为普通函数调用，不再建线程）。
 * amg_watch_thread 已停用（周期轮询的 storage_open 无超时，单线程里会
 * 卡死 accept）；TOC 改为 sdkrequest 到达、裸发 200 之后读一次。
 * 入口第一步自查 /dev_hdd0/cdinfo_enable.txt，缺失即静默退出（M1 惰性）。
 */
void amg_serve_thread(uint64_t arg);

/*
 * 非阻塞放走 listen backlog 里 VSH 积压的 sdkrequest（accept + 裸发应答）。
 * 第三轮死锁设计：每次 debug_buffer_flush 落盘前先调它，解除 VSH 持 FS 锁
 * 同步等响应造成的互等。第八轮起 musicbrainz.c 网络段分段落盘也用它。
 */
void amg_drain_pending(void);

/* 2026-12-09 实机（r9）：模块卸载时 serve 线程仍在 select 循环里，
 * 卸载瞬间线程还活着 → VSH 挂起。加一个协作式停止标志。 */
extern volatile int amg_stop;
void amg_close_listener(void);

int amg_flag_exists(const char *path);   /* r12：二分开关用 */
int amg_create_flag(const char *path);   /* r26：探测前落地一次性护栏（0 成功） */
int amg_write_flag_char(const char *path, char value);  /* r32：单字符标记写盘 */
char amg_read_flag_char(const char *path);              /* r32：读回单字符标记 */

/* r14 二分档位：/dev_hdd0/cdinfo_stage.txt 里写 1..6，缺省 99 = 完整行为。
 * 1 只 debug_init；2 +mb_cache_init；3 +settle；4 +selftest；5 +bind/listen；6 +accept。 */
