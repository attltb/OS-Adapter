"""CALC — «스크래치 값» 위의 선형 프로그램.

기존 L2 셰이프는 「자리 읽기 N → 프리미티브 «한 번» → 되쓰기」다.  그 모양이
못 담는 본문이 여기로 온다:

    지역 변수(`var`) · 그 위의 산술 · 런타임 `if`

셋은 따로 열 수 있는 기능이 아니라 **한 덩어리**다.  산술은 중간값을 놓을 데가
있어야 하고, 분기는 조건부로 고칠 대상이 있어야 한다.  그래서 셋 중 하나만
열어도 쓸 데가 없다.

★본문에 셋 중 하나라도 있을 때만 이리로 오고, 없으면 L2 가 그대로 간다.

★레지스터 규약: 자리 접근(`load_lines`/`store_lines`)이 RAX·RCX·RDX·RSI·RDI 를
  규약으로 쓰고 겹 호출은 그 다섯을 통째로 깬다.  ∴ 지역 변수는 R8–R11 에
  앉히고, 식의 중간값만 RCX/RDX 를 빌려 쓴다 (자리 접근 사이에서만 산다).
"""

from . import dslast as A
from .lexer import DslError
from .check import ARITH_FLAGS


# 지역 변수가 사는 칸 — 자리 접근 규약과 안 겹친다.
VAR_REGS = ["JR_R8", "JR_R9", "JR_R10", "JR_R11"]
# 식의 중간값 — 한 식 안에서만 산다.
TMP_REGS = ["JR_RCX", "JR_RDX"]

# `je_alu_rr`/`je_alu_ri` 의 그룹 1 확장 번호.
ALU = {"+": "JALU_ADD", "-": "JALU_SUB", "&": "JALU_AND",
       "|": "JALU_OR",  "^": "JALU_XOR"}
# `je_shift_ri`/`je_shift_cl` 의 확장 번호.  ★`>>` 는 **SHR(논리)** 다 — 산술은
# 연산자 `asr` 이고 그 갈림이 소스에 보인다 (`check.py` §PRIMS 의 주석).
SHIFT = {"<<": 4, ">>": 5}

# ★★순수 «값» 연산자 — 여기서 인라인된다 (족 프리미티브와 갈린다).
VAL_PRIMS = ("sext", "zext", "asr", "lin")
# ★빌드 상수끼리만 접는 산술 — 호스트 명령으로 «내리지» 않는다.
MULDIV = ("*", "/", "%")

# 비교 → 호스트 조건 코드.  게스트 상태값(CPL·IOPL·CR 비트)은 부호가 없으므로
# **부호 없는** 코드를 쓴다.
CC_TRUE  = {"==": 0x4, "!=": 0x5, "<": 0x2, "<=": 0x6, ">": 0x7, ">=": 0x3}
CC_FALSE = {"==": 0x5, "!=": 0x4, "<": 0x3, "<=": 0x7, ">": 0x6, ">=": 0x2}


# ★★이 레인이 «내릴 줄 아는» 프리미티브 형태 — **여기가 단일 출처다**.  거절
#   문구도, 「이 특수화를 못 낸다」의 판정도 이 표를 본다.  그 밖은 겹 호출이든
#   인라인이든 갈래가 없다.
#   · `modeq` — 모드 조회 (값 자리)
#   · `bit`   — `bt`/`bts`/`btr`/`btc`.  인라인 호스트 명령 하나 + CF 커밋
#               (`bit_prim`).  겹 호출이 아니라서 이 레인이 낼 수 있다.
#   · `stimm` — «효과» 프리미티브 (문 자리)
#   · `spadd`/`spset` — SP 산술 (문 자리) — 인라인 바이트 (`je_sp_add_r`/`je_sp_set_r`)
#   · `dtr`   — GDTR/IDTR 적재 (문 자리) — 인라인 바이트 (`je_dtr_load`)
CALC_FORM_VALUE = ("modeq", "bit")
CALC_FORM_STMT = ("stimm", "spadd", "spset", "dtr", "pace_rep")
# ★★`flags(…)` 가 받을 수 있는 «안쪽» 형태 — **이 레인에서 게스트 플래그를 실제로
#   커밋하는** 것만이다.  `bit` 는 `bit_prim` 이 명령 직후에 커밋한다.
#   ★★ALU 기본형은 여기 **없다**: calc 의 `binary()` 는 `je_alu_rr` 만 내고 게스트
#     플래그를 안 섞는다.  `flags(cmp(a, b))`(SCAS/CMPS)를 받아 주면 **플래그가
#     조용히 사라진다** — 값이 없는 문이라 아무 데서도 안 걸린다.  ∴ 안 받는다.
CALC_FORM_FLAGS = ("bit",)


# ── ★§sp-undo — 「이 몸은 머리에서 (k, SP) 를 적어야 하나」 ────────────────────
#
# 실기는 폴트 난 명령을 **재시작**하고 SP 는 그대로다.  그런데 SP 를 «먼저» 커밋하고
# 그 뒤에 폴트할 수 있는 걸음이 오는 명령이 있다 — `pop [mem]`(SP 올린 뒤 목적지 #PF) ·
# `pop ss`(적재 #GP) · PUSHA/POPA(슬롯 k 에서 #SS, 앞 슬롯의 SP 커밋은 이미 났다).
# 디스패처가 되돌리려면 «이 명령이 시작할 때의 SP» 가 적혀 있어야 하고, 그 자리는
# **몸의 첫 문장 앞**(kind 6 코드 구멍) 하나다.
# ★규칙: 문장 순서로 걸음을 훑어, **SP 를 만지는 첫 걸음**(SS:SP 접근 · `spset` · `spadd`)
#   «뒤» 에 **폴트할 수 있는 걸음**(메모리·세그먼트·스택 접근 · 겹 호출 · `raise`)이 하나라도
#   오면 참.  `pop reg`·`push`·`retn`·`leave` 는 거짓 — 커밋 뒤에 폴트가 없다.
FAULT_KINDS = ("MEM", "STK", "SEG", "SEGFIX", "STR", "FAR")
# ★§op-proc — 이 파일의 proc 이름 (EmBackend 가 프로그램을 받을 때 채운다).  자리 레인 몸의 proc 호출은 «폴트할 수 있는
#   걸음» 이다 (proc 이 실패하면 셸이 k 로 bail) — SP 를 먼저 만진 몸(팝 뒤 proc)은 머리에서 SP 를 적어야 한다.
PROC_NAMES = set()
PROC_STK = set()      # ★§stkproc — 몸에 `STK` 자리가 있는 proc (SP 를 만진 뒤 폴트할 수 있다 → 부르는 몸의 머리에서 §sp-undo)


def needs_sp_undo(sts, places):
    """`places`: 이름 → dict(kind, stkb …) — emitter 가 안 자리 표."""
    ev = []       # (sp_touch, can_fault) — 문장 순서

    def acc(nm):
        p = places.get(nm)
        if not p:
            return
        k = p.get("kind")
        sp = (k == "STK" and p.get("stkb") != "BP")
        ev.append((sp, k in FAULT_KINDS))

    def expr(e):
        if isinstance(e, A.Name):
            acc(e.id); return
        if isinstance(e, A.Call) and isinstance(e.fn, A.Name):
            for a_ in e.args:
                expr(a_)
            if e.fn.id in ("spset", "spadd", "spset_s", "spadd_s"):
                ev.append((True, False))
            elif e.fn.id in PROC_STK:
                ev.append((True, False)); ev.append((False, True))   # ★§stkproc — 안에서 SP 를 커밋하고 다음 슬롯이 폴트한다
            elif e.fn.id in PROC_NAMES:
                ev.append((False, True))          # ★§op-proc — proc 실패 = bail
            else:
                from .embackend import prim_emit
                try:
                    pe = prim_emit(e.fn.id)
                except DslError:
                    pe = None
                if pe is not None and pe.get("form") == "callprim" and pe.get("ret") != "value":
                    ev.append((False, True))
            return
        if isinstance(e, A.Node):
            for sl in A._slots_of(type(e)):
                v = getattr(e, sl, None)
                if isinstance(v, A.Node):
                    expr(v)
                elif isinstance(v, list):
                    for x in v:
                        if isinstance(x, A.Node):
                            expr(x)

    def walk(sts_):
        for st in sts_:
            if isinstance(st, A.Assign):
                expr(st.expr)
                if isinstance(st.target, A.Name):
                    acc(st.target.id)
                else:
                    expr(st.target)
            elif isinstance(st, A.If):
                expr(st.cond)
                walk(st.then.stmts)
                if st.els is not None:
                    walk(st.els.stmts)
            elif isinstance(st, (A.Raise, A.Unmodeled)):
                ev.append((False, True))
            elif isinstance(st, A.Place):
                pass          # 선언은 접근이 아니다
            else:
                for sl in A._slots_of(type(st)):
                    v = getattr(st, sl, None)
                    if isinstance(v, A.Node):
                        expr(v)
                    elif isinstance(v, list):
                        for x in v:
                            if isinstance(x, A.Node):
                                expr(x)
    walk(list(sts))
    first = next((i for i, (sp, _f) in enumerate(ev) if sp), None)
    if first is None:
        return False
    return any(f for (_sp, f) in ev[first + 1:])


def unlowerable_prim(sts):
    """이 본문에서 calc 레인이 **못 내리는** 프리미티브 → `(이름, 형태)` · 없으면 None.

    ★★거절을 «예상» 으로 바꾸는 자리다.  `modeq`/`stmt` 의 거절은 **던진다** —
      그러면 그 특수화만 건너뛸 수가 없고 proc 이 통째로 죽는다.  ∴ 낼 수 «있나» 를
      미리 물어, 못 내는 특수화는 **이름 있는 이유**로 골격만 낸다.
    ★에러를 «삼키는» 것이 아니다: 여기서 못 봤는데 내리다 죽으면 그건 여전히
      던진다.  이 함수는 아는 것만 미리 말한다."""
    from .embackend import PRIM_ALIAS, prim_emit
    from .check import PRIMS
    from .embackend import PRIM_HELPER
    from .embackend import EmBackend as _EB
    bad = []

    def walk(n):
        if isinstance(n, list):
            for x in n:
                walk(x)
            return
        if hasattr(n, "stmts"):
            for y in n.stmts:
                walk(y)
            return
        if not isinstance(n, A.Node):
            return
        if isinstance(n, A.Call) and isinstance(n.fn, A.Name) and n.fn.id in _EB.PRIM_CTX:
            return            # ★문맥 프리미티브 — 그 proc 의 문맥 조합마다 굽는 시점에 접힌다 (`ctxbind`)
        if isinstance(n, A.Call) and isinstance(n.fn, A.Name):
            nm = PRIM_ALIAS.get(n.fn.id, n.fn.id)
            if n.fn.id not in VAL_PRIMS and (nm in PRIMS or nm in PRIM_HELPER):
                try:
                    f = prim_emit(n.fn.id).get("form")
                except DslError:
                    f = None
                # ★★«겹 호출» 도 문 자리에 온다 (2026-09-09) — 코드 구멍 하나이고
                #   링커가 배치 시점에 채운다.  단 **인수가 폭 한 칸(`warg`)까지**인
                #   것만: 그 이상은 아직 이 레인에 갈래가 없다.
                # ★★그리고 «값 인수를 규약 자리로 나르는» 겹(`abi_args`)과 인수
                #   없는 겹도 (`ldgdt`·`halt`) — 갈래가 `stmt()` 에 있다.
                _ok_call = False
                if f == "callprim":
                    try:
                        _pe = prim_emit(n.fn.id)
                        _ok_call = ((bool(_pe.get("warg")) or bool(_pe.get("abi_args"))
                                     or not n.args)
                                    and not _pe.get("synth"))
                    except DslError:
                        _ok_call = False
                if (f not in CALC_FORM_VALUE and f not in CALC_FORM_STMT
                        and not _ok_call and not bad):
                    bad.append((n.fn.id, f))
        for sl in A._slots_of(type(n)):
            walk(getattr(n, sl, None))

    walk(list(sts))
    return bad[0] if bad else None



def flags_commit_mask(prim):
    """`flags(X)` 뒤에 섞을 마스크 — **L2 와 같은 규칙**이다.

    ★`hostf` 가 `None` 이면 «전부» 다 (호스트가 여섯을 다 쓴다).  `bit_prim` 이
      쓰던 `set(pe.get("hostf") or ())` 는 그 «없음» 을 빈 집합으로 접는 다른
      규칙이라, BT 처럼 `hostf` 를 밝힌 프리미티브에서만 우연히 맞는다.
      ∴ 여기서 L2(`emit_plan`)의 식을 그대로 쓴다 — 사본이 아니라 같은 함수다.
    ★이 형태가 플래그를 «직접» 썼으면(`skip_commit`) 섞지 않는다."""
    from .embackend import prim_emit, commit_mask, mask_expr
    pe = prim_emit(prim)
    if pe.get("skip_commit"):
        return None
    hf = pe.get("hostf")
    cm = commit_mask(prim)
    return mask_expr(cm & set(hf) if hf is not None else cm)

def unlowerable_flags(sts):
    """이 본문의 `flags(…)` 중 **이 레인이 못 내는** 것 → `(이름, 형태)` · 없으면 None.

    ★`flags(X)` 는 「X 를 계산하되 값은 버리고 플래그만 가져간다」다.  그래서 X 의
      내리기가 **게스트 플래그를 커밋해야** 뜻이 산다 — 안 그러면 값이 없는 문이라
      플래그가 조용히 사라진다.  ∴ `CALC_FORM_FLAGS` 밖은 못 낸다고 «미리» 말한다."""
    from .embackend import PRIM_ALIAS, prim_emit
    bad = []

    def walk(n):
        if isinstance(n, list):
            for x in n:
                walk(x)
            return
        if hasattr(n, "stmts"):
            for y in n.stmts:
                walk(y)
            return
        if not isinstance(n, A.Node):
            return
        if isinstance(n, A.Call) and isinstance(n.fn, A.Name) \
                and n.fn.id == "flags" and not bad:
            inner = n.args[0] if n.args else None
            f = None
            if isinstance(inner, A.Call) and isinstance(inner.fn, A.Name):
                try:
                    f = prim_emit(inner.fn.id).get("form")
                except DslError:
                    f = None
                nm = "`%s`" % inner.fn.id
                why = "형태 `%s`" % f
            elif isinstance(inner, A.Binary):
                # ★★`flags(d - s)`(SCAS/CMPS 의 `cmp`) — 안쪽이 **산술**이다.
                #   2026-09-09(문 B)에 열었다: 이 레인도 산술 «직후» 에 게스트
                #   플래그를 커밋한다 (`bit_prim` 이 CF 로 하던 것의 일반형이고,
                #   마스크 규칙은 L2 와 **같은 함수**에서 온다 — `flags_commit_mask`).
                #   ∴ `INFIX_PRIM` 에 있는 연산자는 통과시킨다.
                from .check import INFIX_PRIM
                if inner.op in INFIX_PRIM:
                    for sl in A._slots_of(type(n)):
                        walk(getattr(n, sl, None))
                    return
                nm = "산술 `%s`" % inner.op
                why = "그 연산자에 대응하는 프리미티브가 없다 (`INFIX_PRIM` 밖)"
            else:
                nm, why = "그 식", "형태를 모른다"
            if f not in CALC_FORM_FLAGS:
                bad.append((nm, why))
        for sl in A._slots_of(type(n)):
            walk(getattr(n, sl, None))

    walk(list(sts))
    return bad[0] if bad else None


def _name_reads(node, nm):
    """AST 안에서 이름 `nm` 을 «읽는» 자리 수 (`let nm = …` 의 선언 자신은 안 센다)."""
    n = 0
    if isinstance(node, (list, tuple)):
        return sum(_name_reads(x, nm) for x in node)
    if isinstance(node, A.Name):
        return 1 if node.id == nm else 0
    if not isinstance(node, A.Node):
        return 0
    for k in getattr(node, "__slots__", ()):
        if k == "tok":
            continue
        v = getattr(node, k, None)
        if isinstance(v, (A.Node, list, tuple)):
            n += _name_reads(v, nm)
    return n


def body_is_calc(op, cond=None, mono_body=None):
    """이 본문이 calc 경로인가 — `var`/`if`/자리 아닌 식/폴트 팔이 있으면 그렇다.

    ★★`cond` 를 주면 **축 판별 `if` 는 접어서** 본다 (`Mono.cond` 를 그대로 넘긴다).
      그것 없이는 `if dk is MEM { place … }` 처럼 «축이 고르는 자리» 를 적은 proc 이
      본문에 `if` 가 있다는 이유만으로 calc 레인으로 가고, 그 레인은 자리 접근을
      안 세워서 「자리 N 의 바인드 순번을 모른다」로 죽는다.
    ★★family 호출은 **안 편다** — 편 뒤에 보면 멤버 본문의 `d = d + s` 때문에
      특수화가 통째로 레인을 옮긴다.  이 판정이 보는 것은 «proc 몸» 이지 멤버
      본문이 아니다.
    ★★폴트 팔(`raise`/`unmodeled`)이 있으면 — **접히기 전의 본문에서** — calc 다.
      게이트(`if !if_writable() { raise #GP(0); }`)는 리얼모드에서 조건이 통째로 접혀
      사라지지만, 그 proc 은 어느 문맥에서든 같은 레인이어야 한다 (plan 레인은 거절 팔을
      모르는 모양이다).
    ★★`mono_body`(family 가 펴진 치환체)는 **모드 조회 대입** 하나만 본다 — `d = cr0()` 처럼
      멤버가 «모드 조회» 를 자리에 쓰면 calc 다 (plan 레인의 modeq 렌더는 파일 판뿐이라
      잔류 몸에서 거절된다).  그 밖의
      멤버 본문은 여전히 안 본다 (`alu2` 의 `d = d + s` 가 레인을 옮기면 안 된다)."""
    if _stmts_is_calc(op.body.stmts, cond):
        return True
    return mono_body is not None and _has_modeq_assign(mono_body)


def _has_modeq_assign(sts):
    from .check import PRIMS
    for st in sts:
        if isinstance(st, A.If):
            if _has_modeq_assign(st.then.stmts) or (st.els is not None and _has_modeq_assign(st.els.stmts)):
                return True
        if isinstance(st, A.Assign) and isinstance(st.expr, A.Call) \
                and isinstance(st.expr.fn, A.Name) and st.expr.fn.id in PRIMS:
            from .embackend import prim_emit
            try:
                if prim_emit(st.expr.fn.id).get("form") == "modeq":
                    return True
            except DslError:
                pass
    return False


def _has_exit(sts):
    for st in sts:
        if isinstance(st, (A.Raise, A.Unmodeled)):
            return True
        if isinstance(st, A.If):
            if _has_exit(st.then.stmts) or (st.els is not None and _has_exit(st.els.stmts)):
                return True
    return False


def _stmts_is_calc(sts, cond):
    if _has_exit(sts):
        return True
    from .check import PRIMS
    for st in sts:
        # ★문 자리의 «calc 형태» 프리미티브(`spadd(w)`·`spset(v)` — `CALC_FORM_STMT`) — plan 레인엔
        #   그 모양이 없다.  ★그 밖의 문 자리 프리미티브(x87·simd·ioport·겹 호출)는 plan 레인의
        #   것이다 — 통째로 calc 로 보내면 «못 낸다» 로 0 바이트가 된다.
        if isinstance(st, A.ExprStmt) and isinstance(st.expr, A.Call) \
                and isinstance(st.expr.fn, A.Name) and st.expr.fn.id in PRIMS:
            from .embackend import prim_emit
            try:
                if prim_emit(st.expr.fn.id).get("form") in CALC_FORM_STMT:
                    return True
            except DslError:
                pass
        if isinstance(st, A.If):
            c = cond(st.cond) if cond is not None else None
            if c is None:
                return True                # 런타임 조건 — calc 레인의 일이다
            blk = st.then if c else st.els
            if blk is not None and _stmts_is_calc(blk.stmts, cond):
                return True
            continue
        if isinstance(st, A.Let):
            return True
        if isinstance(st, A.Again):
            return True                    # ★되풀이 — calc 레인(에필로그 k)의 일이다
        if isinstance(st, A.Trace):
            return True                    # ★디버깅 겹 호출 — calc 레인의 모양이다
        # ★«런» — `token`/`for` 는 겹 호출과 그 거절 팔(런타임 분기)로 내려간다.
        #   그건 calc 레인의 모양이다 (plan 레인은 「값 하나 → 자리」다).
        if isinstance(st, (A.Token, A.ForIn)):
            return True
        if isinstance(st, A.Assign) and isinstance(st.expr, (A.Binary, A.Unary)):
            return True
    return False


