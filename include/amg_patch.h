#pragma once
#include <stdint.h>

/*
 * 对固件自身的 AMG 查询模块 x3_amgsdk 做数据补丁，把它指向本机监听器。
 *
 * 与参考实现（simple-cd-info）一致：
 *   - 端口不是 URL/主机名的一部分，而是请求对象里的一个常量，
 *     在 connect 之前通过 "li r0,80 / stw r0,32(rA)" 存进去；
 *     这里按指令对特征匹配改写，不依赖固定偏移。
 *   - 主机名 "dmr.allmusic.com" 在 rodata 里，改成 "127.0.0.1" 即可让
 *     固件自己的 DNS 解析落到回环，无需 hook gethostbyname。
 * 两者都是数据写，不修改任何 vsh 代码指令（除那个立即数本身），
 * 因此不会出现代码 hook 破坏 vsh 的问题。
 */

#define AMG_MODULE_NOT_LOADED  (-1)  /* 模块还没加载，调用方应重试 */
#define AMG_PORT_NOT_FOUND     (-2)  /* 模块已加载，但没有可识别的端口常量 */
#define AMG_HOST_NOT_FOUND     (-3)  /* 模块已加载，但没有 AMG 主机名 */
#define AMG_WRITE_FAILED       (-4)  /* 特征命中但写入未生效，调用方应重试 */

/*
 * 把查询端口从 80 改到 port（按 "li r0,80" + "stw r0,32(rA)" 指令对匹配）。
 * 幂等：已经是目标端口的站点不重复写。
 * 返回写入的站点数（0 = 全部已是目标端口），负值为上面的错误码。
 */
int amg_patch_port(uint16_t port);

/*
 * 把 rodata 里的 AMG 主机名改成 127.0.0.1。
 * 只改裸主机名（不含 '/'），已重定向的跳过。
 * 返回写入的站点数（0 = 已重定向），负值为错误码。
 */
int amg_patch_host(void);

/*
 * 写原语自检：在插件自己的 .text canary 上写一次并读回校验，
 * 不触碰 vsh 内存。返回 1 = 写原语可用，0 = 不可用。
 */
int amg_mem_selftest(void);

/*
 * 诊断用：定位 x3_amgsdk 的段 0（代码 + rodata）。
 * 成功返回 0 并回填 base/filesz；未加载返回 -1。
 */
int amg_patch_locate(uint32_t *base, uint32_t *size);
/* r44：只读检查补丁状态（不写内存）。返回 AMG_MODULE_NOT_LOADED / 0 不完整 / 1 已打全。 */
int amg_patch_state(uint16_t port, uint32_t *out_base,
                    int *port_ok, int *host_ok);
/* r46：只读列出段 0 里所有端口常量，用来判断补丁面是否覆盖完整。 */
