"""단일화(monomorphization) — `<>` 를 **없애는** 패스.

★★컴파일러 본체는 «컴파일 인자» 라는 것을 몰라도 된다.  규칙은 하나다:

      자리 레인 proc 의 `<>` 인자에 가능한 조합을 **전부 대입**해, `<>` 가 하나도 안
      남은 몸을 만든다.  본체는 그 치환체 하나를 컴파일한다.

  치환체 하나가 곧 특수화 하나다 (숨은 축 — PM/V86 — 은 그만큼 더 갈린다).

★그래서 여기서 **다 풀린다**:
  · family 호출 `f(dst, src)` → 그 멤버의 본문 (형식 인자는 실제 자리 이름으로)
  · `fn` 호출 `operand<REG, 2>(o0)` → 그 fn 의 본문을 접은 결과 `GPR<2>[o0.reg]`
  · 레코드 타입 `opnd<REG, 2>` → 가드가 살아남은 필드만 `(reg: reg_slot)`
  · 폭·축 이름 → 리터럴·경우 이름

★치환이 끝난 뒤에도 **값을 모르는 것은 `()` 소괄호 인자뿐**이다.  번역 시간에
  `lop_t` 로 오는 것이 그것이고, 그 밖에는 아무것도 안 나른다.
"""

from . import dslast as A
from .lexer import DslError


# ── 대입 환경 ────────────────────────────────────────────────────────────
#
# `bind` 는 검사기의 `Spec.bind` 와 **같은 모양**이다 (출처가 하나여야 한다):
#     ("width", 2) · ("case", "REG", "opnd_kind") · ("fam", "alu_fn", "add")

def _is_case(v):  return isinstance(v, tuple) and v[0] == "case"
def _is_width(v): return isinstance(v, tuple) and v[0] == "width"
def _is_fam(v):   return isinstance(v, tuple) and v[0] == "fam"


