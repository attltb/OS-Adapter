"""dslc 드라이버 — 파싱 → 검사 → 산출물.

산출물:
  · `--out-emit`     proc 방출 함수 (build/dsl_*_emit.inc)
  · `--out-sigvocab` 시그니처 어휘 헤더 (소유자 = types.dsl + prelude.dsl)

★계약은 «손으로 적는 절» 이 아니라 검사기가 본문에서 유도한 것이다.  백엔드가
이걸 읽는다 — 특히 `raises` 의 **순서**(본문의 `raise` 순서가 곧 아키텍처의 폴트
우선순위다)와 `may_fault`(폴트 가능 접근 — `commit` 뒤로 못 간다)는 백엔드가
재배열·제거하면 안 되는 계약이다.
"""

import json
from . import dslast as A
import os
import sys

from .lexer import DslError
from .parser import parse
from .check import Checker
from .embackend import EmBackend


def _resolve_includes(prog, src, seen=None):
    """`include` 를 **AST 로** 합친다.

    ★헤더가 내놓는 것은 «어휘» 다: axis · type · place · const · fn · family.  자리 레인 proc 은
      헤더에 못 온다 — 두 파일이 같은 proc 을 내면 어느 산출물의 것인지가 흐려진다.
    ★같은 파일을 두 번 포함해도 한 번만 합친다 (경로로 센다).
    ★순환은 «거절» 한다 — 조용히 도는 것보다 낫다."""
    import os
    from .lexer import DslError
    seen = seen if seen is not None else {os.path.realpath(src)}
    base = os.path.dirname(os.path.abspath(src))
    for (path, tk) in getattr(prog, "includes", []):
        full = path if os.path.isabs(path) else os.path.join(base, path)
        real = os.path.realpath(full)
        if real in seen:
            continue                       # 이미 합쳤다 (또는 자기 자신)
        if not os.path.exists(full):
            raise DslError("`include \"%s\"` — 그 파일이 없다 (%s 기준)"
                           % (path, base), tk)
        seen.add(real)
        sub = parse(open(full, encoding="utf-8").read(), full)
        if sub.place_procs:
            raise DslError("`include \"%s\"` — 헤더에 자리 레인 proc 이 있다.  헤더는 «어휘»"
                           "(axis · type · fn · family)다" % path, tk)
        _resolve_includes(sub, full, seen)
        # ★앞에 붙인다 — 헤더가 «먼저» 선언된 것으로 읽히게 한다
        prog.axes = sub.axes + prog.axes
        prog.types = sub.types + prog.types
        prog.fns = sub.fns + prog.fns
        prog.families = sub.families + prog.families
        prog.places = sub.places + prog.places
        prog.consts = sub.consts + prog.consts
        # ★런타임 «그릇» 대응표도 헤더에서 온다 — `types.dsl` 이 소유한다.
        prog.carriers = sub.carriers + prog.carriers
        prog.procs = getattr(sub, "procs", []) + getattr(prog, "procs", [])     # §proc
        prog.leaves = getattr(sub, "leaves", []) + getattr(prog, "leaves", [])
    return prog


