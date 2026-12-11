"""Compile and execute host suites against the maintained src/ tree."""
from pathlib import Path
import os, subprocess, shutil
r = Path(__file__).resolve().parents[2]
out = r/'build'
out.mkdir(exist_ok=True)
cc = os.environ.get('HOST_CC') or ('C:/mingw64/bin/gcc.exe' if os.name == 'nt' else shutil.which('gcc'))
if not cc:
    raise SystemExit('GCC missing; set HOST_CC')
suites = [
 ('boundaries',['test_boundaries.c','../src/amg_response.c','../src/toc_reader.c','../src/musicbrainz.c'],[]),
 ('track99',['test_99track.c','../src/amg_response.c'],[]),
 ('amg_cover',['test_amg_cover.c','../src/amg_response.c'],[]),
 ('amg_slots',['test_amg_slots.c','../src/amg_response.c'],[]),
 ('amg_fixture',['test_amg_fixture.c','../src/amg_response.c'],[]),
 ('amg_ext',['test_amg_ext.c','../src/amg_response.c'],['-DAMG_ENABLE_EXTRA_SLOTS=1']),
 ('mb_discid',['test_mb_discid.c','../src/toc_reader.c'],[]),
 ('rgid',['test_rgid.c','../src/musicbrainz.c','../src/amg_response.c','../src/toc_reader.c'],[]),
 ('pipeline_mb',['test_pipeline_mb.c','../src/musicbrainz.c','../src/amg_response.c','../src/toc_reader.c'],[]),
 ('mb_reentrancy',['test_mb_reentrancy.c','../src/musicbrainz.c'],[]),
 ('redirect_uninit',['test_redirect_uninit.c','../src/musicbrainz.c'],[]),
 ('cover_pipeline',['test_cover_pipeline.c'],[]),
 ('cover_ref',['test_cover_ref.c'],['-DAMG_ENABLE_COVER=1']),
 ('cover_fixture',['test_cover_fixture.c','../src/amg_response.c'],['-DAMG_ENABLE_COVER=1']),
 ('disc_info',['test_disc_info.c'],[]),
]
failed=[]
run_env = os.environ.copy()
run_env['PATH'] = str(Path(cc).resolve().parent) + os.pathsep + run_env.get('PATH', '')
for name, sources, extra in suites:
    exe=out/('host_'+name+('.exe' if os.name=='nt' else ''))
    with (out/('host_'+name+'.log')).open('w',encoding='utf-8') as log:
        build=subprocess.run([cc,'-std=c99','-O1','-g','-Wall','-Wextra','-DHOST_TEST','-I../include',*extra,*sources,'-o',str(exe)],cwd=r/'tests',stdout=log,stderr=subprocess.STDOUT)
        rc=build.returncode
        if rc==0:
            try:
                rc=subprocess.run([str(exe)],cwd=r/'tests',env=run_env,stdout=log,stderr=subprocess.STDOUT,timeout=120).returncode
            except subprocess.TimeoutExpired:
                log.write('\nTest timed out after 120 seconds\n')
                rc=124
        log.write(f'\nExit code: {rc}\n')
    print(name+': '+('PASS' if rc==0 else 'FAIL (see '+str(out/('host_'+name+'.log'))+')'),flush=True)
    if rc: failed.append(name)
print(f'{len(suites)-len(failed)}/{len(suites)} suites passed')
raise SystemExit(1 if failed else 0)
