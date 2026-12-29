"""«런»(string · strio) proc 의 모양 유도 — AST 만 읽는다.

`for … in` 의 원소 규칙에서 「벌크가 되나 · 어느 토큰이 쓰이나 · MMIO 를 만지나」를
유도한다.  calc 레인(`calc.py`)이 문자열 런을 겹 호출로 내릴 때 읽는다.
"""

from . import dslast as A
from .check import PRIMS


def walk_stmts(stmts):
    """본문의 문장을 **중첩 블록까지** 순서대로 낸다 (`if` 의 두 팔 · `for` · `commit`).

    ★«런» proc 의 family 호출·토큰·`for` 가 `if` 안에 산다.  최상위만 훑던
      유도(「어느 자리를 쓰나」·「어느 토큰이 쓰이나」)가 그것을 못 봐 probe 방향이
      조용히 «읽기» 가 된다 — 그래서 한 걸음기로 모은다."""
    for st in stmts:
        yield st
        if isinstance(st, A.If):
            for x in walk_stmts(st.then.stmts):
                yield x
            if st.els is not None:
                for x in walk_stmts(st.els.stmts):
                    yield x
        elif isinstance(st, (A.ForIn, A.Commit)):
            for x in walk_stmts(st.body.stmts):
                yield x




def has_token(stmts):
    """본문(중첩 블록 포함)에 `token` 문이 있나 — «런» proc 의 표지.  ★토큰은
    `if !FLAG.DF and !FLAG.TF { … }` 안에 산다 — 최상위만 보면 못 본다."""
    for st in stmts:
        if isinstance(st, A.Token):
            return True
        if isinstance(st, A.If):
            if has_token(st.then.stmts) or (st.els is not None and has_token(st.els.stmts)):
                return True
        if isinstance(st, A.ForIn) and has_token(st.body.stmts):
            return True
    return False


RUN_ELEM_GONE = (
    "«런» 의 본문이 순수 이동이 아니다 — 원소마다 도는 런은 두 레인 다 «안 낸다» "
    "(2026-09-10 에 닫았다).  다시 열려면 `handlers.c` 의 `str_tok_put`/`str_tok_get` "
    "과 이 파일의 원소 루프 팔을 **같이** 되살려라"
)


def _run_argnames(forin):
    """짝 순회 본문의 family 호출이 «순회 변수» 를 어느 자리에 넘기나."""
    for st in forin.body.stmts:
        if isinstance(st, A.ExprStmt) and isinstance(st.expr, A.Call) \
                and isinstance(st.expr.fn, A.Name):
            return [getattr(a, "id", None) for a in st.expr.args]
    return []


def _run_assigns(forin, mem, fam):
    """짝 순회 본문의 «대입들» → [(대상 이름, 원천 이름|None)].

    ★★**표면이 둘이다** — 그리고 같은 사실이므로 한 함수가 둘 다 읽는다:
      · 펴기 전 — 본문에 family 호출이 그대로 있다 (`f(e, src)`).  형식 인자를
        멤버 본문에서 읽어 순회 변수/자리 이름으로 되짚는다.
      · 편 뒤 — `Mono` 가 이미 편다 (`e = src`).  되짚을 것이 없다.
    ★「어느 토큰이 쓰이나」가 곧 probe 의 **권한**이라, 두 표면이 갈리면 조용히
      다른 폴트가 되는 부류다."""
    body = list(forin.body.stmts)
    if body and all(isinstance(b, A.Assign) for b in body):
        return [(b.target.id if isinstance(b.target, A.Name) else None,
                 b.expr.id   if isinstance(b.expr,   A.Name) else None)
                for b in body]
    argnames = _run_argnames(forin)
    formals  = fam.formals if fam is not None else []

    def back(x):
        if not (isinstance(x, A.Name) and x.id in formals):
            return None
        pos = formals.index(x.id)
        return argnames[pos] if pos < len(argnames) else None

    return [(back(b.target), back(b.expr))
            for b in (mem.body if mem is not None else [])
            if isinstance(b, A.Assign)]


# ── ★★«런» 의 규칙 셋 ──────────────────────────────────────────────────────────
#
# 아래 셋은 두 표면(펴기 전 · 편 뒤)이 **같은 답**을 받아야 한다:
# 「어느 토큰이 쓰이나」(probe 의 권한 · 커밋 대상) · 「장치 런이 될 수 있나」 ·
# 「본문이 순수 이동이라 통째로 내릴 수 있나」.
# ★셋 다 **본문에서 유도**한다 (선언이 아니다) — 이 언어의 규칙이고
#   `str_is_write` 와 같은 자리다.
# ★장치 프리미티브 → 「그 자리를 쓰나」.  `str_is_write`(원소)와 «런» 의 쓰기 판정이
#   같은 표를 본다 — 두 곳이 각자 적으면 INS 런이 «읽기» 로 probe 한다.
STRIO_PRIMS = {"strio_in": True, "strio_out": False}


