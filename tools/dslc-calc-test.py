#!/usr/bin/env python3
"""tools/dslc-calc-test.py — 식 «내리기» 의 실행 오라클.

★왜 필요한가.  `calc.py` 가 내는 것은 `je_*` 호출 줄이고, 그것이 옳은지를 지금은
  **손으로 따라가서** 판정하고 있었다.  L2-A(임시 스필)에서 그 방식이 이미 한 번
  거의 새어 나갔다 — 「빌릴 칸에서 dst 를 뺀다」 가드가 열려 있는 임시를 안 봐서,
  깊이 2 이상에서만 나는 클로버가 있었다.  얕은 식으로는 **절대 안 드러난다**.

  그리고 다음 걸음(평가 순서 재배열 · 자리 읽기 끌어올리기)은 손 추적으로는 못
  버틴다.  ∴ 바꾸기 «전에» 오라클을 세운다.

★어떻게.  자리 접근을 스텁으로 바꿔 `CalcGen` 을 **혼자 돌리고**, 나온 줄을
  «작은 기계» (레지스터 + vcpu 칸)로 해석해 값을 낸 뒤, 같은 식을 독립적으로
  평가한 값과 **대조**한다.  호스트도 KVM 도 링커도 안 든다.

★오라클이 «독립» 인 근거: 참조는 트리를 mod 2^32 로 곧이곧대로 평가한다.
  내리기가 쓰는 접기·배정·스필을 **하나도 모른다**.  그래서 배정이 값을 뭉개면
  반드시 갈린다.

★난수 표본의 연산자를 고른 기준: 「접어서 마스크」와 「매 단계 마스크」가 **같은
  답**인 것만 (`+ - & | ^ ~ 단항-` 그리고 우변 상수 `>>`).  `* << / %` 는 접기가
  32 비트를 넘길 수 있어 참조가 구현의 접기 규칙을 흉내내야 하고, 그러면 오라클이
  독립이 아니게 된다.  그 셋은 고정 표본으로 따로 본다.

★★변이로 이 오라클을 시험할 때 **`__pycache__` 를 먼저 지워라.**  글자 수가
  같은 재배열 변이(좌우 순서 바꾸기 같은 것)를 같은 초에 되돌리면 파이썬이
  (mtime, size) 만 보고 낡은 `.pyc` 를 유효로 판정한다 — 실제로 한 번 물렸고,
  그 위에서 나온 판정을 결과로 읽었다:
      find tools -name __pycache__ -type d -exec rm -rf {} +

  tools/dslc-calc-test.py [-n 판수] [-v]
"""
import argparse
import os
import random
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from dslc import dslast as A                # noqa: E402
from dslc import calc                       # noqa: E402
from dslc.lexer import DslError             # noqa: E402

M32 = 0xFFFFFFFF
M64 = 0xFFFFFFFFFFFFFFFF


# ── 스텁 백엔드 — 자리 접근을 «표시» 로 바꾼다 ─────────────────────────────
#
# ★진짜 `load_lines`/`store_lines` 를 쓰면 링커 기록(`jlink_rec_acc`)이 딸려 와
#   이 시험이 그 기계까지 지게 된다.  여기서 재는 것은 **배정**이지 자리 접근이
#   아니므로, 접근을 한 줄짜리 표시로 바꾼다.
class StubProg:
    fns = []
    PRIM_CTX = {}


class StubBe:
    PRIM_CTX = {}

    def __init__(self):
        self.let_max = 0
        self.prog = StubProg()

    # ★`CalcGen` 이 백엔드에서 «폭 축 이름» 도 묻는다 — 이 표본에는 축이 없다.
    def width_param(self, op):
        return None

    # ★★`addhr` = 「값에 달린 주소」의 덧셈 레지스터 (§②③ 3c).  **흘려보내지
    #   않는다** — 낸 줄에 찍어야 작은 기계가 그것을 볼 수 있고, 안 찍으면 이
    #   오라클이 「덧셈이 사라졌다」를 영영 못 잡는다 (그 실패 모드가 이 슬라이스
    #   내내 막아 온 그것이다).
    def load_lines(self, idx, hr, plan, kind, w, rmw, ind="    ", seg=False,
                   kindfix=None, strinfo=None, addhr="0u", res=False, stkb=None):
        a = "" if addhr == "0u" else ", %s" % addhr
        return ["%s__SEED%d(%s%s);" % (ind, idx, hr, a)]

    def store_lines(self, idx, src, kind, w, ind="    ", seg=False,
                    kindfix=None, strinfo=None, defer=False, addhr="0u", res=False, stkb=None):
        a = "" if addhr == "0u" else ", %s" % addhr
        return ["%s__OUT(%s%s);" % (ind, src, a)]


