#!/usr/bin/env python3
"""jemgen — jem 소스(.jem) → C 방출 함수 (docs/cpu/DESIGN-JIT-EMIT-C.md §2.6–2.9).

사용:  jemgen.py IN.jem OUT.inc [--report REPORT.txt]

소스 (지금 받는 부분 집합):
  const NAME = 정수 | [목록]                조건식·`${…}` 에 쓰는 이름 (정수는 C 쪽에 같은 이름의 enum 이 있다 · 목록은 `${…}` 전용)
  use 파일.jem                               다른 jem 파일의 헬퍼를 @call 로 부른다 (같은 번역 단위에서 그 파일이 먼저 include 돼야 한다)
  cconst NAME = C식                         생성 시간에 프로젝트 헤더로 컴파일해 얻는 값 (`offsetof(jit_cpu_t, …)` 등) — `${…}` · 조건식에 쓴다
  helper NAME | emit NAME                   (둘은 같다 — 방출 함수와 헬퍼를 이름으로만 가른다)
      bind axis: a{0,1}, b{0,1,2}           축 — 벌마다 상수 (조건이 접힌다)
      bind arg:  x: C타입, y: greg           비축 — 함수 인자 (greg = 게스트 레지스터 색인 0..7)
  { 몸 }
몸의 줄:
  GAS 인텔 문법 명령                        `%imm32{C식}` · `%imm16{C식}` · `%imm8{C식}` = 필드 · `${축}` = 축 값
                                            `[@ea(hb, hi, d8, rex | base, index, scale, disp)]` = 게스트 EA (생성기가 인코딩 ·
                                              base/index 는 게스트 색인 — `=식` 이면 호스트 레지스터 번호 그대로)
  #if 식 / #elif 식 / #else / #endif       축만 쓰면 생성 시간에 접히고, 인자 · 문맥 값 (`$이름`) 을 쓰면 C `if`
  이름:  ·  jcc.8/.32 이름 · jmp.8/.32 이름 · jrcxz.8 이름 · .rel8/.rel32 이름     레이블과 그리로 가는 분기
  !$이름 = 식 · !왼값 = 식                  문맥 쓰기 (`.` = 지금 자리 · 함수 호출은 못 쓴다)
  !field(n, w, 식) · !rel(n, w, 레이블) · !acc(…) · !acc_mat(…) · !mat… 정해진 어휘
  @mat 식 · @mat_gs 식                     재료 자리 (gs = 창 판 빠른 길)
  @call 헬퍼(축: C식, … | 인자: C식, …)     레시피 (`recipe`) 가 아니면 펼친다 (축이 생성 시간 상수일 때) · 아니면 표 색인 호출
  ctx 이름 = C식 · greg 이름 = C식 (파일 머리)  이 파일의 문맥 값 · 게스트 레지스터 필드 색인
생성물: 헬퍼 호출 · 런타임 갈래 사이마다 고정 바이트열 하나를 memcpy · 값 자리만 쓴다.  자리 (cap) 검사는 없다.
"""
import re, sys, os, subprocess, tempfile, itertools, collections

AS = os.environ.get('JEM_AS', 'as')
WINSEG = False   # --winseg (Makefile on Windows_NT): the window's `gs:` is `fs:` and WSEG = 0x64 (jit_engine.h §win-fs)
OBJCOPY = os.environ.get('JEM_OBJCOPY', 'objcopy')
NM = os.environ.get('JEM_NM', 'nm')
ROOT = os.environ.get('JEM_ROOT') or os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

def die(msg, ln=None):
    sys.stderr.write('jemgen: %s%s\n' % (('줄 %d: ' % ln) if ln else '', msg)); sys.exit(1)

# ── 집 표 (게스트 레지스터 색인 → 호스트) — jit_regdisp.inc 의 JIT_HOME_n 이 정본 ──
def read_homes():
    s = open(os.path.join(ROOT, 'src/guest/cpu/x86/jit/jit_regdisp.inc')).read()
    h = {}
    for m in re.finditer(r'#define JIT_HOME_(\d) (\d+)u', s): h[int(m.group(1))] = int(m.group(2))
    if sorted(h) != list(range(8)): die('jit_regdisp.inc 에서 JIT_HOME_0..7 을 못 읽었다')
    return [h[i] for i in range(8)]

# ── 파서 ──
class Helper:
    def __init__(s, name, ln): s.name, s.ln, s.axes, s.args, s.body = name, ln, [], [], []

def parse(path):
    consts, helpers = {}, collections.OrderedDict()
    lines = open(path).read().split('\n')
    i = 0
    def strip(l): return l.split(';', 1)[0].rstrip() if not l.lstrip().startswith('@') else l.rstrip()
    while i < len(lines):
        raw = lines[i]; l = strip(raw).strip(); i += 1
        if not l: continue
        m = re.match(r'use\s+(\S+)$', l)
        if m:                                                          # 다른 jem 파일의 헬퍼를 부른다 (서명만 — 생성은 그 파일이)
            c2, h2 = parse(os.path.join(os.path.dirname(path), m.group(1)))
            EXTERN.update(h2); consts.update({k: v for k, v in c2.items() if k not in consts}); continue
        m = re.match(r'ctx\s+(\w+)\s*=\s*(.+)$', l)
        if m: FILECTX[m.group(1)] = m.group(2).strip(); continue        # 문맥 값의 이 파일 판 (`$이름` → C 식)
        m = re.match(r'greg\s+(\w+)\s*=\s*(.+)$', l)
        if m: GALIAS[m.group(1)] = m.group(2).strip(); continue         # 게스트 레지스터 필드 이름 → 색인 C 식
        m = re.match(r'cconst\s+(\w+)\s*=\s*(.+)$', l)
        if m: CCONST[m.group(1)] = m.group(2).strip(); continue        # C 상수 — 생성 시간에 프로젝트 헤더로 컴파일해 값을 얻는다
        m = re.match(r'const\s+(\w+)\s*=\s*(.+)$', l)
        if m:
            import ast
            consts[m.group(1)] = ast.literal_eval(m.group(2).strip()); continue   # 정수 (C 에도 같은 이름이 있다) · 목록 (`${…}` 전용)
        m = re.match(r'(helper|emit|inline|recipe)\s+(\w+)$', l)
        if not m: die('알 수 없는 줄: %r' % l, i)
        h = Helper(m.group(2), i); h.inline = (m.group(1) == 'inline'); h.recipe = (m.group(1) == 'recipe')
        while i < len(lines):
            l = strip(lines[i]).strip(); i += 1
            if not l: continue
            if l == '{': break
            m = re.match(r'bind\s+axis:\s*(.*)$', l)
            if m:
                for a in re.finditer(r'(\w+)\{([^}]*)\}', m.group(1)):
                    h.axes.append((a.group(1), [int(v, 0) for v in a.group(2).split(',')]))
                continue
            m = re.match(r'bind\s+arg:\s*(.*)$', l)
            if m:
                for a in m.group(1).split(','):
                    if not a.strip(): continue
                    n, t = a.split(':', 1); t = t.strip()
                    h.args.append((n.strip(), 'UINT8' if t == 'greg' else t))
                continue
            die('helper 머리에서 알 수 없는 줄: %r' % l, i)
        depth = 1; cont = ''
        while i < len(lines):
            raw = lines[i]; i += 1
            l = strip(raw).strip()
            if l == '}': break
            if not l: continue
            if cont: cont += ' ' + l
            else: cont = l
            if cont.startswith('@call') and cont.count('(') > cont.count(')'): continue
            h.body.append((i, cont)); cont = ''
        helpers[h.name] = h
    return consts, helpers

# ── C 상수 (`cconst`) — 프로젝트 헤더로 작은 프로그램을 컴파일해 값을 읽는다 (vcpu 칸 변위 · 표 크기 …) ──
CCONST = collections.OrderedDict()
FILECTX = {}     # `ctx 이름 = C식` — 이 파일의 문맥 값
GALIAS = {}      # `greg 이름 = C식` — 게스트 레지스터 필드 색인
EXTERN = collections.OrderedDict()   # `use` 로 읽은 다른 파일의 헬퍼 (부르기만)
CC_HDRS = ['guest/cpu/x86/jit/jit_internal.h', 'guest/cpu/x86/jit/jit_emit.h', 'guest/cpu/x86/jit/jit_regdisp.inc']
def eval_cconst():
    if not CCONST: return {}
    flags = os.environ.get('JEM_CFLAGS') or ('-I%s/src -I%s/build -I%s/src/host/shim -I%s/third_party/zydis/include '
                                            '-I%s/third_party/zydis/dependencies/zycore/include -DZYAN_NO_LIBC -I%s/tools/kvm-harness' % ((ROOT,) * 6))
    with tempfile.TemporaryDirectory() as d:
        src = ['#include <stdio.h>', '#include <stddef.h>'] + ['#include "%s"' % h for h in CC_HDRS] + ['int main(void){']
        src += ['printf("%%lld\\n", (long long)(%s));' % e for e in CCONST.values()] + ['return 0;}']
        open(d + '/c.c', 'w').write('\n'.join(src) + '\n')
        r = subprocess.run(['cc', '-w', '-o', d + '/c', d + '/c.c'] + flags.split(), capture_output=True, text=True)
        if r.returncode: die('cconst 컴파일 실패:\n' + r.stderr[:3000])
        vals = subprocess.run([d + '/c'], capture_output=True, text=True, check=True).stdout.split()
    return dict(zip(CCONST.keys(), (int(v) for v in vals)))

