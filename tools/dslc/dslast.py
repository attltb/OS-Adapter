"""dslc AST.

노드는 전부 위치(tok)를 들고 있다.  검사기의 에러 메시지가 «특수화 (…) 에서» 와
소스 위치를 함께 내야 하기 때문이다 (검사는 특수화마다 돈다).
"""


class Node:
    __slots__ = ("tok",)

    def __init__(self, tok):
        self.tok = tok

    def where(self):
        return self.tok.where() if self.tok is not None else "<?>"


# ── 식 ────────────────────────────────────────────────────────────────────
class IntLit(Node):
    __slots__ = ("val",)

    def __init__(self, tok, val):
        Node.__init__(self, tok)
        self.val = val


class BoolLit(Node):
    __slots__ = ("val",)

    def __init__(self, tok, val):
        Node.__init__(self, tok)
        self.val = val


class Name(Node):
    __slots__ = ("id",)

    def __init__(self, tok, ident):
        Node.__init__(self, tok)
        self.id = ident


class Field(Node):
    """`f.writes_back` · `FLAG.CF` — 점 접근."""
    __slots__ = ("base", "name")

    def __init__(self, tok, base, name):
        Node.__init__(self, tok)
        self.base = base
        self.name = name


class Unary(Node):
    __slots__ = ("op", "arg")

    def __init__(self, tok, op, arg):
        Node.__init__(self, tok)
        self.op = op
        self.arg = arg


class Binary(Node):
    __slots__ = ("op", "lhs", "rhs")

    def __init__(self, tok, op, lhs, rhs):
        Node.__init__(self, tok)
        self.op = op
        self.lhs = lhs
        self.rhs = rhs


class Tuple(Node):
    """`(a, b)` — 값 «여럿».  ★우변에만 선다 (XCHG 의 «교차» 되쓰기).

    ★결과가 둘인 «계산» 과 갈리는 자리다: `lo, hi = mulx(a, s)` 는 우변이 프리미티브
    하나이고 그 결과가 둘이지만, `d, s = s, d` 는 계산이 없고 값 둘이 자리에서
    곧바로 온다.  문법이 그 둘을 가르지 않으면 백엔드가 「한 번 계산」과 「둘 읽기」를
    구별할 수 없다."""
    __slots__ = ("items",)

    def __init__(self, tok, items):
        Node.__init__(self, tok)
        self.items = items


class Call(Node):
    """`f(a, b)` · `operand<dk, w>(0)` — 특수화 인수 적용이거나 프리미티브.

    `bargs` = `<…>` 로 «명시된» 빌드 인수 (없으면 None)."""
    __slots__ = ("fn", "args", "bargs")

    def __init__(self, tok, fn, args, bargs=None):
        Node.__init__(self, tok)
        self.fn = fn
        self.args = args
        self.bargs = bargs


class Undef(Node):
    """`undef` / `undef(0)` — 값과 «규격상 미정의» 선언이 같은 텍스트 (미정의 플래그를 따로 적지 않는다)."""
    __slots__ = ("val",)

    def __init__(self, tok, val):
        Node.__init__(self, tok)
        self.val = val          # None = 손대지 않는다, 아니면 대입할 식


# ── 문 ────────────────────────────────────────────────────────────────────
class Let(Node):
    __slots__ = ("name", "expr", "mutable")

    def __init__(self, tok, name, expr, mutable):
        Node.__init__(self, tok)
        self.name = name
        self.expr = expr
        self.mutable = mutable


class Assign(Node):
    # ★`member` — 이 대입이 «family 멤버 본문» 에서 펴진 것인가 (subst_member 가 찍는다).
    #   멤버 본문의 산술은 프리미티브(플래그를 낸다)고, 자리 레인 proc 몸의 산술은 순수하다 —
    #   C 층은 `member_expr` 로 그 갈림을 알지만 calc 레인은 편 뒤에 받으므로 표식이 필요하다.
    __slots__ = ("target", "expr", "member")

    def __init__(self, tok, target, expr):
        Node.__init__(self, tok)
        self.target = target
        self.expr = expr
        self.member = False


class MultiAssign(Node):
    """`lo, hi = mulx(a, s);` — ★**결과가 둘인** 계산의 되쓰기 (MUL/IMUL 1-피연산자).

    한 명령이 자원 «둘» 을 쓴다는 사실을 두 문으로 쪼개면 «곱을 두 번 한다» 는
    거짓말이 된다.  x86 의 1-피연산자 곱셈은 한 번 곱해 EDX:EAX 를 채운다."""
    __slots__ = ("targets", "expr")

    def __init__(self, tok, targets, expr):
        Node.__init__(self, tok)
        self.targets = targets         # [Name] — 왼쪽부터 결과 순서
        self.expr = expr