class CalcGen:
    """본문 하나를 je_* 호출 줄로 편다.

    `be` 는 emit 백엔드다 — 자리 접근(`load_lines`/`store_lines`)과 폭·종류
    정보를 거기서 가져온다.  자리 규칙의 사본을 여기 다시 두지 않는다."""

    # ── ★★잔류 몸의 레지스터 규약 (docs/cpu/dsl/DESIGN-RESIDENCY.md §1-c) ──
    #
    # 고정 매핑에서 RAX/RCX/RDX/RBX 는 게스트의 집이라 스크래치가 못 된다.  잔류 몸의
    # calc 본문은 값 규약 레지스터를 **RSI**, 임시를 **RDI·R11**, 지역 값을 **R8~R10** 으로
    # 옮긴다.  REG 자리는 «집»(자리표시자 + REG 구멍)에서 곧장 읽고 쓰며, MEM 자리는
    # 앞/뒤 구멍(포인터 폼 — RSI 가 포인터, RDI 가 느린길 표식)으로 간다 — 그 둘은
    # 접근 «안에서만» 살고, 값은 임시를 칸에 대피시킨 뒤 R11 로 되받는다.
    # ★겹 호출 뒤엔 **집 여덟을 전부 되읽는다** (겹이 무엇을 썼든 파일이 정본이다).  그래서 겹이 있는 본문의 REG 쓰기는 **write-through**
    #   (집 + 파일) 다 — 되읽기가 이 본문의 쓰기를 되돌리지 않게.
    RES_VAL  = "JR_RSI"
    RES_TMP  = ["JR_RDI", "JR_R11"]
    RES_VARS = ["JR_R8", "JR_R9", "JR_R10"]
    RES_PH_W = ["JR_R12", "JR_R13", "JR_R14", "JR_R15"]     # w≥2 자리표시자 (REX 있음)
    RES_PH_B = ["JR_RBX", "JR_RDX", "JR_RCX", "JR_RAX"]     # w=1 자리표시자 (낮은 바이트, REX 없음)
    RES_HOME = ["JR_RAX", "JR_RCX", "JR_RDX", "JR_RBX", "JR_R12", "JR_R13", "JR_R14", "JR_R15"]   # 고정 매핑의 집

    def __init__(self, be, op, consts, places, W, seg, body=None, mem=None, res=False, res_wrap=False):
        self.be, self.op, self.W, self.seg = be, op, W, seg
        # ★§opproc — proc 으로 내린다: `done` = 상태 0 · `again` = 상태 1 (RSI) 로 몸 끝에 모이고, 접근 구멍은 굽는 자리에서
        #   곧장 푼다 (embackend `opproc_lines` 가 기록 줄을 바꾼다).  SMC 지연 bail 은 셸이 진다.
        self.procmode = False
        self.res_wrap = res_wrap      # ★R7 — 사본 = flush-8 → 원본 본문 → reload-8 (잔류로 못 낸 몸)
        # ★§flags-resident 규칙 1 — 중립 모드 (`neutral_lines`).  호스트 EFLAGS 를 게스트 산술 플래그로
        #   둔 채 내린다: 깨는 문은 괄호(`pushfq … popfq`)로 감싸고, 못 감싸면 `NeutralRollback`.
        self.neutral = False
        self.brk = 0                  # 최상위 문 안인가 (괄호는 최상위 문 단위)
        self.host_rd = False          # 산술 플래그를 호스트 EFLAGS 에서 읽었나 → 진입 요구 RD_ALL
        self.force_rd = False         # 다른 문맥 갈래가 요구하므로 이 갈래도 올린다 (`neutral_lines`)
        self.flagvar = {}             # 지역 값 → 그 값을 만든 조건 코드 (값 = 0/1 이 그 조건)
        self.res = bool(res)
        self.VAL = self.RES_VAL if self.res else "JR_RAX"
        self.TMP = list(self.RES_TMP) if self.res else list(TMP_REGS)
        # ★플래그 병합 헬퍼(`je_flags_merge_mask`)가 깨는 스크래치 — P2 뒤로 RSI·RDI 다.
        self.MERGE_CLOB = ("JR_RSI", "JR_RDI")
        self.res_ph = {}           # 자리 이름 → 자리표시자 (잔류 몸의 REG 자리)
        self.res_has_call = False  # 본문에 겹 호출이 있나 → REG 쓰기는 write-through
        # ★★본문은 «이미 특수화된» 것을 받는다 (`EmBackend.specialize`) — 이
        #   레인은 family 도 형식 인자도 모른다.  안 주면 proc 몸 그대로다
        #   (family 축이 없는 proc).
        self.body = list(op.body.stmts) if body is None else list(body)
        self.consts = consts          # 이름 → 빌드 상수
        self.places = places          # 이름 → dict(idx, kind, w)
        self.fns = {f.name: f for f in be.prog.fns
                    if getattr(f, "ret", None) == "bool"}
        # 술어를 펼 때 «인수 묶음» 을 쌓는다 (지금 쓰는 술어는 인수가 0 이지만,
        # 조용히 그 사실에 기대지 않는다).
        self.pscope = []
        # ★모드 조회의 «재사용».  한 명령이 도는 동안 CPL·IOPL·CR0·CR4·VM 은
        #   변하지 않으므로 (바꾸는 것은 이 명령 자신의 되쓰기뿐이다) 첫 사용에서
        #   레지스터에 담아 다시 쓴다.  술어를 인라인하면 같은 조회가 서너 번
        #   나오고, 그것이 그대로 바이트가 된다 — CLI 가 199 바이트였다.
        self.mcache = {}
        # ★번역 시점에 «값이 정해진» 모드 비트 (PE·VM).  블록 캐시 키에 있으므로
        #   한 번역본 안에서 고정이고, 그래서 여기서 **접힌다** — jcc 가 아니다.
        self.ctxbind = {}
        self.vars = {}                # 이름 → 집: 레지스터 이름 또는 ('let', i)
        self.var_w = {}               # 이름 → 폭 (자리에서 읽어 온 값만; 아니면 None)
        self.clobbered = {}           # 이름 → 「어느 겹을 건넜나」 (레지스터 집만)
        self.free = list(self.RES_VARS) if self.res else list(VAR_REGS)
        # ★§live — 수명 기반 배정 (사용자, 2026-09-29): 최상위 문장 단위로 «마지막 쓰임» 이 지난 이름의 집(레지스터·칸)을
        #   돌려받는다.  반복·`if` 안의 쓰임은 그 문장 전체가 끝나야 풀린다(보수적).  돌려받는 것은 배정기가 준 집뿐이다
        #   (`_owned` — proc 의 첫 인자 RSI 같은 규약 레지스터는 아니다).
        self._owned = set()
        self.free_slots = []
        if self.res:
            self._res_setup(places or {})
        # ── ★★산술 폭 — 리터럴 `4` 를 열여섯 곳에 굽지 않는다 ─────────────
        #
        # `cpuid.c` 는 게스트에게 `CX8` 을 알린다(`CMPXCHG8B` = 64 비트 값) — 폭 4 를
        # 박아 둘 수 없다.
        #
        # ★규칙: **산술 폭 = max(4, 이 본문의 가장 넓은 자리)**.  근거는
        #   「폭은 자리가 정한다」다 — `val` 은 자기 폭을 «선언» 하지 않지만,
        #   자리가 정한 폭이 무엇인지는 내리기가 **알아야** 한다.  하한이 4 인
        #   것은 x86-64 에서 32 비트 연산이 상위 절반을 0 으로 만들어 주는(그래서
        #   가장 싼) 형태이기 때문이다.
        # ★오늘 이 값은 어느 본문에서나 4 다 — 그래서 나가는 바이트가 안 변한다.
        # ★여기 «안» 드는 것 둘: EFLAGS·모드 비트 읽기(그건 본래 32 비트 필드다)와
        #   `advance` 의 주소 산술(`si["aw"]` 가 그 폭을 든다).
        self.aw = 4
        for _p in (places or {}).values():
            _w = _p.get("w")
            if isinstance(_w, int) and _w > self.aw:
                self.aw = _w
        # ★★`flags(…)` 안쪽 산술의 폭 — **`aw` 가 아니다** (문 B, 2026-09-09).
        #   `aw` 는 「값」의 폭 규약이라 하한이 4 다.  그런데 게스트 플래그는
        #   **피연산자 폭**에서 나온다: SCASB 의 `0x38 - 0xC0` 은 8 비트로 SF=0·
        #   CF=1 인데 32 비트로 내면 `0xFFFFFF78` 이라 SF=1 이 된다.
        #   실측(tcpustr SWEEP, 2026-09-09): 불일치 80 · `rflags` 만 갈렸다.
        #   ∴ 그 문 «안에서만» 폭을 자리에서 가져온다.
        self.fl_w = None
        self.nlet = 0                 # 이 본문이 쓴 vcpu 로컬 칸 수 (이름 있는 값)
        self.nspill = 0               # 지금 열려 있는 «임시 스필» 칸 수
        self.out = []
        self.tstack = []              # 열려 있는 임시 — (레지스터, 스필칸|None)
        # ── ★★«런» — 토큰의 상태 ────────────────────────────────
        #   `toks[이름] = dict(idx, cnt)` — `idx` 는 `jit_vcpu_t.runtok` 의 칸,
        #   `cnt` 는 그 해결이 «실제로 낸 원소 수» 가 사는 지역 값의 이름.
        self.mem = mem
        self.toks = {}
        self.run_lead = None          # 짝 순회의 «길이를 정하는» 토큰
        self.done_out = []            # 꼬리가 아닌 `done` 이 본문 끝으로 뛰는 자리들
        # ★SMC 지연 (P1) — 메모리 저장 «뒤» 에 효과(자리 전진 · 레지스터 · 플래그 · 또 다른 저장)가 오면 저장이 명령의 마지막
        #   효과가 아니다: 자기 블록 적중 때 저장 자리에서 곧장 나가면(k+1 로) 그 뒤가 사라진다.  그런 저장은 `defer` 로 굽고
        #   본문 끝(`done` 합류)에 레시피 2(지연 bail)를 놓는다.  REP 의 `again` 조기 종료는 side-exit 이라 C 가 +1 하지 않는다.
        self._smc_defer = False
        self._st_depth = 0            # 최상위 문 밖(중첩)인가 — 중첩이면 «뒤가 있다» 로 본다 (보수)
        self._top_rest_done = False   # 지금 최상위 문 뒤에 `done` 말고는 없나
        self.run_wr, self.run_mmio = set(), set()
        self.run_fam = None
        if mem is not None:
            from .runshape import run_written_tokens, run_mmio_tokens
            _fam = None
            for _f in getattr(be.prog, "families", []):
                if mem in _f.members:
                    _fam = _f
            self.run_wr   = run_written_tokens(op, mem, _fam)
            self.run_mmio = run_mmio_tokens(op, mem, _fam)
            self.run_fam  = _fam

    # ── 출력 ─────────────────────────────────────────────────────────────
    def w(self, line):
        self.out.append("    " + line)

    # ── ★★지역 값의 «집» — 레지스터가 먼저, 떨어지면 vcpu 로컬 칸 ─────────
    #
    # 호스트 레지스터 넷(`VAR_REGS`)은 두 가지로 부족하다: 개수(`LANGUAGE.md`
    # §5.2 의 스케치만 해도 셋이다)와 수명(caller-saved 라 겹 호출을 못 건넌다).
    # 그래서 넘치는 값은 vcpu 로컬 칸에 앉는다 (`jit_engine.h` §jit_vcpu_t) —
    # `JR_BASE` 의 **음수 변위** 하나라 새 레지스터를 안 태운다.
    #
    # ★「무엇이 칸으로 가나」를 언어 규칙으로 못박지 «않는다» (사용자, 2026-09-09):
    #   배정은 그때그때 효율로 정하는 것이고, 오늘의 그 판단이 「레지스터가 먼저」
    #   하나일 뿐이다.  나중에 수명을 보는 배정이 와도 소비자는 안 바뀐다 —
    #   집을 묻는 자리가 아래 셋(`var_read` · `var_write` · `binary`)뿐이라서다.
    #
    # ★폭 규약: 집에 넣고 꺼내는 것은 **8 바이트**(집이 64 비트인 것은
    #   `je_mov_rr64` 가 이미 말한다), 칸에서 «직접» 하는 ALU 는 레지스터 판과
    #   똑같이 **4 바이트**다.  calc 의 산술이 32 비트라 상위 절반이 언제나 0 이고,
    #   그래서 두 폭이 같은 값을 본다.
    # ★풀에서 레지스터를 꺼내는 입구는 이것 하나다 — proc 은 꺼낸 집을 여기서 적는다 (§borrow: 빌린 집만 대피).
    def take_free(self):
        return self.free.pop(0)

    def alloc_var(self, nm):
        if self.free:
            h = self.take_free()
        elif self.free_slots:
            h = ("let", self.free_slots.pop(0))      # ★§live — 죽은 이름의 칸
        else:
            h = ("let", self.nlet)
            self.nlet += 1
            self.be.let_max = max(getattr(self.be, "let_max", 0), self.nlet)
            # (임시 스필은 이 위를 쓴다 — `slot_take`)
        self.vars[nm] = h
        self._owned.add(nm)
        return h

    def alloc_slot(self, nm):
        """★겹 호출을 «건너야» 하는 값의 집 — **칸으로 못박는다**.

        `VAR_REGS`(R8–R11)는 caller-saved 라 CALL 을 못 건넌다.  「레지스터가
        먼저」는 그 값이 호출을 안 건널 때의 효율 판단이고, 건너야 하는 값에서는
        **정답이 하나**다 — 그래서 이 자리는 배정에 안 맡긴다."""
        if self.free_slots:
            h = ("let", self.free_slots.pop(0))      # ★§live — 죽은 이름의 칸
        else:
            h = ("let", self.nlet)
            self.nlet += 1
            self.be.let_max = max(getattr(self.be, "let_max", 0), self.nlet)
        self.vars[nm] = h
        self._owned.add(nm)
        return h

    # ── ★§live — 최상위 문장의 «마지막 쓰임» ─────────────────────────────────────
    @staticmethod
    def _names_in(n, out):
        if isinstance(n, list):
            for x in n:
                CalcGen._names_in(x, out)
            return
        if hasattr(n, "stmts") and not isinstance(n, A.Node):
            CalcGen._names_in(n.stmts, out)
            return
        if not isinstance(n, A.Node):
            return
        if isinstance(n, A.Name):
            out.add(n.id)
        if isinstance(n, (A.Let,)):
            out.add(n.name)
        for sl in A._slots_of(type(n)):
            v = getattr(n, sl, None)
            if isinstance(v, (A.Node, list)) or (hasattr(v, "stmts") and not isinstance(v, str)):
                CalcGen._names_in(v, out)

    def _free_dead(self, i, last):
        for nm in list(self.vars):
            if nm not in self._owned or last.get(nm, -1) > i:
                continue
            h = self.vars.pop(nm)
            self._owned.discard(nm)
            self.clobbered.pop(nm, None)
            self.var_w.pop(nm, None)
            if self.is_slot(h):
                self.free_slots.append(h[1])
            elif h not in self.free and h not in self.mcache.values():
                self.free.append(h)

    @staticmethod
    def is_slot(h):
        return isinstance(h, tuple)

    # ── ★★겹 호출을 «건넌» 레지스터 값은 죽었다 — 읽으면 거절한다 ──────────────
    #
    # `VAR_REGS`(R8–R11)는 caller-saved 라 C 겹(프리미티브)이 깬다.  이
    # 레인은 그 값을 **대피시키지 않는다** (칸으로 못박는 것은 저자의 일 —
    # `alloc_slot` 의 주석).  그런 읽기는 조용히 쓰레기를 내므로 여기서 거절한다
    # (`d = lar(s)` 뒤에 `s` 를 읽으면 안 된다).
    @staticmethod
    def _terminates(sts):
        """이 문 열이 «끝까지 흘러오지 않는가» — 마지막 문이 return·next·fail·join·raise·done·again, 또는 두 팔 모두 끝나는 if."""
        if not sts:
            return False
        st = sts[-1]
        if isinstance(st, (A.Return, A.Next, A.Fail, A.Join, A.Raise, A.Done, A.Again)):
            return True
        if isinstance(st, A.If) and st.els is not None:
            return CalcGen._terminates(st.then.stmts) and CalcGen._terminates(st.els.stmts)
        return False

    def clobber_regs(self, why):
        for nm, h in self.vars.items():
            if not self.is_slot(h):
                self.clobbered[nm] = why

    def reg_of(self, e):
        """식이 «레지스터에 사는 살아 있는 지역 값» 이면 그 레지스터, 아니면 None (옮기지 않고 그대로 쓸 수 있는 것)."""
        e = self.expand(e)
        if isinstance(e, A.Name) and e.id in self.vars and e.id not in self.clobbered:
            h = self.vars[e.id]
            if isinstance(h, str) and not self.is_slot(h):
                return h
        return None

    def var_read(self, nm, dst):
        """지역 값을 `dst` 로 가져온다 — 이미 거기면 바이트가 0 이다."""
        h = self.vars[nm]
        if nm in self.clobbered:
            raise DslError("`%s` 는 %s 를 건넜다 — R8–R11 은 caller-saved 라 그 값이 "
                           "죽었다.  겹 뒤에서 읽을 값은 겹 «앞» 에서 다시 만들거나 "
                           "호출을 뒤로 옮겨라" % (nm, self.clobbered[nm]),
                           getattr(self.op, "tok", None))
        if self.is_slot(h):
            self.w("je_load_d(e, %s, 8, JR_BASE, JIT_LET_DISP(%d));" % (dst, h[1]))
        elif h != dst:
            self.w("je_mov_rr64(e, %s, %s);" % (dst, h))

    def var_write(self, nm, expr):
        """식을 계산해 지역 값의 집에 남긴다."""
        _cc = self.flag_expr_cc(expr, False)       # ★우변이 옛 값을 읽을 수 있다 — 지우기 «전» 에 판정
        self.flagvar.pop(nm, None)
        self.var_write_(nm, expr)
        if _cc is not None:
            self.flagvar[nm] = _cc

    @staticmethod
    def _count_name(n, nm):
        if isinstance(n, list):
            return sum(CalcGen._count_name(x, nm) for x in n)
        if isinstance(n, A.Name):
            return 1 if n.id == nm else 0
        if isinstance(n, A.Node):
            c = 0
            for sl in getattr(type(n), "__slots__", ()):
                c += CalcGen._count_name(getattr(n, sl, None), nm)
            return c
        return 0

    def var_write_(self, nm, expr):
        h = self.vars[nm]
        if not self.is_slot(h):
            # ★★제자리 계산은 «목적지 변수가 우변의 맨 왼쪽 잎에 한 번만» 일 때만 안전하다 — 이항식은 왼쪽을 목적지에
            #   먼저 계산하고 오른쪽을 임시에 계산하므로(`binary`), 그 밖의 자리에서 목적지를 또 읽으면 이미 덮인 값을
            #   읽는다.  실측(2026-09-29, §17 검증기): `a = ((a & 0xfffc) << 2) | ((a & 0x30000) >> 14) | …` 가 첫 항으로
            #   `a` 를 덮고 둘째·셋째 항이 덮인 `a` 를 읽었다 — 그때는 임시에 계산해 옮긴다.
            n_ = CalcGen._count_name(expr, nm)
            lm_ = expr
            while isinstance(lm_, A.Binary):
                lm_ = lm_.lhs
            if n_ == 0 or (n_ == 1 and isinstance(lm_, A.Name) and lm_.id == nm):
                self.value(expr, h)
            else:
                m = self.tmp_mark()
                t = self.tmp(h)
                self.value(expr, t)
                self.w("je_mov_rr64(e, %s, %s);   /* 목적지가 우변에 또 나온다 — 임시에서 옮긴다 */" % (h, t))
                self.tmp_release(m)
            self.clobbered.pop(nm, None)   # 다시 만들었다
            return
        # ★칸이면 중간값을 하나 빌린다 — `write_place` 와 같은 모양이다.
        m = self.tmp_mark()
        t = self.tmp()
        self.value(expr, t)
        self.w("je_store_d(e, %s, 8, JR_BASE, JIT_LET_DISP(%d));" % (t, h[1]))
        self.tmp_release(m)

    # ── ★임시(식 안에서만 사는 중간값) — 떨어지면 «빌려서» 쓴다 ───────────
    #
    # ★`TMP_REGS` 가 떨어지면 **지금 그 자리를 쓰고 있는 임시를 vcpu 칸에 밀어 두고**
    #   레지스터를 빌린다.  안쪽 식이 끝나면 되돌린다 — 저장/복구가 짝이라
    #   바깥 식은 자기 값이 사라진 줄 모른다.
    # ★★빌릴 자리에서 **`dst` 는 뺀다.**  안 그러면 「좌변을 dst 에 놓고 우변을
    #   계산」하는 동안 그 dst 를 빌려 좌변을 덮는다.  깊은 자리에서만 나므로
    #   얕은 식으로는 절대 안 드러난다 — 조용한 부류다.
    def tmp_mark(self):
        return len(self.tstack)

    def tmp(self, dst=None):
        # ★«쓰이고 있지 않은» 칸만 공짜로 준다 — 깊이 첨자로 고르면 안 된다.
        #   `dst` 가 TMP 칸일 때 첨자 계산이 **이미 열린 임시를 다시 내주는**
        #   자리가 있었다 (바깥 dst=RCX → 임시 RDX → 안쪽 dst=RDX → 첨자 0 =
        #   RCX = 바깥 dst 를 덮는다).  깊은 자리에서만 나므로 조용하다.
        #   ★평시 경로의 답은 «전과 같다»: 쓰이는 것이 정확히 TMP_REGS[0..n-1]
        #     이므로 첫 빈 칸이 곧 TMP_REGS[n] 이다.
        inuse = {r for (r, _si) in self.tstack}
        if dst is not None:
            inuse.add(dst)
        free = [r for r in self.TMP if r not in inuse]
        if free:
            self.tstack.append((free[0], None))
            return free[0]
        cands = [r for r in self.TMP if r != dst]
        if not cands:
            raise DslError("calc: 빌릴 임시 칸이 없다 (TMP_REGS %d)"
                           % len(self.TMP), getattr(self.op, "tok", None))
        r = cands[len(self.tstack) % len(cands)]
        si = self.slot_take()
        self.w("je_store_d(e, %s, 8, JR_BASE, JIT_LET_DISP(%d));   /* 임시 스필 */"
               % (r, si))
        self.tstack.append((r, si))
        return r

    def tmp_release(self, mark):
        while len(self.tstack) > mark:
            r, si = self.tstack.pop()
            if si is not None:
                self.w("je_load_d(e, %s, 8, JR_BASE, JIT_LET_DISP(%d));"
                       "   /* 임시 복구 */" % (r, si))
                self.slot_give(si)

    # ── vcpu 로컬 칸의 풀 — 이름 있는 값이 아래를, 임시 스필이 위를 쓴다 ──
    #    ★임시 칸은 문 하나 안에서만 살고 되돌려진다.  `let` 은 문 경계에서만
    #      생기므로 둘의 첨자가 겹치지 않는다.
    def slot_take(self):
        si = self.nlet + self.nspill
        self.nspill += 1
        self.be.let_max = max(getattr(self.be, "let_max", 0), si + 1)
        return si

    def slot_give(self, si):
        self.nspill -= 1

    def expand(self, e):
        """★런타임 «술어» 호출을 그 반환식으로 바꾼다 — 부르지 않는다.

        겹을 만들면 규칙이 또 언어 밖으로 나간다.  「함의는 이름 붙인
        술어로 쓴다」(`&&`·`||` 가 없다)가 실제로 값을 하는 자리다: 같은 조건이 여러 명령에 걸칠 때
        (`if_writable` 은 CLI·STI·POPF 셋) 이름을 붙여 **한 곳**에 둔다."""
        if isinstance(e, A.Call) and isinstance(e.fn, A.Name) \
                and e.fn.id in self.fns:
            f_ = self.fns[e.fn.id]
            rets = [x for x in f_.body.stmts if isinstance(x, A.Return)]
            if len(rets) != 1 or len(f_.vparams) != len(e.args):
                raise DslError("술어 `%s` 는 `return <식>;` 하나여야 한다"
                               % f_.name, getattr(e, "tok", None))
            self.pscope.append(dict(zip([p.name for p in f_.vparams], e.args)))
            try:
                return self.expand(rets[0].expr)
            finally:
                self.pscope.pop()
        if isinstance(e, A.Name) and self.pscope and e.id in self.pscope[-1]:
            return self.expand(self.pscope[-1][e.id])
        return e

    # ── 빌드 상수 접기 ───────────────────────────────────────────────────
    def fold(self, e):
        """빌드 타임에 값이 정해지면 그 값, 아니면 None."""
        e = self.expand(e)
        if isinstance(e, A.IntLit):
            return e.val
        if isinstance(e, A.BoolLit):
            return 1 if e.val else 0
        if isinstance(e, A.Name):
            if e.id in self.consts:
                return self.consts[e.id]
            if e.id == self.wname():
                return self.W
            return None
        if isinstance(e, A.Call) and isinstance(e.fn, A.Name) \
                and e.fn.id in self.ctxbind:
            return self.ctxbind[e.fn.id]
        if isinstance(e, A.Unary) and e.op == "~":
            v = self.fold(e.arg)
            return None if v is None else (~v) & 0xFFFFFFFF
        if isinstance(e, A.Unary) and e.op == "-":
            # ★`advance dst by -w` — 접기가 «음수» 를 만든다.  안 접으면 그 자리가
            #   「빌드 상수가 아니다」로 거절된다 (실측: string 의 전진 전부).
            v = self.fold(e.arg)
            return None if v is None else (-v) & 0xFFFFFFFF
        if isinstance(e, A.Unary) and e.op == "!":
            v = self.fold(e.arg)
            return None if v is None else (0 if v else 1)
        if isinstance(e, A.Binary) and e.op in ("and", "or"):
            # ★★단락평가는 «한쪽만» 정해져도 결과를 정한다.  이게 없으면 문맥
            #   비트를 접어도 나머지 항의 바이트가 그대로 남는다 (실측: 리얼모드
            #   CLI 에 V86 검사가 통째로 남아 있었다).
            a, b = self.fold(e.lhs), self.fold(e.rhs)
            if e.op == "or":
                if a: return 1
                if b: return 1
                if a is not None and b is not None: return 0
                return None
            if a is not None and not a: return 0
            if b is not None and not b: return 0
            if a is not None and b is not None: return 1
            return None
        if isinstance(e, A.Binary):
            a, b = self.fold(e.lhs), self.fold(e.rhs)
            if a is None or b is None:
                return None
            if e.op in ALU or e.op in SHIFT or e.op in MULDIV:
                # ★★`* / %` 는 **빌드 상수끼리만** 접는다 — 호스트 곱/나눗셈을
                #   내는 길은 여기 없다(있어야 할 이유도 아직 없다).  이 셋이 표에
                #   없으면 `sg = fp >> (8 * w)` 같은 «폭 축이 낀 상수식» 이 안 접힌다.
                #   ★검사기(`check.fold`)는 이미 셋 다 접는다 — 두 폴더가 같은
                #     집합을 봐야 「검사는 통과하는데 백엔드가 거절」이 안 생긴다.
                if e.op in ("/", "%") and b == 0:
                    raise DslError("calc: 빌드 상수 0 으로 나눈다",
                                   getattr(e, "tok", None))
                # ★★음수의 `>>` 는 접기(파이썬=산술)와 내리기(SHR=논리)가 갈린다.
                #   `check.fold` 와 **같은 규칙**이다 — 두 폴더가 갈리면 「검사는
                #   통과하는데 백엔드가 다른 값을 낸다」가 된다.
                if e.op == ">>" and a < 0:
                    raise DslError("`>>` 는 **논리** 시프트다 — 음수(%d)를 밀면 "
                                   "접기와 내리기가 갈린다" % a,
                                   getattr(e, "tok", None))
                return {"+": a + b, "-": a - b, "&": a & b, "|": a | b,
                        "^": a ^ b, "<<": a << b, ">>": a >> b,
                        "*": a * b, "/": a // b if b else 0,
                        "%": a % b if b else 0}[e.op] & 0xFFFFFFFF
            if e.op == "and":
                return 1 if (a and b) else 0
            if e.op == "or":
                return 1 if (a or b) else 0
            if e.op in CC_TRUE:
                return 1 if {"==": a == b, "!=": a != b, "<": a < b,
                             "<=": a <= b, ">": a > b, ">=": a >= b}[e.op] else 0
        return None

    def wname(self):
        p = self.be.width_param(self.op)
        return p.name if p is not None else None

    # ── 값 ───────────────────────────────────────────────────────────────
    def value(self, e, dst):
        """`e` 를 계산해 `dst` 레지스터에 남긴다."""
        e = self.expand(e)
        c = self.fold(e)
        if c is not None:
            c64 = c & 0xFFFFFFFFFFFFFFFF
            if c64 > 0xFFFFFFFF:          # 32 비트를 넘는 상수 — `je_mov_imm` (mov r32, imm32) 은 잘라 0 확장한다
                self.w("je_movabs(e, %s, 0x%Xull);" % (dst, c64))
            else:
                self.w("je_mov_imm (e, %s, 0x%Xu);" % (dst, c64))
            return
        _cc = self.flag_expr_cc(e, False)
        if _cc is not None:
            # ★§flags-resident — 플래그 불리언식의 값 = `setcc` 하나 (+ 0 확장).  파일을 안 본다.
            self.host_rd = True
            self.w("je_setcc_rx(e, 0x%Xu, %s);   /* %s — 게스트 플래그를 호스트에서 */"
                   % (_cc, dst, HOSTRD_TAG))
            self.w("je_movx_rr(e, %s, %s, 1, 4, FALSE);" % (dst, dst))
            return
        if isinstance(e, A.Name):
            if e.id in self.vars:
                self.var_read(e.id, dst)
                return
            if e.id in self.places:
                self.read_place(e.id, dst)
                return
            raise DslError("calc: `%s` 를 못 읽는다" % e.id, getattr(e, "tok", None))
        if isinstance(e, A.Unary):
            if e.op == "~":
                self.value(e.arg, dst)
                self.w("je_not(e, %d, %s);" % (self.aw, dst))
                return
            if e.op == "-":
                self.value(e.arg, dst)
                self.w("je_neg(e, %d, %s);" % (self.aw, dst))
                return
            if e.op == "!":
                # ★논리 부정을 «값으로» — `dst = (x == 0) ? 1 : 0` (LOOPNE 의
                #   `!FLAG.ZF` 가 지역 값으로 온다).  `mov r, imm` 은 플래그를 안 건드려
                #   `test` 의 ZF 가 cmov 까지 산다.  ★cmov 는 REX 있는 판(`_w`) — 지역
                #   값이 R8+ 에 산다 ([[project_jit_encoder_silently_folds_r8]]).
                self.value(e.arg, dst)
                self.w("je_test_rr(e, %d, %s, %s);" % (self.aw, dst, dst))
                m_ = self.tmp_mark()
                t_ = self.tmp(dst)
                self.w("je_mov_imm (e, %s, 0u);" % dst)
                self.w("je_mov_imm (e, %s, 1u);" % t_)
                self.w("je_cmovcc_w(e, 0x4u, 4, %s, %s);   /* ! — ZF ? 1 : 0 */" % (dst, t_))
                self.tmp_release(m_)
                return
            raise DslError("calc: 못 내리는 단항 `%s`" % e.op, getattr(e, "tok", None))
        if isinstance(e, A.Field) and isinstance(e.base, A.Name) \
                and e.base.id == "FLAG":
            self.read_flag(e.name, dst)
            return
        # ★«런» — `t.count` 는 그 해결이 낸 값이고 지역 값에 산다 (칸).
        if isinstance(e, A.Field) and isinstance(e.base, A.Name) \
                and e.base.id in self.toks:
            if e.name != "count":
                raise DslError("토큰이 가진 것은 `count` 하나다", getattr(e, "tok", None))
            self.var_read(self.toks[e.base.id]["cnt"], dst)
            return
        if isinstance(e, A.Call):
            if isinstance(e.fn, A.Name) and e.fn.id in PROC_NAMES:
                self.proccall(e, dst)         # ★§op-proc — op → proc 직접 호출
                return
            if isinstance(e.fn, A.Name) and e.fn.id == "bulk_run":
                self.bulk_run_val(e, dst)     # ★n = bulk_run(f, t, ±w) — 측정+실행 융합
                return
            if isinstance(e.fn, A.Name) and e.fn.id in VAL_PRIMS:
                self.val_prim(e, dst)
                return
            if isinstance(e.fn, A.Name):
                from .embackend import prim_emit
                try:
                    _pe = prim_emit(e.fn.id)
                except DslError:
                    _pe = {}
                if _pe.get("form") == "bit":
                    self.bit_prim(e, dst)
                    return
                # ★★값을 «돌려주는» 겹 호출 (`d = lar(s)`).  문 자리의
                #   겹과 한 벌이고 되싣기 한 줄만 더 있다.
                if _pe.get("form") == "callprim" and (_pe.get("abi_args")
                                                      or not e.args):
                    self.callprim(e, _pe, dst)
                    return
            self.modeq(e, dst)
            return
        if isinstance(e, A.Binary):
            self.binary(e, dst)
            return
        raise DslError("calc: 못 내리는 식", getattr(e, "tok", None))

    # ── ★★순수 «값» 연산자 — `check.py` §PRIMS 의 그 둘 ───────────────────
    #
    # 족 프리미티브와 갈리는 자리다: 저것들은 **나가는 코드**(헬퍼·족 emitter)가
    # 계산하고 플래그를 내지만, 이 둘은 `val` 산술이라 여기서 **인라인**된다.
    def val_prim(self, e, dst):
        nm = e.fn.id
        if nm == "lin":
            # ★§invlpg-lin — MEM 자리의 «선형 주소» = 코드 구멍 레시피 13 (`lin_addr`).  자리를 읽지 않는다 (접근 · 한계 검사
            #   없음).  링커가 풀의 세그먼트·EA 마디로 `seg.base + EA` 를 dst 에 세운다 (플래그 중립).
            a0 = e.args[0] if e.args else None
            p = self.places.get(getattr(a0, "id", None)) if a0 is not None else None
            if not p or p.get("kind") not in ("MEM", None) or p.get("str") or not self.seg:
                raise DslError("`lin` 은 세그먼트 렌더링의 MEM 자리만 받는다", getattr(e, "tok", None))
            self.out.extend(self.be.acc_lines(13, self.be.mat_of(p["idx"]), dst, "FALSE", "0u", ind="    "))
            return
        if nm in ("sext", "zext"):
            sw = self.fold(e.bargs[0])
            if sw is None:
                raise DslError("`%s<…>` 의 원천 폭은 빌드 상수여야 한다" % nm,
                               getattr(e, "tok", None))
            self.value(e.args[0], dst)
            # ★원천 폭이 산술 폭 이상이면 **아무 코드도 안 낸다** — 이미 그 폭을
            #   다 쓰고 있어 부호확장이 항등이다.  여기서 `je_movx_rr` 를 내면
            #   `srcw == 4` 가 되어 인코더가 «16 비트에서» 넓히는 형태를 낸다.
            if sw >= self.aw:
                return
            # ★`zext` 는 같은 형태에서 `sign` 하나만 갈린다 (MOVZX ↔ MOVSX).
            self.w("je_movx_rr(e, %s, %s, %d, %d, %s);   /* %s<%d> */"
                   % (dst, dst, sw, self.aw, "TRUE" if nm == "sext" else "FALSE",
                      nm, sw))
            return
        if nm == "asr":
            n = self.fold(e.args[1])
            if n is None:
                raise DslError("`asr` 의 횟수는 빌드 상수여야 한다 "
                               "(CL 폼은 아직 안 낸다)", getattr(e, "tok", None))
            # ★★`>>` 처럼 「32 이상이면 64 비트 형태」로 «못» 넘어간다.  32 비트
            #   연산이 상위 절반을 0 으로 만들어 두므로 64 비트 SAR 은 음수를
            #   **0 으로** 민다 — 산술 시프트의 뜻과 정반대다.  그리고 실리콘은
            #   카운트를 5 비트로 마스크하므로 `sar eax, 32` 는 **0 회**다.
            #   ∴ 조용히 접지도 넘기지도 않고 **거절한다** (뜻이 「부호로 포화」면
            #   저자가 `aw*8 - 1` 을 적으면 된다).
            if n >= self.aw * 8:
                raise DslError("`asr` 의 횟수 %d 는 폭 %d 에 안 든다 — 산술 시프트는"
                               " «부호로 포화» 하므로 그 뜻이면 %d 를 적어라"
                               % (n, self.aw, self.aw * 8 - 1),
                               getattr(e, "tok", None))
            self.value(e.args[0], dst)
            self.w("je_shift_ri(e, 7u, %d, %s, %du);   /* asr */"
                   % (self.aw, dst, n))
            return
        raise DslError("calc: 모르는 값 연산자 `%s`" % nm, getattr(e, "tok", None))

    def read_flag(self, name, dst):
        """`FLAG.x` — 0/1 로 만든다.

        ★규칙은 겹 호출의 «플래그 인자» 와 **같은 한 벌**이다 (embackend §②
          플래그 인자): `c->rflags` 를 읽고 그 비트를 맨 아래로 내려 1 로 민다.
          호스트 EFLAGS 를 안 본다 — `run()` 이 첫 줄에서 내려 놨다."""
        from .embackend import FLAG_BIT
        if name not in FLAG_BIT:
            raise DslError("calc: `FLAG.%s` 의 비트를 모른다" % name, self.op.tok)
        sh = FLAG_BIT[name].bit_length() - 1
        if self.neutral and name in HOST_CC or self.neutral and name == "AF":
            # ★중립 모드에서 파일의 산술 비트는 낡았다 (정본이 호스트 EFLAGS).  조건 자리는
            #   `jumps_if_*` 가 호스트 jcc 로 먼저 가로챈다 — 값 자리는 아직 내리기가 없다.
            raise NeutralRollback("값 자리의 산술 플래그 FLAG.%s" % name)
        self.w("je_load  (e, %s, 4, JIT_RFLAGS_DISP);   /* FLAG.%s — EFLAGS 는 32 %s*/"
               % (dst, name, SYSFLAG_TAG + " " if self.neutral else ""))
        if sh:
            self.w("je_shift_ri(e, 5u, 4, %s, %d);   /* shr */" % (dst, sh))
        self.w("je_alu_ri(e, JALU_AND, 4, %s, 1u);" % dst)

    def alu_w(self):
        """이 ALU 를 낼 폭.  ★기본은 값 규약(`aw`)이고, `flags(…)` 안쪽에서만
        **피연산자 폭**이다 — 게스트 플래그가 거기서 나오기 때문이다."""
        return self.fl_w if self.fl_w else self.aw

    def flags_operand_w(self, e):
        """`flags(X)` 안쪽 산술의 «피연산자 폭» — 못 정하면 None.

        ★자리(`place`)의 폭에서 가져온다.  둘 이상이면 **같아야** 한다 — 다르면
          어느 쪽이 게스트의 폭인지 이 함수가 정할 일이 아니므로 None 을 내고
          종전 규약(`aw`)으로 둔다 (조용히 고르지 않는다)."""
        ws = set()

        def walk(n):
            if isinstance(n, A.Name) and n.id in self.places:
                w = (self.places[n.id] or {}).get("w")
                if isinstance(w, int):
                    ws.add(w)
                return
            # ★지역 값도 폭을 «물려받는다» — `var v = dst` 의 v 는 dst 의 폭이다 (안 그러면
            #   cmpxchg 의 `flags(a - v)` 가 둘 다 var 라 폭을 못 정해 32 비트로 나가고
            #   SF/OF 가 갈린다).  출처가 자리가 아닌 var 는 폭이 없다 (None).
            if isinstance(n, A.Name) and n.id in self.var_w:
                if isinstance(self.var_w[n.id], int):
                    ws.add(self.var_w[n.id])
                return
            if not isinstance(n, A.Node):
                return
            for sl in A._slots_of(type(n)):
                v = getattr(n, sl, None)
                if isinstance(v, list):
                    for x in v:
                        walk(x)
                else:
                    walk(v)

        walk(e)
        return ws.pop() if len(ws) == 1 else None

    def binary(self, e, dst):
        rc = self.fold(e.rhs)
        if e.op in SHIFT:
            if rc is None:
                raise DslError("calc: 시프트 횟수는 빌드 상수여야 한다 "
                               "(CL 폼은 아직 안 낸다)", getattr(e, "tok", None))
            self.value(e.lhs, dst)
            if rc == 0 and self.fl_w is None:
                return                             # ★0 회 시프트는 바이트가 없다 (플래그를 내는 자리는 그대로)
            # ★★시프트 «횟수를 조용히 접지 않는다».  x86 그룹 2 는 카운트를 폭에
            #   따라 5/6 비트로 마스크하므로 **32 비트 형태에 32 를 주면 「0 회」**다.
            #   실측(2026-09-06): 먼 포인터의 `sg = fp >> (8 * w)` 가 w=4 에서
            #   `shr ecx, 0` 으로 나갔다 — 선택자 자리에 오프셋이 그대로 남는다.
            #   여기 `rc & 31` 이 그 접기였다.  [[project_jit_encoder_silently_folds_r8]]
            #   과 **같은 부류**이고 한 층 위다: 인코더가 아니라 «내리기» 가 버렸다.
            # ★32 이상이면 **64 비트 형태**로 낸다.  이 갈래의 값은 32 비트 연산이
            #   상위 절반을 0 으로 만들어 두므로(x86-64 의 규칙) 뜻이 안 갈린다 —
            #   32 비트 값의 `>> 32` 는 어느 쪽으로 봐도 0 이다.
            if rc >= 64:
                raise DslError("calc: 시프트 횟수 %d 는 폭 8 에도 안 든다" % rc,
                               getattr(e, "tok", None))
            self.w("je_shift_ri(e, %du, %d, %s, %du);"
                   % (SHIFT[e.op], 8 if rc >= 32 else self.aw, dst, rc))
            return
        if e.op in MULDIV:
            # ★★«값 × 빌드 상수» 는 **한 명령**이다 (`imul r, r/m, imm32`) — 그래서
            #   이 갈래만 연다 («런» 의 `t.count * w`).  나머지(런타임끼리의
            #   곱·나눗셈)는 여전히 길이 없다: RDX:RAX 규약이 이 레인의 스크래치
            #   규약과 갈리고, 오늘 그것을 청구하는 본문이 없다.
            if e.op == "*" and rc is not None:
                self.value(e.lhs, dst)
                self.w("je_imul_rri(e, %d, %s, %s, 0x%Xu);"
                       % (self.aw, dst, dst, rc & 0xFFFFFFFF))
                return
            if e.op == "*":
                # ★런타임끼리의 곱 — 두 피연산자 `imul r, r` (하위 aw 비트, 플래그는 깨진다;
                #   calc 레인에서 호스트 플래그는 죽어 있다).  RDX:RAX 규약이 안 든다 (2026-09-17, AAD).
                self.value(e.lhs, dst)
                m = self.tmp_mark()
                t = self.tmp(dst)
                self.value(e.rhs, t)
                self.w("je_imul_rr(e, %d, %s, %s);" % (self.aw, dst, t))
                self.tmp_release(m)
                return
            # ★런타임 나눗셈 (부호 없음, 32 비트) — 호스트 `div r32` 는 RDX:RAX 를 못박는데 그 둘은
            #   집(EAX·EDX)이라 스택에 잠깐 내렸다 되올린다 (2026-09-17, AAM).  0 제수는 본문이
            #   `raise #DE` 로 먼저 걸러야 한다 — 여기서는 호스트 #DE 가 그대로 난다.
            if not self.res or self.aw != 4:
                raise DslError("calc: 런타임 `%s` 는 잔류 레인의 32 비트 값에서만 낸다" % e.op,
                               getattr(e, "tok", None))
            self.value(e.lhs, dst)
            m = self.tmp_mark()
            t = self.tmp(dst)
            self.value(e.rhs, t)
            self.w("je_push_reg(e, JR_RAX); je_push_reg(e, JR_RDX);   /* 집 둘을 잠깐 내린다 */")
            self.w("je_mov_rr_w(e, 4, JR_RAX, %s); je_alu_rr(e, JALU_XOR, 4, JR_RDX, JR_RDX);" % dst)
            self.w("je_muldiv(e, 6u, 4, %s);   /* div r32 */" % t)
            self.w("je_mov_rr_w(e, 4, %s, %s);" % (dst, "JR_RAX" if e.op == "/" else "JR_RDX"))
            self.w("je_pop_reg(e, JR_RDX); je_pop_reg(e, JR_RAX);")
            self.tmp_release(m)
            return
        if e.op not in ALU:
            raise DslError("calc: `%s` 는 **조건**이지 값이 아니다 — `if` 의 "
                           "조건 자리에서만 쓴다 (비교 · `and` · `or` · `!`)"
                           % e.op, getattr(e, "tok", None))
        if rc is not None:
            self.value(e.lhs, dst)
            # ★항등 상수 연산은 바이트가 없다 (`x + 0` · `x >> 0` … — 레인 0 · 폭 1 의 접힌 항에서 나온다).  플래그를 내는 자리
            #   (`flags(…)` 안쪽 · 멤버 산술 = `fl_w`)는 그대로 둔다 — 거기서는 `add 0` 도 게스트 플래그를 정한다.
            if self.fl_w is None and (rc & 0xFFFFFFFF) == 0 and e.op in ("+", "-", "|", "^", "<<", ">>"):
                return
            if self.neutral and self.fl_w is None:
                # ★§flags-resident 규칙 1 — 값 산술의 중립 판 (플래그를 안 내는 자리에서만).
                _w = self.alu_w()
                if e.op in ("+", "-") and _w in (4, 8):
                    _d = (rc if e.op == "+" else -rc) & 0xFFFFFFFF
                    _d = _d - (1 << 32) if _d & 0x80000000 else _d
                    self.w("je_lea_w(e, %d, %s, %s, %d);   /* 중립 %s */" % (_w, dst, dst, _d, e.op))
                    return
                if e.op == "&" and (rc & 0xFFFFFFFF) in (0xFF, 0xFFFF) and _w in (4, 8):
                    self.w("je_movx_rr(e, %s, %s, %d, 4, FALSE);   /* 중립 & 0x%X */"
                           % (dst, dst, 1 if (rc & 0xFFFFFFFF) == 0xFF else 2, rc & 0xFFFFFFFF))
                    return
            self.w("je_alu_ri(e, %s, %d, %s, 0x%Xu);"
                   % (ALU[e.op], self.alu_w(), dst, rc & 0xFFFFFFFF))
            return
        # ★우변이 지역 값이면 중간값을 만들지 않는다 — `mov tmp, var; op dst, tmp`
        #   두 줄이 한 줄이 된다.  ★칸에 살아도 마찬가지다: x86 의 `OP r, r/m` 이
        #   메모리 우변을 그대로 먹으므로 적재가 따로 안 든다.
        if isinstance(e.rhs, A.Name) and e.rhs.id in self.vars:
            h = self.vars[e.rhs.id]
            self.value(e.lhs, dst)
            if self.is_slot(h):
                self.w("je_alu_rm(e, %s, %d, %s, JR_BASE, JIT_LET_DISP(%d));"
                       % (ALU[e.op], self.alu_w(), dst, h[1]))
            else:
                self.w("je_alu_rr(e, %s, %d, %s, %s);"
                       % (ALU[e.op], self.alu_w(), dst, h))
            return
        # ★★우변이 «자리» 면 임시를 하나도 안 쓴다.  자리 읽기는 어차피 `JR_RAX`
        #   를 거치므로(`read_place` 의 규약) 거기서 곧장 ALU 한다 — `mov t, RAX`
        #   한 줄과 **임시 한 칸**이 같이 사라진다.
        #   ★자리 읽기는 «잎» 이라, 임시를 안 쓰는 것이 값이 되는 자리가 정확히
        #     스필을 부르는 그 깊이다.  RAX 를 쓰는 것이 안전한 근거: `read_place`
        #     가 RAX 를 깨므로 **아무도 RAX 를 건너 살 수 없다** (그 규약이 이미
        #     서 있다).  `dst` 가 RAX 인 판은 이 레인에 없지만 그래도 거른다.
        if isinstance(e.rhs, A.Name) and e.rhs.id in self.places                 and dst != self.VAL:
            self.value(e.lhs, dst)
            self.read_place(e.rhs.id, self.VAL)
            self.w("je_alu_rr(e, %s, %d, %s, %s);"
                   % (ALU[e.op], self.alu_w(), dst, self.VAL))
            return
        # ★좌변을 «먼저» dst 에 놓고 나서 임시를 잡는다 — 순서가 뒤집히면 좌변
        #   평가가 임시를 덮는다.
        self.value(e.lhs, dst)
        m = self.tmp_mark()
        t = self.tmp(dst)
        self.value(e.rhs, t)
        self.w("je_alu_rr(e, %s, %d, %s, %s);" % (ALU[e.op], self.alu_w(), dst, t))
        self.tmp_release(m)

    def bit_prim(self, e, dst):
        """`bt`/`bts`/`btr`/`btc` — **인라인 호스트 명령 하나**(`0F A3/AB/B3/BB`).

        ★★겹 호출이 «아니다» — 호출도 스크래치 클로버도 없고 건드리는 것은 CF 뿐이다.
          그래서 이 레인이 낼 수 있다 (그 사실을 오래 틀린 거절 문구가 가리고 있었다).
        ★★**CF 를 떨어뜨리면 조용히 틀린다.**  BT 족은 시험한 비트를 CF 로 «낸다» —
          값만 맞히고 플래그를 안 커밋하면 게스트가 이전 CF 를 본다.  ∴ 명령 «직후»
          에 커밋한다: 뒤따르는 되쓰기(MEM 이면 겹 호출)가 호스트 플래그를 깬다.
        ★★마스크는 **L2 와 같은 함수**에서 온다 (`commit_mask` ∩ `hostf`) — 사본을
          안 만든다.  그 교집합이 값을 하는 자리다: 호스트 BT 는 OF/SF/AF/PF 를
          «안 쓰므로» 그 비트를 섞으면 JIT 자신의 잔재가 게스트 플래그가 된다
          (L2 주석의 그 실측).  `hostf={"CF"}` 가 그것을 막는다.
        ★폭은 **자리의 폭**이다 — 호스트 BT 가 비트 번호를 피연산자 폭으로 접기
          때문이다 (r16 은 4 비트, r32 는 5 비트).  산술 폭(`aw`)을 쓰면 16 비트 폼이
          조용히 틀린다."""
        from .embackend import prim_emit, commit_mask, mask_expr
        nm = e.fn.id
        pe = prim_emit(nm)
        if len(e.args) != 2:
            raise DslError("calc: `%s` 는 인수가 둘이다" % nm, getattr(e, "tok", None))
        # ★폭의 «출처» — 첫 인수가 자리여야 그 폭을 안다.
        d0 = e.args[0]
        if not (isinstance(d0, A.Name) and d0.id in self.places):
            raise DslError("calc: `%s` 의 첫 인수는 «자리» 여야 한다 — 호스트 BT 가 "
                           "비트 번호를 **피연산자 폭**으로 접으므로 그 폭의 출처가 "
                           "있어야 한다" % nm, getattr(e, "tok", None))
        w = self.places[d0.id]["w"]
        if w not in (2, 4):
            raise DslError("calc: `%s` 의 폭 %s — 호스트 BT 는 2·4 뿐이다"
                           % (nm, w), getattr(e, "tok", None))
        self.value(d0, dst)
        v = self.fold(e.args[1])
        # ★§flags-native — 중립 모드면 호스트 BT 가 게스트 플래그를 그대로 낸다 (CF 정의 · ZF 보존 · 나머지 undef):
        #   파일로 섞을 것이 없다.  파일 모드(되감긴 판)는 잔류가 파일에 있으므로 아래 커밋을 낸다.
        from .embackend import native_flags
        _nat = self.neutral and native_flags(nm, nm)[0]
        _tag = ("   /* %s — %s: 호스트 명령이 게스트 플래그를 그대로 낸다 (§flags-native) */"
                % (PDEF_TAG, nm)) if _nat else ""
        if v is not None:
            self.w("je_bit_ri(e, %du, %d, %s, (UINT8)%du);%s"
                   % (pe["sub"], w, dst, v & 0xFF, _tag))
        else:
            m = self.tmp_mark()
            t = self.tmp(dst)
            self.value(e.args[1], t)
            self.w("je_bit_rr(e, 0x%02Xu, %d, %s, %s);%s" % (pe["op2"], w, dst, t, _tag))
            self.tmp_release(m)
        if _nat:
            return
        # ★★CF 커밋 — 명령 «직후» 다 (되쓰기가 호스트 플래그를 깨기 전에).
        # ★★그런데 **그 커밋이 RAX·RCX 를 깬다** (`je_flags_merge_mask` 의 주석:
        #   「Uses rax+rcx (dead at block end)」 — 그 「dead at block end」 전제가
        #   여기서는 **안 선다**: 되쓰기가 아직 남아 있다).  `dst` 가 그 둘 중
        #   하나면 **되쓸 값이 거기서 죽는다**.
        # ∴ 커밋을 사이에 두고 값을 vcpu 칸으로 대피시킨다.  VAR_REGS(R8–R11)에
        #   사는 값은 커밋이 안 건드리므로 그때는 안 낸다.
        mx = mask_expr(commit_mask(nm) & set(pe.get("hostf") or ()))
        _clob = dst in self.MERGE_CLOB
        if _clob:
            _si = self.slot_take()
            self.w("je_store_d(e, %s, 8, JR_BASE, JIT_LET_DISP(%d));"
                   "   /* ★커밋이 RSI·RDI 를 깬다 — 값 대피 */" % (dst, _si))
        self.w("je_flags_merge_mask(e, JIT_RFLAGS_DISP, %s);"
               "   /* ★%s 는 CF «만» 낸다 */" % (mx, nm))
        if _clob:
            self.w("je_load_d(e, %s, 8, JR_BASE, JIT_LET_DISP(%d));"
                   "   /* ★값 복구 */" % (dst, _si))
            self.slot_give(_si)

    def modeq(self, e, dst):
        from .embackend import prim_emit
        if not isinstance(e.fn, A.Name):
            raise DslError("calc: 못 내리는 호출", getattr(e, "tok", None))
        pe = prim_emit(e.fn.id)
        # ★★거절의 사실은 「**이 레인이 아는 형태가 둘뿐**」이다: 값 자리의 `modeq`,
        #   그리고 그 앞에서 갈라지는 순수 값 연산자(`VAL_PRIMS`).  그 밖의 형태는
        #   겹 호출이든 인라인이든(`bt` 류는 인라인이다) **갈래가 없다**.
        if pe.get("form") != "modeq":
            # ★형태 이름이 «없는» 것은 ALU 기본형이다 (`adc` 처럼 `alu=` 만 든다).
            #   그 경우도 인라인이지 겹 호출이 아니다 — 라벨이 그 사실을 말해야 한다.
            _f = pe.get("form") or ("ALU(%s)" % pe["alu"] if pe.get("alu") else "?")
            _why = ("겹 호출이라 자리 접근 규약(RAX·RCX·RDX·RSI·RDI)을 통째로 깬다"
                    if pe.get("form") == "callprim" else
                    "겹 호출은 «아니다» — 이 레인에 그 형태의 갈래가 아직 없다")
            raise DslError("calc 본문의 값 자리에서 부를 수 있는 프리미티브는 "
                           "«모드 조회»(`modeq`)뿐이다 (그 밖에 순수 값 연산자 %s 가 "
                           "앞에서 갈린다) — `%s` 는 형태가 `%s` 이고, %s"
                           % ("·".join("`%s`" % v for v in VAL_PRIMS),
                              e.fn.id, _f, _why),
                           getattr(e, "tok", None))
        nm = e.fn.id
        if nm in getattr(self.be, "PRIM_CTX", {}):
            raise DslError("`%s` 는 «문맥» 프리미티브다 — 조합마다 굽혀야 하고 "
                           "런타임에 읽으면 안 된다 (블록 캐시 키에 있다)" % nm,
                           getattr(e, "tok", None))
        if nm in self.mcache:
            self.w("je_mov_rr64(e, %s, %s);   /* %s (재사용) */"
                   % (dst, self.mcache[nm], nm))
            return
        # 담아 둘 칸이 있으면 거기서 계산하고 빌려 준다.
        keep = self.take_free() if self.free else None
        tgt = keep or dst
        self.w("je_load_d(e, %s, %d, JR_BASE, %s);" % (tgt, pe["w"], pe["disp"]))
        if pe["shift"]:
            self.w("je_shift_ri(e, 5u, 4, %s, %du);   /* shr */" % (tgt, pe["shift"]))
        # ★마스크가 «폭 전부»(32 비트 적재)면 AND 가 항등이다 — 안 낸다 (숨은 레지스터 읽기의
        #   CR/GDTR 읽기).  좁은 적재(8·16)는 상위가 잔재라 마스크가 폭을 겸한다.
        if not (pe["w"] == 4 and pe["mask"] == 0xFFFFFFFF):
            self.w("je_alu_ri(e, JALU_AND, 4, %s, %du);" % (tgt, pe["mask"]))
        if keep:
            self.mcache[nm] = keep
            self.w("je_mov_rr64(e, %s, %s);   /* %s */" % (dst, keep, nm))

    # ── ★조건부 구간 — 모드 조회 캐시(`mcache`)의 «지배» 규칙 ────────────────────
    #
    # 캐시는 「한 명령 안에서 모드 비트는 안 변한다」에 기대는데, 그 값을 담는 **적재
    # 자체**는 그 자리를 지나야 일어난다.  `a or b` 의 `b`, `if` 의 팔처럼 조건부로만
    # 도는 구간에서 담긴 항목을 합류 뒤에 «재사용» 하면, 그 구간을 안 지난 경로에서는
    # 레지스터에 쓰레기가 있다.  실측 (2026-09-17, tcpuv86 CLI): `if_writable` 의
    # `iopl()==3 and !vme()` 가 R9 에 `vme` 를 담았고, IOPL≠3 경로에서 뒤의 `vme_v86()`
    # 이 그 R9 를 «재사용» → `unmodeled` 팔로 빠져 #GP 대신 VM 폴백.
    # ∴ 조건부 구간을 나갈 때 그 안에서 새로 담긴 항목을 버린다 (레지스터는 그냥 놀린다).
    def cond_region(self):
        import contextlib
        @contextlib.contextmanager
        def _cm():
            before = dict(self.mcache)
            fbefore = dict(self.flagvar)
            try:
                yield
            finally:
                self.mcache = before
                # ★조건 지역 값은 «두 길 모두에서 같은» 것만 남는다 (구간 안에서 다시 쓰였으면 버린다).
                self.flagvar = {k: v for k, v in fbefore.items() if self.flagvar.get(k) == v}
        return _cm()

    # ── 조건 — «값으로 만들지 않는다».  비교는 곧 jcc 다 ─────────────────
    def flag_eval(self, e, env):
        """산술 플래그 환경 하나에서 식의 값 — 플래그·조건 지역 값·상수 밖의 것이 있으면 None."""
        c = self.fold(e)
        if c is not None:
            return int(c)
        if isinstance(e, A.Field) and isinstance(e.base, A.Name) and e.base.id == "FLAG":
            return env[e.name] if e.name in env else None
        if isinstance(e, A.Name) and e.id in self.flagvar:
            return CC_TRUTH[self.flagvar[e.id]](env)
        if isinstance(e, A.Unary):
            v = self.flag_eval(self.expand(e.arg), env)
            if v is None:
                return None
            return int(v == 0) if e.op == "!" else (~v if e.op == "~" else (-v if e.op == "-" else None))
        if isinstance(e, A.Binary):
            a = self.flag_eval(self.expand(e.lhs), env)
            b = self.flag_eval(self.expand(e.rhs), env)
            if a is None or b is None:
                return None
            ops = {"^": lambda: a ^ b, "|": lambda: a | b, "&": lambda: a & b,
                   "==": lambda: int(a == b), "!=": lambda: int(a != b),
                   "and": lambda: int(bool(a) and bool(b)), "or": lambda: int(bool(a) or bool(b))}
            return ops[e.op]() if e.op in ops else None
        return None

    def flag_expr_cc(self, e, as_cond):
        """★§flags-resident — 산술 플래그의 불리언식 = x86 조건 코드 하나인가 (진리표로 맞춘다).
        `as_cond` 면 참/거짓(0 이 아닌가)으로, 아니면 값 그 자체(0/1)로 맞춘다.  아니면 None.
        ★식이 플래그를 하나도 안 읽으면 None (상수 접기의 일이다)."""
        if not self.neutral:
            return None
        e = self.expand(e)
        tab = []
        for env in _CC_ENVS:
            v = self.flag_eval(e, env)
            if v is None:
                return None
            tab.append(int(v != 0) if as_cond else v)
        if len(set(tab)) < 2:
            return None
        for cc, fn in enumerate(CC_TRUTH):
            if all(fn(env) == t for env, t in zip(_CC_ENVS, tab)):
                return cc
        return None

    def host_flag_cc(self, e):
        """★중립 모드에서 조건 = 호스트 EFLAGS 의 조건 코드 («참» 코드).  아니면 None."""
        cc = self.flag_expr_cc(e, True)
        if cc is not None:
            self.host_rd = True
        return cc

    def emit_host_jcc(self, cc, sites):
        n = self.newsite()
        self.w("UINT32 %s = je_jcc_fwd(e, 0x%Xu);   /* %s — 게스트 플래그를 호스트에서 */"
               % (n, cc, HOSTRD_TAG))
        self.mark(n)
        sites.append(n)

    def jumps_if_false(self, e, sites):
        """조건이 거짓일 때 뛰는 전방 점프를 `sites` 에 쌓는다."""
        e = self.expand(e)
        c = self.fold(e)
        if c is not None:
            if not c:
                sites.append(self.emit_jmp())      # 언제나 거짓 — 무조건 건너뛴다
            return
        _hc = self.host_flag_cc(e)
        if _hc is not None:
            self.emit_host_jcc(_hc ^ 1, sites); return
        if isinstance(e, A.Unary) and e.op == "!":
            self.jumps_if_true(e.arg, sites); return
        if isinstance(e, A.Binary) and e.op == "and":
            lc, rc = self.fold(e.lhs), self.fold(e.rhs)
            if lc is not None:                     # 접히면 그 항은 바이트가 없다
                if lc: self.jumps_if_false(e.rhs, sites)
                return
            if rc is not None:
                if rc: self.jumps_if_false(e.lhs, sites)
                return
            self.jumps_if_false(e.lhs, sites)
            with self.cond_region():               # ★오른쪽은 «조건부» 로 돈다 — 거기서 담은 조회는 합류 뒤 못 쓴다
                self.jumps_if_false(e.rhs, sites)
            return
        if isinstance(e, A.Binary) and e.op == "or":
            lc, rc = self.fold(e.lhs), self.fold(e.rhs)
            if lc is not None:
                if not lc: self.jumps_if_false(e.rhs, sites)
                return
            if rc is not None:
                if not rc: self.jumps_if_false(e.lhs, sites)
                return
            t = []
            self.jumps_if_true(e.lhs, t)           # 왼쪽이 참이면 본문으로
            with self.cond_region():
                self.jumps_if_false(e.rhs, sites)
            for s in t:
                self.patch(s)
            return
        if isinstance(e, A.Binary) and e.op in CC_FALSE:
            self.compare(e)
            sites.append(self.emit_jcc(CC_FALSE[e.op])); return
        # 그 밖 = 정수식.  0 이면 거짓이다.
        self.test_scope(e, 0x4, sites)             # JZ → 거짓
        return

    def jumps_if_true(self, e, sites):
        e = self.expand(e)
        c = self.fold(e)
        if c is not None:
            if c:
                sites.append(self.emit_jmp())
            return
        _hc = self.host_flag_cc(e)
        if _hc is not None:
            self.emit_host_jcc(_hc, sites); return
        if isinstance(e, A.Unary) and e.op == "!":
            self.jumps_if_false(e.arg, sites); return
        if isinstance(e, A.Binary) and e.op == "or":
            lc, rc = self.fold(e.lhs), self.fold(e.rhs)
            if lc is not None:
                if not lc: self.jumps_if_true(e.rhs, sites)
                return
            if rc is not None:
                if not rc: self.jumps_if_true(e.lhs, sites)
                return
            self.jumps_if_true(e.lhs, sites)
            with self.cond_region():
                self.jumps_if_true(e.rhs, sites)
            return
        if isinstance(e, A.Binary) and e.op == "and":
            lc, rc = self.fold(e.lhs), self.fold(e.rhs)
            if lc is not None:
                if lc: self.jumps_if_true(e.rhs, sites)
                return
            if rc is not None:
                if rc: self.jumps_if_true(e.lhs, sites)
                return
            f = []
            self.jumps_if_false(e.lhs, f)
            with self.cond_region():
                self.jumps_if_true(e.rhs, sites)
            for s in f:
                self.patch(s)
            return
        if isinstance(e, A.Binary) and e.op in CC_TRUE:
            self.compare(e)
            sites.append(self.emit_jcc(CC_TRUE[e.op])); return
        self.test_scope(e, 0x5, sites)             # JNZ → 참
        return

    def test_scope(self, e, cc, sites):
        """정수식을 계산해 0 인지 보고 점프를 쌓는다.

        ★임시 해제가 «테스트 뒤» 다 — 스필이 생기면 앞의 되돌리기가 방금 계산한
          값을 덮는다."""
        m = self.tmp_mark()
        t = self.tmp()
        self.value(e, t)
        self.w("je_test_rr(e, %d, %s, %s);" % (self.aw, t, t))
        sites.append(self.emit_jcc(cc))
        self.tmp_release(m)

    def compare(self, e):
        """비교를 낸다 — ★**폭은 «피연산자 폭»** 이다 (`aw` 가 아니다).

        `aw` 는 「값」의 규약이라 하한이 4 다.  그런데 자리 읽기는 좁은 폭이면
        **상위 절반을 안 지운다**(`je_load` 의 16 비트 형태) — 그 값을 32 비트로
        비교하면 스크래치의 잔여물이 결과를 바꾼다.  ★실측(2026-09-10): `LOOP` 의
        `cx != 0` 이 `cmp ecx, 0` 으로 나가 **CX 가 0 이어도 ZF 가 안 섰다**.
        ★이건 문 B 가 `flags(…)` 에 대해 이미 내린 결론과 **같은 규칙**이다 —
          게스트가 보는 것은 피연산자 폭이다.  그래서 그때 만든 함수를 그대로 쓴다.
        ★폭을 못 정하면(자리가 둘 이상이고 폭이 다르면) 종전대로 `aw` 다 — 고르는
          것이 이 함수의 일이 아니다."""
        w = self.flags_operand_w(e) or self.aw
        m = self.tmp_mark()
        rc = self.fold(e.rhs)
        lhs = self.expand(e.lhs)
        # ★`(x & imm) ==/!= 0` → `test x, imm` (따로 and 해 임시에 담고 0 과 비교하지 않는다).
        #   `((x >> k) & m) ==/!= 0` 도 `test x, m << k` (32 비트에 들 때) — 비트 하나 검사가 흔한 모양이다.
        if rc == 0 and e.op in ("==", "!=") and isinstance(lhs, A.Binary) and lhs.op == "&" \
                and self.fold(lhs.rhs) is not None:
            src_, msk_ = lhs.lhs, self.fold(lhs.rhs) & 0xFFFFFFFF
            inner_ = self.expand(src_)
            if isinstance(inner_, A.Binary) and inner_.op == ">>" and self.fold(inner_.rhs) is not None:
                k_ = self.fold(inner_.rhs)
                if 0 <= k_ < 32 and (msk_ << k_) <= 0xFFFFFFFF:
                    src_, msk_ = inner_.lhs, msk_ << k_
            r_ = self.reg_of(src_)
            if r_ is None:
                r_ = self.tmp()
                self.value(src_, r_)
            self.w("je_test_ri(e, %d, %s, 0x%Xu);" % (w, r_, msk_))
            self.tmp_release(m)
            return
        # ★왼쪽이 레지스터에 사는 지역 값이면 그 레지스터로 곧장 비교한다 (임시로 옮기지 않는다)
        a = self.reg_of(lhs)
        if a is None:
            a = self.tmp()
            self.value(e.lhs, a)
        if rc is not None:
            self.w("je_alu_ri(e, JALU_CMP, %d, %s, 0x%Xu);"
                   % (w, a, rc & 0xFFFFFFFF))
        else:
            b = self.tmp(a)
            self.value(e.rhs, b)
            self.w("je_alu_rr(e, JALU_CMP, %d, %s, %s);" % (w, a, b))
        self.tmp_release(m)

    # ── ★§flags-resident — 조건 종결자를 플래그 중립으로 (loop · jcxz · loopz) ─────────────
    def branch_neutral(self, e_):
        """술어 = 산술 플래그 식 항들 ∧ «값 == 0 / != 0» 항 (하나까지).  플래그 항은 호스트 `jcc` 로 not-taken
        쪽에 보내고(호스트 EFLAGS = 게스트 플래그), 값 항은 `xchg rcx, T ; jrcxz` 로 가른 뒤 **양쪽 팔에서**
        ECX 의 집을 되돌린다.  taken 은 `jmp rel32` 자리(꼬리가 채운다).  모양이 안 맞으면 False (옛 길)."""
        terms = []

        def flat(x):
            x = self.expand(x)
            if isinstance(x, A.Binary) and x.op == "and":
                flat(x.lhs); flat(x.rhs)
            else:
                terms.append(x)
        flat(e_)
        ztest = None
        fterms = []
        for t_ in terms:
            if self.flag_expr_cc(t_, True) is not None:
                fterms.append(t_)
            elif (isinstance(t_, A.Binary) and t_.op in ("==", "!=") and self.fold(t_.rhs) == 0
                  and ztest is None):
                ztest = t_
            else:
                return False
        if ztest is None:
            _cc = self.host_flag_cc(e_)
            if _cc is None:
                return False
            self.w("(void)ft; (void)taken; (void)fw;")
            self.w("{ UINT32 at_br_;")
            self.w("  je_emit_jcc_site(e, %du, &at_br_);   /* 진짜 분기 (%s) */" % (_cc, HOSTRD_TAG))
            self.w("  if (!jlink_rec_tc(R, JLINK_TC_BRANCH_SITE, 4u, at_br_)) return 0; }")
            return True
        nt = []
        for t_ in fterms:
            self.jumps_if_false(t_, nt)            # 호스트 jcc (게스트 플래그를 읽는다) → not-taken
        m_ = self.tmp_mark()
        T = self.tmp()
        self.value(ztest.lhs, T)
        self.w("(void)ft; (void)taken; (void)fw;")
        self.w("{ UINT32 at_br_, z_, j_;")
        self.w("  je_xchg_rr_w(e, 8, JR_RCX, %s);   /* 판정 값 ↔ ECX 의 집 (플래그 안 건드림) */" % T)
        self.w("  z_ = je_jrcxz_fwd(e);")
        self.w("  je_xchg_rr_w(e, 8, JR_RCX, %s);   /* 집 복구 */" % T)
        if ztest.op == "!=":
            # 0 아님 → taken
            self.w("  je_emit_jmp_site(e, &at_br_);   /* taken — 꼬리가 채운다 */")
            self.w("  je_patch_fwd8(e, z_);")
            self.w("  je_xchg_rr_w(e, 8, JR_RCX, %s);   /* 집 복구 (0 → not-taken) */" % T)
            self.w("  (void)j_;")
        else:
            # 0 → taken
            self.w("  j_ = je_jmp8_fwd(e);                /* 0 아님 → not-taken */")
            self.w("  je_patch_fwd8(e, z_);")
            self.w("  je_xchg_rr_w(e, 8, JR_RCX, %s);   /* 집 복구 */" % T)
            self.w("  je_emit_jmp_site(e, &at_br_);   /* taken — 꼬리가 채운다 */")
            self.w("  je_patch_fwd8(e, j_);")
        self.w("  if (!jlink_rec_tc(R, JLINK_TC_BRANCH_SITE, 4u, at_br_)) return 0; }")
        self.tmp_release(m_)
        for s_ in nt:
            self.patch(s_)
        return True

    # ── 전방 점프 — 자리를 «C 지역변수» 로 들고 있다가 나중에 패친다 ─────
    def newsite(self):
        n = "s%d_" % len(self.sites); self.sites.append(n); return n

    def patch(self, site):
        """전방 점프를 «메운다».

        ★seg 판에서는 굽은 변위가 「구멍을 0 바이트로 센 거리」다.  모자란 것은
        건너뛴 구멍들의 길이뿐이고, 그 «어느 구멍인가» 는 여기서 이미 안다 —
        점프를 낼 때와 지금 사이에 닫힌 구멍이 그것이다.  좌표에서 되살릴 이유가
        없다 (`je_patch_fwd` 는 그대로 부른다: 굽는 동안의 값이 결정적이라 구멍
        «발견» 이 그것을 값 구멍으로 오인하지 않는다)."""
        if self.seg:
            self.w("jlink_rec_jend(R, %s_j_);" % site.rstrip("_"))
        self.w("je_patch_fwd(e, %s);" % site)

    def emit_jcc(self, cc):
        n = self.newsite()
        self.w("UINT32 %s = je_jcc_fwd(e, 0x%Xu);" % (n, cc))
        self.mark(n)
        return n

    def emit_jmp(self):
        n = self.newsite()
        self.w("UINT32 %s = je_jmp_fwd(e);" % n)
        self.mark(n)
        return n

    def mark(self, n):
        """★점프를 «낸» 자리를 적는다 — 여기서부터 메울 때까지 닫히는 구멍이
        곧 이 점프가 건너뛰는 구멍이다."""
        if self.seg:
            self.w("unsigned %s_j_ = jlink_rec_jbegin(e, R, %s);"
                   % (n.rstrip("_"), n))

    # ── 자리 ─────────────────────────────────────────────────────────────
    def addr_reg(self, p):
        """★★「값에 달린 주소」의 `v` 가 **지금 어느 레지스터에 사나** (§②③ 3c).

        ★★순서가 계약이다: 접근은 **faulting** 자리이므로, 접근이 나가는 시점에 그
          레지스터가 «이미» 살아 있어야 한다.  여기서 값을 만들지 않는 것이 그
          계약의 다른 half 다 — 값은 `var` 대입이 «먼저» 만들어 두었고, EA 머리도
          접근도 `R8`–`R11` 을 안 건드린다 (`ARCHITECTURE.md` §4-a ②③, 실측 ✔).
        ★★칸으로 스필된 값은 **거절**한다.  실물화하려면 `R8`–`R11` 하나를 비워야
          하는데, 스필됐다는 것 자체가 넷이 다 찼다는 뜻이고, 비우고 되돌리는 자리가
          접근을 사이에 두고 갈린다 — 조용히 틀릴 자리라 지금은 안 연다."""
        nm = p.get("add")
        if nm is None:
            return "0u"
        if nm not in self.vars:
            raise DslError("「값에 달린 주소」의 `%s` 가 지역 값이 아니다 — 더한 값은 "
                           "`var` 여야 그 집이 레지스터로 정해진다" % nm,
                           getattr(self.op, "tok", None))
        h = self.vars[nm]
        if self.is_slot(h):
            raise DslError("「값에 달린 주소」의 `%s` 가 vcpu 칸으로 스필됐다 — 접근 "
                           "«전» 실물화에 쓸 `R8`–`R11` 이 없다 (§②③ 3c).  본문의 "
                           "지역 값을 줄이면 열린다" % nm,
                           getattr(self.op, "tok", None))
        return h

    def read_place(self, nm, dst):
        """자리 하나를 읽는다.

        ★★**자리 접근은 규약 다섯(RAX·RCX·RDX·RSI·RDI)을 통째로 깰 수 있다** — 그
          접근이 겹 호출이면(STR·STK·느린 MEM) 그 다섯이 인수·스크래치다.  이
          파일 머리말이 그 규약을 적어 두었다: 「중간값은 자리 접근 «사이» 에서만
          산다」.  그런데 `flags(d - s)`(SCAS/CMPS)는 왼쪽을 임시에 담아 둔 채
          오른쪽 «자리» 를 읽으므로 그 규약을 **어긴다**.
        ∴ «레지스터에 사는» 열린 임시를 접근 앞뒤로 vcpu 칸에 대피시킨다.
        ★열린 임시가 없으면 한 줄도 안 난다."""
        p = self.places[nm]
        if self.res and (p.get("kind") in ("REG", "FIX", "MEM", "STR") or p.get("kind") is None):
            return self.res_read_place(nm, dst)   # ★kind=None = 계산된 MEM(값에 달린 주소)
        saved = []
        for (r, si) in self.tstack:
            if si is not None or r == dst:
                continue          # 이미 칸에 살거나, 곧 덮일 자리다
            k = self.slot_take()
            self.w("je_store_d(e, %s, 8, JR_BASE, JIT_LET_DISP(%d));"
                   "   /* ★자리 접근이 규약 레지스터를 깬다 — 대피 */" % (r, k))
            saved.append((r, k))
        ls = self.be.load_lines(p["idx"], self.VAL, p["plan"], p["kind"],
                                p["w"], p["rmw"], ind="    ", seg=self.seg,
                                kindfix=p.get("fix"), strinfo=p.get("str"),
                                addhr=self.addr_reg(p), stkb=p.get("stkb"))
        self.out.extend(ls)
        # ★★값은 «산술 폭»(`aw`)으로 산다 — 좁은 자리(8·16 비트)의 읽기는 상위를
        #   0 으로 넓힌다.  안 넓히면 `mov ax, […]` 가 상위 48 비트를 그대로 두고,
        #   그 값이 폭을 안 묻는 소비자(겹 인수 · 32 비트 비교)로 가면 쓰레기가
        #   실린다.  예: `elems(dst, cx)` 의 `want` 가 CX=512 대신
        #   «상위 잔재 | 512» 로 넘어가 런이 요청보다 **길게** 접혔다 — FreeDOS 부트
        #   섹터의 FAT 복사가 5 배로 늘어 「sector not found」로 멈췄다.
        #   ★자리 폭이 곧 «적재 폭» 인 종류에서만 — `FAR` 은 w+2 를 싣고(먼 포인터),
        #     `FLAGS`·`IPVAL` 은 제 폭의 필드다.  거기서 넓히면 값을 자른다
        #     (실측: 먼 호출의 세그먼트가 잘려 CS=0 으로 뛰었다).
        _pw = p.get("w")
        if isinstance(_pw, int) and _pw < 4 and p.get("kind") in ("REG", "MEM", "IMM", "FIX", "STR"):
            self.w("je_movx_rr(e, %s, %s, %d, 4, FALSE);   /* ★값 규약 — aw 로 0 확장 */"
                   % (self.VAL, self.VAL, _pw))
        for (r, k) in reversed(saved):
            self.w("je_load_d(e, %s, 8, JR_BASE, JIT_LET_DISP(%d));"
                   "   /* ★복구 */" % (r, k))
            self.slot_give(k)
        if dst != self.VAL:
            self.w("je_mov_rr64(e, %s, %s);" % (dst, self.VAL))

    # ══ ★★E1 R5-c — 잔류 몸의 자리 접근 ═══════════════════════════════════════
    def _res_setup(self, places):
        """REG 자리마다 자리표시자를 정하고, 본문에 겹 호출이 있는지 센다."""
        nw = nb = 0
        for nm in sorted(places, key=lambda n: places[n]["idx"]):
            p = places[nm]
            if p.get("kind") != "REG":
                continue
            if p.get("w") == 1:
                self.res_ph[nm] = self.RES_PH_B[nb % len(self.RES_PH_B)]; nb += 1
            else:
                self.res_ph[nm] = self.RES_PH_W[nw % len(self.RES_PH_W)]; nw += 1
        from .embackend import prim_emit

        def walk(n):
            if isinstance(n, A.Call) and isinstance(n.fn, A.Name):
                try:
                    if prim_emit(n.fn.id).get("form") == "callprim":
                        return True
                except DslError:
                    pass
            if isinstance(n, (A.Token, A.ForIn)):
                return True
            for _k, v_ in list(getattr(n, "__dict__", {}).items()):
                if isinstance(v_, A.Node) and walk(v_):
                    return True
                if isinstance(v_, list):
                    for x_ in v_:
                        if isinstance(x_, A.Node) and walk(x_):
                            return True
            return False
        self.res_has_call = any(walk(st) for st in self.body)
        # ★write-through 의 둘째 이유 — MEM 쓰기의 «자기수정 bail» 은 그 명령을 «끝난 것»(done+1)
        #   으로 세므로, 그 앞의 REG 쓰기가 집에만 있으면 잃는다 (브릿지 되쓰기는 bail 뒤라 안 돈다).
        #   ∴ MEM 자리가 하나라도 있으면 REG/FIX 쓰기를 파일에도 쓴다.
        self.res_wt = self.res_has_call or any(p_.get("kind") == "MEM" for p_ in places.values())

    def res_plc(self, w):
        return {1: "JED_PLC_GPR1", 2: "JED_PLC_GPR2", 4: "JED_PLC_GPR4"}[int(w)]

    def res_spill_tmps(self, keep):
        """열린 레지스터 임시를 칸에 대피한다 (접근 꼬리가 RSI·RDI·R11 을 깬다)."""
        saved = []
        for (r, si) in self.tstack:
            if si is not None or r == keep:
                continue
            k = self.slot_take()
            self.w("je_store_d(e, %s, 8, JR_BASE, JIT_LET_DISP(%d));"
                   "   /* ★접근 꼬리가 RSI·RDI·R11 을 깬다 — 대피 */" % (r, k))
            saved.append((r, k))
        return saved

    def res_restore_tmps(self, saved):
        for (r, k) in reversed(saved):
            self.w("je_load_d(e, %s, 8, JR_BASE, JIT_LET_DISP(%d));   /* ★복구 */" % (r, k))
            self.slot_give(k)

    def res_read_place(self, nm, dst):
        p = self.places[nm]
        w = int(p["w"] or 4)
        V = self.VAL
        if p["kind"] == "REG" and self.procmode:
            raise DslError("§opproc: proc 판에서 레지스터 피연산자를 «읽는» 몸은 아직 못 옮긴다 (셸이 값을 넘기는 규칙이 없다)", None)
        if p["kind"] == "REG":
            ph = self.res_ph[nm]
            if w == 4:
                self.w("je_mov_rr_w(e, 4, %s, %s);   /* [res] 집에서 읽는다 */" % (V, ph))
            elif w == 2:
                self.w("je_movx_rr(e, %s, %s, 2, 4, FALSE);   /* [res] 집에서 (0 확장) */" % (V, ph))
            else:
                self.w("je_movx_rr_lo8(e, %s, %s, 4, FALSE);   /* [res] 집의 바이트 (REX 없음) */" % (V, ph))
            self.w("if (!jlink_rec_reg_last(e, R, %du, %s, JLINK_RW_R, %s)) return 0;   /* [res] */"
                   % (self.be.mat_of(p["idx"]), self.res_plc(w), ph))
        elif p["kind"] == "FIX":
            idx = int(self.be._fx_index[p["idx"]])
            home = self.RES_HOME[idx if w > 1 else (idx & 3)]
            if w == 4:
                self.w("je_mov_rr_w(e, 4, %s, %s);   /* [res] 고정 자리 */" % (V, home))
            elif w == 2:
                self.w("je_movx_rr(e, %s, %s, 2, 4, FALSE);   /* [res] 고정 자리 (0 확장) */" % (V, home))
            else:
                self.w("je_movx_rr_lo8(e, %s, %du, 4, FALSE);   /* [res] 고정 바이트 자리 */" % (V, idx))
            self.w("if (!jlink_rec_reg_fixedidx(R, %du, %s, JLINK_RW_R)) return 0;   /* [res] 고정 자리 */"
                   % (idx, self.res_plc(w)))
        elif p["kind"] == "STR":   # STR — 움직이는 자리 (R5-e).  해결자(recipe 7 RES)가 EA base(SI/DI)를 집에서
                #   읽어 res_front_j 로 포인터를 세운 «뒤» 값을 V(=RES_VAL)에 실는다.
            saved = self.res_spill_tmps(dst)
            self.out.extend(self.be.load_lines(p["idx"], V, p.get("plan"), "STR", w,
                                               p.get("rmw"), ind="    ", seg=True,
                                               strinfo=p.get("str"), addhr=self.addr_reg(p),
                                               res=True))
            if w < 4:
                self.w("je_movx_rr(e, %s, %s, %d, 4, FALSE);   /* ★값 규약 — aw 로 0 확장 */" % (V, V, w))
            self.res_restore_tmps(saved)
        else:   # MEM — kind=="MEM" 또는 None(계산된 MEM, 값에 달린 주소).  앞 구멍(읽기) → RSI = 포인터 → 값을 RSI 로
            # ★★R7 — `FAR` 자리(먼 포인터)는 접근 폭이 **w + 2** 다 (오프셋 + 선택자).  축의 폭 `w` 로 읽으면 선택자가
            #   잘려 CS=0 으로 뛴다 (실측: far call [mem] 사본이 SeaBIOS POST 에서 0:d13e 로 탈선, 2026-09-16).
            #   [rsi] 폼은 1·2·4 뿐이라 6 은 `emit_one_calc` 가 `_res_calc` 에서 미리 거른다.
            aw = w + 2 if p["idx"] in getattr(self.be, "_far", ()) else w
            if aw not in (1, 2, 4, 6, 8):
                raise DslError("잔류 레인: 접근 폭 %d 의 [rsi] 폼이 없다 (FAR)" % aw, None)
            saved = self.res_spill_tmps(dst)
            mf = self.be.memf(p["idx"], p["plan"], "read")   # 카테고리 (게이트 절반)
            self.out.extend(self.be.acc_lines(0, self.be.mat_of(p["idx"]), "JR_RSI", "FALSE",
                                              "(%s | JIT_MEMF_RES)" % mf, "    ",
                                              w=str(aw), add_hr=self.addr_reg(p)))
            if aw == 6:
                # ★R7 — m16:32 (6 바이트 먼 포인터): [rsi] 폼 둘로 — 선택자(+4) 를 먼저 R11 에, 오프셋을 RSI 에.
                #   접근 기구(빠른 꼬리 · 느린 겹)는 6 을 안다 (페이지 걸침 검사 `0x1000 - w` · `lmem_get_core`).
                self.w("je_loadzx16_m0(e, JR_R11, 4);   /* [res] 선택자 ← [rsi+4] */")
                self.w("je_mov_rm0(e, 4, JR_RSI);   /* [res] 오프셋 ← [rsi] */")
                self.w("je_shift_ri(e, 4u, 8, JR_R11, 32u);   /* shl r11, 32 */")
                self.w("je_alu_rr(e, JALU_OR, 8, JR_RSI, JR_R11);   /* 48 비트 값 */")
            else:
                self.w("je_mov_rm0(e, %d, JR_RSI);   /* [res] 값 ← [rsi] */" % aw)
            if aw < 4:
                self.w("je_movx_rr(e, JR_RSI, JR_RSI, %d, 4, FALSE);   /* ★값 규약 — aw 로 0 확장 */" % aw)
            self.res_restore_tmps(saved)
        if dst != V:
            self.w("je_mov_rr64(e, %s, %s);" % (dst, V))

    def res_write_place(self, nm, src):
        p = self.places[nm]
        w = int(p["w"] or 4)
        if p["kind"] == "REG" and self.procmode:
            # ★§opproc — proc 판에는 피연산자 레지스터가 없다: 값은 «결과» 로 나가고 셸이 받아 그 자리에 쓴다 (폭은 셸의 자리가 자른다)
            self.w("je_store_d(e, %s, 8, JR_BASE, JIT_PRES_DISP);   /* §opproc — 레지스터 자리 쓰기 → 결과 칸 */" % src)
            self._pres = True
            return
        if p["kind"] == "REG":
            ph = self.res_ph[nm]
            if w >= 2:
                self.w("je_mov_rr_w(e, %d, %s, %s);   /* [res] 집에 쓴다 */" % (w, ph, src))
            else:
                # ★바이트 쓰기는 메모리를 거친다 — `mov P8, src8` 은 src 가 SIL/DIL/R11B 라 REX 가
                #   붙고, REX 가 있으면 자리표시자 4..7 이 AH..BH 가 아니다 (DESIGN-RESIDENCY §4).
                k = self.slot_take()
                self.w("je_store_d(e, %s, 1, JR_BASE, JIT_LET_DISP(%d));   /* [res] 바이트를 칸에 */" % (src, k))
                self.w("je_load(e, %s, 1, (INT8)JIT_LET_DISP(%d));   /* [res] 칸 → 집의 바이트 (REX 없음) */" % (ph, k))
                self.slot_give(k)
            self.w("if (!jlink_rec_reg_last(e, R, %du, %s, JLINK_RW_W, %s)) return 0;   /* [res] */"
                   % (self.be.mat_of(p["idx"]), self.res_plc(w), ph))
            if self.res_wt:
                # ★write-through — 겹 뒤 «집 여덟 되읽기» / MEM 쓰기의 자기수정 bail 이 이 쓰기를
                #   되돌리거나 잃지 않게 파일에도 쓴다 (`_res_setup` 의 두 이유).
                self.res_file_store(p, src, w)
            return
        if p["kind"] == "FIX":
            idx = int(self.be._fx_index[p["idx"]])
            home = self.RES_HOME[idx if w > 1 else (idx & 3)]
            if w >= 2:
                self.w("je_mov_rr_w(e, %d, %s, %s);   /* [res] 고정 자리에 쓴다 */" % (w, home, src))
            else:
                k = self.slot_take()
                self.w("je_store_d(e, %s, 1, JR_BASE, JIT_LET_DISP(%d));" % (src, k))
                self.w("je_load(e, %du, 1, (INT8)JIT_LET_DISP(%d));   /* [res] 칸 → 고정 바이트 자리 */" % (idx, k))
                self.slot_give(k)
            self.w("if (!jlink_rec_reg_fixedidx(R, %du, %s, JLINK_RW_W)) return 0;   /* [res] 고정 자리 */"
                   % (idx, self.res_plc(w)))
            if self.res_wt:
                self.res_file_store(p, src, w)
            return
        if p["kind"] == "STR":   # STR — 움직이는 자리 (R5-e).  값을 str_wval 칸에 내리고
            #   (EA 계산이 RSI/RDI/R11 을 깬다), 해결자(recipe 8 RES)가 포인터를 세운 «뒤»
            #   그 칸을 되읽어 [rsi] 에 넣고 뒤 구멍(put-if-slow)을 낸다.
            self.w("je_store_d(e, %s, 8, JR_BASE, JIT_STRWVAL_DISP);   /* [res] 문자열 쓸 값 — 꼬리를 건넌다 */" % src)
            saved = self.res_spill_tmps(src)
            self.out.extend(self.be.store_lines(p["idx"], src, "STR", w,
                                                ind="    ", seg=True, strinfo=p.get("str"),
                                                addhr=self.addr_reg(p), res=True,
                                                defer=self.smc_defer_here()))
            self.res_restore_tmps(saved)
            return
        # MEM — 값은 var 레지스터(R8~R10 — 접근이 안 깬다)가 나른다: 이미 거기 살면 그대로, 아니면 빈 var 로 옮긴다.
        #   §mat-hole — 그러면 본문이 `mov [rsi], rV` 한 명령이라 재료 구멍이 된다 (칸 되받기 없음).
        #   빈 var 가 없을 때만 칸에 두고 R11 로 되받는다.
        dfr_ = "TRUE" if self.smc_defer_here() else "FALSE"
        cr = src if src in self.RES_VARS and src not in self.free else (self.free[0] if self.free else None)
        if cr is not None:
            if cr != src:
                self.w("je_mov_rr64(e, %s, %s);   /* [res] 쓸 값 → var (접근이 안 깬다) */" % (cr, src))
            saved = self.res_spill_tmps(src)
            self.out.extend(self.be.acc_lines(0, self.be.mat_of(p["idx"]), "JR_RSI", dfr_,
                                              "(JIT_MEMF_STORE | JIT_MEMF_RES)", "    ",
                                              w=str(w), add_hr=self.addr_reg(p)))
            self.w("je_mov_m0r(e, %d, %s);   /* [res] [rsi] ← 값 */" % (w, cr))
            self.out.extend(self.be.acc_lines(1, self.be.mat_of(p["idx"]), "0u", dfr_,
                                              "(JIT_MEMF_STORE | JIT_MEMF_RES)", "    ",
                                              w=str(w), add_hr=self.addr_reg(p)))
            self.res_restore_tmps(saved)
            return
        k = self.slot_take()
        self.w("je_store_d(e, %s, 8, JR_BASE, JIT_LET_DISP(%d));   /* [res] 쓸 값 — 꼬리를 건넌다 */" % (src, k))
        saved = self.res_spill_tmps(src)
        self.out.extend(self.be.acc_lines(0, self.be.mat_of(p["idx"]), "JR_RSI", dfr_,
                                          "(JIT_MEMF_STORE | JIT_MEMF_RES)", "    ",
                                          w=str(w), add_hr=self.addr_reg(p)))
        self.w("je_load_d(e, JR_R11, 8, JR_BASE, JIT_LET_DISP(%d));" % k)
        self.w("je_mov_m0r(e, %d, JR_R11);   /* [res] [rsi] ← 값 */" % w)
        self.out.extend(self.be.acc_lines(1, self.be.mat_of(p["idx"]), "0u", dfr_,
                                          "(JIT_MEMF_STORE | JIT_MEMF_RES)", "    ",
                                          w=str(w), add_hr=self.addr_reg(p)))
        self.res_restore_tmps(saved)
        self.slot_give(k)

    def res_file_store(self, p, src, w):
        """파일(레지스터 파일)에도 쓴다 — `je_store_d` 한 줄 (REX 를 안다: src 가 SIL/DIL/R11B 다).
        폭 4 는 8 바이트로 쓴다 (32 비트 산술 뒤라 상위가 0 — 칸의 상위 절반도 0 이 맞다).
        자리가 인수(REG)면 SLOT 값 구멍을 선언한다 — 변위 disp8 은 마지막 바이트다."""
        sw = 8 if w == 4 else w
        if p["kind"] == "FIX":
            idx = int(self.be._fx_index[p["idx"]])
            self.w("je_store_d(e, %s, %d, JR_BASE, jit_reg_disp_slot(%du, %s));   /* [res] write-through */"
                   % (src, sw, (idx & 3) if w == 1 else idx, "TRUE" if (w == 1 and idx >= 4) else "FALSE"))
            return
        self.w("je_store_d(e, %s, %d, JR_BASE, (int)(INT8)jed_slot_disp((const void *)0, %s, slots[%d]));"
               "   /* [res] write-through */" % (src, sw, self.res_plc(w), self.be.mat_of(p["idx"])))
        self.w("if (!jlink_rec_val(e, R, JLINK_ROLE_SLOT, %du, %s, 1u, 0, e->len - 1u, JLINK_RW_W)) return 0;"
               % (self.be.mat_of(p["idx"]), self.res_plc(w)))

    def res_reload_homes(self):
        """겹 뒤 — 집 여덟을 파일에서 되읽는다 (파일이 정본이다).  ★DESIGN-RESIDENCY §12 «C 호출 괄호» 의 reload-8:
        `je_load_homes` 가 같은 여덟 줄을 내고 `homes_live` 를 1 로 되돌린다 (바이트 불변)."""
        self.w("je_load_homes(e);   /* [res] 겹 뒤 되읽기 — 집이 다시 산다 */")

    def raw_stub_call(self, name):
        """§call-stub RAW — `movabs rax,&fn ; call rax`(12 B) 대신 `call [rbp+STUB]`(6 B).  인자·결과(RAX)는
        그대로.  **wrap 몸(집 죽음)에서만** — 스텁이 flush/reload 를 안 내므로 집이 살아 있으면 겹이 집을 깬다."""
        if self.res:
            raise DslError("RAW 스텁은 집이 죽은 몸(wrap)에서만 — `%s` 가 잔류 렌더에서 불렸다" % name,
                           getattr(self.op, "tok", None))
        self.w("je_call_mem_d(e, JR_BASE, JIT_CALLSTUB_DISP(JSTUB_IDX(JSTUB_%s_RAW, 0u)));   /* §call-stub RAW */" % name)

    def res_flush_homes(self, why):
        """겹 «앞» — 집 여덟을 파일에 내린다 (DESIGN-RESIDENCY §12 «C 호출 괄호» 의 flush-8).  ★인자 마샬링·`movabs RAX`
        보다 **앞** 이어야 한다 — 그것들이 RAX/RCX/RDX(EAX/ECX/EDX 의 집)를 깬다.  이미 내려져
        있으면(겹 직후의 Raise) 아무것도 안 낸다 — 비트가 굽기 시점에 상수라 바이트도 상수다."""
        if not self.res:
            return
        self.w("if (e->homes_live) je_flush_homes(e);   /* [res] %s 앞 — 집 → 파일 */" % why)

    # ── 자리의 «전진» — 되쓰기가 아니다 ──────────────────────────────────
    def advance(self, st):
        """`advance <자리> by <식>;` — 자리의 **주소가** 움직인다 (문자열 명령).

        ★인덱스는 **주소 크기로 접힌다**.  그 접기를 빠뜨리면 16비트 STOSW 가
          세그먼트 «밖» 으로 새어 나간다 (실측된 결함 — `string.dsl` 머리말).
          여기서는 접기가 **저장 폭**이다: 2 바이트를 쓰면 상위 절반이 그대로
          남는다 (`(gpr & ~0xFFFF) | ix` 와 같은 뜻).
        ★전진은 접근이 **성공한 뒤**에만 온다 — 문 순서가 그 계약이고, 실패는
          그 앞에서 bail 한다."""
        p = self.places.get(st.place)    # ★`place` 는 자리 «이름» 이다 (파서)
        si = (p or {}).get("str")
        if si is None:
            raise DslError("`advance` 는 «움직이는 자리»(STR)에만 내린다",
                           getattr(st, "tok", None))
        d = self.fold(st.by)
        disp = "jit_reg_disp_slot(%du, FALSE)" % si["slot"]
        # ── ★★E1 R5-e — 잔류 몸: SI/DI 는 «집» 에 산다 (고정 매핑).  파일이 아니라
        #   집에서 전진한다.  ★접기는 **덧셈 폭**이다 (파일 판의 «저장 폭» 이 아니라):
        #   집을 aw 폭으로 더하면 a16 은 16비트에서 wrap 해 ESI 상위로 자리올림이 안 샌다
        #   (파일 판은 32비트로 더하고 좁은 저장으로 버렸지만, 집은 레지스터라 그럴 수 없다).
        #   그 뒤 파일에도 써 둔다(write-through) — 브릿지가 SI/DI 를 R 로만 적재해 flush 를
        #   안 하므로, 파일 최신은 이 write-through 가 진다.
        if self.res:
            home = self.RES_HOME[si["slot"]]
            aw = si["aw"]
            if d is None:
                m = self.tmp_mark()
                v = self.tmp()
                self.value(st.by, v)
                self.w("je_alu_rr(e, JALU_ADD, %d, %s, %s);   /* [res] 전진 — 집에서 (aw 폭이라 wrap) */"
                       % (aw, home, v))
                self.tmp_release(m)
            elif self.neutral and aw in (2, 4):
                _d = d & 0xFFFFFFFF
                _d = _d - (1 << 32) if _d & 0x80000000 else _d
                self.w("je_lea_w(e, %d, %s, %s, %d);   /* [res] 전진 — 집에서 (중립 · aw 폭이라 wrap) */"
                       % (aw, home, home, _d))
            else:
                self.w("je_alu_ri(e, JALU_ADD, %d, %s, 0x%Xu);   /* [res] 전진 — 집에서 (aw 폭이라 wrap) */"
                       % (aw, home, d & 0xFFFFFFFF))
            self.w("je_store (e, %s, %d, %s);   /* [res] write-through — 파일도 최신 */"
                   % (home, aw, disp))
            return
        # ★자리를 «읽고 고쳐 쓴다».  담아 둔 모드 조회는 안 깨진다 (GPR 만 건드린다).
        m = self.tmp_mark()
        t = self.tmp()
        if d is None:
            # ★★«런» — 전진도 «실제로 돈 만큼» 이다 (`t.count * w`).  빌드 상수가
            #   아니지만 **모양은 축의 함수**다 (`LANGUAGE.md` §5.2 의 그 불변량):
            #   런타임인 것은 값뿐이고 나가는 바이트는 이 특수화에서 굳어 있다.
            v = self.tmp(t)
            self.value(st.by, v)
            self.w("je_load  (e, %s, %d, %s);   /* %s */"
                   % (t, si["aw"], disp, si["idx"]))
            self.w("je_alu_rr(e, JALU_ADD, 4, %s, %s);   /* ★주소 산술 — 저장이 aw 로 자른다 */"
                   % (t, v))
        else:
            self.w("je_load  (e, %s, %d, %s);   /* %s */"
                   % (t, si["aw"], disp, si["idx"]))
            if self.neutral:
                _d = d & 0xFFFFFFFF
                _d = _d - (1 << 32) if _d & 0x80000000 else _d
                self.w("je_lea_w(e, 4, %s, %s, %d);   /* ★주소 산술 (중립) — 저장이 aw 로 자른다 */"
                       % (t, t, _d))
            else:
                self.w("je_alu_ri(e, JALU_ADD, 4, %s, 0x%Xu);   /* ★주소 산술 — 저장이 aw 로 자른다 */"
                       % (t, d & 0xFFFFFFFF))
        self.w("je_store (e, %s, %d, %s);   /* ★주소 크기로 접힌다 */"
               % (t, si["aw"], disp))
        self.tmp_release(m)

    # ── ★★«런» — 토큰 하나와 짝 순회 ────────────────
    #
    # ★★**루프를 안 낸다.**  `for e in t` 는 토큰이 든 증명(「한 페이지 · RAM ·
    #   연속 · 정렬 · 겹치지 않음」)의 따름정리로 **벌크 하나**가 된다 — C 레인이
    #   이미 그렇게 내리고(`run_bulk_shape`), 그 판정을 여기서 다시 적지 않는다.
    # ★★그래서 이 셰이프가 「고정 바이트 + 구멍」 모델 «안» 이다: 겹 호출 셋과
    #   그 거절 팔뿐이고, 나가는 바이트가 이 특수화에서 굳어 있다.
    # ★토큰(`str_tok_t`)은 겹 호출 셋을 **건너 살아야** 해서 `jit_vcpu_t.runtok`
    #   에 산다.  몸은 그 구조체의 칸을 **하나도 안 짚는다** — 해결이 원소 수를
    #   «값» 으로 돌려주기 때문이다.
    # ★★**0 은 값이다**.  `t.count` 가 0 이면 `for` 는 아무것도 안 하고, 본문이 그 값을 보고 원소 하나로 간다.
    #   벌크가 실행 중에 사양하면(장치 런) `t.count` 를 0 으로 «되쓴다» — 그때
    #   아무것도 안 쓰였으므로 값과 사실이 같다.
    def token_stmt(self, st):
        # ★① 튜플 자리 — `elems((dst,src), cx)` (movs/cmps).  새 모델: 토큰은 «가벼운
        #   컴파일-타임 핸들»(자리들 + want)일 뿐이고 «측정+실행+마감»은 bulk_run 이
        #   한 겹으로 한다 → 여기선 런타임 코드를 **안 낸다**(runtok 슬롯도 안 쓴다).
        #   단일 자리는 아래.
        if isinstance(st.place, list):
            if not self.seg:
                raise DslError("«런» 은 자리 레인에서만 내린다", getattr(st, "tok", None))
            places = []
            for pn in st.place:
                pp  = self.places.get(pn)
                ssi = (pp or {}).get("str")
                if ssi is None:
                    raise DslError("`elems((…))` 의 자리는 전부 «움직이는 자리»(STR)여야 한다",
                                   getattr(st, "tok", None))
                places.append((pn, ssi, (pp or {}).get("w") or self.W))
            self.toks[st.name] = dict(bulk=True, tuple=places, want=st.want)
            return
        p  = self.places.get(st.place)
        si = (p or {}).get("str")
        if si is None:
            raise DslError("`elems` 는 «움직이는 자리»(STR)에만 내린다",
                           getattr(st, "tok", None))
        idx = len(self.toks)
        if idx >= 2:
            raise DslError("토큰은 «둘» 까지다 (`jit_vcpu_t.runtok`)",
                           getattr(st, "tok", None))
        if not self.seg:
            raise DslError("«런» 은 자리 레인에서만 내린다", getattr(st, "tok", None))
        # ★인수 여섯 (SysV) — `strp` 는 슬롯·주소 크기만 진다.  세그먼트는 «값»
        #   일 수 있어 따로 온다 (문 A 의 그 자리).
        wr   = st.name in self.run_wr
        mmio = st.name in self.run_mmio
        wf   = int(p.get("w") or self.W) | (8 if wr else 0) | (16 if mmio else 0)
        ag   = None
        if isinstance(st.want, A.Name) and st.want.id in self.toks:
            ag = self.toks[st.want.id]["idx"]
        else:
            # ★청구 수는 본문의 «값» 이다 (자리 읽기 `cx` · `var`).  인수 레지스터를
            #   채우기 «전» 에 만든다 — 식이 임시(RAX·RCX·RDX)를 쓸 수 있다.
            m_ = self.tmp_mark()
            t_ = self.tmp()
            self.value(st.want, t_)
            self.w("je_mov_rr64(e, JR_R8, %s);   /* want */" % t_)
            self.tmp_release(m_)
        self.w("je_mov_rr64(e, JR_RDI, JR_BASE);")
        self.w("je_mov_imm (e, JR_RSI, %s);   /* strp — 슬롯 | 주소 크기 */"
               % self.be.str_pack(dict(si, seg=None)))
        if si.get("seg") is None:
            # ★원천 세그먼트가 «값» 이다 (디코더가 정리한 번호) — **값 구멍**으로
            #   낸다.  `outs` 가 이미 간 그 길이다 (역할 `JLINK_ROLE_SEG`).
            _op = int((self.be.sarg_opnd(self.op)
                       if hasattr(self.be, "sarg_opnd") else 0) or 0)
            self.w("je_mov_imm (e, JR_RDX, imms[0]);   /* seg — 값 구멍 (되검사 시드) */")
            self.w("if (!jlink_rec_val(e, R, JLINK_ROLE_SEG, %du, "
                   "JLINK_PLC_NONE, 4u, 0, e->len - 4u, JLINK_RW_R)) return 0;" % _op)
        else:
            self.w("je_mov_imm (e, JR_RDX, VM_SEG_%s);   /* seg — 못박혀 있다 */"
                   % si["seg"])
        self.w("je_mov_imm (e, JR_RCX, %du);   /* 폭 | (쓰기 << 3) | (장치런 << 4) */"
               % wf)
        if ag is not None:
            self.w("je_lea_d64(e, JR_R8, JR_BASE, JIT_RUNTOK_DISP(%d));"
                   "   /* 「저 런에 맞춰서」 */" % ag)
        self.w("je_lea_d64(e, JR_R9, JR_BASE, JIT_RUNTOK_DISP(%d));" % idx)
        # §call-stub RAW — wrap 몸(집 죽음)의 value 겹: 인자·결과 그대로, `call [rbp+d]` 6 B
        self.raw_stub_call("JIT_HELPER_STR_TOKEN%s" % ("_AGAINST" if ag is not None else ""))
        self.clobber_regs("`elems(%s, …)`" % st.place)
        # ★★응답은 **요청보다 짧을 수 있고 0 일 수 있다** — 그게 값이다.
        cnt = "%s.count" % st.name
        self.alloc_slot(cnt)                    # ★겹 호출을 건넌다 — 칸이다
        self.w("je_store_d(e, JR_RAX, 8, JR_BASE, JIT_LET_DISP(%d));"
               "   /* t.count */" % self.vars[cnt][1])
        self.toks[st.name] = dict(idx=idx, cnt=cnt, place=st.place, wf=wf)
        if self.run_lead is None:
            self.run_lead = st.name

    # ★shape 은 proc 이 정한다 — 각 proc 이 하나 (movs=copy·stos=fill·… ).  f 만으로는
    #   copy/fill 이 안 갈린다(둘 다 move_fn) — 무엇이 움직이는 자리냐가 proc 의 사실이다.
    BULK_SHAPE = {"movs_run": "copy", "stos_run": "fill", "lods_run": "last",
                  "scas_run": "scan", "cmps_run": "scan",
                  "ins_run": "port", "outs_run": "port"}

    def bulk_run_val(self, e, dst):
        """★`n = bulk_run(f, t, ±w)` — 튜플 토큰 위의 벌크를 «한 겹»으로: shape 별 bulk_* 헬퍼
        한 호출.  shape 은 proc 이 정한다(위 표).

        ★잔류 렌더(집 live)면 **tight-괄호**로 감싼다 (callprim 과 동형, DESIGN-RESIDENCY §12 C 호출 괄호):
          flush-8 → 인자 → 호출 → 결과 RAX 를 RSI(비-집 스크래치)로 빼둠 → reload-8 → dst.
          flush 를 «먼저» — want/args 가 임시(RAX/RCX/R8=집)를 써도 파일이 정본이라 안전.
          그러면 이 몸의 나머지(원소 edge)는 집 live = 잔류 접근 → 비잔류 emitter 안 씀.
        ★wrap 몸(집 죽음, 잔류로 못 낸 몸)이면 괄호 없이 RAW — 결과는 RAX 그대로.
        ★순방향(dir=0) — 몸의 `!DF` 게이트가 보장.  반환 = used → dst."""
        if len(e.args) not in (3, 4):     # 3: 보통 · 4: scan 의 cont_zf 리터럴
            raise DslError("`bulk_run(f, t, ±w[, cont])` 는 인수 셋(scan 은 넷)이다",
                           getattr(e, "tok", None))
        tname = e.args[1].id if isinstance(e.args[1], A.Name) else None
        tok = self.toks.get(tname) if tname else None
        if not tok or not tok.get("bulk"):
            raise DslError("`bulk_run` 의 둘째 인수는 `elems((…))` 로 만든 튜플 토큰이어야 한다",
                           getattr(e, "tok", None))
        tup   = tok["tuple"]
        shape = self.BULK_SHAPE.get(getattr(self.op, "name", None))
        esz   = (tup[0][2] if tup else None) or self.W
        wf    = esz | (1 << 4)        # devrun(장치 런 허용) · dir=0(순방향, 첫 컷)
        # ★tight-괄호: flush 를 «먼저» (self.res 아니면 no-op).  그 뒤 want/args 가 집을
        #   임시로 써도 파일이 정본이라 안전.  bulk_* 헬퍼는 SI/DI 를 파일에서 읽으니
        #   flush 로 최신화돼 있어야 한다 — 매 호출 앞 flush 가 곧 cx/SI/DI 동기점이다.
        self.res_flush_homes("bulk_run")
        self.value(tok["want"], "JR_R9")           # cx → R9
        self.w("je_mov_rr64(e, JR_RDI, JR_BASE);")
        if shape == "copy":
            if len(tup) != 2:
                raise DslError("copy(movs)의 bulk_run 은 자리 둘(dst,src)이다", getattr(e, "tok", None))
            (_dn, dsi, _w) = tup[0]
            (_sn, ssi, _2) = tup[1]
            self.w("je_mov_imm (e, JR_RSI, %s);   /* dst_strp (seg=ES 포함) */"
                   % self.be.str_pack(dsi))
            self.w("je_mov_imm (e, JR_RDX, %s);   /* src_strp (seg 없음 — 값으로 온다) */"
                   % self.be.str_pack(dict(ssi, seg=None)))
            if ssi.get("seg") is None:
                _op = int((self.be.sarg_opnd(self.op)
                           if hasattr(self.be, "sarg_opnd") else 0) or 0)
                self.w("je_mov_imm (e, JR_RCX, imms[0]);   /* src seg — 값 구멍 (되검사 시드) */")
                self.w("if (!jlink_rec_val(e, R, JLINK_ROLE_SEG, %du, "
                       "JLINK_PLC_NONE, 4u, 0, e->len - 4u, JLINK_RW_R)) return 0;" % _op)
            else:
                self.w("je_mov_imm (e, JR_RCX, VM_SEG_%s);   /* src seg — 못박힘 */" % ssi["seg"])
            self.w("je_mov_imm (e, JR_R8, %du);   /* wflags = esz | devrun<<4 | dir<<5(=0) */" % wf)
            stub = "JIT_HELPER_BULK_COPY"
        elif shape == "fill":
            # bulk_fill(c, dst_strp, wflags, cx) — 값(AL/AX/EAX)은 헬퍼가 gpr[0] 에서 내부로.
            if len(tup) != 1:
                raise DslError("fill(stos)의 bulk_run 은 자리 하나(dst)다", getattr(e, "tok", None))
            (_dn, dsi, _w) = tup[0]
            self.w("je_mov_imm (e, JR_RSI, %s);   /* dst_strp (seg=ES 포함) */"
                   % self.be.str_pack(dsi))
            self.w("je_mov_imm (e, JR_RDX, %du);   /* wflags */" % wf)
            self.w("je_mov_rr64(e, JR_RCX, JR_R9);   /* cx */")
            stub = "JIT_HELPER_BULK_FILL"
        elif shape == "last":
            # bulk_last(c, src_strp, src_seg, wflags, cx) — 마지막 원소를 gpr[0] 에 (헬퍼 내부).
            if len(tup) != 1:
                raise DslError("last(lods)의 bulk_run 은 자리 하나(src)다", getattr(e, "tok", None))
            (_sn, ssi, _w) = tup[0]
            self.w("je_mov_imm (e, JR_RSI, %s);   /* src_strp (seg 없음 — 값으로 온다) */"
                   % self.be.str_pack(dict(ssi, seg=None)))
            if ssi.get("seg") is None:
                _op = int((self.be.sarg_opnd(self.op)
                           if hasattr(self.be, "sarg_opnd") else 0) or 0)
                self.w("je_mov_imm (e, JR_RDX, imms[0]);   /* src seg — 값 구멍 (되검사 시드) */")
                self.w("if (!jlink_rec_val(e, R, JLINK_ROLE_SEG, %du, "
                       "JLINK_PLC_NONE, 4u, 0, e->len - 4u, JLINK_RW_R)) return 0;" % _op)
            else:
                self.w("je_mov_imm (e, JR_RDX, VM_SEG_%s);   /* src seg — 못박힘 */" % ssi["seg"])
            self.w("je_mov_imm (e, JR_RCX, %du);   /* wflags */" % wf)
            self.w("je_mov_rr64(e, JR_R8, JR_R9);   /* cx */")
            stub = "JIT_HELPER_BULK_LAST"
        elif shape == "scan":
            # ★scan(cmps/scas) — cont_zf 는 z-분기가 준 4번째 리터럴(1=REPE·0=REPNE).
            #   plag 부작용: 헬퍼가 c->rflags 를 쓴다(마지막 원소).  wflags 비트6 = cont.
            cont = self.fold(e.args[3]) if len(e.args) >= 4 else 0
            wfs  = esz | ((1 if cont else 0) << 6)
            opn  = getattr(self.op, "name", "")
            if opn == "scas_run":
                # bulk_scas(c, mem_strp, wflags, cx) — 누산기(AL)는 헬퍼가 gpr[0] 에서 내부로.
                if len(tup) != 1:
                    raise DslError("scas 의 bulk_run 은 자리 하나(mem)다", getattr(e, "tok", None))
                (_mn, msi, _w) = tup[0]
                self.w("je_mov_imm (e, JR_RSI, %s);   /* mem_strp (seg=ES 포함) */"
                       % self.be.str_pack(msi))
                self.w("je_mov_imm (e, JR_RDX, %du);   /* wflags | cont<<6 */" % wfs)
                self.w("je_mov_rr64(e, JR_RCX, JR_R9);   /* cx */")
                stub = "JIT_HELPER_BULK_SCAS"
            else:   # cmps_run — 두 자리
                if len(tup) != 2:
                    raise DslError("cmps 의 bulk_run 은 자리 둘(src,dst)이다", getattr(e, "tok", None))
                (_sn, ssi, _w) = tup[0]
                (_dn, dsi, _2) = tup[1]
                self.w("je_mov_imm (e, JR_RSI, %s);   /* src_strp (seg 없음 — 값으로 온다) */"
                       % self.be.str_pack(dict(ssi, seg=None)))
                if ssi.get("seg") is None:
                    _op = int((self.be.sarg_opnd(self.op)
                               if hasattr(self.be, "sarg_opnd") else 0) or 0)
                    self.w("je_mov_imm (e, JR_RDX, imms[0]);   /* src seg — 값 구멍 (되검사 시드) */")
                    self.w("if (!jlink_rec_val(e, R, JLINK_ROLE_SEG, %du, "
                           "JLINK_PLC_NONE, 4u, 0, e->len - 4u, JLINK_RW_R)) return 0;" % _op)
                else:
                    self.w("je_mov_imm (e, JR_RDX, VM_SEG_%s);   /* src seg — 못박힘 */" % ssi["seg"])
                self.w("je_mov_imm (e, JR_RCX, %s);   /* dst_strp (seg=ES 포함) */"
                       % self.be.str_pack(dsi))
                self.w("je_mov_imm (e, JR_R8, %du);   /* wflags | cont<<6 */" % wfs)
                self.w("je_mov_rr64(e, JR_R9, JR_R9);   /* cx — R9 그대로 */")
                stub = "JIT_HELPER_BULK_CMPS"
        elif shape == "port":
            # bulk_port(c, mem_strp, mem_seg, wflags, cx) — 포트(DX)는 헬퍼가 gpr[2] 에서.
            #   is_in(INS=자리 쓰기)=wflags 비트3.  mem_seg: ins=ES 못박힘·outs=값 구멍.
            if len(tup) != 1:
                raise DslError("port(ins/outs)의 bulk_run 은 자리 하나(mem)다", getattr(e, "tok", None))
            (_mn, msi, _w) = tup[0]
            is_in = 1 if getattr(self.op, "name", "") == "ins_run" else 0
            wfp = esz | (is_in << 3)
            self.w("je_mov_imm (e, JR_RSI, %s);   /* mem_strp (seg 없음 — 값으로 온다) */"
                   % self.be.str_pack(dict(msi, seg=None)))
            if msi.get("seg") is None:
                _op = int((self.be.sarg_opnd(self.op)
                           if hasattr(self.be, "sarg_opnd") else 0) or 0)
                self.w("je_mov_imm (e, JR_RDX, imms[0]);   /* mem seg — 값 구멍 (되검사 시드) */")
                self.w("if (!jlink_rec_val(e, R, JLINK_ROLE_SEG, %du, "
                       "JLINK_PLC_NONE, 4u, 0, e->len - 4u, JLINK_RW_R)) return 0;" % _op)
            else:
                self.w("je_mov_imm (e, JR_RDX, VM_SEG_%s);   /* mem seg — 못박힘 */" % msi["seg"])
            self.w("je_mov_imm (e, JR_RCX, %du);   /* wflags | is_in<<3 */" % wfp)
            self.w("je_mov_rr64(e, JR_R8, JR_R9);   /* cx */")
            stub = "JIT_HELPER_BULK_PORT"
        else:
            raise DslError("bulk_run: 아직 안 받는 shape (proc=%s)"
                           % getattr(self.op, "name", "?"), getattr(e, "tok", None))
        # ★호출은 RAW 스텁(호출만) — flush/reload 는 아래 잔류 괄호가 소유한다.
        self.w("je_call_mem_d(e, JR_BASE, JIT_CALLSTUB_DISP(JSTUB_IDX(JSTUB_%s_RAW, 0u)));"
               "   /* §call-stub RAW (호출만) */" % stub)
        if self.res:
            self.w("je_mov_rr64(e, JR_RSI, JR_RAX);   /* [res] 결과 빼둠 (reload 앞 — RSI 는 비-집) */")
            self.res_reload_homes()
        self.clobber_regs("bulk_run(%s)" % tname)
        self.w("je_mov_rr64(e, %s, %s);   /* n = used */"
               % (dst, "JR_RSI" if self.res else "JR_RAX"))

    def forin_stmt(self, st):
        from .runshape import run_bulk_shape
        for tn in st.tokens:
            if tn not in self.toks:
                raise DslError("`for … in` 의 대상이 토큰이 아니다",
                               getattr(st, "tok", None))
        # ★길이는 «맞춰 만들어진» 쪽(짧은 쪽)이 정한다 — 검사기가 그 짝을 봤다.
        self.run_lead = st.tokens[-1]
        lead = self.toks[self.run_lead]["cnt"]
        shape = run_bulk_shape(st, self.mem, getattr(self, "run_fam", None))
        if shape is None:
            # ★계산이 있는 부류(CMPS/SCAS 의 런)는 «통째로» 가 같은 뜻이 아니다 —
            #   플래그가 원소마다 갱신된다.  루프를 내는 대신 **거절**한다.
            # ★문구는 `runshape.RUN_ELEM_GONE` 한 벌이다.
            from .runshape import RUN_ELEM_GONE
            raise DslError(RUN_ELEM_GONE, getattr(st, "tok", None))
        if shape[0] == "scan":
            # ★★«scan» — REPE/REPNE CMPS/SCAS.  `jit_helper_str_scan(c, ltok, rtok, wflags|cz<<5,
            #   val, n)` 이 원소마다 비교를 되풀이하고 멈춘 원소까지의 수를 낸다 — 그것이 `t.count`
            #   가 된다.  플래그는 겹이 c->rflags 에 직접 쓴다 (calc 는 거기서 읽는다).
            #   토큰이 아닌 쪽(SCAS 의 누산기)은 값을 «먼저» 임시에 읽는다 (인수 채우기가 임시를 쓴다).
            _k, lead_n, ln, rn, cz, lt, rt = shape
            lead = self.toks[lead_n]["cnt"]
            wf = self.toks[lead_n]["wf"] & 7
            self.var_read(lead, "JR_RCX")
            self.w("je_test_rr(e, 8, JR_RCX, JR_RCX);")
            _skip = self.emit_jcc(0x4)              # count 0 → 아무것도 안 한다
            m = self.tmp_mark()
            t = self.tmp()
            if not lt:   self.read_place(ln, t)
            elif not rt: self.read_place(rn, t)
            else:        self.w("je_mov_imm (e, %s, 0u);" % t)
            # ★값을 R8 로 «먼저» 옮긴다 — 임시가 RCX 일 수 있고 아래가 RCX 를 채운다 (첫 판:
            #   `scas_run` 의 누산기가 33(wflags) 으로 덮였다).
            self.w("je_mov_rr64(e, JR_R8, %s);   /* val */" % t)
            self.tmp_release(m)
            self.w("je_mov_rr64(e, JR_RDI, JR_BASE);")
            if lt: self.w("je_lea_d64(e, JR_RSI, JR_BASE, JIT_RUNTOK_DISP(%d));" % self.toks[ln]["idx"])
            else:  self.w("je_mov_imm (e, JR_RSI, 0u);")
            if rt: self.w("je_lea_d64(e, JR_RDX, JR_BASE, JIT_RUNTOK_DISP(%d));" % self.toks[rn]["idx"])
            else:  self.w("je_mov_imm (e, JR_RDX, 0u);")
            self.w("je_mov_imm (e, JR_RCX, %du);   /* 폭 | ZF 로 계속 << 5 */" % (wf | (32 if cz else 0)))
            self.var_read(lead, "JR_R9")
            self.raw_stub_call("JIT_HELPER_STR_SCAN")
            h = self.vars[lead]
            self.w("je_store_d(e, JR_RAX, 8, JR_BASE, JIT_LET_DISP(%d));   /* t.count = 실제로 돈 수 */" % h[1])
            self.patch(_skip)
            self.clobber_regs("`for … while` (scan) in %s" % ", ".join(st.tokens))
            return
        if shape[0] == "last":
            # ★«last» — REP LODS: 마지막 원소를 누산기 자리에.
            _k, dn, sn = shape
            lead = self.toks[sn]["cnt"]
            wf = self.toks[sn]["wf"] & 7
            self.var_read(lead, "JR_RCX")
            self.w("je_test_rr(e, 8, JR_RCX, JR_RCX);")
            _skip = self.emit_jcc(0x4)
            self.w("je_lea_d64(e, JR_RDI, JR_BASE, JIT_RUNTOK_DISP(%d));" % self.toks[sn]["idx"])
            self.w("je_mov_imm (e, JR_RSI, %du);" % wf)
            self.var_read(lead, "JR_RDX")
            self.raw_stub_call("JIT_HELPER_STR_LAST")
            self.clobber_regs("`for … in` (last) in %s" % ", ".join(st.tokens))
            self.write_place(dn, "JR_RAX")
            self.patch(_skip)
            return
        kind_, dn, sn = shape
        # ★폭·쓰기·장치런은 **그 토큰을 해결할 때 이미 정해졌다** — 여기서 다시
        #   유도하지 않는다 (같은 사실의 둘째 사본 금지).
        wf = self.toks[dn]["wf"]
        # ★count 0 이면 «아무것도 안 한다» — 벌크도 커밋도 없다.
        self.var_read(lead, "JR_RCX")
        self.w("je_test_rr(e, 8, JR_RCX, JR_RCX);")
        _skip = self.emit_jcc(0x4)              # jz → for 끝
        _ref = None                             # 사양 → 커밋도 건너뛴다
        if kind_ == "port":
            # ★포트 런 — `jit_helper_strio_run(c, tok, wflags, n)`, SysV 넷.
            #   방향은 `wflags` 의 쓰기 비트가 말한다 (INS 가 자리를 쓴다 —
            #   `STRIO_PRIMS` 에서 유도된 그 사실이고, 토큰이 이미 그 비트를 든다).
            #   #GP(IOPL)·장치 목적지면 0 → 정본이 이어받는다 (아무것도 안 쳤다).
            self.w("je_mov_rr64(e, JR_RDI, JR_BASE);")
            self.w("je_lea_d64(e, JR_RSI, JR_BASE, JIT_RUNTOK_DISP(%d));"
                   % self.toks[dn]["idx"])
            self.w("je_mov_imm (e, JR_RDX, %du);" % wf)
            self.var_read(lead, "JR_RCX")
            self.raw_stub_call("JIT_HELPER_STRIO_RUN")
            self.w("je_test_rr(e, 4, JR_RAX, JR_RAX);")
            _ref = self.run_refused(lead)          # #GP(IOPL) — 아무것도 안 쳤다
        elif kind_ == "copy":
            # ★`jit_helper_str_copy(dst, src, wflags, n)` — SysV 넷.
            self.w("je_lea_d64(e, JR_RDI, JR_BASE, JIT_RUNTOK_DISP(%d));"
                   % self.toks[dn]["idx"])
            self.w("je_lea_d64(e, JR_RSI, JR_BASE, JIT_RUNTOK_DISP(%d));"
                   % self.toks[sn]["idx"])
            self.w("je_mov_imm (e, JR_RDX, %du);" % wf)
            self.var_read(lead, "JR_RCX")
            self.raw_stub_call("JIT_HELPER_STR_COPY")
            # ★★§탈출 — 장치가 런을 사양하면 «아무것도 쓰이지 않았다»(mmio.h 의
            #   계약).  `t.count` 를 0 으로 되써 본문이 원소 하나로 가게 한다.
            self.w("je_test_rr(e, 4, JR_RAX, JR_RAX);")
            _ref = self.run_refused(lead)
        else:
            # ★값을 **한 번** 읽는다 — 원천이 레지스터라 런이 그것을 못 바꾼다.
            # ★`jit_helper_str_fill(tok, wflags, n, val)` — 값이 **넷째**(RCX)다.
            #   ∴ 값을 «먼저» 임시(RCX)에 놓고 나머지 셋을 채운다: 자리 읽기가
            #   RAX 를 쓰고 `n` 적재가 RDX 를 쓰므로 서로 안 밟는다.
            m = self.tmp_mark()
            t = self.tmp()
            self.read_place(sn, t)
            self.w("je_lea_d64(e, JR_RDI, JR_BASE, JIT_RUNTOK_DISP(%d));"
                   % self.toks[dn]["idx"])
            self.w("je_mov_imm (e, JR_RSI, %du);" % wf)
            self.var_read(lead, "JR_RDX")
            self.w("je_mov_rr64(e, JR_RCX, %s);" % t)
            self.raw_stub_call("JIT_HELPER_STR_FILL")
            self.tmp_release(m)
            # ★★§탈출 — 장치 런(MMIO 목적지)은 fill 도 사양할 수 있다 (copy 와 같은
            #   계약: 거절이면 아무것도 안 쓰였다).  호스트 메모리면 늘 수락.
            self.w("je_test_rr(e, 4, JR_RAX, JR_RAX);")
            _ref = self.run_refused(lead)
        # ★부수 작업을 «런 단위로» 갚는다 (dc 무효화 · VGA 기록기) — 쓰는 쪽만.
        for tn in st.tokens:
            if tn not in self.run_wr:
                continue
            self.w("je_lea_d64(e, JR_RDI, JR_BASE, JIT_RUNTOK_DISP(%d));"
                   % self.toks[tn]["idx"])
            self.w("je_mov_imm (e, JR_RSI, %du);" % wf)
            self.var_read(lead, "JR_RDX")
            self.raw_stub_call("JIT_HELPER_STR_COMMIT")
        if _ref is not None:
            self.patch(_ref)
        self.patch(_skip)
        self.clobber_regs("`for … in %s`" % ", ".join(st.tokens))

    def run_refused(self, lead):
        """벌크가 사양했다(eax == 0) → 길이를 정하는 토큰의 `count` 를 0 으로 하고
        커밋을 건너뛴다.  → 그 건너뛰기의 자리 (호출자가 `for` 끝에서 메운다).

        ★ZF 가 서 있으면 사양이다.  `t.count` 는 칸(`alloc_slot`)이라 즉치 저장
          한 줄이다 — 몸 밖으로 뛰지 않는다."""
        ok_ = self.emit_jcc(0x5)                # jnz → 수락
        h = self.vars[lead]
        self.w("je_store_imm_d(e, 4, JR_BASE, JIT_LET_DISP(%d), 0u);"
               "   /* 사양 — 실제로 돈 수 0 */" % h[1])
        j_ = self.emit_jmp()
        self.patch(ok_)
        return j_

    def smc_defer_here(self):
        """이 메모리 저장이 «명령의 마지막 효과» 가 아니면 TRUE (그리고 본문 끝 지연 bail 을 청구한다).
        ★마지막인지 확실한 경우만 즉시판 — 최상위 문이고 뒤에 `done` 뿐일 때.  중첩(겹·`if`·fn 펼침)은 보수로 지연."""
        last = (self._st_depth == 0 and self._top_rest_done)
        if not last:
            self._smc_defer = True
        return not last

    def write_place(self, nm, src):
        # ★자리에 쓰면 담아 둔 조회를 버린다.  한 명령 안에서 그 상태를 바꾸는
        #   것은 이 되쓰기뿐이므로, 여기만 지우면 된다.
        self.mcache.clear()
        p = self.places[nm]
        if self.res and (p.get("kind") in ("REG", "FIX", "MEM", "STR") or p.get("kind") is None):
            return self.res_write_place(nm, src)   # ★kind=None = 계산된 MEM(값에 달린 주소)
        # ★못박힌 세그먼트면 그 이름을 같이 넘긴다 — 안 넘기면 내림이 자리 이름을
        #   포인터로 착각해 `&fx1_->slot` 같은 헛것을 낸다 (segload 로 드러났다).
        dfr_ = (self.seg and p.get("kind") in ("MEM", "STR", None)) and self.smc_defer_here()
        ls = self.be.store_lines(p["idx"], src, p["kind"], p["w"],
                                 ind="    ", seg=self.seg, kindfix=p.get("fix"),
                                 strinfo=p.get("str"), addhr=self.addr_reg(p),
                                 res=self.res,   # ★R7 — SEG 적재의 잔류 렌더
                                 defer=bool(dfr_))
        self.out.extend(ls)

    # ── 문 ───────────────────────────────────────────────────────────────
    def stmts(self, sts, tail=False):
        """★`tail` — 이 문장열이 본문의 «꼬리» 인가.  꼬리의 마지막 문장에서 `done`
        은 바이트가 0 이고(떨어지면 곧 다음 명령), 그 밖의 `done` 은 본문 끝으로
        뛴다 (`if cx == 0 { done; }` 같은 이른 완료)."""
        top = (sts is self.body)
        last = {}
        if top:
            for i_, st in enumerate(sts):
                ns_ = set(); CalcGen._names_in(st, ns_)
                for nm_ in ns_:
                    last[nm_] = i_
            # ★자리 선언이 참조하는 이름(「값에 달린 주소」 — `MEM[… + i]`)은 그 자리가 쓰일 때마다 쓰인다 — 끝까지 산다.
            pin_ = set()
            for st_ in list(getattr(getattr(self.op, "body", None), "stmts", []) or []) + list(sts):
                if isinstance(st_, A.Place):
                    CalcGen._names_in(st_.expr, pin_)
            for nm_ in pin_:
                last[nm_] = len(sts)
        if not top:
            self._st_depth += 1
        for i_, st in enumerate(sts):
            if top:
                self._top_rest_done = all(isinstance(x_, A.Done) for x_ in sts[i_ + 1:])
            self.stmt(st, tail and i_ == len(sts) - 1)
            if top:
                self._free_dead(i_, last)             # ★§live
        if not top:
            self._st_depth -= 1

    def stmt(self, st, tail=False):
        if self.neutral and not self.brk:
            # ★§flags-resident 규칙 1 — 최상위 문 하나를 내고, 깨면 괄호로 감싼다 (`bracket_stmt`).
            at = len(self.out)
            self.brk = 1
            try:
                self.stmt(st, tail)
            finally:
                self.brk = 0
            self.out[at:] = bracket_stmt(self.out[at:], st)
            return
        if isinstance(st, A.Done):
            # ★★`done` = 「이 명령이 끝났다 · rip 은 다음 명령」.  몸은 rip 을 안
            #   만진다 — 커밋 수(`k+1`)가 그것이다.  꼬리가 아니면 나머지 문장을
            #   건너뛰어야 하므로 본문 끝으로 뛴다.
            # ★§opproc — proc 판의 `done` 은 아무것도 안 낸다: 되돌기(again)는 proc 안에서 돌고, 셸이 받는 것은 «결과»(rip · 레지스터 —
            #   결과 칸) 뿐이다.  결과 없는 proc 판의 반환값을 셸이 읽으면 proccall 이 거절한다.
            if not tail:
                self.done_out.append(self.emit_jmp())
            return
        if isinstance(st, A.Again):
            # ★★`again` — 「이 명령을 다시」.  rip 은 안 올린다; 게스트 레지스터는
            #   메모리에 살아 있어 깎인 CX·전진한 자리가 그대로 남는다.
            #
            # ★★두 갈래다 — 실기가 REP 의 원소 사이에서 하는 그것이다:
            #   · 초인종(`g_jit_exit`·`__pic_irq_dirty` — IN/OUT 의 창과 같은 둘)이
            #     울렸거나 TF 면 **깨끗한 조기 종료**(side-exit): `g_jit_side_exit` 를
            #     세우고 `epilogue(k)`.  디스패처는 STEP_OK 로 읽고 경계 작업(IRQ · #DB
            #     배달)을 태운 뒤 같은 rip 으로 다시 들어온다.
            #   · 아니면 **몸 머리로 되돈다** — 창을 열 일이 없으니 밖에 나갈 이유가
            #     없다 (원소마다 나가면 «장치가 사양하는 런» 이 원소마다 블록 왕복이 된다).
            #   ★TF 를 여기서 보는 이유: 단일 스텝 판은 원소 하나마다 #DB 가 서야 하고,
            #     그건 경계(디스패처)의 일이다.
            #   ★창의 바이트는 IN/OUT 의 창과 **한 벌**이다 (`jit_emit.h` 의
            #     `je_doorbell_ask/je_irq_window_ring`) — 여기서 다시 적지 않는다.  다른 것은
            #     주소(재배치 자리표시자)와 「안 울렸을 때 어디로 가나」(되돌기)뿐이다.
            #   ★★초인종은 **둘 다** 묻는다 (IN/OUT·PAUSE 의 창은 dirty 하나만 본다): 되돌기는
            #     홉 없이 몸 머리로 되도니 여기가 «홉이면서 창» 이다 — `g_jit_exit`(엣지, 홉의
            #     몫)를 잡을 자리가 이것뿐이다.  순서는 exit → dirty.
            #   ★전방 jcc 자리 둘은 seg 판에서 `jlink_rec_jbegin/jend` 로 적어야 구멍
            #     보정이 맞는다 — `emit_jcc` 와 같은 규약.
            w1_, w2_ = self.newsite(), self.newsite()
            self.w("UINT32 %s = je_doorbell_ask(e, JSYM_ADDR(JIT_EXIT, g_jit_exit));" % w1_)
            self.mark(w1_)
            self.w("UINT32 %s = je_doorbell_ask(e, JSYM_ADDR(PIC_DIRTY, __pic_irq_dirty));" % w2_)
            self.mark(w2_)
            # ★§again-if0 — dirty 가 섰어도 게스트 IF=0 이면 이 원소 경계는 «적격» 이 아니다 (서비스가 소비하지 않고 남긴다 —
            #   run.c §irq-doorbell).  나가면 C 가 아무것도 못 하고 같은 rip 으로 되돌려 보내 원소마다 왕복이 된다 (실측 2026-11-29:
            #   Linux bzImage 압축 풀기 앞의 `std; rep movsd` 150 만 원소가 IF=0 으로 돌며 bail ~100 만 — 이 고침으로 사라졌다).
            #   REP 는 IF 를 못 바꾸므로 IF=0 이면 되돌기를 잇는다 (아래 Q 블록이 IF 를 보고 여기로 되돈다).
            self.w("UINT32 ad_after_ = e->len; (void)ad_after_;   /* §again-if0 — IF=0 이면 되도는 자리 (TF 검사) */")
            self.read_flag("TF", self.VAL)
            self.w("je_test_rr(e, 4, %s, %s);" % (self.VAL, self.VAL))
            x3_ = self.emit_jcc(0x5)
            # ★§xcount-again — 정확 계수(gcount)가 무장된 판: 되돌기도 «한 번의 진입» 으로 센다.
            #   되돌기는 브릿지(명령 앞)를 안 지난다.  그런데 초인종이 서서 위에서 조기 종료하면
            #   다시 들어올 때 브릿지가 센다 — 그러면 «몇 번 세나» 를 호스트 타이밍이 정한다.
            #   여기서 브릿지와 같은 한 벌(대피·jrcxz·깎기)을 돌면 어느 길이든 한 번씩이다.
            #   예산 0 이면 이 되돌기 «앞» 에서 깨끗이 나간다 — 재진입의 브릿지가 그 몫을 센다.
            #   미무장이면 물음 하나(분기 안 됨)만 늘어난다.
            w4_ = self.newsite()
            self.w("UINT32 %s = je_doorbell_ask(e, JSYM_ADDR(XCOUNT_ARM, g_xcount_arm32));" % w4_)
            self.mark(w4_)
            # 되돌기 — 몸 머리(`body0_`).  seg 판은 구멍을 건너뛰는 자리로 적는다.
            self.w("je_u8(e, 0xE9); je_u32(e, (UINT32)(body0_ - (e->len + 4u)));   /* jmp 몸 머리 — again */")
            if self.seg:
                self.w("if (!jlink_rec_jback(e, R, e->len - 4u)) return 0;")
            self.patch(w4_)
            self.w("je_mov_rr_w(e, 4u, JR_RSI, JR_RCX);   /* 집 대피 — 브릿지와 같다 */")
            self.w("je_load_d(e, JR_RCX, 8, JR_BASE, JIT_BUDGET_OFF);")
            self.w("UINT32 xz_ = je_jrcxz_fwd(e);   /* 예산 0 → 나간다 (플래그 불변) */")
            self.w("je_lea_d64(e, JR_RCX, JR_RCX, -1);")
            self.w("je_store_d(e, JR_RCX, 8, JR_BASE, JIT_BUDGET_OFF);")
            self.w("je_mov_rr_w(e, 4u, JR_RCX, JR_RSI);")
            self.w("je_u8(e, 0xE9); je_u32(e, (UINT32)(body0_ - (e->len + 4u)));   /* jmp 몸 머리 — again (센 뒤) */")
            if self.seg:
                self.w("if (!jlink_rec_jback(e, R, e->len - 4u)) return 0;")
            self.w("je_patch_fwd8(e, xz_);")
            self.w("je_mov_rr_w(e, 4u, JR_RCX, JR_RSI);   /* 복원 → 나가는 길 */")
            xr_ = self.emit_jmp()                                   # 예산 0 출구는 아래 IF 블록을 건너뛴다
            # §again-if0 — Q: dirty 가 섰다.  IF=0 이면 TF 검사 자리로 되돈다 · IF=1 이면 출구로 흐른다.
            self.patch(w2_)
            self.w("je_load  (e, %s, 4, JIT_RFLAGS_DISP);   /* §again-if0 — 게스트 EFLAGS */" % self.VAL)
            self.w("je_alu_ri(e, JALU_AND, 4, %s, 0x200u);   /* IF */" % self.VAL)
            self.w("je_u8(e, 0x0F); je_u8(e, 0x84); je_u32(e, (UINT32)(ad_after_ - (e->len + 4u)));   /* jz — IF=0: 되돌기를 잇는다 */")
            if self.seg:
                self.w("if (!jlink_rec_jback(e, R, e->len - 4u)) return 0;")
            self.patch(xr_)
            self.patch(w1_); self.patch(x3_)
            self.w("je_irq_window_ring(e, JSYM_ADDR(JIT_EXIT, g_jit_exit),"
                   " JSYM_ADDR(SIDE_EXIT, g_jit_side_exit));   /* 경계가 서비스한다 · 깨끗한 조기 종료 */")
            if self.procmode:
                # ★§opproc — proc 판은 되돌기를 «스스로» 돈다 (위 jmp 는 proc 몸의 머리로).  조기 종료는 표지 k 로 공용 출구를 탄다 —
                #   C 가 블록의 proc 호출 자리 표에서 진짜 k 를 찾는다 (§prc-k) · RSP 는 exit_rsp 칸에서 (§exit-rsp).
                self.w("je_epilogue(e, JIT_K_RT);   /* §opproc — 조기 종료 (표지 k · 집 산 채) */")
            else:
                self.epilogue()
            return
        if isinstance(st, A.Place):
            return
        if isinstance(st, A.Token):
            self.token_stmt(st)
            return
        if isinstance(st, A.ForIn):
            self.forin_stmt(st)
            return
        if isinstance(st, A.Let):
            if isinstance(st.expr, A.Call) and isinstance(st.expr.fn, A.Name) and st.expr.fn.id in PROC_NAMES \
                    and _name_reads(self.body, st.name) == 0:
                self.proccall(st.expr, None)      # ★§opproc — 안 읽는 결과: 받지 않는다 (셸 바이트)
                return
            # ★더는 «넷» 에서 안 막힌다 — 넘치면 vcpu 로컬 칸이 받는다.
            self.alloc_var(st.name)
            self.var_write(st.name, st.expr)
            self.var_w[st.name] = ((self.places[st.expr.id] or {}).get("w")
                                   if isinstance(st.expr, A.Name) and st.expr.id in self.places
                                   else None)
            return
        # ── ★★`BRANCH` 자리에 «계산한 술어» 를 대입한다
        #   plan 레인(`ccwrite`)은 게스트 플래그라 조건 «번호» 하나를 내고, 여기서는
        #   술어가 본문의 식이라 **우리가 비교를 낸다**.  인코더는 같다.
        if isinstance(st, A.Assign) and isinstance(st.target, A.Name) \
                and (self.places.get(st.target.id) or {}).get("kind") == "BRANCH":
            e_ = self.expand(st.expr)
            _bw = self.W if self.W is not None else 2   # taken 폭 = 유효 오퍼랜드 크기
            if self.neutral and self.seg and self.branch_neutral(e_):
                return
            if isinstance(e_, A.Binary) and e_.op in CC_TRUE:
                # ★비교 하나 — 조건 코드가 곧 그 비교다 (LOOP/JCXZ 의 그 바이트).
                self.compare(e_)
                _cc = CC_TRUE[e_.op]
            else:
                # ★★«조건» 전부 (LOOPE/LOOPNE).  `and`·`or`·`!`·값이
                #   섞이면 한 조건 코드로 안 접힌다.  `if` 의 조건 내리기
                #   (`jumps_if_false`)로 술어를 **0/1 로 굳히고** `test` 한 뒤 NZ 로
                #   뛴다 — 새 어휘가 아니라 `if` 가 이미 쓰는 그 기계다.
                #   ★`mov r, imm` 은 호스트 플래그를 안 건드리므로 두 갈래 사이에
                #     비교가 끼어도 값이 안 갈린다.
                #   ★임시는 조건을 «다 낸 뒤» 잡는다 — 조건 안의 자리 읽기가 규약
                #     레지스터를 깨므로, 먼저 잡으면 대피/복구 두 줄이 딸려 온다.
                sites_ = []
                self.jumps_if_false(e_, sites_)
                m_ = self.tmp_mark()
                t_ = self.tmp()
                self.w("je_mov_imm (e, %s, 1u);   /* 술어 = 참 */" % t_)
                j_ = self.emit_jmp()
                for s_ in sites_:
                    self.patch(s_)
                self.w("je_mov_imm (e, %s, 0u);   /* 술어 = 거짓 */" % t_)
                self.patch(j_)
                self.w("je_test_rr(e, %d, %s, %s);" % (self.aw, t_, t_))
                self.tmp_release(m_)
                _cc = 0x5                                   # NZ → taken
            # ★«진짜 분기»: `jcc rel32` 하나.  두 rip(ft·taken)과 폭(fw·tw)은 여기서 안 쓴다 — 번역
            #   꼬리가 팔마다 rip 을 쓰고 taken 팔의 자리를 rel32 에 채운다 (`JLINK_TC_BRANCH_SITE`).
            if not self.seg:
                self.w("(void)ft; (void)taken; (void)fw;")
                self.w("je_emit_jcc_site(e, %du, &g_edge_brsite);   /* 진짜 분기 (rip 은 꼬리가) */" % _cc)
            else:
                self.w("(void)ft; (void)taken; (void)fw;")
                self.w("{ UINT32 at_br_;")
                self.w("  je_emit_jcc_site(e, %du, &at_br_);   /* 진짜 분기 (rip 은 꼬리가) */" % _cc)
                self.w("  if (!jlink_rec_tc(R, JLINK_TC_BRANCH_SITE, 4u, at_br_)) return 0; }")
            return
        if isinstance(st, A.Assign) and isinstance(st.target, A.Name):
            nm = st.target.id
            if nm in self.vars:
                self.var_write(nm, st.expr)
                self.var_w[nm] = ((self.places[st.expr.id] or {}).get("w")
                                  if isinstance(st.expr, A.Name) and st.expr.id in self.places
                                  else None)
                return
            if nm in self.places:
                # §mat-hole — MEM 자리에 var 레지스터에 사는 값을 그대로 쓰면 임시를 안 거친다 (그 var 가 재료의 값 레지스터다).
                _pk = (self.places[nm] or {}).get("kind")
                _vr = self.reg_of(st.expr) if (self.res and _pk in ("MEM", None)
                                               and not getattr(st, "member", False)) else None
                if _vr is not None and _vr in self.RES_VARS:
                    self.write_place(nm, _vr)
                    return
                m = self.tmp_mark()
                t = self.tmp()
                # ── ★★멤버 본문의 산술은 «프리미티브» 다 — 플래그를 낸다 ──
                #   C 층은 `member_expr` 가 `d + s` 를 `do_add` 로 내려 플래그가 따라오는데,
                #   이 레인은 편 뒤의 문장을 받아 「자리에 쓴다」만 보였다 — xadd 의 ADD
                #   플래그가 **통째로 사라졌다** (testcpu SWEEP: rflags i == seed).  proc 몸의
                #   산술(popf 의 `fl = …`)은 순수해야 하므로 `member` 표식으로 가른다.
                #   폭은 **자리의 폭**이다 (`flags(…)` 와 같은 이유 — 문 B).
                _mem_alu = (getattr(st, "member", False) and isinstance(st.expr, A.Binary)
                            and st.expr.op in ALU)
                if _mem_alu:
                    from .check import INFIX_PRIM
                    from .embackend import mask_expr
                    _pw = (self.places[nm] or {}).get("w")
                    _fw, self.fl_w = self.fl_w, (_pw if isinstance(_pw, int) else None)
                    self.value(st.expr, t)
                    self.fl_w = _fw
                    mx = flags_commit_mask(INFIX_PRIM[st.expr.op])
                    if mx is not None and self.neutral and mx == mask_expr(set(ARITH_FLAGS)):
                        self.w(HOSTWR_LINE % ("멤버 산술 `%s` (폭 %s)" % (st.expr.op, _pw)))
                        self.flagvar.clear()   # ★게스트 플래그가 바뀌었다 — 옛 플래그로 만든 지역 값은 더는 조건 코드가 아니다
                    elif mx is not None:
                        # ★커밋이 RAX·RCX 를 깬다 — 되쓸 값이 거기 살면 대피 (bit_prim 의 그 규약)
                        _clob = t in self.MERGE_CLOB
                        if _clob:
                            _si = self.slot_take()
                            self.w("je_store_d(e, %s, 8, JR_BASE, JIT_LET_DISP(%d));"
                                   "   /* ★커밋이 RSI·RDI 를 깬다 — 값 대피 */" % (t, _si))
                        self.w("je_flags_merge_mask(e, JIT_RFLAGS_DISP, %s);"
                               "   /* ★멤버 산술 `%s` 의 플래그 (폭 %s) */"
                               % (mx, st.expr.op, _pw))
                        if _clob:
                            self.w("je_load_d(e, %s, 8, JR_BASE, JIT_LET_DISP(%d));"
                                   "   /* ★값 복구 */" % (t, _si))
                            self.slot_give(_si)
                else:
                    self.value(st.expr, t)
                self.write_place(nm, t)
                self.tmp_release(m)
                return
            raise DslError("calc: `%s` 에 못 쓴다" % nm, getattr(st, "tok", None))
        if isinstance(st, A.Advance):
            self.advance(st)
            return
        if isinstance(st, A.If):
            c = self.fold(st.cond)
            if c is not None:
                # ★분기가 «풀린다» — 안 taken 인 팔은 이 특수화에 아예 없다.
                #   죽은 코드 제거가 아니라 부재다 (검사기·C 백엔드와 같은 규약).
                taken = st.then if c else st.els
                if taken is not None:
                    self.stmts(taken.stmts, tail)
                return
            # ★갈래별 «깨짐»(`clobbered`) — else 는 갈래 «앞» 상태에서 시작하고, 합류 상태는 끝까지 흘러오는 갈래들의
            #   합집합이다.  `return`·`next`·`fail`·`raise` 로 끝나는 갈래(잎 호출 갈래가 그렇다)의 깨짐이 합류 뒤를 오염시키지
            #   않게 (2026-10-04 — 머리의 `return 잎(…)` 하나 때문에 장치 proc 의 ctx 가 몸 전체에서 칸으로 되읽혔다).
            pre = dict(self.clobbered)
            f = []
            self.jumps_if_false(st.cond, f)
            with self.cond_region():               # ★팔 안에서 담은 모드 조회는 합류 뒤 못 쓴다
                self.stmts(st.then.stmts, tail)
            t_end = None if self._terminates(st.then.stmts) else dict(self.clobbered)
            if st.els is not None:
                j = self.emit_jmp()
                for s in f:
                    self.patch(s)
                self.clobbered = dict(pre)
                with self.cond_region():
                    self.stmts(st.els.stmts, tail)
                e_end = None if self._terminates(st.els.stmts) else dict(self.clobbered)
                self.patch(j)
            else:
                for s in f:
                    self.patch(s)
                e_end = dict(pre)
            if t_end is None and e_end is None:
                self.clobbered = dict(pre)         # 두 팔 다 끝난다 — 뒤는 도달 불가
            else:
                merged = {}
                for d_ in (t_end, e_end):
                    if d_ is not None:
                        merged.update(d_)
                self.clobbered = merged
            return
        if isinstance(st, A.Assign) and isinstance(st.target, A.Field) \
                and isinstance(st.expr, A.Undef):
            # ★낼 바이트가 «없다» — `undef` 는 값이 아니라 **대조의 말**이다
            #   (네이티브는 실리콘이 준 비트가 곧 답이라 적을 것이 없다).
            return
        if isinstance(st, A.ExprStmt) and isinstance(st.expr, A.Call) \
                and isinstance(st.expr.fn, A.Name) and st.expr.fn.id == "flags":
            # ★★`flags(X)` — 「X 를 계산하되 **값은 버리고 플래그만**」 (BT 가 그것이다:
            #   자리를 안 건드리고 CF 만 낸다).  값을 버리므로 임시 하나면 되고,
            #   플래그 커밋은 안쪽 내리기가 «이미» 한다 (`bit_prim` 이 명령 직후에).
            # ★★안쪽이 «플래그를 커밋하는 형태» 여야 한다 — 아니면 값이 없는 문이라
            #   **플래그가 조용히 사라진다**.  그 판정은 `CALC_FORM_FLAGS` 한 곳이다.
            inner = st.expr.args[0] if st.expr.args else None
            bad = unlowerable_flags([st])
            if bad is not None:
                raise DslError(
                    "calc 레인이 `flags(…)` 의 안쪽 %s 를 못 낸다 — %s.  받아 주면 "
                    "값이 없는 문이라 **플래그가 조용히 사라진다**"
                    % (bad[0], bad[1]), getattr(st, "tok", None))
            m = self.tmp_mark()
            t = self.tmp()
            _fw, self.fl_w = self.fl_w, (self.flags_operand_w(inner)
                                         if isinstance(inner, A.Binary) else None)
            self.value(inner, t)          # ★값은 버린다 — 플래그가 산출물이다
            self.fl_w = _fw
            # ★★안쪽이 «산술» 이면 커밋은 **여기서** 한다 (문 B, 2026-09-09).
            #   프리미티브 형태(`bit`)는 자기 자리에서 이미 커밋했다.
            # ★명령 «직후» 여야 한다 — 뒤따르는 `advance`(자리 전진)가 호스트
            #   플래그를 깬다.
            # ★`je_flags_merge_mask` 가 RAX·RCX 를 쓴다.  여기서는 **대피가 필요
            #   없다**: 이 문의 값은 버리는 것이고(`t` 는 죽었다), 이 레인의 지역
            #   값은 VAR_REGS(R8–R11)나 vcpu 칸에 산다.  `bit_prim` 이 대피를 내는
            #   이유는 그쪽이 «되쓸 값» 을 들고 있기 때문이다.
            if isinstance(inner, A.Binary):
                from .check import INFIX_PRIM
                from .embackend import mask_expr
                mx = flags_commit_mask(INFIX_PRIM[inner.op])
                if mx is not None and self.neutral and mx == mask_expr(set(ARITH_FLAGS)):
                    self.w(HOSTWR_LINE % ("flags(%s)" % inner.op))
                    self.flagvar.clear()   # ★게스트 플래그가 바뀌었다 — 옛 플래그로 만든 지역 값은 더는 조건 코드가 아니다
                elif mx is not None:
                    self.w("je_flags_merge_mask(e, JIT_RFLAGS_DISP, %s);"
                           "   /* ★flags(%s) — 값은 버리고 플래그를 커밋한다 */"
                           % (mx, inner.op))
            self.tmp_release(m)
            return
        if isinstance(st, A.ExprStmt) and isinstance(st.expr, A.Call) \
                and isinstance(st.expr.fn, A.Name):
            # ★값이 «없는» 프리미티브 — 산출물이 CPU 상태다.  되쓸 자리가 없으니
            #   문으로 온다.
            from .embackend import prim_emit
            pe = prim_emit(st.expr.fn.id)
            # ★★**겹 호출**(`callprim`)도 문 자리에 온다 — JIT 이 하는 일은 그것을 부르는
            #   코드를 내는 것뿐이다.
            # ★인수는 폭 한 칸(`warg`)뿐이다 — 그 이상이 필요한 겹은 아직 안 받는다.
            # ── ★★값 인수를 «규약 자리로» 나르는 겹 ──────────────────
            #
            # `ldgdt(l, b)` · `halt()` — 인수가 calc 의 지역 값이거나 없다.  플랜
            # 레인의 `abi_args` 와 **같은 규약**이다: RSI·RDX·RCX·R8·R9 순으로 값,
            # 그 뒤에 폭(`warg`).  꼬리도 플랜 레인과 같은 셋(value · bail · gate).
            # ★지역 값이 R8–R11 에 살고 겹은 그것을 깬다 — 호출 앞뒤로 열린 임시를
            #   칸에 대피시킨다 (`read_place` 가 접근에 대해 하는 그 규율).
            if pe.get("form") == "callprim" and (pe.get("abi_args")
                                                 or not st.expr.args):
                self.callprim(st.expr, pe, None)
                return
            if pe.get("form") == "dtr":
                # ★GDTR/IDTR 적재 — 값 둘(limit → RSI, base → RDI)을 내리고 store 셋을 낸다.
                if len(st.expr.args) != 2:
                    raise DslError("`%s` 는 인수 둘(limit, base)이다" % st.expr.fn.id, getattr(st, "tok", None))
                self.value(st.expr.args[0], "JR_RSI")
                self.value(st.expr.args[1], "JR_RDI")
                self.w("je_dtr_load(e, %s, JR_RSI, JR_RDI);   /* %s — limit·base store + 세대·dirty */"
                       % ("TRUE" if pe.get("is_idt") else "FALSE", st.expr.fn.id))
                return
            if pe.get("form") == "pace_rep":
                # ★§short-rep — `cyc_left += g_pace_rep_neg[ev]` (페이서가 꺼졌으면 칸이 0).  lea 라 호스트 플래그를 안 깬다
                #   (플래그 상주 몸에서도 된다).  값은 «런타임» 칸에서 읽는다 — proc 굽기가 페이서 초기화보다 이를 수 있다.
                if len(st.expr.args) != 1:
                    raise DslError("`pace_rep(ev)` 는 인수 하나 (빌드 상수)", getattr(st, "tok", None))
                ev_ = self.fold(st.expr.args[0])
                if ev_ is None or not (0 <= ev_ < 7):
                    raise DslError("`pace_rep` 의 인수는 0..6 빌드 상수 (CPU_EV_REP_INS 부터의 순번)", getattr(st, "tok", None))
                m = self.tmp_mark(); t1 = self.tmp(); t2 = self.tmp()
                self.w("je_movabs(e, %s, JSYM_ADDR(PACE_REP_NEG, g_pace_rep_neg[%d]));   /* §short-rep — 원소 비용 (음수) */" % (t1, ev_))
                self.w("je_load_d(e, %s, 8, %s, 0);" % (t1, t1))
                self.w("je_load_d(e, %s, 8, JR_BASE, (int)offsetof(jit_cpu_t, cyc_left));" % t2)
                self.w("je_lea_idx64(e, %s, %s, %s);   /* 플래그 중립 */" % (t2, t2, t1))
                self.w("je_store_d(e, %s, 8, JR_BASE, (int)offsetof(jit_cpu_t, cyc_left));   /* cyc_left −= 원소 하나 */" % t2)
                self.tmp_release(m)
                return
            if pe.get("form") in ("spadd", "spset"):
                # ★SP 산술은 인라인 바이트다 — 값을 RSI 로 내리고 SS.D 접기 한 벌을 낸다.
                #   집이 살아 있어야 한다 (ESP 의 집 R12 를 고친다).
                if len(st.expr.args) != 1:
                    raise DslError("`%s` 는 인수 하나다" % st.expr.fn.id, getattr(st, "tok", None))
                self.value(st.expr.args[0], "JR_RSI")
                if pe.get("stub"):
                    # ★§spstub — 접기는 스텁 한 벌 (플래그 중립 · RSI 만 깬다): `call rel32` 를 proc 호출 자리로 (놓기가 재배치)
                    self.w("je_call_spstub(e, %s);   /* call rel32 — sp %s rsi (SS.D 접기 스텁) */"
                           % ("JIT_OPPROC_SPADD" if pe["form"] == "spadd" else "JIT_OPPROC_SPSET", "+=" if pe["form"] == "spadd" else "="))
                    self.w("if (!jlink_rec_tc(R, JLINK_TC_PROC_CALL, 4u, e->len - 4u)) return 0;")
                    return
                if pe["form"] == "spadd":
                    self.w("je_sp_add_r(e, JR_RSI);   /* sp += rsi (SS.D 접기) — ESP 집 R12 */")
                else:
                    self.w("je_sp_set_r(e, JR_RSI);   /* sp = rsi (SS.D 접기) — ESP 집 R12 */")
                return
            if pe.get("form") == "callprim":
                if pe.get("writes_mem"):
                    self._smc_defer = True    # ★겹이 메모리를 쓴다 (INS 원소) — 쓴 뒤 표식, 본문 끝 레시피 2 가 받는다
                if pe.get("synth") or not pe.get("warg"):
                    raise DslError("calc 레인의 겹 호출은 «폭 한 칸»(`warg`)까지다 "
                                   "— `%s` 는 인수가 더 든다" % st.expr.fn.id,
                                   getattr(st, "tok", None))
                nm_ = getattr(st.expr.args[0], "id", None) if st.expr.args else None
                pl_ = self.places.get(nm_) or {}
                si_ = pl_.get("str") or {}
                if not si_:
                    raise DslError("`%s` 의 인수는 «움직이는 자리» 여야 한다"
                                   % st.expr.fn.id, getattr(st, "tok", None))
                # ★★인수 한 워드 — `inout.dsl` 의 「flags = 폭 | …」 관용구.
                #   둘 다 축이라 **이 특수화에서 굳은 상수**이고, 서술자의 폭 칸이
                #   그대로 나른다 (그 칸이 UINT8 이라 주소 크기를 비트 3 에 둔다).
                _fl = int(pl_.get("w") or 0) | (8 if si_.get("aw") == 4 else 0)
                # ★★겹을 **구워 넣는다** — 코드 구멍(레시피 6)이 아니다 (사용자 결정,
                #   2026-09-09).  근거: 코드 구멍은 인수 옮기기와 CALL 인코딩을
                #   **번역 시간마다** 다시 한다 — 계산을 없애는 게 아니라 미룬다.
                #   구워 넣으면 그 일이 빌드 타임에 끝나고 배치는 memcpy 다.
                #   ★같은 셰이프의 형제(`inop`/`outop`)가 이미 그렇게 낸다 — 한
                #     파일 안에서 두 방식이 섞이지 않게 맞춘다.
                #   ★겹 주소는 자리표시자로 굽히고 앱 초기화가 채운다 (재배치).
                #   ★`k`(bail 자리)는 `jlink_rec_ksite` 가 «자리만» 기록한다.
                self.w("je_mov_imm (e, JR_RSI, %du);   /* flags = 폭 | (a32?8) */"
                       % _fl)
                # ★★원천 세그먼트가 «값» 인 겹 (OUTS) — **값 구멍**으로 낸다.
                #   디코더가 정리해 인수 풀에 담아 둔 그 번호를 링커가 배치 시점에
                #   이 즉치 자리에 채운다 (역할 `JLINK_ROLE_SEG`).
                #   ★접근 레시피(7·8)가 문 A 에서 쓰는 그 마디와 **같은 필드**다 —
                #     값 구멍 쪽에 대칭으로 놓은 것뿐이다.
                if pe.get("needs_pool_seg"):
                    _op = int((self.be.sarg_opnd(self.op) if hasattr(self.be, "sarg_opnd")
                               else 0) or 0)
                    # §call-stub — 잔류면 RDX 대신 R11 이 나른다 (`mov r11d, imm32` 의 즉치도 마지막 4 B)
                    self.w("je_mov_imm (e, JR_R11, imms[0]);   /* seg — 값 구멍 (되검사 시드) — R11 이 나른다 (스텁이 rdx←r11) */")
                    self.w("if (!jlink_rec_val(e, R, JLINK_ROLE_SEG, %du, "
                           "JLINK_PLC_NONE, 4u, 0, e->len - 4u, JLINK_RW_R)) return 0;" % _op)
                if True:
                    # §call-stub — 공용 스텁 (flush-8·rdi=c·판정·bail·reload-8 은 스텁 몸에).  wrap 몸(집 죽음)도 같은 스텁 —
                    #   `e->homes_live` 가 0 이라 flush/reload 없는 칸.
                    self.w("je_u8(e, 0xBF); je_u32(e, 0u);   /* mov edi, k — 배치가 꽂는다 (§call-stub) */")
                    self.w("if (!jlink_rec_ksite(e, R, e->len - 4u)) return 0;")
                    self.w("je_call_mem_d(e, JR_BASE, JIT_CALLSTUB_DISP(JSTUB_IDX(JSTUB_%s_BAIL, e->homes_live)));   /* §call-stub */"
                           % pe["helper"].upper())
                    return
                self.w("je_movabs  (e, JR_RAX, (UINT64)(UINTN)&%s);" % pe["helper"])
                self.w("je_call_reg(e, JR_RAX);")
                self.w("je_u8(e, 0x84); je_u8(e, 0xC0);   /* test al, al */")
                self.w("{ UINT32 ok_ = je_jcc_fwd(e, 0x5);   /* jne → 진행 */")
                self.w("  UINT32 kat_;   /* ★epilogue «뒤» 에 잰다 (앞에 flush-8 이 붙을 수 있다) */")
                self.w("  je_epilogue(e, 0u); kat_ = e->k_at;   /* ★꼬리 길이는 집의 생사에 달렸다 — 프리미티브가 적은 자리 */")
                self.w("  if (!jlink_rec_ksite(e, R, kat_)) return 0;")
                self.w("  je_patch_fwd(e, ok_); }")
                if self.res:
                    self.res_reload_homes()
                return
            if pe.get("form") != "stimm":
                raise DslError("calc 본문의 문 자리에는 «효과» 프리미티브와 «겹 호출» "
                               "이 온다 — `%s` 는 형태가 `%s` 다"
                               % (st.expr.fn.id, pe.get("form")),
                               getattr(st, "tok", None))
            v = self.fold(st.expr.args[0])
            if v is None:
                raise DslError("`%s` 의 인수는 빌드 상수여야 한다"
                               % st.expr.fn.id, getattr(st, "tok", None))
            self.w("je_store_imm_d(e, %d, JR_BASE, %s, %du);"
                   % (pe["w"], pe["disp"], v))
            return
        if isinstance(st, A.Raise):
            # ★거절 — 폴트를 세우고 bail.  rip 은 이 명령에 남는다(재시작).
            #   ★★코드 구멍이 «아니다»: 길이가 고정이다.  모르는 것은 칸 주소(재배치 심볼)와
            #     `k`(배치의 사실) 둘뿐이고 **둘 다 길이를 안 바꾼다**.  구멍으로 두면 분기가
            #     그것을 건너뛰게 되어 없던 문제가 생긴다 (실제로 그랬다).
            #   ★★이탈은 «갈래» 다 — 런타임 `if` 의 팔이면 떨어지는 길에서는 집이 여전히
            #     산다.  epilogue 의 flush-8 은 `homes_live` 비트를 **그대로 둔다**
            #     (`je_exit_flush_homes` 의 규약).  비트를 지우면 합류 뒤의 겹 앞 flush 가
            #     빠지고 되읽기가 산 집을 파일로 덮는다 (실측: HIMEM 의 PM LGDT 뒤 트리플 폴트).
            from .embackend import FAULT_VEC
            vec, err = FAULT_VEC[st.vec.lstrip("#")]
            # ★겹 호출이 아니다 (2번 ⑧) — `je_raise_fault` 가 `g_jit_fault` 에 두 dword 를 직접 쓴다.
            #   집은 epilogue 가 `homes_live` 대로 내리고 비트는 그대로 둔다 (이탈 갈래 — 폴스루의 것).
            self.w("je_raise_fault(e, %du, %d);   /* raise %s — 이탈 갈래 %s*/"
                   % (vec, err, st.vec, EXIT_TAG + " " if self.neutral else ""))
            self.epilogue()
            return
        if isinstance(st, A.Trace):
            self.trace(st)
            return
        if isinstance(st, A.Unmodeled):
            # ★폴트가 «아니다» — 아무것도 무장하지 않고 bail 한다.  VM 이 한다.
            self.w("/* unmodeled(%s) — VM 이 한다 */" % st.why)
            self.epilogue()
            return
        raise DslError("calc 가 못 내리는 문", getattr(st, "tok", None))

    def trace(self, st):
        """`trace(a, b, …);` — 디버깅용 겹 호출을 «있는 그대로의 상태» 위에 심는다.

        ★아무것도 안 깬다: 호스트 플래그(pushfq)와 caller-saved 전부를 대피시키고
          되돌린다 — 값이 사는 R8–R11 도, 규약 레지스터도.  열 번의 push 라 16 바이트
          정렬이 유지된다 (블록 프롤로그의 `push rbx` 뒤 CALL 자리가 정렬돼 있다).
        ★값은 규약 레지스터로 간다 (`v0..v2` = RCX·R8·R9).  R8/R9 는 값이 사는 자리라
          «먼저 전부 RAX 로 만들어 push 하고 역순으로 pop» 한다 — 그래야 뒤의 값이
          앞의 값이 덮은 레지스터를 읽지 않는다.  재배치 심볼은 겹 주소 하나뿐이다
          (심볼당 자리 넷 — 값 칸 전역을 쓰면 자리 넷을 금방 넘긴다)."""
        name = "%s%s%s @%s" % (self.op.name,
                               (".%s" % self.mem.name) if getattr(self, "mem", None) is not None else "",
                               (" w=%d" % int(self.W)) if self.W else "",
                               st.where())
        sid = A.trace_site_id(name)
        self.w("/* ★trace — %s */" % name)
        self.w("je_u8(e, 0x9C);   /* pushfq */")
        regs = ["JR_RAX", "JR_RCX", "JR_RDX", "JR_RSI", "JR_RDI",
                "JR_R8", "JR_R9", "JR_R10", "JR_R11"]
        for r in regs:
            self.w("je_push_reg(e, %s);" % r)
        vregs = ["JR_RCX", "JR_R8", "JR_R9"]
        for a in st.args:
            self.value(a, "JR_RAX")
            self.w("je_push_reg(e, JR_RAX);")
        for i in reversed(range(len(st.args))):
            self.w("je_pop_reg(e, %s);" % vregs[i])
        self.w("je_mov_rr64(e, JR_RDI, JR_BASE);")
        self.w("je_mov_imm (e, JR_RSI, 0x%08Xu);   /* 자리 번호 */" % sid)
        self.w("je_mov_imm (e, JR_RDX, %du);" % len(st.args))
        self.w("je_movabs  (e, JR_RAX, JSYM_ADDR(DSL_TRACE, jit_dsl_trace));")
        self.w("je_call_reg(e, JR_RAX);")
        for r in reversed(regs):
            self.w("je_pop_reg(e, %s);" % r)
        self.w("je_u8(e, 0x9D);   /* popfq */")

    def flagsafe_calls_only(self):
        """§flagsafe — 자리 레인 몸의 문이 전부 `flagsafe` proc 호출(값을 받든 안 받든)과 `done` 뿐인가."""
        procs = {p_.name: p_ for p_ in getattr(self.be.prog, "procs", [])}
        sts = getattr(self.body, "stmts", self.body)
        seen = False
        for st in sts:
            if isinstance(st, A.Done):
                continue
            ex = st.expr if isinstance(st, (A.Let, A.ExprStmt)) else None
            if not (isinstance(ex, A.Call) and isinstance(ex.fn, A.Name) and ex.fn.id in procs
                    and getattr(procs[ex.fn.id], "flagsafe", False)):
                return False
            seen = True
        return seen

    def proccall(self, call, dst):
        """★§op-proc (DESIGN-PROC §16 ①) — 자리 레인 몸의 `NAME<축>(v)` → proc 직접 호출.

        소괄호의 뜻이 갈린다(§1): 부르는 몸이 넘기는 `v` 는 그 몸이 «실행 시간에» 계산한 값이고 RSI 로 실린다.  `<축>` 은 빌드
        인수라 굳은 벌을 고르고, 부르는 proc 의 `pe` 문맥이 끝 자릿수다 (호출이 문맥을 청구한다 — `ctx_prims`).
        ★§opcall — 자리 = [`mov edi,k` (proc 이 실패할 수 있을 때만)] · `call rel32` (값 구멍 `JLINK_TC_PROC_CALL` — 굽기는
        proc 표 첨자를 rel32 자리에 두고, 놓기가 블록 배치 때 재배치한다).  셸·표 적재가 없다.  proc 은 집을 안 깬다(§2) —
        호출 뒤 죽는 것은 RSI·RDI·R11 과 var(R8~R10)다: var 는 «호출 뒤에 읽힐 때만» 자리가 대피한다(`mark_opcall_novar`).
        실패(상태 ≥2)는 proc 의 에필로그가 k 로 bail 한다."""
        if not self.res:
            raise DslError("opcall 호출은 잔류 레인에서만 (집이 살아 있어야 proc 규약이 선다)",
                           getattr(call, "tok", None))
        pr = next((p_ for p_ in getattr(self.be.prog, "procs", []) if p_.name == call.fn.id), None)
        if pr is None:
            raise DslError("proc `%s` 가 없다" % call.fn.id, getattr(call, "tok", None))
        vargs_ = getattr(pr, "opop", None) is not None and not getattr(pr, "segkey", False)   # §opproc 값 인자
        mkv_ = getattr(pr, "opop", None) is not None and getattr(pr, "memkey", False)         # 메모리 열쇠 + 값 인자
        if not (0 <= len(call.args) <= 4) or (len(call.args) > 3 if vargs_ else
                                               (not 1 <= len(call.args) <= 3) if mkv_ else len(call.args) != len(pr.vparams)):
            raise DslError("opcall 호출: `%s` 는 인자 %d 개다 (첫째 RSI · 둘째~넷째 vcpu `parg`, 넷까지)"
                           % (pr.name, len(pr.vparams)), getattr(call, "tok", None))
        if "pe" not in self.ctxbind:
            raise DslError("opcall 호출에 `pe` 문맥이 없다 (컴파일러 결함 — ctx_prims 가 청구해야 한다)",
                           getattr(call, "tok", None))
        bps = [p_ for p_ in pr.bparams if p_.binding == "build"]
        bargs = list(call.bargs or [])
        if len(bargs) != len(bps):
            raise DslError("proc `%s` 의 빌드 인수는 %d 개다 (`<…>`)" % (pr.name, len(bps)), getattr(call, "tok", None))
        idxs = []
        for p_, a_ in zip(bps, bargs):
            cases = [(str(c[2]) if c[0] == "fam" else str(c[1])) for c in self.be.axis_cases(p_)]   # ("width", 2) · ("case", "RET", 축) · ("fam", …, 멤버)
            if isinstance(a_, A.Name) and a_.id in cases:
                v_ = a_.id
            else:
                f_ = self.fold(a_)
                if f_ is None:
                    raise DslError("proc `%s` 의 축 `%s` 인수는 빌드 상수여야 한다" % (pr.name, p_.name),
                                   getattr(call, "tok", None))
                v_ = str(f_)
            if v_ not in cases:
                raise DslError("proc `%s` 의 축 `%s` 에 `%s` 가 없다 (%s)" % (pr.name, p_.name, v_, "|".join(cases)),
                               getattr(call, "tok", None))
            idxs.append("%du" % cases.index(v_))
        NAME = pr.name.upper()
        idx = "DSL_OPPROC_%s_BASE + DSL_PROC_%s_IDX(%s)" % (NAME, NAME, ", ".join(idxs + ["%du" % int(self.ctxbind["pe"])]))
        saved = []
        for (r, si) in self.tstack:
            if si is not None or r == dst:
                continue
            k = self.slot_take()
            self.w("je_store_d(e, %s, 8, JR_BASE, JIT_LET_DISP(%d));   /* ★proc 셸이 RSI·RDI·R11 을 깬다 — 대피 */" % (r, k))
            saved.append((r, k))
        if getattr(pr, "segkey", False):
            # ★§opproc — 세그먼트는 «굽기 열쇠» 다: 값을 싣지 않고, rel32 의 색인에 «세그 인수 번호 표지» 를 둔다 (비트 31 · 인수 0) —
            #   놓기가 인수 풀에서 세그먼트를 읽어 색인(…·6 + seg)에 더한다 (`JLINK_TC_PROC_CALL`).
            tps_ = [p_ for p_ in self.op.params if p_.binding == "translate"]
            a0_ = call.args[0] if (len(call.args) == 1 or mkv_) else None
            if mkv_:
                # ★값 인자(메모리 열쇠 뒤) — 즉치 자리(피연산자 번호 N) → parg N.  EA(RSI) 를 세우기 «전» 에 싣는다
                for i_, a_ in enumerate(call.args[1:], 1):
                    p_ = self.places.get(getattr(a_, "id", None)) if isinstance(a_, A.Name) else None
                    if p_ and p_.get("kind") == "REG" and getattr(pr, "regkey", False):
                        continue                  # 레지스터 번호 = 굽기 열쇠 (번역기가 색인에 접었다)
                    if not p_ or p_.get("kind") != "IMM":
                        raise DslError("opcall proc `%s`: 메모리 열쇠 뒤 값 인자는 부르는 쪽의 즉치 자리여야 한다" % pr.name, getattr(call, "tok", None))
                    slot_ = int(self.be.mat_of(p_["idx"]))
                    if slot_ > 1:
                        raise DslError("opcall proc `%s`: 즉치 자리는 피연산자 0·1 까지" % pr.name, getattr(call, "tok", None))
                    if slot_ != 1 or self.vars:
                        raise DslError("opcall proc `%s`: 메모리 열쇠 뒤 즉치는 피연산자 1 · var 없는 셸만 (R9 로 넘긴다)" % pr.name, getattr(call, "tok", None))
                    # ★즉치 = R9 (메모리 왕복 없이) — proc 판의 재료가 `op [mem], r9` 로 곧장 쓴다.  R9 는 셸의 var 칸이지만 이 셸엔 var 가 없다
                    self.w("je_mov_imm(e, JR_R9, imms[%d]);   /* §opproc — 즉치 → R9 (proc 인자) */" % slot_)
                    self.w("if (!jlink_rec_val(e, R, JLINK_ROLE_IMM, %du, JED_PLC_NONE, 4u, 0, e->len - 4u, 0u)) return 0;" % slot_)
            if getattr(pr, "memkey", False):
                # ★메모리 자리 — 인수는 «자리» 이름 (읽지 않는다): EA 오프셋을 셸이 RSI 로 (레시피 5 의 RDI 갈래 — 플래그 중립),
                #   세그먼트는 그 자리의 마디가 열쇠다.
                p_ = self.places.get(getattr(a0_, "id", None)) if a0_ is not None else None
                if not p_ or p_.get("kind") not in ("FAR", "MEM", None) or p_.get("str"):
                    raise DslError("opcall proc `%s`: 메모리 인수는 부르는 쪽의 먼 포인터·메모리 «자리» 여야 한다" % pr.name, getattr(call, "tok", None))
                kop_ = int(self.be.mat_of(p_["idx"]))
                self.out.extend(self.be.acc_lines(5, kop_, "JR_RDI", "FALSE", "0u", ind="    ", to_hr="JR_RSI"))   # EA 오프셋 → RSI (proc 인자) 곧장
            else:
                if not (isinstance(a0_, A.Name) and any(p_.name == a0_.id and p_.type_name in ("seg_num", "sreg_h") for p_ in tps_)):
                    raise DslError("opcall proc `%s`: 세그먼트 인수는 부르는 쪽의 `(seg: seg_num)` 그대로여야 한다" % pr.name, getattr(call, "tok", None))
                kop_ = [p_.name for p_ in tps_].index(a0_.id)
            span_ = 48 if getattr(pr, "regkey", False) else 6       # 번역기가 고르는 색인의 폭 (레지스터 8 × 세그 6 · 세그 6)
            idx = "(DSL_OPPROC_%s_BASE + DSL_PROC_%s_IDX(%s) * %du) | 0x80000000u | %s(%du << 24)" % (NAME, NAME, ", ".join(idxs + ["%du" % int(self.ctxbind["pe"])]), span_,
                                                                                         ("0x40000000u | (%du << 16) | " % (span_ - 1)) if getattr(pr, "idxkey", False) else "", kop_)
        elif vargs_ and call.args:
            # ★§opproc 값 인자 — 즉치 자리(피연산자 번호 N) → parg N · 다음 명령 주소(`IPVAL`) → parg 2.  proc 판은 그 칸에서 읽는다
            #   (opproc_finalize 가 `imms[N]` · NEXT_RIP 구멍을 칸 적재로 바꾼다).
            #   «계산한 값»(간접 폼이 읽은 먼 포인터 등)은 인자 «위치» 의 칸으로 간다 — proc 판은 그 위치를 즉치 N 으로 읽는다.
            for i_, a_ in enumerate(call.args):
                p_ = self.places.get(getattr(a_, "id", None)) if isinstance(a_, A.Name) else None
                if p_ and p_.get("kind") in ("REG", "MEM"):
                    # ★§bigproc — REG·MEM 자리 = «값» 으로 읽어 인자 위치의 칸에 (셸의 자리 규칙 — proc 판은 그 위치를 즉치 N 으로 읽는다)
                    if i_ > 1:
                        raise DslError("opcall proc `%s`: 값 인자 칸은 0·1 까지" % pr.name, getattr(call, "tok", None))
                    self.value(a_, "JR_RSI")
                    self.w("je_store_d(e, JR_RSI, 8, JR_BASE, JIT_PARG_DISP(%d));   /* §opproc 값 인자 (자리 값) → parg %d */" % (i_, i_))
                    continue
                if p_ and p_.get("kind") not in ("IMM", "IPVAL"):
                    raise DslError("opcall proc `%s`: 값 인자 자리는 부르는 쪽의 즉치·REG·MEM 자리나 `IPVAL` 이어야 한다" % pr.name, getattr(call, "tok", None))
                if p_ is None:
                    slot_ = i_
                else:
                    slot_ = 2 if p_["kind"] == "IPVAL" else int(self.be.mat_of(p_["idx"]))
                    if p_["kind"] == "IMM" and slot_ != i_:
                        raise DslError("opcall proc `%s`: 즉치 자리 %d 가 인자 위치 %d 에 왔다" % (pr.name, slot_, i_), getattr(call, "tok", None))
                if slot_ > (2 if (p_ or {}).get("kind") == "IPVAL" else 1):
                    raise DslError("opcall proc `%s`: 즉치 칸은 0·1 까지" % pr.name, getattr(call, "tok", None))
                if p_ is None:
                    # ★식은 임시에서 — 자리 읽기가 VAL(RSI)을 거치므로 VAL 을 dst 로 두면 좌변이 덮인다
                    m_ = self.tmp_mark()
                    t_ = self.tmp()
                    self.value(a_, t_)
                    self.w("je_store_d(e, %s, 8, JR_BASE, JIT_PARG_DISP(%d));   /* §opproc 값 인자 → parg %d */" % (t_, slot_, slot_))
                    self.tmp_release(m_)
                    continue
                self.value(a_, "JR_RSI")
                self.w("je_store_d(e, JR_RSI, 8, JR_BASE, JIT_PARG_DISP(%d));   /* §opproc 값 인자 → parg %d */" % (slot_, slot_))
            # ★§opproc 플래그 계약 — 셸이 계산하느라 칸 모드로 떨어졌으면(간접 폼의 먼 포인터 조립) 부르기 직전에
            #   칸에서 호스트로 올린다: proc 판은 산 플래그로 들어온다.  칸은 그대로 정본이라 모드는 안 바꾼다.
            self.w("if (!*flags_live) je_load_flags(e, JIT_RFLAGS_DISP);   /* §opproc — 칸 → 호스트 (proc 판 진입 계약) */")
        else:
            for i_, a_ in enumerate(call.args[1:]):
                self.value(a_, "JR_RSI")
                self.w("je_store_d(e, JR_RSI, 8, JR_BASE, JIT_PARG_DISP(%d));   /* proc 인자 %d → parg */" % (i_, i_ + 2))
            if call.args:
                self.value(call.args[0], "JR_RSI")
        if not getattr(pr, "opcall", False):
            raise DslError("opcall 호출: `%s` 에 `opcall` 속성이 없다 (셸 없는 호출 규약)" % pr.name, getattr(call, "tok", None))
        # ★§prc-k — 자리는 k 를 안 넘긴다: proc 안 bail 은 표지 k 로 나가고, C 가 블록 트레일러의 proc 호출 자리 표(배치가 적는다)에서 찾는다.
        # ★§opproc — proc 판의 쓰기가 지금 블록을 덮으면 표식이 선다: 그 SMC 지연 bail(레시피 2)은 «결과 없는» proc 판이면 몸 끝이
        #   낸다 (표지 k — C 가 k 를 찾고 표식을 보고 k+1).  결과(rip · 레지스터)를 셸이 받아 쓰는 proc 판은 셸 끝이 낸다 — proc 끝에서
        #   나가면 셸이 결과를 커밋하기 전이라 그 쓰기를 잃는다.  proc 판 몸을 아직 모르면 셸도 낸다 (겹쳐도 무해 — 바이트만).
        if getattr(pr, "opop", None) is not None and (getattr(self.be, "_opproc_writes", None) or {}).get(pr.opop.name, True) \
                and not self.be.opproc_bails_inside(pr.opop.name):
            self._smc_defer = True
        self.w("/*@OPV-S@*/ je_store_d(e, JR_R8, 8, JR_BASE, JIT_PSAVE_DISP(0)); je_store_d(e, JR_R9, 8, JR_BASE, JIT_PSAVE_DISP(1)); je_store_d(e, JR_R10, 8, JR_BASE, JIT_PSAVE_DISP(2));")
        if getattr(pr, "opop", None) is not None:
            # ★§opproc 플래그 계약 — proc 판은 «산 플래그로 들어와 산 플래그로 나간다» (머리에서 스스로 병합 · 끝에서 칸을 되올림).
            #   그래서 이 호출은 플래그 투명이다 (중립 줄).  ★셸이 칸 모드로 떨어져 병합한 «뒤» 에 부르면 안 된다 — opproc_finalize 가 막는다.
            self.w("je_call_opproc(e, (UINT32)(%s));   /* call rel32 — proc `%s` (§opcall: 놓기가 재배치 · 플래그 투명) */" % (idx, pr.name))
        else:
            self.w("je_u8(e, 0xE8); je_u32(e, (UINT32)(%s));   /* call rel32 — proc `%s` (§opcall: 놓기가 재배치) */" % (idx, pr.name))
        self.w("if (!jlink_rec_tc(R, JLINK_TC_PROC_CALL, 4u, e->len - 4u)) return 0;")
        self.w("/*@OPV-R@*/ je_load_d(e, JR_R8, 8, JR_BASE, JIT_PSAVE_DISP(0)); je_load_d(e, JR_R9, 8, JR_BASE, JIT_PSAVE_DISP(1)); je_load_d(e, JR_R10, 8, JR_BASE, JIT_PSAVE_DISP(2));")
        if getattr(pr, "opop", None) is not None:
            # ★§opproc — 칸 모드 셸(부르기 직전에 올렸다)이면 proc 판이 낸 플래그(호스트)를 칸으로 — proc 판은 칸을 안 고친다
            self.w("if (!*flags_live) { je_mov_rr64(e, JR_R11, JR_RSI); *flags_live = 1u; jit_flush_flags(e, flags_live); je_mov_rr64(e, JR_RSI, JR_R11); }   /* §opproc — 호스트 → 칸 (칸 모드 셸) */")
        if dst is not None and getattr(pr, "opop", None) is not None and self.be.opproc_has_result(pr.opop.name) is False:
            raise DslError("opcall proc `%s`: 결과(rip · 레지스터 쓰기)가 없는 proc 판의 반환값을 읽는다" % pr.name, getattr(call, "tok", None))
        if dst is not None and dst != "JR_RSI":
            self.w("je_mov_rr64(e, %s, JR_RSI);" % dst)
        for (r, k) in reversed(saved):
            self.w("je_load_d(e, %s, 8, JR_BASE, JIT_LET_DISP(%d));   /* ★복구 */" % (r, k))
            self.slot_give(k)

    def callprim(self, call, pe, dst):
        """«규약 자리로 값을 나르는» 겹 호출 — 문 자리(`dst=None`)와 **값 자리** 둘 다.
        ★겹이 게스트 메모리를 쓰면(`writes_mem`, INS 원소) 지금 블록을 덮을 수 있다 — 겹이 «쓴 뒤» 표식을 세우고
          본문 끝 레시피 2 가 받는다 (P1 과 같은 지연 bail).

        ★값 자리 (`d = lar(s)`): 결과가 `dst` 에 온다 — 반환값(RAX)이거나,
          반환값을 bail/gate 가 먹었으면 «얼굴»(`face`)이 `g_dsl_res2[0]` 에 둔 것.
          문 자리의 코드와 **한 벌**이다: 꼬리가 같고 되싣기 한 줄만 더 있다.
        ★열린 임시는 호출 앞뒤로 칸에 대피한다 (겹이 규약 레지스터를 깬다).
        ★★`dst` 는 대피 목록에서 **뺀다** — 이 호출이 그 칸을 «정의» 하므로 옛 값은
          죽었고, 되싣기가 결과 «뒤» 에 오면 결과를 덮는다.  예: `d = sldt()` 의 임시가 RCX 면 `mov rcx, rax` 다음 `load rcx` 가 와서
          LDTR 대신 대피해 둔 쓰레기가 자리로 간다."""
        if pe.get("writes_mem"):
            self._smc_defer = True
        _ABI = ("JR_RSI", "JR_RDX", "JR_RCX", "JR_R8", "JR_R9")
        _args = list(call.args)
        _n = len(_args) + (1 if pe.get("warg") else 0)
        if _n > len(_ABI):
            raise DslError("겹 호출 규약이 인수 %d 개를 못 나른다" % _n,
                           getattr(call, "tok", None))
        if pe.get("synth"):
            raise DslError("calc 레인은 생성된 겹(`dsl_*` synth)을 문 자리에서 "
                           "아직 안 부른다 — `%s`" % call.fn.id,
                           getattr(call, "tok", None))
        saved = []
        for (r, si) in self.tstack:
            if si is not None or r == dst:
                continue
            k = self.slot_take()
            self.w("je_store_d(e, %s, 8, JR_BASE, JIT_LET_DISP(%d));"
                   "   /* ★겹이 규약 레지스터를 깬다 — 대피 */" % (r, k))
            saved.append((r, k))
        # ★★§call-stub — 잔류 몸의 겹은 «공용 스텁» 을 부른다 (embackend 의
        #   abi_args 갈래와 같은 규약): 자리엔 인자(집이 아닌 RSI·R11·R10·R8·R9)·`mov edi,k`·`call [rbp+STUB]`
        #   만 남고 flush-8·rdi=c·RDX/RCX 채우기·call·판정·bail·reload-8 은 스텁 몸에 있다.  ret=value 면
        #   스텁이 reload-8 «앞» 에 `mov rsi, rax` 를 내므로 결과는 RSI 에 온다.
        if self.res:
            _ABI = ("JR_RSI", "JR_R11", "JR_R10", "JR_R8", "JR_R9")
        else:
            self.w("je_mov_rr64(e, JR_RDI, JR_BASE);")
        for i_, a_ in enumerate(_args):
            self.value(a_, _ABI[i_])
        if pe.get("warg"):
            self.w("je_mov_imm (e, %s, %du);   /* 폭 */"
                   % (_ABI[len(_args)], int(self.W or 0)))
        if self.res:
            if pe["ret"] != "value":
                self.w("je_u8(e, 0xBF); je_u32(e, 0u);   /* mov edi, k — 배치가 꽂는다 (§call-stub) */")
                self.w("if (!jlink_rec_ksite(e, R, e->len - 4u)) return 0;")
            self.w("je_call_mem_d(e, JR_BASE, JIT_CALLSTUB_DISP(JSTUB_IDX(JSTUB_%s_%s, e->homes_live)));   /* §call-stub */"
                   % (pe["helper"].upper(), pe["ret"].upper()))
            self.clobber_regs("겹 `%s`" % call.fn.id)
            if pe["ret"] not in ("value", "bail", "gate"):
                raise DslError("calc 레인의 겹 꼬리는 value · bail · gate 뿐이다 "
                               "— `%s`" % pe["ret"], getattr(call, "tok", None))
            if dst is not None:
                if pe.get("face"):
                    self.w("je_movabs (e, JR_RSI, JSYM_ADDR(RES2, g_dsl_res2));")
                    self.w("je_load_d (e, JR_RSI, 8, JR_RSI, 0);   /* ★얼굴의 결과 (RAX 는 집 — 스텁이 되읽었다) */")
                elif pe["ret"] != "value":
                    raise DslError("값 자리의 겹은 반환값이 결과이거나(`value`) 얼굴(`face`)을 "
                                   "가져야 한다 — `%s`" % call.fn.id, getattr(call, "tok", None))
                if dst != "JR_RSI":
                    self.w("je_mov_rr64(e, %s, JR_RSI);" % dst)
            for (r, k) in reversed(saved):
                self.w("je_load_d(e, %s, 8, JR_BASE, JIT_LET_DISP(%d));   /* ★복구 */"
                       % (r, k))
                self.slot_give(k)
            return
        self.w("je_movabs  (e, JR_RAX, JSYM_ADDR(PRIM_%s, %s));"
               % (pe["helper"].upper(), pe["helper"]))
        self.w("je_call_reg(e, JR_RAX);")
        self.clobber_regs("겹 `%s`" % call.fn.id)
        if pe["ret"] == "gate":
            self.w("je_u8(e, 0x85); je_u8(e, 0xC0);   /* test eax, eax */")
            self.w("{ UINT32 ok_ = je_jcc_fwd(e, 0x4);   /* je → 진행 */")
        elif pe["ret"] == "bail":
            self.w("je_u8(e, 0x84); je_u8(e, 0xC0);   /* test al, al */")
            self.w("{ UINT32 ok_ = je_jcc_fwd(e, 0x5);   /* jne → 진행 */")
        elif pe["ret"] != "value":
            raise DslError("calc 레인의 겹 꼬리는 value · bail · gate 뿐이다 "
                           "— `%s`" % pe["ret"], getattr(call, "tok", None))
        if pe["ret"] != "value":
            self.w("  UINT32 kat_;   /* ★epilogue «뒤» 에 잰다 (앞에 flush-8 이 붙을 수 있다) */")
            self.w("  je_epilogue(e, 0u); kat_ = e->k_at;   /* ★꼬리 길이는 집의 생사에 달렸다 — 프리미티브가 적은 자리 */")
            self.w("  if (!jlink_rec_ksite(e, R, kat_)) return 0;")
            self.w("  je_patch_fwd(e, ok_); }")
        if dst is not None:
            if pe.get("face"):
                # ★반환값을 bail/gate 가 먹었다 — 결과는 얼굴이 둔 자리에서.
                self.w("je_movabs (e, JR_RAX, JSYM_ADDR(RES2, g_dsl_res2));")
                self.w("je_load_d (e, JR_RAX, 8, JR_RAX, 0);   /* ★얼굴의 결과 */")
            elif pe["ret"] != "value":
                raise DslError("값 자리의 겹은 반환값이 결과이거나(`value`) 얼굴(`face`)을 "
                               "가져야 한다 — `%s`" % call.fn.id, getattr(call, "tok", None))
            if dst != "JR_RAX":
                self.w("je_mov_rr64(e, %s, JR_RAX);" % dst)
        if self.res:
            self.res_reload_homes()       # ★결과를 옮긴 «뒤» — RAX 가 집으로 돌아간다
        for (r, k) in reversed(saved):
            self.w("je_load_d(e, %s, 8, JR_BASE, JIT_LET_DISP(%d));   /* ★복구 */"
                   % (r, k))
            self.slot_give(k)

    def epilogue(self):
        """블록을 나간다 — `mov eax, k; pop rbx; ret` (7 바이트, 길이 불변).

        ★seg 판에서는 `k` 를 **0 으로 굽고 자리를 적는다**.  `k` 는 「이 명령이
        블록에서 몇 번째인가」라 몸이 알 수 없지만, 값 구멍과도 다르다: 값 구멍은
        이 명령의 인코딩에서 오고 `k` 는 배치에서 온다."""
        if self.seg and self.neutral:
            # ★§flags-resident — 출구 «팔»: 괄호를 풀고 잔류를 앉힌 뒤 나간다 (폴스루의 상태는 그대로).
            #   ★몸의 바이트는 들어오는 잔류와 무관해야 한다 — 그래서 진입에서 게스트 플래그를 호스트에
            #   «올리라» 고 요구하고(`host_rd` → RD_ALL), 팔은 언제나 앉힌다.
            self.host_rd = True
            self.w("{ UINT8 hs_ = je_exit_arm_begin(e); UINT32 kat_;   /* %s */" % EXIT_TAG)
            self.w("  je_epilogue(e, 0u); kat_ = e->k_at;   /* %s */" % EXIT_TAG)
            self.w("  if (!jlink_rec_ksite(e, R, kat_)) return 0;   /* %s */" % EXIT_TAG)
            self.w("  je_exit_arm_end(e, hs_); }   /* %s */" % EXIT_TAG)
        elif self.seg:
            self.w("{ UINT32 kat_;   /* B8 다음의 imm32 — ★epilogue «뒤» 에 잰다 (앞에 flush-8 이 붙을 수 있다) */")
            self.w("  je_epilogue(e, 0u); kat_ = e->k_at;   /* ★꼬리 길이는 집의 생사에 달렸다 — 프리미티브가 적은 자리 */")
            self.w("  if (!jlink_rec_ksite(e, R, kat_)) return 0; }")
        else:
            self.w("je_epilogue(e, k);")

    # ── 진입점 ───────────────────────────────────────────────────────────
    def run(self):
        self.sites = []
        # ★★잔류 몸은 «집이 산 채로» 들어온다 (DESIGN-RESIDENCY §12 «진입»).  seg 판의 `e` 에 그 사실을
        #   세워 두면 겹 자리(`res_flush_homes`)·되읽기(`je_load_homes`)가 비트를 옮기고, 그
        #   비트가 상수라 바이트도 상수다.  원본 emitter 는 이 줄이 없어 0 그대로다.
        if self.res or self.res_wrap:
            self.w("e->homes_live = 1u;   /* [res] 진입 — 집이 산다 */")
        # ★산술이 호스트 EFLAGS 를 깬다 — 잔류가 있으면 먼저 c->rflags 로 내린다.
        #   ★본문이 «플래그 중립» 이면 아래(`drop_flag_flush`)가 이 줄을 뺀다.
        flush_at = len(self.out)
        self.w("jit_flush_flags(e, flags_live);   /* calc 의 산술이 호스트 "
               "플래그를 깬다 */")
        if self.res_wrap:
            # ★R7 — 겹 괄호 «앞» : 집 여덟 → 파일.  `again` 의 머리(body0_)는 이 «뒤» 라 되돌아도 집은 죽은 채다.
            self.w("je_flush_homes(e);   /* [res-wrap] 원본 본문 앞 — 집 → 파일 (본문은 파일이 정본) */")
        self.w("UINT32 body0_ = e->len; (void)body0_;   /* 몸 머리 — `again` 이 되도는 자리 */")
        if self.seg and self.res and needs_sp_undo(self.body, self.places):
            self.w("/* §sp-undo — SP 커밋 뒤에 폴트할 걸음이 있다: 머리에서 (k, SP) 를 적는다 */")
            self.out.extend(self.be.acc_lines(6, 0, "0u", "FALSE", "0u"))
        if self.run_wr:
            self._smc_defer = True    # ★런이 메모리를 쓴다 (벌크 겹) — 지금 블록을 덮으면 겹이 표식, 본문 끝 레시피 2 가 받는다
        self.stmts(self.body, True)
        # ★꼬리가 아닌 `done` 들이 **여기** 모인다 — 떨어지면 곧 다음 명령이다.
        for _s in self.done_out:
            self.patch(_s)
        if self.procmode:
            # ★§opproc — 몸 끝: 게스트 플래그가 호스트에 섰으면 칸으로 (셸이 호출 뒤 칸에서 올린다).  SMC 지연 bail 은 셸이.
            self.w("/* §opproc — 끝: 산 플래그 → 칸 — 안 한다: 플래그가 호스트에 섰으면 그대로 나가고, 칸에 있을 때만 끝에서 올린다 */")
            if getattr(self, "_pres", False):
                self.w("je_load_d(e, JR_RSI, 8, JR_BASE, JIT_PRES_DISP);   /* §opproc — 결과 (레지스터 자리에 쓸 값) → RSI */")
            return self.out
        if self._smc_defer and self.seg:
            # ★SMC 지연 bail (레시피 2) — 지연 저장이 표식을 세웠으면 «명령이 다 끝난» 여기서 k 로 나간다 (C 가 k+1).
            self.out.extend(self.be.acc_lines(2, 0, "0u", "FALSE", "0u"))
        if self.neutral:
            # ★머리 비우기 대신: 호스트에서 읽었으면 게스트 플래그를 «올린다» (진입 요구 RD_ALL).
            #   괄호 밖의 줄이 전부 중립인지 다시 본다 (머리·`done` 합류 — 문 밖에서 난 줄).
            if not outside_is_neutral(self.out[flush_at + 1:]):
                raise NeutralRollback("괄호 밖의 줄이 중립이 아니다")
            self.out[flush_at] = ("    if (!*flags_live) je_load_flags(e, JIT_RFLAGS_DISP);"
                                  "   /* §flags-resident — 게스트 플래그를 호스트에서 읽는다 */"
                                  if (self.host_rd or self.force_rd) else None)
            self.out = [ln for ln in merge_brackets(self.out) if ln is not None]
        elif self.res_wrap:
            self.w("je_load_homes(e);   /* [res-wrap] 원본 본문 뒤 — 파일 → 집 */")
        elif self.flagsafe_calls_only():
            # ★§flagsafe — 몸이 «플래그를 안 건드리는 proc» 호출뿐이다: 문맥과 무관하게 모든 갈래에서 참이라 갈래마다 빼도
            #   진입 요구가 어긋나지 않는다 (proc 의 낸 줄은 proc 쪽 `check_flagsafe` 가 검사했다).
            del self.out[flush_at]
        elif not getattr(self, "ctxbind", None) and body_is_flag_neutral(self.out[flush_at + 1:]):
            # ★모드 문맥(pe/v86)으로 갈린 본문은 안 뺀다 — 진입 요구(`fl_req`, embackend `scan_fl_req`)는
            #   특수화 «전체» 의 낸 줄에서 한 벌로 읽히므로, 한 갈래만 빼면 선언과 사실이 어긋난다.
            del self.out[flush_at]
        return self.out


