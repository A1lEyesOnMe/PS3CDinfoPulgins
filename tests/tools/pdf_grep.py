"""把 PDF 文本流拼成整段再检索（该 README 的文本被切成了逐词片段）。"""
import re
import sys
import zlib

def joined(path):
    data = open(path, 'rb').read()
    parts = []
    for m in re.finditer(rb'stream\r?\n', data):
        start = m.end()
        end = data.find(b'endstream', start)
        if end < 0:
            continue
        try:
            dec = zlib.decompress(data[start:end])
        except Exception:
            continue
        for sm in re.finditer(rb'\((?:\\.|[^\\()])*\)', dec):
            s = sm.group(0)[1:-1]
            s = s.replace(b'\\(', b'(').replace(b'\\)', b')')
            try:
                parts.append(s.decode('latin-1'))
            except Exception:
                pass
    return ''.join(parts)

for p in sys.argv[1:]:
    t = joined(p)
    print(f"===== {p}  拼接后长度={len(t)}")
    print("-- 头 400 字符 --")
    print(t[:400].replace('\n', ' '))
    for kw in ('libcurl', 'polarSSL', 'polarssl', 'TLS', 'Features', 'curl'):
        idx = 0
        n = 0
        while True:
            i = t.find(kw, idx)
            if i < 0 or n >= 3:
                break
            print(f"-- [{kw}] …{t[max(0,i-90):i+120]}…")
            idx = i + 1
            n += 1
        if n == 0:
            print(f"-- [{kw}] 无")