class If(Node):
    __slots__ = ("cond", "then", "els")

    def __init__(self, tok, cond, then, els):
        Node.__init__(self, tok)
        self.cond = cond
        self.then = then
        self.els = els


class Done(Node):
    __slots__ = ()


class Again(Node):
    """`again;` — 이 명령은 **아직 안 끝났다**.  상태는 정합하고 rip 은 그대로다;
    실행은 다음 경계에서 같은 자리로 돌아온다 (REP 가 원소 사이에서 인터럽트·#DB 를
    받는 그 자리).  `done` 이 「rip 을 전진시킨다」는 뜻을 들고, 이것은 그 반대 길이다
    (2026-09-12, 사용자 결정)."""
    __slots__ = ()


# ★`trace` 자리의 등록부 — 번호(FNV-1a 32) → 이름.  런타임 로그는 번호만 적는다
#   (구운 바이트에 문자열 포인터를 못 굽는다 — 재배치).
TRACE_SITES = {}


def trace_site_id(name):
    h = 0x811C9DC5
    for ch in name.encode("utf-8"):
        h = ((h ^ ch) * 0x01000193) & 0xFFFFFFFF
    TRACE_SITES["0x%08x" % h] = name
    return h


class Trace(Node):
    """★디버깅용 «로그 줄» — `trace(a, b, …);` (2026-09-11).

    아키텍처 효과가 **없다**.  생성되는 코드에 «실행 시점의 값» 을
    파일로 적는 겹 호출(`jit_dsl_trace`)이 심긴다 — 조립기 안이라 printf 를 못 두는
    자리에서 «그 proc 이 그 순간 든 값» 을 보는 유일한 길이다.  인수는 런타임 값(`val`)
    또는 빌드 상수뿐이다 — 자리는 안 받는다 (자리 읽기는 접근이고, 접근은 계약이다).
    ★소스에 줄이 있는 것 자체가 스위치다 — 노브가 아니라 printf 처럼 넣고 뺀다.
      런타임은 `JIT_DSL_TRACE=<파일>` 이 있을 때만 적는다."""

    __slots__ = ("args",)

    def __init__(self, tok, args):
        Node.__init__(self, tok)
        self.args = args


class Unmodeled(Node):
    """★「이 경로가 그 경우를 안 낸다」 — 폴트가 **아니다**.

    폴트는 게스트가 보는 아키텍처의 사건이고, 이것은 우리 구현의 «한계» 다.
    둘을 한 값으로 말하면 조용히 틀린 폴트를 낸다 (실제로 `dsl_clrif` 가
    그랬다: V86+VME 를 #GP 로 접었는데 정본은 VM 으로 넘긴다)."""

    __slots__ = ("why",)

    def __init__(self, tok, why):
        Node.__init__(self, tok)
        self.why = why          # 라벨 — 왜 못 내는지.  진단에만 쓴다.


class Raise(Node):
    __slots__ = ("vec", "err")

    def __init__(self, tok, vec, err):
        Node.__init__(self, tok)
        self.vec = vec          # '#GP' 등의 이름
        self.err = err          # 에러코드 식 또는 None


class Commit(Node):
    __slots__ = ("body",)

    def __init__(self, tok, body):
        Node.__init__(self, tok)
        self.body = body


class Block(Node):
    __slots__ = ("stmts",)

    def __init__(self, tok, stmts):
        Node.__init__(self, tok)
        self.stmts = stmts


# ── 선언 ──────────────────────────────────────────────────────────────────
class AxisCase(Node):
    """의존 축의 한 경우.  `REG(slot: reg_slot)` 처럼 페이로드를 딸 수 있다 (페이로드가 경우에 달린다)."""
    __slots__ = ("name", "fields")

    def __init__(self, tok, name, fields):
        Node.__init__(self, tok)
        self.name = name
        self.fields = fields       # [(이름, 타입이름)]


class Axis(Node):
    __slots__ = ("name", "cases")

    def __init__(self, tok, name, cases):
        Node.__init__(self, tok)
        self.name = name
        self.cases = cases


class Fn(Node):
    __slots__ = ("name", "bparams", "vparams", "ret", "ret_arg", "body")

    def __init__(self, tok, name, bparams, vparams, ret, ret_arg, body):
        Node.__init__(self, tok)
        self.name = name
        self.bparams = bparams     # <…> 빌드 축
        self.vparams = vparams     # (…) 보통 인수 — ★구멍이 아니다 (구멍은 파라미터가 아니라 어휘로 지칭한다)
        self.ret = ret
        self.ret_arg = ret_arg
        self.body = body