# ── ★머리의 `jit_flush_flags` 를 뺄 수 있나 — 본문이 호스트 EFLAGS 를 «안 건드린다» 면 ─────────
#
# calc 는 머리에서 잔류 플래그를 파일로 내린다 (「산술이 호스트 EFLAGS 를 깬다」).  그런데
# 본문이 이동·확장·적재·저장과 메모리 구멍뿐이면 깰 것이 없다 — 그때는 뺀다.
# ★판정은 «생성된 C 줄» 에서 한다: 부르는 조립 함수가 전부 아래 목록 안이어야 한다.  모르는 이름이
#   하나라도 있으면 뺄 수 없다 (틀리면 조용히 게스트 플래그가 깨진다 — 그래서 목록은 좁게, 모르면 남긴다).
#   분기(jcc 는 호스트 플래그를 «읽는다»)·ALU·시프트·test 는 없다.
# ★메모리 구멍은 플래그를 보존하는 레시피만 — 잔류 읽기·쓰기(0 · 1 · 11)와 문자열(7 · 8)은 꼬리가 `pushfq … popfq` 로
#   감싸고 (jit.c `jit_emit_res_front_j`/`_open`/`_mid`/`_end` 의 `je_eflags_save`), 스택(3 · 4)·LEAVE(10)는 그 위에
#   SP 커밋의 `test` 도 브래킷이며, LEA(5)는 `mov`·`movzx`·`lea` 뿐, SP 되돌림 기록(6)은 `mov` 뿐이다
#   (§flags-resident).  자기수정 판정(2)·x87 포인터(9)는 안 받는다.
FLAG_NEUTRAL_CALLS = {
    # 기록 — 코드를 안 낸다
    "jlink_rec_end", "jlink_rec_ksite", "jlink_rec_reg_last", "jlink_rec_reg_fixedidx",
    "jlink_rec_val", "jlink_rec_tc", "jlink_rec_acc", "jit_reg_disp_slot", "jed_slot_disp",
    # 이동 · 적재 · 저장 · 확장 · lea — EFLAGS 를 안 쓴다
    "je_mov_rr64", "je_mov_rr_w", "je_mov_rr32", "je_mov_imm", "je_movabs",
    "je_load", "je_load_d", "je_loadzx8", "je_loadzx16", "je_store", "je_store_d", "je_store_d32",
    "je_movx_rr", "je_movx_rr_lo8", "je_mov_rm0", "je_mov_m0r", "je_lea_d64",
    "je_loadzx16_m0", "je_x87_m0",   # [rsi] 폼 · x87 재료 머리 표식 (플래그 무관)
}
FLAG_NEUTRAL_ACC_RECIPES = {"0u", "1u", "11u", "2u", "3u", "4u", "5u", "6u", "7u", "8u", "10u"}   # 2: 플래그가 살면 `je_bail_if_selfmod_live`
_CALL_RE = __import__("re").compile(r"\b((?:je|jit|jlink|jed)_\w+)\s*\(")
_ACC_RE = __import__("re").compile(r"\bjlink_rec_acc\s*\(\s*e\s*,\s*R\s*,\s*(\w+)")