# ── 「작은 기계」 — 낸 줄을 해석한다 ────────────────────────────────────────
ALU = {"JALU_ADD": lambda a, b: a + b, "JALU_SUB": lambda a, b: a - b,
       "JALU_AND": lambda a, b: a & b, "JALU_OR": lambda a, b: a | b,
       "JALU_XOR": lambda a, b: a ^ b}

_RE = [
    ("mov_imm",  re.compile(r"je_mov_imm\s*\(e,\s*(\w+),\s*0x([0-9A-Fa-f]+)u?\)")),
    ("mov_rr",   re.compile(r"je_mov_rr64\(e,\s*(\w+),\s*(\w+)\)")),
    ("alu_ri",   re.compile(r"je_alu_ri\(e,\s*(\w+),\s*(\d+),\s*(\w+),\s*0x([0-9A-Fa-f]+)u?\)")),
    ("alu_rr",   re.compile(r"je_alu_rr\(e,\s*(\w+),\s*(\d+),\s*(\w+),\s*(\w+)\)")),
    ("alu_rm",   re.compile(r"je_alu_rm\(e,\s*(\w+),\s*(\d+),\s*(\w+),\s*JR_BASE,\s*JIT_LET_DISP\((\d+)\)\)")),
    ("not",      re.compile(r"je_not\(e,\s*(\d+),\s*(\w+)\)")),
    ("neg",      re.compile(r"je_neg\(e,\s*(\d+),\s*(\w+)\)")),
    ("shift_ri", re.compile(r"je_shift_ri\(e,\s*(\d+)u?,\s*(\d+),\s*(\w+),\s*(\d+)u?\)")),
    ("store_d",  re.compile(r"je_store_d\(e,\s*(\w+),\s*(\d+),\s*JR_BASE,\s*JIT_LET_DISP\((\d+)\)\)")),
    ("load_d",   re.compile(r"je_load_d\(e,\s*(\w+),\s*(\d+),\s*JR_BASE,\s*JIT_LET_DISP\((\d+)\)\)")),
    ("movx",     re.compile(r"je_movx_rr\(e,\s*(\w+),\s*(\w+),\s*(\d+),\s*(\d+),\s*(TRUE|FALSE)\)")),
    ("seed",     re.compile(r"__SEED(\d+)\((\w+)\)")),
    ("out",      re.compile(r"__OUT\((\w+)\)")),
]
# 값에 영향이 없는 줄 — 플래그만 건드리거나 주석이다.
# ★`body0_` — 몸 머리 좌표 (`again` 이 되도는 자리).  값이 아니라 «자리» 다.
_IGNORE = re.compile(r"jit_flush_flags|je_test_rr|^\s*/\*|^\s*$|je_load\s*\(e,.*JIT_RFLAGS"
                     r"|UINT32 body0_ = e->len")


def _mask(v, w):
    return v & (M32 if w == 4 else M64 if w == 8 else (1 << (w * 8)) - 1)


def _wr(reg, r, v, w):
    """폭 `w` 로 쓴다.  ★32 비트 쓰기는 상위 절반을 **0 으로 만든다** (x86-64)."""
    reg[r] = _mask(v, w) if w == 8 else (_mask(v, 4))


class Undefined(Exception):
    """★아직 아무것도 안 든 레지스터/칸을 읽었다 — 그것 자체가 결함이다.

    정의되지 않은 값을 밀고 되싣는 코드는 «값이 맞더라도» 틀렸다: 그 자리에
    무엇이 있는지 우리가 모른다는 뜻이고, 배정이 그 위에 서면 안 된다."""


