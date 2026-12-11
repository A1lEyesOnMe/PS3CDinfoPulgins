"""从 PDF 里抽文本（无第三方库）：暴力解 FlateDecode 流 + 抓 Tj/TJ 字符串。
只用于 grep，不追求排版还原。"""
import re
import sys
import zlib

def texts(path):
    data = open(path, 'rb').read()
    out = []
    # 所有 FlateDecode 流
    for m in re.finditer(rb'stream\r?\n', data):
        start = m.end()
        end = data.find(b'endstream', start)
        if end < 0:
            continue
        raw = data[start:end]
        try:
            dec = zlib.decompress(raw)
        except Exception:
            continue
        out.append(dec)
    # 未压缩的内容流也扫一遍
    out.append(data)
    return out

def show_strings(chunks):
    for c in chunks:
        # (..) Tj 与 [..] TJ
        for m in re.finditer(rb'\((?:\\.|[^\\()])*\)', c):
            s = m.group(0)[1:-1]
            s = s.replace(b'\\(', b'(').replace(b'\\)', b')')
            try:
                t = s.decode('latin-1')
            except Exception:
                continue
            if len(t.strip()) > 2:
                print(t)

for p in sys.argv[1:]:
    print(f"===== {p}")
    show_strings(texts(p))
