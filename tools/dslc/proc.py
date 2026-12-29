"""§proc — DSL 로 쓰는 «겹» 의 calc 레인 (docs/cpu/dsl/DESIGN-PROC.md).


`proc` 의 산출물은 **부팅에(또는 지연으로) 한 번 구워지는 호스트 루틴**이다 — 자리 레인 proc 이 아니면
자리(place)가 없고 인자는 값이다.  이 파일은 그 몸을 `je_*` 줄로 편다 — CalcGen 의 기계(값·조건·
지역값·임시·스필)를 그대로 쓰고, proc 에만 있는 것(규약·프리미티브·`return`/`fail`/`raise` 의
뜻·잎 호출)을 얹는다.

★규약 (DESIGN-PROC §2):
  · 진입: RSI = 첫 인자 · RSP ≡ 0 (mod 16) (셸이 `call` 로 들어온다).  집 여덟이 산 채로.
  · 나감: RSI = 값 · EDI = 상태 (0 정상 · 1 join(§res-dup ④: RSI = 호스트 포인터, 부른 자리가 본문 A 로) ·
    ≥2 실패 — 폴트는 이미 적었다) · 집(= 게스트 레지스터, 고정 매핑)은 proc 의 정의가 바꾸지 않는 한 진입값.
  · 레지스터: RDI(값 규약) · R11·R8(임시) · 지역값 풀 = R9 R10 → 모자라면 «빌린 집»(§borrow — 몸이 `GPR<w>[n]` 으로
    안 부르는 집, RAX RCX RDX → RBX R12~R15 순).  ★R8~R10 은 proc 안에서 스크래치다 — proc 은 진입값을 지키지 않는다.
    그 값(부른 쪽의 var)을 지키는 것은 «부른 쪽» 이다: 셸 경유면 셸이 psave 0..2 에 대피·복구(자리 뒤에 var 가 안 읽히면
    컴파일러가 `JIT_MEMF_NOVAR` 를 찍어 대피 없는 셸) · `direct` proc(셸 없음)은 축 `vars`(LIVE|DEAD)로 proc 프롤로그가 대신.
  · 집(게스트 레지스터)은 proc 이 이름으로 바꾸지 않는 한 진입값으로 나간다: 빌린 집만 프롤로그가 대피(psave 3+n · 장치 proc 은
    자기 틀)·에필로그가 복구.  C 를 부르는 갈래(잎·raise·C 콜백)는 빌리지 «않은» caller-saved 집(RAX RCX RDX)만 괄호로.
    `check_homes` 가 «몸이 짚는 집 ⊆ 빌린 집 ∪ 이름으로 부른 집» 을 컴파일에서 강제한다.  RSP 는 안 만진다.
  · 스필 칸: `JIT_PSCR_DISP(i)` (`lets` 와 다른 구간 — 부른 쪽의 let 이 살아 있다).
  · 잎(`leaf … nofile`): `return leaf(args…)` 꼴만 (v1).  SysV: RDI = c · RSI RDX RCX R8 R9 = 인자.
    반환 = `leaf_ret_t {v, st}` (RAX = 값 64 비트 · RDX = 상태 0/1 join/2 실패 — 잎이 폴트를 적었다).
"""

from . import dslast as A
from .lexer import DslError
from .calc import CalcGen, ALU, CC_TRUE, CC_FALSE


def imm_mov(reg, c):
    """상수 → 레지스터.  32 비트를 넘으면 `je_movabs` (★`je_mov_imm` = mov r32, imm32 — 잘라서 0 확장한다)."""
    c64 = c & 0xFFFFFFFFFFFFFFFF
    if c64 > 0xFFFFFFFF:
        return "je_movabs(e, %s, 0x%Xull);" % (reg, c64)
    return "je_mov_imm (e, %s, 0x%Xu);" % (reg, c64)


def proc_has_stk(pr):
    """§stkproc — 몸에 `STK<w>[SS : SP]` 자리가 있나."""
    found = [False]
    def walk(n):
        if found[0] or n is None:
            return
        if isinstance(n, A.StkPlace):
            found[0] = True; return
        if isinstance(n, list):
            for x in n: walk(x)
            return
        if isinstance(n, A.Node):
            for sl in getattr(type(n), "__slots__", ()):
                walk(getattr(n, sl, None))
    walk(pr.body)
    return found[0]


def proc_can_fail(pr, leafnames):
    """§opcall — 몸이 상태 ≥2 를 낼 수 있나 (`fail` · `raise` · 잎 호출).  자리가 k 를 넘기고 에필로그가 bail 을 내는지가 이것이다."""
    found = [False]
    def walk(n):
        if found[0] or n is None:
            return
        if isinstance(n, (A.Fail, A.Raise)):
            found[0] = True; return
        if isinstance(n, A.Return) and isinstance(n.expr, A.Call) and isinstance(n.expr.fn, A.Name) \
                and n.expr.fn.id in leafnames:
            found[0] = True; return
        if isinstance(n, list):
            for x in n: walk(x)
            return
        if isinstance(n, A.Node):
            for sl in getattr(type(n), "__slots__", ()):
                walk(getattr(n, sl, None))
    walk(pr.body)
    return found[0]

# ── TLB 항목 필드 — (C offsetof 식, 폭, 포인터인가).  배치는 C 헤더가 정본이고 여기는 «이름 → 폭» 뿐이다
#    (offsetof 는 생성된 C 에서 컴파일러가 푼다).  새 필드가 오면 여기 한 줄.
TLB_FIELDS = {
    "tag":      ("offsetof(tlb_ent_t, tag)",      4, False),
    "frame":    ("offsetof(tlb_ent_t, frame)",    4, False),
    "pte_a":    ("offsetof(tlb_ent_t, pte_a)",    4, False),
    "valid":    ("offsetof(tlb_ent_t, valid)",    1, False),
    "rw":       ("offsetof(tlb_ent_t, rw)",       1, False),
    "us":       ("offsetof(tlb_ent_t, us)",       1, False),
    "large":    ("offsetof(tlb_ent_t, large)",    1, False),
    "accessed": ("offsetof(tlb_ent_t, accessed)", 1, False),
    "dirty":    ("offsetof(tlb_ent_t, dirty)",    1, False),
    "fast":     ("offsetof(tlb_ent_t, fast)",     1, False),   # TLB_FAST_R 1 · TLB_FAST_W 2
    "hostpg":   ("offsetof(tlb_ent_t, hostpg)",   8, True),
    "region":   ("offsetof(tlb_ent_t, region)",   8, True),
}

# CPU 필드 읽기 — 이름 → (C 변위 식, 폭).  `seg` 축이 있으면 `%(seg)s` 가 그 경우 이름으로 채워진다.
CPU_FIELDS = {
    "seg_base":  ("offsetof(jit_cpu_t, seg[VM_SEG_%(seg)s].base)",   8),
    "seg_limit": ("offsetof(jit_cpu_t, seg[VM_SEG_%(seg)s].limit)",  4),
    "seg_attr":  ("offsetof(jit_cpu_t, seg[VM_SEG_%(seg)s].attrib)", 2),
    "cr0_full":  ("offsetof(jit_cpu_t, cr0)", 4),
    "rflags":    ("offsetof(jit_cpu_t, rflags)", 4),
}
# ★§op-proc — `CPU<w>[이름]` 자리: 읽기·쓰기 둘 다 (구멍이 없다 — `[rbp+상수]`).  폭은 선언과 같아야 한다 (거절 > 침묵).
CPU_PLACE = {
    "cs_sel":     ("offsetof(jit_cpu_t, seg[VM_SEG_CS].selector)", 2),
    "cs_base":    ("offsetof(jit_cpu_t, seg[VM_SEG_CS].base)",     8),
    "cs_limit":   ("offsetof(jit_cpu_t, seg[VM_SEG_CS].limit)",    4),
    "cs_attr":    ("offsetof(jit_cpu_t, seg[VM_SEG_CS].attrib)",   2),
    "ss_attr":    ("offsetof(jit_cpu_t, seg[VM_SEG_SS].attrib)",   2),
    "cs_fb_lo_r": ("offsetof(jit_cpu_t, segfb[VM_SEG_CS][0])",     8),
    "cs_fb_hi_r": ("offsetof(jit_cpu_t, segfb[VM_SEG_CS][1])",     8),
    "cs_fb_lo_w": ("offsetof(jit_cpu_t, segfb[VM_SEG_CS][2])",     8),
    "cs_fb_hi_w": ("offsetof(jit_cpu_t, segfb[VM_SEG_CS][3])",     8),
    "ldtr_base":  ("offsetof(jit_cpu_t, ldtr.base)",               8),
    "ldtr_limit": ("offsetof(jit_cpu_t, ldtr.limit)",              4),
    "ldtr_attr":  ("offsetof(jit_cpu_t, ldtr.attrib)",             2),
    "mode_dirty": ("offsetof(jit_cpu_t, jit_mode_dirty)",          1),
    # ★`seg` 축의 세그먼트 (§desc-nocache — 데이터 세그먼트 적재 proc)
    "sg_sel":     ("offsetof(jit_cpu_t, seg[VM_SEG_%(seg)s].selector)", 2),
    "sg_base":    ("offsetof(jit_cpu_t, seg[VM_SEG_%(seg)s].base)",     8),
    "sg_limit":   ("offsetof(jit_cpu_t, seg[VM_SEG_%(seg)s].limit)",    4),
    "sg_attr":    ("offsetof(jit_cpu_t, seg[VM_SEG_%(seg)s].attrib)",   2),
    "sg_fb_lo_r": ("offsetof(jit_cpu_t, segfb[VM_SEG_%(seg)s][0])",     8),
    "sg_fb_hi_r": ("offsetof(jit_cpu_t, segfb[VM_SEG_%(seg)s][1])",     8),
    "sg_fb_lo_w": ("offsetof(jit_cpu_t, segfb[VM_SEG_%(seg)s][2])",     8),
    "sg_fb_hi_w": ("offsetof(jit_cpu_t, segfb[VM_SEG_%(seg)s][3])",     8),
}
# ★§op-proc — 게스트 레지스터 = 집 (고정 매핑).  proc 풀이 빌리는 RAX·RCX·RDX(EAX·ECX·EDX)는 여기 없다 —
#   그 참값은 대피 칸에 있어 «집 읽기/쓰기» 가 뜻이 없다 (필요해지면 대피 칸을 읽고 쓰게 연다).
#   집 이름은 여기 적지 않는다 — 정본 표 `g_jit_reg_home[슬롯]`(jit_regdisp.inc)을 생성물이 짚는다 (둘째 사본 금지).
GPR_HOME = {s_: "JIT_HOME_%d" % s_ for s_ in (3, 4, 5, 6, 7)}