# ── 조건식: C 꼴 → 파이썬 (축·const 만 쓰면 값, 아니면 None = 런타임) ──
def cond_eval(expr, env):
    # 부분 평가 — 최상위 `||` 중 하나가 참이면 참 · `&&` 중 하나가 거짓이면 거짓 (나머지가 런타임이어도)
    def tops(t, op):
        out = []; depth = 0; cur = ''; i = 0
        while i < len(t):
            if t[i] in '([': depth += 1
            elif t[i] in ')]': depth -= 1
            if depth == 0 and t.startswith(op, i): out.append(cur); cur = ''; i += len(op); continue
            cur += t[i]; i += 1
        out.append(cur); return out
    for op, short in (('||', True), ('&&', False)):
        parts = tops(expr, op)
        if len(parts) > 1:
            vals = [cond_eval(p_, env) for p_ in parts]
            if any(v is short for v in vals): return short
            if all(v is not None for v in vals): return not short
            return None
    t = expr.strip()
    if t.startswith('(') and t.endswith(')'):
        depth = 0; ok = True
        for i, ch in enumerate(t):
            depth += (ch == '(') - (ch == ')')
            if depth == 0 and i < len(t) - 1: ok = False; break
        if ok: return cond_eval(t[1:-1], env)
    return cond_eval1(expr, env)
def cond_eval1(expr, env):
    py = re.sub(r'(?<=[0-9a-fA-F])[uU]\b', '', expr)                    # C 정수 접미사
    py = py.replace('&&', ' and ').replace('||', ' or ')
    py = re.sub(r'!(?!=)', ' not ', py)
    try: return bool(eval(py, {'__builtins__': {}}, dict(env)))
    except Exception: return None

def value_eval(expr, env):
    """`@call` 축 값 — 정수 그대로 (참/거짓은 0/1).  못 접으면 None."""
    py = re.sub(r'(?<=[0-9a-fA-F])[uU]\b', '', expr)                    # C 정수 접미사
    py = py.replace('&&', ' and ').replace('||', ' or ')
    py = re.sub(r'!(?!=)', ' not ', py)
    try: v = eval(py, {'__builtins__': {}}, dict(env))
    except Exception: return None
    return int(v) if isinstance(v, (bool, int)) else None

def subst_axes(text, env):
    """`${식}` — 축·const 로 된 파이썬 식 (C 의 `? :` 는 안 받는다 — `a if c else b`)."""
    return re.sub(r'\$\{([^}]*)\}', lambda m: str(eval(m.group(1), {'__builtins__': {}}, dict(env))), text)

# ── 몸 → 항목 나무 (축으로 접는다) ──
#   항목: ('asm', ln, text) · ('ctx', ln, text) · ('label', ln, 이름) · ('call', ln, text) · ('mat', ln, 식) · ('mat_gs', ln, 식) · ('if', [(cond_c, [항목…])…], else_items)
def fold(body, env):
    # 틀: [지금 목록, 런타임 if 노드 (없으면 None), 지금 켜짐, 이미 참 갈래, 바깥 켜짐, 바깥 목록, 노드 자리]
    #   한 사슬에 축 갈래 (생성 시간에 참 · 거짓) 와 런타임 갈래가 섞여도 된다 — 거짓 갈래는 버리고, 참 갈래는 그 사슬의 끝 (`#else`) 이다.
    out = []; stack = [[out, None, True, False, True, None, -1]]
    def branch(fr, c, text):
        """사슬의 다음 갈래 — c = 생성 시간 값 (None = 런타임)"""
        if fr[3] or c is False: fr[0] = []; fr[2] = False; return          # 앞에 참 갈래가 있었거나 거짓 — 버린다
        if c is True:                                                     # 사슬의 끝
            fr[3] = True
            if fr[1] is None: fr[0] = fr[5]; fr[2] = fr[4]; return        # 런타임 갈래가 없었다 — 바깥에 곧장
            els = []; fr[1] = ('if', fr[1][1], els)
            if fr[4]: fr[5][fr[6]] = fr[1]
            fr[0] = els; fr[2] = fr[4]; return
        if fr[1] is None:
            fr[1] = ('if', [[text, []]], None)
            if fr[4]: fr[5].append(fr[1]); fr[6] = len(fr[5]) - 1
            fr[0] = fr[1][1][0][1]
        else:
            br = [text, []]; fr[1][1].append(br); fr[0] = br[1]
        fr[2] = fr[4]
    for ln, l in body:
        top = stack[-1]
        if l.startswith('#if ') or l.startswith('#elif '):          # 조건 안의 `${…}` 도 축 · const 로 바꾼다
            l = subst_axes(l, env)
        if l.startswith('#if '):
            fr = [None, None, False, False, top[2], top[0], -1]
            stack.append(fr); branch(fr, cond_eval(l[4:], env), l[4:])
            continue
        if l.startswith('#elif ') or l == '#else' or l == '#endif':
            if len(stack) < 2: die('#if 없이 %s' % l, ln)
            fr = stack[-1]
            if l == '#endif': stack.pop(); continue
            if l == '#else': branch(fr, True, None)
            else: branch(fr, cond_eval(l[6:], env), l[6:])
            continue
        if not top[2]: continue
        if 'e->len' in l: die('jem 소스에 e->len 을 못 쓴다 (덩어리 안에서는 맞지 않는다) — 지금 자리는 `.`', ln)
        if l.startswith('@c '): die('날 C (`@c`) 는 jem 에 없다 — 문맥 줄 (`!`) · 장부 어휘 · 레시피 자리로 쓴다', ln)
        elif l.startswith('!'): top[0].append(('ctx', ln, subst_axes(l[1:].strip(), env)))
        elif l.startswith('@mat '): top[0].append(('mat', ln, subst_axes(l[5:].strip(), env)))
        elif l.startswith('@mat_gs '): top[0].append(('mat_gs', ln, subst_axes(l[8:].strip(), env)))
        elif re.fullmatch(r'\w+:', l): top[0].append(('label', ln, l[:-1]))
        elif l.startswith('@call '): top[0].append(('call', ln, subst_axes(l[6:], env)))
        else: top[0].append(('asm', ln, subst_axes(l, env)))
    if len(stack) != 1: die('#if 짝이 안 맞는다')
    return out

# ── 어셈블 (한 번에) ──
SENT = {'imm64': (0x1122334455667788, 0x99AABBCCDDEEFF13, 8), 'imm32': (0x11223344, 0x55667788, 4), 'imm16': (0x1122, 0x3344, 2), 'imm8': (0x5A, 0x6B, 1),
        # §disp-patch — 게스트 EA 변위를 담는 imm32 (상수 주소 꼴).  `s` = 부호 확장 · `z` = 0 확장 — 생성 코드가 자리를 적는다 (`jimp_note_gdisp`)
        'gdisp32s': (0x1A2B3C4D, 0x5E6F7A0B, 4), 'gdisp32z': (0x2A3B4C5D, 0x6E7F0A1B, 4)}
GDISP_KIND = {'gdisp32s': 'JIMP_K_SX32', 'gdisp32z': 'JIMP_K_ZX32'}
FIELD_RE = re.compile(r'%(imm64|imm32|imm16|imm8|gdisp32s|gdisp32z)\{((?:[^{}]|\{[^{}]*\})*)\}')
GREG_RE = re.compile(r'%(\w+):(1|2|4|8)(?:/(lo|hi))?\b')   # 게스트 레지스터 필드 — `%dst:4` · `%dst:4/lo` (색인 0..3) · `/hi` (4..7)
R64 = 'rax rcx rdx rbx rsp rbp rsi rdi r8 r9 r10 r11 r12 r13 r14 r15'.split()
R32 = 'eax ecx edx ebx esp ebp esi edi r8d r9d r10d r11d r12d r13d r14d r15d'.split()
R16 = 'ax cx dx bx sp bp si di r8w r9w r10w r11w r12w r13w r14w r15w'.split()
R8L = 'al cl dl bl ah ch dh bh'.split()                # 폭 1 = 게스트 색인 그대로 (집 표를 안 거친다 — `jf_hr`)
GDOM = {None: list(range(8)), 'lo': [0, 1, 2, 3], 'hi': [4, 5, 6, 7]}
def greg_name(idx, w, homes):
    if w == 1: return R8L[idx]
    return {2: R16, 4: R32, 8: R64}[w][homes[idx]]
EA_RE = re.compile(r'\[@ea\((.*)\)\]')   # 한 줄에 EA 하나 — 인자 안의 괄호 때문에 탐욕 매칭