def _opproc_decls(prog):
    """★§opproc — 자리 레인 proc `proc 이름_p<축>(역할 인자) -> u64 opcall { … }` (파서가 몸 `PlaceProc` 으로 푼다) 마다 proc 을
    `이름_p<같은 빌드 축>()` 으로 등록한다.  몸은 calc 가 proc 모드로 내린다 (embackend `opproc_lines`)."""
    from . import dslast as A
    from .lexer import DslError
    for op in prog.place_procs:
        tps = [p for p in op.params if p.binding == "translate"]
        # ★`()` 인수의 규칙 (§opproc):
        #   · `seg: seg_num`        — 굽기 열쇠 (proc 을 세그먼트마다)
        #   · 먼 포인터(`farptr_h`) — 메모리 자리: 셸이 EA «오프셋» 을 런타임 인자로 · 세그먼트는 굽기 열쇠
        #   · 피연산자(`opnd`)      — 레지스터 자리: proc 의 쓰기는 «결과» 로 나가고 셸이 받아 쓴다
        #                             즉치 자리: 셸이 «값 인자» 로 넘긴다 (vcpu `parg` 칸 — 피연산자 번호 N → parg N)
        #   · 다음 명령 주소(`IPVAL` 읽기) — 셸이 값 인자로 (parg 2) · `IPVAL` 쓰기 = «결과» (셸이 rip 에 쓴다)
        #   · 세그먼트 레지스터(`sreg_h`) — 굽기 열쇠
        #   열쇠는 하나까지.  그 밖의 번역 시점 구멍은 못 간다.
        def _memopnd(p):
            # 메모리 «피연산자» (`opnd<k, w>` 의 k 가 MEM 하나뿐인 축) — 먼 포인터와 같은 메모리 열쇠 (RMW 류)
            ta = (getattr(p, "type_args", None) or [None])[0]
            if p.type_name != "opnd" or not isinstance(ta, A.Name):
                return False
            ax = next((q for q in op.params if q.binding == "build" and q.name == ta.id), None)
            return ax is not None and list(getattr(ax, "subset", None) or []) == ["MEM"]
        def _regopnd(p):
            ta = (getattr(p, "type_args", None) or [None])[0]
            if p.type_name != "opnd" or not isinstance(ta, A.Name):
                return False
            ax = next((q for q in op.params if q.binding == "build" and q.name == ta.id), None)
            return ax is not None and list(getattr(ax, "subset", None) or []) == ["REG"]
        keys = [p for p in tps if p.type_name in ("seg_num", "farptr_h", "sreg_h") or _memopnd(p)]
        others = [p for p in tps if p.type_name not in ("seg_num", "farptr_h", "sreg_h", "opnd")]
        if len(keys) > 1 or others:
            raise DslError("proc `%s`: `()` 인수는 열쇠(세그먼트·먼 포인터) 하나와 레지스터 피연산자만 proc 판으로 간다" % op.name, op.tok)
        pr = A.Proc(op.tok, op.name + "_p", [p for p in op.params if p.binding == "build"], list(keys), "u64", op.body)
        pr.opcall = True
        pr.opop = op
        pr.segkey = bool(keys)
        pr.memkey = bool(keys) and (keys[0].type_name == "farptr_h" or _memopnd(keys[0]))
        pr.idxkey = bool(keys) and keys[0].type_name == "sreg_h"
        # ★메모리 «피연산자» 열쇠 + 레지스터만인 피연산자 = 레지스터 번호도 열쇠
        pr.regkey = bool(keys) and _memopnd(keys[0]) and any(_regopnd(p) for p in tps)
        if pr.regkey:
            pr.idxkey = True
        pr.keyopnd = tps.index(keys[0]) if keys else 0
        prog.procs = list(getattr(prog, "procs", [])) + [pr]
    return prog


def compile_text(text, src):
    prog = _resolve_includes(parse(text, src), src)
    ck = Checker(prog)
    contracts = ck.run()
    if not ck.errors:
        _opproc_decls(prog)
    return prog, ck, contracts


