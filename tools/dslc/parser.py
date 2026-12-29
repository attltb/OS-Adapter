"""dslc 파서.

`.dsl` 이 쓰는 문법만 받는다.  `layout`/`view`/`probe`/`loop`/`interruptible`/
`unmodeled` 은 아직 쓰는 곳이 없어 없다 — 다만 그 «키워드가 아직 없다» 는
사실이 에러 메시지로 보이게 한다(조용히 식별자로 먹히면 안 된다).

`commit` 과 `raise` 는 검사기의 규칙 ②③ 이 그것들에 대한 것이라, 문법이 없으면
규칙을 «시험할» 수가 없어서 둔다.
"""

from .lexer import lex, Tok, DslError
from . import dslast as A

# 아직 없는 어휘 — 조용히 식별자로 먹히지 않게 이름으로 거부한다.
DEFERRED = {
    "layout": "layout (비트필드 레코드 — 아직 쓰는 곳이 없다)",
    "view": "view (필드 접근 전제 — 아직 쓰는 곳이 없다)",
    "probe": "probe 토큰 («이미 검사됨» 을 타입으로 — 아직 쓰는 곳이 없다)",
    "loop": "루프 (아직 쓰는 곳이 없다)",
    "interruptible": "양보 지점 (아직 쓰는 곳이 없다)",
    "for": "루프 (아직 쓰는 곳이 없다)",
    "switch": "switch (아직 쓰는 곳이 없다)",
}

FLAG_NAMES = ("CF", "PF", "AF", "ZF", "SF", "OF", "DF", "IF", "TF", "NT", "AC", "ID")


