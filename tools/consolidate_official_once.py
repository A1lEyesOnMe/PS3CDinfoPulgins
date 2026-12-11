from pathlib import Path
import importlib.util, zipfile, datetime
r = Path(__file__).resolve().parents[1]
if (r/'src/compat_impl.c').exists():
    raise SystemExit('Already consolidated; this one-time migration must not run again.')
spec = importlib.util.spec_from_file_location('legacy_port', r/'tools/port_plugin_to_official.py')
m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)
backup = r/'build\_tmp'/('official_only_backup_'+datetime.datetime.now().strftime('%Y%m%d_%H%M%S')+'.zip')
paths = [* (r/'src').glob('*'), *(r/'src_official').glob('*'), r/'makefile', r/'README.md', *(r/'tools').glob('*.ps1'), r/'tools/port_plugin_to_official.py', r/'.github/workflows/build.yml', r/'tests/local/validate_r25_compat.py']
with zipfile.ZipFile(backup,'w',zipfile.ZIP_DEFLATED) as z:
    for p in paths:
        if p.is_file(): z.write(p,p.relative_to(r))
for p in (r/'src').glob('*.c'):
    text=m.port_text(p.read_text(encoding='utf-8'))
    text=text.replace('#include "official_compat.h"', '#ifndef HOST_TEST\n#include "official_compat.h"\n#endif',1)
    if p.name=='main.c':
        official=(r/'src_official/main.c').read_text(encoding='utf-8')
        text+='\n'+official[official.index('/* ---- 官方模块导出段'):]
        text=text.replace('VSH 插件入口（PS3DK 原生）','VSH 插件入口（官方 SDK 4.75）')
    p.write_text(text,encoding='utf-8')
(r/'src/compat_impl.c').write_bytes((r/'src_official/compat_impl.c').read_bytes())
p=r/'tests/local/validate_r25_compat.py'
p.write_text(p.read_text(encoding='utf-8').replace('src_official/compat_impl.c','src/compat_impl.c'),encoding='utf-8')
print('Backup:', backup)
print('Merged official SDK sources into src; src_official retained as inactive snapshot.')
