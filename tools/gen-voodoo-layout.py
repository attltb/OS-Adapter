#!/usr/bin/env python3
"""tools/gen-voodoo-layout.py — 우리 voodoo_t 의 필드 배치표를 86Box 쪽 헤더로 낸다.

왜: 우리 스냅샷의 Voodoo 모듈('VDOO')은 voodoo_t 를 «우리 빌드의 배치로» 통째로 싣는다
(src/guest/vga/voodoo/voodoo_host.c voodoo_host_snap_save).  86Box 의 voodoo_t 는 같은
소스에서 왔지만 호스트 타입(pc_timer_t · mem_mapping_t)의 크기가 달라 그 뒤 필드가 밀린다.
그래서 86Box 로더(tools/86box/src/src/osa_snap_voodoo.c)는 필드를 이름으로 옮긴다 — 이 표가
«우리 쪽 오프셋·크기» 이고, 86Box 쪽은 컴파일 시점의 offsetof 다.

    tools/gen-voodoo-layout.py            # 표를 다시 쓴다
    tools/gen-voodoo-layout.py --check    # 표가 지금 소스와 같은지만 (다르면 exit 1)

voodoo_t 나 그 안의 타입을 바꾸면 다시 돌린다.  86Box 로더는 머리의 sizeof 가 표와 다르면
거절한다 (낡은 표로 조용히 엉뚱한 바이트를 옮기지 않는다).
"""
import os, re, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HDR = os.path.join(ROOT, 'src/guest/vga/voodoo/shim/86box/vid_voodoo_common.h')
OUT = os.path.join(ROOT, 'tools/86box/src/src/osa_voodoo_layout.h')


def field_names(path):
    src = open(path).read()
    i = src.index('typedef struct voodoo_t')
    j = src.index('} voodoo_t;', i)
    body = src[src.index('{', i) + 1:j]
    body = re.sub(r'/\*.*?\*/', '', body, flags=re.S)
    body = re.sub(r'//[^\n]*', '', body)
    body = re.sub(r'#[^\n]*', '', body)
    decls, depth, cur = [], 0, ''
    for ch in body:
        if ch == '{':
            depth += 1
        elif ch == '}':
            depth -= 1
        cur += ch
        if ch == ';' and depth == 0:
            decls.append(re.sub(r'\s+', ' ', cur.strip()))
            cur = ''
    names = []
    for d in decls:
        if '(*' in d:
            names.append(re.search(r'\(\*\s*(\w+)\s*\)', d).group(1))
            continue
        if '{' in d:
            m = re.search(r'\}\s*(\w+)', d)
            if m:
                names.append(m.group(1))
            continue
        parts = d.rstrip(';').split(',')
        for k, p in enumerate(parts):
            p = p.strip().lstrip('*') if k else p
            names.append(re.search(r'(\w+)\s*(\[[^\]]*\])*\s*$', p).group(1))
    return names


PROLOGUE = '''#include <stdarg.h>
#include <stdio.h>
#include <stdint.h>
#include <inttypes.h>
#include <string.h>
#include <stdlib.h>
#include <stddef.h>
#include <wchar.h>
#include <math.h>
#define HAVE_STDARG_H
#include <86box/86box.h>
#include "cpu.h"
#include <86box/machine.h>
#include <86box/device.h>
#include <86box/mem.h>
#include <86box/pci.h>
#include <86box/rom.h>
#include <86box/timer.h>
#include <86box/plat.h>
#include <86box/thread.h>
#include <86box/video.h>
#include <86box/vid_svga.h>
#include <86box/vid_voodoo_common.h>
'''


def layout(names):
    """우리 빌드와 같은 헤더(-I shim)로 offsetof/sizeof 를 잰다."""
    with tempfile.TemporaryDirectory() as d:
        c = os.path.join(d, 'l.c')
        exe = os.path.join(d, 'l')
        body = ''.join('printf("%s %%zu %%zu\\n", offsetof(voodoo_t, %s), sizeof(((voodoo_t *)0)->%s));\n'
                       % (n, n, n) for n in names)
        open(c, 'w').write(PROLOGUE + 'int main(void) {\nprintf("SIZEOF %zu\\n", sizeof(voodoo_t));\n'
                           + body + 'return 0;\n}\n')
        subprocess.run(['gcc', '-O0', '-std=gnu11', '-I', os.path.join(ROOT, 'src/guest/vga/voodoo/shim'),
                        '-o', exe, c], check=True)
        out = subprocess.run([exe], check=True, capture_output=True, text=True).stdout.split('\n')
    size = int(out[0].split()[1])
    rows = [l.split() for l in out[1:] if l.strip()]
    return size, [(r[0], int(r[1]), int(r[2])) for r in rows]


def render(size, rows):
    lines = ['/* tools/86box/src/src/osa_voodoo_layout.h — tools/gen-voodoo-layout.py 가 만든다.  손으로 고치지 마라.',
             ' * OS Adapter 빌드의 voodoo_t 배치 (우리 스냅샷 VDOO 모듈의 카드 이미지).  OSA_VL(이름, 오프셋, 크기) ·\n * OSA_VL_OURS = 우리 쪽에만 있는 필드. */',
             '#define OSA_VOODOO_OURS_SIZEOF %du' % size]
    # 우리 쪽에만 있는 필드(osa_*)는 86Box 에서 offsetof 가 안 된다 — 따로 낸다
    lines += [('OSA_VL_OURS(%s, %du, %du)' if r[0].startswith('osa_') else 'OSA_VL(%s, %du, %du)') % r for r in rows]
    return '\n'.join(lines) + '\n'


def main():
    names = field_names(HDR)
    text = render(*layout(names))
    if '--check' in sys.argv:
        cur = open(OUT).read() if os.path.exists(OUT) else ''
        if cur != text:
            print('gen-voodoo-layout: %s is stale — run tools/gen-voodoo-layout.py' % OUT, file=sys.stderr)
            sys.exit(1)
        return
    open(OUT, 'w').write(text)
    print('wrote %s (%d fields)' % (OUT, len(names)))


if __name__ == '__main__':
    main()
