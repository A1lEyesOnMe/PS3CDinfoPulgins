"""Extract the current compatibility functions verbatim and test on a host compiler.
Host ABI results do not establish PPU ABI or hardware correctness.
"""
from pathlib import Path
import subprocess
root = Path(__file__).resolve().parents[2]
src = (root / 'src/compat_impl.c').read_text(encoding='utf-8')
out = root / 'build'
out.mkdir(exist_ok=True)
scan = src[src.index('int sscanf('):src.index('/* ---- rand / srand')]
heap = src[src.index('#define NP_HEAP_SIZE'):src.index('/* PolarSSL 的调试输出')]
scan = scan.replace('int sscanf(', 'int r25_scan(')
for name in ('malloc', 'calloc', 'realloc', 'free'):
    import re
    heap = re.sub(r'\b' + name + r'\b', 'r25_' + name, heap)
# strtoul 不能和 glibc 原型冲突：只截取这个函数本身，改名后测语义
_u = src[src.index('unsigned long strtoul('):]
_depth = 0
for _i, _c in enumerate(_u):
    if _c == '{':
        _depth += 1
    elif _c == '}':
        _depth -= 1
        if _depth == 0:
            _u = _u[:_i + 1]
            break
s2u = _u.replace('unsigned long strtoul(', 'unsigned long r25_strtoul(')
code = r'''
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#include <string.h>
#include <limits.h>
static void *np_memset_sym(void *p,int c,size_t n){return memset(p,c,n);}
static void *np_memcpy_sym(void *p,const void *q,size_t n){return memcpy(p,q,n);}
'''+heap+'\n'+scan+s2u+r'''
static int failures;
#define CHECK(label,expr) do { int ok=!!(expr); printf("%s: %s\n",label,ok?"PASS":"FAIL"); if(!ok) failures++; }while(0)
int main(void) {
 int y=0,m=0,d=0,h=0,mi=0,s=0,n; void *p; size_t initial;
 n=r25_scan("261210021843Z","%2d%2d%2d%2d%2d%2dZ",&y,&m,&d,&h,&mi,&s);
 CHECK("UTC date six fields",n==6&&y==26&&m==12&&d==10&&h==2&&mi==18&&s==43);
 n=r25_scan("20501210021843Z","%4d%2d%2d%2d%2d%2dZ",&y,&m,&d,&h,&mi,&s);
 CHECK("Generalized date six fields",n==6&&y==2050&&m==12&&d==10&&h==2&&mi==18&&s==43);
 n=r25_scan("bad","%2d%2d%2d%2d%2d%2dZ",&y,&m,&d,&h,&mi,&s);
 CHECK("Nonnumeric date rejected",n==0);
 /* Suppression must not consume an output pointer. Supply spare pointers so
    this regression remains safe even with the broken implementation. */
 y=-1;m=-1;n=r25_scan("12 34","%*d %d",&y,&m);
 CHECK("Assignment suppression",n==1&&y==34&&m==-1);
 np_heap_init(); initial=np_heap_head->size;
 p=r25_malloc(initial);
 CHECK("Exact-fit allocation",p!=NULL); r25_free(p);
 p=r25_malloc(1);
 CHECK("16 byte allocation alignment",p!=NULL&&((uintptr_t)p%16)==0);r25_free(p);
 p=r25_malloc(SIZE_MAX);
 CHECK("Allocation size overflow rejected",p==NULL);r25_free(p);
 p=r25_calloc(SIZE_MAX/2+1,2);
 CHECK("Calloc multiplication overflow rejected",p==NULL);r25_free(p);
 { char *e; unsigned long u;
   u=r25_strtoul("b40f180d", &e, 16);
   CHECK("strtoul parses 8-hex FreeDB id",u==0xb40f180dUL&&*e=='\0');
   u=r25_strtoul("0", &e, 16);
   CHECK("strtoul zero",u==0UL);
   u=r25_strtoul("ffffffff", &e, 16);
   CHECK("strtoul full 32-bit range",u==0xffffffffUL);
   u=r25_strtoul("zz", &e, 16);
   CHECK("strtoul stops at invalid digit",u==0UL&&*e=='z');
 }
 printf("Host ABI: pointer=%u header=%u; failures=%d\n",(unsigned)sizeof(void*),(unsigned)sizeof(np_blk),failures);
 return failures; /* Findings are printed; compilation/execution failure is separate. */
}
'''
cfile=out/'r25_compat_check.c'
cfile.write_text(code,encoding='utf-8')
exe=out/'r25_compat_check.exe'
subprocess.run(['C:/mingw64/bin/gcc.exe','-std=c99','-Wall','-Wextra','-O0',str(cfile),'-o',str(exe)],check=True)
subprocess.run([str(exe)],check=True)