def _run_port(forin, mem, fam):
    """★«런» 의 본문이 **장치 프리미티브 하나**(`strio_in(e)`)인가 → (프리미티브, 순회 변수).

    ★표면이 둘이다 (`_run_assigns` 와 같은 사정):
      · 편 뒤 — `Mono` 가 멤버를 이미 펴서 본문이 `strio_in(e)` 그 자체다.
      · 펴기 전 — 본문은 `f(e)` 이고 프리미티브는 멤버 본문에 있다.  형식 인자를
        되짚어 순회 변수를 찾는다."""
    body = list(forin.body.stmts)
    if len(body) != 1 or not isinstance(body[0], A.ExprStmt) \
            or not isinstance(body[0].expr, A.Call) \
            or not isinstance(body[0].expr.fn, A.Name):
        return None
    call = body[0].expr
    if call.fn.id in STRIO_PRIMS:
        a0 = getattr(call.args[0], "id", None) if call.args else None
        return (call.fn.id, a0)
    if mem is None or fam is None:
        return None
    argnames = [getattr(a, "id", None) for a in call.args]
    for st in mem.body:
        if isinstance(st, A.ExprStmt) and isinstance(st.expr, A.Call) \
                and isinstance(st.expr.fn, A.Name) and st.expr.fn.id in STRIO_PRIMS:
            f0 = getattr(st.expr.args[0], "id", None) if st.expr.args else None
            pos = fam.formals.index(f0) if f0 in fam.formals else -1
            return (st.expr.fn.id,
                    argnames[pos] if 0 <= pos < len(argnames) else None)
    return None


def _run_cmp(forin, mem, fam):
    """★«scan» 본문의 비교 `flags(a - b)` → (왼쪽 이름, 오른쪽 이름) · 아니면 None.

    표면이 둘이다 (`_run_assigns` 와 같은 사정): 편 뒤는 Mono 가 편 `flags(a - b)`
    그 자체이고, 펴기 전은 `f(x, y)` 호출이라 멤버 본문의 형식 인자로 되짚는다."""
    body = list(forin.body.stmts)
    if len(body) != 1 or not isinstance(body[0], A.ExprStmt) \
            or not isinstance(body[0].expr, A.Call) or not isinstance(body[0].expr.fn, A.Name):
        return None
    call = body[0].expr

    def sub_names(fl):
        if not (isinstance(fl, A.Call) and isinstance(fl.fn, A.Name) and fl.fn.id == "flags"
                and len(fl.args) == 1 and isinstance(fl.args[0], A.Binary) and fl.args[0].op == "-"):
            return None
        l, r = fl.args[0].lhs, fl.args[0].rhs
        if not (isinstance(l, A.Name) and isinstance(r, A.Name)):
            return None
        return (l.id, r.id)

    if call.fn.id == "flags":                       # 편 뒤 (Mono 가 폈다)
        return sub_names(call)
    if mem is None or fam is None:
        return None
    argnames = [getattr(a, "id", None) for a in call.args]
    for st in mem.body:                             # 펴기 전 — 멤버 본문에서 되짚는다
        if isinstance(st, A.ExprStmt):
            nm = sub_names(st.expr)
            if nm is None:
                continue
            def back(x):
                if x not in fam.formals: return None
                pos = fam.formals.index(x)
                return argnames[pos] if pos < len(argnames) else None
            return (back(nm[0]), back(nm[1]))
    return None


def scan_cont_zf(cond):
    """`for … while <조건>` 의 조건 → 「ZF 가 서 있는 동안 계속」이면 True · `!FLAG.ZF` 면 False.
    다른 모양은 None (거절 — 이 어휘가 받는 조건은 REPE/REPNE 의 ZF 둘뿐이다)."""
    neg = False
    while isinstance(cond, A.Unary) and cond.op == "!":
        neg = not neg; cond = cond.arg
    if isinstance(cond, A.Field) and isinstance(cond.base, A.Name) \
            and cond.base.id == "FLAG" and cond.name == "ZF":
        return not neg
    return None


