#pragma once

/*
 * 回环 HTTP 监听器：接住固件 x3_amgsdk 的 AMG 查询，用 CD TOC + MusicBrainz
 * 现场构建 AMG 二进制响应。
 *
 * 启动顺序（在 main.c 的 plugin_worker 里调用）：
 *   1) 等 XMB 稳定（15 秒）；
 *   2) 在插件自己的 .text canary 上做一次写原语自检，失败则绝不碰 vsh；
 *   3) 仅当 /dev_hdd0/tmp/cdinfo_patch 存在时，才给 x3_amgsdk 打两处数据
 *      补丁（host -> 127.0.0.1、port -> 8790）；
 *   4) 绑定 127.0.0.1:8790 并常驻 accept。
 * 只应答含 "sdkrequest" 的请求；其他请求回空 200，避免污染 XMB 的
 * 其他后台 HTTP 请求。
 *
 * 返回 0 表示监听线程创建成功；负值表示创建失败（不会阻塞调用方）。
 */
int amg_server_start(void);
