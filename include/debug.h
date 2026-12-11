#pragma once

/*
 * PS3 XMB 调试通知系统
 * 以弹出消息方式辅助调试与开发
 */

/* 调试级别 */
#define DEBUG_LEVEL_NONE    0
#define DEBUG_LEVEL_ERROR   1
#define DEBUG_LEVEL_INFO    2
#define DEBUG_LEVEL_VERBOSE 3

/* 初始化调试系统 */
void debug_init(int level);

/* 只写日志（通知功能已移除：VSH OPD 在裸线程下不安全） */
void debug_log(int level, const char *format, ...);

/* 缓冲模式：begin 后 debug_log 只进内存，flush 一次性落盘。
 * 用于 VSH 持 FS 锁期间（缓存刷新）避免 sysLv2FsOpen 互锁死机。 */
void debug_buffer_begin(void);
void debug_buffer_flush(void);

/* 原生追踪探针：用 sysLv2FsWrite 直接写 cd_plugin_debug.log，不依赖 debug 初始化，
 * 可在 debug_init / net 初始化等早期阶段安全调用。
 * r57：与 debug_log 写同一个文件（cd_plugin_debug.log），不再生成第二份日志。 */
void debug_trace(const char *msg);

/* 获取当前调试级别 */
int debug_get_level(void);

/* 设置调试级别 */
void debug_set_level(int level);