class Proc(Node):
    """`proc name<축>(값 인자) -> 타입 { … }` — DSL 로 쓰는 겹 (DESIGN-PROC §1).
    자리 레인 proc(`opcall` + `opop`)이 아니면 자리(place)가 없고 인자는 값이며, 산출물은 «구워진 루틴» 이다."""
    __slots__ = ("name", "bparams", "vparams", "ret", "body", "direct", "device", "opcall", "flagsafe", "opop", "segkey", "memkey", "keyopnd", "idxkey", "regkey")

    def __init__(self, tok, name, bparams, vparams, ret, body):
        self.regkey = False   # ★§opproc — 메모리 열쇠 + 레지스터 «번호» 열쇠 (원천 레지스터 피연산자 · 색인 ×8)
        self.memkey = False   # ★§opproc — 열쇠 인수가 메모리 자리다: 셸이 EA 오프셋을 런타임 인자로 · 세그먼트는 열쇠
        self.keyopnd = 0
        self.idxkey = False   # ★§opproc — 열쇠가 세그먼트 «레지스터» 피연산자다
        self.segkey = False   # ★§opproc — `(seg: seg_num)` 가 굽기 열쇠다 (proc 색인 = …·6 + seg)
        self.opop = None      # ★§opproc — 자리 레인 proc 이면 그 몸(`A.PlaceProc` — calc 가 proc 모드로 내린다)
        self.direct = False
        self.flagsafe = False # ★§flagsafe — 게스트 플래그(호스트 EFLAGS)를 안 건드린다 (컴파일러가 낸 줄로 검사)
        self.opcall = False   # ★§opcall — 셸 없이 `call` 로 부른다 (진입 RSP ≡ 8 · 실패 bail 은 proc 이)
        self.device = False      # ★§17 — 장치 proc (게스트 상태 금지 · 스택 틀 · SysV callee-saved 를 안 만진다)
        Node.__init__(self, tok)
        self.name = name
        self.bparams = bparams
        self.vparams = vparams
        self.ret = ret
        self.body = body


class Leaf(Node):
    """`leaf name(인자) -> 타입 nofile;` — proc 이 부르는 C 잎의 선언.  `nofile` = 레지스터
    파일을 읽지도 쓰지도 않는다는 계약 (괄호가 «여섯» 으로 준다)."""
    __slots__ = ("name", "vparams", "ret", "nofile", "filec", "devc")

    def __init__(self, tok, name, vparams, ret, nofile):
        self.filec = False       # ★§op-proc — `file` 계약 (괄호째 부른다)
        self.devc = False        # ★§17 — `device` 계약 (평범한 SysV 장치 함수)
        Node.__init__(self, tok)
        self.name = name
        self.vparams = vparams
        self.ret = ret
        self.nofile = nofile


class Fail(Node):
    """`fail;` — proc 안에서: 잎이 폴트를 이미 적었다, 실패 상태로 돌아간다."""
    __slots__ = ()


class Join(Node):
    """`join <포인터>;` — proc 안에서 (§res-dup ④): 느린 길이 RAM 으로 풀렸다 — 호스트 포인터를 «빠른 길
    자리» 로 돌려준다 (상태 1).  부른 자리(중간 구멍)가 브래킷을 닫고 본문 A 로 되돌아간다."""
    __slots__ = ("expr",)

    def __init__(self, tok, expr):
        Node.__init__(self, tok)
        self.expr = expr


class Lanes(Node):
    """★`lanes i < N { … }` — 굽는 시점 상수 N 번 몸을 펼친다 (레인 i = 0..N−1, 레인마다 상수).  안의 `return` 은 proc 의 끝
    (언제나), `next;` 는 이 레인의 끝.  장치 proc 의 «폭 w 접근 = 바이트 w 개» 를 몸 안에서 명시적으로 쓰는 자리
    (옛 `bytewise` 속성을 대신한다 — 그 속성은 몸을 바이트 헬퍼로 쓰고 바깥 루프를 숨겨 `return` 의 뜻을 바꿨다)."""
    __slots__ = ("var", "count", "body")

    def __init__(self, tok, var, count, body):
        Node.__init__(self, tok)
        self.var = var
        self.count = count
        self.body = body


class Next(Node):
    """★`next;` — `lanes` 안에서 «이 레인의 끝» 으로."""
    __slots__ = ()


class Return(Node):
    __slots__ = ("expr",)

    def __init__(self, tok, expr):
        Node.__init__(self, tok)
        self.expr = expr


class Place(Node):
    """`place x = …;` — 자리 바인딩.  «써넣기»(`x = v`)와 렉시컬하게 갈린다 (`dst` 는 값이 아니라 자리다)."""
    __slots__ = ("name", "expr")

    def __init__(self, tok, name, expr):
        Node.__init__(self, tok)
        self.name = name
        self.expr = expr