def body_is_flag_neutral(lines):
    for ln in lines:
        code = ln.split("/*")[0]
        for fn in _CALL_RE.findall(code):
            if fn not in FLAG_NEUTRAL_CALLS:
                return False
        for rcp in _ACC_RE.findall(code):
            if rcp not in FLAG_NEUTRAL_ACC_RECIPES:
                return False
    return True


# ══ ★§flags-resident 규칙 1 — 중립 모드: 호스트 EFLAGS = 게스트 산술 플래그인 채로 내린다 ══════════
#
# 본문을 두 번 내릴 수 있다 (`neutral_lines`): 먼저 중립 모드, 못 하면 **되감고** 파일 모드(머리 비우기 → DEAD).
# 중립 모드의 규칙:
#   · 값 산술의 `+`/`-` 즉치 → `lea`, `& 0xFF/0xFFFF` → `movzx` (내리기가 고른다 — 한 명령 치환).
#   · 산술 플래그 조건(`if FLAG.OF`) → 호스트 `jcc` 하나 (파일을 안 본다 — 파일의 산술 비트는 낡았다).
#   · 그래도 플래그를 깨는 **최상위 문** 은 `pushfq … popfq`(`je_eflags_save/restore`) 로 감싼다.
#     감쌀 수 없으면(안에서 나가는 길 · 메모리 구멍 · 문 밖으로 가는 점프 · 깬 뒤의 호스트 읽기) 되감는다.
#   · 파일 `rflags` 는 시스템 비트 읽기(`SYSFLAG_TAG`)만 — 그 밖의 닿음(자리 FLAGS · 플래그 커밋)은 되감는다.
# ★모르는 호출은 «깬다 + 나간다» 로 본다 (틀리면 조용히 게스트 플래그가 깨진다 — 목록은 좁게).
class NeutralRollback(Exception):
    pass


