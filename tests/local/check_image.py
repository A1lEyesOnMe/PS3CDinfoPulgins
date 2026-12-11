#!/usr/bin/env python3
"""验证插件返回的 BIN 取图应答格式。

固件取图应答 = HTTP 头 + 130 字节图像头 + (JPEG + NUL)。
图像头形态（见 src/amg_response.c buildAmgImageHeader）：
    [0]      'A' (0x41)
    [1..4]   LE32 = 125 + jpeg_len + 1   （= body_len - 5）
    [5]      30   槽位数
    [6..9]   125  第一个"偏移"（record 头长度）
    [10..]   30 个 LE32 偏移，值 = total
随后紧跟 JPEG，魔数 ff d8。

注意 [1..4] 的值是 body_len - 5，不是 body_len——内部 header 常量是
1 + 31*4 = 125，加上 5 字节（'A' + LE32）才是完整的 130 字节图像头。

用法： python3 check_image.py <response-file>
退出码：0 通过，1 不通过
"""
import sys

HEADER = 5 + 1 + 31 * 4          # AMG_IMAGE_HEADER_SIZE = 130
REC_HEADER = 1 + 31 * 4          # buildAmgImageHeader 内部的 header = 125


def main(path):
    data = open(path, "rb").read()
    sep = data.find(b"\r\n\r\n")

    ok = True
    if sep < 0:
        # r44：curl -o 只写 body（响应头不进文件）。r43 现场就是这种情况，
        # 旧版这里直接判失败，害得只能手工核字段。没有头就整份当 body。
        print("  （文件里没有 HTTP 头，按纯 body 校验——curl -o 的默认行为）")
        body = data
    else:
        head = data[:sep].decode("latin-1", "replace")
        body = data[sep + 4:]

        status = head.split("\r\n", 1)[0].strip()
        print("  状态行: %s" % status)
        if "200" not in status:
            print("  !! 不是 200")
            ok = False

        clen = None
        for line in head.split("\r\n"):
            if line.lower().startswith("content-length:"):
                try:
                    clen = int(line.split(":", 1)[1].strip())
                except ValueError:
                    pass
        print("  Content-Length: %s" % clen)
        if clen is not None and clen != len(body):
            print("  !! Content-Length(%s) != body(%d)" % (clen, len(body)))
            ok = False

    print("  body: %d 字节" % len(body))
    if len(body) < HEADER + 2:
        print("  !! body 太短，不像是图像应答")
        return 1

    first = body[0]
    print("  body[0]      = 0x%02x %s" % (first, "OK ('A')" if first == 0x41 else "!!"))
    if first != 0x41:
        ok = False

    total = int.from_bytes(body[1:5], "little")
    expect = len(body) - 5
    print("  body[1..4]   = %d (LE)，期望 %d %s"
          % (total, expect, "OK" if total == expect else "!!"))
    if total != expect:
        ok = False

    slots = body[5]
    print("  body[5]      = %d 槽位 %s" % (slots, "OK" if slots == 30 else "!!"))
    if slots != 30:
        ok = False

    off0 = int.from_bytes(body[6:10], "little")
    print("  body[6..9]   = %d %s" % (off0, "OK" if off0 == REC_HEADER else "!!（期望 125）"))
    if off0 != REC_HEADER:
        ok = False

    magic = body[HEADER:HEADER + 2]
    print("  jpeg@%-3d    = %s %s" % (HEADER, magic.hex(),
                                       "OK (ffd8)" if magic == b"\xff\xd8" else "!!"))
    if magic != b"\xff\xd8":
        ok = False

    print("  JPEG 长度    = %d 字节" % (len(body) - HEADER - 1))
    print("  结论: %s" % ("图像应答格式完全正确" if ok else "格式有问题，见上面 !! 标记"))
    return 0 if ok else 1


if __name__ == "__main__":
    if len(sys.argv) != 2:
        print("用法: check_image.py <response-file>")
        sys.exit(2)
    sys.exit(main(sys.argv[1]))
