#pragma once

/*
 * 回环 HTTP 监听器：接住固件 x3_amgsdk 的 AMG 查询，用 CD TOC + MusicBrainz
 * 现场构建 AMG 二进制响应。
 *
 * 启动顺序（在 main.c 的 plugin_worker 里调用）：
 *   1) 反复尝试给 x3_amgsdk 打两处数据补丁（host -> 127.0.0.1、port -> 8790）；
 *   2) 绑定 127.0.0.1:8790 并常驻 accept。
 * 只接受 POST /sdkrequest 的应答构建；其他请求回空 200，避免污染 XMB 的
 * 其他后台 HTTP 请求。
 *
 * 返回 0 表示监听线程创建成功；负值表示创建失败（不会阻塞调用方）。
 */
int amg_server_start(void);