class Is(Node):
    """`k is REG` / `k is not NONE` — 축의 경우 판별.  빌드 상수라 접힌다."""
    __slots__ = ("val", "case", "neg")

    def __init__(self, tok, val, case, neg=False):
        Node.__init__(self, tok)
        self.val = val
        self.case = case
        self.neg = neg


class Index(Node):
    """`GPR<w>[e]` · `HOLE<w>[imm]` — 자원/구멍 접근."""
    __slots__ = ("base", "width", "arg", "seg")

    def __init__(self, tok, base, width, arg, seg=None):
        Node.__init__(self, tok)
        self.base = base           # 'GPR' | 'HOLE' | …
        self.width = width
        self.arg = arg
        # ★★첫째 첨자 — 「세그먼트 : 오프셋」의 앞자리.  게스트 메모리 주소는
        #   언제나 둘이다.  None = 첨자가 하나다.
        self.seg = seg


class StrPlace(Node):
    """`STR<w>[SEG : IDX<a>]` — ★**둘째 자리 종류** (문자열 명령).

    앞의 모든 자리는 ModRM 에서 내려온 피연산자였다.  string 의 주소는 «세그먼트 +
    인덱스 레지스터» 이고 ModRM 이 없다 — 그래서 자리의 «구성» 을 여기 적는다.
    `asize` 는 인덱스를 접는 폭(주소 크기 축)이다."""
    __slots__ = ("width", "seg", "idx", "asize")

    def __init__(self, tok, width, seg, idx, asize):
        Node.__init__(self, tok)
        self.width = width
        self.seg = seg             # 'ES'|'DS'|… (못박힌 이름) 또는 Name(seg_num import)
        self.idx = idx             # 'SI' | 'DI'      (인덱스 레지스터)
        self.asize = asize         # 주소 크기 축의 이름(식)


class IpPlace(Node):
    """`IPVAL<w>` — ★명령 포인터가 «값» 인 자리 (CALL/RET).  첨자가 없다.

    ★읽기와 쓰기가 서로 다른 것을 가리킨다 — 그리고 그게 정확히 CALL 과 RET 이다:
        읽기 — **다음 명령의 주소** (CALL 이 스택에 미는 그것)
        쓰기 — rip 을 그 값으로 **커밋** (RET 이 하는 그것)
      「다음 명령의 주소」는 블록 상대 오프셋이라 배치의 사실이고, 래퍼가 싣는다.
    ★`BRANCH` 와 갈린다: 저기 쓰는 것은 **술어**(둘 중 하나를 고른다), 여기 쓰는
      것은 **주소**다 (고를 것이 없다)."""
    __slots__ = ("width",)

    def __init__(self, tok, width):
        Node.__init__(self, tok)
        self.width = width


class BranchPlace(Node):
    """`BRANCH<w>` — ★**분기의 «결과» 자리** (분기).  첨자가 없다.

    ★자리에 쓰는 값이 «주소» 가 아니라 **술어**다.  참이면 taken, 거짓이면
      폴스루로 rip 이 간다.  두 목적지는 **배치의 사실**이라(블록 상대 오프셋)
      DSL 이 알 수도 없고 알아서도 안 된다 — `inout` 의 `nextd` 와 같은 자리다.
    ★그래서 `cc_fn` 이 그대로 쓰인다: SETcc 는 술어를 «바이트로» 굳히고 Jcc 는
      **rip 으로** 굳힌다.  표는 하나다."""
    __slots__ = ("width",)

    def __init__(self, tok, width):
        Node.__init__(self, tok)
        self.width = width


class FlagsPlace(Node):
    """`FLAGS<w>` — ★**넷째 자리 종류** (PUSHF/POPF).  첨자가 «없다».

    자원이 하나뿐이라 고를 것이 없다 — 그 부재가 곧 사실이다.  ★그리고 이 자리는
    읽기와 쓰기가 **대칭이 아니다**: 읽기는 «이미지» 를 만들고(폭 4 면 VM·RF 를
    지운다), 쓰기는 **필드마다 갱신 규칙**이 다르다(IF 는 IOPL/CPL 이 허락할 때만,
    IOPL 은 CPL0 일 때만, AC·ID 는 폭 4 에서만).  그 비대칭이 이 자리의 정체다."""
    __slots__ = ("width",)

    def __init__(self, tok, width):
        Node.__init__(self, tok)
        self.width = width