class Parser:
    def __init__(self, toks):
        self.t = toks
        self.i = 0

    # ── 토큰 조작 ────────────────────────────────────────────────────────
    def peek(self, k=0):
        return self.t[min(self.i + k, len(self.t) - 1)]

    def at(self, kind, text=None):
        tk = self.peek()
        return tk.kind == kind and (text is None or tk.text == text)

    def atp(self, text):
        return self.at("punct", text)

    def atkw(self, text):
        return self.at("kw", text)

    def atword(self, text):
        """★문맥 키워드 — 식별자이지만 **이 자리에서는** 연산자로 읽는다.
        `and`/`or` 는 x86 니모닉이라 키워드로 못 만든다 (family 멤버 이름)."""
        return self.at("ident", text)

    def next(self):
        tk = self.t[self.i]
        if tk.kind != "eof":
            self.i += 1
        return tk

    def eat(self, kind, text=None):
        # `rm<w>>` — 타입 인수 닫는 `>` 둘이 `>>` 로 렉싱된다.  C++ 이 오래 앓은
        # 자리라 여기서 한 번에 쪼갠다 (문법이 아니라 렉싱의 사고다).
        if text == ">" and self.atp(">>"):
            tk = self.peek()
            self.t[self.i] = Tok("punct", ">", tk.line, tk.col + 1, tk.src)
            return Tok("punct", ">", tk.line, tk.col, tk.src)
        if not self.at(kind, text):
            got = self.peek()
            raise DslError("%s 를 기대했는데 %r 이(가) 왔다" % (text or kind, got.text or "EOF"), got)
        return self.next()

    def ident(self):
        tk = self.peek()
        if tk.kind == "ident":
            if tk.text in DEFERRED:
                raise DslError("아직 구현되지 않은 어휘 `%s` — %s" % (tk.text, DEFERRED[tk.text]), tk)
            return self.next()
        raise DslError("이름을 기대했는데 %r 이(가) 왔다" % (tk.text or "EOF"), tk)

    # ── 진입점 ───────────────────────────────────────────────────────────
    def program(self):
        head = self.peek()
        fams, pps, axes, fns, tys = [], [], [], [], []
        cars = []                      # ★런타임 그릇 대응표
        procs, leaves = [], []         # ★§proc
        incs, plcs, cns = [], [], []
        while not self.at("eof"):
            if self.atkw("include"):
                incs.append(self.include_())
            elif self.atkw("const"):
                cns.append(self.const_decl())
            elif self.atkw("place"):
                plcs.append(self.place_decl())
            elif self.atkw("type"):
                tys.append(self.type_decl())
            elif self.atkw("carrier"):
                cars.append(self.carrier_decl())
            elif self.atkw("family"):
                fams.append(self.family())
            elif self.atkw("axis"):
                axes.append(self.axis())
            elif self.atkw("fn"):
                fns.append(self.fn())
            elif self.atkw("proc"):
                pr_ = self.proc()
                (pps if isinstance(pr_, A.PlaceProc) else procs).append(pr_)   # 자리 레인 proc 은 몸(PlaceProc)으로
            elif self.atkw("leaf"):
                leaves.append(self.leaf())
            else:
                tk = self.peek()
                raise DslError("최상위에는 `axis`/`type`/`carrier`/`family`/`fn`/`proc`/`leaf` 만 온다 (%r)"
                               % (tk.text or "EOF"), tk)
        prog = A.Program(head, fams, pps, axes, fns, tys, incs, plcs, cns)
        prog.carriers = cars
        prog.procs, prog.leaves = procs, leaves
        return prog

    # ── §proc — `proc name<축>(값 인자) [-> 타입] { … }` (DESIGN-PROC §1) ──────────
    def proc(self):
        tk = self.eat("kw", "proc")
        name = self.ident().text
        bparams, vparams = [], []
        if self.atp("<"):
            self.next()
            bparams = self.params(">", "build")
            self.eat("punct", ">")
        for p in bparams:
            p.proc = True              # 폭 축 6·8 허용 (check.axis_values)
        self.eat("punct", "(")
        vparams = self.params(")", "value")
        self.eat("punct", ")")
        ret = self.ret_type()
        # 속성 — `direct` (§dev-direct: 셸 없이 자리가 부른다) · `device` (§17: 장치 proc — 게스트 상태를 안 만진다) ·
        #   ★`bytewise` 는 없어졌다 (2026-10-04) — 몸은 폭 w 접근 전체를 쓰고 바이트 반복은 `lanes i < w { … }` 로.
        direct = device = opcall = flagsafe = False
        while (self.atkw("direct") or self.atword("device") or self.atword("bytewise") or self.atword("opcall") or self.atword("flagsafe")):
            a_ = self.next().text
            if a_ == "direct": direct = True
            elif a_ == "device": device = True
            elif a_ == "opcall": opcall = True
            elif a_ == "flagsafe": flagsafe = True
            else:
                raise DslError("proc `%s`: `bytewise` 는 없어졌다 — 몸이 폭 w 접근 전체를 서술하고, 바이트 반복은 몸 안의 "
                               "`lanes i < w { … }` 로 쓴다 (`return` 은 언제나 proc 의 끝 · 레인 끝은 `next;`)" % name, tk)
        if device and direct:
            raise DslError("proc `%s`: `device` 와 `direct` 는 함께 못 쓴다" % name, tk)
        if opcall and (device or direct):
            raise DslError("proc `%s`: `opcall` 은 `device`·`direct` 와 함께 못 쓴다" % name, tk)
        body = self.block()
        if any(p.type_name not in self.PRIMS_CARRIER for p in vparams) or any(isinstance(st, A.Place) for st in body.stmts):
            if not opcall or direct or device or flagsafe or ret != "u64":
                raise DslError("proc `%s`: 역할 인자·자리를 쓰는 proc 은 `-> u64 opcall` 이다" % name, tk)
            return self.place_proc(tk, name, bparams, vparams, body)
        pr = A.Proc(tk, name, bparams, vparams, ret, body)
        pr.direct = direct
        pr.device = device
        pr.opcall = opcall
        pr.flagsafe = flagsafe
        if flagsafe and not opcall:
            raise DslError("proc `%s`: `flagsafe` 는 `opcall` proc 에만 (부르는 쪽이 머리의 플래그 병합을 빼는 근거)" % name, tk)
        return pr

    # ── 자리 레인 proc — `proc 이름_p<축>(역할 인자) -> u64 opcall { 몸 }` (역할 인자나 `place` 를 쓰는 proc) ─────────
    #   몸을 자리 렌더러(calc)로 내리는 opcall proc.  셸과의 규약은 인자의 «역할» 이 적는다:
    #     arg<N, w>  — 값 인자 칸 parg N (즉치 · N = 인자 순번)      mem<w>     — 메모리 열쇠 (셸이 EA 오프셋 · 세그먼트는 굽기 열쇠)
    #     reg<w>     — 레지스터 (쓰기 = 결과 칸 · mem 과 함께면 번호 열쇠) farptr<w>  — 먼 포인터 메모리 열쇠
    #     sreg<2>    — 세그먼트 레지스터 굽기 열쇠                       seg        — 세그먼트 굽기 열쇠 (몸이 이름으로 쓴다)
    #     nextip<w>  — `IPVAL<w>`: 읽으면 다음 명령 주소 (parg 2) · 쓰면 새 rip (결과)
    #   내부 표현은 몸 `PlaceProc` 하나 (`driver._opproc_decls` 가 proc 을 등록한다) — 역할 인자마다 자리 하나를 몸 머리에 세운다.
    ROLE_KIND = {"arg": "IMM", "mem": "MEM", "reg": "REG"}
    ROLES = ("arg", "mem", "reg", "farptr", "sreg", "seg", "nextip")

    def place_proc(self, tk, name, bparams, vparams, body):
        if not name.endswith("_p"):
            raise DslError("proc `%s`: 자리 레인 proc 의 이름은 `_p` 로 끝난다" % name, tk)
        for p in bparams:
            p.proc = False
        kaxes, tparams, places, n = {}, [], [], 0
        for p in vparams:
            role, ta = p.type_name, list(p.type_args)
            if role == "nextip":
                places.append(A.Place(p.tok, p.name, A.IpPlace(p.tok, ta[0])))
                continue
            on = A.Name(p.tok, "o%d" % n)
            if role in self.ROLE_KIND:
                if role == "arg":
                    if len(ta) != 2 or not isinstance(ta[0], A.IntLit) or ta[0].val != n:
                        raise DslError("proc `%s`: `%s: arg<N, w>` 의 N 은 인자 순번 %d 이다" % (name, p.name, n), p.tok)
                    ta = ta[1:]
                kd = self.ROLE_KIND[role]
                if kd not in kaxes:
                    kaxes[kd] = A.Param(p.tok, "k_" + kd.lower(), "opnd_kind", None, "build", [kd])
                ka = A.Name(p.tok, kaxes[kd].name)
                tparams.append(A.Param(p.tok, on.id, "opnd", ka, "translate", None, type_args=[ka] + ta))
                places.append(A.Place(p.tok, p.name, A.Call(p.tok, A.Name(p.tok, "operand"), [on], [ka] + ta)))
            elif role == "farptr":
                tparams.append(A.Param(p.tok, on.id, "farptr_h", ta[0], "translate", None, type_args=ta))
                places.append(A.Place(p.tok, p.name, A.Call(p.tok, A.Name(p.tok, "farptr"), [on], ta)))
            elif role == "sreg":
                tparams.append(A.Param(p.tok, on.id, "sreg_h", ta[0], "translate", None, type_args=ta))
                places.append(A.Place(p.tok, p.name, A.Call(p.tok, A.Name(p.tok, "sreg"), [on], ta)))
            elif role == "seg":
                tparams.append(A.Param(p.tok, p.name, "seg_num", None, "translate", None))
            elif role not in self.ROLES and role not in self.PRIMS_CARRIER:
                p.binding = "translate"                   # 피연산자 그대로 (`o0: opnd<k, w>` — 역할 인자가 이것의 줄임이다)
                tparams.append(p)
            else:
                raise DslError("proc `%s`: 인자 `%s` 의 역할 `%s` 를 모른다 (arg · mem · reg · farptr · sreg · seg · nextip · 피연산자 타입)"
                               % (name, p.name, role), p.tok)
            n += 1
        return A.PlaceProc(tk, name[:-2], list(bparams) + list(kaxes.values()) + tparams, A.Block(body.tok, places + body.stmts))

    # ── §proc — `leaf name(인자) [-> 타입] nofile;` — C 잎의 선언 ──────────────────
    def leaf(self):
        tk = self.eat("kw", "leaf")
        name = self.ident().text
        self.eat("punct", "(")
        vparams = self.params(")", "value")
        self.eat("punct", ")")
        ret = self.ret_type()
        nofile = False; filec = False; devc = False
        if self.atkw("nofile"):
            self.next(); nofile = True
        elif self.atword("file"):
            # ★§op-proc (DESIGN-PROC §16 ③) — «파일 계약» 잎: 레지스터 파일을 읽고 쓴다.  proc 은 부팅에 한 벌이라
            #   괄호(집 → 파일 · call · 파일 → 집)를 몸에 편다 — 비용은 그 갈래를 탈 때만.
            self.next(); filec = True
        elif self.atword("device"):
            # ★§17 — «장치 잎»: 평범한 SysV C 함수 (vcpu 인자 없음 — 인자가 그대로 RDI RSI …).  `device` proc 만 부른다.
            self.next(); devc = True
        self.eat("punct", ";")
        if not (nofile or filec or devc):
            raise DslError("`leaf %s` — 계약이 없다.  `nofile`(레지스터 파일을 안 읽는다) · `file`(괄호째 부른다) ·"
                           " `device`(장치 C 함수) 중 하나를 적어라 (거절 > 침묵)" % name, tk)
        lf = A.Leaf(tk, name, vparams, ret, nofile)
        lf.filec = filec
        lf.devc = devc
        return lf

    def ret_type(self):
        if self.atp("-") and self.peek(1).text == ">":
            self.next(); self.next()
            rt = self.peek()
            if rt.kind not in ("ident", "kw"):
                raise DslError("반환 타입 이름이 없다", rt)
            self.next()
            return rt.text
        return None

    # ── const — 이름 있는 빌드 상수 ──────────────────────────────────────
    #
    # ★플래그 비트처럼 «표» 가 되는 것을 컴파일러 안에 두지 않는다.  소스가
    #   말하면 그 표가 언어의 일부이고, 늘어날 때 한 곳만 고친다.
    def const_decl(self):
        tk = self.eat("kw", "const")
        name = self.ident().text
        self.eat("punct", "=")
        if not self.at("int"):
            raise DslError("`const` 의 값은 정수 리터럴이다", self.peek())
        v = int(self.next().text, 0)
        self.eat("punct", ";")
        return A.ConstDecl(tk, name, v)

    # ── place — «자원» 의 선언 ────────────────────────────────────
    #
    # ★`place GPR<w>[reg_slot];` — 폭 인수를 받고 `reg_slot` 으로 첨자한다.
    #   `<2>` 면 폭이 그 값으로 «굳었다» (세그먼트 선택자는 언제나 16비트다).
    # ★속성: `faulting`(만지면 폴트 가능) · `readonly`(쓸 수 없다) ·
    #   `volatile`(접근 자체가 부수효과 — 병합 금지).  적지 않으면 아니다.
    def place_decl(self):
        tk = self.eat("kw", "place")
        name = self.ident().text
        wfix = None
        if self.atp("<"):
            self.next()
            if self.at("int"):
                wfix = int(self.next().text, 0)
            else:
                self.ident()          # 폭 «인수» 를 받는다는 표시 (이름은 안 쓴다)
            self.eat("punct", ">")
        idx = None
        segidx = None
        if self.atp("["):
            self.next()
            idx = self.ident().text
            if self.atp("<"):         # `imm_val<w>` — 폭이 딸린 첨자 타입
                self.next(); self.ident(); self.eat("punct", ">")
            # ★★두-부분 첨자 — `[seg_num : offset]` (`offset` 은 불투명 식별자).  게스트 메모리는
            #   주소가 «세그먼트 : 오프셋» 이다.  앞자리를 `segidx` 로 옮기고
            #   `idx` 는 **뒤 칸**을 계속 가리킨다 — 읽는 쪽이 안 바뀐다.
            if self.atp(":"):
                self.next()
                segidx, idx = idx, self.ident().text
                if self.atp("<"):
                    self.next(); self.ident(); self.eat("punct", ">")
            self.eat("punct", "]")
        attrs = set()
        while self.at("ident") and self.peek().text in (
                "faulting", "readonly", "volatile"):
            attrs.add(self.next().text)
        self.eat("punct", ";")
        return A.PlaceDecl(tk, name, wfix, idx, attrs, segidx)

    # ── include — 헤더의 «선언» 을 끌어온다 ──────────────────────────────
    #
    # ★★문자열 붙이기가 «아니다» — 포함된 파일을 따로 파싱해 AST 를 합친다.
    #   그래야 에러가 제 파일·줄을 가리킨다.  (`operand` 가 18 파일에 사본으로
    #   있던 것이 이 문법이 없어서였다.)
    # ★자리 레인 proc 은 헤더에 못 온다: 헤더는 «어휘» 이지 명령이 아니다.  그 경계를
    #   문법이 아니라 드라이버가 본다 (`driver.py`).
    def include_(self):
        tk = self.eat("kw", "include")
        if not self.at("str"):
            raise DslError("`include` 뒤에는 경로 문자열이 온다 "
                           "(`include \"prelude.dsl\";`)", self.peek())
        path = self.next().text
        self.eat("punct", ";")
        return (path, tk)

    # ── carrier — ★런타임 «그릇» 대응표 ──────────────────────────
    #
    #   `carrier reg_slot = u8;`
    #   `carrier offset = { base: reg_slot?, index: reg_slot?, … };`
    #
    # ★표기를 `type` 과 «나눈» 이유: 이것은 언어의 타입이 아니라 **컴파일러가
    #   조립기와 통신하려고 쓰는 정보**다 (구멍 = 레시피 + 재료).  같은 낱말로 적으면 그 층이
    #   흐려지고, DSL 본문이 그릇을 말할 수 있는 것처럼 보인다.
    PRIMS_CARRIER = ("u8", "u16", "u32", "u64", "i8", "i16", "i32", "i64", "bool")

    def carrier_decl(self):
        tk = self.eat("kw", "carrier")
        name = self.ident().text
        self.eat("punct", "=")
        if not self.atp("{"):
            pt = self.ident()
            if pt.text not in self.PRIMS_CARRIER:
                raise DslError("그릇의 표현이 아니다: %s — %s 중 하나여야 한다"
                               % (pt.text, "/".join(self.PRIMS_CARRIER)), pt)
            self.eat("punct", ";")
            return A.CarrierDecl(tk, name, pt.text)
        self.eat("punct", "{")
        fs = []
        while not self.atp("}"):
            ftk = self.ident()
            self.eat("punct", ":")
            ty = self.ident().text
            opt = False
            nval = None
            if self.atp("?"):
                self.next(); opt = True
                # ★센티넬을 «여기» 적는다 — 「없음이 어떤 값인가」가 손으로 아는
                #   규약이면 빠뜨려도 조용하다.
                if not self.atp("="):
                    raise DslError("`%s: %s?` — 센티넬을 적어야 한다 "
                                   "(`= 0xFF`).  「없음」을 어떤 값으로 나르는지가 "
                                   "표기에 서 있어야 한다" % (ftk.text, ty), ftk)
                self.next()
                if not self.at("int"):
                    raise DslError("센티넬은 수다", self.peek())
                nval = int(self.next().text, 0)
            elif self.atp("="):
                raise DslError("`?` 없는 필드에 센티넬을 적었다 — 부재가 없으면 "
                               "「없음 값」도 없다", self.peek())
            fs.append(A.CarrierField(ftk, ftk.text, ty, opt, nval))
            if self.atp(","):
                self.next(); continue
            break
        self.eat("punct", "}")
        self.eat("punct", ";")
        if not fs:
            raise DslError("빈 그릇 — 필드가 없으면 적을 이유가 없다", tk)
        return A.CarrierDecl(tk, name, None, fs)

    # ── type — 빌드 인수에 의존하는 «레코드» (구멍의 시그니처) ────────────
    def type_decl(self):
        tk = self.eat("kw", "type")
        name = self.ident().text
        bparams = []
        if self.atp("<"):
            self.next()
            bparams = self.params(">", "build")
            self.eat("punct", ">")
        # ★★불투명 타입 — `=` 가 «없다».  「안을 안 본다」가 곧 그 선언이다:
        #   DSL 은 값을 들여다보지도, 그 값으로 분기하지도 않고 **인자로 넘기기만**
        #   한다.  `offset` 이 그것이다 — 재료(base·index·disp)를 보는 것은 번역기다.
        if self.atp(";"):
            self.next()
            return A.TypeDecl(tk, name, bparams, None, ("opaque", None))
        self.eat("punct", "=")
        if not self.atp("{"):
            # ★★newtype — 「이것은 무엇으로 만들어졌나」.  이름은 여전히 제 정체를
            #   지므로 능력이 안 샌다 — 구조적 별칭이 아니라 newtype 이다.
            frag = False
            if self.atp("-") and self.peek(1).text == ">":
                self.next(); self.next(); frag = True
            base = self.ident()
            if base.text != "int":
                raise DslError("newtype 의 표현은 `int` 뿐이다 (`int` · `int<w>` · "
                               "`->int`) — 폭 없는 `int` 는 «링커가 채우는 수»", base)
            wexp = None
            if self.atp("<"):
                self.next()
                wexp = (A.IntLit(self.peek(), int(self.next().text, 0))
                        if self.at("int") else A.Name(self.peek(), self.next().text))
                self.eat("punct", ">")
            self.eat("punct", ";")
            return A.TypeDecl(tk, name, bparams, None, (frag, wexp))
        self.eat("punct", "{")
        fields = []
        while not self.atp("}"):
            ftk = self.ident()
            self.eat("punct", ":")
            tname = self.ident().text
            targs = self.type_args()
            guard = None
            if self.atkw("if"):
                self.next()
                guard = self.expr()
            fields.append(A.TypeField(ftk, ftk.text, tname, targs, guard))
            if self.atp(","):
                self.next()
                continue
            break
        self.eat("punct", "}")
        if not fields:
            raise DslError("빈 레코드 타입 — 구멍이 하나도 없으면 타입을 둘 이유가 없다",
                           tk)
        return A.TypeDecl(tk, name, bparams, fields)

    def type_args(self):
        """`<a, b, …>` — ★인자가 «여럿» 일 수 있다 (`opnd<k, w>`).  전에는 하나뿐이라
        빌드 인수 둘에 의존하는 타입을 아예 못 적었다."""
        out = []
        if not self.atp("<"):
            return out
        self.next()
        while True:
            if self.at("int"):
                out.append(A.IntLit(self.peek(), int(self.next().text, 0)))
            else:
                n = self.ident()
                out.append(A.Name(n, n.text))
            if self.atp(","):
                self.next(); continue
            break
        self.eat("punct", ">")
        return out

    # ── axis — 의존 축 (경우가 페이로드를 딸 수 있다) ─────────────────────────────────────────────
    def axis(self):
        tk = self.eat("kw", "axis")
        name = self.ident().text
        self.eat("punct", "{")
        cases = []
        while True:
            ctk = self.ident()
            fields = []
            if self.atp("("):
                self.next()
                while True:
                    fn_ = self.ident().text
                    self.eat("punct", ":")
                    ft = self.ident().text
                    fields.append((fn_, ft))
                    if self.atp(","):
                        self.next(); continue
                    break
                self.eat("punct", ")")
            cases.append(A.AxisCase(ctk, ctk.text, fields))
            if self.atp("|"):
                self.next(); continue
            break
        self.eat("punct", "}")
        return A.Axis(tk, name, cases)

    # ── fn — 빌드 축 <…> + 보통 인수 (…) + 반환 타입 ────────────────────
    def fn(self):
        tk = self.eat("kw", "fn")
        name = self.ident().text
        bparams, vparams = [], []
        if self.atp("<"):
            self.next()
            bparams = self.params(">", "build")
            self.eat("punct", ">")
        if self.atp("("):
            self.next()
            vparams = self.params(")", "value")
            self.eat("punct", ")")
        ret, ret_arg = None, None
        if self.atp("-") and self.peek(1).text == ">":
            self.next(); self.next()
            rt = self.peek()          # `place` 는 키워드이기도 하다 (자리 타입)
            if rt.kind not in ("ident", "kw"):
                raise DslError("반환 타입 이름이 없다", rt)
            self.next()
            ret = rt.text
            if self.atp("<"):
                self.next()
                n = self.ident()
                ret_arg = A.Name(n, n.text)
                self.eat("punct", ">")
        return A.Fn(tk, name, bparams, vparams, ret, ret_arg,
                    self.block())

    # ── family ───────────────────────────────────────────────────────────
    def family(self):
        tk = self.eat("kw", "family")
        name = self.ident().text
        # ★인수 이름을 family 가 «한 번» 선언한다.  멤버마다 다시 적으면 그게
        #   같은 규칙의 사본이 생기고(이 DSL 이 없애려는 것), 순서가 곧 호출 인수의 순서 계약이다.
        self.eat("punct", "(")
        formals = []
        if not self.atp(")"):
            while True:
                formals.append(self.ident().text)
                if self.atp(","):
                    self.next()
                    continue
                break
        self.eat("punct", ")")
        self.eat("punct", "{")
        members = []
        while not self.atp("}"):
            members.append(self.family_member())
        self.eat("punct", "}")
        return A.Family(tk, name, formals, members)

    def family_member(self):
        mtk = self.ident()
        return A.FamilyMember(mtk, mtk.text, self.block().stmts)

    def params(self, close, binding):
        out = []
        if self.atp(close):
            return out
        while True:
            # ★★`_` — 「이 피연산자는 «있지만» 이 proc 은 안 만진다」.  번호가 성긴
            #   명령이 있다 (`IN AL, DX` 는 lop 1 만 쓴다).  구멍이 시그니처에
            #   서면 번호는 «위치» 인데, 빈 자리를 못 적으면 그 불변이 깨진다.
            if binding == "translate" and self.at("ident") and self.peek().text == "_":
                utk = self.next()
                out.append(A.Param(utk, "_", None, None, binding, None))
                if self.atp(","):
                    self.next(); continue
                break
            tk = self.ident()
            self.eat("punct", ":")
            tname = self.ident().text
            targs = self.type_args()
            targ = targs[0] if targs else None
            subset = None
            if self.atp("{"):
                self.next()
                subset = []
                while True:
                    # ★경우 이름이거나 «폭» 이다 — `width{2|4}`.
                    #   x86 의 IMUL 2/3-피연산자에는 바이트 폼이 «없다».  그걸
                    #   방어 코드가 아니라 **축의 부재**로 말한다 (없는 특수화는 만들지 않는다).
                    if self.at("int"):
                        subset.append(int(self.next().text, 0))
                    else:
                        subset.append(self.ident().text)
                    if self.atp("|"):
                        self.next(); continue
                    break
                self.eat("punct", "}")
            out.append(A.Param(tk, tk.text, tname, targ, binding, subset,
                               type_args=targs))
            if self.atp(","):
                self.next()
                continue
            break
        return out

    # ── 문 ───────────────────────────────────────────────────────────────
    def block(self):
        tk = self.eat("punct", "{")
        stmts = []
        while not self.atp("}"):
            stmts.append(self.stmt())
        self.eat("punct", "}")
        return A.Block(tk, stmts)

    def stmt(self):
        tk = self.peek()
        if self.atkw("import"):
            return self.import_()      # ★없어졌다 — 이관 안내를 내고 거절한다
        if self.atkw("let") or self.atkw("var"):
            mutable = self.next().text == "var"
            name = self.ident().text
            self.eat("punct", "=")
            e = self.expr()
            self.eat("punct", ";")
            return A.Let(tk, name, e, mutable)
        if self.atkw("if"):
            self.next()
            cond = self.expr()
            then = self.block()
            els = None
            if self.atkw("else"):
                self.next()
                els = self.block() if self.atp("{") else A.Block(self.peek(), [self.stmt()])
            return A.If(tk, cond, then, els)
        if self.atkw("place"):
            self.next()
            name = self.ident().text
            self.eat("punct", "=")
            e = self.expr()
            self.eat("punct", ";")
            return A.Place(tk, name, e)
        # ★`lanes i < N { … }` · `next;` — 문맥 키워드 (식별자로도 쓸 수 있게 «이 모양» 에서만 읽는다).
        if self.atword("lanes") and self.peek(1).kind == "ident" and self.peek(2).kind == "punct" and self.peek(2).text == "<":
            self.next()
            var = self.ident().text
            self.eat("punct", "<")
            cnt = self.expr()
            return A.Lanes(tk, var, cnt, self.block())
        if self.atword("next") and self.peek(1).kind == "punct" and self.peek(1).text == ";":
            self.next(); self.next()
            return A.Next(tk)
        if self.atkw("return"):
            self.next()
            if self.atp(";"):
                # ★값 없는 `return;` — proc 에서 «여기서 끝» (값 없는 정상).  `lanes` 안에서도 proc 의 끝이다 (레인 끝은 `next;`).
                self.next()
                return A.Return(tk, None)
            e = self.expr()
            self.eat("punct", ";")
            return A.Return(tk, e)
        # ★★`token t = elems(<자리>, <요청>);` — 해결된 «런» (S7b).
        if self.atkw("token"):
            self.next()
            name = self.ident().text
            self.eat("punct", "=")
            fn = self.next()          # `elems` 는 키워드다 (ident 가 아니다)
            if fn.text != "elems":
                raise DslError("토큰을 내는 것은 `elems(<자리>, <요청>)` 하나다 — "
                               "«런을 해결한다» 는 접근 기구이지 계산이 아니다", fn)
            self.eat("punct", "(")
            # ★① 튜플 자리 — `elems((dst, src), cx)` 는 자리 여럿을 «나란히» 한 토큰으로
            #   (movs/cmps).  단일 `elems(dst, cx)` 도 그대로 받는다 (자리 하나 = 문자열).
            if self.atp("("):
                self.next()                       # 안쪽 '(' — 튜플 시작
                place = [self.ident().text]
                while self.atp(","):
                    self.next(); place.append(self.ident().text)
                self.eat("punct", ")")            # 튜플 닫기
            else:
                place = self.ident().text
            self.eat("punct", ",")
            want = self.expr()
            self.eat("punct", ")")
            self.eat("punct", ";")
            return A.Token(tk, name, place, want)
        # ★`for e in t { … }` — 토큰의 원소를 훑는다.
        if self.atkw("for"):
            self.next()
            vars_ = [self.ident().text]
            while self.atp(","):
                self.next(); vars_.append(self.ident().text)
            if not self.atkw("in"):
                raise DslError("`for <이름>[, <이름>] in <토큰>[, <토큰>]` 이어야 한다 — "
                               "이 언어의 `for` 는 토큰을 훑는 것뿐이고 세는 루프가 아니다",
                               self.peek())
            self.next()
            toks_ = [self.ident().text]
            while self.atp(","):
                self.next(); toks_.append(self.ident().text)
            if len(vars_) != len(toks_):
                raise DslError("★짝 순회는 이름과 토큰의 수가 같아야 한다 — 두 런을 "
                               "«나란히» 훑는 것이 이 문법의 뜻이다", tk)
            # ★`for … in … while <플래그> { … }` — 원소 뒤의 플래그가 조건을 어기면 멈춘다 (`scan`).
            cond = None
            if self.atkw("while"):
                self.next()
                cond = self.expr()
            return A.ForIn(tk, vars_, toks_, self.block(), cond)
        # ★`advance <자리> by <식>;` — 자리 자신이 움직인다 (문자열 명령).
        #   되쓰기와 «다른 문법» 인 것이 요점이다: 되쓰기는 계산의 결과가 자리에
        #   들어가는 것이고, 이것은 자리의 **주소가** 바뀌는 것이다.
        if self.atkw("advance"):
            self.next()
            nm = self.ident()
            if not self.atkw("by"):
                raise DslError("`advance <자리>` 뒤에는 `by <식>` 이 온다", self.peek())
            self.next()
            e = self.expr()
            self.eat("punct", ";")
            return A.Advance(tk, nm.text, e)
        if self.atkw("done"):
            self.next()
            self.eat("punct", ";")
            return A.Done(tk)
        if self.atkw("again"):
            self.next()
            self.eat("punct", ";")
            return A.Again(tk)
        if self.atword("trace"):
            # `trace(a, b, …);` — 디버깅용 로그 줄 (A.Trace).  값 인수만.
            self.next()
            self.eat("punct", "(")
            args = []
            if not self.atp(")"):
                args.append(self.expr())
                while self.atp(","):
                    self.next()
                    args.append(self.expr())
            self.eat("punct", ")")
            self.eat("punct", ";")
            if len(args) > 3:
                raise DslError("`trace` 는 값을 셋까지 나른다 (규약 레지스터 RCX·R8·R9)", tk)
            return A.Trace(tk, args)
        if self.atword("unmodeled"):
            # `unmodeled(왜);` — 이 경로가 그 경우를 «안 낸다».  라벨은 진단용이다.
            self.next()
            self.eat("punct", "(")
            why = self.ident().text
            self.eat("punct", ")")
            self.eat("punct", ";")
            return A.Unmodeled(tk, why)
        if self.atkw("fail"):
            self.next()
            self.eat("punct", ";")
            return A.Fail(tk)
        if self.atkw("join"):
            self.next()
            e = self.expr()
            self.eat("punct", ";")
            return A.Join(tk, e)
        if self.atkw("raise"):
            self.next()
            self.eat("punct", "#")
            vec = self.ident().text
            err = None
            if self.atp("("):
                self.next()
                err = self.expr()
                self.eat("punct", ")")
            self.eat("punct", ";")
            return A.Raise(tk, "#" + vec, err)
        if self.atkw("commit"):
            self.next()
            return A.Commit(tk, self.block())
        # 대입, 또는 «효과가 본체인» 식 문
        target = self.expr()
        if self.atp(";"):
            self.next()
            return A.ExprStmt(tk, target)
        # ★`lo, hi = …` — 결과가 둘인 계산 (MUL/IMUL 1-피연산자).  쉼표가 «한 번 계산해
        #   자원 둘을 쓴다» 를 말한다; 두 문으로 쪼개면 두 번 계산하는 거짓말이 된다.
        if self.atp(","):
            targets = [target]
            while self.atp(","):
                self.next()
                targets.append(self.expr())
            self.eat("punct", "=")
            e = self.expr()
            # ★우변도 «튜플» 일 수 있다 (XCHG 의 `d, s = s, d`).  결과가 둘인
            #   계산이 아니라 **값 둘이 자리에서 곧바로 온다** — 그게 「교차」다.
            #   `mul` 의 `lo, hi = mulx(a, s)` 는 우변이 프리미티브 하나이고,
            #   그 둘을 문법이 가르지 않으면 백엔드가 「한 번 계산」과 「둘 읽기」를
            #   구별할 수 없다.
            if self.atp(","):
                exprs = [e]
                while self.atp(","):
                    self.next()
                    exprs.append(self.expr())
                self.eat("punct", ";")
                if len(exprs) != len(targets):
                    raise DslError("되쓰기 자리 %d 개에 값 %d 개 — 수가 맞아야 한다"
                                   % (len(targets), len(exprs)), tk)
                return A.MultiAssign(tk, targets, A.Tuple(tk, exprs))
            self.eat("punct", ";")
            return A.MultiAssign(tk, targets, e)
        self.eat("punct", "=")
        e = self.expr()
        self.eat("punct", ";")
        return A.Assign(tk, target, e)

    # ── import — 거절만 한다 ─────────────────────────────────────────────
    def import_(self):
        """★★`import` 는 없다 — 구멍은 «시그니처» 에 선다.  옛 소스를 알아보고 고칠 길을 말한다."""
        tk = self.eat("kw", "import")
        name = self.ident().text
        raise DslError(
            "`import` 는 없어졌다 — 구멍은 **파라미터**로 적는다.\n"
            "  · 하나면      `fn f<…>(%s: <타입>) -> …`\n"
            "  · 묶음이면    `type h<…> = { %s: <타입> if <가드>, … }` 로 묶어\n"
            "                `fn f<…>(o: h<…>)` — 가드는 옛 import 옆 주석 그대로다\n"
            "  ★괄호(`import ea() -> offset`)도 없다: 코드 구멍인지 값 구멍인지는\n"
            "    타입이 이미 안다 (컴파일러의 `form`).  언어에서는 구멍인 것이\n"
            "    다르지 않다." % (name, name), tk)


    # ── 식 ───────────────────────────────────────────────────────────────
    # 우선순위(낮→높): or → and → 비교 → | → ^ → & → shift → +- → */% → 단항 → 후위
    def expr(self):
        return self.lor()

    def cmp_(self):
        e = self.bor()
        if self.atkw("is"):
            t = self.next()
            neg = False
            if self.atkw("not"):
                self.next()
                neg = True
            return A.Is(t, e, self.ident().text, neg)
        while self.atp("==") or self.atp("!=") or self.atp("<") or self.atp(">") \
                or self.atp("<=") or self.atp(">="):
            t = self.next()
            e = A.Binary(t, t.text, e, self.bor())
        return e

    def lor(self):
        """조건 합성 — 가장 느슨하다 (비트 `|` 보다 아래)."""
        e = self.land()
        while self.atword("or"):
            t = self.next()
            e = A.Binary(t, "or", e, self.land())
        return e

    def land(self):
        e = self.cmp_()
        while self.atword("and"):
            t = self.next()
            e = A.Binary(t, "and", e, self.cmp_())
        return e

    def bor(self):
        e = self.bxor()
        while self.atp("|"):
            t = self.next()
            if self.atp("|"):
                raise DslError("`||` 은 이 DSL 에 없다 — ★런타임 합성은 `or`, 함의는 이름 붙인 술어로 쓴다", t)
            e = A.Binary(t, "|", e, self.bxor())
        return e

    def bxor(self):
        e = self.band()
        while self.atp("^"):
            t = self.next()
            e = A.Binary(t, "^", e, self.band())
        return e

    def band(self):
        e = self.shift()
        while self.atp("&"):
            t = self.next()
            if self.atp("&"):
                raise DslError("`&&` 은 이 DSL 에 없다 — ★런타임 합성은 `and`, 함의는 이름 붙인 술어로 쓴다", t)
            e = A.Binary(t, "&", e, self.shift())
        return e

    def shift(self):
        e = self.add()
        while self.atp("<<") or self.atp(">>"):
            t = self.next()
            e = A.Binary(t, t.text, e, self.add())
        return e

    def add(self):
        e = self.mul()
        while self.atp("+") or self.atp("-"):
            t = self.next()
            e = A.Binary(t, t.text, e, self.mul())
        return e

    def mul(self):
        e = self.unary()
        while self.atp("*") or self.atp("/") or self.atp("%"):
            t = self.next()
            e = A.Binary(t, t.text, e, self.unary())
        return e

    def unary(self):
        if self.atp("!") or self.atp("~") or self.atp("-"):
            t = self.next()
            return A.Unary(t, t.text, self.unary())
        return self.postfix()

    # ★`PORT` 가 여섯째 자원이다 (IN/OUT).  앞 다섯과 갈리는 성질이 하나 있다:
    #   **읽기가 순수하지 않다** — 같은 포트를 두 번 읽으면 다른 값이고(read-to-clear),
    #   읽는 것 자체가 장치를 움직인다.  `MEM` 은 폴트만 하고 값을 안 바꾼다.
    # ★`STR` 이 일곱째 자원이다 (문자열 명령).  앞 여섯과 갈리는 성질이 둘 있다:
    #   ① 주소가 **ModRM 에서 오지 않는다** — 세그먼트 + 인덱스 레지스터다.
    #   ② 자리가 **움직인다** — 인덱스가 원소마다 ±폭 전진하고 주소 크기로 접힌다.
    #   그래서 첨자가 하나가 아니라 `[SEG : IDX<a>]` 라는 «구성» 이다.
    RES_INDEXED = ("GPR", "HOLE", "SEG", "MEM", "LIN", "EXTERNAL", "FAR",
                   "HOST", "PHYS", "TLB",   # ★§proc — 호스트 포인터 · 물리 · TLB 항목 (DESIGN-PROC §4)
                   "KEEP",                  # ★§res-dup ④ — 앞 proc → 뒤 proc 인계 칸 (vcpu `pkeep[]`, 읽기·쓰기)
                   "CPU",                   # ★§op-proc — CPU 필드 자리 (proc: 읽기·쓰기, `proc.py` CPU_PLACE)
                   "DEV")                   # ★§17 — 장치 상태 자리 (장치 proc: ctx + 오프셋, `proc.py` DEV_PLACE)
    STR_SEGS = ("ES", "DS", "CS", "SS", "FS", "GS")
    STR_IDXS = ("SI", "DI")

    def postfix(self):
        # `GPR<w>[e]` · `HOLE<w>[imm]` — 폭 인수 + 첨자
        tk = self.peek()
        # ★`STR<w>[SEG : IDX<a>]` — 자리의 «구성» 을 적는다 (문자열 명령).
        # ★`IPVAL<w>` — 명령 포인터가 «값» 인 자리 (CALL/RET).  첨자가 «없다».
        if tk.kind == "ident" and tk.text == "IPVAL" and self.peek(1).text == "<":
            self.next(); self.next()
            if self.at("int"):
                width = A.IntLit(self.peek(), int(self.next().text, 0))
            else:
                n = self.ident(); width = A.Name(n, n.text)
            self.eat("punct", ">")
            return A.IpPlace(tk, width)
        # ★`BRANCH<w>` — 분기 결과 자리 (분기).  첨자가 «없다».
        if tk.kind == "ident" and tk.text == "BRANCH" and self.peek(1).text == "<":
            self.next(); self.next()
            if self.at("int"):
                width = A.IntLit(self.peek(), int(self.next().text, 0))
            else:
                n = self.ident(); width = A.Name(n, n.text)
            self.eat("punct", ">")
            return A.BranchPlace(tk, width)
        # ★`FLAGS<w>` — 플래그 이미지 자리 (PUSHF/POPF).  첨자가 «없다».
        if tk.kind == "ident" and tk.text == "FLAGS" and self.peek(1).text == "<":
            self.next(); self.next()
            if self.at("int"):
                width = A.IntLit(self.peek(), int(self.next().text, 0))
            else:
                n = self.ident(); width = A.Name(n, n.text)
            self.eat("punct", ">")
            return A.FlagsPlace(tk, width)
        # ★`STK<w>[SS : SP]` — 스택 자리 (스택).  주소 크기 «인수가 없다»:
        #   접기는 SS.D 이고 그건 런타임 사실이라 축이 될 수 없다 (StkPlace 주석).
        if tk.kind == "ident" and tk.text == "STK" and self.peek(1).text == "<":
            self.next(); self.next()
            if self.at("int"):
                width = A.IntLit(self.peek(), int(self.next().text, 0))
            else:
                n = self.ident(); width = A.Name(n, n.text)
            self.eat("punct", ">")
            self.eat("punct", "[")
            sg = self.ident()
            if sg.text != "SS":
                raise DslError("`STK[…]` 의 세그먼트는 SS 뿐이다 — 스택 접근이 "
                               "다른 세그먼트를 쓰는 폼은 없다", sg)
            self.eat("punct", ":")
            ix = self.ident()
            if ix.text not in ("SP", "BP"):
                raise DslError("`STK[…]` 의 밑은 SP 나 BP 다", ix)
            self.eat("punct", "]")
            return A.StkPlace(tk, width, ix.text)
        if tk.kind == "ident" and tk.text == "STR" and self.peek(1).text == "<":
            self.next(); self.next()
            if self.at("int"):
                width = A.IntLit(self.peek(), int(self.next().text, 0))
            else:
                n = self.ident(); width = A.Name(n, n.text)
            self.eat("punct", ">")
            self.eat("punct", "[")
            # ★세그먼트의 출처가 **둘**이다 (MOVS/CMPS):
            #   · 이름   — 의미론이 «못박은» 세그먼트 (STOS/SCAS 의 ES)
            #   · 이름값 — **디코더가 정한 값** (MOVS/LODS/CMPS 의 DS + 접두사)
            #   후자는 `import seg: seg_num;` 으로 선언된 이름이고, 그것이
            #   `seg_num` 인지는 **검사기**가 본다 (여기서 막으면 「접두사가 덮는
            #   기본값」을 아예 적을 수 없다 — 위 «이름값» 이 바로 그것이다).
            sg = self.ident()
            seg = sg.text if sg.text in self.STR_SEGS else A.Name(sg, sg.text)
            self.eat("punct", ":")
            ix = self.ident()
            if ix.text not in self.STR_IDXS:
                raise DslError("`STR[…]` 의 인덱스가 아니다: %s — %s 중 하나여야 한다"
                               % (ix.text, "/".join(self.STR_IDXS)), ix)
            # ★주소 크기는 «인덱스에 붙는다» — 접히는 것이 인덱스이기 때문이다.
            self.eat("punct", "<")
            asz = self.ident(); asize = A.Name(asz, asz.text)
            self.eat("punct", ">")
            self.eat("punct", "]")
            return A.StrPlace(tk, width, seg, ix.text, asize)
        if tk.kind == "ident" and tk.text in self.RES_INDEXED and self.peek(1).text == "<":
            self.next(); self.next()
            if self.at("int"):
                width = A.IntLit(self.peek(), int(self.next().text, 0))
            else:
                n = self.ident(); width = A.Name(n, n.text)
            self.eat("punct", ">")
            self.eat("punct", "[")
            arg = self.expr()
            # ★★`MEM<w>[seg : off]` — 두-부분 첨자는 `STR` 만의 특수 파싱이 아니라
            #   일반 규칙이다.  어느 자원이 둘을 받나는 문법이 아니라 `place` 선언이
            #   말한다 (검사기가 본다).
            seg = None
            if self.atp(":"):
                self.next()
                seg, arg = arg, self.expr()
            self.eat("punct", "]")
            return A.Index(tk, tk.text, width, arg, seg)
        e = self.primary()
        while True:
            if self.atp("."):
                t = self.next()
                nm = self.peek()
                if nm.kind not in ("ident", "kw"):
                    raise DslError("`.` 뒤에 이름이 없다", nm)
                self.next()
                e = A.Field(t, e, nm.text)
                continue
            # `f<빌드 인수>(값 인수)` — C++ 이 오래 앓은 `<` 모호성이라
            # «되돌리기» 로 푼다: `< … > (` 까지 붙으면 특수화 호출, 아니면 비교.
            if self.atp("<") and isinstance(e, A.Name):
                save = self.i
                try:
                    self.next()
                    bargs = []
                    if not self.atp(">"):
                        while True:
                            # ★비교 층(cmp_) «아래» 로 파싱한다 — 안 그러면 닫는 `>` 를
                            #   비교 연산자로 먹는다.
                            bargs.append(self.bor())
                            if self.atp(","):
                                self.next(); continue
                            break
                    self.eat("punct", ">")
                    if not self.atp("("):
                        raise DslError("특수화 호출이 아니다", self.peek())
                    t = self.next()
                    args = []
                    if not self.atp(")"):
                        while True:
                            args.append(self.expr())
                            if self.atp(","):
                                self.next(); continue
                            break
                    self.eat("punct", ")")
                    e = A.Call(t, e, args, bargs)
                    continue
                except DslError:
                    self.i = save
            if self.atp("("):
                t = self.next()
                args = []
                if not self.atp(")"):
                    while True:
                        args.append(self.expr())
                        if self.atp(","):
                            self.next()
                            continue
                        break
                self.eat("punct", ")")
                e = A.Call(t, e, args)
                continue
            break
        return e

    def primary(self):
        tk = self.peek()
        if tk.kind == "int":
            self.next()
            return A.IntLit(tk, int(tk.text, 0))
        if self.atkw("true") or self.atkw("false"):
            self.next()
            return A.BoolLit(tk, tk.text == "true")
        if self.atkw("undef"):
            self.next()
            val = None
            if self.atp("("):
                self.next()
                val = self.expr()
                self.eat("punct", ")")
            return A.Undef(tk, val)
        if self.atp("("):
            self.next()
            e = self.expr()
            self.eat("punct", ")")
            return e
        if tk.kind == "ident":
            if tk.text in DEFERRED:
                raise DslError("아직 구현되지 않은 어휘 `%s` — %s" % (tk.text, DEFERRED[tk.text]), tk)
            self.next()
            return A.Name(tk, tk.text)
        raise DslError("식을 기대했는데 %r 이(가) 왔다" % (tk.text or "EOF"), tk)


def parse(text, src="<dsl>"):
    return Parser(lex(text, src)).program()