def main(argv):
    import argparse
    ap = argparse.ArgumentParser(prog="dslc",
                                 description="게스트 명령 의미론 DSL 컴파일러")
    ap.add_argument("source")
    ap.add_argument("--out-emit", help="emitter C 산출물 경로")
    ap.add_argument("--out-sigvocab",
                    help="시그니처 어휘 헤더 (소유자는 types.dsl+prelude.dsl)")
    ap.add_argument("--check-only", action="store_true")
    ap.add_argument("--quiet", action="store_true")
    a = ap.parse_args(argv)

    # ★어휘는 «소스와 무관» 하다 — 소유자가 둘로 고정이라 컴파일 전에 낼 수 있다.
    if a.out_sigvocab:
        from .sigvocab import emit as sigvocab_emit
        open(a.out_sigvocab, "w", encoding="utf-8").write(
            sigvocab_emit(os.path.dirname(os.path.abspath(a.source))))

    text = open(a.source, encoding="utf-8").read()
    try:
        prog, ck, contracts = compile_text(text, a.source)
    except DslError as e:
        sys.stderr.write("dslc: %s\n" % e)
        return 1
    if ck.errors:
        for m in ck.errors:
            sys.stderr.write("dslc: %s\n" % m)
        sys.stderr.write("dslc: 검사 실패 — 에러 %d 개\n" % len(ck.errors))
        return 1

    nspec = sum(len(v) for v in contracts.values())
    nfspec = sum(len(v) for v in ck.fn_contracts.values())
    # ★«구별되는» 특수화 — 그 특수화가 «실제로 본» 축만으로 접은 수.
    ndist = _distinct(contracts) + _distinct(ck.fn_contracts)
    if not a.quiet:
        sys.stderr.write("dslc: %s — op %d, 특수화 %d · fn %d, 특수화 %d "
                         "(구별 %d), 검사 통과\n"
                         % (a.source, len(prog.place_procs), nspec, len(prog.fns), nfspec,
                            ndist))
    # ── ★«겹 호출로 도는 것» 을 드러낸다 ─────────────────────────────────
    #
    # 겹 호출은 정확성을 안 깨지만 바깥에서 「인라인으로 내렸다」와 구별이 «안 된다».
    # 이 줄이 「**지금 무엇이 겹으로 도는가**」를 말한다.
    # ★번역 시점의 사실이다 — «얼마나 자주 도는가» 는 말하지 않는다.
    if not a.quiet:
        from .embackend import callprim_census
        _cp = callprim_census(prog)
        if _cp:
            sys.stderr.write(
                "dslc: %s — ★겹 호출로 도는 프리미티브 %d 종: %s\n"
                % (a.source, len(_cp), " ".join(n for (n, h) in _cp)))
    # ── ★§flags-native 게이트 — 인라인 호스트 형태는 호스트 명령과 그 플래그 사실을 대야 한다 ──
    #   못 대면 그 프리미티브가 조용히 파일 모드(비우기·섞기)로 떨어진다.  목록은 프리미티브 표 전체라
    #   소스와 무관하다 — 모든 호출에서 물고, 줄은 어휘를 내는 호출(prelude) 한 번만 찍는다.
    from .embackend import flag_census
    try:
        _fc = flag_census()
    except DslError as e:
        sys.stderr.write("dslc: %s\n" % e)
        return 1
    if a.out_sigvocab and not a.quiet:
        _nat = [n for (n, ok, _w) in _fc if ok]
        sys.stderr.write("dslc: §flags-native — 호스트 명령 하나로 게스트 플래그가 정확한 프리미티브 %d 종\n"
                         % len(_nat))
        for (n, ok, why) in _fc:
            if not ok:
                sys.stderr.write("dslc: §flags-native   파일 모드 %-10s — %s\n" % (n, why))
    if a.check_only:
        return 0
    if a.out_emit:
        try:
            emcode = EmBackend(prog, ck, contracts).emit(a.source)
        except DslError as e:
            sys.stderr.write("dslc: %s\n" % e)
            return 1
        open(a.out_emit, "w", encoding="utf-8").write(emcode)
    return 0


def _distinct(per_name):
    """특수화 중 «구별되는» 것의 수 — 본 축이 같고 값도 같으면 한 칸이다."""
    n = 0
    for per in per_name.values():
        keys = set()
        for sp, ctr in per:
            keys.add(frozenset((k, str(v)) for k, v in sp.bind.items()
                               if k in ctr.axes_read))
        n += len(keys)
    return n