HOST_CC = {"OF": 0x0, "CF": 0x2, "ZF": 0x4, "SF": 0x8, "PF": 0xA}   # jcc «참» 코드 (거짓 = ^1).  AF 는 없다
# x86 조건 코드 16 개의 진리표 — 환경 = 산술 플래그 → 0/1.  (PF·CF·ZF·SF·OF 32 조합으로 식과 맞춘다.)
CC_TRUTH = [
    lambda f: f["OF"], lambda f: 1 - f["OF"], lambda f: f["CF"], lambda f: 1 - f["CF"],
    lambda f: f["ZF"], lambda f: 1 - f["ZF"], lambda f: f["CF"] | f["ZF"], lambda f: 1 - (f["CF"] | f["ZF"]),
    lambda f: f["SF"], lambda f: 1 - f["SF"], lambda f: f["PF"], lambda f: 1 - f["PF"],
    lambda f: f["SF"] ^ f["OF"], lambda f: 1 - (f["SF"] ^ f["OF"]),
    lambda f: f["ZF"] | (f["SF"] ^ f["OF"]), lambda f: 1 - (f["ZF"] | (f["SF"] ^ f["OF"])),
]
_CC_ENVS = [dict(zip(("OF", "CF", "ZF", "SF", "PF"), [(i >> b) & 1 for b in range(5)])) for i in range(32)]
HOSTRD_TAG = "◇host-rd"
DEF_TAG = "◇host-wr"
EXIT_TAG = "◇exit-arm"   # 출구 팔 (`je_exit_arm_begin/end`) — 괄호 안에서도 된다: 스스로 풀고 나간다
# ★규칙 2 — 산술 6 개를 전부 덮는 커밋: 방금 낸 호스트 ALU 의 플래그가 곧 새 게스트 플래그다.  파일로 안 섞는다.
HOSTWR_LINE = "*flags_live = 1;   /* " + DEF_TAG + " — %s: 산술 6 개가 호스트 EFLAGS 에 섰다 (규칙 2) */"
# ★§flags-native — 이 줄의 호스트 명령이 게스트 플래그 효과를 «그대로» 낸다 (보존 비트는 안 건드리고, 정의 비트만
#   게스트와 같게 쓴다 — `embackend.native_flags`).  전부를 정의하는 DEF 와 달리 앞선 깨뜨림을 덮지 못하므로
#   같은 문 안에 다른 깨뜨림이 있으면 되감는다 (`bracket_stmt`).
PDEF_TAG = "◇host-pwr"
SYSFLAG_TAG = "◇sys-flag"
SR_RESTORE = ("    if (!*flags_live) { je_load_flags(e, JIT_RFLAGS_DISP); *flags_live = 1u; }"
              "   /* §flags-resident 저장/복구 — 칸에서 복구 (이 축이 파일 모드였을 때만) */")
