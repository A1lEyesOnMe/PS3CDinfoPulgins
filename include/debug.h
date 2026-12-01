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

/* 弹出 XMB 通知 */
void debug_notify(const char *format, ...);

/* 弹出带图标的 XMB 通知 */
void debug_notify_icon(const char *text, int icon_type);

/* 只写日志（不弹通知）；弹通知请用 debug_notify，它内部会同时记日志 */
void debug_log(int level, const char *format, ...);

/* 原生追踪探针：用 sysLv2FsWrite 直接写 cd_plugin.log，不依赖 debug 初始化，
 * 可在 debug_init / net 初始化等早期阶段安全调用，用于定位 VSH 环境下的阻塞点。 */
void debug_trace(const char *msg);

/* 获取当前调试级别 */
int debug_get_level(void);

/* 设置调试级别 */
void debug_set_level(int level);

/* 通知图标类型 */
#define NOTIFY_ICON_INFO    0
#define NOTIFY_ICON_CAUTION 1
#define NOTIFY_ICON_FRIEND  2
#define NOTIFY_ICON_SLIDE   3
#define NOTIFY_ICON_TROPHY  4
#define NOTIFY_ICON_PEN     5
#define NOTIFY_ICON_FINGER  6