class StkPlace(Node):
    """`STK<w>[SS : SP]` — ★**셋째 자리 종류** (스택).

    ★`StrPlace` 와 갈리는 자리가 하나다: **주소 크기 축이 없다.**  string 의
      인덱스는 주소 크기 접두사로 접히므로 «빌드 축» 이지만, 스택은 `SS.D` 로
      접히고 그건 블록 키에 없다 — 매 실행 다시 읽는 **런타임 사실**이다
      (jit.c `jit_helper_push`: "Stack-address size is recomputed each run").
      ∴ 축으로 적을 수 없고, 적지 않는 것이 곧 그 사실의 선언이다.

    ★규율은 **선언이 아니라 유도**된다 — 왼쪽에 나오면 PUSH(선감소, 쓰기가
      성공한 «뒤» SP 커밋), 식 안에 나오면 POP(SP 에서 읽고 커밋, 그다음
      목적지 쓰기).  정본의 커밋 순서가 그대로다.
    ★`STK<w>[SS : BP]` (2026-09-16, LEAVE) — 밑이 BP 인 «스택 폭» 읽기.  주소 접기는
      같은 SS.D 이고 SP 는 안 만진다.  읽기만 있다 (쓰기 폼은 없다)."""
    __slots__ = ("width", "base")

    def __init__(self, tok, width, base="SP"):
        Node.__init__(self, tok)
        self.width = width
        self.base = base


class Token(Node):
    """`token t = elems(<자리>, <요청>);` — ★**해결된 «런»** (S7b).

    자리 하나에 대해 「연속한 원소 몇 개를 지금 해결할 수 있나」를 묻는다.  답은
    **요청보다 짧을 수 있고 그게 계약이다** — 페이지 경계·주소 크기 랩·정렬·
    RAM/MMIO 를 생성자가 소유한다.  ∴ 본문이 「검사한 만큼만 달린다」를 지킬 방법이
    없다(어길 방법이 없다).

    ★① `place` 는 문자열(자리 하나) «또는» 문자열 리스트(튜플 — `elems((dst,src), cx)`,
    자리 여럿을 나란히).  movs/cmps 처럼 두 자리를 한 토큰으로 묶을 때 리스트다."""
    __slots__ = ("name", "place", "want")

    def __init__(self, tok, name, place, want):
        Node.__init__(self, tok)
        self.name = name
        self.place = place
        self.want = want


class ForIn(Node):
    """`for a[, b] in ta[, tb] { … }` — 토큰(들)의 원소를 «나란히» 훑는다.

    ★첨자를 안 준다: 원소 순서가 관측되는 부류(겹치는 MOVS)는 애초에 토큰이
    길게 안 나오므로, 본문이 순서를 «고를» 이유가 없다.
    ★짝 순회는 「두 런을 나란히」가 곧 문법이다 — 길이가 어긋날 수 없다는 것을
    **검사기가** 본다 (뒤엣것이 앞엣것에 «맞춰» 만들어졌어야 한다).
    ★`while <플래그>` (`scan`) — 원소마다 본문을 돌리되 **그 원소 뒤의 플래그**가
    조건을 어기면 거기서 멈춘다 (REPE/REPNE 의 ZF 종료).  멈춘 원소까지가 «실제로 돈 수» 다 —
    `t.count` 가 그 값으로 되쓰인다.  본문은 플래그만 내는 비교(`flags(a - b)`)여야 한다: 벌크
    (`str_tok_scan`)가 원소마다 그 비교를 되풀이하고 마지막 원소의 플래그를 남기는 것이 곧
    원소마다 돈 것과 관측상 같기 때문이다."""
    __slots__ = ("vars", "tokens", "body", "cond")

    def __init__(self, tok, vars_, tokens, body, cond=None):
        Node.__init__(self, tok)
        self.vars = vars_ if isinstance(vars_, list) else [vars_]
        self.tokens = tokens if isinstance(tokens, list) else [tokens]
        self.body = body
        self.cond = cond


class Advance(Node):
    """`advance <자리> by <식>;` — ★자리 자신이 움직인다 (문자열 명령).

    되쓰기가 «아니다»: 되쓰기는 계산의 결과를 자리에 넣는 것이고, 이것은 자리의
    **주소가** 바뀌는 것이다.  둘을 한 문법으로 적으면 백엔드가 구별할 수 없다."""
    __slots__ = ("place", "by")

    def __init__(self, tok, place, by):
        Node.__init__(self, tok)
        self.place = place
        self.by = by


