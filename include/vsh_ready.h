#pragma once

#include <stdint.h>

/*
 * 2026-12-09 r16：对齐上游 simple-cd-info 的就绪判据。
 *
 * 上游 libs/simple-lib-plugin/include/vsh.h 里是：
 *     extern uint32_t vshmain_EB757101(void);
 *     #define isXmbReady() (vshmain_EB757101() == 0)
 * serveThread 先每秒轮询它、最多 60 次，等到 XMB 真正起来才 bind 监听。
 *
 * 我们此前是"盲等 15 秒"——这正是与上游最大的行为差异之一。
 * stub 在 D:\ps3-dev-main\libs\libvshmain_export_stub.a，官方工具链可以直接链。
 */
extern uint32_t vshmain_EB757101(void);

static inline int cdinfo_xmb_ready(void)
{
    return vshmain_EB757101() == 0;
}