# 전역 읽기 — 이름 → (C 심볼, 폭)
GLOBAL_FIELDS = {
    "a20":       ("g_a20_mask", 4),
    "store_native_off": ("g_jit_store_native_off", 4),   # ≠0 = 네이티브 저장 금지 (워치포인트·기록기) — 깔때기로
    "load_native_off":  ("g_load_native_off", 4),        # ≠0 = 네이티브 읽기 금지 (읽기 워치포인트) — 깔때기로
    "null_clears":      ("g_jit_null_clears", 1),         # §null-clr — ≠0 = null 적재가 숨은 base·limit 도 지움 (검증 판 · 호스트 실리콘대로)
}
# ★§res-dup ④ — 인계 칸 `KEEP<w>[i]` (vcpu `pkeep[4]`).  w=8 이면 포인터(64 비트), w=4 면 값(32 비트, 0 확장 저장).
KEEP_N = 4

# ★집(게스트 레지스터)은 proc 안에서도 게스트 레지스터다 — 풀이 빌리지 않는다 (잔류 레인 규약, DESIGN-RESIDENCY §1-c).
#   C 를 부르는 갈래(잎 · raise · C 콜백)만 caller-saved 인 집 셋을 괄호로 지킨다: 대피 칸 psave 3..5.
SAVE_REGS = [(3, "JR_RAX"), (4, "JR_RCX"), (5, "JR_RDX")]   # (psave 칸, 레지스터) — 0..2 는 셸/direct 가 R8~R10 에 쓴다
ALL_HOME  = {s_: "JIT_HOME_%d" % s_ for s_ in range(8)}   # 슬롯 → 집 (정본 = jit_regdisp.inc `JIT_HOME_n`)
# ★§borrow — 풀이 모자라면 «이 proc 이 이름으로 안 만지는» 집을 빌린다.  빌린 것만 프롤로그가 대피·에필로그가 복구한다
#   (사용자, 2026-09-29).  순서: caller-saved 셋(C 호출 괄호가 어차피 대피하는 것) → callee-saved 다섯.
BORROW_ORDER = [0, 1, 2, 3, 4, 5, 6, 7]
CALLER_SAVED_HOMES = (0, 1, 2)                                # RAX RCX RDX — C 가 깬다
def home_psave(n): return "JIT_PSAVE_DISP(%d)" % (3 + n)       # psave[3+n] = 집 n 의 대피 칸 (0..2 = var R8~R10)
ABI_ARGS  = ["JR_RSI", "JR_RDX", "JR_RCX", "JR_R8", "JR_R9"]   # RDI = c (첫 인자, 암묵)

FAULT_VEC_PROC = {"GP": 13, "SS": 12, "AC": 17}

# ★§17 — 장치 proc 의 `DEV<w>[이름]` 자리: 이름 → (C 오프셋 식, 폭).  기준 = 첫 인자 ctx (영역이 든 장치 인스턴스).
#   값(오프셋)은 C 컴파일러가 세고, 폭은 여기가 검사한다 (`CPU_PLACE` 와 같은 모양).  VGA 계열의 ctx = `vga_state_t *`.
DEV_PLACE = {
    # ★지금 장치 proc 고객이 없다 — 장치 핸들러는 C 로 통일했다 (2026-10-04, 사용자 결정 · DESIGN-PROC §17 상태).  기구(`device` proc ·
    #   `DEV<w>[이름]` · `lanes`)는 언어에 남는다 — 쓸 때 이 표에 칸을 더한다.
}
DEV_ARG_REGS  = ["JR_RSI", "JR_R9", "JR_R10"]                          # 장치 proc 의 인자 (ctx · 내부 주소 · 값)
DEV_LEAF_ARGS = ["JR_RDI", "JR_RSI", "JR_RDX", "JR_RCX", "JR_R8", "JR_R9"]   # 장치 잎 = 평범한 SysV


