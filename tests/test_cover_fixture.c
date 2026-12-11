/*
 * 固定样例 + 封面模式的接线检查：
 *   1) 内嵌封面样例必须自带 NUL 尾，长度受 cover 预算限制；
 *   2) 拆分发送（头 + JPEG）必须与整体构建逐字节一致。
 * 目的是守住"开了封面却没数据"和"拆分发送与整体构建不一致"两个坑。
 */
#include <stdio.h>
#include <string.h>

#include "amg_response.h"
#include "amg_test_cover.h"
#include "cover_limits.h"

static int pass = 0, fail = 0;
#define CHECK(cond, what) do { \
    if (cond) { pass++; printf("  [OK]   %s\n", what); } \
    else      { fail++; printf("  [FAIL] %s\n", what); } \
} while (0)

static unsigned char scratch[AMG_MIN_SCRATCH_SIZE];
static unsigned char whole[AMG_IMAGE_BUF_SIZE];
static unsigned char head[AMG_IMAGE_HEADER_SIZE];

int main(void) {
    printf("fixture jpeg = %d bytes (cap %d)\n",
           AMG_TEST_COVER_JPEG_LEN, CDINFO_COVER_CAP);

    CHECK(AMG_TEST_COVER_JPEG_LEN > 0, "离线封面样例非空");
    CHECK(AMG_TEST_COVER_JPEG_LEN < CDINFO_COVER_CAP, "样例小于封面预算");
    CHECK(amg_test_cover_jpeg[0] == 0xFF && amg_test_cover_jpeg[1] == 0xD8,
          "样例以 SOI 开头");
    CHECK(amg_test_cover_jpeg[AMG_TEST_COVER_JPEG_LEN - 2] == 0xFF &&
          amg_test_cover_jpeg[AMG_TEST_COVER_JPEG_LEN - 1] == 0xD9,
          "样例以 EOI 结尾");
    CHECK(amg_test_cover_jpeg[AMG_TEST_COVER_JPEG_LEN] == 0x00,
          "样例末尾有协议要求的 NUL");

    int whole_len = buildAmgImageResponse(amg_test_cover_jpeg, AMG_TEST_COVER_JPEG_LEN,
                                          scratch, (int)sizeof scratch,
                                          whole, (int)sizeof whole);
    CHECK(whole_len > 0, "整体构建图像响应成功");

    int h = buildAmgImageHeader(AMG_TEST_COVER_JPEG_LEN, head, (int)sizeof head);
    CHECK(h == AMG_IMAGE_HEADER_SIZE, "拆分头长度 = 130");
    CHECK(whole_len > 0 && memcmp(head, whole, AMG_IMAGE_HEADER_SIZE) == 0,
          "拆分头与整体响应前缀一致");
    CHECK(whole_len == AMG_IMAGE_HEADER_SIZE + AMG_TEST_COVER_JPEG_LEN + 1,
          "长度 = 头 130 + JPEG + NUL");
    CHECK(head[0] == 'A', "分节类型为 'A'");
    CHECK((unsigned)head[5] == 30, "记录槽位数为 30");

    printf("\nRESULT: %d passed, %d failed\n", pass, fail);
    return fail ? 1 : 0;
}