class MonoParam(Node):
    """단일화된 `()` 소괄호 인자 — 이름 + «살아남은 필드» 목록 (2026-09-07).

    ★★`<>` 가 사라진 뒤의 소괄호 인자는 이것뿐이다: 이름과, **그 특수화에서
      실제로 실려 오는 필드들**.  타입 인자도 가드도 없다 — 이미 풀렸다.
    ★그래서 「몸이 무엇을 받아야 하나」의 출처가 여기 하나다."""
    __slots__ = ("name", "fields")

    def __init__(self, tok, name, fields):
        Node.__init__(self, tok)
        self.name = name
        self.fields = fields        # [(필드 이름, 그릇 타입 이름)] — 순서가 선언 순서


class TypeField(Node):
    """레코드 타입의 필드 하나 — `reg: reg_slot if k is REG`.

    ★`guard` 가 None 이면 «언제나 있다».  가드는 빌드 상수만 보므로 특수화가
      정해지는 순간 필드의 유무가 정해진다 — 그래서 개수가 가변이어도 «런타임
      의존» 이 아니다."""
    __slots__ = ("name", "type_name", "type_args", "guard")

    def __init__(self, tok, name, type_name, type_args, guard):
        Node.__init__(self, tok)
        self.name = name
        self.type_name = type_name
        self.type_args = type_args     # [Name|IntLit] — `imm_val<w>` 의 w
        self.guard = guard             # Expr 또는 None


class TypeDecl(Node):
    """`type opnd<k: opnd_kind, w: width> = { … }` — 빌드 인수에 의존하는 레코드.

    ★합(정확히 하나 참)과 곱(0~N 참)이 **한 형식**이다.  다른 것은 가드 몇 개가
      동시에 참이냐뿐이고, 그건 축이 이미 보장한다."""
    __slots__ = ("name", "bparams", "fields", "repr_")

    def __init__(self, tok, name, bparams, fields, repr_=None):
        Node.__init__(self, tok)
        self.name = name
        self.bparams = bparams
        self.fields = fields       # 레코드면 [TypeField], newtype 이면 None
        # ★newtype 의 «표현» — (frag?, 폭식 or None).  이름은 여전히 제 정체를
        #   진다 (구조적 별칭이 아니다): `reg_slot` 은 `int` 와 «다른 타입» 이고,
        #   그래서 「어디에 꽂힐 수 있나」가 살아 있다.
        self.repr_ = repr_


class ConstDecl(Node):
    """`const CF = 0x001;` — 이름 있는 빌드 상수."""
    __slots__ = ("name", "value")

    def __init__(self, tok, name, value):
        Node.__init__(self, tok)
        self.name = name
        self.value = value


class PlaceDecl(Node):
    """`place GPR<w>[reg_slot];` — «자원 하나» 의 선언.

    ★전에는 이 사실들이 `check.py` 의 `make_place` 안에 갈래로 박혀 있었다:
      어느 첨자 타입을 받나(`IDX_TYPE`) · 쓸 수 있나 · 폴트가 나나 · 폭이
      고정인가.  그중 **폴트 여부는 순서 계약을 낳는다** — 읽는 사람이 볼 수
      있어야 한다."""
    __slots__ = ("name", "wfix", "idx", "attrs", "segidx")

    def __init__(self, tok, name, wfix, idx, attrs, segidx=None):
        Node.__init__(self, tok)
        self.name = name
        self.wfix = wfix       # None = 폭 인수를 받는다 · 정수 = 그 폭으로 굳었다
        self.idx = idx         # 첨자 타입 이름 (None = 첨자가 없다)
        # ★★두-부분 첨자의 «앞» 타입 — `place MEM<w>[seg_num : offset]` (주소 = 세그먼트 : 오프셋).
        #   None 이면 첨자가 하나다.  뒤 칸은 `idx` 그대로라 기존 코드가 안 바뀐다.
        self.segidx = segidx
        self.attrs = attrs     # {"faulting","readonly","volatile"} 의 부분집합


class Param(Node):
    __slots__ = ("name", "type_name", "type_arg", "type_args", "binding", "subset", "proc")

    def __init__(self, tok, name, type_name, type_arg, binding, subset=None,
                 type_args=None):
        Node.__init__(self, tok)
        self.name = name
        self.type_name = type_name     # 'width' | 'alu_fn' | 'opnd_kind' | …
        self.type_arg = type_arg       # `place<w>` 의 w 등 — ★첫 인자 (호환)
        # ★인자 «전부».  레코드 타입은 빌드 인수 둘 이상에 의존한다 (`opnd<k,w>`).
        self.type_args = type_args if type_args is not None else (
            [type_arg] if type_arg is not None else [])
        self.binding = binding         # 'build' (<…>) | 'value' ((…))
        # ★§proc — proc 의 축 파라미터.  폭 축이 6·8(먼 포인터·m64)까지 받는다 — proc 은 호스트 인코딩을
        #   폭으로 안 내고(잎으로 접는다) 자리 레인 몸은 낸다 (WIDTHS 1·2·4 의 이유).  파서가 proc 의 bparams 에 찍는다.
        self.proc = False
        self.subset = subset           # `opnd_kind{REG|MEM}` 의 경우 목록 — 없는 특수화를 축의 부재로 말한다