class Assembler:
    def __init__(s): s.units = []
    def add(s, text):
        s.units.append(text); return len(s.units) - 1
    def run(s):
        with tempfile.TemporaryDirectory() as d:
            src = ['.intel_syntax noprefix', '.text', '.set WSEG, %s' % ('0x64' if WINSEG else '0x65')]   # §win-fs — the window prefix byte
            for i, t in enumerate(s.units):
                src.append('jem_u%d:' % i)
                src.extend(re.sub(r'\bgs:', 'fs:', l) if WINSEG else l for l in t.split('\n'))
            src.append('jem_u%d:' % len(s.units))
            open(d + '/a.s', 'w').write('\n'.join(src) + '\n')
            r = subprocess.run([AS, '--64', '-o', d + '/a.o', d + '/a.s'], capture_output=True, text=True)
            if r.returncode: die('as 실패:\n' + r.stderr[:4000])
            subprocess.run([OBJCOPY, '-O', 'binary', '-j', '.text', d + '/a.o', d + '/a.bin'], check=True)
            data = open(d + '/a.bin', 'rb').read()
            syms = {}
            for l in subprocess.run([NM, d + '/a.o'], capture_output=True, text=True).stdout.split('\n'):
                m = re.match(r'([0-9a-f]+) \w jem_u(\d+)$', l)
                if m: syms[int(m.group(2))] = int(m.group(1), 16)
            r = subprocess.run(['objdump', '-r', d + '/a.o'], capture_output=True, text=True).stdout
            if re.search(r'R_X86_64', r): die('재배치가 생겼다 (기호를 레지스터로 못 읽은 이름이 있나?):\n' + r[:2000])
            s.bytes = [data[syms[i]:syms[i + 1]] for i in range(len(s.units))]

# ── 게스트 EA 인코딩 (je_mem fixed=1 · je_rex_x 와 같은 규칙) ──
LEGACY = {0x66, 0x67, 0xF2, 0xF3, 0xF0, 0x2E, 0x36, 0x3E, 0x26, 0x64, 0x65}
def ea_layout(bx, by):
    """[rax] / [rcx] 두 판 → (prefix 끝, REX 위치 | None, ModRM 위치)"""
    if len(bx) != len(by): die('EA 자리 표본의 길이가 다르다')
    diff = [i for i in range(len(bx)) if bx[i] != by[i]]
    if len(diff) != 1 or (bx[diff[0]] ^ by[diff[0]]) != 1: die('EA 자리에서 ModRM 을 못 찾았다')
    m = diff[0]; p = 0
    while p < m and bx[p] in LEGACY: p += 1
    rex = p if (p < m and 0x40 <= bx[p] <= 0x4F) else None
    return p, rex, m

def ea_bytes(bx, by, env, eargs):
    """게스트 EA 명령의 바이트 식 목록 — 각 원소는 정수(상수) 또는 C 식 문자열 (UINT8)."""
    shape, vals = [x.strip() for x in re.split(r'(?<!\|)\|(?!\|)', eargs, maxsplit=1)]
    hb, hi, d8, rex = [int(n, 0) if re.fullmatch(r'-?\d+|0x[0-9a-fA-F]+', n.strip()) else env[n.strip()] for n in shape.split(',')]
    base, index, scale, disp = [v.strip() for v in vals.split(',')]
    p, rexat, m = ea_layout(bx, by)
    head = list(bx[:p]); op = list(bx[(rexat + 1) if rexat is not None else p:m]); tail = list(bx[m + 1:])
    regbits = bx[m] & 0x38
    # `=식` = 호스트 레지스터 번호 그대로 (집 표를 안 거친다 — 파일에서 RSI/RDI 로 실은 x87 wrap 몸 등)
    HB = ('(UINT8)(%s)' % base[1:]) if base.startswith('=') else ('(UINT8)g_jit_reg_home[%s]' % base)
    HI = ('(UINT8)(%s)' % index[1:]) if index.startswith('=') else ('(UINT8)g_jit_reg_home[%s]' % index)
    out = head[:]
    rex0 = bx[rexat] if rexat is not None else None
    if rex or rex0 is not None:
        r = '(UINT8)(0x%02Xu' % (rex0 if rex0 is not None else 0x40)
        if hi: r += ' | ((%s >> 3) << 1)' % HI
        if hb: r += ' | (%s >> 3)' % HB
        out.append(r + ')' if (hi or hb) else int(rex0 if rex0 is not None else 0x40))
    out += op
    idxf = '((%s & 7u) << 3)' % HI if hi else '(4u << 3)'
    if not hb:
        out.append(0x04 | regbits)
        out.append('(UINT8)((%s << 6) | %s | 5u)' % (scale, idxf))
        out += [('fld', '(UINT32)(%s)' % disp, 4, j, 'JIMP_K_SX32') for j in range(4)]   # disp32 = 필드 (한 번에 4 바이트) · §disp-patch 자리
    else:
        mod = 1 if d8 else 2
        out.append((mod << 6) | regbits | 4)
        out.append('(UINT8)((%s << 6) | %s | (%s & 7u))' % (scale, idxf, HB))
        out += [('ex', '(UINT8)(%s)' % disp, 'JIMP_K_SX8')] if d8 else [('fld', '(UINT32)(%s)' % disp, 4, j, 'JIMP_K_SX32') for j in range(4)]   # §disp-patch 자리
    out += tail
    pmap = {}                                  # 표본의 REX · ModRM 자리 → 출력 자리 (EA 줄의 greg 가 거기만 바꾼다)
    if rexat is not None: pmap[rexat] = len(head)
    pmap[m] = len(head) + (1 if (rex or rex0 is not None) else 0) + len(op)
    return out, pmap

# ── 필드 표본 → 바이트 식 ──
def field_bytes(ba, bb, fields):
    if len(ba) != len(bb): die('필드 값에 따라 길이가 바뀐다 (모양 상수가 비축으로 샜다): %s' % [f[1] for f in fields])
    out = list(ba); claimed = set()
    for kind, expr in fields:
        a, b, w = SENT[kind]
        pa, pb = a.to_bytes(w, 'little'), b.to_bytes(w, 'little')
        hits = [i for i in range(len(ba) - w + 1) if ba[i:i + w] == pa and bb[i:i + w] == pb]
        if len(hits) != 1: die('필드 %s{%s} 자리를 하나로 못 정했다 (%d 곳)' % (kind, expr, len(hits)))
        i = hits[0]
        cv = value_eval(re.sub(r'(?<=[0-9a-fA-F])[uU]\b', '', expr), {}) if re.fullmatch(r'[\s\d()xXa-fA-FuU+\-*/%<>|&^~]+', expr) else None
        for j in range(w):
            out[i + j] = ((cv >> (8 * j)) & 0xFF) if cv is not None else (('fld', expr, w, j, GDISP_KIND[kind]) if kind in GDISP_KIND else ('fld', expr, w, j))
            claimed.add(i + j)
    for i in range(len(ba)):
        if i not in claimed and ba[i] != bb[i]: die('필드 밖 바이트가 필드 값에 따라 바뀐다 (자리 %d)' % i)
    return out

def topsplit(t):
    out = []; depth = 0; cur = ''
    for ch in t + ',':
        if ch == ',' and depth == 0: out.append(cur.strip()); cur = ''; continue
        depth += (ch in '([') - (ch in ')]'); cur += ch
    return out

def kvsplit(s):
    d = collections.OrderedDict(); depth = 0; cur = ''
    for ch in s + ',':
        if ch == ',' and depth == 0:
            if cur.strip(): k, v = cur.split(':', 1); d[k.strip()] = v.strip()
            cur = ''; continue
        depth += (ch in '([') - (ch in ')]'); cur += ch
    return d

# ── 생성 ──
def variants(h):
    names = [a for a, _ in h.axes]
    for combo in itertools.product(*[v for _, v in h.axes]):
        yield dict(zip(names, combo))

def vname(h, env):
    return 'jem_%s__%s' % (h.name, '_'.join('%s%d' % (a, env[a]) for a, _ in h.axes))