class ProcCalcGen(CalcGen):
    def __init__(self, be, proc, consts, axbind, ctx, leaves, segcase):
        CalcGen.__init__(self, be, proc, consts, {}, None, False)
        self.wname = lambda: None
        self.proc = proc
        self.axbind = axbind          # 축 이름 → 경우 이름
        self.leaves = leaves          # 이름 → A.Leaf
        self.segcase = segcase        # `seg` 축의 경우 이름 (없으면 None)
        self.ctxbind = dict(ctx)      # {"pe": 0/1}
        self.VAL = "JR_RDI"
        self.TMP = ["JR_R11", "JR_R8"]
        # ★풀 = R9 R10 → 빌릴 수 있는 집 (몸이 `GPR<4>[n]` 으로 이름을 부르는 집은 빼고).  빌린 집만 대피한다 (§borrow).
        gref_ = set()
        def _scan_gpr(n_):
            if isinstance(n_, list):
                for x_ in n_: _scan_gpr(x_)
                return
            if isinstance(n_, A.Index) and n_.base == "GPR":
                if isinstance(n_.arg, A.IntLit): gref_.add(n_.arg.val)
                else: gref_.update(range(8))        # 번호를 모르면 어느 집도 안 빌린다
            if isinstance(n_, A.Node):
                for sl_ in getattr(type(n_), "__slots__", ()):
                    _scan_gpr(getattr(n_, sl_, None))
            elif hasattr(n_, "stmts"):
                _scan_gpr(n_.stmts)
        _scan_gpr(proc.body)
        self.gref = gref_
        self.free = ["JR_R9", "JR_R10"] + [ALL_HOME[n_] for n_ in BORROW_ORDER if n_ not in gref_]
        self.borrowed = set()         # 배정기가 실제로 내준 집 번호
        self.ptrvars = set()
        self.epi_sites = []
        # 인자 — 첫째는 RSI 에 산다 (셸이 그대로 넘긴다).  ★§op-proc: 둘째~넷째는 vcpu `parg[i-1]` 로 온다 — 머리에서
        #   이름 있는 스필 칸으로 옮긴다 (`parg_copies`, `run` 이 몸 앞에 낸다).  메모리 셸은 인자 하나만 준다.
        self.device = bool(getattr(proc, "device", False))
        self.dev_entry = []           # ★§17 — (인자 레지스터, 칸) — 머리에서 스택 틀로 옮긴다
        if self.device:
            if len(proc.vparams) > len(DEV_ARG_REGS):
                raise DslError("proc: 장치 proc 의 인자는 셋까지 (ctx · 내부 주소 · 값)", proc.tok)
            if not proc.vparams or proc.vparams[0].type_name != "ptr":
                raise DslError("proc: 장치 proc 의 첫 인자는 `ctx: ptr` (영역의 장치 인스턴스)", proc.tok)
            # ★인자는 전부 스택 틀의 칸에 산다 — 잎(SysV)이 caller-saved 를 깨도 산다.
            for i_, p in enumerate(proc.vparams):
                k_ = self.nlet; self.nlet += 1
                self.be.let_max = max(getattr(self.be, "let_max", 0), k_ + 1)
                self.vars[p.name] = ("let", k_)
                if p.type_name == "ptr":
                    self.ptrvars.add(p.name)
                self.dev_entry.append((DEV_ARG_REGS[i_], k_))
            self.dev_ctx = proc.vparams[0].name
            # 집 대피 칸 여덟 (빌림 · 장치 잎 괄호 — 자기 스택 틀, vcpu 를 모른다)
            self.dev_hsave = []
            for _ in range(8):
                k_ = self.nlet; self.nlet += 1
                self.be.let_max = max(getattr(self.be, "let_max", 0), k_ + 1)
                self.dev_hsave.append(k_)
            # ★ctx 는 RSI 에 «상주» 한다 (`DEV` 자리마다 칸을 다시 읽지 않게).  RSI 를 깨는 것은 장치 잎뿐이고(잎 호출은
            #   레인 끝이다), 레인 머리가 칸에서 되읽는다.  풀·임시는 RSI 를 안 쓴다.
            self.vars[self.dev_ctx] = "JR_RSI"
        if len(proc.vparams) > 4:
            raise DslError("proc: 인자는 넷까지 (첫째 RSI · 둘째~넷째 parg)", proc.tok)
        self.parg_copies = []
        for i_, p in enumerate(proc.vparams if not self.device else []):
            if i_ == 0:
                self.vars[p.name] = "JR_RSI"
            else:
                k_ = self.nlet; self.nlet += 1
                self.be.let_max = max(getattr(self.be, "let_max", 0), k_ + 1)
                self.vars[p.name] = ("let", k_)
                self._owned.add(p.name)              # ★§live — 인자 칸도 마지막 쓰임 뒤에 돌려받는다
                self.parg_copies.append((i_ - 1, k_))

    # 스필 칸은 proc 전용 구간 — 부른 쪽의 `lets` 가 살아 있다.
    def w(self, line):
        line = line.replace("JIT_LET_DISP(", "JIT_PSCR_DISP(")
        if getattr(self, "device", False):
            # ★§17 — 장치 proc 은 vcpu(RBP)를 모른다: 칸 = 자기 스택 틀.  그 밖의 `JR_BASE` 는 한 줄이라도 거절한다 —
            #   그래야 C 썽크가 RBP 없이 부를 수 있다 (게스트 상태를 안 만진다는 약속의 기계적 검사).
            line = line.replace("JR_BASE, JIT_PSCR_DISP(", "JR_RSP, JIT_DSCR_DISP(")
            if "JR_BASE" in line or "JIT_PSCR_DISP" in line or "JIT_PSAVE_DISP" in line or "JIT_PKEEP_DISP" in line:
                raise DslError("proc: 장치 proc 이 vcpu 를 짚는다 — `%s` (게스트 상태·vcpu 칸 금지)" % line.strip()[:90],
                               getattr(self.proc, "tok", None))
        CalcGen.w(self, line)

    # ── 접기: 축 판별 · 문맥 ─────────────────────────────────────────────────────
    def fold(self, e):
        e = self.expand(e)
        if isinstance(e, A.Is):
            base = e.val.id if isinstance(e.val, A.Name) else None
            if base not in self.axbind:
                raise DslError("proc: `%s` 는 축이 아니다" % base, getattr(e, "tok", None))
            hit = (self.axbind[base] == e.case)
            return (0 if hit else 1) if e.neg else (1 if hit else 0)
        if isinstance(e, A.Name) and e.id in self.axbind and e.id == "w":
            return int(self.axbind["w"])
        if isinstance(e, A.Call) and isinstance(e.fn, A.Name) and e.fn.id == "segnum":
            # `seg` 축의 경우 → VM_SEG_* 번호 (선언 순서 ES CS SS DS FS GS 가 그 번호다)
            if self.segcase is None:
                raise DslError("proc: `segnum()` 는 `seg` 축이 있어야 한다", getattr(e, "tok", None))
            return ["ES", "CS", "SS", "DS", "FS", "GS"].index(self.segcase)
        return CalcGen.fold(self, e)

    # ── 포인터 식 판정 ────────────────────────────────────────────────────────
    def is_ptr(self, e):
        e = self.expand(e)
        if isinstance(e, A.Name):
            return e.id in self.ptrvars
        if isinstance(e, A.Field) and isinstance(e.base, A.Name) and e.base.id in self.ptrvars:
            f = TLB_FIELDS.get(e.name)
            return bool(f and f[2])
        if isinstance(e, A.Index) and e.base == "TLB":
            return True
        if isinstance(e, A.Index) and e.base == "KEEP":
            return self.keep_w(e) == 8
        if isinstance(e, A.Index) and e.base == "DEV":
            return self.dev_place(e)[1] == 8
        if isinstance(e, A.Binary) and e.op == "+":
            return self.is_ptr(e.lhs) or self.is_ptr(e.rhs)
        return False

    # ── ★§op-proc — CPU<w>[이름] · GPR<4>[n] ───────────────────────────────────
    def cpu_place(self, e):
        nm = e.arg.id if isinstance(e.arg, A.Name) else None
        if nm not in CPU_PLACE:
            raise DslError("proc: `CPU[%s]` 는 없다 (%s)" % (nm, " ".join(sorted(CPU_PLACE))), getattr(e, "tok", None))
        off, fw = CPU_PLACE[nm]
        if "%(seg)s" in off:
            if self.segcase is None:
                raise DslError("proc: `CPU[%s]` 는 `seg` 축이 있어야 한다" % nm, getattr(e, "tok", None))
            off = off % {"seg": self.segcase}
        w = e.width if isinstance(e.width, int) else self.fold(e.width)
        if w != fw:
            raise DslError("proc: `CPU<%s>[%s]` — 이 칸의 폭은 %d 다" % (w, nm, fw), getattr(e, "tok", None))
        return off, fw

    def gpr_home(self, e):
        w = e.width if isinstance(e.width, int) else self.fold(e.width)
        n = self.fold(e.arg)
        if w != 4 or n not in GPR_HOME:
            raise DslError("proc: `GPR<4>[n]` 은 n ∈ {3..7} (빌리지 않는 집) · 폭 4 뿐이다", getattr(e, "tok", None))
        return GPR_HOME[n]

    # ── KEEP<w>[i] — 폭·첨자는 빌드 상수 ──────────────────────────────────────
    def keep_w(self, e):
        w = e.width if isinstance(e.width, int) else self.fold(e.width)
        if w not in (4, 8):
            raise DslError("proc: `KEEP<w>` 의 폭은 4(값) 또는 8(포인터)", getattr(e, "tok", None))
        return w

    def keep_i(self, e):
        i = self.fold(e.arg)
        if i is None or not (0 <= i < KEEP_N):
            raise DslError("proc: `KEEP[i]` 의 첨자는 0..%d 의 빌드 상수" % (KEEP_N - 1), getattr(e, "tok", None))
        return i

    # ── ★§17 — DEV<w>[이름] (장치 proc 전용) ─────────────────────────────────────
    def dev_place(self, e):
        if not self.device:
            raise DslError("proc: `DEV[…]` 는 장치 proc(`device`)에서만", getattr(e, "tok", None))
        nm = e.arg.id if isinstance(e.arg, A.Name) else None
        if nm not in DEV_PLACE:
            raise DslError("proc: `DEV[%s]` 는 없다 (%s)" % (nm, " ".join(sorted(DEV_PLACE))), getattr(e, "tok", None))
        off, fw = DEV_PLACE[nm]
        w = e.width if isinstance(e.width, int) else self.fold(e.width)
        if w != fw:
            raise DslError("proc: `DEV<%s>[%s]` — 이 칸의 폭은 %d 다" % (w, nm, fw), getattr(e, "tok", None))
        return off, fw

    def dev_base(self, dst):
        """ctx 의 레지스터 — 상주(RSI)면 그대로, 깨졌으면 `dst` 로 되읽는다."""
        h = self.vars[self.dev_ctx]
        if not self.is_slot(h) and self.dev_ctx not in self.clobbered:
            return h
        self.w("je_load_d(e, %s, 8, JR_BASE, JIT_LET_DISP(%d));   /* ctx (칸) */" % (dst, self.dev_entry[0][1]))
        return dst

    def dev_guard(self, e, what):
        if self.device:
            raise DslError("proc: 장치 proc 은 %s 를 못 쓴다 (게스트 상태를 안 만진다 — §17)" % what, getattr(e, "tok", None))

    # ── 값 ────────────────────────────────────────────────────────────────────
    def value(self, e, dst):
        e = self.expand(e)
        if isinstance(e, A.Index) and e.base == "DEV":
            off, fw = self.dev_place(e)
            b = self.dev_base(dst)
            if fw == 1:   self.w("je_loadzx8(e, %s, %s, (int)%s);   /* DEV<1> */" % (dst, b, off))
            elif fw == 2: self.w("je_loadzx16(e, %s, %s, (int)%s);   /* DEV<2> */" % (dst, b, off))
            else:         self.w("je_load_d(e, %s, %d, %s, (int)%s);   /* DEV<%d> */" % (dst, fw, b, off, fw))
            return
        if isinstance(e, A.Index) and e.base in ("TLB", "CPU", "GPR", "KEEP"):
            self.dev_guard(e, "`%s[…]`" % e.base)
        if isinstance(e, A.Call) and isinstance(e.fn, A.Name) and (e.fn.id in CPU_FIELDS or e.fn.id == "seg_upper"):
            self.dev_guard(e, "`%s()`" % e.fn.id)
        # TLB<…>[idx] — 항목의 «주소» (64 비트)
        if isinstance(e, A.Index) and e.base == "TLB":
            self.value(e.arg, dst)
            self.w("je_shift_ri(e, 4u, 4, %s, TLB_ENT_SHIFT);   /* shl — × sizeof(tlb_ent_t) */" % dst)
            m = self.tmp_mark(); t = self.tmp(dst)
            self.w("je_load_abs64(e, %s, (UINT64)(UINTN)&g_tlb_base);   /* §tlb-ctx — 지금 벌 */" % t)
            self.w("je_alu_rr(e, JALU_ADD, 8, %s, %s);   /* &g_tlb[idx] */" % (dst, t))
            self.tmp_release(m)
            return
        # HOST<w>[ptr] — 호스트 포인터 역참조 (폭 w, 0 확장)
        if isinstance(e, A.Index) and e.base == "HOST":
            w = self.fold(e.width) if not isinstance(e.width, int) else e.width
            if w not in (1, 2, 4):
                raise DslError("proc: `HOST<w>` 의 폭은 1·2·4 (빌드 상수)", getattr(e, "tok", None))
            self.pvalue(e.arg, dst)
            if w == 1:   self.w("je_loadzx8(e, %s, %s, 0);   /* HOST<1> */" % (dst, dst))
            elif w == 2: self.w("je_loadzx16(e, %s, %s, 0);   /* HOST<2> */" % (dst, dst))
            else:        self.w("je_load_d(e, %s, 4, %s, 0);   /* HOST<4> */" % (dst, dst))
            return
        # ★§op-proc — CPU<w>[이름] 읽기 · GPR<4>[n] 읽기(집)
        if isinstance(e, A.Index) and e.base == "CPU":
            off, fw = self.cpu_place(e)
            if fw == 1:   self.w("je_loadzx8(e, %s, JR_BASE, (int)%s);" % (dst, off))
            elif fw == 2: self.w("je_loadzx16(e, %s, JR_BASE, (int)%s);" % (dst, off))
            else:         self.w("je_load_d(e, %s, %d, JR_BASE, (int)%s);" % (dst, min(fw, 4), off))
            return
        if isinstance(e, A.Index) and e.base == "GPR":
            h = self.gpr_home(e)
            self.w("je_mov_rr_w(e, 4, %s, %s);   /* 게스트 레지스터 (집) — REX 를 내는 인코더 (je_mov_rr32 는 r8~r15 를 접는다) */" % (dst, h))
            return
        # KEEP<w>[i] — 인계 칸 읽기
        if isinstance(e, A.Index) and e.base == "KEEP":
            w, i = self.keep_w(e), self.keep_i(e)
            self.w("je_load_d(e, %s, %d, JR_BASE, JIT_PKEEP_DISP(%d));   /* KEEP<%d>[%d] */" % (dst, w, i, w, i))
            return
        # t.field — TLB 항목 필드 (t 는 포인터 지역값)
        if isinstance(e, A.Field) and isinstance(e.base, A.Name) and e.base.id in self.ptrvars:
            f = TLB_FIELDS.get(e.name)
            if f is None:
                raise DslError("proc: TLB 항목에 `%s` 필드가 없다" % e.name, getattr(e, "tok", None))
            off, fw, _ = f
            base = self.vars[e.base.id]
            if self.is_slot(base):
                self.w("je_load_d(e, %s, 8, JR_BASE, JIT_PSCR_DISP(%d));" % (dst, base[1]))
                base = dst
            if fw == 1:   self.w("je_loadzx8(e, %s, %s, (int)%s);" % (dst, base, off))
            elif fw == 2: self.w("je_loadzx16(e, %s, %s, (int)%s);" % (dst, base, off))
            else:         self.w("je_load_d(e, %s, %d, %s, (int)%s);" % (dst, fw, base, off))
            return
        # 포인터 산술 — `p + off`
        if isinstance(e, A.Binary) and e.op == "+" and self.is_ptr(e):
            self.pvalue(e, dst)
            return
        if isinstance(e, A.Call) and isinstance(e.fn, A.Name):
            nm = e.fn.id
            if nm in CPU_FIELDS:
                off, fw = CPU_FIELDS[nm]
                if "%(seg)s" in off:
                    if self.segcase is None:
                        raise DslError("proc: `%s()` 는 `seg` 축이 있어야 한다" % nm, getattr(e, "tok", None))
                    off = off % {"seg": self.segcase}
                if fw == 2:   self.w("je_loadzx16(e, %s, JR_BASE, (int)%s);   /* %s */" % (dst, off, nm))
                elif fw == 1: self.w("je_loadzx8(e, %s, JR_BASE, (int)%s);   /* %s */" % (dst, off, nm))
                else:         self.w("je_load_d(e, %s, %d, JR_BASE, (int)%s);   /* %s */" % (dst, fw, off, nm))
                return
            if nm == "seg_upper":
                # expand-down 의 상한 — attrib 의 D/B 비트(백엔드가 정한 자리, 굽는 시점의 `g_hw_ops`)가 서면
                # 0xFFFFFFFF, 아니면 0xFFFF.  `seg_access_vec` 의 그 줄.
                if self.segcase is None:
                    raise DslError("proc: `seg_upper()` 는 `seg` 축이 있어야 한다", getattr(e, "tok", None))
                off = CPU_FIELDS["seg_attr"][0] % {"seg": self.segcase}
                m = self.tmp_mark(); t = self.tmp(dst)
                self.w("je_loadzx16(e, %s, JR_BASE, (int)%s);   /* seg_upper: attrib */" % (dst, off))
                # ★굽는 시점에 `g_hw_ops` 가 아직 NULL 일 수 있다(부팅의 jit_ensure 가 vcpu 전) — 그러면 마스크 0 = «언제나 16 비트
                #   상한» 이라 expand-down 4G 세그먼트의 정당한 접근이 #GP 가 됐다 (Win95 부팅 BSOD 0D, 2026-09-21).  EA 꼬리가
                #   쓰는 컴파일 상수 `VM_SEG_ATTR_DB`(백엔드 attrib 배치의 사실)를 쓴다.
                self.w("je_alu_ri(e, JALU_AND, 4, %s, (UINT32)VM_SEG_ATTR_DB);   /* D/B 비트 */" % dst)
                self.w("je_mov_imm (e, %s, 0xFFFFu);" % t)
                self.w("je_test_rr(e, 4, %s, %s);" % (dst, dst))
                self.w("je_mov_imm (e, %s, 0xFFFFFFFFu);" % dst)
                self.w("je_cmovcc_w(e, 0x4u, 4, %s, %s);   /* Z(D/B=0) → 0xFFFF */" % (dst, t))
                self.tmp_release(m)
                return
            if nm in GLOBAL_FIELDS:
                sym, fw = GLOBAL_FIELDS[nm]
                self.w("je_movabs(e, %s, (UINT64)(UINTN)&%s);" % (dst, sym))
                if fw == 1: self.w("je_loadzx8(e, %s, %s, 0);   /* %s */" % (dst, dst, nm))
                else:       self.w("je_load_d(e, %s, %d, %s, 0);   /* %s */" % (dst, fw, dst, nm))
                return
            if nm in self.leaves:
                raise DslError("proc: 잎 `%s` 는 `return %s(…);` 꼴로만 부른다 (v1)" % (nm, nm),
                               getattr(e, "tok", None))
        CalcGen.value(self, e, dst)

    def pvalue(self, e, dst):
        """포인터 식을 64 비트로 `dst` 에."""
        e = self.expand(e)
        if isinstance(e, A.Binary) and e.op == "+":
            # 포인터 쪽을 먼저 dst 에, 오프셋(32 비트 값)을 임시에 → 64 비트 add (값은 0 확장돼 있다)
            pe, oe = (e.lhs, e.rhs) if self.is_ptr(e.lhs) else (e.rhs, e.lhs)
            self.pvalue(pe, dst)
            c = self.fold(oe)
            if c is not None:
                self.w("je_alu_ri(e, JALU_ADD, 8, %s, 0x%Xu);" % (dst, c & 0xFFFFFFFF))
                return
            r_ = self.reg_of(oe) if not self.is_ptr(oe) else None
            if r_ is not None and r_ != dst:               # ★오프셋이 레지스터에 산다 — 옮기지 않고 더한다 (32 비트 값은 0 확장돼 있다)
                self.w("je_alu_rr(e, JALU_ADD, 8, %s, %s);" % (dst, r_))
                return
            m = self.tmp_mark(); t = self.tmp(dst)
            self.value(oe, t)
            self.w("je_alu_rr(e, JALU_ADD, 8, %s, %s);" % (dst, t))
            self.tmp_release(m)
            return
        if isinstance(e, A.Name) and e.id in self.ptrvars:
            self.var_read(e.id, dst)
            return
        if self.is_ptr(e):
            self.value(e, dst)
            return
        raise DslError("proc: 포인터 식이 아니다", getattr(e, "tok", None))

    # ── 비교 — 포인터는 64 비트로 ──────────────────────────────────────────────
    def compare(self, e):
        if self.is_ptr(e.lhs) or self.is_ptr(e.rhs):
            m = self.tmp_mark(); a = self.tmp()
            self.value(e.lhs, a)
            rc = self.fold(e.rhs)
            if rc is not None:
                if rc == 0:
                    self.w("je_test_rr(e, 8, %s, %s);" % (a, a))
                else:
                    self.w("je_alu_ri(e, JALU_CMP, 8, %s, 0x%Xu);" % (a, rc & 0xFFFFFFFF))
            else:
                b = self.tmp(a)
                self.value(e.rhs, b)
                self.w("je_alu_rr(e, JALU_CMP, 8, %s, %s);" % (a, b))
            self.tmp_release(m)
            return
        CalcGen.compare(self, e)

    # ── 인자 → 규약 레지스터 — «병렬 이동» (칸 왕복 없음) ──────────────────────────
    # ★인자는 거의 늘 레지스터에 사는 지역값·첫 인자(RSI)·빌드 상수라 mov 몇 개로 끝난다.  규약 레지스터가 서로의
    #   원천이기도 하므로(RSI 는 첫 인자의 집, RDX/RCX 는 지역값 풀) 순서를 정하고, 고리는 R11 로 끊는다.
    #   ① 복잡한 식(드물다)만 먼저 칸에 굽는다 — 규약 레지스터를 덮기 «전» 이라 원천이 다 살아 있다.
    #   ② 레지스터 → 레지스터 이동을 «남의 원천이 아닌 목적지부터» 낸다 · 고리면 한 목적지의 옛 값을 R11 로
    #      (`no_cycle` 이면 고리를 거절한다 — R11 이 이미 다른 것을 들고 있을 때).
    #   ③ 칸·상수는 마지막 (그땐 어느 목적지도 원천이 아니다).
    def spill_args(self, args):
        srcs, spilled = [], []
        for a in args:
            a = self.expand(a)
            c = self.fold(a)
            if c is not None:
                srcs.append(("imm", c & 0xFFFFFFFF)); continue
            if isinstance(a, A.Name) and a.id in self.vars and a.id not in self.clobbered:
                h = self.vars[a.id]
                srcs.append(("slot", h[1]) if self.is_slot(h) else ("reg", h)); continue
            si = self.slot_take()
            m = self.tmp_mark(); t = self.tmp()
            if self.is_ptr(a): self.pvalue(a, t)
            else:              self.value(a, t)
            self.w("je_store_d(e, %s, 8, JR_BASE, JIT_PSCR_DISP(%d));   /* 인자 %d (식) */" % (t, si, len(srcs)))
            self.tmp_release(m)
            srcs.append(("slot", si)); spilled.append(si)
        return srcs, spilled

    def place_args(self, srcs, spilled, dests, tok, no_cycle=False):
        moves = {dests[i]: v for i, (k, v) in enumerate(srcs) if k == "reg" and v != dests[i]}
        if "JR_R11" in moves.values():
            raise DslError("proc: 인자의 원천이 R11(고리 끊기 임시)이다", tok)
        while moves:
            ready = [d for d in moves if d not in moves.values()]
            if ready:
                d = ready[0]
                self.w("je_mov_rr64(e, %s, %s);   /* 인자 */" % (d, moves.pop(d)))
                continue
            if no_cycle:
                raise DslError("proc: 인자 이동에 고리가 있다 (R11 이 호출 대상을 들고 있어 끊을 수 없다)", tok)
            d = next(iter(moves))
            self.w("je_mov_rr64(e, JR_R11, %s);   /* 인자 고리 끊기 */" % d)
            for k2 in moves:
                if moves[k2] == d: moves[k2] = "JR_R11"
        for i, (k, v) in enumerate(srcs):
            if k == "slot":
                self.w("je_load_d(e, %s, 8, JR_BASE, JIT_PSCR_DISP(%d));   /* 인자 */" % (dests[i], v))
            elif k == "imm":
                self.w("je_mov_imm (e, %s, 0x%Xu);   /* 인자 (상수) */" % (dests[i], v))
        for si in reversed(spilled):
            self.slot_give(si)

    def move_args(self, args, dests, call):
        srcs, spilled = self.spill_args(args)
        self.place_args(srcs, spilled, dests, getattr(call, "tok", None))

    # ── ★§dev-direct — 장치 영역 콜백의 «간접» 호출: `dev_write(r, gpa, val, w)` · `dev_read(r, gpa, w)` ─────────
    # 영역(`mmio_region_t`)의 콜백 칸을 읽어 SysV 로 부른다 — `mmio_write_fn(ctx, iaddr, val, size)` / `mmio_read_fn(ctx, iaddr, size)`
    #   (ctx = 영역이 든 장치 인스턴스 — DESIGN-PROC §17).
    #   ★콜백이 받는 것은 장치 «내부 주소» 다 (mmio.h): `iaddr = gpa + delta` — C 입구(`region_read/write`)와 같은 규칙을
    #   여기서도 한 번 센다 (`add edi, [영역 + DELTA]`).
    #   칸 변위는 C 가 정본이다 (`MMIO_REGION_WRITE_OFF`/`_READ_OFF`/`_DELTA_OFF`, mmio.c 가 _Static_assert).  모드별 콜백은
    #   장치가 `mmio_set_write` 로 갈아 끼우므로 «부르는 순간» 읽는다.  호출 뒤 caller-saved 는 전부 죽는다.
    def dev_call(self, call, write):
        nm = "dev_write" if write else "dev_read"
        want = 4 if write else 3
        if len(call.args) != want:
            raise DslError("proc: `%s` 는 인자 %d 개다" % (nm, want), getattr(call, "tok", None))
        wc = self.fold(call.args[-1])
        if wc not in (1, 2, 4):
            raise DslError("proc: `%s` 의 폭은 1·2·4 빌드 상수" % nm, getattr(call, "tok", None))
        vargs = list(call.args[1:-1])                                  # gpa (, val) — 폭은 상수로 따로
        srcs, spilled = self.spill_args(vargs)
        tok_ = getattr(call, "tok", None)
        self.pvalue(call.args[0], "JR_R11")                           # 영역 포인터
        # C 콜백 (SysV) — caller-saved 인 집 셋만 괄호로.
        self.home_save()
        self.place_args(srcs + [("imm", wc)], spilled, ["JR_RSI", "JR_RDX", "JR_RCX"][:len(srcs) + 1], tok_, no_cycle=True)
        self.w("je_alu_rm(e, JALU_ADD, 4, JR_RSI, JR_R11, (int)MMIO_REGION_DELTA_OFF);   /* gpa → 장치 내부 주소 */")
        self.w("je_load_d(e, JR_RDI, 8, JR_R11, (int)MMIO_REGION_CTX_OFF);   /* 첫 인자 = 장치 인스턴스 */")
        self.w("je_load_d(e, JR_R11, 8, JR_R11, (int)%s);   /* 영역의 %s 콜백 */"
               % ("MMIO_REGION_WRITE_OFF" if write else "MMIO_REGION_READ_OFF", "write" if write else "read"))
        self.w("je_call_reg(e, JR_R11);   /* %s — 모드별 장치 핸들러 */" % nm)
        if not write:
            self.w("je_mov_rr_w(e, 4, JR_RSI, JR_RAX);   /* 값 (UINT32 — 상위 32 는 SysV 가 안 정한다) */")
        self.home_restore()
        self.clobber_regs("`%s`(C 콜백)" % nm)

    # ── ★§borrow — 풀이 집을 내주면 적어 둔다 (프롤로그가 그것만 대피).  꺼내는 입구(`take_free`) 하나에서 —
    #   변수 배정(alloc_var)만 보면 필드 캐시(mcache 의 keep)가 꺼낸 집이 빠진다 (cr0·cpl 이 EBP·ESI 집을 깼다).
    def take_free(self):
        h = CalcGen.take_free(self)
        if isinstance(h, str) and h.startswith("JIT_HOME_"):
            self.borrowed.add(int(h[len("JIT_HOME_"):]))
        return h

    def home_slot(self, n):
        """집 n 의 대피 칸 — (base, disp) 식.  장치 proc 은 자기 틀."""
        if self.device:
            return "JR_BASE, JIT_LET_DISP(%d)" % self.dev_hsave[n]
        return "JR_BASE, %s" % home_psave(n)

    # ── ★집 괄호 — C 를 부르는 갈래에서만.  빌린 집은 이미 칸에 있으니(프롤로그) 빌리지 «않은» caller-saved 집만.
    #   어느 집을 빌렸는지는 몸을 다 구운 뒤에야 알므로 표지를 남기고 `expand_marks` 가 편다.
    def home_save(self):
        self.w("/*@HSAVE@*/")

    def home_restore(self):
        self.w("/*@HREST@*/")

    def expand_marks(self, lines):
        out = []
        for ln in lines:
            ind = ln[:len(ln) - len(ln.lstrip())]
            t = ln.strip()
            if t == "/*@HSAVE@*/" or t == "/*@HREST@*/":
                for n in CALLER_SAVED_HOMES:
                    if n in self.borrowed: continue
                    op = "je_store_d(e, %s, 8, %s);   /* 집 대피 (C 호출) */" if t == "/*@HSAVE@*/" else "je_load_d(e, %s, 8, %s);   /* 집 복구 */"
                    out.append(ind + self.devconv(op % (ALL_HOME[n], self.home_slot(n))))
            elif t == "/*@FLUSH@*/":
                for n in range(8):
                    if n in self.borrowed:
                        out.append(ind + "je_load_d(e, JR_R11, 8, %s);   /* 빌린 집 %d 의 게스트 값 (칸) */" % (self.home_slot(n), n))
                        out.append(ind + "je_store_d(e, JR_R11, 8, JR_BASE, (int)jit_reg_disp_slot(%du, FALSE));   /* → 파일 */" % n)
                    else:
                        out.append(ind + "je_store_d(e, %s, 8, JR_BASE, (int)jit_reg_disp_slot(%du, FALSE));   /* 집 → 파일 */" % (ALL_HOME[n], n))
            elif t == "/*@RELOAD@*/":
                for n in range(8):
                    if n in self.borrowed:
                        out.append(ind + "je_load_d(e, JR_R11, 4, JR_BASE, (int)jit_reg_disp_slot(%du, FALSE));" % n)
                        out.append(ind + "je_store_d(e, JR_R11, 8, %s);   /* 파일 → 빌린 집 %d 의 칸 (에필로그가 되돌린다) */" % (self.home_slot(n), n))
                    else:
                        out.append(ind + "je_load(e, %s, 4u, jit_reg_disp_slot(%du, FALSE));   /* 파일 → 집 */" % (ALL_HOME[n], n))
            else:
                out.append(ln)
        return out

    def check_homes(self, body):
        """★§borrow 불변식 — 몸이 짚는 집은 «빌린 집»(대피·복구된다) 아니면 «이름으로 부른 집»(GPR<w>[n] — 게스트
        레지스터로 읽고 쓴다) 둘 중 하나다.  둘 다 아닌 집을 짚으면 대피 없이 게스트 레지스터를 깬다 — 조용한 부류라
        (cr0·cpl 필드 캐시가 EBP·ESI 집을 깼다) 컴파일에서 막는다.  괄호 표지(HSAVE…)는 펴기 전이라 여기 안 보인다."""
        import re as _re
        used = set()
        for ln in body:
            used.update(int(m) for m in _re.findall(r"JIT_HOME_(\d)", ln))
        bad = sorted(used - self.borrowed - set(self.gref))
        if bad:
            raise DslError("proc `%s`: 집 %s 를 대피 없이 쓴다 (빌림 기록 밖 — `take_free` 를 안 거친 배정)"
                           % (self.proc.name, bad), getattr(self.proc, "tok", None))

    def devconv(self, line):
        if self.device:
            line = line.replace("JR_BASE, JIT_LET_DISP(", "JR_RSP, JIT_DSCR_DISP(")
        return line

    # ── 잎 호출 — `return leaf(args…);` ───────────────────────────────────────
    def leaf_call(self, call):
        lf = self.leaves[call.fn.id]
        if getattr(lf, "devc", False) or self.device:
            if not (getattr(lf, "devc", False) and self.device):
                raise DslError("proc: 장치 잎(`device`)은 장치 proc 만 부르고, 장치 proc 은 장치 잎만 부른다", getattr(call, "tok", None))
            if len(call.args) != len(lf.vparams) or len(call.args) > len(DEV_LEAF_ARGS):
                raise DslError("proc: 장치 잎 `%s` 의 인자 수" % lf.name, getattr(call, "tok", None))
            self.home_save()
            self.move_args(call.args, DEV_LEAF_ARGS, call)
            self.w("je_movabs(e, JR_RAX, JIT_C_ADDR(%s));   /* §jit-abi */" % lf.name)
            self.w("je_call_reg(e, JR_RAX);   /* 장치 잎 %s (SysV) */" % lf.name)
            self.w("je_mov_rr_w(e, 4, JR_RSI, JR_RAX);   /* 값 (UINT32) */")
            self.home_restore()
            self.clobber_regs("장치 잎 `%s`" % lf.name)
            self.epi_sites.append(self.emit_jmp())
            return
        if len(call.args) != len(lf.vparams):
            raise DslError("proc: 잎 `%s` 는 인자 %d 개다" % (lf.name, len(lf.vparams)), getattr(call, "tok", None))
        if len(call.args) > len(ABI_ARGS):
            raise DslError("proc: 잎 인자는 %d 개까지" % len(ABI_ARGS), getattr(call, "tok", None))
        filec = bool(getattr(lf, "filec", False))
        if filec:
            # ★§op-proc — «파일 계약» 괄호: 집 여덟 → 파일 (인자를 싣기 «전» — 인자 레지스터 RDX RCX 가 집이다).
            #   빌린 집의 게스트 값은 칸에 있다 — `expand_marks` 가 가른다.
            self.w("/*@FLUSH@*/")
        else:
            self.home_save()                                  # ★nofile — caller-saved 집 셋만
        self.move_args(call.args, ABI_ARGS, call)
        self.w("je_mov_rr64(e, JR_RDI, JR_BASE);   /* rdi = c */")
        self.w("je_movabs(e, JR_RAX, JIT_C_ADDR(%s));   /* §jit-abi */" % lf.name)
        self.w("je_call_reg(e, JR_RAX);   /* leaf %s (%s) */" % (lf.name, "file" if filec else "nofile"))
        # 반환: SysV 의 두-워드 구조체(`leaf_ret_t {v, st}`) = RAX:RDX.  RSI ← 값(64 비트 그대로 — 폭 6/8 의 값과
        #   join 의 호스트 포인터가 다 든다) · EDI ← 상태 (0 정상 · 1 join · ≥2 실패).
        self.w("je_mov_rr64(e, JR_RSI, JR_RAX);   /* 값 */")
        self.w("je_mov_rr_w(e, 4, JR_RDI, JR_RDX);   /* edi = 상태 */")
        if filec:
            # 파일 → 집 여덟 (C 가 바꿨을 수 있다 — 파일이 정본).  빌린 집은 칸으로 (에필로그가 되돌린다).
            self.w("/*@RELOAD@*/")
        else:
            self.home_restore()
        self.epi_sites.append(self.emit_jmp())            # `return leaf(…)` — 곧장 에필로그 (뒤 갈래의 값은 산 채)

    # ── 문 ────────────────────────────────────────────────────────────────────
    # ── ★`lanes i < N { … }` · `next;` — 굽는 시점 상수만큼 펼친다 ────────────────────────────────────────────
    #   레인마다 i 는 상수(`consts`)이고, 할당기 상태는 레인마다 떼어 두었다 되돌린다 — 레인 안에서 선언한 것은 그 레인의 것.
    #   ★레인 안에서 «바깥» 변수를 바꾸면 거절한다: 되돌림이 그 변수의 자리 기록까지 되돌리기 때문이다 (v1).
    def _lanes_outer_writes(self, sts, local):
        for st in sts:
            if isinstance(st, A.Let):
                local.add(st.name)
            elif isinstance(st, A.Assign) and isinstance(st.target, A.Name) and st.target.id not in local:
                raise DslError("proc: `lanes` 안에서 바깥 변수 `%s` 를 바꾼다 — 레인 안에서 선언한 것만 (v1)" % st.target.id,
                               getattr(st, "tok", None))
            elif isinstance(st, A.MultiAssign):
                raise DslError("proc: `lanes` 안의 다중 대입은 아직 안 받는다 (v1)", getattr(st, "tok", None))
            elif isinstance(st, A.If):
                self._lanes_outer_writes(st.then.stmts, set(local))
                if st.els is not None: self._lanes_outer_writes(st.els.stmts, set(local))
            elif isinstance(st, A.Lanes):
                self._lanes_outer_writes(st.body.stmts, set(local) | {st.var})

    def stmt(self, st, tail=False):
        if isinstance(st, A.Lanes):
            n_ = self.fold(st.count)
            if n_ is None or not (1 <= n_ <= 16):
                raise DslError("proc: `lanes %s < …` 의 횟수는 1..16 의 빌드 상수다" % st.var, getattr(st, "tok", None))
            if st.var in self.vars or st.var in self.consts:
                raise DslError("proc: 레인 이름 `%s` 이 이미 있다" % st.var, getattr(st, "tok", None))
            self._lanes_outer_writes(st.body.stmts, {st.var})
            outer_next = getattr(self, "next_sites", None)
            for ln in range(n_):
                snap = (dict(self.vars), list(self.free), list(self.free_slots), set(self._owned), dict(self.clobbered),
                        dict(self.var_w), set(self.ptrvars), dict(self.consts), self.nlet, dict(self.flagvar))
                try:
                    self.consts = dict(self.consts); self.consts[st.var] = ln   # 사본 — 원본 dict 은 다른 패스와 공유된다
                    self.next_sites = []
                    self.w("/* lanes %s = %d */" % (st.var, ln))
                    self.stmts(st.body.stmts, False)
                    for s_ in self.next_sites:
                        self.w("je_patch_fwd(e, %s);" % s_)
                finally:
                    (self.vars, self.free, self.free_slots, self._owned, self.clobbered, self.var_w, self.ptrvars,
                     self.consts, self.nlet, self.flagvar) = snap
                    self.next_sites = outer_next
            return
        if isinstance(st, A.Next):
            if getattr(self, "next_sites", None) is None:
                raise DslError("proc: `next;` 는 `lanes` 안에서만", getattr(st, "tok", None))
            self.next_sites.append(self.emit_jmp())
            return
        if self.device:
            if isinstance(st, (A.Fail, A.Raise, A.Join)):
                raise DslError("proc: 장치 proc 은 실패·폴트·join 을 못 낸다 (§17)", getattr(st, "tok", None))
            if isinstance(st, A.Assign) and isinstance(st.target, A.Index) and st.target.base in ("CPU", "GPR", "KEEP"):
                self.dev_guard(st.target, "`%s[…]` 쓰기" % st.target.base)
        # ★HOST<w>[p] = v · DEV<w>[이름] = v — 호스트 메모리 / 장치 상태 쓰기
        if isinstance(st, A.Assign) and isinstance(st.target, A.Index) and st.target.base in ("HOST", "DEV"):
            tg = st.target
            if tg.base == "HOST":
                w = self.fold(tg.width) if not isinstance(tg.width, int) else tg.width
                if w not in (1, 2, 4):
                    raise DslError("proc: `HOST<w>` 의 폭은 1·2·4 (빌드 상수)", getattr(tg, "tok", None))
            else:
                off, w = self.dev_place(tg)
            m = self.tmp_mark(); pa = self.tmp(); v = self.tmp(pa)
            disp = "0" if tg.base == "HOST" else "(int)%s" % off
            if tg.base == "HOST":
                # ★`HOST<w>[p]` · `HOST<w>[p + 상수]` 이고 p 가 레지스터에 사는 포인터면 그 레지스터 + 변위로 쓴다 (주소를 임시에 안 만든다)
                ae_ = self.expand(tg.arg); base_ = None; dk_ = 0
                if isinstance(ae_, A.Binary) and ae_.op == "+":
                    pe_, oe_ = (ae_.lhs, ae_.rhs) if self.is_ptr(ae_.lhs) else (ae_.rhs, ae_.lhs)
                    ck_ = self.fold(oe_)
                    if ck_ is not None and isinstance(self.expand(pe_), A.Name) and self.expand(pe_).id in self.ptrvars \
                            and -0x80000000 <= ck_ < 0x80000000:
                        base_, dk_ = self.reg_of(pe_), ck_
                elif isinstance(ae_, A.Name) and ae_.id in self.ptrvars:
                    base_ = self.reg_of(ae_)
                if base_ is not None:
                    pa = base_; disp = "%d" % dk_
                else:
                    self.pvalue(tg.arg, pa)
            else:
                b_ = self.dev_base(pa)
                if b_ != pa: self.w("je_mov_rr64(e, %s, %s);" % (pa, b_))
            c = self.fold(st.expr)
            rv_ = self.reg_of(st.expr) if (c is None and not self.is_ptr(st.expr)) else None
            if c is not None: self.w(imm_mov(v, c))
            elif rv_ is not None: v = rv_                  # ★값이 레지스터에 산다 — 그 레지스터에서 곧장 쓴다
            elif w == 8:      self.pvalue(st.expr, v)
            else:             self.value(st.expr, v)
            self.w("je_store_d(e, %s, %d, %s, %s);   /* %s<%d>[…] = … */"
                   % (v, w, pa, disp, tg.base, w))
            self.tmp_release(m)
            return
        if isinstance(st, A.ExprStmt) and isinstance(st.expr, A.Call) and isinstance(st.expr.fn, A.Name) \
                and st.expr.fn.id == "dev_write":
            self.dev_guard(st.expr, "`dev_write`")
            self.dev_call(st.expr, True)
            return
        if self.proc.direct and isinstance(st, (A.Fail, A.Raise, A.Join)):
            raise DslError("proc: `direct` proc 은 실패·폴트·join 을 못 낸다 (셸이 없다)", getattr(st, "tok", None))
        if isinstance(st, A.Return):
            e = self.expand(st.expr) if st.expr is not None else None
            if isinstance(e, A.Call) and isinstance(e.fn, A.Name) and e.fn.id == "dev_read":
                self.dev_guard(e, "`dev_read`")
                self.dev_call(e, False)                      # RSI = 값 (집 복구 «전» 에 옮겼다)
                self.epi_sites.append(self.emit_jmp())
                return
            if isinstance(e, A.Call) and isinstance(e.fn, A.Name) and e.fn.id in self.leaves:
                if self.proc.direct:
                    raise DslError("proc: `direct` proc 은 잎을 못 부른다 (잎은 상태를 돌려준다)", getattr(e, "tok", None))
                self.leaf_call(e)
                return
            if e is not None:
                self.value(e, "JR_RDI")
                self.w("je_mov_rr64(e, JR_RSI, JR_RDI);   /* 반환값 → RSI */")
            self.w(self.zero_edi("상태 0"))
            self.epi_sites.append(self.emit_jmp())
            return
        if isinstance(st, A.Fail):
            self.w("je_mov_imm (e, JR_RDI, 2u);   /* fail — 잎이 폴트를 적었다 */")
            self.epi_sites.append(self.emit_jmp())
            return
        if isinstance(st, A.Join):
            # ★§res-dup ④ — 호스트 포인터를 «빠른 길 자리» 로: RSI = 포인터 · 상태 1
            self.pvalue(st.expr, "JR_RDI")
            self.w("je_mov_rr64(e, JR_RSI, JR_RDI);   /* join: 호스트 포인터 → RSI */")
            self.w("je_mov_imm (e, JR_RDI, 1u);   /* 상태 1 = join */")
            self.epi_sites.append(self.emit_jmp())
            return
        if isinstance(st, A.Assign) and isinstance(st.target, A.Index) and st.target.base == "GPR" \
                and isinstance(self.expand(st.expr), A.StkPlace):
            # ★§stkproc — 스택 읽기(POP) → 집: 손 스택 레시피로 임시에 읽고 폭에 맞춰 집에 옮긴다 (w=2 는 위 16 비트 보존)
            if not getattr(self.proc, "opcall", False):
                raise DslError("proc: `STK` 자리는 `opcall` proc 에서만 (스택 proc — §stkproc)", getattr(st, "tok", None))
            sp_ = self.expand(st.expr)
            if sp_.base != "SP":
                raise DslError("proc: 스택 읽기 자리는 `STK<w>[SS : SP]` 뿐이다", getattr(st, "tok", None))
            w = sp_.width if isinstance(sp_.width, int) else self.fold(sp_.width)
            wt = st.target.width if isinstance(st.target.width, int) else self.fold(st.target.width)
            n_ = self.fold(st.target.arg)
            if w not in (2, 4) or wt != w or n_ not in ALL_HOME or n_ == 4:
                raise DslError("proc: `GPR<w>[n] = STK<w>[SS : SP]` — 폭 2·4 · 같은 폭 · n ∈ 0..7 (ESP 제외)", getattr(st, "tok", None))
            m = self.tmp_mark(); t = "JR_R8"            # R8 = proc 임시 (R11 은 스텁 값 레지스터 · R9/R10 은 지역값 풀)
            if any(h_ == "JR_R8" and nm_ not in self.clobbered for nm_, h_ in self.vars.items()):
                raise DslError("proc: 스택 읽기 임시 R8 에 산 지역값이 있다", getattr(st, "tok", None))
            self.w("if (!jit_proc_stk(e, 3u, %du, %s)) return 0;   /* %s ← STK<%d>[SS : SP] (§stkproc — 스택 스텁 + SP 커밋) */" % (w, t, t, w))
            self.w("je_mov_rr_w(e, %d, %s, %s);   /* 집 ← 값 (폭 %d) */" % (w, ALL_HOME[n_], t, w))
            self.tmp_release(m)
            for nm_, h_ in self.vars.items():
                if isinstance(h_, str) and not self.is_slot(h_) and h_ in ("JR_RSI", "JR_RDI", "JR_R11"):
                    self.clobbered[nm_] = "스택 스텁 (`STK`)"
            self.stk_used = True
            return
        if isinstance(st, A.ExprStmt) and isinstance(st.expr, A.Call) and isinstance(st.expr.fn, A.Name) and st.expr.fn.id == "spadd":
            # ★§stkproc — SP += w (SS.D 접기, 플래그 무관)
            if not getattr(self.proc, "opcall", False) or len(st.expr.args) != 1:
                raise DslError("proc: `spadd(w)` 는 스택 proc 에서 인자 하나", getattr(st, "tok", None))
            w = self.fold(st.expr.args[0])
            if w not in (2, 4):
                raise DslError("proc: `spadd` 의 폭은 2·4 (빌드 상수)", getattr(st, "tok", None))
            self.w("if (!jit_proc_spadd(e, %du)) return 0;   /* SP += %d (SS.D) */" % (w, w))
            for nm_, h_ in self.vars.items():
                if isinstance(h_, str) and not self.is_slot(h_) and h_ in ("JR_RSI", "JR_RDI"):
                    self.clobbered[nm_] = "spadd"
            self.stk_used = True
            return
        if isinstance(st, A.Assign) and isinstance(st.target, A.StkPlace):
            # ★§stkproc — 스택 쓰기 = 손 스택 레시피(PUSH) 를 부른다 (부팅·지연 굽기 — `jit_proc_stk`, k 는 런타임 칸).  값은 레지스터로:
            #   집이면 그 집 그대로 (proc 은 집을 안 빌린다 — 아래 검사) · 아니면 임시에 계산.
            if not getattr(self.proc, "opcall", False):
                raise DslError("proc: `STK` 자리는 `opcall` proc 에서만 (스택 proc — §stkproc)", getattr(st, "tok", None))
            tg = st.target
            if tg.base != "SP":
                raise DslError("proc: 스택 쓰기 자리는 `STK<w>[SS : SP]` 뿐이다", getattr(st, "tok", None))
            w = tg.width if isinstance(tg.width, int) else self.fold(tg.width)
            if w not in (2, 4):
                raise DslError("proc: `STK<w>` 의 폭은 2·4", getattr(st, "tok", None))
            src = self.expand(st.expr)
            m = self.tmp_mark()
            if isinstance(src, A.Index) and src.base == "GPR":
                n_ = self.fold(src.arg)
                if n_ not in ALL_HOME:
                    raise DslError("proc: `GPR<w>[n]` 의 n 은 0..7", getattr(st, "tok", None))
                reg = ALL_HOME[n_]
            else:
                reg = self.tmp()
                self.value(src, reg)
            self.w("if (!jit_proc_stk(e, 4u, %du, %s)) return 0;   /* STK<%d>[SS : SP] ← … (§stkproc — 스택 스텁 + SP 커밋) */" % (w, reg, w))
            self.tmp_release(m)
            for nm_, h_ in self.vars.items():   # 스택 스텁이 깨는 것은 RSI·RDI·R11 뿐 (R8~R10 은 var 판 썽크·셸이 지킨다 · RCX 는 스텁이 대피)
                if isinstance(h_, str) and not self.is_slot(h_) and h_ in ("JR_RSI", "JR_RDI", "JR_R11"):
                    self.clobbered[nm_] = "스택 스텁 (`STK`)"
            self.stk_used = True
            return
        if isinstance(st, A.Assign) and isinstance(st.target, A.Index) and st.target.base in ("CPU", "GPR"):
            m = self.tmp_mark(); t = self.tmp()
            c = self.fold(st.expr)
            if c is not None: self.w(imm_mov(t, c))
            else:             self.value(st.expr, t)
            if st.target.base == "GPR":
                self.w("je_mov_rr_w(e, 4, %s, %s);   /* 게스트 레지스터 (집) ← 값 — proc 의 정의된 쓰기 */" % (self.gpr_home(st.target), t))
            else:
                off, fw = self.cpu_place(st.target)
                self.w("je_store_d(e, %s, %d, JR_BASE, (int)%s);   /* CPU<%d>[%s] */" % (t, fw, off, fw, st.target.arg.id))
            self.tmp_release(m)
            return
        if isinstance(st, A.Assign) and isinstance(st.target, A.Index) and st.target.base == "KEEP":
            w, i = self.keep_w(st.target), self.keep_i(st.target)
            m = self.tmp_mark(); t = self.tmp()
            c = self.fold(st.expr)
            if c is not None:  self.w(imm_mov(t, c))
            elif w == 8:       self.pvalue(st.expr, t)
            else:              self.value(st.expr, t)
            self.w("je_store_d(e, %s, 8, JR_BASE, JIT_PKEEP_DISP(%d));   /* KEEP<%d>[%d] = … (8 B, 0 확장) */" % (t, i, w, i))
            self.tmp_release(m)
            return
        if isinstance(st, A.Raise):
            vec = st.vec.lstrip("#")
            if vec not in FAULT_VEC_PROC:
                raise DslError("proc: `raise #%s` 는 아직 못 낸다 (GP·SS·AC)" % vec, getattr(st, "tok", None))
            err = self.fold(st.err) if st.err is not None else 0
            if err is None:
                raise DslError("proc: 오류 코드는 빌드 상수여야 한다", getattr(st, "tok", None))
            # 옛 느린 길과 «같은 겹»(pm_fault)으로 적는다 — 전달 경로가 갈리지 않게.  폴트 길이라 잎 비용은 무관.
            #   RSI = lin 그대로(첫 인자), RDX = 벡터, RCX = 오류 코드.
            segn = ["ES", "CS", "SS", "DS", "FS", "GS"].index(self.segcase) if self.segcase else 0xF
            self.home_save()
            self.w("je_mov_imm (e, JR_RDX, %du); je_mov_imm (e, JR_RCX, 0x%Xu);   /* raise #%s (err | seg<<16 | w<<20) */"
                   % (FAULT_VEC_PROC[vec], ((err & 0xFFFF) | (segn << 16) | (int(self.axbind.get("w", 0)) << 20)) & 0xFFFFFFFF, vec))
            self.w("je_mov_rr64(e, JR_RDI, JR_BASE);")
            self.w("je_movabs(e, JR_RAX, JIT_C_ADDR(leaf_raise));   /* §jit-abi */")
            self.w("je_call_reg(e, JR_RAX);   /* leaf_raise(c, lin, vec, err) — pm_fault */")
            self.home_restore()
            self.w("je_mov_imm (e, JR_RDI, 2u);   /* 상태 2 = 실패 */")
            self.epi_sites.append(self.emit_jmp())
            return
        if isinstance(st, A.Let):
            c = self.fold(st.expr)
            if c is not None and not st.mutable and not self.is_ptr(st.expr):
                # 빌드 상수 `let` — 레지스터를 안 잡고 상수로 접는다 (`let` 은 다시 안 쓰인다).  잎 인자면 `mov imm` 하나.
                self.consts = dict(self.consts); self.consts[st.name] = c & 0xFFFFFFFF
                return
            if self.is_ptr(st.expr):
                self.ptrvars.add(st.name)
                h = self.alloc_var(st.name)
                if self.is_slot(h):
                    m = self.tmp_mark(); t = self.tmp()
                    self.pvalue(st.expr, t)
                    self.w("je_store_d(e, %s, 8, JR_BASE, JIT_PSCR_DISP(%d));" % (t, h[1]))
                    self.tmp_release(m)
                else:
                    self.pvalue(st.expr, h)
                return
        if isinstance(st, A.If):
            c = self.fold(st.cond)
            if c is not None:
                taken = st.then if c else st.els
                if taken is not None:
                    self.stmts(taken.stmts, tail)
                return
        CalcGen.stmt(self, st, tail)

    # ── 진입점 — 프롤로그·몸·에필로그 ─────────────────────────────────────────
    def run_device(self):
        """★§17 — 장치 proc: 인자 = RSI(ctx) R9(내부 주소) R10(값) → 스택 틀의 칸.  vcpu 를 모른다(`w` 가 검사).
        RBX·R12~R15·RBP 를 안 만지므로 SysV 의 callee-saved 를 지킨다 — C 썽크가 RBP 없이 `jmp` 로 넘길 수 있다.
        몸은 폭 w 접근 «전체» 를 서술한다 — 바이트 반복은 몸 안의 `lanes` (`return` 은 언제나 proc 의 끝)."""
        self.sites = []
        body = []
        saved_out = self.out
        self.out = body
        for (r_, k_) in self.dev_entry:
            self.w("je_store_d(e, %s, 8, JR_BASE, JIT_LET_DISP(%d));   /* 인자 → 칸 */" % (r_, k_))
        self.epi_sites = []
        self.stmts(self.body, True)
        for s_ in self.epi_sites:
            self.w("je_patch_fwd(e, %s);" % s_)
        self.out = saved_out
        # 틀: 칸 n 개 · 진입 RSP ≡ 8 (mod 16) → `sub rsp, S` 뒤 정렬 (S ≡ 8) — 잎 호출이 정렬된 채로 나간다
        n = max(getattr(self.be, "let_max", 0), self.nlet, 1)
        S = 8 * n
        if S % 16 == 0: S += 8
        self.w("/* §17 장치 proc 프롤로그 — 스택 틀 %d B (칸 %d) · 빌린 집 %s */" % (S, n, sorted(self.borrowed) or "없음"))
        self.w("je_alu_ri(e, JALU_SUB, 8, JR_RSP, %du);" % S)
        for n_ in sorted(self.borrowed):
            self.w("je_store_d(e, %s, 8, %s);   /* §borrow — 빌린 집 대피 */" % (ALL_HOME[n_], self.home_slot(n_)))
        self.check_homes(body)
        self.out.extend(self.expand_marks(body))
        self.w("/* §17 장치 proc 에필로그 */")
        for n_ in sorted(self.borrowed):
            self.w("je_load_d(e, %s, 8, %s);   /* §borrow — 빌린 집 복구 */" % (ALL_HOME[n_], self.home_slot(n_)))
        self.w("je_alu_ri(e, JALU_ADD, 8, JR_RSP, %du);" % S)
        self.w("je_u8(e, 0xC3);   /* ret */")
        return self.out

    def zero_edi(self, why):
        """상태 0 — `flagsafe` proc 은 `xor` 대신 `mov` (게스트 플래그를 안 깬다)."""
        if getattr(self.proc, "flagsafe", False):
            return "je_mov_imm (e, JR_RDI, 0u);   /* %s (flagsafe — mov) */" % why
        return "je_alu_rr(e, JALU_XOR, 4, JR_RDI, JR_RDI);   /* %s */" % why

    # ★§flagsafe — 낸 줄에서 «플래그를 깰 수 있는» 조립 호출이 있으면 거절 (속성이 틀리면 빌드가 멈춘다 — 조용히 게스트 플래그를 깨지 않게).
    #   허용 = calc 의 플래그 중립 목록 + proc 이 플래그 무관하게 내는 것 (스택 스텁 · 원시 바이트(lea rsp · ret · jcc) · 점프 패치).
    FLAGSAFE_EXTRA = {"jit_proc_stk", "jit_proc_spadd", "je_u8", "je_u32", "je_patch_fwd", "je_jmp_fwd", "je_jcc_fwd", "je_mov_imm"}
    def check_flagsafe(self, lines):
        from .calc import FLAG_NEUTRAL_CALLS, _CALL_RE
        for ln in lines:
            code = ln.split("/*")[0]
            for fn in _CALL_RE.findall(code):
                if fn not in FLAG_NEUTRAL_CALLS and fn not in self.FLAGSAFE_EXTRA:
                    raise DslError("proc `%s`: `flagsafe` 인데 플래그를 깰 수 있는 `%s` 를 낸다" % (self.proc.name, fn), self.proc.tok)

    def run(self):
        if self.device:
            return self.run_device()
        self.sites = []
        body = []
        saved_out = self.out
        self.out = body
        for (pi_, k_) in getattr(self, "parg_copies", []):
            self.w("je_load_d(e, JR_R11, 8, JR_BASE, JIT_PARG_DISP(%d));" % pi_)
            self.w("je_store_d(e, JR_R11, 8, JR_BASE, JIT_LET_DISP(%d));   /* 인자 %d ← parg */" % (k_, pi_ + 2))
        self.stmts(self.body, True)
        # 몸이 끝까지 떨어지면 «값 없는 정상» — 상태 0
        self.w(self.zero_edi("떨어짐 = 정상 (값 없음)"))
        self.out = saved_out
        # 프롤로그
        # ★§dev-direct — 셸 없이 자리가 부른다: 진입 RSP ≡ 8 (자리 RSP ≡ 0 + 반환 주소) → 8 내려 C 호출 정렬을 맞춘다.
        #   부른 쪽 var(R8~R10)는 셸 대신 여기서 — 축 `vars` 가 LIVE 면 (자리가 `JIT_MEMF_NOVAR` 로 고른다).
        direct = self.proc.direct
        save = []                     # ★집은 대피하지 않는다 (풀이 아니다) — C 호출 괄호가 그 갈래에서만
        if direct:
            vb = self.axbind.get("vars")
            if vb not in ("LIVE", "DEAD"):
                raise DslError("proc: `direct` proc 은 축 `vars: varsx{LIVE|DEAD}` 를 가져야 한다", self.proc.tok)
            if vb == "LIVE":
                save = [(0, "JR_R8"), (1, "JR_R9"), (2, "JR_R10")]
            self.w("/* §dev-direct 프롤로그 — 스택 정렬%s */" % (" · var 셋 대피" if vb == "LIVE" else ""))
            self.w("je_alu_ri(e, JALU_SUB, 8, JR_RSP, 8u);")
        elif getattr(self.proc, "opcall", False):
            # ★§opcall — 셸 없이 자리가 `call` 로 부른다 (평범한 call/ret 쌍 — RSB 가 맞는다): 진입 RSP ≡ 8 → 8 내려 C 호출 정렬.
            #   bail 은 깊이를 안 센다 — 공용 기계·proc 의 출구가 RSP 를 vcpu `exit_rsp` 칸에서 되돌린다 (§exit-rsp).
            #   블록이 부른 자리는 [exit_rsp−8] 이다 (proc 이 몇 겹이든 바깥 호출) — 폴트 처리기가 거기서 찾는다 (`jit_stkproc_win_fault`).
            #   부른 쪽 var(R8~R10)는 자리가 «호출 뒤에 읽힐 때만» 대피한다 (컴파일러 — §opcall-novar).
            #   k 는 넘기지 않는다 — bail 은 표지(JIT_K_RT)로 나가고 C 가 블록의 proc 호출 자리 표에서 찾는다 (§prc-k).
            self.w("/* §opcall 프롤로그 — 스택 정렬 (플래그 무관) */")
            self.w("je_u8(e, 0x48); je_u8(e, 0x8D); je_u8(e, 0x64); je_u8(e, 0x24); je_u8(e, 0xF8);   /* lea rsp,[rsp-8] */")
        else:
            self.w("/* §proc 프롤로그 — 대피 없음 (집은 풀이 아니다 · var R8~R10 은 셸이 — §novar) */")
        for i, r in save:
            self.w("je_store_d(e, %s, 8, JR_BASE, JIT_PSAVE_DISP(%d));" % (r, i))
        for n_ in sorted(self.borrowed):
            self.w("je_store_d(e, %s, 8, %s);   /* §borrow — 빌린 집 대피 */" % (ALL_HOME[n_], self.home_slot(n_)))
        if getattr(self, "stk_used", False) and self.borrowed:
            raise DslError("proc `%s`: 스택 proc 은 집을 빌릴 수 없다 (스텁 bail 이 집 산 채로 나간다 — 빌린 집이면 게스트 값이 아니다)" % self.proc.name, self.proc.tok)
        self.check_homes(body)
        self.out.extend(self.expand_marks(body))
        # 에필로그 — `return`/`fail`/`raise` 의 점프가 여기로
        for s in self.epi_sites:
            self.w("je_patch_fwd(e, %s);" % s)
        self.w("/* §proc 에필로그 — 대피 복구 · ret */")
        for i, r in save:
            self.w("je_load_d(e, %s, 8, JR_BASE, JIT_PSAVE_DISP(%d));" % (r, i))
        for n_ in sorted(self.borrowed):
            self.w("je_load_d(e, %s, 8, %s);   /* §borrow — 빌린 집 복구 */" % (ALL_HOME[n_], self.home_slot(n_)))
        if direct:
            self.w("je_alu_ri(e, JALU_ADD, 8, JR_RSP, 8u);")
            self.w("je_u8(e, 0xC3);   /* ret → 자리 */")
        elif getattr(self.proc, "opcall", False):
            # ★§opcall 에필로그 — 상태 ≥2(폴트를 적었다)면 셸이 하던 bail 을 여기서: k 로 C 에 (RSP 는 출구가 exit_rsp 칸에서).
            self.w("je_u8(e, 0x48); je_u8(e, 0x8D); je_u8(e, 0x64); je_u8(e, 0x24); je_u8(e, 0x08);   /* lea rsp,[rsp+8] */")
            if proc_can_fail(self.proc, self.leaves):
                self.w("{ UINT32 f_;")
                self.w("  je_alu_ri(e, JALU_CMP, 4, JR_RDI, 2u);")
                self.w("  f_ = je_jcc_fwd(e, 0x3);   /* jae → bail */")
                self.w("  je_u8(e, 0xC3);   /* ret → 자리 (RSI = 결과) */")
                self.w("  je_patch_fwd(e, f_);   /* bail — 출구가 RSP 를 exit_rsp 칸에서 되돌린다 (§exit-rsp) */")
                self.w("  je_mov_imm (e, JR_RSI, JIT_K_RT);   /* esi = k 표지 — C 가 블록의 proc 호출 자리 표에서 찾는다 (§prc-k) */")
                self.w("  je_exit_cyc_dyn(e);")
                self.w("  je_exit_to_c(e, TRUE); }   /* 집 산 채 → ret */")
            else:
                self.w("je_u8(e, 0xC3);   /* ret → 자리 */")
        else:
            self.w("je_u8(e, 0xC3);   /* ret → 셸 */")
        if getattr(self.proc, "flagsafe", False):
            self.check_flagsafe(self.out)
        return self.out