class FamilyMember(Node):
    """★멤버는 «자리» 를 받는 본문이다 (값 식이 아니다).

    「목적지를 읽는가」·「되쓰는가」가 **본문에서 유도**된다 — 왼쪽에 나오면 쓰기,
    식 안에 나오면 읽기.  그래서 속성 선언이 없다."""
    __slots__ = ("name", "body")

    def __init__(self, tok, name, body):
        Node.__init__(self, tok)
        self.name = name
        self.body = body               # [문]


class ExprStmt(Node):
    """`flags(d - s);` — 값이 아니라 «효과» 가 본체인 식."""
    __slots__ = ("expr",)

    def __init__(self, tok, expr):
        Node.__init__(self, tok)
        self.expr = expr


class Family(Node):
    __slots__ = ("name", "formals", "members")

    def __init__(self, tok, name, formals, members):
        Node.__init__(self, tok)
        self.name = name
        self.formals = formals     # 멤버 `value` 식이 쓰는 인수 이름 (순서가 계약)
        self.members = members


class PlaceProc(Node):
    # ★자리 레인 proc 의 몸 — 역할 인자(arg · mem · reg · farptr · sreg · seg · nextip)나 `place` 를 쓰는 proc 을 파서가 이
    #   꼴로 편다: 역할 인자마다 자리 하나를 몸 머리에 세우고, 이름은 proc 이름에서 `_p` 를 뗀 것.
    # ★`bind` 는 **치환체에만** 선다 (`Mono.place_proc`) — 「어느 `<>` 값으로 찍혔나」.  파싱된 원본에는 없고, 자식
    #   노드가 아니라 사전이라 일반 순회기는 지나친다.  치환체를 받은 쪽이 축 판별을 다시 물을 수 있어야 해서 여기 산다.
    __slots__ = ("name", "params", "body", "bind")

    def __init__(self, tok, name, params, body):
        Node.__init__(self, tok)
        self.name = name
        self.params = params
        self.body = body


class Program(Node):
    __slots__ = ("families", "place_procs", "axes", "fns", "types", "includes",
             "places", "consts", "carriers", "procs", "leaves")

    def __init__(self, tok, families, place_procs, axes=None, fns=None, types=None,
                 includes=None, places=None, consts=None):
        Node.__init__(self, tok)
        self.families = families
        self.place_procs = place_procs   # [PlaceProc] — 자리 레인 proc 의 몸 (`Proc.opop` 이 가리킨다)
        self.axes = axes or []
        self.fns = fns or []
        self.types = types or []
        self.includes = includes or []   # [(경로, 토큰)] — 드라이버가 «AST 로» 합친다
        self.places = places or []       # [PlaceDecl] — 자원의 선언
        self.consts = consts or []       # [ConstDecl] — 이름 있는 빌드 상수
        # ★런타임 «그릇» 대응표 — 파서가 채운다.  언어의 타입이 아니라
        #   컴파일러가 조립기와 통신하려고 쓰는 정보다 (구멍 = 레시피 + 재료).
        self.carriers = []               # [CarrierDecl]
        self.procs = []                  # [Proc]  — §proc
        self.leaves = []                 # [Leaf]  — §proc 의 C 잎 선언




# ── ★(가) 결정의 «인식기» ────────────────────────────────────────────────────
#
# ★`offset` 은 **불투명 타입**이다.  판정은 **「불투명 값을 `int` 자리에 두는가」** —
#   그 «놓임» 이 곧 구멍이다.

def opaque_types(prog):
    """불투명 타입의 이름들 — `type offset;` 처럼 `=` 가 «없는» 선언."""
    return set(t.name for t in getattr(prog, "types", [])
               if getattr(t, "repr_", None) and t.repr_[0] == "opaque")