class Mono:
    def __init__(self, prog):
        self.prog = prog
        self.fns = {f.name: f for f in prog.fns}
        self.fams = {f.name: f for f in prog.families}
        self.types = {t.name: t for t in getattr(prog, "types", [])
                      if getattr(t, "fields", None) is not None}
        self.axes = {a.name: a for a in prog.axes}

    # ── 진입점 ───────────────────────────────────────────────────────────
    def op(self, op, bind):
        """`<>` 가 하나도 안 남은 proc 몸을 돌려준다."""
        env = dict(bind)
        # ★`<>` 파라미터가 **사라진다**.  남는 것은 `()` 뿐이다.
        vparams = [self.param(p, env) for p in op.params
                   if p.binding == "translate"]
        body = self.stmts(op.body.stmts, env)
        out = object.__new__(A.PlaceProc)
        out.tok, out.name, out.params = op.tok, op.name, vparams
        # ★«어떤 바인드로 찍었나» 를 남긴다 — 치환체를 받은 쪽이 축 판별을 다시
        #   물을 수 있어야 한다 (레인 선택이 그렇다: 축 `if` 는 접히지만 family 는
        #   아직 안 폈다는 «중간» 을 봐야 한다).
        out.bind = dict(bind)
        blk = object.__new__(A.Block)
        blk.tok, blk.stmts = op.body.tok, body
        out.body = blk
        return out

    # ── `()` 파라미터 — 타입 인자가 굳고 레코드가 «접힌다» ────────────────
    def param(self, p, env):
        """★★레코드가 «접힌다» — `opnd<REG, 2>` 는 이 특수화에서 `(reg: reg_slot)`
        하나다.  가드는 축만 보므로 여기서 값이 정해지고, **이것이 「몸이 무엇을
        받아야 하나」의 유일한 출처**가 된다."""
        # ★타입이 «없는» 인자 (`_`) — 「인코딩에 그 피연산자가 있는데 본문이 안
        #   쓴다」는 선언이다.  **0 바이트**를 차지하되 번호는 민다 (사용자 결정,
        #   2026-09-07).  ⓑ(손 핸들러)까지 가면 그 핸들러가 그 자리를 «읽을» 수
        #   있으므로 그때 타입을 붙인다.
        if p.type_name is None:
            return A.MonoParam(p.tok, p.name, [])
        fl = self.record_fields(p.type_name, p.type_args, env)
        if fl is None:
            # 레코드가 아닌 `()` 인자 (`seg_num` …) — 필드가 «자기 하나» 다
            fl = [(p.name, p.type_name)]
        else:
            fl = [(f.name, f.type_name) for f in fl]
        return A.MonoParam(p.tok, p.name, fl)

    def record_fields(self, tname, targs, env):
        """`opnd<REG, 2>` → 살아남은 필드 목록.  가드가 «이 특수화에서» 정해진다."""
        td = self.types.get(tname)
        if td is None:
            return None
        fenv = dict(env)
        for bp, ba in zip(td.bparams or [], targs or []):
            fenv[bp.name] = self.value_of(ba, env)
        out = []
        for fl in td.fields:
            if fl.guard is not None and not self.guard(fl.guard, fenv):
                continue
            out.append(fl)
        return out

    def guard(self, g, env):
        """`X is [not] CASE` — 이 특수화에서 참인가.  그 밖의 모양은 거절한다."""
        if not isinstance(g, A.Is):
            raise DslError("필드 가드는 `X is [not] CASE` 뿐이다", getattr(g, "tok", None))
        nm = getattr(g.val, "id", None)
        v = env.get(nm)
        if not _is_case(v):
            raise DslError("필드 가드가 «이 특수화의 축» 을 안 본다", getattr(g, "tok", None))
        hit = (v[1] == g.case)
        return (not hit) if g.neg else hit

    def value_of(self, e, env):
        """식이 «축 값» 이면 그 bind 튜플, 아니면 None."""
        if isinstance(e, A.Name):
            return env.get(e.id)
        if isinstance(e, A.IntLit):
            return ("width", e.val)
        return None

    # ── 문 ───────────────────────────────────────────────────────────────
    def stmts(self, sts, env):
        out = []
        for st in sts:
            out += self.stmt(st, env)
        return out

    def stmt(self, st, env):
        # family 호출 → 멤버 본문 (형식 → 실제 이름)
        if isinstance(st, A.ExprStmt) and isinstance(st.expr, A.Call) \
                and isinstance(st.expr.fn, A.Name) and _is_fam(env.get(st.expr.fn.id)):
            _, famname, memname = env[st.expr.fn.id]
            fam = self.fams[famname]
            mem = next(m for m in fam.members if m.name == memname)
            amap = {}
            for formal, a in zip(fam.formals, st.expr.args):
                if not isinstance(a, A.Name):
                    raise DslError("family 인수는 이름이어야 한다", getattr(a, "tok", None))
                amap[formal] = a.id
            return self.stmts(A.subst_member(mem.body, amap), env)
        # 축 판별 `if` — 이 특수화에서 «접힌다» (안 taken 인 팔은 아예 없다)
        if isinstance(st, A.If):
            c = self.cond(st.cond, env)
            if c is not None:
                blk = st.then if c else st.els
                return self.stmts(blk.stmts, env) if blk is not None else []
        # 그 밖 — 식만 치환하고 모양은 그대로
        return [self.node(st, env)]

    def cond(self, e, env):
        """축 판별이면 참/거짓, 런타임 조건이면 None."""
        if isinstance(e, A.Is):
            v = env.get(getattr(e.val, "id", None))
            if _is_case(v):
                hit = (v[1] == e.case)
                return (not hit) if e.neg else hit
        return None

    # ── 식 — «구조적» 치환 (노드 종류를 사례로 안 적는다) ────────────────
    def expr(self, e, env):
        return self.node(e, env)

    def node(self, n, env):
        if isinstance(n, list):
            return [self.node(x, env) for x in n]
        if not isinstance(n, A.Node):
            return n
        # ① 축 이름 → 값
        if isinstance(n, A.Name):
            v = env.get(n.id)
            if _is_width(v):
                lit = object.__new__(A.IntLit); lit.tok, lit.val = n.tok, v[1]
                return lit
            if _is_case(v):
                nm = object.__new__(A.Name); nm.tok, nm.id = n.tok, v[1]
                return nm
            # ★적용 안 된 «bare family 축» — `bulk_run(f, …)` 의 f.  적용(`f(…)`)은 stmt
            #   단에서 멤버 본문으로 인라인되지만, 인자로 전달된 bare f 는 여기 온다.
            #   멤버 «이름» 으로 치환해 축을 지운다 (calc 은 이 인자를 shape 판정에만
            #   쓰고 바이트엔 안 넣으므로 단일화 바이트 동일).
            if _is_fam(v):
                nm = object.__new__(A.Name); nm.tok, nm.id = n.tok, v[2]
                return nm
            return n
        # ② `fn` 호출 → 인라인 (빌드 인자가 굳었으므로 본문이 접힌다)
        if isinstance(n, A.Call) and isinstance(n.fn, A.Name) and n.fn.id in self.fns:
            r = self.inline_fn(self.fns[n.fn.id], n, env)
            if r is not None:
                return r
        # ★★블록은 «문의 자리» 다 — `self.stmts` 로 내려가야 family 호출도 축 판별
        #   `if` 도 거기서 풀린다.  구조적 복사로 지나가면 `for` 본문 «안» 의
        #   `f(e, src)` 가 그대로 남는다 (실측: §dsl-mono 가 12 개를 물었다 —
        #   `stos_run`·`movs_run`).  `Block` 도 `Node` 라 아래 일반 갈래가 삼킨다.
        if isinstance(n, A.Block):
            blk = object.__new__(A.Block)
            blk.tok, blk.stmts = n.tok, self.stmts(n.stmts, env)
            return blk
        # ③ 그 밖 — 슬롯을 훑어 내려간다
        new = object.__new__(type(n))
        for s in A._slots_of(type(n)):
            setattr(new, s, self.node(getattr(n, s, None), env))
        return new

    def inline_fn(self, f, call, env):
        """`operand<REG,2>(o0)` → `GPR<2>[o0.reg]`.

        ★fn 의 본문은 「축 판별 `if` + `return`」뿐이어야 한다 — 그 밖의 모양은
          아직 이 표면에 없다.  못 접으면 **None** 을 돌려 «그대로» 두고, 그러면
          뒤엣것이 거절한다 (조용히 넘기지 않는다)."""
        fenv = dict(env)
        for bp, ba in zip(f.bparams or [], call.bargs or []):
            v = self.value_of(ba, env)
            if v is None:
                return None
            fenv[bp.name] = v
        # 값 인자 — 이름을 실제 식으로
        amap = {}
        for vp, a in zip(f.vparams or [], call.args or []):
            amap[vp.name] = self.node(a, env)
        for st in f.body.stmts:
            if isinstance(st, A.If):
                c = self.cond(st.cond, fenv)
                if c is None:
                    return None
                blk = st.then if c else st.els
                if blk is None:
                    continue
                for x in blk.stmts:
                    if isinstance(x, A.Return):
                        return self.subst_expr(self.node(x.expr, fenv), amap)
                continue
            if isinstance(st, A.Return):
                return self.subst_expr(self.node(st.expr, fenv), amap)
        return None

    @staticmethod
    def subst_expr(e, amap):
        """fn 의 값 파라미터 이름을 호출처의 식으로 바꾼다 (구조적)."""
        if isinstance(e, list):
            return [Mono.subst_expr(x, amap) for x in e]
        if not isinstance(e, A.Node):
            return e
        if isinstance(e, A.Name) and e.id in amap:
            return amap[e.id]
        new = object.__new__(type(e))
        for s in A._slots_of(type(e)):
            setattr(new, s, Mono.subst_expr(getattr(e, s, None), amap))
        return new