BRK_SAVE = "    je_eflags_save_n(e);   /* §flags-resident — 문 괄호 (패드는 lea — 호스트 플래그를 안 깬다) */"
BRK_RESTORE = "    je_eflags_restore_sahf(e);   /* §flags-resident — 문 괄호 (popfq 없이 이미지에서 올린다) */"
# 호스트 플래그를 깨지만 괄호 안에서는 안전한 것 (나가는 길 · 호출 · 구멍이 없다).
BRACKETABLE_CALLS = {
    "je_alu_ri", "je_alu_rr", "je_alu_rm", "je_shift_ri", "je_test_rr", "je_test_ri",
    "je_imul_rri", "je_imul_rr", "je_neg", "je_cmovcc_w", "je_sp_set_r", "je_sp_add_r",
}
# 중립 — 기록 · 이동 · 적재 · 저장 · lea · 전방 점프의 배관 (jcc 는 «읽는다» — 호스트 읽기 표식이 있어야 괄호 밖에 선다).
NEUTRAL_MODE_CALLS = {
    "je_lea_w", "je_lea32", "je_not", "je_setcc_rx", "je_commit_rip", "je_load_d32", "je_movx_rm0",
    "je_clc", "je_stc", "je_cmc",          # 규칙 2 — 게스트 CF 대입 (의도한 쓰기라 «깨뜨림» 이 아니다)
    "je_jmp_fwd", "je_patch_fwd", "jlink_rec_jbegin", "jlink_rec_jend",
    "je_eflags_save_n", "je_eflags_restore_sahf",   # 문 괄호 한 쌍 — 둘 다 호스트 플래그를 안 깬다
    "je_xchg_rr_w", "je_jrcxz_fwd", "je_patch_fwd8", "je_jmp8_fwd", "je_emit_jmp_site",   # 중립 종결자
    "je_call_opproc",                      # §opproc 플래그 계약 — proc 판이 산 플래그로 들어와 산 플래그로 나간다
    "je_call_spstub",                      # §spstub — 부르는 스텁이 플래그 중립 (SS.D 접기를 shlx/shrx 로)
}
_SITE_NEW_RE = __import__("re").compile(r"UINT32 (s\d+_) = je_(?:jcc|jmp)_fwd")
_SITE_PATCH_RE = __import__("re").compile(r"je_patch_fwd\(e, (s\d+_)\)")
_JUMP_ANY_RE = __import__("re").compile(r"\bje_(?:jcc_fwd|jmp_fwd|patch_fwd\w*|jrcxz_fwd)\s*\(")


