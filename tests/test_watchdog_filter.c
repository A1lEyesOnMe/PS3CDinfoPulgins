/* boot 列表改写：**注释掉**本插件那行，绝不删任何行。
 * 背景：boot_plugins.txt 里还有 webMAN MOD——那是远程访问 PS3 的唯一入口，
 * 删错行等于把自己锁在机器外。所以逐字节校验其它行必须原样保留。 */
#include <stdio.h>
#include <string.h>
#include "watchdog.h"

static int pass = 0, fail = 0;

static void check(int ok, const char *what) {
    if (ok) { pass++; printf("  [OK]   %s\n", what); }
    else    { fail++; printf("  [FAIL] %s\n", what); }
}

static const char *MARK = "ps3_cd_info_plugin.sprx";

static const char *kInput =
    "/dev_hdd0/plugins/webftp_server.sprx\n"
    "/dev_hdd0/plugins/ps3_cd_info_plugin.sprx\n"
    "/dev_hdd0/plugins/other.sprx\n";

int main(void) {
    char out[512];
    int n;

    printf("== boot 列表：注释而非删除 ==\n");

    /* 1) 本插件行被注释，webMAN 与其它行逐字保留 */
    {
        n = watchdog_comment_out_boot_list(kInput, (int)strlen(kInput),
                                          out, (int)sizeof out, MARK);
        check(n > 0, "找到并注释，返回新长度");
        check(n > 0 && strstr(out, "#/dev_hdd0/plugins/ps3_cd_info_plugin.sprx") != NULL,
              "本插件行已加 # 前缀");
        check(n > 0 && strstr(out, "/dev_hdd0/plugins/webftp_server.sprx\n") != NULL,
              "webMAN 行原样保留");
        check(n > 0 && strstr(out, "/dev_hdd0/plugins/other.sprx\n") != NULL,
              "其它行保留");
        check(n > 0 && strstr(out, "\n\n") == NULL, "不额外产生空行");
    }

    /* 2) 行数不变（注释不引入/不丢失行） */
    {
        int in_lines = 0, out_lines = 0;
        for (const char *p = kInput; *p; p++) if (*p == '\n') in_lines++;
        n = watchdog_comment_out_boot_list(kInput, (int)strlen(kInput),
                                          out, (int)sizeof out, MARK);
        for (int i = 0; i < n; i++) if (out[i] == '\n') out_lines++;
        check(in_lines == out_lines, "行数不变");
    }

    /* 3) 已注释的行不再处理（返回 -1，调用方不写盘） */
    {
        const char *in = "/dev_hdd0/plugins/webftp_server.sprx\n"
                         "#/dev_hdd0/plugins/ps3_cd_info_plugin.sprx\n";
        n = watchdog_comment_out_boot_list(in, (int)strlen(in),
                                          out, (int)sizeof out, MARK);
        check(n == -1, "已注释时返回 -1（幂等，不重复写）");
    }

    /* 4) 缩进保留，'#' 插在第一个非空白前 */
    {
        const char *in = "  /dev_hdd0/plugins/ps3_cd_info_plugin.sprx\n";
        n = watchdog_comment_out_boot_list(in, (int)strlen(in),
                                          out, (int)sizeof out, MARK);
        check(n > 0 && strncmp(out, "  #/dev_hdd0", 10) == 0, "缩进保留，'#' 在其后");
    }

    /* 5) CRLF 原样保留 */
    {
        const char *in = "/dev_hdd0/plugins/webftp_server.sprx\r\n"
                         "/dev_hdd0/plugins/ps3_cd_info_plugin.sprx\r\n";
        n = watchdog_comment_out_boot_list(in, (int)strlen(in),
                                          out, (int)sizeof out, MARK);
        check(n > 0 && strstr(out, "webftp_server.sprx\r\n") != NULL, "webMAN 的 CRLF 保留");
        check(n > 0 && strstr(out, "ps3_cd_info_plugin.sprx\r\n") != NULL, "被注释行的 CRLF 保留");
    }

    /* 6) 相似名不被误注释 */
    {
        const char *in = "/dev_hdd0/plugins/ps3_cd_info_plugin_backup.sprx\n"
                         "/dev_hdd0/plugins/ps3_cd_info_plugin.sprx\n";
        const char *want = "/dev_hdd0/plugins/ps3_cd_info_plugin_backup.sprx\n";
        n = watchdog_comment_out_boot_list(in, (int)strlen(in),
                                          out, (int)sizeof out, MARK);
        check(n > 0 && strncmp(out, want, strlen(want)) == 0,
              "..._backup.sprx 不被注释（首行原样）");
    }

    /* 7) 容量不足 / 无命中 / 空输入 */
    {
        check(watchdog_comment_out_boot_list(kInput, (int)strlen(kInput), out, 8, MARK) == -1,
              "cap 不足返回 -1");
        {
            const char *in = "/dev_hdd0/plugins/webftp_server.sprx\n";
            check(watchdog_comment_out_boot_list(in, (int)strlen(in),
                                                 out, (int)sizeof out, MARK) == -1,
                  "列表里没有自己时返回 -1");
        }
        check(watchdog_comment_out_boot_list("", 0, out, (int)sizeof out, MARK) == -1,
              "空输入返回 -1");
    }

    /* 8) 安全网：校验函数能在"丢了 webMAN"时报警 */
    {
        const char *bad = "#/dev_hdd0/plugins/ps3_cd_info_plugin.sprx\n";
        n = watchdog_comment_out_boot_list(kInput, (int)strlen(kInput),
                                          out, (int)sizeof out, MARK);
        check(watchdog_boot_list_keeps_others(kInput, (int)strlen(kInput),
                                              out, n, MARK) == 1,
              "正常改写：校验通过");
        check(watchdog_boot_list_keeps_others(kInput, (int)strlen(kInput),
                                              bad, (int)strlen(bad), MARK) == 0,
              "若丢了 webMAN 行：校验失败（阻止写盘）");
    }

    printf("\nRESULT: %d passed, %d failed\n", pass, fail);
    return fail ? 1 : 0;
}