def run_bulk_shape(forin, mem, fam):
    """★★«런» 의 본문이 **순수 이동**인가 — 그러면 통째로 내릴 수 있다 (E 단).

    토큰이 「한 페이지 · RAM · 연속 · 정렬 · 겹치지 않음」을 이미 증명했으므로,
    원소를 하나씩 옮기는 것과 통째로 옮기는 것이 **관측상 같다**.  ∴ 이건
    최적화가 아니라 그 증명의 **따름정리**다 — 백엔드가 정당화할 것이 없다.

    → ("copy", 쓰는 이름, 읽는 이름) · ("fill", 쓰는 이름, 원천 이름)
      · ("port", 토큰 이름, 프리미티브 이름) · None
    ★계산이 있는 부류(CMPS/SCAS)는 None 이다 — 플래그가 원소마다 갱신되므로
      «통째로» 가 같은 뜻이 아니다.  그 판정을 **모양으로** 한다.
    ★★«port» (REP INS/OUTS, 2026-09-11) — 본문이 장치 프리미티브 하나다.  여기서
      «통째로» 의 근거가 한 칸 다르다: 메모리 쪽은 토큰의 증명이고, 포트 쪽은
      벌크가 하드웨어와 **같은 순서로 N 번** 친다(순서 보존).  ∴ 역시 하나씩과
      관측상 같다 — 다만 그 벌크는 memcpy 가 아니라 `str_tok_port` 다."""
    v2t = dict(zip(forin.vars, forin.tokens))
    # ★★«scan» — 본문이 플래그만 내는 비교이고 `while <ZF>` 로 멈춘다.
    #   벌크(`str_tok_scan`)가 원소마다 그 비교를 되풀이하고 멈춘 원소까지의 수를 낸다 —
    #   마지막 원소의 플래그가 남으므로 원소마다 돈 것과 관측상 같다 (REPE/REPNE CMPS/SCAS).
    #   → ("scan", 길이를 정하는 토큰, 왼쪽, 오른쪽, ZF 로 계속?)  왼쪽/오른쪽은 토큰 이름이거나
    #     («토큰이 아니면») 레지스터 자리 이름 (SCAS 의 누산기).
    if getattr(forin, "cond", None) is not None:
        nm = _run_cmp(forin, mem, fam)
        cz = scan_cont_zf(forin.cond)
        if nm is None or cz is None or nm[0] is None or nm[1] is None:
            return None
        ln, rn = nm
        if ln not in v2t and rn not in v2t:
            return None                  # 적어도 한쪽은 토큰이어야 «런» 이다
        return ("scan", forin.tokens[-1], v2t.get(ln, ln), v2t.get(rn, rn), cz,
                ln in v2t, rn in v2t)
    pr = _run_port(forin, mem, fam)
    if pr is not None:
        prim, vn = pr
        if vn not in v2t:
            return None                  # 프리미티브의 인수가 순회 변수가 아니다
        return ("port", v2t[vn], prim)
    a = _run_assigns(forin, mem, fam)
    if len(a) != 1:
        return None                      # `d = s` 하나가 아니면 통째로 못 낸다
    dn, sn = a[0]
    if dn is None or sn is None:
        return None
    # ★원천이 토큰이 «아니면» 원소마다 같은 값이다 — 자리가 레지스터라 런이
    #   그것을 못 바꾼다(토큰은 메모리다).  ∴ 한 번 읽어 채운다.
    # ★★목적지가 토큰이 «아니면»(REP LODS 의 누산기) 원소마다 덮어써 **마지막 원소**만 남는다 —
    #   앞 원소들의 읽기는 토큰의 증명(RAM · 한 페이지)이 이미 «폴트 없음» 을 보장하므로
    #   마지막 하나만 읽는 것과 관측상 같다.  → ("last", 자리 이름, 토큰).
    if sn in v2t and dn not in v2t:
        return ("last", dn, v2t[sn])
    return ("copy" if sn in v2t else "fill",
            v2t.get(dn, dn), v2t.get(sn, sn))


def run_mmio_tokens(op, mem, fam):
    """→ «장치 런» 이 될 수 있는 토큰 이름들.  판정은 **하강의 모양**이다."""
    out = set()
    for st in walk_stmts(op.body.stmts):
        if not isinstance(st, A.ForIn) or len(st.tokens) not in (1, 2):
            continue
        sh = run_bulk_shape(st, mem, fam)
        # ★copy 의 쓰는 토큰 · fill 의 쓰는 토큰 — 둘 다 «장치 런» 이 될 수 있다.
        #   copy 는 원천의 호스트 버퍼를 넘기고, fill 은 헬퍼가 값으로 채운 임시
        #   버퍼를 넘긴다 (`jit_helper_str_fill` 의 mmio 갈래).  둘 다 장치가
        #   사양하면 «아무것도 안 쓰였다» 로 원소 경로에 떨어진다 (§탈출).
        if sh is not None and sh[0] in ("copy", "fill"):
            out.add(sh[1])
        continue
    return out


def run_written_tokens(op, mem, fam):
    """★«런» proc 에서 **어느 토큰이 쓰이나** — 짝 순회의 본문에서 유도한다.

    선언이 아니라 본문에서 유도하는 것이 이 언어의 규칙이다 (`str_is_write` 와
    같은 자리).  다만 여기서는 대입의 대상이 **순회 변수**라 토큰으로 되짚는다."""
    out = set()
    for st in walk_stmts(op.body.stmts):
        if not isinstance(st, A.ForIn):
            continue
        v2t = dict(zip(st.vars, st.tokens))
        # ★장치 프리미티브가 쓰는 자리 — 대입이 아니라 표(`STRIO_PRIMS`)가 진다
        #   (`strio_use` 가 원소에 대해 하는 그 규칙).
        pr = _run_port(st, mem, fam)
        if pr is not None:
            if STRIO_PRIMS.get(pr[0]) and pr[1] in v2t:
                out.add(v2t[pr[1]])
            continue
        for (dn, _sn) in _run_assigns(st, mem, fam):
            if dn in v2t:
                out.add(v2t[dn])
    return out