def _sites_balanced(lines):
    """구간 안에서 낸 전방 점프가 전부 구간 안에서 메워지나.  ★이름 규약(`sN_`)을 못 알아본 점프가
    하나라도 있으면 거짓 — 모르는 점프는 구간 밖으로 간다고 본다."""
    made, patched, nany = [], [], 0
    for ln in lines:
        code = ln.split("/*")[0]
        made += _SITE_NEW_RE.findall(code); patched += _SITE_PATCH_RE.findall(code)
        nany += len(_JUMP_ANY_RE.findall(code))
    return nany == len(made) + len(patched) and sorted(made) == sorted(patched)


def _line_class(ln):
    """줄 하나 → (깨나, 나가나/괄호 불가, 호스트 읽기인가).  모르는 호출은 둘 다 참."""
    code = ln.split("/*")[0]
    clob = exit_ = False
    hostrd = HOSTRD_TAG in ln
    if EXIT_TAG in ln:
        return False, False, False                 # 출구 팔 — 괄호를 풀고 잔류를 앉힌 뒤 나간다 (`je_exit_arm_begin`)
    if PDEF_TAG in ln:
        return False, False, False                 # 게스트 플래그 효과 그 자체 — 깨뜨림이 아니다 (§flags-native)
    if "je_load_flags(e, JIT_RFLAGS_DISP)" in code or "je_load_cf(e, JIT_RFLAGS_DISP)" in code:
        return False, False, True                  # 진입 프라임 — 게스트 플래그를 호스트에 «올린다» (읽기 요구)
    if "JIT_RFLAGS_DISP" in code and SYSFLAG_TAG not in ln:
        return True, True, hostrd                  # 파일의 산술 비트에 닿는다 — 되감기
    for fn in _CALL_RE.findall(code):
        if fn == "jlink_rec_acc":
            exit_ = True                           # 구멍은 느린 길로 나간다 — 괄호 안에 못 든다
        elif fn == "je_emit_jcc_site" and hostrd:
            pass                                   # 게스트 조건으로 분기 — 호스트 플래그 = 게스트 플래그
        elif fn == "je_jcc_fwd":
            pass                                   # 앞의 깨는 명령(cmp/test)이 괄호를 부른다
        elif fn in FLAG_NEUTRAL_CALLS or fn in NEUTRAL_MODE_CALLS:
            pass
        elif fn in BRACKETABLE_CALLS:
            clob = True
        else:
            clob = exit_ = True
    for rcp in _ACC_RE.findall(code):
        if rcp not in FLAG_NEUTRAL_ACC_RECIPES:
            clob = True
    return clob, exit_, hostrd