class Sim:
    def __init__(self, seeds, nslot=64):
        self.reg = {}
        self.slot = [None] * nslot
        self.seeds = seeds
        self.out = None

    def run(self, lines):
        for ln in lines:
            if _IGNORE.search(ln):
                continue
            for kind, rx in _RE:
                m = rx.search(ln)
                if not m:
                    continue
                self.step(kind, m)
                break
            else:
                raise AssertionError("해석 못 하는 줄: %r" % ln.strip())
        return self.out

    def rd(self, r):
        if r not in self.reg:
            raise Undefined("미초기화 레지스터 %s 를 읽었다" % r)
        return self.reg[r]

    def rs(self, i):
        if self.slot[i] is None:
            raise Undefined("미초기화 vcpu 칸 %d 를 읽었다" % i)
        return self.slot[i]

    def step(self, kind, m):
        R, S = self.reg, self.slot
        if kind == "mov_imm":
            _wr(R, m.group(1), int(m.group(2), 16), 4)
        elif kind == "mov_rr":
            R[m.group(1)] = self.rd(m.group(2)) & M64
        elif kind == "alu_ri":
            w = int(m.group(2)); d = m.group(3)
            _wr(R, d, ALU[m.group(1)](_mask(self.rd(d), w), int(m.group(4), 16) & _mask(-1, w)), w)
        elif kind == "alu_rr":
            w = int(m.group(2)); d = m.group(3)
            _wr(R, d, ALU[m.group(1)](_mask(self.rd(d), w), _mask(self.rd(m.group(4)), w)), w)
        elif kind == "alu_rm":
            w = int(m.group(2)); d = m.group(3)
            _wr(R, d, ALU[m.group(1)](_mask(self.rd(d), w), _mask(self.rs(int(m.group(4))), w)), w)
        elif kind == "not":
            w = int(m.group(1)); d = m.group(2)
            _wr(R, d, ~_mask(self.rd(d), w), w)
        elif kind == "neg":
            w = int(m.group(1)); d = m.group(2)
            _wr(R, d, -_mask(self.rd(d), w), w)
        elif kind == "shift_ri":
            sub = int(m.group(1)); w = int(m.group(2)); d = m.group(3)
            n = int(m.group(4)) & (w * 8 - 1)          # ★실리콘이 카운트를 마스크한다
            v = _mask(self.rd(d), w)
            if sub == 4:
                v = v << n
            elif sub == 5:
                v = v >> n
            elif sub == 7:                              # SAR — 부호 있는 판
                sb = 1 << (w * 8 - 1)
                v = ((v ^ sb) - sb) >> n
            else:
                raise AssertionError("모르는 시프트 확장번호 %d" % sub)
            _wr(R, d, v, w)
        elif kind == "store_d":
            w = int(m.group(2))
            S[int(m.group(3))] = _mask(self.rd(m.group(1)), w)
        elif kind == "load_d":
            w = int(m.group(2))
            _wr(R, m.group(1), self.rs(int(m.group(3))), w)
        elif kind == "movx":
            d, sr = m.group(1), m.group(2)
            sw, dw = int(m.group(3)), int(m.group(4))
            # ★MOVSX/MOVZX 에는 `srcw == dstw` 형태가 **없다** — 인코더가 그 자리에서
            #   「16 비트에서 넓히는」 옵코드(0F BF/B7)를 낸다.  즉 내리기가 항등
            #   갈래를 안 걸러내면 조용히 다른 명령이 된다.  여기서 «탐지» 로 만든다.
            if sw >= dw:
                raise Undefined("je_movx_rr 에 srcw(%d) >= dstw(%d) — 그 형태는 없다"
                                % (sw, dw))
            v = _mask(self.rd(sr), sw)
            if m.group(5) == "TRUE":
                sb = 1 << (sw * 8 - 1)
                v = (v ^ sb) - sb
            _wr(R, d, v, dw)
        elif kind == "seed":
            _wr(R, m.group(2), self.seeds[int(m.group(1))], 4)
        elif kind == "out":
            self.out = _mask(self.rd(m.group(1)), 4)


# ── 참조 — 트리를 mod 2^32 로 곧이곧대로 평가한다 (구현을 안 본다) ──────────
def evaluate(e, env):
    if isinstance(e, A.IntLit):
        return e.val & M32
    if isinstance(e, A.Name):
        return env[e.id] & M32
    if isinstance(e, A.Unary):
        v = evaluate(e.arg, env)
        return (~v if e.op == "~" else -v) & M32
    if isinstance(e, A.Binary):
        a = evaluate(e.lhs, env)
        b = evaluate(e.rhs, env)
        if e.op == ">>":
            # ★카운트를 `& 31` 로 «접지 않는다» — 32 비트 값의 `>> 32` 는 0 이다.
            #   내리기가 그 자리에서 64 비트 형태를 내는 이유가 그것이고, 접으면
            #   `shr eax, 1` 이 되어 조용히 다른 값이 된다 (변이 ⑤가 그 자리다).
            return (a >> b) & M32 if b < 64 else 0
        return ALU["JALU_" + {"+": "ADD", "-": "SUB", "&": "AND",
                              "|": "OR", "^": "XOR"}[e.op]](a, b) & M32
    if isinstance(e, A.Call) and isinstance(e.fn, A.Name):
        # ★참조는 구현을 안 본다 — 부호확장/산술시프트의 «뜻» 을 그대로 적는다.
        if e.fn.id == "sext":
            sw = e.bargs[0].val
            v = evaluate(e.args[0], env) & ((1 << (sw * 8)) - 1)
            sb = 1 << (sw * 8 - 1)
            return ((v ^ sb) - sb) & M32
        if e.fn.id == "asr":
            v = evaluate(e.args[0], env)
            n = e.args[1].val
            return (((v ^ 0x80000000) - 0x80000000) >> n) & M32
    raise AssertionError("참조가 모르는 마디 %r" % type(e).__name__)


# ── 난수 표본 ──────────────────────────────────────────────────────────────
BIN = ["+", "-", "&", "|", "^"]