def opaque_int_fn(prog, f):
    """`f` 가 「불투명 값을 `int` 자리에 두는」 fn 이면 참.

    ★조건 둘: ①`int` 를 낸다고 «선언» 했다 ②본문이 `return <인수>.<필드>` 이고
      그 필드의 «선언 타입» 이 불투명하다.  ②를 필드의 선언에서 읽으므로 값의
      흐름을 쫓지 않는다 — 검사기가 이미 타입을 봤고, 여기 필요한 것은 「이
      호출을 어떤 모양으로 내리나」뿐이다."""
    # ★`val` 도 온다 (2026-09-07) — 「런타임 값을 내는 코드」인데 그 코드가
    #   **불투명**한 경우가 바로 이 부류다.  옛 표기(`-> int`)도 당분간 받는다.
    if f is None or getattr(f, "ret", None) not in ("int", "val"):
        return False
    opq = opaque_types(prog)
    if not opq:
        return False
    recs = dict((t.name, t) for t in getattr(prog, "types", [])
                if getattr(t, "fields", None))
    ptype = dict((p.name, p.type_name) for p in getattr(f, "vparams", []) or [])
    body = getattr(getattr(f, "body", None), "stmts", []) or []
    for st in body:
        if not isinstance(st, Return) or not isinstance(st.expr, Field):
            continue
        b = st.expr.base
        if not isinstance(b, Name):
            continue
        rec = recs.get(ptype.get(b.id))
        if rec is None:
            continue
        for fl in rec.fields:
            if fl.name == st.expr.name and fl.type_name in opq:
                return True
    return False


class CarrierField(Node):
    """그릇 레코드의 필드 하나 — `base: reg_slot? = 0xFF`.

    ★`opt` 는 「없을 수 있다」이고, 그때 **센티넬을 반드시 적는다**(`none_val`).
      「없음을 어떤 값으로 적나」가 손으로 아는 규약이면 그게 이 리포가 반복해
      물린 부류다 — 표기에 세워 두면 빠뜨릴 자리가 없다.
    ★`?` 가 «없는» 필드는 부재가 표현의 문제가 아니라 **의미론**이다: `disp`·
      `shift` 는 0 이 곧 「없음」이다."""
    __slots__ = ("name", "type_name", "opt", "none_val")

    def __init__(self, tok, name, type_name, opt, none_val=None):
        Node.__init__(self, tok)
        self.name = name
        self.type_name = type_name
        self.opt = opt
        self.none_val = none_val


class CarrierDecl(Node):
    """`carrier reg_slot = u8;` · `carrier offset = { … };` — ★런타임 «그릇».

    「이 타입이 C 쪽에 무엇으로 실려 오나」를 **한 곳에** 적는다 (`dsl_sigvocab.inc`).

    ★언어 본문은 이 표를 **안 본다**."""
    __slots__ = ("name", "prim", "fields")

    def __init__(self, tok, name, prim, fields=None):
        Node.__init__(self, tok)
        self.name = name
        self.prim = prim       # 'u8'|'u16'|'u32'|'i32'|'bool' — 수 하나면 이것
        self.fields = fields   # [CarrierField] — 복합이면 이것 (prim 은 None)



# ── ★★이름 치환 — family 대입이 쓰는 «유일한» 기구 (2026-09-07) ──────────────
#
# `f(dst, src)` 의 멤버 본문(`d = s`)을 proc 몸에 펴려면 형식 인자를 실제 자리
# 이름으로 바꿔야 한다.  레인마다 그 규칙을 따로 적지 않도록 대입은 레인 «앞» 에서
# 한다 — 그 앞단이 쓰는 기구가 이것이다.
# ★★**구조적**이다 — 노드 종류를 하나씩 적지 않는다.  `__slots__` 를 훑어 노드와
#   노드 리스트만 따라 내려가므로 「새 노드 종류를 빠뜨렸다」가 **표현 불가능**하다.
#   (사례별로 적으면 그게 조용히 틀리는 자리다.)
def _slots_of(cls):
    out = []
    for c in reversed(cls.__mro__):
        out += list(getattr(c, "__slots__", ()))
    return out


def subst_member(body, mapping):
    """family 멤버 본문 → 개명된 사본.  ★대입의 **유일한 기구**다 (두 레인 + mono 가 이걸 부른다).
    맨 위 `Assign` 에 `member=True` 를 찍는다 — calc 레인이 「이 산술은 플래그를 낸다」를 안다."""
    out = subst_names(body, mapping)
    for st in out:
        if isinstance(st, Assign):
            st.member = True
    return out


def subst_names(node, mapping):
    """`node` 를 복제하면서 `Name` 의 이름만 `mapping` 으로 바꾼다.

    ★원본을 안 건드린다 — 같은 멤버 본문이 특수화마다 여러 번 펴지기 때문이다."""
    if isinstance(node, list):
        return [subst_names(x, mapping) for x in node]
    if not isinstance(node, Node):
        return node                       # 토큰·수·문자열 따위는 그대로
    new = object.__new__(type(node))
    for s in _slots_of(type(node)):
        v = getattr(node, s, None)
        if s == "id" and isinstance(node, Name) and isinstance(v, str):
            v = mapping.get(v, v)
        else:
            v = subst_names(v, mapping)
        setattr(new, s, v)
    return new