def bracket_stmt(lines, st=None):
    """최상위 문 하나의 줄 → 그대로(중립) 또는 괄호로 감싼 것.  못 감싸면 `NeutralRollback`.
    ★규칙 2 — 문이 산술 6 개를 «정의» 하면(`DEF_TAG`) 그 앞의 깨뜨림은 덮이므로 괄호가 필요 없다.
      정의가 무조건이어야 한다 — 최상위 `flags(…)`·대입 문만 (`if` 안의 정의는 다른 길에서 안 선다)."""
    cls = [_line_class(ln) for ln in lines]
    pdefs = [i for i, ln in enumerate(lines) if PDEF_TAG in ln]
    if pdefs:
        # ★부분 정의는 앞선 깨뜨림을 덮지 못하고, 괄호는 그 효과를 되돌린다 — 둘 다 없어야 한다.
        if len(pdefs) != 1 or any(DEF_TAG in ln for ln in lines) or any(c for (c, _x, _h) in cls):
            raise NeutralRollback("부분 정의(%s)와 같은 문에 다른 깨뜨림" % PDEF_TAG)
        return lines
    defs = [i for i, ln in enumerate(lines) if DEF_TAG in ln]
    if defs:
        if not isinstance(st, (A.ExprStmt, A.Assign)) or len(defs) != 1:
            raise NeutralRollback("조건부 · 여럿인 플래그 정의")
        d = defs[0]
        clob_i = [i for i, (c, _x, _h) in enumerate(cls) if c]
        if any(i > d for i in clob_i):
            raise NeutralRollback("플래그 정의 뒤에 깨뜨림")
        if clob_i and any((x or h) for i, (_c, x, h) in enumerate(cls) if clob_i[0] <= i < d):
            raise NeutralRollback("깨뜨림과 정의 사이에 나가는 길 · 호스트 읽기")
        return lines
    if not any(c for (c, _x, _h) in cls):
        return lines
    first_clob = min(i for i, (c, _x, _h) in enumerate(cls) if c)
    for ln, (_c, x, _h) in zip(lines, cls):
        if x:
            raise NeutralRollback("깨는 문 안에 나가는 길 · 구멍 · 모르는 호출: %s"
                                  % ln.split("/*")[0].strip()[:60])
    if any(h for i, (_c, _x, h) in enumerate(cls) if i > first_clob):
        raise NeutralRollback("깬 뒤에 게스트 플래그를 호스트에서 읽는다")
    if not _sites_balanced(lines):
        raise NeutralRollback("문 밖으로 가는 점프가 있다")
    return [BRK_SAVE] + list(lines) + [BRK_RESTORE]


def outside_is_neutral(lines):
    """괄호 밖의 깨뜨림은 뒤따르는 규칙 2 정의(`DEF_TAG`)가 덮을 때만 된다 — 그 사이에 나가는 길 ·
    호스트 읽기가 있으면 안 되고, 덮이지 않은 채 끝나도 안 된다."""
    depth, pending = 0, False
    for ln in lines:
        if ln == BRK_SAVE:
            depth += 1; continue
        if ln == BRK_RESTORE:
            depth -= 1; continue
        if depth:
            continue
        if DEF_TAG in ln:
            pending = False; continue
        c, x, h = _line_class(ln)
        if pending and (x or h):
            return False
        pending = pending or c
    return not pending


def merge_brackets(lines):
    """`popfq` 바로 뒤의 `pushfq` — 두 괄호를 하나로 (사이에 줄이 없을 때만)."""
    out = []
    for ln in lines:
        if ln == BRK_SAVE and out and out[-1] == BRK_RESTORE:
            out.pop(); continue
        out.append(ln)
    return out


def neutral_lines(make, ctxs):
    """★되감기 — 중립 모드로 먼저 내리고, 한 문맥 갈래라도 못 하면 전부 파일 모드로 다시 내린다
    (진입 요구가 특수화 전체에서 한 벌이다)."""
    def one(cb, neutral, force_rd):
        gg = make()
        gg.neutral = neutral
        gg.force_rd = force_rd
        if cb is not None:
            gg.ctxbind = cb
        return gg.run(), gg.host_rd

    # ★축별 — 문맥 갈래마다 따로 되감는다.  되감긴 갈래는 파일 모드로 내리고, 특수화 전체의 저장/복구
    #   (`drop_neutral_flushes` ③)가 진입 요구를 RD 한 벌로 맞춘다.
    res = []
    for cb in ctxs:
        try:
            res.append(one(cb, True, False) + (True,))
        except NeutralRollback:
            res.append((one(cb, False, False)[0], False, False))
    rds = [r[1] for r in res if r[2]]
    if any(rds) and not all(rds):
        # ★진입 요구(RD_ALL)는 특수화 전체에서 한 벌이다 — 한 갈래라도 올리면 중립 갈래는 모두 올린다.
        res = [(one(cb, True, True)[0], True, True) if r[2] else r for cb, r in zip(ctxs, res)]
    return [r[0] for r in res]


def drop_neutral_flushes(out, at):
    """★§flags-resident 규칙 1 의 바닥 — 특수화 하나(`out[at:]`)의 flush 를 «낸 줄» 로 다시 판정한다.
    flush 를 내는 자리(calc 머리 · 세그먼트 적재 · 겹 · 잔류 앉히기)는 «깰지도 모른다» 로 내고, 여기가 정한다:
      ① flush 를 뺀 나머지가 전부 중립이면 flush 를 **모두** 뺀다.
      ② 아니면 첫 깨는 줄 ~ 마지막 깨는 줄을 한 괄호로 감쌀 수 있을 때 flush 를 빼고 괄호를 낸다 —
         같은 C 블록 깊이 · 그 사이에 나가는 길/구멍/모르는 호출 없음 · 점프가 구간 안에서 닫힘 ·
         깬 뒤 호스트 읽기 없음.  C 의 `} else` 가 구간을 가르면 못 감싼다 (갈래마다 짝이 안 맞는다).
      ③ 둘 다 아니면 **저장/복구**: 머리에서 게스트 플래그를 호스트에 올리고(진입 요구 RD — 상시 잔류라 공짜),
         몸은 flush(= 칸에 저장)부터 파일 모드로 돌고, 끝에서 칸에서 복구한다(`je_load_flags`).  복구는 굽는 시점의
         조건(`if (!*flags_live)`)이라 중립으로 끝난 문맥 축에는 안 붙는다 — 축별 판정.  → 몸은 언제나 LIVE/KEEP.
    ★①②는 전부 아니면 전무다: 모드 문맥(pe/v86) 갈래 한쪽만 빼면 진입 요구(`scan_fl_req` — 특수화 전체에서
      한 벌)와 사실이 어긋난다.  ③은 진입 요구를 RD 한 벌로 맞추므로 갈래가 섞여도 된다."""
    idx = [i for i in range(at, len(out)) if "jit_flush_flags(e, flags_live)" in out[i]]
    if not idx:
        # ★구멍·겹이 «제 안에서» 잔류를 죽인다는 선언(`*flags_live = 0;`)은 뺄 수 있는 flush 가 아니라 사실이다 —
        #   곧바로 ③ (머리에서 올려 두면 그쪽이 칸에 저장하고, 끝에서 칸에서 복구한다).
        if any(out[i].split("/*")[0].strip() == "*flags_live = 0;" for i in range(at, len(out))):
            _save_restore(out, at)
        return
    body = [i for i in range(at, len(out))
            if i not in set(idx) and not out[i].startswith("static ")]   # 머리(선언)는 호출이 아니다
    cls = {i: _line_class(out[i]) for i in body}
    clob = [i for i in body if cls[i][0]]
    if not clob:
        for i in reversed(idx):
            del out[i]
        return
    if any("*flags_live =" in out[i].split("/*")[0] for i in body):
        return _save_restore(out, at)              # 본문이 잔류를 스스로 정한다 (플래그를 «내는» 명령) — 괄호가 그 값을 되돌린다
    lo, hi = clob[0], clob[-1]
    # C 블록 깊이 — 구간이 한 블록 안에서 열리고 닫혀야 한다.
    depth, d = {}, 0
    for i in range(at, len(out)):
        depth[i] = d
        code = out[i].split("/*")[0]
        d += code.count("{") - code.count("}")
    seg = [i for i in body if lo <= i <= hi]
    if depth[lo] != depth[hi] or any(depth[i] < depth[lo] for i in range(lo, hi + 1)):
        return _save_restore(out, at)
    if any(out[i].split("/*")[0].strip().startswith("}") and depth[i] <= depth[lo] + 1
           and "else" in out[i] for i in range(lo, hi + 1)):
        return _save_restore(out, at)
    if any(cls[i][1] for i in seg):
        return _save_restore(out, at)
    if any(cls[i][2] for i in body if i > lo):
        return _save_restore(out, at)
    if not _sites_balanced(out[lo:hi + 1]):
        return _save_restore(out, at)
    out.insert(hi + 1, BRK_RESTORE)
    out.insert(lo, BRK_SAVE)
    for i in reversed(idx):
        del out[i]


def _save_restore(out, at):
    """③ 저장/복구 — `drop_neutral_flushes` 참조.  ★파일 모드 몸에 조건 종결자(`jcc` 자리)가 남으면 복구 load 가
    taken 팔을 못 덮는다 — 컴파일 에러 (종결자는 `branch_neutral` 로 내려야 한다)."""
    for i in range(at, len(out)):
        code = out[i].split("/*")[0]
        if "je_emit_jcc_site" in code and HOSTRD_TAG not in out[i]:
            raise DslError("§flags-resident: 파일 모드(저장/복구) 몸에 조건 종결자가 남았다 — %s"
                           % out[at].split("(")[0], None)
    # ★진입은 언제나 LIVE (명령 경계) — 머리에서 올릴 것이 없다.  본문 첫 flush 가 칸에 저장하고, 끝에서 되올린다.
    end = max(i for i in range(at, len(out)) if out[i] == "    return jlink_rec_end(e, R);")
    out.insert(end, SR_RESTORE)