def gen_expr(rng, leaves, depth):
    if depth <= 0 or (leaves and rng.random() < 0.35):
        r = rng.random()
        if r < 0.6:
            return A.Name(None, rng.choice(leaves))
        return A.IntLit(None, rng.randrange(0, 0x10000))
    r = rng.random()
    if r < 0.08:
        # ★`sext<w>` — 원천 폭이 산술 폭 이상이면 코드가 «안 나가는» 갈래도 태운다
        return A.Call(None, A.Name(None, "sext"), [gen_expr(rng, leaves, depth - 1)],
                      [A.IntLit(None, rng.choice([1, 2, 4]))])
    if r < 0.14:
        # ★`asr` — 산술 우측 시프트.  횟수는 폭 안이어야 한다 (내리기가 거절한다)
        return A.Call(None, A.Name(None, "asr"),
                      [gen_expr(rng, leaves, depth - 1),
                       A.IntLit(None, rng.randrange(0, 32))], None)
    if r < 0.20:
        return A.Unary(None, rng.choice(["~", "-"]), gen_expr(rng, leaves, depth - 1))
    if r < 0.22:
        # ★우변이 «상수» 인 논리 시프트 — 값을 키우지 않으므로 참조가 독립으로 남는다
        # ★카운트를 **32 를 넘겨서도** 만든다 — 실리콘의 카운트 마스크(5/6 비트)를
        #   내리기가 조용히 흉내내면 거기서만 갈린다.
        return A.Binary(None, ">>", gen_expr(rng, leaves, depth - 1),
                        A.IntLit(None, rng.randrange(0, 44)))
    return A.Binary(None, rng.choice(BIN),
                    gen_expr(rng, leaves, depth - 1),
                    gen_expr(rng, leaves, depth - 1))


class FakeOp:
    tok = None

    def __init__(self, body):
        self.body = body
        self.params = []
        self.name = "probe"


def build_case(rng, nseed, nvar, depth):
    """자리 `nseed` 개를 읽어 `var` `nvar` 개를 만들고 마지막을 자리에 쓴다."""
    places = {}
    for i in range(nseed):
        places["p%d" % i] = dict(idx=i, kind="REG", w=4, plan=None, rmw=set())
    places["out"] = dict(idx=99, kind="REG", w=4, plan=None, rmw=set())

    stmts, leaves = [], []
    for i in range(nvar):
        pool = leaves + ["p%d" % j for j in range(nseed)]
        nm = "v%d" % i
        stmts.append(A.Let(None, nm, gen_expr(rng, pool, depth), True))
        leaves.append(nm)
    pool = leaves + ["p%d" % j for j in range(nseed)]
    stmts.append(A.Assign(None, A.Name(None, "out"), gen_expr(rng, pool, depth)))
    return FakeOp(A.Block(None, stmts)), places


def run_case(op, places, seeds):
    be = StubBe()
    g = calc.CalcGen(be, op, {}, places, 4, False)
    lines = g.run()

    env = {}
    for nm, p in places.items():
        if nm != "out":
            env[nm] = seeds[p["idx"]]
    want = None
    for st in op.body.stmts:
        if isinstance(st, A.Let):
            env[st.name] = evaluate(st.expr, env)
        else:
            want = evaluate(st.expr, env)

    got = Sim(seeds).run(lines)
    return got, want, lines, be.let_max


def main(argv):
    ap = argparse.ArgumentParser()
    ap.add_argument("-n", type=int, default=400, help="난수 표본 수")
    ap.add_argument("-v", action="store_true")
    ap.add_argument("--seed", type=int, default=20260909)
    a = ap.parse_args(argv)

    rng = random.Random(a.seed)
    bad = 0
    deepest = 0
    for k in range(a.n):
        nseed = rng.randrange(1, 4)
        op, places = build_case(rng, nseed, rng.randrange(1, 9), rng.randrange(1, 6))
        seeds = {i: rng.randrange(0, 1 << 32) for i in range(nseed)}
        try:
            got, want, lines, lm = run_case(op, places, seeds)
        except DslError as e:
            print("판 %d: 내리기가 거절했다 — %s" % (k, e))
            bad += 1
            continue
        except Undefined as e:
            bad += 1
            print("★판 %d: %s" % (k, e))
            if a.v or bad <= 2:
                be2 = StubBe()
                for ln in calc.CalcGen(be2, op, {}, places, 4, False).run():
                    print("    " + ln.rstrip())
            continue
        deepest = max(deepest, lm)
        if got != want:
            bad += 1
            print("★판 %d 불일치: got=%08x want=%08x (씨앗 %r)"
                  % (k, got or 0, want, seeds))
            if a.v or bad <= 2:
                for ln in lines:
                    print("    " + ln.rstrip())
    print("난수 %d 판 · 불일치 %d · 쓴 vcpu 칸 최대 %d" % (a.n, bad, deepest))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