def gen(consts, helpers):
    homes = read_homes()
    asm = Assembler()
    plans = []      # (helper, env, items) — items 의 asm 은 단위 번호를 단다
    CC = {'o': 0, 'no': 1, 'b': 2, 'c': 2, 'nae': 2, 'ae': 3, 'nb': 3, 'nc': 3, 'e': 4, 'z': 4, 'ne': 5, 'nz': 5, 'be': 6, 'na': 6,
          'a': 7, 'nbe': 7, 's': 8, 'ns': 9, 'p': 10, 'pe': 10, 'np': 11, 'po': 11, 'l': 12, 'nge': 12, 'ge': 13, 'nl': 13,
          'le': 14, 'ng': 14, 'g': 15, 'nle': 15}
    JMP_RE = re.compile(r'(j\w+)\.(8o|8|32)\s+(\w+)$')
    NINL = [0]
    def word_sub(text, amap):
        # 구조체 멤버 (`.이름` · `->이름`) 는 바꾸지 않는다
        return re.sub(r'(?<![.>\w])(\w+)\b', lambda m: amap.get(m.group(1), m.group(1)), text) if amap else text
    def asm_sub(text, amap):
        # 인라인 인자 → 호출자 식: 필드 `{…}` · EA `@ea(…)` 안만 (명령 이름 · 레지스터 이름은 안 건드린다)
        if not amap: return text
        t = re.sub(r'\{((?:[^{}]|\{[^{}]*\})*)\}', lambda m: '{' + word_sub(m.group(1), amap) + '}', text)
        return re.sub(r'@ea\((.*)\)', lambda m: '@ea(' + word_sub(m.group(1), amap) + ')', t)
    def expand(items, env, amap, lsuf, alias, lmap=None):
        """inline 헬퍼 호출을 펼친다 · 인자 이름을 호출자 식으로 · 레이블에 꼬리표 (`label` 인자는 부르는 쪽 레이블)"""
        lmap = lmap or {}
        rn = lambda n: lmap.get(n, n + lsuf)
        out = []
        for it in items:
            k = it[0]
            if k == 'call':
                m = re.match(r'(\w+)\s*\((.*)\)$', it[2], re.S)
                callee = m and (helpers.get(m.group(1)) or EXTERN.get(m.group(1)))
                if callee is not None and not getattr(callee, 'recipe', False):
                    # 레시피가 아닌 헬퍼는 펼친다 (덩어리가 이어진다).  축이 생성 시간 상수가 아니면 — `inline` 은 오류 · 그 밖은 런타임 호출로
                    ax, ar = (re.split(r'(?<!\|)\|(?!\|)', m.group(2), maxsplit=1) + [''])[:2]
                    axv, arv = kvsplit(ax), kvsplit(ar)
                    if [a for a, _ in callee.axes] != list(axv): die('@call %s 의 축 목록이 정의와 다르다' % callee.name, it[1])
                    if [a for a, _ in callee.args] != list(arv): die('@call %s 의 인자 목록이 정의와 다르다' % callee.name, it[1])
                    env2 = dict(consts); konst = True
                    for a, e_ in axv.items():
                        v = value_eval(word_sub(e_, amap), env)
                        if v is None: konst = False; break
                        env2[a] = v
                    if not konst:
                        if getattr(callee, 'inline', False): die('inline %s 의 축은 생성 시간 상수여야 한다' % callee.name, it[1])
                        out.append(('call', it[1], word_sub(it[2], amap) if amap else it[2])); continue
                    NINL[0] += 1
                    lab_ = {a for a, t in callee.args if t == 'label'}
                    def argv_(e_):                                   # 부르는 쪽에서 생성 시간 상수면 숫자로 — 펼친 몸의 갈래가 접힌다
                        x_ = word_sub(e_, amap); v_ = value_eval(re.sub(r'(?<=[0-9a-fA-F])[uU]\b', '', x_), env)
                        return (str(int(v_)) if v_ >= 0 else '(%d)' % int(v_)) if v_ is not None else '(%s)' % x_
                    am2 = {a: argv_(e_) for a, e_ in arv.items() if a not in lab_}
                    al2 = {a: word_sub(e_, amap) for a, e_ in arv.items() if a not in lab_}
                    lm2 = {a: rn(e_.strip()) for a, e_ in arv.items() if a in lab_}
                    out.extend(expand(fold(callee.body, env2), env2, am2, lsuf + '_i%d' % NINL[0], al2, lm2))
                    continue
                out.append(('call', it[1], word_sub(it[2], amap) if amap else it[2])); continue
            if k == 'asm':
                t = asm_sub(it[2], amap)
                t = re.sub(r'^(\s*(?:j\w+\.(?:8o|8|32)|\.rel(?:8f|8o|8|24|32))\s+)(\w+)\s*$', lambda m: m.group(1) + rn(m.group(2)), t)
                out.append(('asm', it[1], t, alias))
            elif k == 'ctx':
                t = word_sub(it[2], amap)
                mr_ = re.fullmatch(r'rel\((.*),\s*(\w+)\s*\)', t.strip())
                if mr_: t = 'rel(%s, %s)' % (mr_.group(1), rn(mr_.group(2)))
                out.append((k, it[1], t))
            elif k in ('mat', 'mat_gs'): out.append((k, it[1], word_sub(it[2], amap)))
            elif k == 'label': out.append(('label', it[1], rn(it[2])))
            elif k == 'if':
                # 인자를 숫자로 바꾼 뒤 조건을 다시 접는다 — 참으로 정해진 갈래는 이 자리에 잇고, 거짓은 버린다
                chain = []; taken = None; closed = False
                for c, b in it[1]:
                    c2 = word_sub(c, amap); v_ = cond_eval(c2, env)
                    if v_ is False: continue
                    if v_ is True and not chain: taken = b; break
                    if v_ is True: chain.append(('1', b)); closed = True; break
                    chain.append((c2, b))
                if taken is not None: out.extend(expand(taken, env, amap, lsuf, alias, lmap)); continue
                els = None if closed else it[2]
                if not chain:
                    if els is not None: out.extend(expand(els, env, amap, lsuf, alias, lmap))
                    continue
                out.append(('if', [(c2, expand(b, env, amap, lsuf, alias, lmap)) for c2, b in chain],
                            expand(els, env, amap, lsuf, alias, lmap) if els is not None else None))
            else: out.append(it)
        return out
    def ea_tree(it, env):
        """EA 모양 (hb, hi, d8, rex) 에 런타임 식이 있으면 런타임 갈래 나무로 — 잎마다 모양이 상수"""
        em = EA_RE.search(it[2])
        if not em: return None
        shape, vals = [x.strip() for x in re.split(r'(?<!\|)\|(?!\|)', em.group(1), maxsplit=1)]
        sh = topsplit(shape)
        if len(sh) != 4: die('@ea 모양은 넷 (hb, hi, d8, rex)', it[1])
        rt = []
        for i, n in enumerate(sh):
            if re.fullmatch(r'-?\d+|0x[0-9a-fA-F]+', n) or n in env: continue
            v = value_eval(n, env)
            if v is not None: sh[i] = str(int(v)); continue
            rt.append(i)
        if not rt: return None
        def build(sh_, k):
            if k == len(rt):
                return [(it[0], it[1], EA_RE.sub(lambda m: '[@ea(%s | %s)]' % (', '.join(sh_), vals), it[2])) + tuple(it[3:])]
            i = rt[k]; c = sh[i]
            one = list(sh_); one[i] = '1'; zero = list(sh_); zero[i] = '0'
            return [('if', [[c, build(one, k + 1)]], build(zero, k + 1))]
        return build(sh, 0)
    def prep(items, env):
        res = []
        for it in items:
            if it[0] == 'asm':
                tr = ea_tree(it, env)
                if tr is not None: res.extend(prep(tr, env)); continue
                text = it[2]; alias = dict(GALIAS); alias.update(it[3] if len(it) > 3 else {})
                jinfo = None
                mj = JMP_RE.match(text.strip())
                mr = re.match(r'\.rel(8f|8o|8|24|32)\s+(\w+)$', text.strip())
                if mr:
                    # .rel8f = 닿는지 생성 시간에 모르는 rel8 — 못 닿으면 `g_land_fail` (번역 고리가 그 명령을 뒤집지 않은 꼬리로 다시 낸다)
                    fl_ = {'8f': 'f', '8o': 'o'}.get(mr.group(1), False); w = 8 if fl_ else int(mr.group(1))
                    text = {8: '.byte 0', 24: '.byte 0, 0, 0', 32: '.long 0'}[w]; jinfo = (mr.group(2), w // 8, fl_)
                elif mj:
                    mn, w, nm = mj.group(1), mj.group(2), mj.group(3)
                    jfl = 'o' if w == '8o' else False; w = 8 if jfl else int(w)
                    if mn == 'jrcxz':
                        if w != 8: die('jrcxz 는 rel8 뿐', it[1])
                        text = '.byte 0xE3, 0'
                    elif mn == 'jmp': text = '.byte 0xEB, 0' if w == 8 else '.byte 0xE9\n.long 0'
                    elif mn[1:] in CC:
                        cc = CC[mn[1:]]
                        text = ('.byte 0x%02X, 0' % (0x70 + cc)) if w == 8 else ('.byte 0x0F, 0x%02X\n.long 0' % (0x80 + cc))
                    else: die('모르는 분기 %s' % mn, it[1])
                    jinfo = (nm, w // 8, jfl)
                fields = [(m.group(1), m.group(2)) for m in FIELD_RE.finditer(text)]
                em = EA_RE.search(text)
                if em and fields: die('EA 줄에 필드는 아직 안 받는다', it[1])
                gdom = collections.OrderedDict()
                for m in GREG_RE.finditer(text):
                    d_ = GDOM[m.group(3)]
                    if m.group(1) in gdom and gdom[m.group(1)] != d_: die('greg %s 의 정의역이 한 줄에서 다르다' % m.group(1), it[1])
                    gdom[m.group(1)] = d_
                gregs = list(gdom.items())                       # [(이름, 정의역)]
                def mk(sent, asg, ea='[rax]'):
                    t = EA_RE.sub(ea, text) if em else text
                    t = FIELD_RE.sub(lambda m: str(SENT[m.group(1)][sent]), t)
                    return GREG_RE.sub(lambda m: greg_name(asg.get(m.group(1), gdom[m.group(1)][0]), int(m.group(2)), homes), t)
                gs = {}
                combos = []
                if em:
                    ux = asm.add(mk(0, {})); uy = asm.add(mk(0, {}, '[rcx]'))
                    for g, dv in gregs: gs[g] = {v: asm.add(mk(0, {g: v})) for v in dv}
                    res.append(('ea', it[1], ux, uy, em.group(1), env, gregs, gs, alias))
                else:
                    ua, ub = asm.add(mk(0, {})), asm.add(mk(1, {}))
                    for g, dv in gregs: gs[g] = {v: asm.add(mk(0, {g: v})) for v in dv}
                    if len(gregs) >= 2:
                        for asg in itertools.product(*[dv for _, dv in gregs]):
                            d_ = dict(zip([g for g, _ in gregs], asg)); combos.append((d_, asm.add(mk(0, d_))))
                    res.append(('bytes', it[1], ua, ub, fields, gregs, gs, combos, alias, jinfo))
            elif it[0] == 'if':
                res.append(('if', [(c, prep(b, env)) for c, b in it[1]], prep(it[2], env) if it[2] is not None else None))
            else: res.append(it)
        return res
    for h in helpers.values():
        for v in variants(h):
            env = dict(consts); env.update(v)
            if getattr(h, 'inline', False): continue                      # jem 안에서만 펼친다 — C 함수 없음
            plans.append((h, v, prep(expand(fold(h.body, env), env, {}, '', {}), env)))
    asm.run()

    C = ['/* 생성물 — tools/jemgen.py 가 jem 소스에서 냈다.  고치지 말고 소스를 고친다. */', '']
    RT = collections.OrderedDict()
    def rtab(t):
        t = tuple(t)
        if t not in RT: RT[t] = 'jem_rt_%s_%d' % (STEM, len(RT))
        return RT[t]
    report = []
    for h in helpers.values():
        if getattr(h, 'inline', False): continue
        sig = ', '.join('%s %s' % (t, n) if not t.endswith('*') else '%s%s' % (t, n) for n, t in h.args)
        C.append('static int jem_%s__fn(jit_emit_t *e%s);' % (h.name, (', ' + sig) if sig else ''))   # 표 원소 꼴 (쓰이지 않는 선언)
    # ── 몸 → C.  덩어리 = 헬퍼 호출 · 런타임 분기 · 손 C 사이의 고정 바이트열 — 한 번 복사하고 값 자리만 쓴다.
    #   `p` = 덩어리 머리 (지역).  `e->len` 은 헬퍼 호출 · 손 C · 끝에서만 맞춘다.  자리 검사는 없다 (명령 머리가 보장한다).
    CTX = {'fl': '(*flags_live)', 'homes': 'e->homes_live', 'hstk': 'e->host_stack', 'k_at': 'e->k_at',
           'exit_rsp': 'g_je_exit_rsp_disp'}
    CTX.update(FILECTX)
    # 장부 어휘 — 번역 문맥 · 자리 표에 적는 정해진 몇 가지 (생성 코드가 부른다 · 소스는 이름만)
    LEDGER = {}
    ACC_T = ('{{ const jlink_acc_t a_ = {{ .hr = {a[2]}, .defer = {a[3]}, .memf = {a[4]}, .fl_at = {fl}, .from_hr = {a[5]}, .to_hr = {a[6]}, '
             '.w = (UINT8)({a[7]}), .strp = (UINT8)({a[8]}), .add_hr = {a[9]}, .err = {a[10]} }}; '
             'if (!jfd_{fn}(e, R, {a[0]}, {a[1]}, &a_)) return 0; }}')
    def vocab(name, args, ln):
        """덩어리를 먼저 내는 어휘 — 레시피 자리 (`acc` · `acc_mat`) · 재료 (`mat_begin` · `mat` · `mat_x87` · `mat_desc`).  C 문 하나를 돌려준다"""
        a = topsplit(args) if args else []
        fl = ctx_sub('$fl', None, ln)
        if name in ('acc', 'acc_mat'):
            if len(a) != 11: die('%s 인자는 열하나' % name, ln)
            return ACC_T.format(a=a, fl=fl, fn=name)
        # 재료는 생성 시간 상수 — 정적 레코드 (`jem_<파일>_mat_init` 가 시작할 때 한 번 만든다) 의 주소를 넘긴다
        if name == 'mat_begin': MPEND['l'] = []; MPEND['x87'] = None; return ''
        if name == 'mat':
            if re.search(r'\b(slots|imms|R|e)\b|\$', args): die('!mat 인자는 생성 시간 상수여야 한다 (정적 재료)', ln)
            MPEND['l'].append('jmat_%s(M%s);' % (a[0], ''.join(', ' + x for x in a[1:]))); return ''
        if name == 'mat_x87':
            if MPEND['l']: die('!mat_x87 은 홀로 쓴다', ln)
            MPEND['x87'] = a; return ''
        if name == 'mat_desc':
            if MPEND.get('x87'):
                MX87[0] = True; xo, xm = MPEND['x87']; MPEND.clear()
                return ('{ const UINT8 xo_ = (UINT8)(%s), xm_ = (UINT8)(%s); if ((xo_ & 0xF8u) != 0xD8u || (xm_ & 0xC7u) != 0x06u) return 0; '
                        'if (!jfd_mat_desc(e, R, &jem_%s_x87_[xo_ & 7u][(xm_ >> 3) & 7u], %s)) return 0; }' % (xo, xm, STEM, a[0]))
            key = tuple(MPEND.get('l') or ()); MPEND.clear()
            if not key: die('!mat_desc 앞에 재료가 없다', ln)
            if key not in MATS: MATS[key] = len(MATS)
            return 'if (!jfd_mat_desc(e, R, &jem_%s_mat_[%d], %s)) return 0;' % (STEM, MATS[key], a[0])
        return None
    VOCAB = ('acc', 'acc_mat', 'mat_begin', 'mat', 'mat_x87', 'mat_desc')
    MATS = collections.OrderedDict(); MX87 = [False]; MPEND = {}
    def mat_copy(x, gs, ind, pos):
        """재료 자리 — 레코드 `x` 의 바이트를 복사 (gs = 창 판 빠른 길: 바로 앞의 0x65 부터).  자리가 넉넉하면 고정 폭 복사 ·
           재료 안 즉치 자리 (§imm-patch — 손 C 재료만) 는 이 사본의 출력 자리로 적는다.  복사는 늘 최대 폭 — 자리 검사 없음
           (블록 칸은 `JEM_INSN_ROOM` 만큼 여유가 있다)"""
        src = '&jm_->gs' if gs else 'jm_->b'; n = '(UINT32)jm_->len + 1u' if gs else '(UINT32)jm_->len'; fw = 'JLINK_MAT_MAX + 1u' if gs else 'JLINK_MAT_MAX'
        return [ind + '{   const jlink_material_t *const jm_ = (%s); const UINT32 jo_ = (UINT32)(jem_p - e->buf) + %s;' % (x, '1u' if gs else '0u'),
                ind + '    __builtin_memcpy(jem_p, %s, %s);' % (src, fw),
                ind + '    jem_p += %s;' % n,
                ind + '    if (__builtin_expect(jm_->nsite != 0u && e->imp_n && !g_imp_bad, 0))',
                ind + '        for (UINT8 q_ = 0; q_ < jm_->nsite; q_++) {',
                ind + '            const UINT32 p_ = jo_ + jm_->site[q_].off;',
                ind + '            if (*e->imp_n >= JIT_IMP_MAX) { g_imp_overflow++; g_imp_bad = 1u; break; }',
                ind + '            if (p_ > 0xFFFFu) { g_imp_bad = 1u; break; }',
                ind + '            g_imp[*e->imp_n].off = (UINT16)p_; g_imp[*e->imp_n].src = jm_->site[q_].src; g_imp[*e->imp_n].width = jm_->site[q_].size; g_imp[*e->imp_n].kind = JIMP_K_RAW;',
                ind + '            (*e->imp_n)++;',
                ind + '        }',
                ind + '}']
    DOT_RE = re.compile(r'(?<![\w.\]\)])\.(?![\w.])')
    def ctx_sub(text, pos, ln):
        def ct(m):
            if m.group(1) not in CTX: die('모르는 문맥 값 $%s' % m.group(1), ln)
            return CTX[m.group(1)]
        t = re.sub(r'\$(\w+)', ct, text)
        return DOT_RE.sub(pos, t) if pos is not None else t
    def no_calls(text, ln):
        for m in re.finditer(r'\b([A-Za-z_]\w*)\s*\(', text):
            if m.group(1) not in ('sizeof',): die('문맥 줄에 함수 호출은 못 쓴다: %s(' % m.group(1), ln)
    def kn_cond(c, kn):
        """런타임 조건의 문맥 값이 모두 알려져 있으면 그 값 (참/거짓) · 아니면 None"""
        names = re.findall(r'\$(\w+)', c)
        if not names or any(n not in kn for n in names): return None
        py = re.sub(r'\$(\w+)', lambda m: str(kn[m.group(1)]), c)
        return cond_eval(py, {})
    INF = 1 << 30
    MAXLEN = {}      # 헬퍼 변종 이름 → 최대 바이트 (아래 «함수» 앞에서 채운다)
    MAT_BOUND = 17   # 재료 자리가 내는 최대 바이트 = JLINK_MAT_MAX + gs 접두 하나 (생성물의 _Static_assert 가 지킨다)
    def emit_items(items, env, h, ind, st, path, lab, kn=None, out_mx=None, base=0):
        """kn = 직선 흐름에서 알려진 문맥 상수 (`!$x = 상수` 뒤) — 그 값만 보는 런타임 조건은 생성 시간에 접는다.
        base = 이 줄기가 시작하는 자리의 최대 (런타임 갈래는 갈래 앞 자리에서 이어 센다 — 갈래 안의 분기가 갈래 밖 레이블까지의 거리를
        같은 눈금으로 증명한다: 갈래 앞 최대 P 는 양쪽에 같이 들어가 지워진다)"""
        if kn is None: kn = {}
        items = list(items)
        mx = [base]      # 이 줄기에서 지금까지 낸 바이트의 최대 (런타임 갈래는 가장 긴 갈래 · 헬퍼 호출은 그 헬퍼의 최대 · 레시피 · 재료는 무한) — 가로지르는 rel8 의 도달 증명
        lines = []
        run = []         # 바이트 항목: int · ('fld', 식, 폭, j) · ('xor', 바탕, [(표, 색인식)]) · ('ex', 식) · ('rel', 레이블, 폭, j)
        rl = {}          # 이 덩어리 안의 레이블 → 덩어리 안 자리
        def here(off=None):
            o = len(run) if off is None else off
            return '((UINT32)(jem_p - e->buf) + %du)' % o if o else '((UINT32)(jem_p - e->buf))'
        def flush():
            if not run:
                for nm in list(rl):                                     # 빈 덩어리 자리의 레이블 — 지금 자리
                    lab['def'][nm] = path; lab['defmx'][nm] = (path, mx[0])
                    lines.extend(resolve(nm, 'jem_p', ind, mx[0]))
                rl.clear()
                return
            n = len(run)
            # 덩어리 안에서 풀리는 분기 (앞·뒤 모두)
            rels = {}
            for i, b in enumerate(run):
                if isinstance(b, tuple) and b[0] == 'rel' and b[3] == 0:
                    rels[i] = b
            konst = []
            for b in run:
                if isinstance(b, int): konst.append(b)
                elif b[0] == 'xor': konst.append(b[1])
                else: konst.append(0)
            fix = []
            for i, b in rels.items():
                name, w = b[1], b[2]
                if name in rl:
                    d = rl[name] - (i + w)
                    if w == 1 and not -128 <= d <= 127: die('rel8 이 닿지 않는다: %s' % name)
                    if w == 3 and not -(1 << 23) <= d < (1 << 23): die('rel24 가 닿지 않는다: %s' % name)
                    for j, by in enumerate((d & ((1 << (8 * w)) - 1)).to_bytes(w, 'little')): konst[i + j] = by
                    for j in range(w): run[i + j] = konst[i + j]
                else:
                    fix.append((i, b))
            lines.append(ind + '{   static const UINT8 k_[%d] = { %s };' % (n, ', '.join('0x%02X' % b for b in konst)))
            lines.append(ind + '    __builtin_memcpy(jem_p, k_, %du); }' % n)
            st['runs'] += 1; st['bytes'] += n
            i = 0
            while i < n:
                b = run[i]
                if isinstance(b, int): i += 1; continue
                if b[0] == 'fld':
                    w = b[2]
                    if b[3] != 0 or any(not (isinstance(run[i + j], tuple) and run[i + j][0] == 'fld' and run[i + j][1] == b[1] and run[i + j][3] == j) for j in range(w)):
                        die('필드 바이트가 이어지지 않는다: %s' % b[1])
                    ty = {1: 'UINT8', 2: 'UINT16', 4: 'UINT32', 8: 'UINT64'}[w]
                    lines.append(ind + '{ const %s v_ = (%s)(%s); __builtin_memcpy(jem_p + %d, &v_, %d); }' % (ty, ty, b[1], i, w))
                    if len(b) > 4 and b[4]: lines.append(ind + 'jimp_note_gdisp(e, (UINT32)(jem_p - e->buf) + %du, %s);' % (i, b[4]))   # §disp-patch
                    st['fields'] += 1; i += w; continue
                if b[0] == 'xor':
                    lines.append(ind + 'jem_p[%d] = (UINT8)(0x%02Xu%s);' % (i, b[1], ''.join(' ^ %s[%s]' % (t, g) for t, g in b[2])))
                    st['fields'] += 1; i += 1; continue
                if b[0] == 'ex':
                    lines.append(ind + 'jem_p[%d] = (UINT8)(%s);' % (i, b[1])); st['fields'] += 1
                    if len(b) > 2 and b[2]: lines.append(ind + 'jimp_note_gdisp(e, (UINT32)(jem_p - e->buf) + %du, %s);' % (i, b[2]))   # §disp-patch
                    i += 1; continue
                if b[0] == 'rel':
                    w = b[2]; nm = b[1]
                    if nm in lab['def']:                    # 뒤로 — 앞 덩어리의 레이블
                        if w == 1:
                            lp, lmx = lab['defmx'][nm]
                            if lp != path or (mx[0] + i + w) - lmx > 128: die('뒤로 가는 rel8 이 닿는다고 증명할 수 없다: %s' % nm)
                            lines.append(ind + 'jem_p[%d] = (UINT8)(INT8)(jem_L_%s - (jem_p + %d));' % (i, nm, i + w))
                        else:
                            lines.append(ind + '{ const INT32 r_ = (INT32)(jem_L_%s - (jem_p + %d)); __builtin_memcpy(jem_p + %d, &r_, %d); }' % (nm, i + w, i, w))
                        i += w; continue
                    lab['fix'].setdefault(nm, []).append((w, path, mx[0] + i + w, len(b) > 4 and b[4]))
                    v = 'jem_J_%s_%d' % (nm, len(lab['fix'][nm]) - 1)
                    lab['decl'].add(v)
                    lines.append(ind + '%s = jem_p + %d;' % (v, i + w))
                    i += w; continue
                die('알 수 없는 바이트 항목 %r' % (b,))
            # 덩어리 안 레이블 — 뒤에서 오는 분기가 쓸 수 있게 자리를 남긴다 · 앞서 온 분기를 고친다
            for nm, o in rl.items():
                lab['def'][nm] = path; lab['defmx'][nm] = (path, mx[0] + o)
                lines.extend(resolve(nm, 'jem_p + %d' % o, ind, mx[0] + o))
            lines.append(ind + 'jem_p += %du;' % n)
            mx[0] += n
            run.clear(); rl.clear()
        def resolve(nm, at, ind_, lmx):
            out = []
            out.append(ind_ + 'jem_L_%s = %s;' % (nm, at)); lab['decl'].add('jem_L_%s' % nm)
            for q, (w, jp, jmx, fl_) in enumerate(lab['fix'].get(nm, [])):
                if ('jem_J_%s_%d' % (nm, q)) in lab['done']: continue
                v = 'jem_J_%s_%d' % (nm, q); lab['done'].add(v)
                if jp[:len(path)] != path: die('레이블 %s 가 그리로 가는 분기보다 깊은 런타임 갈래 안에 있다' % nm)
                guard = len(jp) > len(path)
                if w == 1 and fl_ and lmx - jmx > 127:   # 닿는지 모른다 — 그 자리에서 재고 못 닿으면 표지 (f 착지 실패 · o 방출 실패)
                    flag_ = 'g_land_fail = TRUE' if fl_ == 'f' else 'e->overflow = 1u'
                    out.append(ind_ + (('if (%s) ' % v) if guard else '') + '{ const INT32 r_ = (INT32)(%s - %s); if (r_ > 127) %s; else %s[-1] = (UINT8)r_; }' % (at, v, flag_, v))
                    continue
                if w == 1 and lmx - jmx > 127: die('앞으로 가는 rel8 이 닿는다고 증명할 수 없다: %s (최대 %d B)' % (nm, lmx - jmx))
                ty = 'INT8' if w == 1 else 'INT32'
                st_ = '{ const %s r_ = (%s)(%s - %s); __builtin_memcpy(%s - %d, &r_, %d); }' % (ty, ty, at, v, v, w, w)   # rel24 = INT32 의 아래 3 바이트 (작은 끝)
                out.append(ind_ + (('if (%s) ' % v) if guard else '') + st_)
            return out
        def sync(): lines.append(ind + 'e->len = (UINT32)(jem_p - e->buf);')
        def resync(): lines.append(ind + 'jem_p = e->buf + e->len;')
        ii = 0
        while ii < len(items):
            it = items[ii]; ii += 1
            if it[0] == 'bytes':
                ba, bb = asm.bytes[it[2]], asm.bytes[it[3]]
                out = field_bytes(ba, bb, [(k_, ctx_sub(x_, here(), it[1])) for k_, x_ in it[4]]) if it[4] else list(ba)
                if not it[4] and ba != bb: die('표본이 다르다', it[1])
                gregs, gs, combos, alias = it[5], it[6], it[7], it[8]
                deltas = {}
                for g, dv in gregs:
                    tabs = {}
                    for v in dv:
                        bv = asm.bytes[gs[g][v]]
                        if len(bv) != len(ba): die('레지스터 %s 의 값에 따라 길이가 바뀐다 (모양 상수 — {rex} 를 빠뜨렸나?)' % g, it[1])
                        for i in range(len(ba)):
                            if bv[i] != ba[i]: tabs.setdefault(i, [0] * 8)[v] = bv[i] ^ ba[i]
                    deltas[g] = tabs
                    for i in tabs:
                        if not isinstance(out[i], int): die('레지스터 %s 와 즉치 필드가 같은 바이트에 겹친다' % g, it[1])
                for d_, u in combos:
                    exp = bytearray(ba)
                    for g, tabs in deltas.items():
                        for i, t in tabs.items(): exp[i] ^= t[d_[g]]
                    if bytes(exp) != asm.bytes[u]: die('레지스터 필드가 XOR 로 합쳐지지 않는다: %s' % d_, it[1])
                for i in range(len(out)):
                    ts = [(rtab(deltas[g][i]), alias.get(g, g)) for g, _ in gregs if i in deltas[g]]
                    if ts: out[i] = ('xor', out[i], ts)
                for i in range(len(out)):                   # 필드 값은 그 줄 자리에서 잡는다 — 덩어리를 낼 때 계산하면 뒤의 문맥 쓰기 (`!$homes` …) 를 본다
                    b = out[i]
                    if isinstance(b, tuple) and b[0] == 'fld' and b[3] == 0:
                        tv = 'jem_f%d_' % st['ftmp']; st['ftmp'] += 1
                        ty = {1: 'UINT8', 2: 'UINT16', 4: 'UINT32', 8: 'UINT64'}[b[2]]
                        lines.append(ind + 'const %s %s = (%s)(%s);' % (ty, tv, ty, b[1]))
                        for j in range(b[2]): out[i + j] = ('fld', tv, b[2], j) + tuple(b[4:])   # §disp-patch — 자리 꼴을 지킨다
                if it[9] is not None:                       # 레이블로 가는 분기 — rel 자리는 표본에서 0
                    nm, w = it[9][0], it[9][1]; fl_ = it[9][2] if len(it[9]) > 2 else False
                    for j in range(w): out[len(out) - w + j] = ('rel', nm, w, j, fl_)
                run.extend(out)
            elif it[0] == 'ea':
                bx = asm.bytes[it[2]]
                out, pmap = ea_bytes(bx, asm.bytes[it[3]], it[5], it[4])
                alias = it[8]
                for g, dv in it[6]:
                    tabs = {}
                    for v in dv:
                        bv = asm.bytes[it[7][g][v]]
                        if len(bv) != len(bx): die('EA 줄의 레지스터 %s 값에 따라 길이가 바뀐다 (정의역 /lo · /hi 를 나눴나?)' % g, it[1])
                        for i in range(len(bx)):
                            if bv[i] != bx[i]:
                                if i not in pmap: die('EA 줄의 레지스터 %s 가 REX · ModRM 밖의 바이트를 바꾼다' % g, it[1])
                                tabs.setdefault(pmap[i], [0] * 8)[v] = bv[i] ^ bx[i]
                    for j, t in tabs.items():
                        b_ = out[j]; gx = alias.get(g, g)
                        out[j] = ('(UINT8)(0x%02Xu ^ %s[%s])' % (b_, rtab(t), gx)) if isinstance(b_, int) else ('(UINT8)(%s ^ %s[%s])' % (b_, rtab(t), gx))
                run.extend(b if isinstance(b, (int, tuple)) else ('ex', b) for b in out)
            elif it[0] == 'label':
                nm = it[2]
                if nm in rl or nm in lab['def']: die('레이블 %s 가 두 번' % nm, it[1])
                rl[nm] = len(run)
            elif it[0] == 'ctx':
                mv = re.match(r'(\w+)\s*(?:\((.*)\))?$', it[2])
                if mv and mv.group(1) in VOCAB:
                    a_ = ctx_sub(mv.group(2) or '', None, it[1])
                    if mv.group(1) in ('mat_begin', 'mat', 'mat_x87'): vocab(mv.group(1), a_, it[1])
                    else: flush(); sync(); lines.append(ind + vocab(mv.group(1), a_, it[1])); resync(); kn.clear(); mx[0] += INF   # 레시피는 문맥을 바꿀 수 있다
                    st['recipes'] += 1
                elif mv and mv.group(1) == 'field':                         # 뒤 필드 — 덩어리의 끝 `n` 바이트 앞부터 폭 w 가 값 자리다
                    a_ = topsplit(mv.group(2)); back, w = int(a_[0]), int(a_[1]); x_ = ctx_sub(','.join(a_[2:]), here(len(run) - back), it[1])
                    if back > len(run) or w > back: die('!field 가 덩어리 밖이다', it[1])
                    o_ = len(run) - back
                    tv = 'jem_f%d_' % st['ftmp']; st['ftmp'] += 1
                    ty = {1: 'UINT8', 2: 'UINT16', 4: 'UINT32', 8: 'UINT64'}[w]
                    lines.append(ind + 'const %s %s = (%s)(%s);' % (ty, tv, ty, x_))
                    for j in range(w): run[o_ + j] = ('fld', tv, w, j)
                elif mv and mv.group(1) == 'rel':                           # 뒤 rel — 덩어리의 끝 `n` 바이트 앞부터 폭 w 가 레이블로 가는 rel
                    a_ = topsplit(mv.group(2)); back, w, nm = int(a_[0]), int(a_[1]), a_[2]
                    if back > len(run) or w > back: die('!rel 이 덩어리 밖이다', it[1])
                    o_ = len(run) - back
                    for j in range(w): run[o_ + j] = ('rel', nm, w, j)
                elif mv and mv.group(1) in LEDGER:
                    t = LEDGER[mv.group(1)]
                    a_ = ctx_sub(mv.group(2) or '', here(), it[1]); no_calls(a_, it[1])
                    lines.append(ind + t.format(pos=here(), args=a_) + ';'); st['ctx'] += 1
                else:
                    no_calls(it[2], it[1])
                    ma = re.fullmatch(r'\$(\w+)\s*=\s*(.+)', it[2].strip())
                    if ma:
                        v_ = value_eval(re.sub(r'(?<=[0-9a-fA-F])[uU]\b', '', ma.group(2)), {}) if '$' not in ma.group(2) else None
                        if v_ is not None: kn[ma.group(1)] = v_
                        else: kn.pop(ma.group(1), None)
                    lines.append(ind + ctx_sub(it[2], here(), it[1]) + ';'); st['ctx'] += 1
            elif it[0] in ('mat', 'mat_gs'):                                   # 재료 자리 — 레코드에서 복사 (mat_gs = 창 판 빠른 길: gs 접두)
                flush(); lines.extend(mat_copy(ctx_sub(it[2], None, it[1]), it[0] == 'mat_gs', ind, here())); st['mats'] += 1; mx[0] += MAT_BOUND
            elif it[0] == 'call':
                flush(); sync(); txt_, bound_ = call_c(it[2], env, it[1], st); lines.append(ind + txt_); resync(); st['hcalls'] += 1; kn.clear(); mx[0] += bound_
            elif it[0] == 'if':
                # 알려진 문맥 상수만 보는 갈래는 지금 접는다 — 고른 갈래의 항목을 이 자리에 잇는다 (덩어리가 이어진다)
                pick = None; undecided = False
                for c, b in it[1]:
                    v_ = kn_cond(c, kn)
                    if v_ is None: undecided = True; break
                    if v_: pick = b; break
                if not undecided:
                    items[ii:ii] = list(pick if pick is not None else (it[2] or []))
                    st['folded'] += 1
                    continue
                flush(); st['branches'] += 1
                outs = []; bm = [mx[0]]                                   # 갈래를 안 타는 길 = 그 자리 그대로
                spans = []                                                # 갈래마다 (그 갈래가 단 앞 분기 자리 [a, b) · 그 갈래 끝 최대)
                def snap(): return {nm_: len(v_) for nm_, v_ in lab['fix'].items()}
                for bi, (c, b) in enumerate(it[1]):
                    k_ = dict(kn); outs.append(k_); om = [0]; s0 = snap()
                    lines.append(ind + ('if (%s) {' if bi == 0 else '} else if (%s) {') % ctx_sub(c, None, 0))
                    lines.extend(emit_items(b, env, h, ind + '    ', st, path + ((id(it), bi),), lab, k_, om, mx[0])); bm.append(om[0])
                    spans.append((s0, snap(), om[0]))
                k_ = dict(kn); outs.append(k_)
                if it[2] is not None:
                    om = [0]; s0 = snap()
                    lines.append(ind + '} else {'); lines.extend(emit_items(it[2], env, h, ind + '    ', st, path + ((id(it), -1),), lab, k_, om, mx[0])); bm.append(om[0])
                    spans.append((s0, snap(), om[0]))
                lines.append(ind + '}')
                mx[0] = max(bm)
                # 갈래 안에서 갈래 밖 레이블로 가는 앞 분기 — 거리는 «제 갈래의 끝까지» + «갈래 뒤부터» 다 (다른 갈래의 길이는 안 든다):
                #   분기 자리의 눈금을 갈래 뒤 눈금으로 옮긴다 (jmx += 갈래 뒤 최대 − 제 갈래 끝 최대)
                for s0, s1, own in spans:
                    for nm_, n1 in s1.items():
                        fx_ = lab['fix'][nm_]
                        for q in range(s0.get(nm_, 0), n1):
                            if ('jem_J_%s_%d' % (nm_, q)) in lab['done']: continue
                            w_, jp_, jmx_, fl2_ = fx_[q]
                            fx_[q] = (w_, jp_, jmx_ + (mx[0] - own), fl2_)
                common = {n: v for n, v in outs[0].items() if all(o.get(n) == v for o in outs[1:])}
                kn.clear(); kn.update(common)
        flush()
        if out_mx is not None: out_mx[0] = mx[0]
        return lines
    def call_c(text, env, ln, st):
        m = re.match(r'(\w+)\s*\((.*)\)$', text, re.S)
        if not m or (m.group(1) not in helpers and m.group(1) not in EXTERN): die('@call 을 못 읽었다: %r' % text, ln)
        callee = helpers.get(m.group(1)) or EXTERN[m.group(1)]
        ax, ar = (re.split(r'(?<!\|)\|(?!\|)', m.group(2), maxsplit=1) + [''])[:2]
        def kv(s):
            d = collections.OrderedDict(); depth = 0; cur = ''
            for ch in s + ',':
                if ch == ',' and depth == 0:
                    if cur.strip(): k, v = cur.split(':', 1); d[k.strip()] = v.strip()
                    cur = ''; continue
                depth += (ch in '([') - (ch in ')]'); cur += ch
            return d
        axv, arv = kv(ax), kv(ar)
        if [a for a, _ in callee.axes] != list(axv): die('@call %s 의 축 목록이 정의와 다르다' % callee.name, ln)
        if [a for a, _ in callee.args] != list(arv): die('@call %s 의 인자 목록이 정의와 다르다' % callee.name, ln)
        consts_ = {}
        for a, e_ in axv.items():
            c = value_eval(e_, env) if re.fullmatch(r'[\w\s()+\-*/%<>=!&|^~?:]+', e_) else None
            consts_[a] = c
        args = ', '.join(arv.values())
        if all(isinstance(v, (bool, int)) and v is not None for v in consts_.values()) and all(v is not None for v in consts_.values()):
            env2 = {a: int(v) for a, v in consts_.items()}
            return 'if (!%s(e%s)) return 0;' % (vname(callee, env2), (', ' + args) if args else ''), MAXLEN.get(vname(callee, env2), INF)
        st['tabcalls'] += 1
        idx = ''.join('[(%s) ? 1u : 0u]' % e_ if vals == [0, 1] else '[%s]' % e_ for (a, vals), e_ in zip(callee.axes, axv.values()))
        return ('if (!jem_%s_tab%s(e%s)) return 0;' % (callee.name, idx, (', ' + args) if args else ''),
                max((MAXLEN.get(vname(hh, ev), INF) for hh, ev, _ in plans if hh is callee), default=INF))   # 표 호출 — 축 값 전부의 최대
    # 함수
    order = [h for h in helpers.values() if not getattr(h, 'inline', False)]
    # 헬퍼 변종마다 낼 수 있는 최대 바이트 — 호출을 가로지르는 rel8 의 도달 증명에 쓴다 (DESIGN-JIT-EMIT-C §9.13).  부르는 헬퍼가 뒤에
    #   정의될 수 있으므로 값이 더 안 바뀔 때까지 되풀이한다 (모르면 무한 — 레시피 · 재료가 든 헬퍼).
    for _ in range(8):
        before = dict(MAXLEN)
        for hh, env, items in plans:
            om = [0]
            emit_items(items, env, hh, '    ', collections.Counter(), (), {'def': {}, 'defmx': {}, 'fix': {}, 'done': set(), 'decl': set()}, None, om)
            MAXLEN[vname(hh, env)] = om[0] if om[0] < INF else INF
        if MAXLEN == before: break
    for h in order:
        sig = ', '.join('%s %s' % (t, n) if not t.endswith('*') else '%s%s' % (t, n) for n, t in h.args)
        C.append('')
        C.append('/* ── helper %s (축 %s) ── */' % (h.name, ', '.join('%s{%s}' % (a, ','.join(map(str, v))) for a, v in h.axes)))
        for hh, env, items in plans:
            if hh is not h: continue
            st = collections.Counter()
            lab = {'def': {}, 'defmx': {}, 'fix': {}, 'done': set(), 'decl': set()}
            body = emit_items(items, env, h, '    ', st, (), lab)
            for nm, fx in lab['fix'].items():
                for q in range(len(fx)):
                    if ('jem_J_%s_%d' % (nm, q)) not in lab['done']: die('%s: 레이블 %s 가 없다' % (h.name, nm))
            C.append('static inline __attribute__((always_inline)) int %s(jit_emit_t *e%s)' % (vname(h, env), (', ' + sig) if sig else ''))
            C.append('{')
            C.extend('    enum { %s = %d };' % (a, env[a]) for a, _ in h.axes)
            C.extend('    (void)%s;' % n for n, _ in h.args)
            C.append('    UINT8 *jem_p = e->buf + e->len;')
            C.extend('    UINT8 *%s = (UINT8 *)0;' % v for v in sorted(lab['decl']))
            C.extend(body)
            C.append('    e->len = (UINT32)(jem_p - e->buf);')
            C.append('    return %s;' % ('!e->overflow' if st['recipes'] or st['hcalls'] else '1'))   # 레시피 · 헬퍼가 세운 표식은 호출자에게
            C.append('}')
            report.append('%s: 덩어리 %d (%d B) · 값 자리 %d · 문맥 %d · 런타임 분기 %d · 재료 %d · 레시피 %d · 헬퍼 호출 %d (표 색인 %d)' %
                          (vname(h, env), st['runs'], st['bytes'], st['fields'], st['ctx'], st['branches'], st['mats'], st['recipes'], st['hcalls'], st['tabcalls']))
        # 표
        sig_t = ', '.join(t for _, t in h.args)
        dims = ''.join('[%d]' % len(v) for _, v in h.axes)
        def nest(k, env):
            if k == len(h.axes): return vname(h, env)
            a, vals = h.axes[k]
            if vals != list(range(len(vals))): die('축 %s 의 값은 0 부터 이어져야 한다 (표 색인)' % a)
            return '{ ' + ', '.join(nest(k + 1, dict(env, **{a: v})) for v in vals) + ' }'
        C.append('static int (*const jem_%s_tab%s)(jit_emit_t *%s) = %s;' % (h.name, dims, (', ' + sig_t) if sig_t else '', nest(0, {})))
    C[2:2] = ['static const UINT8 %s[8] = { %s };   /* 게스트 레지스터 색인 → 바이트 XOR */' % (n, ', '.join('0x%02X' % x for x in t)) for t, n in RT.items()]
    if any('jlink_material_t *const jm_' in l for l in C):
        C[2:2] = ['_Static_assert(JLINK_MAT_MAX + 1u <= %du, "jemgen: 재료 자리의 최대 (rel8 도달 증명) 가 JLINK_MAT_MAX 보다 작다 — MAT_BOUND 를 키워라");' % MAT_BOUND]
    if MATS or MX87[0]:                                                  # 정적 재료 — 시작할 때 한 번 만든다 (r11 꼴도 같이)
        mi = ['/* 정적 재료 (!mat … !mat_desc) — 방출 함수는 주소만 넘긴다 */']
        if MATS: mi.append('static jlink_material_t jem_%s_mat_[%d], jem_%s_mat_r_[%d];' % (STEM, len(MATS), STEM, len(MATS)))
        if MX87[0]: mi.append('static jlink_material_t jem_%s_x87_[8][8], jem_%s_x87_r_[8][8];   /* [옵코드 D8..DF][ModRM reg] */' % (STEM, STEM))
        mi.append('static void jem_%s_mat_init(void)' % STEM)
        mi.append('{')
        for key, i in MATS.items():
            m_ = '&jem_%s_mat_[%d]' % (STEM, i)
            mi.append('    jmat_begin(%s); %s jmat_seal(%s, &jem_%s_mat_r_[%d]);' % (m_, ' '.join(x.replace('M', m_, 1) for x in key), m_, STEM, i))
        if MX87[0]:
            mi.append('    for (unsigned o_ = 0; o_ < 8u; o_++)')
            mi.append('        for (unsigned r_ = 0; r_ < 8u; r_++) {')
            mi.append('            jlink_material_t *m_ = &jem_%s_x87_[o_][r_];' % STEM)
            mi.append('            jmat_begin(m_); (void)jmat_x87(m_, (UINT8)(0xD8u | o_), (UINT8)((r_ << 3) | 6u)); jmat_seal(m_, &jem_%s_x87_r_[o_][r_]);' % STEM)
            mi.append('        }')
        mi.append('}')
        C[2:2] = mi
    return '\n'.join(C) + '\n', '\n'.join(report) + '\n'

def main():
    global STEM, WINSEG
    a = sys.argv[1:]
    if '--winseg' in a: WINSEG = True; a.remove('--winseg')
    STEM = re.sub(r'\W', '_', os.path.splitext(os.path.basename(a[0]))[0]) if a else ''
    if len(a) < 2: die(__doc__)
    consts, helpers = parse(a[0])
    consts.update(eval_cconst())
    c, rep = gen(consts, helpers)
    # 앞 선언 (표 원소 꼴 · 쓰이지 않는 것) 은 지운다 — 표가 정의 뒤에 오므로 필요 없다
    c = '\n'.join(l for l in c.split('\n') if not l.endswith('__fn(jit_emit_t *e') and '__fn(' not in l) + '\n'
    open(a[1], 'w').write(c)
    if '--report' in a: open(a[a.index('--report') + 1], 'w').write(rep)

main()
