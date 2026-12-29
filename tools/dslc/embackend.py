"""dslc emitter C 백엔드 — proc 방출 함수를 낸다 (build/dsl_*_emit.inc).

★산출물은 부팅에 굽는 proc 의 방출 함수뿐이다.  자리 레인 proc(A.PlaceProc)은
특수화마다 몸을 렌더하고 proc 이 그 몸을 가져간다; 값 레인(calc) proc 은
`proc.py`/`calc.py` 가 내린다.  L0 의 `je_*` 를 그대로 쓴다.

★**이 백엔드는 L2 셰이프를 «인식» 한다**: 자원 읽기 N개 → 계산 하나 → 되쓰기
하나(선택).  그 밖의 본문은 «틀린 코드를 내지 않고» 빌드를 세운다.
"""

import itertools
import os
import re

from .lexer import DslError
from . import dslast as A
from . import calc
from .check import PRIMS, INFIX_PRIM, ARITH_FLAGS, Checker, WIDTHS
from . import layout

# ★★프리미티브 → «겹 이름».  ★컴파일러는 겹의 **본체를 모른다** — 이름만 안다.
#   본체는 C 쪽(`jit_helper_prim.inc` · jit.c · handlers.c · fpu.c)이고 주소는
#   재배치 심볼(`jit_syms.inc`)로 풀린다.
#   ★**비었다** — 겹은 전부 `PRIM_EMIT` 에 `form="callprim"` 으로 «손으로» 적혀 있다.
PRIM_HELPER = {}
# ★거절이 «어느 폴트» 인가 — `refuses` 의 값이 이 표를 고른다.  err = -1 은 「에러코드
#   없음」이다 (#DE · #UD · #BR), 0 은 #GP(0) 처럼 0 을 미는 부류.
FAULT_VEC = {"DE": (0, -1), "GP": (13, 0), "UD": (6, -1), "BR": (5, -1)}


def member_undefs(mem):
    """멤버 본문의 `FLAG.x = undef(…)` 선언들."""
    out = []
    for st in mem.body:
        if isinstance(st, A.Assign) and isinstance(st.target, A.Field) \
                and isinstance(st.target.base, A.Name) and st.target.base.id == "FLAG" \
                and isinstance(st.expr, A.Undef):
            out.append((st.target.name, st.expr, mem.tok))
    return out

# 프리미티브 → 호스트 emit.
#   rr/ri   = 결과를 쓰는 형태 (JALU_* 인덱스, je_alu_rr/je_alu_ri)
#   flag_rr / flag_ri
#           = ★결과가 «죽은» 때의 플래그 전용 형태.  CMP 는 SUB 의, TEST 는 AND 의
#             그것이다 — 즉 emit_cmp 가 따로 있어야 했던 이유가 여기서 **유도된다**
#             (되쓰기 없음 → 플래그 전용 형태).  없으면 그 특수화를 거절한다.
#   cf_in   = 호스트 CF 를 미리 세워야 하는가 (FLAG.CF 읽기)
PRIM_EMIT = {
    "add":  dict(alu="JALU_ADD", flag_alu=None,       test=False, cf_in=False),
    "or":   dict(alu="JALU_OR",  flag_alu=None,       test=False, cf_in=False),
    "adc":  dict(alu="JALU_ADC", flag_alu=None,       test=False, cf_in=True),
    "sbb":  dict(alu="JALU_SBB", flag_alu=None,       test=False, cf_in=True),
    "and":  dict(alu="JALU_AND", flag_alu="TEST",     test=False, cf_in=False),
    "sub":  dict(alu="JALU_SUB", flag_alu="JALU_CMP", test=False, cf_in=False),
    "xor":  dict(alu="JALU_XOR", flag_alu=None,       test=False, cf_in=False),
    # ── 시프트 — 호스트 형태가 «그룹 2» 다 (je_shift_ri, C0/C1 /sub) ─────────
    #
    # ★`sub` 는 x86 인코딩의 /r 필드다.  `…1` 과 `…n` 이 **같은 `sub`** 인 것이
    #   요점이다: 카운트 계급은 «플래그 규칙» 만 가르고 **나가는 바이트는 같다**.
    #   그래서 바이트 게이트가 둘을 한 번에 문다.
    # ★`flag_alu` 가 None 이다 — 「결과가 죽은」 시프트 형태는 x86 에 없다.
    #   그런 특수화가 생기면 백엔드가 «틀린 코드 대신» 빌드를 세운다.
    "shl":  dict(alu=None, flag_alu=None, test=False, cf_in=False, form="shift", sub=4),
    "shr":  dict(alu=None, flag_alu=None, test=False, cf_in=False, form="shift", sub=5),
    "sar":  dict(alu=None, flag_alu=None, test=False, cf_in=False, form="shift", sub=7),
    # ★CL 계급 — 같은 `sub`, 다른 «플래그 커밋» (아래 emit_cond_tail).
    "shlv": dict(alu=None, flag_alu=None, test=False, cf_in=False, form="shift", sub=4),
    "shrv": dict(alu=None, flag_alu=None, test=False, cf_in=False, form="shift", sub=5),
    "sarv": dict(alu=None, flag_alu=None, test=False, cf_in=False, form="shift", sub=7),
    # ── 회전 — 같은 호스트 형태(그룹 2), `sub` 가 0~3 ─────────────────
    # ★RCL/RCR 의 `cf_in` 이 `adc`/`sbb` 와 «같은 기구» 다.  본문 앞에서 잔류를
    #   비우므로 생성되는 `if (!*flags_live) je_load_cf(…)` 는 언제나 참이고,
    #   손으로 쓴 `emit_shift` 의 무조건 `je_load_cf` 와 바이트가 같다.
    "rol":  dict(alu=None, flag_alu=None, test=False, cf_in=False, form="shift", sub=0),
    "rolv": dict(alu=None, flag_alu=None, test=False, cf_in=False, form="shift", sub=0),
    "ror":  dict(alu=None, flag_alu=None, test=False, cf_in=False, form="shift", sub=1),
    "rorv": dict(alu=None, flag_alu=None, test=False, cf_in=False, form="shift", sub=1),
    "rcl":  dict(alu=None, flag_alu=None, test=False, cf_in=True,  form="shift", sub=2),
    "rclv": dict(alu=None, flag_alu=None, test=False, cf_in=True,  form="shift", sub=2),
    "rcr":  dict(alu=None, flag_alu=None, test=False, cf_in=True,  form="shift", sub=3),
    "rcrv": dict(alu=None, flag_alu=None, test=False, cf_in=True,  form="shift", sub=3),
    # ── 한 자리 (INC/DEC/NOT/NEG) ─────────────────────────────────────────────
    # ★INC/DEC 의 CF 보존은 호스트 `inc`/`dec` 가 그대로 지킨다 — 판정은 `native_flags`
    #   (§flags-native) 가 사실 둘(PRIMS · HOST_FLAGS)에서 유도한다.
    "inc": dict(alu=None, flag_alu=None, test=False, cf_in=True,  form="unary",
                je="je_inc"),
    "dec": dict(alu=None, flag_alu=None, test=False, cf_in=True,  form="unary",
                je="je_dec"),
    "inv": dict(alu=None, flag_alu=None, test=False, cf_in=False, form="unary",
                je="je_not"),
    "neg": dict(alu=None, flag_alu=None, test=False, cf_in=False, form="unary",
                je="je_neg"),
    # ── 곱셈 — ★호스트 형태가 «둘» 이고 즉치 폼이 **세 자리**다 ───────────────
    #   `imul r, r/m`   (0F AF)  → je_imul_rr (rr 자리)
    #   `imul r, r/m, i` (69/6B) → je_imul_rri — ★목적지가 원천과 «다른 자리» 라
    #                              rr 형태와 달리 dst 를 미리 안 싣는다.
    # ★우리 선언(SF/ZF/AF/PF 보존 — 규격상 미정의를 비결정으로 두지 않는다)이 호스트 사실(미정의)과 달라 `native_flags` 가 거짓 —
    #   커밋 마스크가 `preserves` 의 여집합(0x801)으로 «유도» 되는 부분 커밋이다.
    "imul": dict(alu=None, flag_alu=None, test=False, cf_in=False, form="imul"),
    # ── 넓히는 곱 (1-피연산자) — ★호스트 형태가 `F6/F7 /sub` 다 ──────────────
    #   `sub` 는 x86 인코딩의 /r 필드: 4 = MUL, 5 = IMUL.  ★게스트의 그것과 **같다**
    #   — 호스트가 x86 이라 누산기·결과 레지스터까지 그대로 겹친다.  그래서 낼 것이
    #   `/sub` 하나뿐이고, 폭 1 과 폭 2·4 가 **같은 바이트**를 낸다 (갈리는 것은
    #   되쓰기 자리 수이고 그건 DSL 이 자리로 적었다).
    "mulx":   dict(alu=None, flag_alu=None, test=False, cf_in=False,
                   form="muldiv", sub=4),
    "imulx":  dict(alu=None, flag_alu=None, test=False, cf_in=False,
                   form="muldiv", sub=5),
    "mulx8":  dict(alu=None, flag_alu=None, test=False, cf_in=False,
                   form="muldiv", sub=4),
    "imulx8": dict(alu=None, flag_alu=None, test=False, cf_in=False,
                   form="muldiv", sub=5),
    # ── 나눗셈 (1-피연산자) — ★호스트 `div/idiv` 폼 (`je_div_res_proc`) ──
    #   곱과 같은 이유로 누산기·결과가 집 그대로다 (RDX:RAX).  갈리는 것은 «거절»(#DE:
    #   제수 0 · 몫 넘침)과 플래그 무늬(SF·ZF·PF 지움 · AF 세움, CF·OF 보존 — 파일에
    #   직접 쓴다 → `skip_commit`).  제수는 ESI 에 0 확장으로 싣고 (자리표시자
    #   한 명령), 나머지는 C 쪽 한 함수가 낸다.
    "divx":   dict(alu=None, flag_alu=None, test=False, cf_in=False,
                   form="hdiv", sgn=0, hostf=set(), skip_commit=True, dead_ok=True),
    "idivx":  dict(alu=None, flag_alu=None, test=False, cf_in=False,
                   form="hdiv", sgn=1, hostf=set(), skip_commit=True, dead_ok=True),
    "divx8":  dict(alu=None, flag_alu=None, test=False, cf_in=False,
                   form="hdiv", sgn=0, hostf=set(), skip_commit=True, dead_ok=True),
    "idivx8": dict(alu=None, flag_alu=None, test=False, cf_in=False,
                   form="hdiv", sgn=1, hostf=set(), skip_commit=True, dead_ok=True),
    # ── 부호 확장 ────────────────────────────────────────────────────────────
    # ★`sx` 의 **목적지 폭을 여기 안 적는다** — 되쓰기 «자리» 가 이미 그 폭이다
    #   (`fixed<2>(0)` 이 AX).  적으면 같은 사실의 둘째 사본이 된다.
    # ★`clobbers_flags` = 「이 호스트 형태가 EFLAGS 를 깬다」.  플래그를 하나도
    #   «내지» 않는데도 잔류를 먼저 비워야 하는 유일한 이유이고, 의미론이 아니라
    #   emit 의 사실이라 여기 산다.
    "sx":   dict(alu=None, flag_alu=None, test=False, cf_in=False, form="movx",
                 sign=True, memcat="LOAD"),
    "sxhi": dict(alu=None, flag_alu=None, test=False, cf_in=False, form="sxhi",
                 clobbers_flags=True),
    # ── 폭 확장의 나머지 절반 (MOVZX) — ★`sign` 하나가 갈린다 ──────────
    #
    # ★호스트가 게스트와 «같은 명령» 을 갖고 있어 낼 것이 하나다 (0F B6/B7 ↔
    #   0F BE/BF).  ∴ `zx` 와 `sx` 는 **같은 form** 이고 `sign` 만 다르다 —
    #   그 사실이 표에 한 줄로 선다.  ★`clobbers_flags` 를 안 적는다: movzx/movsx
    #   는 EFLAGS 를 안 깬다 (CWD/CDQ 의 SAR/SHR 과 갈리는 자리).
    "zx":   dict(alu=None, flag_alu=None, test=False, cf_in=False, form="movx",
                 sign=False, memcat="LOAD"),
    # ── 비트 하나 (BT/BTS/BTR/BTC) — 호스트에 그대로 있다 (0F A3/AB/B3/BB · 0F BA)
    #
    # ★비트 번호가 레지스터냐 즉치냐로 인코딩이 갈린다 — 시프트의 imm8/CL 과 같은
    #   모양이라 `rcx_is_imm` 판정을 그대로 쓴다.
    # ★CF 만 «우리 것» 이고 ZF 는 보존이다 (PRIMS).  나머지 넷(OF·SF·AF·PF)은 규격상
    #   미정의인데, **호스트 BT 도 그 넷을 안 쓴다** — 그래서 병합하면 실리콘의 답이
    #   아니라 JIT 자신의 잔재가 들어간다.  정본(ih_bt_family)도 CF 만 쓰고 나머지를
    #   보존하므로 `hostf` 로 그 사실을 밝힌다.  ★대비: 시프트는 미정의여도 호스트가
    #   실제로 쓰므로 그대로 병합하는 것이 맞다 (거기엔 `hostf` 가 없다).
    # ★종결자 (`flow.dsl`) — 손으로 쓴 겹 (`handlers.c`, 정본 `ih_*` 를 «부른다»).
    #   `ret="bail"` + `face`: 반환값은 물러남, 새 rip 은 `g_dsl_res2[0]`.  폭은 `warg`.
    "swint":  dict(alu=None, flag_alu=None, test=False, cf_in=False, form="callprim",
                   helper="jit_helper_swint", ret="bail", face=True, abi_args=True, warg=True,
                   hostf=set(), skip_commit=True, dead_ok=True),
    "iret":   dict(alu=None, flag_alu=None, test=False, cf_in=False, form="callprim",
                   helper="jit_helper_iret", ret="bail", face=True, abi_args=True, warg=True,
                   hostf=set(), skip_commit=True, dead_ok=True),
    "rsm":    dict(alu=None, flag_alu=None, test=False, cf_in=False, form="callprim",
                   helper="jit_helper_rsm", ret="bail", face=True, abi_args=True, warg=True,
                   hostf=set(), skip_commit=True, dead_ok=True),
    "retf":   dict(alu=None, flag_alu=None, test=False, cf_in=False, form="callprim",
                   helper="jit_helper_retf", ret="bail", face=True, abi_args=True, warg=True,
                   hostf=set(), skip_commit=True, dead_ok=True),
    "callf":  dict(alu=None, flag_alu=None, test=False, cf_in=False, form="callprim",
                   helper="jit_helper_callf", ret="bail", face=True, abi_args=True, warg=True,
                   hostf=set(), skip_commit=True, dead_ok=True),
    "jmpf":   dict(alu=None, flag_alu=None, test=False, cf_in=False, form="callprim",
                   helper="jit_helper_jmpf", ret="bail", face=True, abi_args=True, warg=True,
                   hostf=set(), skip_commit=True, dead_ok=True),
    "callfi": dict(alu=None, flag_alu=None, test=False, cf_in=False, form="callprim",
                   helper="jit_helper_callfi", ret="bail", face=True, abi_args=True, warg=True,
                   hostf=set(), skip_commit=True, dead_ok=True),
    "jmpfi":  dict(alu=None, flag_alu=None, test=False, cf_in=False, form="callprim",
                   helper="jit_helper_jmpfi", ret="bail", face=True, abi_args=True, warg=True,
                   hostf=set(), skip_commit=True, dead_ok=True),
    # ★ENTER — 값 인수 둘(alloc · level) + 폭.  규칙은 `handlers.c`
    #   `enter_frame` 한 벌 (정본 `ih_enter` 와 같은 함수).
    "enter": dict(alu=None, flag_alu=None, test=False, cf_in=False, form="callprim",
                  helper="jit_helper_enter", ret="bail", abi_args=True, warg=True,
                  hostf=set(), skip_commit=True, dead_ok=True),
    # ── ★★네이티브 x87 (reg-form 패스스루) ──────────
    #
    # 낼 것은 **게스트의 두 바이트 그대로**다 (옵코드 | ModRM<<8 로 한 즉치에
    # 실려 온다).  64비트 모드에서 D8..DF 의 reg 인코딩이 게스트의 것과 같고,
    # 같은 실리콘이 계산하므로 초월함수·C1·비정규수까지 정의상 일치한다.
    #
    # ★`fp` = 「이 호스트 형태는 **게스트 FP 가 호스트 FPU 에 얹혀 있어야** 돌고,
    #   얹은 채로 나간다」.  `clobbers_flags` 와 같은 부류다 — 의미론이 아니라
    #   **emit 의 사실**이라 여기 산다.
    # ★`hostf=set()` — 호스트 산술 플래그를 하나도 안 낸다 (PLAIN 만 든다).
    "x87": dict(alu=None, flag_alu=None, test=False, cf_in=False, form="x87",
                fp=True, owns_operands=True, hostf=set(), skip_commit=True, dead_ok=True),
    # ★★mem-form — reg-form 과 «같은 두 바이트» 를 내되, 그 앞에 피연산자의
    #   **호스트 주소**를 세우는 코드 구멍(레시피 9)이 선다.  `owns_operands` 라
    #   일반 적재기가 손을 뗀다 — 둘째 인수는 값이 아니라 재료이므로 레지스터로
    #   실으면 안 된다 (`ioport` 가 포트에 대해 배운 그 자리).
    "x87m": dict(alu=None, flag_alu=None, test=False, cf_in=False, form="x87m",
                 fp=True, owns_operands=True, hostf=set(), skip_commit=True,
                 dead_ok=True),
    # ── ★`simd` (MMX/SSE) — `x87m`/`x87` 의 그 모양.  즉치가 3/4 바이트(+imm8 한 바이트)이고,
    #   게이트 겹(`jit_helper_simd_gate`)이 머리에 선다.  x87 포인터(FOP/FCS/FIP)·대기 트랩은 없다.
    "simd":     dict(alu=None, flag_alu=None, test=False, cf_in=False, form="simd", xmm=0,
                     fp=True, owns_operands=True, hostf=set(), skip_commit=True, dead_ok=True),
    "simd_x":   dict(alu=None, flag_alu=None, test=False, cf_in=False, form="simd", xmm=1,
                     fp=True, owns_operands=True, hostf=set(), skip_commit=True, dead_ok=True),
    "simd_i":   dict(alu=None, flag_alu=None, test=False, cf_in=False, form="simd", xmm=0, imm8=True,
                     fp=True, owns_operands=True, hostf=set(), skip_commit=True, dead_ok=True),
    "simd_xi":  dict(alu=None, flag_alu=None, test=False, cf_in=False, form="simd", xmm=1, imm8=True,
                     fp=True, owns_operands=True, hostf=set(), skip_commit=True, dead_ok=True),
    "simdr":    dict(alu=None, flag_alu=None, test=False, cf_in=False, form="simdr", xmm=0,
                     fp=True, owns_operands=True, hostf=set(), skip_commit=True, dead_ok=True),
    "simdr_x":  dict(alu=None, flag_alu=None, test=False, cf_in=False, form="simdr", xmm=1,
                     fp=True, owns_operands=True, hostf=set(), skip_commit=True, dead_ok=True),
    "simdr_i":  dict(alu=None, flag_alu=None, test=False, cf_in=False, form="simdr", xmm=0, imm8=True,
                     fp=True, owns_operands=True, hostf=set(), skip_commit=True, dead_ok=True),
    "simdr_xi": dict(alu=None, flag_alu=None, test=False, cf_in=False, form="simdr", xmm=1, imm8=True,
                     fp=True, owns_operands=True, hostf=set(), skip_commit=True, dead_ok=True),
    # ★★reg-form 의 나머지 둘 (FCMOVcc · FCOMI) — 바이트는 `x87` 와 같고 **플래그 계약**만 다르다
    #   (x87cc 는 게스트 플래그를 읽고, x87cmp 는 쓴다).
    "x87cc":  dict(alu=None, flag_alu=None, test=False, cf_in=False, form="x87cc",
                   fp=True, owns_operands=True, hostf=set(), skip_commit=True,
                   dead_ok=True),
    "x87cmp": dict(alu=None, flag_alu=None, test=False, cf_in=False, form="x87cmp",
                   fp=True, owns_operands=True, hostf=set(ARITH_FLAGS),
                   skip_commit=True, dead_ok=True),
    # ── ★장치 포트 전송 — «자리» 가 아니라 프리미티브 (사용자 결정).
    #   바이트는 손으로 쓴 정본(jit.c §IN/OUT)에서 한 줄씩 베낀다: 권한 검사 →
    #   rip 전진 → 전송.  ★플래그 워드가 **전부 빌드 상수**라 겹에 새 인수가 없다.
    # ★`owns_operands` — 아래 `form="ioport"` 갈래가 포트를 **자기가 싣는다**
    #   (`_port()` 가 즉치면 `je_mov_imm`, 레지스터면 `je_load` 를 직접 낸다).
    #   그래서 일반 적재기가 미리 실어 둔 값을 **아무도 안 읽는다** — 실측으로
    #   열두 특수화가 죽은 적재를 냈다 (REG 폼은 «값 구멍» 까지 중복).
    "portin":  dict(alu=None, flag_alu=None, test=False, cf_in=False, form="ioport",
                    is_in=True, owns_operands=True,
                    hostf=set(), skip_commit=True, dead_ok=True),
    "portout": dict(alu=None, flag_alu=None, test=False, cf_in=False, form="ioport",
                    is_in=False, owns_operands=True,
                    hostf=set(), skip_commit=True, dead_ok=True),
    # ── ★겹을 «부르는» 형태.  규칙은 C 겹 한 벌에 있고 emitter 는 그것을 부른다.
    #   `ret`:  "fault" = FALSE 면 폴트를 세우고 bail · "bail" = FALSE 면 bail만
    #           · "value" = RAX 가 결과 (일반 기계의 되쓰기가 받는다)
    # ★HLT — 겹이 «기다리고» 새 rip 을 얼굴로 낸다 (`run.c` `jit_helper_hlt`).
    #   종결자 겹과 같은 꼴(`ret="bail"` + `face` + `warg`) — 물러나면 rip 은
    #   F4 에 남고 VM 이 이어받는다.
    "halt":   dict(alu=None, flag_alu=None, test=False, cf_in=False, form="callprim",
                   helper="jit_helper_hlt", ret="bail", face=True, abi_args=True, warg=True,
                   hostf=set(), skip_commit=True, dead_ok=True),
    # ★★모드 조회 — 겹이 «아니다».  `jit_cpu_t` 한 필드를 읽고 끝난다.
    #   그래서 절대 주소가 안 굽히고, 뜨거운 자리에서 CALL 도 없다.
    "cpl":  dict(alu=None, flag_alu=None, test=False, cf_in=False, form="modeq",
                 disp="JIT_CPL_OFF", w=1, shift=0, mask=3, hostf=set(),
                 skip_commit=True, dead_ok=True),
    "iopl": dict(alu=None, flag_alu=None, test=False, cf_in=False, form="modeq",
                 disp="JIT_RFLAGS_OFF", w=4, shift=12, mask=3, hostf=set(),
                 skip_commit=True, dead_ok=True),
    "pe":   dict(alu=None, flag_alu=None, test=False, cf_in=False, form="modeq",
                 disp="JIT_CR0_OFF", w=4, shift=0, mask=1, hostf=set(),
                 skip_commit=True, dead_ok=True),
    "v86":  dict(alu=None, flag_alu=None, test=False, cf_in=False, form="modeq",
                 disp="JIT_RFLAGS_OFF", w=4, shift=17, mask=1, hostf=set(),
                 skip_commit=True, dead_ok=True),
    "vme":  dict(alu=None, flag_alu=None, test=False, cf_in=False, form="modeq",
                 disp="JIT_CR4_OFF", w=4, shift=0, mask=1, hostf=set(),
                 skip_commit=True, dead_ok=True),
    "pvi":  dict(alu=None, flag_alu=None, test=False, cf_in=False, form="modeq",
                 disp="JIT_CR4_OFF", w=4, shift=1, mask=1, hostf=set(),
                 skip_commit=True, dead_ok=True),
    "idbit": dict(alu=None, flag_alu=None, test=False, cf_in=False, form="modeq",
                  disp="JIT_EFL_ID_OFF", w=4, shift=0, mask=0x200000, hostf=set(),
                  skip_commit=True, dead_ok=True),
    # ── ★숨은 레지스터 «읽기» — 같은 `modeq` 형태, 마스크가 «전부» 다.
    #   SGDT/SIDT · MOV r32,CRn 의 산출물이다.  겹이 없다: 필드 하나를 읽는다.
    #   ★limit 은 워드다 — `vm_seg_t.limit` 은 UINT32 지만 저장 자리가 2 바이트라
    #     `0xFFFF` 로 자른다 (자리 폭이 잘라 주지만 값이 그 뜻임을 여기 밝힌다).
    "gdtr_base":  dict(alu=None, flag_alu=None, test=False, cf_in=False, form="modeq",
                       disp="JIT_GDTR_BASE_OFF", w=4, shift=0, mask=0xFFFFFFFF,
                       hostf=set(), skip_commit=True, dead_ok=True),
    "gdtr_limit": dict(alu=None, flag_alu=None, test=False, cf_in=False, form="modeq",
                       disp="JIT_GDTR_LIMIT_OFF", w=4, shift=0, mask=0xFFFF,
                       hostf=set(), skip_commit=True, dead_ok=True),
    "idtr_base":  dict(alu=None, flag_alu=None, test=False, cf_in=False, form="modeq",
                       disp="JIT_IDTR_BASE_OFF", w=4, shift=0, mask=0xFFFFFFFF,
                       hostf=set(), skip_commit=True, dead_ok=True),
    "idtr_limit": dict(alu=None, flag_alu=None, test=False, cf_in=False, form="modeq",
                       disp="JIT_IDTR_LIMIT_OFF", w=4, shift=0, mask=0xFFFF,
                       hostf=set(), skip_commit=True, dead_ok=True),
    "cr0":  dict(alu=None, flag_alu=None, test=False, cf_in=False, form="modeq",
                 disp="JIT_CR0_OFF", w=4, shift=0, mask=0xFFFFFFFF, hostf=set(),
                 skip_commit=True, dead_ok=True),
    "ldtr_sel": dict(alu=None, flag_alu=None, test=False, cf_in=False, form="modeq",
                     disp="JIT_LDTR_SEL_OFF", w=2, shift=0, mask=0xFFFF, hostf=set(),
                     skip_commit=True, dead_ok=True),
    "tr_sel":   dict(alu=None, flag_alu=None, test=False, cf_in=False, form="modeq",
                     disp="JIT_TR_SEL_OFF", w=2, shift=0, mask=0xFFFF, hostf=set(),
                     skip_commit=True, dead_ok=True),
    "cr2":  dict(alu=None, flag_alu=None, test=False, cf_in=False, form="modeq",
                 disp="JIT_CR2_OFF", w=4, shift=0, mask=0xFFFFFFFF, hostf=set(),
                 skip_commit=True, dead_ok=True),
    "cr3":  dict(alu=None, flag_alu=None, test=False, cf_in=False, form="modeq",
                 disp="JIT_CR3_OFF", w=4, shift=0, mask=0xFFFFFFFF, hostf=set(),
                 skip_commit=True, dead_ok=True),
    "cr4":  dict(alu=None, flag_alu=None, test=False, cf_in=False, form="modeq",
                 disp="JIT_CR4_OFF", w=4, shift=0, mask=0xFFFFFFFF, hostf=set(),
                 skip_commit=True, dead_ok=True),
    # ── ★GDTR/IDTR 적재 — **호스트 형태** (`je_dtr_load`, jit_regdisp.inc): limit·base
    #   store 둘 + `g_dtr_dirty = 1`.  값 인수 둘(limit · base).
    #   실패가 «없다» — 게이트(권한)와 자리 읽기(#PF)가 다 앞에서 끝났다.
    "ldgdt": dict(alu=None, flag_alu=None, test=False, cf_in=False,
                  form="dtr", is_idt=False, hostf=set(), skip_commit=True, dead_ok=True),
    "ldidt": dict(alu=None, flag_alu=None, test=False, cf_in=False,
                  form="dtr", is_idt=True, hostf=set(), skip_commit=True, dead_ok=True),
    # ★스택 포인터 «더 밀기» (RET imm16) — **호스트 형태**다: SS.D 로 폭이 갈리는
    #   `add r12, v` 한 벌 (`je_sp_add_r`, jit_regdisp.inc).  값 인수 하나(즉치, 0 확장된
    #   16 비트).  실패가 «없다» (팝이 앞에서 끝났다).
    "spadd": dict(alu=None, flag_alu=None, test=False, cf_in=False,
                  form="spadd", hostf=set(), skip_commit=True, dead_ok=True),
    # ★스택 포인터 «놓기» (LEAVE) — `spadd` 의 형제 (`je_sp_set_r`).
    "spset": dict(alu=None, flag_alu=None, test=False, cf_in=False,
                  form="spset", hostf=set(), skip_commit=True, dead_ok=True),
    # ★§spstub — 스텁 판 (`je_call_spstub` → `JIT_OPPROC_SPADD/SPSET` — 플래그 중립 · RSI 만 깬다).
    "spadd_s": dict(alu=None, flag_alu=None, test=False, cf_in=False,
                    form="spadd", stub=True, hostf=set(), skip_commit=True, dead_ok=True),
    "spset_s": dict(alu=None, flag_alu=None, test=False, cf_in=False,
                    form="spset", stub=True, hostf=set(), skip_commit=True, dead_ok=True),
    # ★§short-rep — REP 원소 하나의 페이서 청구 (호스트 형태 · 플래그 중립 · 임시 둘).
    "pace_rep": dict(alu=None, flag_alu=None, test=False, cf_in=False,
                     form="pace_rep", hostf=set(), skip_commit=True, dead_ok=True),
    # ★CR 쓰기 — 손으로 쓴 겹 (`handlers.c`, 정본 `ih_mov_cr` 의 쓰기
    #   꼬리 `cr_store`).  값 인수 둘(CR 번호 · 값).  실패가 «없다» (멤버가 0/2/3/4 만
    #   있다) → `ret="value"` · 결과 안 씀.
    "wrcr":  dict(alu=None, flag_alu=None, test=False, cf_in=False,
                  form="callprim", helper="jit_helper_wrcr", ret="value",
                  abi_args=True, warg=True, hostf=set(), skip_commit=True, dead_ok=True),
    # ★`loop $` 접기 (`setcc.dsl` `loopself`) — 손으로 쓴 겹 (`run.c` §loop-self).  값 = 남은 카운터.
    "spin_loop": dict(alu=None, flag_alu=None, test=False, cf_in=False,
                      form="callprim", helper="jit_helper_spin_loop", ret="value",
                      abi_args=True, warg=True, hostf=set(), skip_commit=True, dead_ok=True),
    # ★INVLPG · DR 읽기/쓰기 — 손으로 쓴 겹 (`handlers.c`).
    "invlpg": dict(alu=None, flag_alu=None, test=False, cf_in=False,
                   form="callprim", helper="jit_helper_invlpg", ret="value",
                   abi_args=True, warg=True, hostf=set(), skip_commit=True, dead_ok=True),   # ★인수 = 선형 주소 (§invlpg-lin)
    "rddr":  dict(alu=None, flag_alu=None, test=False, cf_in=False,
                  form="callprim", helper="jit_helper_rddr", ret="bail", face=True,
                  abi_args=True, warg=True, hostf=set(), skip_commit=True, dead_ok=True),
    "wrdr":  dict(alu=None, flag_alu=None, test=False, cf_in=False,
                  form="callprim", helper="jit_helper_wrdr", ret="bail",
                  abi_args=True, warg=True, hostf=set(), skip_commit=True, dead_ok=True),
    # ★기술자 부류 (`sysdesc.dsl`) — 손으로 쓴 겹 (`handlers.c`, 정본
    #   `do_lldt_ltr`·`do_lar_lsl`·`do_verr_verw`·`ih_arpl` 의 꼬리).  전부 `bails`:
    #   걷다 폴트면 물러난다.  ★LAR/LSL 은 값도 낸다 — 반환값을 bail 이 먹으므로
    #   «얼굴»(`g_dsl_res2[0]`)로.  ★ZF 는 겹이 c->rflags 에 직접 쓴다 (`hostf` 없음).
    "lldt":  dict(alu=None, flag_alu=None, test=False, cf_in=False,
                  form="callprim", helper="jit_helper_lldt", ret="bail",
                  abi_args=True, warg=True, hostf=set(), skip_commit=True, dead_ok=True),
    "ltr":   dict(alu=None, flag_alu=None, test=False, cf_in=False,
                  form="callprim", helper="jit_helper_ltr", ret="bail",
                  abi_args=True, warg=True, hostf=set(), skip_commit=True, dead_ok=True),
    "lar":   dict(alu=None, flag_alu=None, test=False, cf_in=False,
                  form="callprim", helper="jit_helper_lar", ret="bail", face=True,
                  abi_args=True, warg=True, hostf=set(), skip_commit=True, dead_ok=True),
    "lsl":   dict(alu=None, flag_alu=None, test=False, cf_in=False,
                  form="callprim", helper="jit_helper_lsl", ret="bail", face=True,
                  abi_args=True, warg=True, hostf=set(), skip_commit=True, dead_ok=True),
    "verr":  dict(alu=None, flag_alu=None, test=False, cf_in=False,
                  form="callprim", helper="jit_helper_verr", ret="bail",
                  abi_args=True, warg=True, hostf=set(), skip_commit=True, dead_ok=True),
    "verw":  dict(alu=None, flag_alu=None, test=False, cf_in=False,
                  form="callprim", helper="jit_helper_verw", ret="bail",
                  abi_args=True, warg=True, hostf=set(), skip_commit=True, dead_ok=True),
    # ★ARPL 은 순수 산술 — 물러날 것이 없다.  반환값이 새 값이고 ZF 는 겹이 쓴다.
    # ★인터럽트 그림자는 디코더 소관이다 (`fx->sets_shadow`).  `form="stimm"`(문 자리의
    #   효과 프리미티브) 갈래는 일반 기구이고, 오늘 소비자가 0 이다.
    "cpuid":  dict(alu=None, flag_alu=None, test=False, cf_in=False, form="callprim",
                   helper="jit_helper_cpuid", ret="bail", warg=True,
                   hostf=set(), skip_commit=True, dead_ok=True),
    # ★TSC·MSR — 손으로 쓴 겹 (`handlers.c`, 정본과 같은 `msr_read/write`).
    #   `ret="bail"`: 백엔드가 모르는 MSR 이면 물러난다 → VM 이 다시 한다.  게이트(#GP)는 proc 의 것이라 여기 없다.
    "rdtsc":  dict(alu=None, flag_alu=None, test=False, cf_in=False, form="callprim",
                   helper="jit_helper_rdtsc", ret="bail", warg=True,
                   hostf=set(), skip_commit=True, dead_ok=True),
    "rdmsr":  dict(alu=None, flag_alu=None, test=False, cf_in=False, form="callprim",
                   helper="jit_helper_rdmsr", ret="bail", warg=True,
                   hostf=set(), skip_commit=True, dead_ok=True),
    "wrmsr":  dict(alu=None, flag_alu=None, test=False, cf_in=False, form="callprim",
                   helper="jit_helper_wrmsr", ret="bail", warg=True,
                   hostf=set(), skip_commit=True, dead_ok=True),
    # ★★INS/OUTS 의 «한 원소» — 손으로 쓴 겹 둘 (`cpuid` 와 같은 자리).
    #   ★인수가 «폭 한 칸» 뿐이다: `flags = esz | (a32 ? 8 : 0)` 을 `warg` 가 나른다.
    #     포트(DX)·끝점·`ioport_dispatch`
    #     ·누산기 규율은 겹이 자기가 한다.
    #   ★INS 는 목적이 ES 고정이라 세그먼트 인수가 «없다».  OUTS 만 하나 더 든다.
    "strio_in":  dict(alu=None, flag_alu=None, test=False, cf_in=False,
                      form="callprim", writes_mem=True, helper="jit_helper_strio_in_elem",
                      ret="bail", warg=True,
                      hostf=set(), skip_commit=True, dead_ok=True),
    # ★OUTS 는 겹이 **원천 세그먼트**를 하나 더 받는다 (접두사가 덮는 값이라
    #   빌드 상수가 아니다).  겹 호출 서술자가 그 인수를 못 나르므로 **거절한다** — 안 거절하면 그 자리에
    #   쓰레기가 실린다.
    "strio_out": dict(alu=None, flag_alu=None, test=False, cf_in=False,
                      form="callprim", helper="jit_helper_strio_out_elem",
                      ret="bail", warg=True, needs_pool_seg=True,
                      hostf=set(), skip_commit=True, dead_ok=True),
    # ── ★★x87 «제어» 의 이미지 워드 읽기 (FNSTCW/FNSTSW) — 겹은 **손으로 쓴 C** 다
    #   (`fpu.c`).  규칙도 게이트도 거기 한 벌이고 여기는 부르는 모양만 적는다.
    #   ★`ret="gate"` — 답이 **셋**이다: 0 진행 · 1 폴트(#NM, 겹이 무장했다) ·
    #     2 못 냄(bail).  `fault`(둘) 로는 「폴트가 아닌 거절」을 못 말한다
    #     ([[feedback_nothing_and_failure_must_not_share_a_value]]).
    #   ★`face` — 반환값을 3-상태가 먹었으므로 결과(CW/SW)는 `g_dsl_res2` 로
    #     나온다.
    #   ★`fp` 없음(ANY) — 겹이 «지금 값» 을 읽는다: 상주 중이면 실리콘, 아니면 이미지
    #     (`fpu.c` `x87_cur_cw/sw`, §x87-chain).  그래서 앞에 flush 가 필요 없다 — 내리고 올리는
    #     왕복이 이 명령들의 비용 전부였다 (Quake 5 초당 FNSTSW 약 2 백만 번).  FWAIT·FLDCW 도 같다.
    "x87stcw": dict(alu=None, flag_alu=None, test=False, cf_in=False,
                    form="callprim", helper="jit_helper_x87_stcw", ret="gate",
                    face=True, hostf=set(), skip_commit=True),
    "x87stsw": dict(alu=None, flag_alu=None, test=False, cf_in=False,
                    form="callprim", helper="jit_helper_x87_stsw", ret="gate",
                    face=True, hostf=set(), skip_commit=True),
    # ★★§x87-chain-pm — PM 축의 «바로 실행» 판 (FNSTCW·FNSTSW·FLDCW).  겹을 안 부르고 실리콘에 바로 묻는다:
    #   PM 에서는 상주한 x87 의 CW/SW 가 곧 게스트의 값이다 (리얼/V86 의 강제 마스크 `g_x87_cw_patched` 는 PM 에서
    #   안 선다 — 그래서 이 판은 PM 에서만 고른다, 고르기는 디코드 자리).  결과는 `g_dsl_res2` 칸을 거친다 — 겹 판의
    #   `face` 되싣기를 그대로 쓴다.  계약 `fp="resident"` → 브릿지의 프롤로그가 CR0.EM|TS(#NM)와 올림을 낸다.
    #   ★FLDCW 는 대기 명령이라 fp-site 를 적는다 (보류 ES → SIGFPE → #MF, §x87-silicon-trap).
    "x87stcw_n": dict(alu=None, flag_alu=None, test=False, cf_in=False,
                      form="callprim", helper="jit_helper_x87_stcw", ret="value",
                      face=True, fp="resident", inline="stcw", hostf=set(), skip_commit=True),
    "x87stsw_n": dict(alu=None, flag_alu=None, test=False, cf_in=False,
                      form="callprim", helper="jit_helper_x87_stsw", ret="value",
                      face=True, fp="resident", inline="stsw", hostf=set(), skip_commit=True),
    "x87ldcw_n": dict(alu=None, flag_alu=None, test=False, cf_in=False,
                      form="callprim", helper="jit_helper_x87_ldcw", ret="value",
                      fp="resident", inline="ldcw", abi_args=True,
                      hostf=set(), skip_commit=True, dead_ok=True),
    # ★MMX GPR 폼 (`simd.dsl` simdg_*) — `x87ldcw_n`/`x87stsw_n` 의 인라인 모양 + 앞머리 simd 게이트.
    #   바이트는 게스트의 것 그대로이되 GPR 칸을 디코더가 ESI 로 고쳐 온다 (mem 폼의 `[rax]` 관용구).
    #   값은 RSI 로 들어오고(규약 자리 0), 결과는 ESI → [res2] → 얼굴 되싣기.  집(RAX·RCX·RDX…)은 안 건드린다.
    "simdgi": dict(alu=None, flag_alu=None, test=False, cf_in=False,
                   form="callprim", helper="jit_helper_simd_gate", ret="value",
                   fp="resident", inline="simd_in", simdgate=True, abi_args=True,
                   hostf=set(), skip_commit=True, dead_ok=True),
    "simdgo": dict(alu=None, flag_alu=None, test=False, cf_in=False,
                   form="callprim", helper="jit_helper_simd_gate", ret="value",
                   face=True, fp="resident", inline="simd_out", simdgate=True, abi_args=True,
                   hostf=set(), skip_commit=True),
    # ★FNCLEX · FWAIT — 결과가 «없다» (`face` 없음).  3-상태만 돌아온다.
    "x87clex": dict(alu=None, flag_alu=None, test=False, cf_in=False,
                    form="callprim", helper="jit_helper_x87_clex", ret="gate",
                    hostf=set(), skip_commit=True, dead_ok=True),
    "x87wait": dict(alu=None, flag_alu=None, test=False, cf_in=False,
                    form="callprim", helper="jit_helper_x87_wait", ret="gate",
                    hostf=set(), skip_commit=True, dead_ok=True),
    "x87nop":  dict(alu=None, flag_alu=None, test=False, cf_in=False,
                    form="callprim", helper="jit_helper_x87_nop", ret="gate",
                    hostf=set(), skip_commit=True, dead_ok=True),
    # ★FLDCW · FNINIT — CW 를 쓰는 둘.  ★proc 이 「끝낸다」를 안 진다 — 그건 디코더가
    #   `fx->ends_soft` 로 낸다 (블록을 끊나는 디코더의 사실이다).
    # ★`abi_args` — 자리에서 읽은 CW 를 규약 자리로 나른다 (겹의 둘째 인수).
    "x87ldcw": dict(alu=None, flag_alu=None, test=False, cf_in=False,
                    form="callprim", helper="jit_helper_x87_ldcw", ret="gate",
                    abi_args=True,
                    hostf=set(), skip_commit=True, dead_ok=True),
    # ★env 폼 넷 (FNSTENV · FNSAVE · FLDENV · FRSTOR) — 호스트 주소 구멍(레시피 9) + 겹.  3-상태 꼬리 (`gate`).
    #   x87 계약은 없다 — 겹이 이미지를 읽고 쓰므로 얹혀 있으면 스스로 내렸다 올린다 (`fpu.c` §x87-chain-entry).
    "x87env":  dict(alu=None, flag_alu=None, test=False, cf_in=False,
                    form="x87env", helper="jit_helper_x87_env", ret="gate",
                    owns_operands=True,
                    hostf=set(), skip_commit=True, dead_ok=True),
    "fxsr":    dict(alu=None, flag_alu=None, test=False, cf_in=False,
                    form="x87env", helper="jit_helper_x87_fxsr", ret="gate",
                    owns_operands=True,
                    hostf=set(), skip_commit=True, dead_ok=True),
    "x87init": dict(alu=None, flag_alu=None, test=False, cf_in=False,
                    form="callprim", helper="jit_helper_x87_init", ret="gate",
                    hostf=set(), skip_commit=True, dead_ok=True),
    # ── 플래그 ↔ AH 전송.  ★호스트 LAHF/SAHF 를 **안 쓴다**: 그것들은 «호스트»
    #   EFLAGS 를 만지는데 게스트 플래그는 `c->rflags` 에 있다.  ∴ 낼 것은
    #   c->rflags 를 직접 읽고/섞는 세 줄이고, 잔류를 먼저 비운다.
    "lahf": dict(alu=None, flag_alu=None, test=False, cf_in=False, form="lahf",
                 hostf=set(), skip_commit=True),
    "sahf": dict(alu=None, flag_alu=None, test=False, cf_in=False, form="sahf",
                 hostf=set(), skip_commit=True, dead_ok=True),
    "bt":  dict(alu=None, flag_alu=None, test=False, cf_in=False, form="bit",
                hostf={"CF"}, op2=0xA3, sub=4,
                dead_ok=True),   # ★BT 는 자리를 안 건드린다 — 그 자체가 «플래그 전용» 이다
    "bts": dict(alu=None, flag_alu=None, test=False, cf_in=False, form="bit", hostf={"CF"}, op2=0xAB, sub=5),
    "btr": dict(alu=None, flag_alu=None, test=False, cf_in=False, form="bit", hostf={"CF"}, op2=0xB3, sub=6),
    "btc": dict(alu=None, flag_alu=None, test=False, cf_in=False, form="bit", hostf={"CF"}, op2=0xBB, sub=7),
    # ── BSWAP — 폭 4 는 0F C8+r, 폭 2 는 `rol ax,8` (호스트 BSWAP r16 은 미정의)
    "bswap": dict(alu=None, flag_alu=None, test=False, cf_in=False, form="bswap"),
    # ── 비트 찾기 (BSF/BSR — 0F BC/BD) — ★호스트 명령 «둘» 이다
    #
    # `bsf tmp, src` 가 ZF 를 내고, `cmovnz dst, tmp` 가 「원천 0 이면 목적지 그대로」
    # 를 **못박는다**.  호스트 BSF 하나로 내면 그 경우의 목적지가 SDM 상 «미정의» 다
    # — 실리콘의 습관(그대로 둔다)에 기대는 대신 한 명령을 더 낸다.  cmov 는
    # 플래그를 안 건드리므로 BSF 의 ZF 가 커밋까지 산다.
    # ★`hostf={ZF}` — BT 족의 CF 와 같은 자리.  호스트 BSF 도 나머지 다섯을 «안
    #   쓰므로» 섞으면 JIT 의 잔재가 게스트 플래그가 된다.
    "bsf": dict(alu=None, flag_alu=None, test=False, cf_in=False, form="bitscan",
                hostf={"ZF"}, op2=0xBC),
    "bsr": dict(alu=None, flag_alu=None, test=False, cf_in=False, form="bitscan",
                hostf={"ZF"}, op2=0xBD),
    # ── 잇대어 미는 시프트 — 0F A4/A5(SHLD) · 0F AC/AD(SHRD)
    "shld":  dict(alu=None, flag_alu=None, test=False, cf_in=False, form="dshift", pin={2: "JR_RCX"}, op2=0xA4, op2cl=0xA5),
    "shrd":  dict(alu=None, flag_alu=None, test=False, cf_in=False, form="dshift", pin={2: "JR_RCX"}, op2=0xAC, op2cl=0xAD),
    "shldv": dict(alu=None, flag_alu=None, test=False, cf_in=False, form="dshift", pin={2: "JR_RCX"}, op2=0xA4, op2cl=0xA5),
    "shrdv": dict(alu=None, flag_alu=None, test=False, cf_in=False, form="dshift", pin={2: "JR_RCX"}, op2=0xAC, op2cl=0xAD),
}

# ── ★★`side_effect` 는 «유도» 한다 — 손으로 적지 않는다 ────────────────────
#
# 「블록을 중간에 빠져나갈 수 있으면 bail 여력을 잡는다」는 규칙이고, 그 사실은
# `ret` 에 이미 있다 (`fault`·`bail`·`gate` 가 그것이다 — 전부 `je_epilogue` 로
# 실제로 이탈한다).  표에 손으로 적으면 빠뜨려도 조용하므로 칸이 «없다».
for _pe in PRIM_EMIT.values():
    if _pe.get("form") == "callprim":
        # ★`gate`(3-상태)도 두 갈래에서 `je_epilogue` 로 **실제로 이탈한다**.
        _pe["side_effect"] = _pe.get("ret") in ("fault", "bail", "gate")

# ★★고정 스크래치 (호스트 레지스터는 언어가 아니라 컴파일러 층이 정한다) — 읽기 순서대로.  RDX 는 MEM 되쓰기의 «값 자리» 규약이
#   이미 쓰고 있어 겹치므로 셋째가 R8 이다.
#   ★영구적인 규약이 아니다 (사용자 확인).
# ── ★★`CALC_LANE_OPS` — **비었다** ──────────────────────────────────────────
#
# ★`emit_one(seg=False)` 갈래는 렌더러와 본문을 공유하므로 코드를 뜯어내는 대신
#   «부르지 않는다» — 이 집합이 비어 있는 동안 그 갈래는 한 줄도 안 나간다.
CALC_LANE_OPS = frozenset()
# ★자리 레인 proc 의 몸은 전부 «잔류» 렌더다 (docs/cpu/dsl/DESIGN-RESIDENCY.md §12): REG 자리가 메모리 파일 대신 고정
#   매핑의 호스트 레지스터(집) 위에서 돌고, 겹 자리만 flush-8 → call → reload-8 로 감싼다.
# ★«wrap» 은 목록이 아니라 «시도의 결과» 다: 잔류 렌더러가 그 특수화를
#   표현하면 잔류, 못 하면 «그 특수화만» flush-8 → 원본 본문(파일 정본) → reload-8.  렌더러가 표현하는 것은 프리미티브의
#   lowering 이 집을 지키는가로 정해진다 — 진짜로 집을 깨는 자리(C 겹)는 lowering 이 그 자리만 괄호로 감싼다.

# ★★**기본이 «치환체» 다** (사용자 지침).  자리 레인 proc 은 `<>` 선언에서 열거되고
#   (`build_axes`), 본문은 `<>` 가 하나도 없는 치환체(`Mono.op`)에서 내려간다.
#   ∴ 백엔드는 「컴파일 인자」를 몰라도 된다 — 축을 «자리에서 되찾는» 길이 없다.
#
# ★아래 이름은 옛 갈래(`spec_iter` 의 둘째 절 · `build_plan` 의 family 분기 · `specialize`)로
#   내려간다 — 지금 소스에 이 이름의 proc 은 없다.
MONO_LEGACY = {
    # 조건 코드가 «멤버의 순번» 에서 온다 (`f_.members.index(mem)`).  치환체엔
    # 멤버가 없으므로 cc 를 **술어의 모양**에서 유도해야 한다 — 별건이다.
    "setcc": "cc 가 멤버 순번에서 온다",
    "jcc":   "cc 가 멤버 순번에서 온다",
    # 멤버 본문이 `offset` 을 «값» 으로 낸다 — 치환 뒤 그 식이 L2 의 멤버 문
    # 어휘 밖이다.
    "lea":   "멤버 식이 `offset` 값이다",
    # ★「자리 → 자리 대입」(`ipp = tgt`)을 옛 길은 `pl.moves` 로 받아 **읽기를
    #   스택 쓰기 «앞»** 에 둔다 — MEM 목표의 `#PF` 가 스택 변경보다 먼저여야
    #   한다는 계약이다 (`ih_call_near`).  치환체에서는 그 문이 멤버의 `d = s` 와
    #   **모양이 같아** 구별이 안 되고, 그대로 내리면 읽기가 push 뒤로 간다.
    #   ∴ 「먼저 읽어야 하는가」를 **계약(may_fault 순서)에서** 유도해야 한다.
    "callind": "«읽기를 먼저» 를 아직 계약에서 유도 못 한다",
}

SCRATCH = ("JR_RAX", "JR_RCX", "JR_R8")


def scratch_slots(prim, nvar):
    """자리 값 `nvar` 개가 앉을 스크래치 — **못박힌 자리가 먼저다**.

    ★호스트 형태가 레지스터를 못박는 경우가 있다: `SHLD r/m, r, CL` 은 카운트를
      **CL 에서** 읽는다.  읽기 순서 규약만 있으면 그 자리에 다른 값이 앉고, 그
      충돌이 「스크래치가 모자란다」로 잘못 읽혔다 — 모자란 게 아니라 **배정**이
      문제였다.  ∴ 못박힌 인수가 제 자리를 먼저 가져가고, 나머지가 남은 자리를
      읽기 순서로 채운다.
    ★한 곳에서만 정한다 — 겹 호출의 인자 나르기도 이 답을 읽는다."""
    pin = prim_emit(prim).get("pin") or {}
    free = [r for r in SCRATCH if r not in pin.values()]
    out = []
    for i in range(nvar):
        if i in pin:
            out.append(pin[i])
        elif free:
            out.append(free.pop(0))
        else:
            raise DslError("스크래치 %d 개로는 자리 값 %d 개를 못 앉힌다 "
                           "(`%s`)" % (len(SCRATCH), nvar, prim), None)
    return out


# EFLAGS 비트 — 커밋 마스크가 «보존 집합의 여집합» 에서 유도된다 (플래그 = 유도 · 보존 · 미정의).
# ★마스크를 DSL 에도 표에도 «따로» 안 적는다: 같은 사실의 두 번째 사본이 된다.
# ★`DF` 는 **산술 여섯 밖**이다 (CLD/STD 가 직접 쓴다).  커밋 마스크도 잔류도 그 여섯의 기구인데
#   DF 는 거기 없다 — 여기 있는 것은 「직접 쓰기가 어느 비트를 건드리나」 하나다.
#   ★이건 `string` 이관의 선행조건이다 (방향을 DF 가 정한다).
# ★`TF` 도 «읽기» 로만 든다 — «런» proc 이 「단일 스텝이면 원소 하나씩」을
#   본문에서 묻는다.  쓰기가 없으니 커밋·잔류 기구에는 여전히 없다.
FLAG_BIT = {"CF": 0x001, "PF": 0x004, "AF": 0x010, "ZF": 0x040,
            "SF": 0x080, "OF": 0x800, "DF": 0x400, "TF": 0x100}


# ★★「이 프리미티브는 **겹 호출**로 낸다」를 **손으로 선언한다**.
#
# ★`PRIM_EMIT` 에 없으면 «자동으로» 겹으로 떨어지지 않는다 — 겹으로 낼 것은 여기
#   이름이 서야 하고, 안 서 있으면 `prim_emit` 이 **거절한다** («인라인으로 내렸다» 와
#   «겹으로 떨어졌다» 를 한 값으로 말하지 않게 —
#   [[feedback_nothing_and_failure_must_not_share_a_value]]).
# ★겹 이름이나 모양이 표준이 아닌 손으로 쓴 겹은 여기가 아니라 `PRIM_EMIT` 에
#   **엔트리 통째로** 선다.
# ★겹 주소는 재배치 심볼이 푼다 — `jit_syms.inc` 에 안 적으면 **컴파일이 깨진다**.
PRIM_CALLPRIM = (
    # 모델 특정 레지스터·타임스탬프 — 명시 표(`PRIM_EMIT`)가 든다
    "rdmsr", "rdtsc", "wrmsr",
)


def callprim_census(prog):
    """이 소스가 «겹 호출» 로 내리는 프리미티브 → `[(이름, 겹 이름), …]`.

    ★★왜 세나.  겹 호출은 정확성을 안 깨지만 바깥에서 「인라인으로 내렸다」와
      구별이 안 된다.  이 census 가 「**지금 무엇이 겹으로 도는가**」를 드러낸다.
    ★★번역 시점의 사실이라 여기서 정직하게 셀 수 있다 (프리미티브의 형태가 정적이다).
      다만 **«얼마나 자주 도는가» 는 말하지 않는다** — 그건 런타임의 일이다
      ([[feedback_an_emit_counter_cannot_see_a_runtime_fallback]]).  이 수는
      「이 소스에 겹이 «있다»」이지 「뜨겁다」가 아니다.
    ★겹은 **전부 손으로 쓴 C** 다 (`jit_helper_*`) — 규칙이 `.dsl` 밖에 있다.  이쪽이
      이 언어가 줄이려는 것이고, 이 census 가 그 목록이다.  값 = 겹 이름."""
    seen = {}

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
        if isinstance(n, A.Call) and isinstance(n.fn, A.Name):
            nm = PRIM_ALIAS.get(n.fn.id, n.fn.id)
            if nm in PRIMS or nm in PRIM_HELPER:
                try:
                    pe = prim_emit(n.fn.id)
                except DslError:
                    pe = None
                if pe is not None and pe.get("form") == "callprim":
                    seen[n.fn.id] = pe.get("helper", "")
        for sl in A._slots_of(type(n)):
            walk(getattr(n, sl, None))

    for f in getattr(prog, "families", []):
        for m in f.members:
            walk(m.body)
    for f in getattr(prog, "fns", []):
        walk(f.body)
    return sorted((k, v) for k, v in seen.items())


def prim_emit(name):
    """프리미티브 → emit 형태.  ★**결손이 없다.**

    ★「이 프리미티브엔 emit 이 없다」가 표현 불가능해야 한다.  호스트 형태를 손으로
      적어 둔 것이 있으면 그것을 쓰고, **`PRIM_CALLPRIM` 에 선언된 것**은 `PRIM_HELPER`
      의 겹을 부르는 자리로 내린다.  그 밖은 거절한다 — 겹은 **선언해야** 한다."""
    nm = PRIM_ALIAS.get(name, name)
    if nm in PRIM_EMIT:
        return PRIM_EMIT[nm]
    helper = PRIM_HELPER.get(nm)
    if helper is None:
        raise DslError("emitter 백엔드: `%s` 는 겹 이름도 호스트 형태도 없다 — "
                       "프리미티브 표가 불완전하다" % name, None)
    if nm not in PRIM_CALLPRIM:
        raise DslError(
            "emitter 백엔드: `%s` 에 **호스트 형태가 없다**.  겹 호출로 낼 것이면 "
            "`PRIM_CALLPRIM` 에 «손으로» 선언해라 — 자동으로 안 떨어진다.  "
            "★자동 폴백은 「인라인으로 내렸다」와 「겹으로 떨어졌다」를 한 값으로 "
            "말해서 없앴다 (뜨거운 자리에 조용히 겹이 서던 길)" % name, None)
    P = PRIMS.get(nm, {})
    # ★반환 모양은 «거절이 있나» 에서 유도된다 — 별도 표를 안 만든다.
    ret = "fault" if P.get("refuses") else "value"
    warg = True
    # ★블록을 «중간에» 빠져나갈 수 있으면 bail 여력을 잡아야 한다 — 그 사실은
    #   반환 모양에서 유도된다.  손으로 표시하는 표를 두면 새 겹을 더할 때마다
    #   빠뜨리고, 빠뜨려도 조용하다 (슬롯이 남아 있는 동안은 그냥 돈다).
    ent = dict(alu=None, flag_alu=None, test=False, cf_in=False,
               side_effect=(ret in ("fault", "bail")),
               form="callprim", helper=helper, ret=ret, warg=warg,
               nargs=P.get("arity", 1), hostf=set(), skip_commit=True,
               dead_ok=True, synth=True, results=P.get("results", 1))
    if ret == "fault":
        ent["vec"], ent["err"] = (0, -1) if P["refuses"] == "DE" else (13, 0)
    PRIM_EMIT[nm] = ent
    return ent


def preserved(prim, nu=None):
    """이 프리미티브가 보존하는 산술 비트 — §no-undef 문맥(nu=1)이면 `nu_preserves` 도 보존이다."""
    P = PRIMS[prim]
    return set(P.get("preserves", ())) | (set(P.get("nu_preserves", ())) if nu else set())


def commit_mask(prim, nu=None):
    """이 프리미티브가 «커밋할» 산술 비트 = 6 개 − 보존."""
    return set(ARITH_FLAGS) - preserved(prim, nu)


# ══ §flags-native — 「호스트 명령 하나가 게스트 플래그 효과를 그대로 낸다」의 판정 ══════════
#
# ★상시 잔류(`docs/cpu/DESIGN-FLAGS-RESIDENT.md`)에서는 명령 경계마다 게스트 산술 플래그가 호스트
#   EFLAGS 에 있다.  그러면 «보존» 은 호스트 명령이 그 비트를 안 건드리는 것으로 공짜로 지켜지고,
#   파일(`c->rflags`)에서 섞을 일이 없다 — 호스트 명령의 플래그 효과가 게스트의 것과 맞기만 하면.
# ★그 «맞다» 를 사람이 프리미티브마다 태그로 적으면 계약이 바뀔 때 썩는다.  ∴ 두 **사실**에서 유도한다:
#     · 게스트 의미론 = `PRIMS` (derives · derives_when · preserves · reads_cf · flags_cond)
#     · 호스트 명령의 효과 = 아래 `HOST_FLAGS` (SDM 사실 — 전략이 아니다)
#   그리고 「이 형태가 어느 호스트 명령을 내나」는 `PRIM_EMIT` 의 형태에서 유도한다 (`host_insn`).
#
# HOST_FLAGS[명령]:
#   defined      — 결과로 정의되는 비트
#   defined_when — 조건에서만 정의되는 비트 (그 밖에는 미정의)
#   undefined    — 미정의 (실리콘이 뭔가를 쓴다)
#   (나머지)     — 영향 없음 (보존)
#   reads_cf     — CF 를 입력으로 읽는다
#   count0       — 횟수(마스크 뒤)가 0 이면 플래그를 안 바꾼다
_ALL = set(ARITH_FLAGS)
_SHIFT_DEF = {"CF", "PF", "ZF", "SF"}
HOST_FLAGS = {
    "add":  dict(defined=_ALL),
    "sub":  dict(defined=_ALL),
    "adc":  dict(defined=_ALL, reads_cf=True),
    "sbb":  dict(defined=_ALL, reads_cf=True),
    "neg":  dict(defined=_ALL),
    "and":  dict(defined=_ALL - {"AF"}, undefined={"AF"}),
    "or":   dict(defined=_ALL - {"AF"}, undefined={"AF"}),
    "xor":  dict(defined=_ALL - {"AF"}, undefined={"AF"}),
    "inc":  dict(defined=_ALL - {"CF"}),
    "dec":  dict(defined=_ALL - {"CF"}),
    "not":  dict(defined=set()),
    "shl":  dict(defined=_SHIFT_DEF, defined_when={"OF": "count_one"}, undefined={"AF"}, count0=True),
    "shr":  dict(defined=_SHIFT_DEF, defined_when={"OF": "count_one"}, undefined={"AF"}, count0=True),
    "sar":  dict(defined=_SHIFT_DEF, defined_when={"OF": "count_one"}, undefined={"AF"}, count0=True),
    "shld": dict(defined=_SHIFT_DEF, defined_when={"OF": "count_one"}, undefined={"AF"}, count0=True),
    "shrd": dict(defined=_SHIFT_DEF, defined_when={"OF": "count_one"}, undefined={"AF"}, count0=True),
    "rol":  dict(defined={"CF"}, defined_when={"OF": "count_one"}, count0=True),
    "ror":  dict(defined={"CF"}, defined_when={"OF": "count_one"}, count0=True),
    "rcl":  dict(defined={"CF"}, defined_when={"OF": "count_one"}, count0=True, reads_cf=True),
    "rcr":  dict(defined={"CF"}, defined_when={"OF": "count_one"}, count0=True, reads_cf=True),
    "bt":   dict(defined={"CF"}, undefined={"OF", "SF", "AF", "PF"}),
    "bts":  dict(defined={"CF"}, undefined={"OF", "SF", "AF", "PF"}),
    "btr":  dict(defined={"CF"}, undefined={"OF", "SF", "AF", "PF"}),
    "btc":  dict(defined={"CF"}, undefined={"OF", "SF", "AF", "PF"}),
    "bsf":  dict(defined={"ZF"}, undefined=_ALL - {"ZF"}),
    "bsr":  dict(defined={"ZF"}, undefined=_ALL - {"ZF"}),
    "imul": dict(defined={"CF", "OF"}, undefined={"SF", "ZF", "AF", "PF"}),
    "mul":  dict(defined={"CF", "OF"}, undefined={"SF", "ZF", "AF", "PF"}),
    "div":  dict(defined=set(), undefined=_ALL),
    "idiv": dict(defined=set(), undefined=_ALL),
    "sahf": dict(defined=_ALL - {"OF"}),                  # SF·ZF·AF·PF·CF ← AH, OF 영향 없음
    "fcomi": dict(defined=_ALL),                          # ZF·PF·CF ← 비교, OF·SF·AF ← 0
}
# ★인라인 호스트 명령을 «하나» 내는 형태 — 이 형태의 프리미티브는 `host_insn` 이 명령을 못 대면 빌드가
#   선다 (`flag_census`).  새 인라인 형태를 더하면 여기와 `host_insn` 에 같이 든다.
_GROUP2 = {0: "rol", 1: "ror", 2: "rcl", 3: "rcr", 4: "shl", 5: "shr", 7: "sar"}
_BITSUB = {4: "bt", 5: "bts", 6: "btr", 7: "btc"}
_JALU = {"JALU_ADD": "add", "JALU_OR": "or", "JALU_ADC": "adc", "JALU_SBB": "sbb",
         "JALU_AND": "and", "JALU_SUB": "sub", "JALU_XOR": "xor"}
_UNARY_JE = {"je_inc": "inc", "je_dec": "dec", "je_not": "not", "je_neg": "neg"}


def host_insn(prim):
    """이 프리미티브의 emit 형태가 내는 **호스트 명령 하나** (게스트와 같은 폭) — 한 명령이 아니면 None."""
    pe = prim_emit(prim)
    f = pe.get("form")
    if f is None and pe.get("alu"):
        return _JALU.get(pe["alu"])
    if f == "shift":
        return _GROUP2.get(pe.get("sub"))
    if f == "bit":
        return _BITSUB.get(pe.get("sub"))
    if f == "bitscan":
        return {0xBC: "bsf", 0xBD: "bsr"}.get(pe.get("op2"))
    if f == "dshift":
        return {0xA4: "shld", 0xAC: "shrd"}.get(pe.get("op2"))
    if f == "unary":
        return _UNARY_JE.get(pe.get("je"))
    if f == "imul":
        return "imul"
    if f == "muldiv":
        return {4: "mul", 5: "imul"}.get(pe.get("sub"))
    if f == "hdiv":
        return "idiv" if pe.get("sgn") else "div"
    if f == "sahf":
        return "sahf"
    if f == "x87cmp":
        return "fcomi"
    return None


_INLINE_FORMS = {None, "shift", "bit", "bitscan", "dshift", "unary", "imul", "muldiv",
                 "hdiv", "sahf", "x87cmp"}


def guest_insn(dsl_prim):
    """게스트 프리미티브가 «무슨 x86 명령인가» — 횟수 계급(`…v`)·넓히는 곱(`…x`)을 벗긴 이름."""
    nm = PRIM_ALIAS.get(dsl_prim, dsl_prim)
    if PRIMS.get(dsl_prim, {}).get("flags_cond") and nm.endswith("v"):
        nm = nm[:-1]
    return {"mulx": "mul", "mulx8": "mul", "imulx": "imul", "imulx8": "imul",
            "divx": "div", "divx8": "div", "idivx": "idiv", "idivx8": "idiv",
            "x87cmp": "fcomi", "inv": "not"}.get(nm, nm)


def native_flags(dsl_prim, prim, undefs=(), nu=None):
    """(참/거짓, 사유) — 호스트 명령 하나를 그대로 두면 게스트 플래그가 정확한가.

    참이면 파일 작업(비우기 · CF 되읽기 · 섞기 · 조건부 꼬리)이 **하나도** 필요 없다: 진입에 호스트 EFLAGS =
    게스트 플래그(상시 잔류)이고, 호스트 명령이 정의 비트를 게스트와 같게 쓰고 보존 비트를 안 건드리며,
    미정의 비트는 게스트도 미정의로 둔다.
    `undefs` = 멤버가 `undef` 로 선언한 비트.  ★없으면 플래그 전수 검사(각 비트 = 유도 · 보존 · undef)에서 유도한다 (유도·조건부·보존이
    아닌 비트는 undef 로 선언됐어야 통과한다) — 더 좁게 보므로 틀리게 참이 되지 않는다."""
    P = PRIMS[dsl_prim]
    hi = host_insn(prim)
    if hi is None:
        if prim_emit(prim).get("form") == "callprim":
            return False, "겹(C)이 c->rflags 에 직접 쓴다 — 호스트 명령 하나가 아니다"
        return False, "호스트 명령 하나로 안 내린다 (형태 `%s`)" % prim_emit(prim).get("form")
    if hi != guest_insn(dsl_prim):
        return False, "호스트 명령 `%s` 가 게스트 `%s` 와 다르다" % (hi, guest_insn(dsl_prim))
    H = HOST_FLAGS.get(hi)
    if H is None:
        return False, "호스트 `%s` 의 플래그 사실이 없다" % hi
    D = set(P.get("derives", ()))
    W = dict(P.get("derives_when", {}))
    K = preserved(dsl_prim, nu)
    U = ((_ALL - D - set(W) - K) | set(undefs)) - K       # ★§no-undef 의 보존이 멤버의 undef 를 덮는다
    Hd, Hw = set(H.get("defined", ())), dict(H.get("defined_when", {}))
    Hu = set(H.get("undefined", ()))
    Hk = _ALL - Hd - set(Hw) - Hu
    if (D - U) - Hd:
        return False, "게스트가 유도하는 %s 를 호스트가 정의하지 않는다" % sorted((D - U) - Hd)
    for fl, c in W.items():
        if fl not in U and Hw.get(fl) != c and fl not in Hd:
            return False, "조건부 %s 가 호스트와 다르다" % fl
    if K - Hk:
        return False, "게스트가 보존하는 %s 를 호스트가 건드린다" % sorted(K - Hk)
    lost = (Hu | {fl for fl in Hw if Hw[fl] != W.get(fl)}) - U
    if lost:
        return False, "호스트가 미정의로 두는 %s 를 게스트가 유도·보존한다" % sorted(lost)
    if P.get("reads_cf") and not H.get("reads_cf"):
        return False, "게스트가 CF 를 읽는데 호스트는 안 읽는다"
    fc = P.get("flags_cond")
    if fc and not (fc == "count_nz" and H.get("count0")):
        return False, "조건부 효과 `%s` 를 호스트가 안 지킨다" % fc
    return True, None


def flag_census():
    """★게이트 — 산술 플래그에 닿는 프리미티브 전부를 «네이티브 / 파일(사유)» 로 가른다.
    인라인 형태인데 호스트 명령이나 그 사실을 못 대면 **빌드 실패** — 새 형태가 조용히 파일 모드로
    떨어지지 않게.  반환: [(프리미티브, 네이티브?, 사유)]."""
    rows = []
    for nm, P in PRIMS.items():
        if set(P.get("preserves", ())) == _ALL:
            continue                                        # 산술 플래그를 안 쓴다 (읽기만 하는 것 포함)
        try:
            pe = prim_emit(nm)
        except DslError:
            continue                                        # 겹도 호스트 형태도 없는 것은 prim_emit 의 게이트가 문다
        ok, why = native_flags(nm, nm)
        if pe.get("form") in _INLINE_FORMS and (host_insn(nm) is None
                                                or HOST_FLAGS.get(host_insn(nm)) is None):
            raise DslError("§flags-native: 인라인 형태 `%s` 의 `%s` — 호스트 명령이나 그 플래그 사실(`HOST_FLAGS`)"
                           "이 없다.  못 대면 파일 모드로 조용히 떨어진다" % (pe.get("form"), nm), None)
        rows.append((nm, ok, why))
    return rows


def partial_commit(dsl_prim, prim, nu=None):
    """«부분 커밋» 인가 — 플래그를 블록 끝 잔류가 아니라 **본문 끝에서 마스크로**
    섞어야 하는가.  ★한 벌이다: 본문의 커밋 꼬리와 「잔류를 남기나」의 판정이
    같은 답을 봐야 한다 (전에는 두 자리에 따로 적혀 있었다).

    참인 경우 둘:
      ① 보존되는 비트가 있고 그것을 마스크로 지킨다 — 단 호스트 명령이 보존까지
         그대로 들고 오면(`native_flags`, 회전·INC/DEC·BT) 아니다
      ② ★호스트 형태가 «안 쓰는» 비트가 있다 (`hostf`, BSF).  보존이
         하나도 없어도 호스트 BSF 는 ZF 밖에 안 쓰므로 «전부 덮는다» 로 내면 블록
         끝 병합이 JIT 의 잔재를 게스트 플래그에 넣는다 — BT 족이 `hostf` 로 막은
         바로 그 실패다."""
    if native_flags(dsl_prim, prim, nu=nu)[0]:
        return False                  # ★호스트 명령이 보존까지 들고 온다 (§flags-native)
    pe = prim_emit(prim)
    keep = preserved(dsl_prim, nu)
    if keep and set(ARITH_FLAGS) - set(keep):
        return True
    hf = pe.get("hostf")
    if hf is not None and not pe.get("skip_commit") \
            and (commit_mask(dsl_prim, nu) & set(hf)) != set(ARITH_FLAGS):
        return True
    return False


def mask_expr(bits):
    if bits == set(ARITH_FLAGS):
        return "JIT_FLAGS_ARITH"
    v = 0
    for fl in bits:
        v |= FLAG_BIT[fl]
    return "0x%03Xu" % v
PRIM_ALIAS = {"addc": "adc", "subb": "sbb"}


class Plan:
    """L2 셰이프로 인식된 proc 몸 하나 (한 family 멤버 특수화)."""

    def __init__(self):
        self.loads = []        # [(varname, param)]  — 소스 순서
        self.compute = None    # dict(prim, args, result, member)
        # ★되쓰기가 «여럿» 이다 (MUL/IMUL 1-피연산자).  1-피연산자 곱셈은 한 번 곱해
        #   자원 둘(acc + DX)에 쓴다 — 「되쓰기 하나」가 앞 넷의 우연이었다.
        self.stores = []       # [(param, varname)]  — 결과 순서
        # ★플래그를 «직접» 쓰는 proc 이 있다 (CLC/STC/CMC/CLD/STD).  계산이
        #   하나도 없으므로 `compute` 에 실릴 자리가 없고, 그렇다고 버리면 emitter
        #   가 바이트를 하나도 안 낸다 (산출물을 읽어서 봤다).
        # ★proc 몸의 «대입» — family 를 안 거치는 쓰기 (lea·call).
        #   `dst = <상수>` · `dst = <다른 자리>` · `dst = <offset fn>(i)` 셋이다.
        # ★★**소스 순서가 계약이다.**  `post` 는 family 호출 «뒤» 에 온 대입이다 —
        #   CALL 이 그 자리다: 밀고(family) 나서 뛴다(대입).  버킷으로 내면 rip 이
        #   push 보다 먼저 커밋되고 반환주소가 목표에 덮인다 (실측으로 그랬다).
        self.constwrites = []  # [(자리, 상수, post)]
        self.moves       = []  # [(목적, 원천, post)]
        self.eaval       = None  # (목적, 원천, post)
        self.flagwrites = []   # [(flag, "clear"|"set"|"toggle", src_flag)]
        # ★조건을 «바이트로» 굳히는 쓰기 (SETcc).  자원 읽기가 **0** 이고
        #   (조건은 플래그에서 온다) 쓰기가 하나다.  ★`cc` 는 **멤버 선언 순서**다:
        #   호스트가 게스트와 같은 조건 코드를 가지므로 낼 것이 번호 하나뿐이고,
        #   그 번호를 어디에도 안 적는다 — 순서에서 «유도» 된다.
        self.ccwrite = None    # (param, cc_number)
        self.done = False

    @property
    def dstps(self):
        return [t for (t, _v) in self.stores]


def A_first_int(n):
    """첨자 식 안의 **첫 정수 리터럴** — 없으면 None.

    ★못박힌 자리의 번호가 늘 곧장 리터럴인 것은 아니다 (`PORT<2>[portsel(2)]`).
      옛 스캔은 그것을 «호출의 값 인수» 에서 읽었는데, 치환 뒤에는 그 인수가 첨자
      안으로 들어가 있다."""
    if isinstance(n, list):
        for x in n:
            v = A_first_int(x)
            if v is not None:
                return v
        return None
    if isinstance(n, A.IntLit):
        return n.val
    if not isinstance(n, A.Node):
        return None
    for sl in A._slots_of(type(n)):
        v = A_first_int(getattr(n, sl, None))
        if v is not None:
            return v
    return None


class EmBackend:
    def __init__(self, prog, checker, contracts=None):
        self.prog = prog
        from . import calc as _calc_mod
        _calc_mod.PROC_NAMES = {p_.name for p_ in getattr(prog, "procs", [])}   # ★§op-proc — calc 레인이 proc 호출을 알아본다
        from .proc import proc_has_stk
        _calc_mod.PROC_STK = {p_.name for p_ in getattr(prog, "procs", []) if proc_has_stk(p_)}   # ★§stkproc — 스택 proc (SP 를 만지고 폴트한다)
        self._cur_mem_name = None
        # ★레코드 타입 이름 — 「이 fn 이 피연산자 접근자인가」의 신호다.
        self.rtypes = {t.name for t in getattr(prog, "types", [])}
        # ★시그니처 어휘 — 소유자는 `types.dsl`+`prelude.dsl` 이고, 여기서는
        #   «이 이름이 그 어휘에 있나» 만 묻는다 (없으면 거절).
        self.SIG_FLD, self.SIG_TY = (), ()
        self.families = {f.name: f for f in prog.families}
        self.axes = {a.name: a for a in prog.axes}
        self._mono_facts_memo = {}      # `mono_facts` — proc 마다 한 번만 접는다
        self.checker = checker
        # ★계약을 «읽는다» — 접근 모드(R|W|RW)는 검사기가 유도하고 합법성까지 증명한
        #   사실이다.  백엔드가 자기 휴리스틱으로 다시 판단하면 그게 이 DSL 이 없애려는
        #   «규칙의 두 번째 사본» 이고, 실제로 그 휴리스틱은 `sk=MEM` 21 개를 잘못 병합한다.
        self.ctr = {}
        for _op, per in (contracts or {}).items():
            for sp, ctr in per:
                key = (_op,) + tuple(sorted(
                    (k, (v[2] if v[0] == "fam" else v[1])) for k, v in sp.bind.items()))
                self.ctr[key] = ctr
        self.out = []
        self._cm = layout.carrier_map(prog)   # 그릇 표 — 크기의 유일한 출처
        # 잔류 렌더링 상태.  `res` 는 «자리 레인 proc 몸을 렌더하는 중인가», `_res_on` 은 «이 특수화가 실제로 제자리
        #   형태로 나가나» (REG/IMM 만 · 일반 ALU 형태만), `_res_ph` 는 스크래치 이름 → (자리표시자, 자리, 폭).
        self.res = False
        self._res_on = False
        self._res_ph = {}






    _nu = None            # ★§no-undef — L2 본문을 문맥 갈래마다 낼 때의 nu 값 (그 밖엔 None)

    def w(self, s=""):
        self.out.append(s)

    # ── 진입점 ───────────────────────────────────────────────────────────
    def _load_sig_vocab(self, src):
        """어휘를 «공유 헤더에서» 읽는다 — `prog` 에서 모으면 족마다 갈린다."""
        from .sigvocab import collect
        f, t, _f2t = collect(os.path.dirname(os.path.abspath(src)))
        self.SIG_FLD, self.SIG_TY = tuple(f), tuple(t)
        # ★★«그릇 → 필드 이름».  레코드가 아닌 소괄호 인자(`seg: seg_num`)의
        #   필드 이름을 **파라미터 이름에서 받으면 안 된다** — 어휘의 소유자가
        #   `types.dsl`·`prelude.dsl` 둘이라는 불변이 깨지고(족마다 include 가 달라
        #   같은 이름이 파일마다 다른 번호가 된다) 그건 조용히 틀린다.
        #   ∴ **그릇이 필드를 정한다**: `seg_num` → `seg`.  그릇에 딸린 필드가
        #   없으면 그 인자는 아직 배치 표에 못 실린다 (이름을 남기고 건너뛴다).
        self.SIG_T2F = {}
        for _fl, _ty in sorted(_f2t.items()):
            self.SIG_T2F.setdefault(_ty, _fl)

    def emit(self, src_name):
        self._src = src_name
        self._load_sig_vocab(src_name)
        self.w("/* ─────────────────────────────────────────────────────────────────────")
        self.w(" * GENERATED by tools/dslc.py — DO NOT EDIT.")
        self.w(" * source: %s   (proc)" % src_name)
        self.w(" *")
        self.w(" * 의미론은 DSL 소스 한 곳에만 있고, 이 파일이 그 산출물이다 — 부팅에 굽는 proc 의 방출 함수.")
        self.w(" * ───────────────────────────────────────────────────────────────────── */")
        self.w("")
        # ★proc 의 벌 수·색인 매크로를 먼저 낸다 — 번역기(jit_fast)와 proc 몸이 색인을 쓴다.
        for pr_ in getattr(self.prog, "procs", []):
            self.emit_proc_macros(pr_)
        # ★자리 레인 proc 의 몸은 «잔류» 로 렌더된다 — 집(고정 매핑 호스트 레지스터)이 정본이고 파일은 블록 경계에서만
        #   최신이다 (docs/cpu/dsl/DESIGN-RESIDENCY.md §12).  특수화마다 몸을 렌더해 proc 이 가져가고(`opproc_stash*`) 출력에서는
        #   걷는다 — 내는 것은 proc 함수뿐이다 (`emit_opproc_specs`).
        for op in self.prog.place_procs:
            self.res = True
            fam = [p for p in op.params
                   if p.binding == "build" and p.type_name in self.families]
            if len(fam) > 1:
                raise DslError("emitter 백엔드는 family 축이 0 이나 1 인 proc 만 내린다",
                               op.tok)
            fam_param = fam[0] if fam else None
            members = (self.families[fam_param.type_name].members
                       if fam_param else [None])
            _why = self.emit_skip_reason(op, fam_param)
            if _why:
                raise DslError("proc `%s` — 몸을 못 낸다: %s" % (op.name, _why), op.tok)
            binds = self.place_binds(op)
            faxes = self.free_axes(op)
            kaxes = [self.kind_cases(op, k) for (_n, _i, k) in binds] \
                    + [cs for (_nm, cs) in faxes]
            if binds and not self.width_param(op):
                _pw = self.place_widths(op)
                _miss = [i for (_n, i, _k) in binds if _pw.get(i) is None]
                if _miss:
                    raise DslError("emitter 백엔드(M2): 폭 축도 없고 자리 %s 의 "
                                   "리터럴 폭도 없다 — 폭의 «출처» 가 없다"
                                   % ", ".join(str(i) for i in _miss), op.tok)
            for mem in members:
                for sp, mo in self.spec_iter(op, fam_param, mem, binds, kaxes, faxes):
                        _at = len(self.out)
                        if op.name in CALC_LANE_OPS:
                            self.emit_one(op, fam_param, mem, sp, mo=mo)
                        _at2 = len(self.out)
                        _skip = self.spec_skip_reason(op, mo, fam_param)
                        if _skip:
                            raise DslError("proc `%s` 의 특수화 %s 를 못 내린다 — %s"
                                           % (op.name,
                                              ("(" + ", ".join("%s=%s" % kv for kv in sorted(mo.bind.items(), key=str)) + ")")
                                              if mo is not None else "?", _skip),
                                           op.tok)
                        self.emit_one(op, fam_param, mem, sp, seg=True, mo=mo)
                        calc.drop_neutral_flushes(self.out, _at2)
                        self.opproc_stash_plan(op, mem, sp, _at2)
                        del self.out[_at:]              # 몸은 proc 판이 가져갔다 — 출력에는 proc 함수만 남는다
        for pr_ in getattr(self.prog, "procs", []):
            if getattr(pr_, "opop", None) is not None:
                self.emit_opproc_specs(pr_)    # §opproc — 자리 레인 proc
            else:
                self.emit_proc_specs(pr_)      # §proc (DESIGN-PROC)
        # ★★vcpu 로컬 칸을 «몇 개» 썼나 — 그 상한은 `jit_engine.h` 가 정본이다
        #   (`JIT_LET_N`).  여기 숫자를 또 적으면 둘째 사본이고, 넘치면 변위가
        #   조용히 `jit_cpu_t.gpr[]` 를 짚는다.  ∴ 파이썬이 상한을 «알지 않고»
        #   생성물이 C 쪽 상수에 자기를 묶는다 — 모자라면 **빌드가 터진다**.
        if getattr(self, "let_max", 0):
            self.w("")
            self.w("/* DSL 지역 값이 vcpu 로컬 칸을 최대 %d 개 쓴다 "
                   "(`jit_engine.h` §jit_vcpu_t). */" % self.let_max)
            self.w('_Static_assert(JIT_LET_N >= %du,'
                   ' "vcpu 로컬 칸(JIT_LET_N)이 DSL 지역 값보다 적다");'
                   % self.let_max)
        self.out = self.mat_res_access(self.out)
        self.out = self.no_open_write(self.out)
        self.out = self.mark_novar("\n".join(self.out).split("\n"))
        self.out = self.mark_opcall_novar(self.out)
        self.out = self.opproc_finalize(self.out)     # §opproc — 패스를 다 받은 «뒤» proc 꼴로
        return "\n".join(self.out) + "\n"

    # ══ §opcall-novar — 몸이 proc 을 셸 없이 부를 때 var(R8~R10) 대피는 «호출 뒤에 읽힐 때만» ══
    #   proc 은 R8~R10 을 스크래치로 쓴다.  var 는 명령 경계를 안 넘으므로 호출 «뒤» 에 그 셋을 적는 줄이 없으면 대피·복구를 지운다.
    #   판정은 §novar 와 같은 보수 규칙 (앞으로만 뛰는 emitter · 이름으로만 적힌다 · 루프가 있는 함수는 그대로 둔다).
    @staticmethod
    def _opv_after(out, k, j):
        """k 줄 «뒤» 에 실제로 이어 도는 줄 — 들여쓰기로 블록을 따라가며, 형제 갈래(`} else …`)는 건너뛴다
        (emitter 는 문맥 갈래 `if (pe == 0u) { … } else if (pe == 1u) { … }` 를 한 함수에 나란히 낸다)."""
        ind_of = lambda l: len(l) - len(l.lstrip())
        ind = ind_of(out[k])
        q = k + 1
        res = []
        while q < j:
            l = out[q]
            if not l.strip():
                q += 1
                continue
            li = ind_of(l)
            if li < ind:
                if l.strip().startswith("} else"):
                    q += 1
                    while q < j and not (ind_of(out[q]) == li and out[q].strip() == "}"):
                        q += 1
                    ind = li
                    q += 1
                    continue
                ind = li
            res.append(q)
            q += 1
        return res

    _OPV_WRITE = re.compile(r"^\s*(je_mov_rr64|je_mov_imm\s*|je_load_d)\(e, JR_R(8|9|10),")
    def _opv_reg_live(self, out, later, r_):
        """호출 뒤 그 레지스터의 «첫» 등장이 읽기면 산 것.  첫 등장이 그 레지스터에만 쓰는 줄(`mov rN, …` · 적재)이면 옛 값은 죽었다."""
        rx = re.compile(r"\bJR_R%s\b" % r_)
        for q in later:
            if not rx.search(out[q]):
                continue
            m = self._OPV_WRITE.match(out[q])
            if m and m.group(2) == r_ and len(rx.findall(out[q])) == 1:
                return False
            return True
        return False

    def mark_opcall_novar(self, lines):
        out = list(lines)
        n = len(out)
        i = 0
        while i < n:
            if not (out[i].startswith("static int ") and out[i].rstrip().endswith(")")):
                i += 1
                continue
            j = i + 1
            while j < n and out[j] != "}":
                j += 1
            body = range(i + 1, j)
            # ★`for (q_ …) je_patch_fwd(…)` 는 앞으로 뛴 자리를 메울 뿐 코드를 «안 낸다» — 루프로 치지 않는다
            looped = any((("for (" in out[k] and "je_patch_fwd(" not in out[k]) or "while (" in out[k] or "goto " in out[k]) for k in body)
            if not looped:
                for k in body:
                    if "/*@OPV-R@*/" not in out[k]:
                        continue
                    later = [q for q in self._opv_after(out, k, j) if "/*@OPV-" not in out[q]]
                    if any(self._opv_reg_live(out, later, r_) for r_ in ("8", "9", "10")):
                        continue
                    s_ = k - 1
                    while s_ > i and "/*@OPV-S@*/" not in out[s_]:
                        s_ -= 1
                    ind_r = out[k][:len(out[k]) - len(out[k].lstrip())]
                    out[k] = ind_r + "/* §opcall-novar — 호출 뒤 var 를 안 읽는다: 대피 없음 */"
                    if s_ > i:
                        ind_s = out[s_][:len(out[s_]) - len(out[s_].lstrip())]
                        out[s_] = ind_s + "/* §opcall-novar */"
            i = j + 1
        return out

    # ══ §novar — 구멍 «뒤» 로 var(R8~R10)를 읽는 코드가 없으면 `JIT_MEMF_NOVAR` ══
    #
    # 느린 길은 셸 → proc → C 잎이고, C 는 caller-saved 를 다 깬다.  집(RAX/RCX/RDX)은 언제나 살아 있어 proc 이
    # 대피하지만, var(R8~R10)는 «이 자리 뒤에 읽히나» 가 몸마다 다르다 — 그 사실은 여기(컴파일러)에만 있다.
    # 이 비트로 셸을 고르고, 비트가 없으면 셸이 셋을 대피한다 — 기본이 안전 쪽이다.
    # ★판정은 «보수적» 이다: emitter 함수에서 그 구멍의 `jlink_rec_acc` 줄 «뒤» 어디든 `JR_R8/R9/R10` 이 적혀
    #   있으면 산 것으로 본다 (쓰기만 해도).  근거: 렌더된 몸은 앞으로만 뛴다(`je_jcc_fwd`/`je_jmp_fwd` — 뒤로
    #   가는 점프·루프가 없다) · var 레지스터는 이름으로만 적힌다 · 뒤 구멍들의 코드는 R8~R10 을 «먼저 쓰는»
    #   스크래치로만 쓴다(`je_div_res`) · 명령 경계에서 var 는 죽는다 (DESIGN-RESIDENCY §1-c).  함수 안에 C 루프가
    #   있으면(뒤로 가는 emit) 그 함수는 표시하지 않는다.
    _NOVAR_REG = re.compile(r"\bJR_R(8|9|10)\b")

    def mark_novar(self, lines):
        out = list(lines)
        i = 0
        n = len(out)
        while i < n:
            if not (out[i].startswith("static int ") and out[i].rstrip().endswith(")")):
                i += 1
                continue
            j = i + 1
            while j < n and out[j] != "}":
                j += 1
            body = range(i + 1, j)
            looped = any(("for (" in out[k] or "while (" in out[k] or "goto " in out[k]) for k in body)
            if not looped:
                for k in body:
                    ln = out[k]
                    if "a_.memf = " not in ln:
                        continue
                    r = k + 1
                    while r < j and "jlink_rec_acc(" not in out[r]:
                        r += 1
                    if any(self._NOVAR_REG.search(out[q]) for q in range(r + 1, j)):
                        continue
                    out[k] = ln.replace("a_.memf = ", "a_.memf = JIT_MEMF_NOVAR | ", 1)
            i = j + 1
        return out

    # ══ ★★§mat-hole — 메모리 접근 = «크기 있는 코드 구멍» 하나 ══
    #
    # 잔류 접근의 앞 구멍(레시피 0) 바로 뒤 «`[rsi]` 접근 한 명령»(m0 헬퍼 한 줄 + 그 명령의 값 구멍 기록 줄)을 구멍의 «재료» 로 감싼다:
    #
    #     { … jlink_rec_acc(e, R, 0u, …) }   jlink_rec_mat_begin(e, R);   je_…_m0(…); jlink_rec_reg_last(…);   jlink_rec_mat_end(e, R, F);
    #
    # 쓰기·RMW 는 뒤 구멍(레시피 1)을 지운다 — 착지·커밋까지 레시피 하나가 낸다 (본문 두 벌 · 중간 구멍이 안 생긴다).
    # F = 그 명령이 게스트 산술 플래그를 호스트에 세운다(`*flags_live = 1` — §flags-native)면 1.
    # ★감싸는 조건 (아니면 그대로 — 검사 레시피 부류): 재료가 «최상위 줄» 의 m0 한 명령 · 앞에 다른 방출 없음 · 읽기는 그 뒤
    #   다음 구멍까지 다른 m0 없음 · 쓰기는 본문이 그 한 명령뿐이고 뒤 구멍이 지연(`defer`)이 아님.  굽기의 기록기가 재료를 다시
    #   검증한다 (폭 · 종류 · 스크래치 값 레지스터) — 어긋나면 빌드가 멈춘다.
    _M0_RX = re.compile(r"\bje_\w*m0\w*\(")
    _JE_RX = re.compile(r"\b(je_\w+|jit_\w+)\s*\(")

    @staticmethod
    def _code_only(lines):
        """줄마다 «주석을 뺀 코드» (여러 줄 블록 주석 포함)."""
        out, inc = [], False
        for ln in lines:
            code, i = "", 0
            while i < len(ln):
                if inc:
                    j = ln.find("*/", i)
                    if j < 0: i = len(ln); break
                    inc = False; i = j + 2
                else:
                    j = ln.find("/*", i)
                    if j < 0: code += ln[i:]; break
                    code += ln[i:j]; inc = True; i = j + 2
            out.append(code)
        return out

    @staticmethod
    def _mat_line_kind(ln, code, ind="    "):
        code = code.strip()
        if not code:
            return "skip"                                   # 빈 줄 · 주석
        if not ln.startswith(ind) or ln.startswith(ind + " "):
            return "other"                                  # 구멍과 같은 블록 · 같은 들여쓰기가 아님
        if code.startswith("if (!jlink_rec_") or code.startswith("*flags_live = "):
            return "book"
        if EmBackend._M0_RX.search(code) and len(EmBackend._JE_RX.findall(code)) == 1:
            return "m0"
        return "other"

    @staticmethod
    def mat_res_access(lines):
        import re as _re
        rx_beg = _re.compile(r"^(\s+)\{ jlink_acc_t a_; __builtin_memset")
        rx_end = _re.compile(r"jlink_rec_acc\(e, R, (\d+)u, (.*?), &a_\)\) return 0; \}")
        rx_memf = _re.compile(r"a_\.memf = (.*?); a_\.fl_at")
        rx_defer = _re.compile(r"a_\.defer = (\w+);")
        out = list(lines)
        cd = EmBackend._code_only(out)
        i = 0
        while i < len(out):
            if not rx_beg.match(out[i]):
                i += 1; continue
            j = i
            while j < len(out) and not rx_end.search(out[j]):
                j += 1
            if j >= len(out):
                break
            ind = rx_beg.match(out[i]).group(1)
            rc = int(rx_end.search(out[j]).group(1))
            mf = ""
            for q in range(i, j + 1):
                mm = rx_memf.search(out[q])
                if mm: mf = mm.group(1)
            if rc != 0 or "JIT_MEMF_RES" not in mf:
                i = j + 1; continue
            wr = ("JIT_MEMF_STORE" in mf or "JIT_MEMF_RMW" in mf)
            # 재료: 블록 뒤 첫 «방출» 줄이 m0 한 줄이어야 한다
            k = j + 1
            while k < len(out) and EmBackend._mat_line_kind(out[k], cd[k], ind) == "skip":
                k += 1
            if k >= len(out) or EmBackend._mat_line_kind(out[k], cd[k], ind) != "m0":
                i = j + 1; continue
            e_ = k + 1
            fl = 0
            # 읽기 재료는 잇따른 m0 여럿일 수 있다 (6 바이트 먼 포인터 = `[rsi+4]` · `[rsi]` 두 명령 — 폭의 합이 접근 폭) —
            #   그런 재료는 창 꼴이 없다 (레시피가 한 명령 재료만 창으로).  쓰기·RMW 재료는 한 명령이다.
            mk_ = ("book", "skip") if wr else ("book", "skip", "m0")
            while e_ < len(out) and EmBackend._mat_line_kind(out[e_], cd[e_], ind) in mk_ and not rx_beg.match(out[e_]):
                if "*flags_live = 1" in out[e_]: fl = 1
                e_ += 1
            # 재료 끝 = e_ (그 앞 줄까지).  주석 꼬리는 재료 밖으로 둔다.
            while e_ - 1 > k and EmBackend._mat_line_kind(out[e_ - 1], cd[e_ - 1], ind) == "skip":
                e_ -= 1
            if wr:
                # 본문이 그 한 명령뿐이고 바로 뒤가 뒤 구멍
                b = e_
                while b < len(out) and EmBackend._mat_line_kind(out[b], cd[b], ind) == "skip":
                    b += 1
                if b >= len(out) or not rx_beg.match(out[b]) or rx_beg.match(out[b]).group(1) != ind:
                    i = j + 1; continue
                bj = b
                while bj < len(out) and not rx_end.search(out[bj]):
                    bj += 1
                if bj >= len(out) or int(rx_end.search(out[bj]).group(1)) != 1:
                    i = j + 1; continue
                dfr = "FALSE"
                for q in range(b, bj + 1):
                    md = rx_defer.search(out[q])
                    if md: dfr = md.group(1)
                if dfr not in ("FALSE", "TRUE"):
                    i = j + 1; continue
                if dfr == "TRUE":
                    fl |= 2   # 지연 커밋 (SMC bail 을 명령 끝으로) — 뒤 구멍이 지던 사실을 재료 구멍이 진다
                mat = out[k:e_]
                out[j + 1:bj + 1] = (out[j + 1:k]
                                     + [ind + "if (!jlink_rec_mat_begin(e, R)) return 0;   /* §mat-hole — 재료 시작 (쓰기·RMW: 착지·커밋까지 이 구멍) */"]
                                     + mat
                                     + [ind + "if (!jlink_rec_mat_end(e, R, %du)) return 0;   /* §mat-hole — 재료 끝 */" % fl])
                cd = EmBackend._code_only(out)
            else:
                # 읽기 — 다음 구멍(또는 함수 끝)까지 다른 m0 이 없어야 한다
                q = e_
                bad = False
                while q < len(out) and out[q] != "}" and not rx_beg.match(out[q]):
                    if EmBackend._M0_RX.search(cd[q]):
                        bad = True; break
                    q += 1
                if bad:
                    i = j + 1; continue
                mat = out[k:e_]
                out[k:e_] = ([ind + "if (!jlink_rec_mat_begin(e, R)) return 0;   /* §mat-hole — 재료 시작 (읽기) */"]
                             + mat
                             + [ind + "if (!jlink_rec_mat_end(e, R, %du)) return 0;   /* §mat-hole — 재료 끝 */" % fl])
                cd = EmBackend._code_only(out)
            i = j + 1
        return out

    # ══ §mat-hole — 재료 아닌 잔류 접근은 없어야 한다 ══
    #
    # 쓰기·RMW 는 재료 구멍 하나가 앞 판정 · 재료 · 착지 · 재료 사본 · 커밋까지 낸다 (`mat_res_access`).  그 통과 «뒤» 에
    # 앞 구멍(레시피 0 · RES · STORE/RMW)이 재료 없이 뒤 구멍(레시피 1)과 짝지어 남았다면 렌더가 재료를 못 만든 것이다 —
    # 본문 두 벌로 조용히 물러서지 않고 컴파일을 멈춘다.
    @staticmethod
    def no_open_write(lines, op_name="?"):
        import re
        rx_end = re.compile(r"jlink_rec_acc\(e, R, (\d+)u, (.*?), &a_\)\) return 0; \}")
        for ln in lines:
            m = rx_end.search(ln)
            if m and int(m.group(1)) in (1, 11):
                raise DslError("§mat-hole: 재료 아닌 잔류 쓰기 (레시피 %s 구멍이 남았다) — 본문이 m0 한 명령이 아니다 (%s)"
                               % (m.group(1), op_name), None)
        return lines

    # ══ §proc — DSL 로 쓰는 겹: 축·문맥마다 «구워질 루틴» 의 emitter 하나 (DESIGN-PROC §3) ══
    #
    # ★proc 은 앱이 부팅에 굽고, 잎의 주소(절대)와 `g_tlb` 같은 앱 심볼을 박는다.
    def emit_proc_specs(self, pr):
        from .check import enumerate_specs
        from .proc import ProcCalcGen
        consts = {c.name: c.value for c in getattr(self.prog, "consts", [])}
        leaves = {l.name: l for l in getattr(self.prog, "leaves", [])}
        specs = enumerate_specs(self.families, self.axes, pr.bparams)
        bps = [p for p in pr.bparams if p.binding == "build"]
        vals = [self.axis_cases(p) for p in bps]
        NAME = pr.name.upper()
        self.w("")
        self.w("/* ── §proc `%s` — 축 %s × 문맥 pe{0,1}.  각 함수는 «루틴 하나» 의 바이트를 낸다 (부팅에 한 번). */"
               % (pr.name, "×".join("%s(%d)" % (p.name, len(v)) for p, v in zip(bps, vals)) or "-"))
        names = []
        let_max0 = getattr(self, "let_max", 0)   # ★proc 의 칸은 pscr 다 — op 의 LET 칸 수(`let_max`)에 섞지 않는다
        self.let_max = 0
        for sp in specs:
            axbind = {p.name: self.axcase(sp, p.name) for p in bps}
            for pe in (0, 1):
                segcase = axbind.get("seg")
                gg = ProcCalcGen(self, pr, consts, axbind, {"pe": pe}, leaves, segcase)
                fname = "dsl_proc_%s_%s_pe%d" % (pr.name, "_".join("%s%s" % (k, axbind[k]) for k in sorted(axbind)), pe)
                try:
                    body = gg.run()
                except DslError as ex:
                    raise DslError("proc `%s` <%s pe=%d>: %s" % (pr.name, axbind, pe, ex), pr.tok)
                self.w("static int %s(jit_emit_t *e)" % fname)
                self.w("{")
                self.w("    UINT8 flags_live = 0u; (void)flags_live;")
                for ln in body:
                    self.w(ln)
                self.w("    return e->overflow ? 0 : 1;")
                self.w("}")
                names.append(fname)
        # ★§proc 칸 — 이 proc 의 벌들이 쓴 pscr 칸 수를 단언한다 (vcpu `pscr[JIT_PSCR_N]` 뒤에는 인계·셸·표 칸이 있다).
        if not getattr(pr, "device", False):   # ★§17 — 장치 proc 의 칸은 자기 스택 틀이다 (pscr 가 아니다)
            self.w("_Static_assert(JIT_PSCR_N >= %du, \"§proc `%s`: pscr 칸이 모자란다\");" % (self.let_max, pr.name))
        self.let_max = let_max0
        # 표 — 혼합 진법: ((축0 × n1 + 축1) … ) × 2 + pe
        n = len(names)
        self.w("static int (*const g_dsl_proc_%s[%d])(jit_emit_t *) = { %s };" % (pr.name, n, ", ".join(names)))
        self.w("_Static_assert(DSL_PROC_%s_N == %du, \"§proc `%s`: 벌 수가 머리의 매크로와 다르다\");" % (NAME, n, pr.name))
        self.w("")

    # ══ §opproc — 자리 레인 proc: 렌더한 몸을 calc 의 proc 모드로 내리고, 기록 줄을 «굽는 자리에서 푸는» 줄로 바꾼다 ══
    #
    # ★proc 은 런타임에 지연 굽기라 구멍을 그 자리에서 곧장 푼다: 접근 구멍 → `jit_proc_acc`
    #   (k 는 표지 · 인라인 레시피 · 섬은 접근마다).  점프 기록(jbegin/jend/jback)·고정 자리 기록은 쓸 곳이 없어 버린다.
    # ★축 순서·첨자는 proc 의 것과 같다 (`emit_proc_macros`).  pe 는 굽기 문맥이 아니라
    #   모드 워드가 고르므로 두 칸이 같은 함수다.
    def opproc_idx(self, op, mem, sp):
        bps = [p for p in op.params if p.binding == "build"]
        idx = 0
        for p in bps:
            cases = self.axis_cases(p)
            names = [(str(c[2]) if c[0] == "fam" else str(c[1])) for c in cases]
            if len(names) == 1:
                v = names[0]                                  # 경우가 하나뿐인 축 (예: `opnd_kind{REG}`)
            elif p.type_name == "width":
                v = str(sp["w"])
            elif cases and cases[0][0] == "fam":
                v = mem.name if mem is not None else names[0]
            elif p.type_name == "opnd_kind":
                # 그 축을 «종류» 로 쓰는 피연산자 — 특수화의 kinds 칸
                tps = [q for q in op.params if q.binding == "translate"]
                ix = next((n for n, q in enumerate(tps) for ta in (getattr(q, "type_args", None) or [])
                           if isinstance(ta, A.Name) and ta.id == p.name), None)
                v = str((sp.get("kinds") or {}).get(ix)) if ix is not None else "None"
            else:
                v = str((sp.get("axes") or {}).get(p.name))
            if v not in names:
                raise DslError("§opproc `%s`: 축 `%s` 의 값 `%s` 를 못 찾는다 (%s)" % (op.name, p.name, v, "|".join(names)), op.tok)
            idx = idx * len(names) + names.index(v)
        return idx

    def opproc_stash(self, op, mem, sp, mk, cps, res_calc):
        """proc 판 몸을 «원래 꼴» (기록 줄째) 로 모아 둔다 — 파일 끝의 패스(재료 감싸기 · novar · opcall-novar)를
        받은 «뒤» 에 `opproc_finalize` 가 proc 꼴로 바꾼다.  문맥(pe/v86/nu)으로 갈리는 몸은 조합마다 내고 굽는 순간의 모드로 고른다."""
        if not res_calc:
            raise DslError("§opproc `%s`: 잔류로 못 내리는 몸은 proc 판이 안 된다 (집이 산 채여야 한다)" % op.name, op.tok)
        if not cps:
            gg = mk(); gg.procmode = True
            lines = list(gg.run())
        else:
            combos = list(itertools.product(*[(0, 1) for _ in cps]))
            lines = []
            for n, combo in enumerate(combos):
                gg = mk(); gg.procmode = True; gg.ctxbind = dict(zip(cps, combo))
                cond = " && ".join("%s == %du" % (self.PRIM_CTX[c][0], v) for c, v in zip(cps, combo))
                lines.append("    %s (%s) {" % ("if" if n == 0 else "} else if", cond))
                lines += ["    " + ln for ln in gg.run()]
            lines.append("    } else { return 0; }   /* 못 오는 조합 */")
        st = getattr(self, "_opproc", None)
        if st is None:
            st = self._opproc = {}
        st.setdefault(op.name, {})[self.opproc_idx(op, mem, sp)] = (self.fname(op, mem, sp), lines, list(cps or []))
        # proc 판이 게스트 메모리를 쓰나 — 셸이 SMC 지연 bail 을 붙일지 (쓰기 접근 · 벌크 채우기/복사)
        wr = any(("JIT_MEMF_STORE" in ln or "JIT_MEMF_RMW" in ln or "BULK_FILL" in ln or "BULK_COPY" in ln
                  or "jlink_rec_acc(e, R, 8u" in ln or "jlink_rec_acc(e, R, 4u" in ln) for ln in lines)
        ow = getattr(self, "_opproc_writes", None)
        if ow is None:
            ow = self._opproc_writes = {}
        ow[op.name] = ow.get(op.name, False) or wr

    def opproc_stash_plan(self, op, mem, sp, at):
        """§opproc — plan 레인(가족 RMW 의 «재료» 한 줄 — `inc [rsi]` · `add [rsi], r`)으로 난 특수화의 proc 판: 방금 렌더한 함수의
        몸을 그대로 옮긴다 (머리·`imms`/`slots` 줄·`return jlink_rec_end` 를 떼고 done = 상태 0).  calc 레인 몸은 `opproc_stash` 가 이미 받았다."""
        ix = self.opproc_idx(op, mem, sp)
        if ix in ((getattr(self, "_opproc", None) or {}).get(op.name, {})):
            return
        fn = self.out[at:]
        try:
            b0 = next(q for q, ln in enumerate(fn) if ln.strip() == self.SEG_HEAD.strip())
            b1 = max(q for q, ln in enumerate(fn) if ln.strip() == "return jlink_rec_end(e, R);")
        except (StopIteration, ValueError):
            raise DslError("§opproc `%s`: plan 레인 몸의 모양을 모른다" % op.name, op.tok)
        lines = [ln for ln in fn[b0 + 1:b1] if ln.split("/*")[0].strip() not in ("(void)imms;", "(void)slots;", "(void)imm;")]
        if any(("imms[" in ln and not re.match(r"\s*UINT32 imm = imms\[\d\];", ln)
                and not re.match(r"\s*je_mov_imm\(e, \w+, imms\[\d\]\);", ln)) or "slots[" in ln for ln in lines):   # ★§bigproc — `mov r, imms[N]` 은 값 인자 칸 적재로 (finalize)
            raise DslError("§opproc `%s`: plan 레인 몸의 즉치·레지스터 자리는 아직 proc 판으로 못 간다" % op.name, op.tok)
        # ⑤ done 상태(RSI = 0)는 안 낸다 — 결과 없는 plan 레인 proc 은 셸이 RSI 를 안 읽는다
        lines = ["    jit_proc_plan_head();   /* ② 빠른 길 EA 머리 없음 (RSI = EA) · ④ 창 판이면 착지·느린 몫을 끝으로 */"] + lines
        lines += ["    /* §opproc — 끝: 산 플래그 → 칸 — 안 한다 (plan 레인 · 재료가 플래그를 낸 채) */"]
        self._opproc_plan = getattr(self, "_opproc_plan", set()); self._opproc_plan.add(op.name)
        self._opproc = getattr(self, "_opproc", None) or {}
        self._opproc.setdefault(op.name, {})[ix] = (self.fname(op, mem, sp), lines, [])
        wr = any(("JIT_MEMF_STORE" in ln or "JIT_MEMF_RMW" in ln) for ln in lines)
        ow = getattr(self, "_opproc_writes", None)
        if ow is None:
            ow = self._opproc_writes = {}
        ow[op.name] = ow.get(op.name, False) or wr

    def opproc_has_result(self, name):
        """§opproc — proc 판이 셸에 결과(rip · 레지스터 쓰기 = 결과 칸)를 돌려주나.  몸을 아직 안 모았으면 None (모른다)."""
        fns = (getattr(self, "_opproc", None) or {}).get(name)
        if not fns:
            return None
        return any(("JIT_PRES_DISP" in ln or "JIT_RIP_DISP" in ln) for (_b, body, _c) in fns.values() for ln in body)

    def opproc_bails_inside(self, name):
        """§opproc — SMC 지연 bail 을 proc 판 몸 끝이 내나: 메모리를 쓰고 · 셸이 받는 결과(rip · 레지스터 = 결과 칸)가 «없을» 때만.
        몸을 아직 안 모았으면 거짓 (셸이 낸다)."""
        fns = (getattr(self, "_opproc", None) or {}).get(name)
        if not fns or not (getattr(self, "_opproc_writes", None) or {}).get(name, False):
            return False
        return not any(("JIT_PRES_DISP" in ln or "JIT_RIP_DISP" in ln) for (_b, body, _c) in fns.values() for ln in body)

    OPP_BEGIN = "/*@OPP-BEGIN@*/"
    OPP_END = "/*@OPP-END@*/"

    def opproc_finalize(self, out):
        """§opproc — 표식 구간(proc 판 함수 몸)의 기록 줄을 «굽는 자리에서 푸는» 줄로.
        ★접근 구멍 + 재료(§mat-hole): 구멍은 미뤄 두고(`jit_proc_acc_defer`), 재료 바이트를 낸 뒤 떼어(`jit_proc_mat_end`) 구멍에 넘긴다."""
        import re
        rx_acc = re.compile(r"if \(!jlink_rec_acc\(e, R, (\w+), [^,]+, &a_\)\) return 0;")
        res, inside, segk, pres_rip = [], False, False, False
        imn_ = None; regk_ = False
        fn_, flushed_ = None, False
        for ln in out:                      # ★§opproc 플래그 계약 — 셸이 병합(flush)한 «뒤» proc 판을 부르면 칸이 깨진다
            if ln.startswith("static ") and "(" in ln:
                fn_, flushed_ = ln, False
            code_ = ln.split("/*")[0]
            if "jit_flush_flags(e, flags_live)" in code_:
                flushed_ = True
            if "if (!*flags_live) je_load_flags(e, JIT_RFLAGS_DISP);" in code_:
                flushed_ = False          # 부르기 직전에 칸 → 호스트 (calc proccall)
            if "je_call_opproc(" in code_ and flushed_:
                raise DslError("§opproc 플래그 계약: 셸이 칸 모드로 떨어져 병합한 뒤 proc 판을 부른다 — %s" % (fn_ or "?").strip(), None)
        for k, ln in enumerate(out):
            if "/*@OPP-BEGIN" in ln:
                inside, segk, pres_rip = True, ("seg_" in ln), False
                imn_ = None; regk_ = ("reg_" in ln)
                res.append(ln); continue
            if self.OPP_END in ln:
                inside = False; res.append(ln); continue
            if not inside:
                res.append(ln); continue
            code = ln.split("/*")[0]
            if ("jlink_rec_jbegin" in code or "jlink_rec_jend" in code or "jlink_rec_jback" in code
                    or "jlink_rec_reg_fixedidx" in code or "(void)R;" in code):
                continue
            if "je_div_res(e, R," in code:
                ln = ln.replace("if (!je_div_res(e, R,", "if (!je_div_res_proc(e,")   # §bigproc — proc 판: #DE 출구 k 는 표지
                res.append(ln); continue
            if "jlink_rec_ksite(e, R, kat_)" in code:
                # 출구 팔의 k 자리 (epilogue 뒤에 잰 `kat_`) — proc 판은 표지 k (§prc-k)
                ln = ln.replace("if (!jlink_rec_ksite(e, R, kat_)) return 0;",
                                "__builtin_memcpy(e->buf + kat_, &(UINT32){ JIT_K_RT }, 4);   /* §opproc — k 표지 */")
                res.append(ln); continue
            if "jlink_rec_ksite(e, R, e->len - 4u)" in code:
                # k 자리 — proc 판은 표지 k (bail 이면 C 가 블록의 proc 호출 자리 표에서 진짜 k 를 찾는다 · §prc-k)
                ln = ln.replace("if (!jlink_rec_ksite(e, R, e->len - 4u)) return 0;",
                                "__builtin_memcpy(e->buf + e->len - 4u, &(UINT32){ JIT_K_RT }, 4);   /* §opproc — k 표지 */")
                res.append(ln); continue
            if "jlink_rec_val(" in code and "JLINK_ROLE_SEG" in code:
                if not segk:
                    raise DslError("§opproc: 세그 값 구멍인데 세그 열쇠가 없다 — %s" % ln.strip(), None)
                continue
            if segk:
                if code.strip() in ("(void)imms;", "(void)slots;"):
                    continue
                if ("jlink_rec_val(" in code and "JLINK_ROLE_SLOT" in code and "JED_PLC_SEG2" in code) or "jlink_rec_idx(e, R, 0u," in code:
                    continue          # 세그먼트 «레지스터» 열쇠 — 색인·변위 구멍은 굽는 자리에서 이미 풀렸다 (seg_)
                ln = ln.replace("imms[0]", "seg_").replace("slots[0]", "seg_")
            else:
                # ★§opproc 값 인자 — 즉치(피연산자 N)는 셸이 parg N 에 · 다음 명령 주소는 parg 2 에 실었다
                if "jlink_rec_val(" in code and "JLINK_ROLE_IMM" in code:
                    continue
                ln = re.sub(r"je_mov_imm\s*\(e, (\w+), imms\[(\d)\]\);", r"je_load_d(e, \1, 4, JR_BASE, JIT_PARG_DISP(\2));", ln)
                ln = re.sub(r"UINT32 (\w+) = imms\[\d\];", r"UINT32 \1 = 0u; (void)\1;", ln)
                if "JLINK_TC_NEXT_RIP" in code:
                    m_ = re.search(r"je_mov_imm\(e, (\w+), 0u\);", res[-1]) if res else None
                    if not m_:
                        raise DslError("§opproc: 다음 명령 주소 구멍의 모양을 모른다 — %s" % ln.strip(), None)
                    res[-1] = res[-1].replace(m_.group(0), "je_load_d(e, %s, 4, JR_BASE, JIT_PARG_DISP(2));   /* §opproc — 다음 명령 주소 (셸 값 인자) */" % m_.group(1))
                    res.append("    }" if code.rstrip().endswith("}") else ""); continue
                if re.search(r"je_store\(e, \w+, 4, JIT_RIP_DISP\);", code):
                    # rip 쓰기 = «결과» — 셸이 받아 rip 에 쓴다 (블록 끝은 셸의 계약)
                    ln = re.sub(r"je_store\(e, (\w+), 4, JIT_RIP_DISP\);", r"je_store_d(e, \1, 8, JR_BASE, JIT_PRES_DISP);   /* §opproc — rip 쓰기 → 결과 칸 */", ln)
                    pres_rip = True
            if "§opproc — 끝: 산 플래그 → 칸" in code or "§opproc — 끝: 산 플래그 → 칸" in ln:
                if pres_rip and "JIT_PRES_DISP" not in "".join(out[k + 1:k + 2]):
                    res.append(ln)
                    res.append("    je_load_d(e, JR_RSI, 8, JR_BASE, JIT_PRES_DISP);   /* §opproc — 결과 (rip) → RSI */")
                    continue
            m_ = re.match(r"\s*UINT32 imm = imms\[(\d)\];", code)
            if m_ and inside:
                imn_ = int(m_.group(1)); continue                      # ★즉치 재료의 칸 — 아래 `op [rsi], imm` 이 R9 로 읽는다
            if "jlink_rec_val(" in code and "JLINK_ROLE_IMM" in code and imn_ is not None:
                continue
            if regk_ and "jlink_rec_reg_last(" in code:
                continue                                                # 레지스터 열쇠 — 자리표시자는 아래 재료가 이미 집으로 바꿨다
            m_ = re.search(r"je_alu_m0r\(e, (\w+), (\w+), (JR_\w+)\);", code) if regk_ else None
            if m_:
                ln = ln.replace(m_.group(0), "jit_proc_alu_m0r(e, %s, %s, (UINT8)reg_);" % (m_.group(1), m_.group(2)))
                res.append(ln); continue
            m_ = re.search(r"je_alu_m0i\(e, (\w+), (\w+), imm\);", code)
            if m_:
                # ★즉치는 셸이 R9 로 넘긴다 (굽는 순간 모른다): 재료를 레지스터 폼(`op [rsi], r9`)으로.
                mb_ = max((q for q, l_ in enumerate(res) if "jit_proc_mat_begin(e)" in l_), default=None)
                if imn_ is None or mb_ is None:
                    raise DslError("§opproc: 즉치 재료의 모양을 모른다 — %s" % ln.strip(), None)
                ln = ln.replace(m_.group(0), "je_alu_m0r(e, %s, %s, JR_R9);" % (m_.group(1), m_.group(2)))
                res.append(ln); continue
            if "jlink_rec_tc(R, JLINK_TC_PROC_CALL" in code:
                # ★proc 판 안의 proc 호출(PM far 의 `far_pm`) — 굽는 자리에서 곧장 rel32 로 푼다 (블록 배치가 없다)
                m_ = re.search(r"je_u8\(e, 0xE8\); je_u32\(e, \(UINT32\)\((.*)\)\);", res[-1].split("/*")[0]) if res else None
                if not m_:
                    raise DslError("§opproc: proc 판 안 proc 호출의 모양을 모른다 — %s" % (res[-1].strip() if res else "?"), None)
                res[-1] = "    if (!jit_proc_call_static(e, (UINT32)(%s))) return 0;   /* §opproc — proc 판 안의 proc 호출 (굽는 자리에서 rel32) */" % m_.group(1)
                continue
            if "jlink_rec_mat_begin" in code:
                ln = ln.replace("if (!jlink_rec_mat_begin(e, R)) return 0;", "jit_proc_mat_begin(e);")
            elif "jlink_rec_mat_end" in code:
                ln = re.sub(r"if \(!jlink_rec_mat_end\(e, R, (\w+)\)\) return 0;", r"if (!jit_proc_mat_end(e, (UINT8)((\1) & 1u))) return 0;", ln)
            elif "jlink_rec_acc" in code:
                nxt = next((out[q] for q in range(k + 1, min(k + 4, len(out))) if out[q].split("/*")[0].strip()), "")
                if "jlink_rec_mat_begin" in nxt:
                    ln = rx_acc.sub(r"jit_proc_acc_defer(&a_, \1, %s);" % ("seg_" if segk else "0xFFu"), ln)
                else:
                    ln = rx_acc.sub(r"if (!jit_proc_acc(e, \1, &a_, %s)) return 0;" % ("seg_" if segk else "0xFFu"), ln)
            code = ln.split("/*")[0]
            if re.search(r"\bR\b|jlink_rec_|\bimms\b|\bslots\b", code):
                raise DslError("§opproc: proc 판으로 못 옮기는 줄이 남았다 — %s" % ln.strip(), None)
            res.append(ln)
        return res

    def emit_opproc_specs(self, pr):
        op = pr.opop
        fns = (getattr(self, "_opproc", None) or {}).get(op.name, {})
        from .check import enumerate_specs
        n = len(enumerate_specs(self.families, self.axes, pr.bparams))
        NAME = pr.name.upper()
        self.w("")
        self.w("/* ── §opproc `%s` — 자리 레인 proc (지연 굽기 · 접근은 인라인 · done/again = RSI 0/1) */" % pr.name)
        names = []
        segk = getattr(pr, "segkey", False)
        for i in range(n):
            if i not in fns:
                raise DslError("§opproc `%s`: 특수화 %d 를 못 냈다 (calc 레인이 아닌 몸?)" % (op.name, i), op.tok)
            base, body, cpsl = fns[i]
            fname = "dsl_opproc_%s" % base
            regk = getattr(pr, "regkey", False)
            self.w("static int %s(jit_emit_t *e%s%s)" % (fname, ", UINT32 seg_" if segk else "", ", UINT32 reg_" if regk else ""))
            self.w("{   %s" % (("/*@OPP-BEGIN seg_ reg_@*/" if regk else "/*@OPP-BEGIN seg_@*/") if segk else self.OPP_BEGIN))
            self.w("    UINT8 fl_ = 1u, *flags_live = &fl_;   /* §opproc 플래그 계약 — 산 플래그로 들어온다 (셸은 중립 · 경계 불변식) */")
            # 문맥 — 굽는 순간의 모드 워드 (`mode & 2` · `mode & 4`).  몸이 문맥 조합으로 갈리든
            #   이름(`pe`·`v86`)으로 읽든 같은 이름이다.
            self.w("    const UINT32 pe = (g_xlate_mode & 2u) ? 1u : 0u, v86 = (g_xlate_mode & 4u) ? 1u : 0u, nu = g_jit_no_undef ? 1u : 0u;")
            self.w("    (void)pe; (void)v86; (void)nu;")
            self.w("    je_u8(e, 0x48); je_u8(e, 0x8D); je_u8(e, 0x64); je_u8(e, 0x24); je_u8(e, 0xF8);   /* lea rsp,[rsp-8] — C 정렬 */")
            if getattr(pr, "memkey", False):
                self.w("    je_mov_rr64(e, JR_R10, JR_RSI);   /* §opproc — 메모리 자리의 오프셋 (셸이 EA 를 실었다) → 덧셈 레지스터 */")
            for ln in body:
                self.w(ln)
            # ★끝 = [SMC 지연 bail (결과 없는 proc 판 · 표지 k)] · §sp-undo 지움 · 산 플래그로 · ret — 섬을 미뤘으면 SMC 검사는 섬 뒤에만
            #   (`jit_proc_end`).  ret 의 RSI = 상태 0 done · 1 again (결과 칸 proc 은 결과).
            self.w("    if (!jit_proc_end(e, *flags_live, %s)) return 0;   /* §opproc — 끝 */" % ("TRUE" if self.opproc_bails_inside(op.name) else "FALSE"))
            self.w("    return e->overflow ? 0 : 1;")
            self.w("}   %s" % self.OPP_END)
            if segk:              # 세그먼트마다 감싼다 — 굽기 함수 표는 인자가 없다
                for sg in range(6):
                    if regk:
                        for rg in range(8):
                            self.w("static int %s_r%ds%d(jit_emit_t *e) { return %s(e, %du, %du); }" % (fname, rg, sg, fname, sg, rg))
                    else:
                        self.w("static int %s_s%d(jit_emit_t *e) { return %s(e, %du); }" % (fname, sg, fname, sg))
            names.append(fname)
        tab = []
        for nm in names:
            for _pe in (0, 1):     # pe 0/1 — 모드 워드가 고른다 (같은 함수)
                tab += ((["%s_r%ds%d" % (nm, rg, sg) for rg in range(8) for sg in range(6)] if getattr(pr, "regkey", False)
                         else ["%s_s%d" % (nm, sg) for sg in range(6)]) if segk else [nm])
        self.w("static int (*const g_dsl_proc_%s[%d])(jit_emit_t *) = { %s };" % (pr.name, len(tab), ", ".join(tab)))
        self.w("_Static_assert(DSL_PROC_%s_N == %du, \"§opproc `%s`: 벌 수가 머리의 매크로와 다르다\");" % (NAME, len(tab), pr.name))
        self.w("")

    def emit_proc_macros(self, pr):
        """★§op-proc — proc 의 벌 수·첨자 매크로 (파일 머리).  첨자 = 혼합 진법 ((축0 × n1 + 축1) … ) × 2 + pe."""
        from .check import enumerate_specs
        specs = enumerate_specs(self.families, self.axes, pr.bparams)
        bps = [p for p in pr.bparams if p.binding == "build"]
        vals = [self.axis_cases(p) for p in bps]
        NAME = pr.name.upper()
        self.w("#define DSL_PROC_%s_N %du" % (NAME, len(specs) * 2 * (6 if getattr(pr, "segkey", False) else 1) * (8 if getattr(pr, "regkey", False) else 1)))   # §opproc — 세그 열쇠면 ×6 · 레지스터 열쇠면 ×8
        args = [p.name for p in bps] + ["pe"]
        expr = "0"
        for p, v in zip(bps, vals):
            expr = "((%s) * %du + (unsigned)(%s))" % (expr, len(v), p.name)
        expr = "((%s) * 2u + (unsigned)(pe))" % expr
        self.w("#define DSL_PROC_%s_IDX(%s) %s" % (NAME, ", ".join(args), expr))
        for p, v in zip(bps, vals):
            self.w("/*   %s: %s */" % (p.name, " ".join("%d=%s" % (i, c) for i, c in enumerate(v))))







    def axis_cases(self, p):
        """축 하나의 경우 이름들 — 선언 순서."""
        from .check import axis_values
        return list(axis_values(self.families, self.axes, p))

    @staticmethod
    def axcase(sp, nm):
        """특수화에서 축 `nm` 의 «경우 이름».  `Spec.bind` 의 표현을 여기서만 푼다."""
        v = sp.bind.get(nm) if not isinstance(sp, dict) else sp.get(nm)
        if v is None:
            return None
        return v[2] if v[0] == "fam" else str(v[1])




    def op_uses_family(self, op, fam):
        return any(p.binding == "build" and p.type_name == fam.name
                   for p in op.params)

    def op_resources(self, op):
        return sorted({self.place_res(st.expr) for st in op.body.stmts
                       if isinstance(st, A.Place)} - {None})

    #: ★«기계 상태» 문맥 (ARCHITECTURE §6 — 모드는 블록 키라 번역 시점 상수다).  이 이름들만 문맥으로 가른다.  `fw`/`rw`(CS.D)는
    #  유효 피연산자 크기라 대상이 아니다.
    MODE_CTX = ("pe", "v86")


    #: ★«배치의 사실» → 번역 시간 상수(`tcs`)의 종류.  소괄호 인자가 «아니다» —
    #  `ft`/`next_rip` 는 둘 다 «다음 명령의 rip» 이라 같은 값이다.
    #: ★셋 다 **절대 rip** 이다 (진입 rip 이 블록 키라 번역 시간 상수).  몸은
    #  `mov r32, imm32` 로 받고, 16 비트 감김은 소비자(`je_commit_rip`/movzx)가 한다.
    RES_TC = {"ft":       "JLINK_TC_NEXT_RIP",
              "next_rip": "JLINK_TC_NEXT_RIP",
              "taken":    "JLINK_TC_TARGET_RIP",
              "cur_rip":  "JLINK_TC_CUR_RIP"}     # ★§x87-ptr — 이 명령의 rip (FIP)



    def res_extra_args(self, op):
        """자원이 청구하는 «배치의 사실» + 폭.  ★서명과 typedef 가 **같은 것**을
        써야 한다 — 두 곳에서 세면 조용히 어긋난다 (실측: desc 의 `fn` 타입이
        본문 서명과 달라 컴파일이 깨졌다)."""
        impl = self.implicit_binds(op)
        out = []
        # ★★장치 프리미티브도 «배치의 사실» 을 청구한다 — rip 을 다음 명령으로
        #   올려야 하고(SMM), 그 오프셋과 rip 폭은 배치가 안다.  자리가 아니라
        #   **프리미티브**가 그 근거다.
        for fam in self.prog.families:
            for m in fam.members:
                for st in m.body:
                    e_ = st.expr if isinstance(st, A.ExprStmt) else None
                    if isinstance(e_, A.Call) and isinstance(e_.fn, A.Name) \
                            and PRIMS.get(e_.fn.id, {}).get("device"):
                        if self.op_uses_family(op, fam):
                            for a in ("UINT32 next_rip", "UINT8 rw"):
                                if a not in out:
                                    out.append(a)
        # ★§x87-ptr — 네이티브 x87 도 배치의 사실 둘을 청구한다: 이 명령의
        #   rip(`cur_rip`, FIP 의 재료 — 블록 키에 rip 이 있어 절대값이다, DESIGN-CHAIN §2-b)과 rip 폭(`rw`).
        if self.uses_x87(op):
            for a in ("UINT32 cur_rip", "UINT8 rw"):
                if a not in out:
                    out.append(a)
        for r in dict.fromkeys(r for (_n, _i, r) in impl):
            for a in self.RES_ARGS.get(r, ()):
                if a not in out:
                    out.append(a)
        # ★★«번호 붙은» 자리의 자원도 인자를 청구할 수 있다.  위 고리는
        #   `IMPLICIT_RES`(번호 없는 자리)만 보므로, 피연산자에 매인 자원은
        #   빠진다 — `SEG<2>[o.reg]`(POP Sreg)가 그 경우다.  ∴ 몸이 쓰는 자원
        #   전부를 본다 (겹치면 위에서 이미 들어갔다).
        for r in self.op_resources(op):
            for a in self.RES_ARGS.get(r, ()):
                if a not in out:
                    out.append(a)
        # ★폭 축이 «없는» proc 만 폭을 인자로 받는다.  판정을 실제 W 로 하면
        #   특수화마다 서명이 달라져 typedef 와 어긋난다 (실측으로 그랬다).
        if self.width_param(op) is None \
                and any(r in ("STK", "IPVAL") for (_n, _i, r) in impl):
            out.append("UINT8 w")
        # ★문맥 비트 — 자원이 아니라 «프리미티브» 가 청구한다.
        for pr in self.ctx_prims(op):
            a = "UINT32 %s" % self.PRIM_CTX[pr][0]
            if a not in out:
                out.append(a)
        return out

    def spec_iter(self, op, fam_param, mem, binds, kaxes, faxes):
        """이 proc·멤버의 특수화들 → `(sp, 치환체|None)`.

        ★★**`<>` 선언에서** 열거하고 치환체를 만든다.  `MONO_LEGACY` 의 이름만 옛 길
          (자리에서 축을 되찾는다)이다."""
        if op.name not in MONO_LEGACY:
            from .mono import Mono
            M = Mono(self.prog)
            _famp, axes = self.build_axes(op)
            names = [n for (n, _v) in axes]
            for combo in itertools.product(*[v for (_n, v) in axes]):
                bind = dict(zip(names, combo))
                if fam_param is not None and mem is not None:
                    bind[fam_param.name] = ("fam", fam_param.type_name, mem.name)
                mo = M.op(op, bind)
                mp = self.mono_places(mo)
                # ★종류도 폭도 «치환체의 본문» 에서 읽는다 — 축을 안 되찾는다.
                # ★이름에 쓰는 «종류» 는 **선언에 종류 축이 있는 자리**만이다 —
                #   축이 없는 자리(못박힌 세그먼트 …)는 이름에서 `x` 로 칸을 남긴다.
                kax = {i: k for (_n, i, k) in binds}
                kmono = {num: res for (_nm, res, _w, num, _sl) in mp if num is not None}
                fset = {n for (n, _c) in faxes}
                sp = dict(w=bind[names[0]][1],
                          kinds={i: (self.MONO_KIND.get(kmono.get(i), kmono.get(i))
                                     if kax.get(i) else None)
                                 for (_n, i, _k) in binds},
                          axes={n: bind[n][1] for n in names[1:] if n in fset})
                yield sp, mo
            return
        for wv in self.op_widths(op):
            for combo in itertools.product(*kaxes):
                yield dict(w=wv,
                           kinds={i: combo[n]
                                  for n, (_nm, i, _k) in enumerate(binds)},
                           axes={nm: combo[len(binds) + j]
                                 for j, (nm, _cs) in enumerate(faxes)}), None


    def width_param(self, op):
        for p in op.params:
            if p.binding == "build" and p.type_name == "width":
                return p
        return None

    def op_widths(self, op):
        """이 proc 의 폭 축 «값들».  ★`WIDTHS` 가 아니다 — 부분집합이 있을 수 있다
        (`w: width{2|4}`).  x86 의 IMUL 2/3-피연산자에는 바이트 폼이 없고, 그
        사실을 방어 코드가 아니라 축의 부재로 말한다.  ★첨자 식·표 차원이
        이 하나를 읽으므로 갈릴 자리가 없다."""
        wp = self.width_param(op)
        if wp is None:
            # ★★폭 축이 «없는» proc 이 있다 (CLC/STC/CMC/CLD/STD: 플래그에
            #   폭이 없다).  여기서 `WIDTHS` 를 돌려주면 **축의 부재를 축의 전체로**
            #   읽는 것이고, 검사 축 5 에 생성 축 15 가 나온다 — 「없는 특수화는
            #   축의 부재로 말한다」의 정반대다.
            return [None]
        if wp.subset:
            return [w for w in WIDTHS if w in wp.subset]
        return list(WIDTHS)

    def kind_cases(self, op, kindp):
        """그 자리 종류 축의 «경우» — 부분집합이 적용된 **선언 순서**다.
        표의 첨자가 이 순서이므로 wrapper 의 인덱스 식도 여기서 유도된다."""
        if kindp is None:
            return [None]
        p = {q.name: q for q in op.params}[kindp]
        ax = self.axes[p.type_name]
        cases = [c.name for c in ax.cases]
        if p.subset:
            cases = [c for c in cases if c in p.subset]
        return cases

    def emit_skip_reason(self, op, fam_param=None):
        """이 자리 레인 proc 을 «못 내리는» 이유 — 없으면 None.  ★문이 여럿이면 여럿 다 적는다."""
        out = []
        miss = sorted({r for (_n, _i, r) in self.implicit_binds(op)
                       if r in self.RES_NO_CELL})
        if miss:
            out.append("자원 %s 의 읽기/쓰기 칸이 «비어 있다»" % "·".join(miss))
        # ★calc 레인의 «게스트 플래그 산출» 은 특수화마다 레인이 갈리므로
        #   `spec_skip_reason` 이 묻는다 (여기서 물으면 한 특수화 때문에 통째로 죽는다).
        return " · ".join(out) or None

    # ★★자원 이름 → 자리 «종류».  치환체에서는 종류가 **구조**다 — `GPR<4>[…]`
    #   인지 `MEM<4>[…]` 인지가 그대로 답이고, 축을 되찾을 일이 없다.
    MONO_KIND = {"GPR": "REG", "MEM": "MEM", "HOLE": "IMM"}

    def mono_cond(self, mo):
        """치환체가 든 바인드로 «축 판별» 을 답하는 함수 — 없으면 None.

        ★규칙의 사본을 안 만든다: 판정은 `Mono.cond` 그대로다 (축이면 참/거짓,
          런타임 조건이면 None)."""
        bind = getattr(mo, "bind", None)
        if bind is None:
            return None
        from .mono import Mono
        M = Mono(self.prog)
        return lambda e: M.cond(e, bind)

    @staticmethod
    def _has_binary(n):
        if isinstance(n, list):
            return any(EmBackend._has_binary(x) for x in n)
        if isinstance(n, A.Binary):
            return True
        if not isinstance(n, A.Node):
            return False
        return any(EmBackend._has_binary(getattr(n, sl, None))
                   for sl in A._slots_of(type(n)))

    @staticmethod
    def dep_addr_val(st, e):
        """「값에 달린 주소」(`MEM<w>[seg : ea + v]`)의 **`v` 이름** — 없으면 None.

        ★★이 함수가 「무엇을 지원하나」의 **단 하나의 표**다.  받는 모양은 하나뿐:
          둘째 첨자가 `<불투명한 offset 식> + <이름>` (또는 그 반대 순서).  그 밖의
          덧셈·세그먼트 자리의 덧셈은 **거절**한다 — 접근 레시피가 「오프셋 뒤에
          레지스터 하나를 더한다」 한 모양이라, 다른 모양을 받으면 조용히 다른 것이
          구워진다.
        ★★검사기는 `offset + val` 을 이미 받아 준다.  그래서 여기서 안 가르면
          **덧셈이 조용히 사라진 채 컴파일된다** — 나가는 바이트가 «멀쩡해 보이는»
          부류라 어떤 게이트도 못 본다."""
        if EmBackend._has_binary(e.seg):
            raise DslError(
                "세그먼트 자리의 덧셈은 «값에 달린 주소» 가 아니다 — 조립기가 내는 "
                "것은 «오프셋 뒤의 덧셈» 하나다 (`LANGUAGE.md` §5.2 «값에 달린 주소»)", st.tok)
        a = e.arg
        if not EmBackend._has_binary(a):
            return None
        if not (isinstance(a, A.Binary) and a.op == "+"):
            raise DslError(
                "`%s<…>[…]` 의 둘째 첨자에서 받는 덧셈은 **맨 바깥의 `+` 하나**뿐이다"
                % e.base, st.tok)
        lo, ro = a.lhs, a.rhs
        nm = (ro.id if isinstance(ro, A.Name) else
              lo.id if isinstance(lo, A.Name) else None)
        other = ro if nm is None else (lo if isinstance(ro, A.Name) else ro)
        if nm is None or EmBackend._has_binary(other):
            raise DslError(
                "「값에 달린 주소」는 `… + <이름>` 이어야 한다 — 더한 값이 어느 "
                "레지스터에 사는지를 이름으로 말해야 구멍의 상수 바인딩이 선다 "
                "(`LANGUAGE.md` §5.2 «값에 달린 주소»)", st.tok)
        return nm

    def mono_places(self, mo):
        """치환체의 자리 사실 → [(이름, 자원, 폭, 소괄호인자 번호|None, 슬롯|None)].

        ★★백엔드가 «자리에 대해 아는 전부» 가 여기서 나온다.  치환체에서는 축을
          되찾을 것이 없다."""
        pn = {p.name: i for i, p in enumerate(mo.params)}
        out = []
        for st in mo.body.stmts:
            if not isinstance(st, A.Place):
                continue
            e = st.expr
            res, w, num, slot = None, None, None, None
            if isinstance(e, A.Index):
                self.dep_addr_val(st, e)      # ★모양을 여기서 가른다 (거절 포함)
                res = e.base
                w = e.width.val if isinstance(e.width, A.IntLit) else e.width
                # ★칸(못박힌 번호)은 첨자 «안» 에서 찾는다 — 곧장 리터럴인 것
                #   (`GPR<1>[0]`)도 있지만 한 겹 안에 있는 것도 있다
                #   (`PORT<2>[portsel(2)]`).  「첫 정수 리터럴」 하나로 둘 다 받는다
                #   — 이름이 든 첨자(`GPR<w>[o.reg]` · `MEM<w>[o.seg : o.ea]`)는
                #   리터럴이 없으므로 **안 걸린다**.
                slot = A_first_int(e.arg)
            else:
                res = type(e).__name__
                w = getattr(e, "width", None)
                w = w.val if isinstance(w, A.IntLit) else w
            # ★어느 «소괄호 인자» 의 것인가 — 식 안에 그 이름이 나오면 그것이다.
            seen = []
            def look(n):
                if isinstance(n, list):
                    for x in n: look(x)
                    return
                if not isinstance(n, A.Node): return
                if isinstance(n, A.Name) and n.id in pn: seen.append(pn[n.id])
                for sl in A._slots_of(type(n)): look(getattr(n, sl, None))
            look(e)
            if seen:
                num = seen[0]
            out.append((st.name, res, w, num, slot))
        return out

    # ★치환체의 «노드 이름» → 자원 이름.  `mono_places` 는 Index 가 아닌 자리를
    #   클래스 이름으로 준다.
    MONO_NODE_RES = {"StkPlace": "STK", "FlagsPlace": "FLAGS",
                     "BranchPlace": "BRANCH", "IpPlace": "IPVAL",
                     "StrPlace": "STR"}

    def mono_facts(self, op):
        """★★**자리 사실의 단 하나의 출처** — 치환체들에서 «접어» 낸다.

        → [(이름, 자원, 번호|None, 칸|None, 폭|None, 종류축|None)] (첫 등장 순서).

        ★★왜 치환 «후» 인가.  표면 AST 에서 읽으면 정의상 같은 두 표현이 갈린다
          (fn 을 안 지난 자리 · `if k is MEM { … }` 안의 자리).  치환 후에는 표면이
          사라지므로 그 갈림이 «생길 수가 없다».

        ★시그니처는 proc 하나에 하나여야 하는데 치환 후 사실은 특수화마다 다르다.
          ∴ **접는다**:
            · 자원·번호·칸 — 특수화마다 같다 (다르면 그건 종류 축이다, 아래)
            · 폭          — 모든 특수화에서 같으면 그 값, 갈리면 None (= 축의 폭)
            · 종류 축     — 그 축만 흔들었을 때 **자원이 바뀌는** 자리에 그 축이
                            묶인 것이다.  ★부분집합이 «하나» 여도 잡히게 축은
                            «선언된 전체 경우» 로 흔든다 (`dk: opnd_kind{REG}` 도
                            여전히 `dk` 에 묶여 있다).
        ★조합 하나가 mono 에서 죽으면 **건너뛴다** — 그 proc 이 안 받는 조합이다."""
        key = id(op)
        if key in self._mono_facts_memo:
            return self._mono_facts_memo[key]
        from .mono import Mono
        M = Mono(self.prog)
        famp, axes = self.build_axes(op)
        names = [n for (n, _v) in axes]
        fams = ([m.name for m in self.families[famp.type_name].members]
                if famp is not None else [None])

        def wide(vals):
            """선언된 «전체 경우» 로 넓힌다 — 종류 축을 흔들 수 있게."""
            v0 = vals[0] if vals else None
            if isinstance(v0, tuple) and v0[0] == "case":
                t = v0[2]
                return [("case", c.name, t) for c in self.axes[t].cases]
            return vals

        def scan(axvals):
            """이 축 값들로 훑은 «이름 → (자원, 번호, 칸, {폭…})»."""
            got, order = {}, []
            for combo in itertools.product(*axvals):
                for mem in fams:
                    bind = dict(zip(names, combo))
                    if famp is not None:
                        bind[famp.name] = ("fam", famp.type_name, mem)
                    try:
                        mp = self.mono_places(M.op(op, bind))
                    except Exception:
                        continue           # 이 proc 이 안 받는 조합
                    for (nm, res, w, num, slot) in mp:
                        r = self.MONO_NODE_RES.get(res, res)
                        # ★못박힌 세그먼트 ↔ 인코딩이 고른 것 — 갈림은 «번호» 다
                        if r == "SEG" and num is None:
                            r = "SEGFIX"
                        if nm not in got:
                            got[nm] = [r, num, slot, set()]
                            order.append(nm)
                        got[nm][3].add(w)
                        if got[nm][0] != r:
                            got[nm][0] = None      # 자원이 갈린다 = 종류 축
                    # 자원이 갈리는 자리는 위에서 None 이 된다
            return got, order

        base = [v for (_n, v) in axes]
        got, order = scan(base)
        # ★★종류 축 — 「그 축만 흔들었을 때 자원이 바뀌는가」로 찾는다.  **다른
        #   축은 붙잡는다** — 안 붙잡으면 이미 흔들리고 있는 자리가 «첫 축» 에
        #   붙어 버린다 (실측: 전부 폭 축 `w` 로 잡혔다).
        kind_of = {}
        for j, (an, _v) in enumerate(axes):
            vals = wide(base[j])
            if len(vals) < 2:
                continue                    # 흔들 것이 없다
            held = [[v[0]] for v in base]
            held[j] = vals
            g2, _o2 = scan(held)
            for nm, ent in g2.items():
                if ent[0] is None:          # 이 축을 흔드니 자원이 바뀐다
                    kind_of.setdefault(nm, an)
        out = []
        for nm in order:
            r, num, slot, ws = got[nm]
            wv = list(ws)[0] if len(ws) == 1 else None
            out.append((nm, r, num, slot, wv, kind_of.get(nm)))
        self._mono_facts_memo[key] = out
        return out

    def build_axes(self, op):
        """★★`<>` 를 **선언에서** 읽는다 (사용자 지침).

        → `(family 파라미터 | None, [(이름, [값…]), …])`.  값의 모양은 검사기의
          `Spec.bind` 와 **같다** — 출처가 하나여야 한다.

        ★자리를 통해 «되찾지» 않는다 — 번호 없는 자리(`IMPLICIT_RES`)에 붙은 축이
          사라진다.
        ★순서는 «폭 먼저, 그다음 선언 순서» 다 — proc 표의 첨자가 그 순서이고,
          family 는 표 자체를 가른다(차원이 아니다)."""
        famp = None
        wp = self.width_param(op)
        rest = []
        for p in op.params:
            if p.binding != "build":
                continue
            if p.type_name in self.families:
                famp = p
                continue
            if wp is not None and p.name == wp.name:
                continue
            if p.type_name not in self.axes:
                continue
            cases = [c.name for c in self.axes[p.type_name].cases]
            if p.subset:
                cases = [c for c in cases if c in p.subset]
            rest.append((p.name, [("case", c, p.type_name) for c in cases]))
        # ★폭 차원은 **언제나** 선다 — 폭 축이 없는 proc 도 `op_widths` 가 `[None]`
        #   하나를 준다.  진법 1 이라 정보가 0 이다.
        wname = wp.name if wp is not None else "w"
        out = [(wname, [("width", w) for w in self.op_widths(op)])]
        return famp, out + rest

    def free_axes(self, op):
        """«자유 축» — 폭도 자리 종류도 가족도 아닌 생성 축 (문자열 명령).

        ★`addr_size` 가 그 예다 — 자리의 «종류» 가 아니라 **주소가 접히는 폭**이고,
          그 자리(`STR`)는 인코딩에 번호가 없어(`implicit_binds`) 종류 축이 실릴 칸이 없다.
        ★첨자는 «선언 순서» 다 — 자리 종류 축 **다음**에 온다."""
        used = {k for (_n, _i, k) in self.place_binds(op) if k}
        wp = self.width_param(op)
        out = []
        for p in op.params:
            if p.binding != "build" or p.type_name not in self.axes:
                continue
            if p.type_name == "width" or (wp is not None and p.name == wp.name):
                continue
            if p.name in used:
                continue
            cases = [c.name for c in self.axes[p.type_name].cases]
            if p.subset:
                cases = [c for c in cases if c in p.subset]
            # ★경우가 «하나» 면 축이 아니라 **상수**다 — 진법 1 차원은 정보가 0 인데
            #   자유 축으로 세우면 소비자가 그것을 주소 크기 축(`A16`/`A32`)으로
            #   읽어 「경우 이름에서 폭을 못 읽는다」로 죽는다.  상수는 시그니처의
            #   `_const_ax` 가 든다.
            if len(cases) < 2:
                continue
            out.append((p.name, cases))
        return out

    def spec_contract(self, op, mem, sp):
        """이 특수화의 계약 (검사기가 유도한 것).  키는 `self.ctr` 의 모양이다."""
        b = {}
        wp = self.width_param(op)
        if wp: b[wp.name] = sp["w"]
        for (_n, i, k) in self.place_binds(op):
            if k: b[k] = sp["kinds"][i]
        for p in op.params:
            if p.binding == "build" and p.type_name in self.families and mem is not None:
                b[p.name] = mem.name
        # ★자유 축도 계약의 키다 — 빠뜨리면 이 특수화의 계약이 «없는» 것이 되고
        #   (`.get` 이 None), 접근 모드·폴트 순서를 백엔드가 다시 추측하게 된다.
        b.update(sp.get("axes") or {})
        return self.ctr.get((op.name,) + tuple(sorted(b.items())))


    def rmw_operands(self, op, mem, sp):
        """계약이 «RW 한 번» 이라고 말한 피연산자 번호들."""
        c = self.spec_contract(op, mem, sp)
        if c is None:
            return None                      # 계약을 못 찾았다 → 호출처가 거절한다
        return {self.access_opnd(c, a) for a in c.accesses
                if a.get("mode") == "rw"}

    def access_opnd(self, ctr, acc):
        """계약의 접근 하나 → **피연산자 번호**.

        ★자리를 «식별» 하는 것은 fn import 의 **인스턴스**다 — `MEM<w>[ea()]` 의
        `ea#1`.  인스턴스가 옳은 식별자다(호출 지점마다 하나 — 괄호가 «코드가 꽂힌다» 를 말한다).  번호로 옮기는 것은
        계약이 실어 주는 «그 인라인 호출의 값 인수» 로 한다 — ★호출 순서와 자리
        선언 순서가 같다는 «가정» 에 기대지 않는다."""
        o = acc.get("opnd")
        if not isinstance(o, str) or "#" not in o:
            return o
        inst = int(o.rsplit("#", 1)[1])
        rec = ctr.inst_args.get(inst)
        if rec is None:
            return None
        # ★번호를 «나르는» 파라미터를 타입으로 찾는다.
        #   · 옛 표면: `opnd_index`
        #   · 새 표면: **레코드 타입**(구멍 묶음) — 번호는 그 파라미터의 위치이고
        #     검사기가 이미 `args` 에 적어 두었다.
        for ty, v in zip(rec["types"], rec["args"]):
            if ty == "opnd_index" or ty in self.rtypes:
                return v
        return None

    def imm_operands(self, op):
        """즉치가 «가능한» 피연산자 **전부** (피연산자 번호의 목록).

        ★렌더는 즉치를 **피연산자마다** 든다 (`imms[바인드 순번]`) — 둘이어도
          구멍이 둘일 뿐이다.  «하나까지» 는 인라인 emitter 레인(`UINT32 imm` 인수 하나)의 제약이라
          그 레인이 청구할 때만 거절한다 (`imm_operand_l2`)."""
        prm = {p.name: p for p in op.params}
        out = []
        for (_n, i, k) in self.place_binds(op):
            if k is None or k not in prm:
                continue
            # ★`subset` 이 None 은 «축 전체» 이지 «IMM 이 있다» 가 아니다.
            #   축 자신에 IMM 이 없는 셰이프(MOVZX/MOVSX — 원천이 r/m 뿐이다)에서
            #   쓸데없는 `UINT32 imm` 인수가 생긴다.  축의 «경우» 를 본다.
            if "IMM" in self.kind_cases(op, k):
                out.append(i)
        return out

    def imm_operand(self, op):
        """즉치가 «가능한» 첫 피연산자 (축의 부분집합이 말해 준다)."""
        imms = self.imm_operands(op)
        return imms[0] if imms else None

    def imm_operand_l2(self, op):
        """인라인 emitter 레인의 즉치 — 인수 `UINT32 imm` 하나뿐이라 «하나까지» 다."""
        imms = self.imm_operands(op)
        if len(imms) > 1:
            raise DslError("emitter 백엔드는 즉치 가능 피연산자 하나까지 — 둘은 조각 "
                           "레인(`imms[]`)만 든다", op.tok)
        return imms[0] if imms else None

    # ── L2 셰이프 인식 ───────────────────────────────────────────────────
    # ★★자리 종류의 «단 하나의» 표.  fn 의 반환문에서 읽는다 — 자리를 만드는 것은
    #   언제나 fn 이라는 규약이 여기서 값을 한다.
    #   ★이 표가 하나인 것이 요점이다: 종류를 아는 곳이 여럿이면 「이 백엔드는 이
    #     종류를 모른다」가 셰이프별 인식기로 새어 나온다.
    RES_OF_NODE = ((A.StkPlace, "STK"), (A.FlagsPlace, "FLAGS"),
                   (A.BranchPlace, "BRANCH"), (A.IpPlace, "IPVAL"),
                   (A.StrPlace, "STR"))
    # 자리 번호가 «없는» 종류 — 인코딩이 안 적는다.  서명에 lop 이 안 붙는다.
    IMPLICIT_RES = ("STK", "FLAGS", "BRANCH", "IPVAL", "SEGFIX", "STR")
    # ★«자원 × 방향» 표에서 아직 빈 칸 — 비었다.  남은 문은 `emit_skip_reason` 이 이름으로 적는다.
    RES_NO_CELL = ()
    SEG_NAMES_P  = ("ES", "CS", "SS", "DS", "FS", "GS")

    def seg_fixed_name(self, op, nm):
        """`place sg = seg_ds<2>()` → "DS".  ★못박힌 세그먼트의 «이름» 이다.
        `SEGFIX` 라는 종류만으로는 어느 세그먼트인지 모른다."""
        fns = {x.name: x for x in self.prog.fns}
        for st in op.body.stmts:
            if not (isinstance(st, A.Place) and st.name == nm):
                continue
            e = st.expr
            if not (isinstance(e, A.Call) and isinstance(e.fn, A.Name)):
                continue
            f = fns.get(e.fn.id)
            if f is None:
                continue
            for x in f.body.stmts:
                if isinstance(x, A.Return) and isinstance(x.expr, A.Index) \
                        and x.expr.base == "SEG" and isinstance(x.expr.arg, A.Name):
                    return x.expr.arg.id
        return None

    STR_IDX_SLOT = {"SI": 6, "DI": 7}

    def str_ret(self, e):
        """`place x = <fn><…>(…)` 가 «움직이는 자리» 를 내면 그 `StrPlace`.

        ★자리를 만드는 것은 언제나 `fn` 이므로 자리의 «구성» 이 반환문 하나에 있다."""
        if not (isinstance(e, A.Call) and isinstance(e.fn, A.Name)):
            return None
        f = {x.name: x for x in self.prog.fns}.get(e.fn.id)
        if f is None:
            return None
        for x in f.body.stmts:
            if isinstance(x, A.Return) and isinstance(x.expr, A.StrPlace):
                return x.expr, f
        return None

    def str_info(self, op, nm, sp):
        """«움직이는 자리» 의 굳은 사실 — 세그먼트 · 인덱스 슬롯 · 주소 크기.

        ★축이 굽히므로 **빌드 상수**다.
        ★자리가 아니면 None.  못 굽는 구성이면 **거절**한다 (조용히 0 을 굽지
          않는다)."""
        st = next((x for x in op.body.stmts
                   if isinstance(x, A.Place) and x.name == nm), None)
        if st is None:
            return None
        got = self.str_ret(st.expr)
        if got is None:
            return None
        splc, f = got
        # fn 의 형식 축 → 이 호출이 준 실제 (proc 의 축 이름)
        bind = {bp.name: ba for bp, ba in zip(f.bparams, st.expr.bargs or [])}
        aname = getattr(splc.asize, "id", None)
        aarg = bind.get(aname)
        acase = (sp.get("axes") or {}).get(getattr(aarg, "id", None))
        if acase is None:
            raise DslError("«움직이는 자리» 의 주소 크기 축이 이 특수화에 굽히지 "
                           "않았다 — 자유 축(`free_axes`)이 아니다", st.tok)
        # ★★「어느 경우가 32 비트인가」는 **경우 이름**이 말한다 (`A16` · `A32`).
        #   컴파일러 안에 표를 두면 축이 늘 때 조용히 낡는다 — 못 읽는 이름은
        #   여기서 **거절**한다.
        digits = "".join(ch for ch in acase if ch.isdigit())
        if digits not in ("16", "32"):
            raise DslError("주소 크기 축의 경우 이름 `%s` 에서 폭을 못 읽는다 "
                           "— `A16`/`A32` 꼴이어야 한다" % acase, st.tok)
        aw = 2 if digits == "16" else 4
        if splc.idx not in self.STR_IDX_SLOT:
            raise DslError("«움직이는 자리» 의 인덱스가 SI/DI 가 아니다", st.tok)
        # ★★`seg` 이 None 이면 «디코더가 정한 값» 인 폼(LODS/MOVS/CMPS)이다 —
        #   `str_pack` 이 세그먼트 자리를 0 으로 굽고, 세그먼트는 proc 의 세그먼트
        #   열쇠로 온다.  못박힌 폼은 상수 하나가 셋을 다 진다.
        seg = splc.seg if isinstance(splc.seg, str) else None
        return dict(seg=seg, slot=self.STR_IDX_SLOT[splc.idx], aw=aw,
                    idx=splc.idx)

    def stk_base(self, e):
        """`place x = STK<w>[SS : …]` (직접이든 fn 을 거쳐서든)의 **밑** — "SP" | "BP".  STK 가 아니면 None."""
        if isinstance(e, A.StkPlace):
            return getattr(e, "base", "SP")
        if not (isinstance(e, A.Call) and isinstance(e.fn, A.Name)):
            return None
        f = {x.name: x for x in self.prog.fns}.get(e.fn.id)
        if f is None:
            return None
        for x in f.body.stmts:
            if isinstance(x, A.Return) and isinstance(x.expr, A.StkPlace):
                return getattr(x.expr, "base", "SP")
        return None

    def place_res(self, e):
        """`place x = <fn><…>(…)` 의 «자원 종류».  모르면 None (평범한 피연산자)."""
        if not (isinstance(e, A.Call) and isinstance(e.fn, A.Name)):
            return None
        f = {x.name: x for x in self.prog.fns}.get(e.fn.id)
        if f is None:
            return None
        for x in f.body.stmts:
            if not isinstance(x, A.Return):
                continue
            for (cls, nm) in self.RES_OF_NODE:
                if isinstance(x.expr, cls):
                    return nm
            # ★★`FAR` — 먼 포인터.  «접근이 하나» 이고 그 크기가 `w + 2` 다
            #   (오프셋 w + 선택자 2).  MEM 갈래로 떨어지면 w 바이트만 읽어
            #   선택자가 **언제나 0** 이 된다.
            if isinstance(x.expr, A.Index) and x.expr.base == "FAR":
                return "FAR"
            if isinstance(x.expr, A.Index) and x.expr.base == "SEG":
                # ★못박힌 이름(LDS→DS) ↔ 인코딩이 고른 것(MOV Sreg).  둘의 차이가
                #   CS 가드의 유무이고, 그것이 자리의 첨자에서 나온다.
                return ("SEGFIX" if (isinstance(x.expr.arg, A.Name)
                                     and x.expr.arg.id in self.SEG_NAMES_P)
                        else "SEG")
        return None

    # ★자원별 «추가 인자» — 배치의 사실을 래퍼가 실어 준다.  자원이 스스로
    #   무엇을 필요로 하는지 여기 한 곳에 적는다 (셰이프마다 적지 않는다).
    # ★`tw`(taken 폭)는 여기 «없다» — 명령이 계산하는 값이라 proc 의 컴파일 인수
    #   (`w` 축)다.  `fw`(폴스루 폭 = CS.D)는 문맥이라 여전히 인자로 온다.
    RES_ARGS = {"BRANCH": ("UINT32 ft", "UINT32 taken", "UINT8 fw"),
                "IPVAL":  ("UINT32 next_rip",),
                # ★★세그먼트 «적재» 는 모드마다 **하는 일이 다르다** (ARCHITECTURE §6):
                #   리얼 = 선택자 + base=sel<<4 · V86 = 거기에 attrib/limit 두 줄 더 ·
                #   PM = 기술자 걷기(프림) + 폴트.  그 셋을 문맥으로
                #   가르려면 자원이 문맥을 청구해야 한다 (BRANCH 의 `fw` 와 같은 길).
                # ★못박힌 세그먼트(LDS/LES/LFS/LGS)도 «같은 적재» 다 — 자원 이름만
                #   다르다(`SEGFIX`).  빠뜨리면 그 넷만 모드가 안 갈린다.
                "SEG":    ("UINT32 pe", "UINT32 v86"),
                "SEGFIX": ("UINT32 pe", "UINT32 v86")}

    # ★★«문맥 비트» — 명령이 아니라 실행 문맥(CS.D)이 정하고 바이트 수열을 가른다.
    #   DSL 에 «없다»: 컴파일러가 양쪽을 굽고 모드 워드가 고른다.  `flags_live` 가
    #   같은 자리의 선례이고, proc 첨자가 그만큼 곱해진다.
    #: 자리 첨자 → 못박힌 세그먼트 이름.  `emit_body` 가 proc 마다 채운다.
    _segfix = {}

    RES_CTX = {"BRANCH": (("fw", (2, 4)),),
               "SEG":    (("pe", (0, 1)), ("v86", (0, 1))),
               "SEGFIX": (("pe", (0, 1)), ("v86", (0, 1)))}

    # ★★블록 캐시 키에 «있는» 모드 비트 (jit.c: dc_mode = CS.D | PE<<1 | VM<<2).
    #   한 번역본 안에서 고정이므로 런타임에 물으면 안 된다 — 컴파일러가 양쪽을
    #   굽고 모드 워드가 고른다.  `fw`(CS.D)가 이미 지나는 길과 같은 자리다.
    #   ★키에 «없는» CPL·IOPL·CR4.VME 은 여기 안 온다 — 한 블록 안에서도 변한다.
    # ★문맥 이름 → `jit_internal.h` JASM_CTX_* 비트.
    CTX_Q = {"pe": "JASM_CTX_PE", "v86": "JASM_CTX_V86",
             "fw": "JASM_CTX_CSD", "rw": "JASM_CTX_CSD", "nu": "JASM_CTX_NU"}
    PRIM_CTX = {"pe": ("pe", (0, 1)), "v86": ("v86", (0, 1)),
                # ★§no-undef — 키에 «없는» 문맥이지만 번역 동안 고정이다: 값이 바뀌면 런타임이 번역을 버린다
                #   (`jit_no_undef_refresh`).  그래서 CS.D 처럼 굽고 고른다.
                "no_undef": ("nu", (0, 1))}

    def uses_x87(self, op):
        """이 proc 이 «네이티브 x87» 프리미티브(`fp=True`: x87/x87m/x87cc/x87cmp)를 쓰나.

        ★§x87-ptr — 그 넷은 명령 «뒤» 에 x87 포인터(FOP/FCS/FIP, mem-form 은
          FDP/FDS 까지)를 적는다.  FIP 는 「진입 rip + 이 명령의 오프셋」이라 배치의
          사실 `cur_rip`(`JLINK_TC_CUR_RIP`)와 rip 폭 `rw`(CS.D 문맥)를 청구한다 — `device`
          가 `next_rip`·`rw` 를 청구하는 그 모양이다."""
        def _fp(e_):
            return isinstance(e_, A.Call) and isinstance(e_.fn, A.Name) \
                and PRIM_EMIT.get(e_.fn.id, {}).get("fp") is True   # ★emit 표의 `fp` (check 표엔 없다; `f(…)` 같은 족 호출은 표에 없다)
        for st in op.body.stmts:
            if isinstance(st, A.ExprStmt) and _fp(st.expr):
                return True
        for fam in self.prog.families:
            for m in fam.members:
                for st in m.body:
                    if isinstance(st, A.ExprStmt) and _fp(st.expr) \
                            and self.op_uses_family(op, fam):
                        return True
        return False


    def ctx_prims(self, op):
        """이 proc 의 몸이 쓰는 «문맥» 프리미티브 이름 — 술어 안까지 본다."""
        preds = {f.name: f for f in self.prog.fns
                 if getattr(f, "ret", None) == "bool"}
        found, seen = [], set()

        def walk(n):
            if isinstance(n, A.Call) and isinstance(n.fn, A.Name):
                if n.fn.id in self.PRIM_CTX and n.fn.id not in seen:
                    seen.add(n.fn.id); found.append(n.fn.id)
                # ★§op-proc — proc 호출은 `pe` 문맥을 청구한다: proc 은 pe 마다 굽혀 있고(`DSL_PROC_*_IDX` 의 끝 자릿수),
                #   부르는 몸의 문맥이 그 벌을 고른다 (DESIGN-PROC §16 ①).
                if n.fn.id in {p_.name for p_ in getattr(self.prog, "procs", [])} and "pe" not in seen:
                    seen.add("pe"); found.append("pe")
                f_ = preds.get(n.fn.id)
                if f_ is not None:
                    for st_ in f_.body.stmts:
                        walk(st_)
            for sl in getattr(n, "__slots__", ()):
                v = getattr(n, sl, None)
                for x in (v if isinstance(v, list) else [v]):
                    if isinstance(x, A.Node):
                        walk(x)
                    elif hasattr(x, "stmts"):
                        for st_ in x.stmts:
                            walk(st_)
        for st in op.body.stmts:
            walk(st)
        # ★§no-undef — 의미가 노브에 따라 갈리는 프리미티브(`undef_dep`)를 쓰면 문맥을 암묵으로 청구한다.
        if "no_undef" not in seen and self.uses_undef_dep(op):
            found.append("no_undef")
        return found

    def uses_undef_dep(self, op):
        """이 proc 이 (몸이나 쓰는 family 멤버에서) `undef_dep` 프리미티브를 부르나."""
        hit = []

        def walk(n):
            if hit:
                return
            if isinstance(n, A.Call) and isinstance(n.fn, A.Name) \
                    and PRIMS.get(n.fn.id, {}).get("undef_dep"):
                hit.append(n.fn.id)
                return
            for sl in getattr(n, "__slots__", ()):
                v = getattr(n, sl, None)
                for x in (v if isinstance(v, list) else [v]):
                    if isinstance(x, A.Node):
                        walk(x)
                    elif hasattr(x, "stmts"):
                        for st_ in x.stmts:
                            walk(st_)
        for st in op.body.stmts:
            walk(st)
        for fam in self.prog.families:
            if self.op_uses_family(op, fam):
                for m in fam.members:
                    for st in m.body:
                        walk(st)
        return bool(hit)

    def implicit_binds(self, op):
        """번호 없는 자리 → [(이름, 합성번호(음수), 종류)].

        ★번호를 음수로 두는 이유는 `fixed_binds` 와 같다: 아래 기계가 전부 «자리
          번호» 로 도는데 이 자리들은 피연산자가 아니다.  번호대는 fixed 다음이다."""
        base = len(self.fixed_binds(op))
        out = []
        for (nm, r, _num, _sl, _w, _k) in self.mono_facts(op):
            if r in self.IMPLICIT_RES:
                out.append((nm, -(base + len(out) + 1), r))
        return out



    def place_binds(self, op):
        """`place x = operand<k,…>(i);` → [(이름, i, 종류 축 파라미터 이름)].
        ★백엔드 규약: `opnd_index` 를 받고 `place` 를 돌려주는 fn = 피연산자 접근자.
        자리 종류 축은 특수화가 굽는다.

        ★출처는 `mono_facts` 다 — 치환 «후» 다 (이 파일 §mono_facts 의 「왜」)."""
        return [(nm, num, kax) for (nm, r, num, sl, _w, kax) in self.mono_facts(op)
                if num is not None and r not in self.IMPLICIT_RES]

    def fixed_binds(self, op):
        """★**암묵 자리** — 인코딩에 «없는» 자원 (MUL/IMUL 1-피연산자).

        → [(이름, 합성 번호(음수), 레지스터 번호, 폭)].  번호를 음수로 두는 이유는
        아래 기계가 전부 «자리 번호» 로 도는데 이 자리는 피연산자가 아니기 때문이다 —
        섞이면 서명·표가 조용히 어긋난다.  ★함수 인수도 구멍도 안 생긴다 (변위가 빌드 상수다).

        ★못박힌 자리 = 「칸이 리터럴이고 소괄호 인자를 안 쓰는」 자리다 — 치환체에서는
          **첨자 자체가 말해 준다**."""
        out = []
        for (nm, _r, num, sl, w, _k) in self.mono_facts(op):
            if sl is not None and num is None:
                out.append((nm, -(len(out) + 1), sl, w))
        return out


    def place_widths(self, op):
        """`place x = operand<k, W>(i)` 의 **자리별 폭** (피연산자 번호로 키).

        ★폭이 proc 마다 하나라는 가정은 틀리다 — x86 의 시프트에서 값은 폭 w 지만
        **카운트는 언제나 바이트**다 (imm8 · CL).  그 사실이 DSL 에 `operand<…, 1>`
        로 적혀 있고, 여기서 읽어 접근이 «그 자리의 폭» 으로 나가게 한다.
        리터럴이 아니면 None — 특수화의 폭을 쓴다.

        ★★치환체에서는 「리터럴로 적혔나」를 **접기가 답한다**: 모든 특수화에서
          폭이 같으면 그것이 적힌 폭이고, 갈리면 축의 폭이라 None 이다.
        ★★**인코딩된 자리만** 센다 (암묵 자리는 번호가 없다).  키가 «피연산자 번호» 인데 `fixed<2>(0)`
          의 `0` 은 gpr_num 이라 같은 키에 앉는다 — `mul1b` 가 실제로 그 충돌을
          갖고 있다.  치환체에서는 그 자리가 **번호가 없어**(소괄호 인자를 안 쓴다)
          저절로 빠진다.  암묵 자리의 폭은 `fixed_binds` 가 음수 키로 따로 준다."""
        return {num: w for (_nm, _r, num, _sl, w, _k) in self.mono_facts(op)
                if num is not None}

    def implicit_widths(self, op):
        """번호 없는 자리의 **리터럴 폭** (이름 → 폭).  `IPVAL<4>` (`flow.dsl`)
        처럼 fn 이 폭을 못박은 암묵 자리.  못박혔으면 그 값, 축의 폭이면 None."""
        return {nm: w for (nm, _r, num, _sl, w, _k) in self.mono_facts(op)
                if num is None and w is not None}


    # ── ★장치 포트 전송 — **접근 기구가 CALL 이다** (IN/OUT) ────
    #
    # ★이 셰이프는 위의 일반 기계(읽기 N → 계산 → 되쓰기)를 **안 탄다**.  이유가
    #   설계다: 포트의 값은 호스트 스크래치로 «실리지» 않는다 — `ioport_dispatch`
    #   가 `c->gpr[0]` 을 직접 읽고 쓰고, 그 함수를 부르는 것이 곧 접근이다.
    #   ★즉 **CALL 이 폴백이 아니라 정석**이다: HV 축도 VM_EXIT 뒤 같은 자리로 온다.
    #   그래서 emitter 가 낼 것은 「의미론을 편 기계어」가 아니라 **호출 자리**다.
    #
    # ★그리고 이 함수가 «안» 내는 것이 경계다: 블록을 잇나(side-exit) ·
    #   `ends_branch`/`no_chain` · rip 되돌리기.  전부 **실행 정책**이고 블록의
    #   성질(코드 페이지가 remappable 창 안인가)에 달렸다 — DSL 이 알 수도 없고
    #   알아서도 안 된다.  래퍼(jit.c)가 진다.
    def offset_fn(self, e):
        """`<fn>(i)` 가 `offset` 을 내면 그 fn 을 준다 — 오프셋이 «값» 인 자리.

        ★`operand` 와 **반환 타입만** 다르다(`place` ↔ `offset`).  그 갈림이 곧
          「자리의 주소인가, 산출물인가」이다."""
        if not (isinstance(e, A.Call) and isinstance(e.fn, A.Name)):
            return None
        f = {x.name: x for x in self.prog.fns}.get(e.fn.id)
        if not A.opaque_int_fn(self.prog, f):
            return None
        return f

    def fam_argmap(self, fam_param, call):
        """family 호출의 «형식 → 실제» — `mov(d, s)` 의 `d`·`s` 가 proc 의 어느 자리인가.

        ★규칙을 **한 곳**에 둔다 — 이 값은 «레인의 사실» 이 아니라 **몸의 사실**이라
          레인 밖에 산다."""
        out = {}
        for formal, a in zip(self.families[fam_param.type_name].formals,
                             call.args):
            # ★인수는 «이름» 이어야 한다 — 자리를 가리키는 것이지 식이 아니다.
            #   이 검사도 여기 있어야 한다: 규칙과 그 전제가 갈리면 부르는 쪽마다
            #   다시 적게 된다.
            if not isinstance(a, A.Name):
                raise DslError("family 인수는 이름이어야 한다",
                               getattr(a, "tok", None))
            out[formal] = a.id
        return out

    def subst_member(self, fam_param, mem, call):
        """family 호출 → 그 멤버 본문의 «이미 개명된» 사본.

        ★대입의 **유일한 기구**다 — 두 레인이 같은 이것을 부른다."""
        return A.subst_member(mem.body, self.fam_argmap(fam_param, call))

    def specialize(self, op, fam_param, mem):
        """proc 몸에서 family 호출 «자리» 를 그 멤버 본문으로 편다 (레인 갈림 앞).

        ★그래서 받는 쪽은 가족을 **안 본다** — 「형식 인자」도 「멤버」도 없는
          평범한 문장 목록이다.
        ★★`body_is_calc` 는 여전히 **몸 자신의 문장**을 본다.  편 본문을 그
          판정에 쓰면 레인이 갈린다 — 멤버 본문의 `d = d + s` 가 `Assign/Binary` 라서
          calc 로 넘어간다.  「가족 본문의 산술」은 L2 가 담는 모양(계산 하나)이지 calc 이
          청구하는 «스크래치 위의 프로그램» 이 아니다."""
        if fam_param is None or mem is None:
            return list(op.body.stmts)
        out = []
        for st in op.body.stmts:
            if isinstance(st, A.ExprStmt) and isinstance(st.expr, A.Call) \
                    and isinstance(st.expr.fn, A.Name) \
                    and st.expr.fn.id == fam_param.name:
                out += self.subst_member(fam_param, mem, st.expr)
                continue
            out.append(st)
        return out

    def build_plan(self, op, fam_param, mem):
        """proc 몸 + family 멤버 본문 → L2 셰이프 (읽기 N → 계산 → 되쓰기).

        ★읽기/쓰기가 «멤버 본문에서 유도» 된다: 왼쪽에 나오면 store, 식 안에 나오면
        load.  그래서 `mov` 특수화는 읽기가 하나, `cmp` 는 store 가 없다 — 속성 선언
        없이 셰이프가 갈린다."""
        names = {nm: i for (nm, i, _k) in self.place_binds(op)}
        names.update({nm: i for (nm, i, _r, _w) in self.fixed_binds(op)})
        names.update({nm: i for (nm, i, _r) in self.implicit_binds(op)})
        pl = Plan()
        for st in op.body.stmts:
            if isinstance(st, A.Place):
                continue
            if isinstance(st, A.Done):
                pl.done = True
                continue
            if isinstance(st, A.ExprStmt) and isinstance(st.expr, A.Call) \
                    and fam_param is not None and isinstance(st.expr.fn, A.Name) \
                    and st.expr.fn.id == fam_param.name:
                # ★★대입은 **여기서** 끝난다.  `plan_member` 는 «이미 실제 이름인»
                #   문장을 받는다.
                # ★L2 레인은 «펴지 않고» 여기서 부른다 — 문장의 **자리**가 뜻을
                #   가른다: 멤버의 `d = s` 는 「읽고 되쓴다」이고 proc 몸의 `d = s`
                #   는 「레지스터끼리 옮긴다」(`pl.moves`)다.  펴 버리면 그 둘이
                #   한 모양이 되어 바이트가 갈린다.  calc 레인에는 그 구별이 없어
                #   («자리에 쓴다» 하나뿐) 거기서는 `specialize` 로 편다.
                self.plan_member(pl, mem,
                                 self.subst_member(fam_param, mem, st.expr),
                                 names)
                continue
            # ★proc 몸의 대입 — family 를 안 거치는 쓰기.  세 꼴이 전부다.
            if isinstance(st, A.Assign) and isinstance(st.target, A.Name) \
                    and st.target.id in names:
                tgt = names[st.target.id]
                ex = st.expr
                post = pl.compute is not None or bool(pl.stores) or bool(pl.loads)
                if isinstance(ex, A.IntLit):
                    pl.constwrites.append((tgt, ex.val, post)); continue
                if isinstance(ex, A.Name) and ex.id in names:
                    pl.moves.append((tgt, names[ex.id], post)); continue
                if self.offset_fn(ex) is not None:
                    pl.eaval = (tgt, ex.args[0].val, post); continue
            raise DslError("emitter 백엔드가 못 내리는 op 문 — L2 셰이프는 "
                           "«피연산자 바인딩 → family 적용 → done», 또는 자리에 "
                           "대한 대입(상수·다른 자리·오프셋)이다",
                           getattr(st, "tok", None))
        if not pl.done:
            raise DslError("본문이 `done` 으로 끝나지 않는다", op.tok)
        if len(pl.loads) > 3:
            raise DslError("emitter 백엔드는 자원 읽기 셋까지 내린다 "
                           "(호스트 스크래치가 RAX/RCX/R8 셋)", op.tok)
        if len(pl.stores) > 2:
            raise DslError("emitter 백엔드는 되쓰기 둘까지 내린다 "
                           "(호스트 곱의 결과가 RDX:RAX 둘)", op.tok)
        return pl

    def build_plan_mono(self, mo, op):
        """치환체 → L2 셰이프.  ★**family 가 없다** — 이미 펴져서 왔다.

        ★그래서 `build_plan` 의 「family 호출 자리」 분기도 `subst_names` 도 여기엔
          없다.  남는 것은 「자리 선언은 건너뛰고, 나머지 문을 내린다」뿐이다."""
        # ★자리 «번호» 는 선언의 사실이라 특수화가 안 바꾼다 — 원본 proc 에서 받는다
        #   (이름은 치환이 보존한다).  여기서 새로 매기면 규약이 갈린다.
        names = {nm: i for (nm, i, _k) in self.place_binds(op)}
        names.update({nm: i for (nm, i, _r, _w) in self.fixed_binds(op)})
        names.update({nm: i for (nm, i, _r) in self.implicit_binds(op)})
        pl = Plan()
        body = []
        for st in mo.body.stmts:
            if isinstance(st, A.Place):
                continue
            if isinstance(st, A.Done):
                pl.done = True
                continue
            body.append(st)
        # ★`plan_member` 는 「본문이 `.body` 인 것」을 받는다 (family 멤버가 그 모양).
        #   치환체는 `Block` 이라 그 자리에 «문 목록» 을 든 얇은 그릇을 세운다.
        class _Body:
            __slots__ = ("body", "tok")
        shim = _Body(); shim.body, shim.tok = body, mo.tok
        self.plan_member(pl, shim, body, names)
        if not pl.done:
            raise DslError("본문이 `done` 으로 끝나지 않는다", mo.tok)
        if len(pl.loads) > 3:
            raise DslError("emitter 백엔드는 자원 읽기 셋까지 내린다", mo.tok)
        if len(pl.stores) > 2:
            raise DslError("emitter 백엔드는 되쓰기 둘까지 내린다", mo.tok)
        return pl

    def plan_member(self, pl, mem, body, names):
        """family 멤버 본문 하나를 계획에 편다.

        ★`body` 는 **이미 개명된** 문장들이다 (`A.subst_names`).  여기서 형식
          인자를 다시 푸는 일은 없다 — 개명은 «대입» 이고 이 함수는 «저수준화» 다."""
        def opnd_of(nm):
            if nm not in names:
                raise DslError("`%s` 가 피연산자가 아니다" % nm, mem.tok)
            return names[nm]

        def load(nm):
            i = opnd_of(nm)
            for (v, j) in pl.loads:
                if j == i:
                    return v
            v = "v%d_" % (len(pl.loads) + 1)
            pl.loads.append((v, i))
            return v

        for st in body:
            if isinstance(st, A.Trace):
                # ★plan 레인은 «값 하나 → 자리» 의 계획이라 문 사이에 겹 호출을 심을
                #   자리가 없다.  calc 레인(`var`/산술이 있는 본문)만 낸다.
                raise DslError("`trace` 는 아직 calc 레인·모드 1 C 에서만 난다 — "
                               "이 본문은 plan 레인이다 (`var` 하나를 두면 calc 로 간다)",
                               getattr(st, "tok", None))
            if isinstance(st, A.Assign) and isinstance(st.target, A.Field):
                # ★`undef` 선언은 «값이 아니라 말» 이라 바이트를 안 낸다.  직접
                #   쓰기는 **바이트가 산출물**이므로 계획에 싣는다 (CLC/STC/CMC/CLD/STD).
                if not isinstance(st.expr, A.Undef):
                    fl = st.target.name
                    if isinstance(st.expr, A.IntLit):
                        pl.flagwrites.append((fl, "set" if st.expr.val else "clear", fl))
                    else:                                  # `~FLAG.x` (검사기가 좁혔다)
                        pl.flagwrites.append((fl, "toggle", st.expr.arg.name))
                continue                                   # FLAG undef — 아래서 따로
            e = st.expr if isinstance(st, (A.Assign, A.ExprStmt, A.MultiAssign)) \
                else None
            if e is None:
                raise DslError("emitter 백엔드가 못 내리는 멤버 문", mem.tok)
            if isinstance(st, A.ExprStmt) and isinstance(e, A.Call) \
                    and isinstance(e.fn, A.Name) and e.fn.id == "flags":
                e = e.args[0]
            # ★계산이 없는 «플래그 술어» 우변 (SETcc).  프리미티브가 아니므로
            #   아래 유도 기구를 안 지나고, 자원 읽기도 안 만든다.
            # ★★**상수는 조건이 아니다.**  `d = 1` 을 술어로 읽으면 멤버 순서가
            #   cc 번호가 되어 **JMP 가 JO 로** 번역된다 (실측: 부팅 즉사).
            #   상수 대입은 아래에서 «상수 쓰기» 로 받는다.
            if isinstance(st, A.Assign) and isinstance(st.target, A.Name) \
                    and isinstance(e, A.IntLit):
                # ★★«앞이냐 뒤냐» 는 **문의 자리**가 정한다 — 「멤버의 것인가」가
                #   아니다.  여기 `False` 를 못박아 두면 치환체에서 그 구분이
                #   사라지는 순간 순서가 갈린다 (실측: `callr` 의 `br = 1` 이 스택
                #   쓰기 «앞» 으로 나가 rip 커밋이 push 를 앞질렀다).
                #   ★두 자리(`build_plan` 의 proc 몸 갈래)와 **같은 식**이다.
                pl.constwrites.append((
                    opnd_of(st.target.id), e.val,
                    pl.compute is not None or bool(pl.stores) or bool(pl.loads)))
                continue
            if isinstance(st, A.Assign) and isinstance(st.target, A.Name) \
                    and Checker.pure_flag_expr(e):
                cc = None
                for f_ in self.prog.families:
                    if mem in f_.members:
                        cc = f_.members.index(mem)
                        break
                if cc is None:
                    raise DslError("멤버가 어느 family 에도 없다", mem.tok)
                if pl.ccwrite is not None:
                    raise DslError("emitter 백엔드: 조건 쓰기는 하나까지", mem.tok)
                pl.ccwrite = (opnd_of(st.target.id), cc)
                pl.stores.append((opnd_of(st.target.id), "cc_"))
                continue
            # ★★값 둘이 «교차» 한다 (XCHG).  계산이 없고, 되쓰기의 값이
            #   **다른 자리에서 읽은 것**이다.
            # ★읽기 순서를 **자리 선언 순서**로 못박는다 (정본과 같은 규칙).  읽기는
            #   부수효과가 없어 어느 순서든 의미론이 같지만, 규칙이 둘이면 생성기가
            #   «조용히» 정하게 된다 — IMUL 의 적재 순서도 같은 이유로 못박았다.
            if isinstance(st, A.MultiAssign) and isinstance(e, A.Tuple):
                for t_ in st.targets:
                    load(t_.id)                      # 예약 — 순서가 여기서 정해진다
                vs = [load(x.id) for x in e.items]
                for (t_, v_) in zip(st.targets, vs):
                    pl.stores.append((opnd_of(t_.id), v_))
                continue
            prim, pargs = None, None
            if isinstance(e, A.Binary) and e.op in INFIX_PRIM:
                prim, pargs = INFIX_PRIM[e.op], [e.lhs, e.rhs]
            elif isinstance(e, A.Call) and isinstance(e.fn, A.Name) and e.fn.id in PRIMS:
                prim, pargs = e.fn.id, e.args
            if prim is None:                               # 순수 이동 (MOV)
                if not (isinstance(st, A.Assign) and isinstance(e, A.Name)):
                    raise DslError("emitter 백엔드가 못 내리는 멤버 식", mem.tok)
                pl.stores.append((opnd_of(st.target.id), load(e.id)))
                continue
            args = []
            for a in pargs:
                if isinstance(a, A.Field) and isinstance(a.base, A.Name) \
                        and a.base.id == "FLAG":
                    args.append(("FLAG", a.name))
                elif isinstance(a, A.Name):
                    args.append(("var", load(a.id)))
                else:
                    raise DslError("emitter 백엔드가 못 내리는 계산 인수", mem.tok)
            if pl.compute is not None:
                raise DslError("emitter 백엔드는 계산이 하나인 셰이프만 내린다",
                               mem.tok)
            dsl_prim = prim
            nres = PRIMS[dsl_prim].get("results", 1)
            pl.compute = dict(prim=PRIM_ALIAS.get(prim, prim), dsl_prim=dsl_prim,
                              args=args, result="r_", nres=nres, member=mem)
            if isinstance(st, A.Assign):
                pl.stores.append((opnd_of(st.target.id), "r_"))
            elif isinstance(st, A.MultiAssign):
                # ★결과가 둘 — 호스트 곱이 RDX:RAX 를 채운다.  «순서» 가 계약이다:
                #   왼쪽이 아래 절반(RAX), 오른쪽이 위 절반(RDX).
                for n_, t_ in enumerate(st.targets):
                    if not isinstance(t_, A.Name):
                        raise DslError("결과 되쓰기 자리는 이름이어야 한다", mem.tok)
                    pl.stores.append((opnd_of(t_.id), "r_" if n_ == 0 else "r2_"))

    def const(self, e, fam_param, mem):
        if isinstance(e, A.BoolLit):
            return e.val
        if isinstance(e, A.IntLit):
            return e.val
        if isinstance(e, A.Field) and isinstance(e.base, A.Name) \
                and fam_param is not None and e.base.id == fam_param.name \
                and e.name == "writes_back":
            return bool(mem.writes_back)
        return None


    # ── C 생성 ───────────────────────────────────────────────────────────
    #
    # ★«생성 축» 을 굽는다 (검사 축 + 코드에 구울 것): 특수화마다 몸 하나가 나오고 그 본문에는 `w` 도
    #   `->kind` 분기도 «없다».  reg-vs-mem 분기가 실행 타임에서 빌드 타임으로
    #   옮겨갔고, 사본은 여전히 하나다 — DSL 의 `operand<k, w>`.

    KIND_LETTER = {"REG": "r", "MEM": "m", "IMM": "i", None: "x"}

    def fname(self, op, mem, sp=None):
        base = "jed_%s_%s" % (op.name, mem.name) if mem else "jed_%s" % op.name
        if sp is None:
            return base
        # ★모르는 종류는 «이름의 첫 글자» 로 — 종류 축은 셰이프마다 다르고
        #   (`opnd_kind` 만이 아니다: 포트는 `IMM|DX`), 표를 손으로 늘리면 새 축이
        #   올 때마다 그것이 막힌다.
        kl = "".join(self.KIND_LETTER.get(sp["kinds"][i],
                                          (sp["kinds"][i] or "x")[:1].lower())
                     for i in sorted(sp["kinds"]))
        # ★자유 축은 «경우 이름» 을 그대로 붙인다 — 첫 글자로 접으면 A16/A32 가
        #   한 이름이 된다 (자리 종류와 달리 경우가 한 글자로 안 갈린다).
        ax = "".join("_" + sp["axes"][nm].lower() for nm in sorted(sp.get("axes") or {}))
        if sp["w"] is None:
            return ("%s_%s%s" % (base, kl, ax)) if kl else (base + ax)
        return "%s_w%d_%s%s" % (base, sp["w"], kl, ax)

    @staticmethod
    def mono_segfix(e):
        """치환체의 «못박힌 세그먼트» 이름 — `SEG<2>[DS]` 의 그 이름."""
        if isinstance(e, A.Index) and e.base == "SEG" and isinstance(e.arg, A.Name):
            return e.arg.id
        return None

    def mono_str_info(self, e):
        """치환체의 «움직이는 자리» — 세그먼트·인덱스 슬롯·주소 크기.

        ★★축을 안 되찾는다: `STR<2>[ES : DI<A16>]` 에 **전부 적혀 있다**.
          단일화가 끝났으므로 몸 안에서 이 셋은 그냥 상수다."""
        if not isinstance(e, A.StrPlace):
            return None
        # ★세그먼트가 «값» 이면 None — proc 의 세그먼트 열쇠로 온다 (`str_info` 와 같은 규약)
        ac = e.asize.id if isinstance(e.asize, A.Name) else str(e.asize)
        digits = "".join(ch for ch in ac if ch.isdigit())
        if digits not in ("16", "32"):
            raise DslError("주소 크기의 경우 이름 `%s` 에서 폭을 못 읽는다" % ac, e.tok)
        if e.idx not in self.STR_IDX_SLOT:
            raise DslError("«움직이는 자리» 의 인덱스가 SI/DI 가 아니다", e.tok)
        return dict(seg=e.seg if isinstance(e.seg, str) else None,
                    slot=self.STR_IDX_SLOT[e.idx],
                    aw=2 if digits == "16" else 4, idx=e.idx)

    def spec_skip_reason(self, op, mo, fam_param=None):
        """이 **특수화** 를 못 내리는 이유 — 없으면 None.

        ★★`emit_skip_reason` 은 **proc 단위**다.  그런데 여기 걸리는 사실은 특수화마다
          다르다: 축 하나가 MEM 이면 calc 레인으로 가고 REG 면 L2 로 간다.  ∴ 이 이유는
          특수화마다 묻는다.
        ★치환체(`mo`)가 있으면 그것을 본다 — family 가 이미 펴져 있어 멤버의
          `flags(…)` 가 본문에 «직접» 보이고, 축 `if` 도 접혀 있다."""
        if mo is None:            # 옛 길(MONO_LEGACY) — proc 단위로 묻는다
            mems = (self.families[fam_param.type_name].members
                    if fam_param is not None else [])
            if calc.body_is_calc(op) and (self._has_flags_sts(op.body.stmts)
                                          or any(self._has_flags_sts(m.body)
                                                 for m in mems)):
                return "calc 레인이 «게스트 플래그 산출»(`flags(…)`)을 아직 못 낸다"
            return None
        if not calc.body_is_calc(op, self.mono_cond(mo), mo.body.stmts if mo is not None else None):
            return None
        _fl = calc.unlowerable_flags(mo.body.stmts)
        if _fl:
            return ("calc 레인이 `flags(…)` 의 안쪽 %s 를 아직 못 낸다 — %s"
                    % (_fl[0], _fl[1]))
        _bad = calc.unlowerable_prim(mo.body.stmts)
        if _bad:
            return ("calc 레인이 프리미티브 형태 `%s` 를 아직 못 내린다 (`%s`)"
                    % (_bad[1], _bad[0]))
        return None

    @staticmethod
    def _has_flags_sts(sts):
        """본문에 «게스트 플래그 산출»(`flags(…)`)이 있나."""
        found = [False]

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
                    and n.fn.id == "flags":
                found[0] = True
            for sl in A._slots_of(type(n)):
                walk(getattr(n, sl, None))

        walk(list(sts))
        return found[0]

    def emit_one_calc(self, op, fam_param, mem, sp, seg=False, body=None, mo=None,
                      skip=None):
        """calc 본문 하나의 특수화를 낸다.

        서명은 L2 경로와 «같다» — 호출처가 둘을 구별하지 않는다.
        다른 것은 본문을 어떻게 펴느냐뿐이다.
        ★`body` 는 **이미 특수화된** 문장 목록이다 (`specialize`)."""
        binds = self.place_binds(op)
        idxs  = [i for (_n, i, _k) in binds]
        # ★★**여기서 세운다** — 옆 특수화가 남긴 바인드 순번을 쓰면 자리 번호가
        #   겹치는데 순번이 다른 몸에서 조용히 틀린 칸을 읽는다.  ∴ 레인이 자기 것을 세운다.
        self.set_bind_ord(idxs)
        kinds = dict(sp["kinds"])
        # ★**암묵 자리** — L2 레인과 «같은 두 벌»이다 (`emit_one`).
        fixed = self.fixed_binds(op)
        self._fx_index = {i: reg for (_n, i, reg, _w) in fixed}
        for (_n, i, _r, _w) in fixed:
            kinds[i] = "FIX"
        for (_n, i, r) in self.implicit_binds(op):
            kinds[i] = r
        # ★세그먼트 «레지스터» 피연산자 자리(`SEG<w>[o.reg]` — 디코더 인수 sreg_h)는 피연산자 종류가 없다(None) —
        #   그대로 두면 calc 레인이 «계산된 MEM» 으로 읽어 메모리 쓰기를 낸다.  자리의 자원이 SEG 이면 그 종류로.
        for st_ in op.body.stmts:
            if isinstance(st_, A.Place):
                i_ = next((i for (nm, i, _k) in binds if nm == st_.name), None)
                if i_ is not None and kinds.get(i_) is None and self.place_res(st_.expr) == "SEG":
                    kinds[i_] = "SEG"
        W  = sp["w"]
        pw = {i: (self.place_widths(op).get(i) or W) for i in idxs}
        pw.update({i: (w or W) for (_n, i, _r, w) in fixed})

        # 자리 이름 → calc 이 쓸 정보.  자리 규칙 자체는 `load_lines`/
        # `store_lines` 한 벌에 있고 여기서는 그 인수만 모은다.
        names = {nm: i for (nm, i, _k) in binds}
        names.update({nm: i for (nm, i, _r, _w) in fixed})
        names.update({nm: i for (nm, i, _r) in self.implicit_binds(op)})
        empty = Plan()
        # ★못박힌 세그먼트 자리 → 그 이름 (LDS→DS …).  `calc` 경로(`write_place`)와
        #   `emit_assigns` 경로가 **같은 출처**를 봐야 한다.
        self._segfix = {i: self.seg_fixed_name(op, nm)
                        for (nm, i, r) in self.implicit_binds(op) if r == "SEGFIX"}
        # ★`FAR` 자리 — 접근 크기가 «축의 폭» 이 아니라 `w + 2` 다.  `load_lines` 가
        #   그 사실로 못 내는 폭을 접는다 (아래).
        self._far = {i for (nm, i, _k) in binds
                     for st in op.body.stmts
                     if isinstance(st, A.Place) and st.name == nm
                     and self.place_res(st.expr) == "FAR"}
        places = {}
        # ★치환체가 있으면 «자리» 도 거기서 읽는다 — 주소 크기가 본문에 **이미
        #   굳어** 있으므로(`STR<2>[ES : DI<A16>]`) 축을 되찾을 일이 없다.
        psrc = mo.body.stmts if mo is not None else op.body.stmts
        iw = self.implicit_widths(op)
        for st in psrc:
            if isinstance(st, A.Place) and st.name in names:
                i = names[st.name]
                # ★★폭은 «이 특수화의 치환체» 가 말한다.  `mono_facts` 는 proc 하나에
                #   하나로 접으므로 특수화마다 갈리는 폭(`fixed_a<a>(1)` — CX/ECX 가
                #   주소 크기를 따른다)은 None 이 되어 «축의 폭» 으로 떨어졌다.
                #   치환 후 첨자가 리터럴이면 그것이 곧 이 특수화의 폭이다.
                _mw = (st.expr.width.val
                       if isinstance(st.expr, A.Index)
                       and isinstance(st.expr.width, A.IntLit) else None)
                places[st.name] = dict(idx=i, kind=kinds.get(i),
                                       w=_mw or pw.get(i) or iw.get(st.name) or W,
                                       plan=empty, rmw=set(),
                                       stkb=self.stk_base(st.expr),   # ★STK 의 밑 (SP | BP)
                                       # ★「값에 달린 주소」의 `v` **이름** (§②③ 3c).
                                       #   어느 레지스터인지는 calc 레인이 안다 —
                                       #   여기서는 «누구인가» 만 나른다.
                                       add=(self.dep_addr_val(st, st.expr)
                                            if isinstance(st.expr, A.Index) else None),
                                       fix=(self.mono_segfix(st.expr) if mo is not None
                                            else self.seg_fixed_name(op, st.name)),
                                       str=(self.mono_str_info(st.expr) if mo is not None
                                            else self.str_info(op, st.name, sp)))

        args = list(self.SEG_ARGS if seg else self.SPEC_ARGS)
        immp = self.imm_operand(op)
        if seg:
            # ★굽기 레인 — 자리 색인과 즉치를 «맨 숫자» 로 (위 §굽기 레인).
            args += ["const UINT8 *slots", "const UINT32 *imms"]
        else:
            for i in idxs:
                args.append("const lop_t *op%d" % i)
            if immp is not None:
                self.imm_operand_l2(op)            # ★인수 하나 — 둘이면 거절
                args.append("UINT32 imm")
        # ★자원·프리미티브가 청구하는 «배치의 사실» — L2 경로와 **같은 곳**에서
        #   센다.  빠뜨리면 문맥 비트가 서명에 안 서서 생성물이 컴파일 안 된다.
        args += self.res_extra_args(op)
        name = self.fname(op, mem, sp) + ("_seg" if seg else "")
        spec_label = ", ".join(
            (["w=%d" % W] if W is not None else [])
            + (["f=%s" % mem.name] if mem is not None else [])
            + ["%s=%s" % (k, kinds[i]) for (_n, i, k) in binds if k is not None])
        self.w("/* %s<%s> — 생성 축이 굳은 특수화%s (calc)。 */"
               % (op.name, spec_label, " (세그먼트)" if seg else ""))
        self.w("static int %s(%s)" % (name, ", ".join(args)))
        self.w("{")
        if seg:
            self.w(self.SEG_HEAD)
        if not seg:
            self.w("    (void)b; (void)memcount; (void)k;")
        else:
            self.w("    (void)R;")
        # ★★못 내리는 특수화 — **골격만** 내고 «못 냈다» 를 돌려준다.  서명은 여기서
        #   한 번만 지어지므로 사본이 안 생긴다 (그래서 이 자리다).
        if skip:
            self.w("    /* ★이 특수화는 못 낸다: %s.  그 문을 열면 저절로 열린다. */"
                   % skip)
            self.w("    return 0;")
            self.w("}")
            self.w("")
            return

        if seg:
            # ★굽기 레인 — `imm` 은 «바인딩 순번» 으로 `imms[]` 에서 꺼낸다.
            #   지역 별칭 하나로 두면 본문의 `imm` 쓰임이 그대로 산다.
            if immp is not None:
                self.w("    UINT32 imm = %s;" % self.imm_expr(op, immp, True))
            else:
                self.w("    (void)imms;")
            if not idxs:
                self.w("    (void)slots;")

        # ★암묵 자리를 «지역» 으로 세운다 — L2 레인과 **같은 두 줄**이다
        #   (`emit_one`).  인코딩에 없으니 인수로 올 수 없고 변위가 빌드 상수다.
        for (nm_, i_, reg_, fw_) in fixed:
            if not seg:
                self.w("    lop_t %s; set_reg_lop(&%s, %d, %d);   /* %s — 암묵 자리 */"
                       % (self.fxdecl(i_), self.fxdecl(i_), reg_, fw_ or W, nm_))
        consts = {c.name: c.value for c in getattr(self.prog, "consts", [])}
        cps = self.ctx_prims(op)
        # ── ★★E1 R5-c — 잔류 몸의 calc 본문 (DESIGN-RESIDENCY §1-c · calc.py 머리) ──
        # 자리가 REG/MEM/IMM/FIX/FLAGS/STR 뿐이면 잔류로 편다.  STR(움직이는 자리)은
        # R5-e 에서 열렸다 — EA base(SI/DI)를 집에서 읽고(`jit_emit_res_ea_head`) 꼬리를
        # 잔류로 낸다.
        # ★kind=None 은 «계산된 MEM 자리»(`MEM<w>[seg : ea + v]` — 값에 달린 주소).
        #   비-res 는 load_lines/store_lines 의 기본 MEM 분기가 처리하고, 그 분기는
        #   self._res_on 이면 `JIT_MEMF_RES`+add_hr 로 잔류 접근을 낸다 — 그래서 잔류로
        #   열 수 있다 (`bt [ea+bd], reg`).  STK/SEG 등 다른 합성 자리는 잔류
        #   몸에 안 나오므로 이 완화가 그것들을 잘못 열지 않는다.
        # ★R7 — IPVAL·STK·SEG(읽기)·SEGFIX 도 받는다: 집이 없는 파일/메모리 자리라 원본 렌더 그대로이고,
        #   갈리는 건 값 규약 레지스터(RSI)뿐 — `read_place`/`write_place` 가 `self.VAL` 로 낸다.
        _res_calc = bool(self.res and seg
                         and all((p_.get("kind") in ("REG", "MEM", "IMM", "FIX", "FLAGS", "STR", "BRANCH",
                                                      "IPVAL", "STK", "SEG", "SEGFIX", None))
                                 for p_ in places.values())
                         # ★R7 — FAR 자리의 접근 폭 w+2: 4 는 [rsi] 한 폼, 6 (m16:32) 은 두 폼 (`res_read_place`)
                         and all(((int(p_.get("w") or 4) + 2) in (1, 2, 4, 6))
                                 for p_ in places.values() if p_.get("idx") in self._far))
        # ★★R7 — 문자열 «런»(REP): 빠른 길이 겹(벌크 memcpy · 토큰/커밋)이고 자리 셋(CX·SI/DI)이 파일에서
        #   그 겹을 오간다.  잔류로 «다시 렌더» 하지 않고, 사본 = flush-8 → 원본 본문(파일 정본) → reload-8
        #   한 벌로 굽는다 (겹 괄호를 몸 안에 — DESIGN-RESIDENCY §12 «wrap»).  `again` 은 flush 뒤의 머리로 되돌고, 옆 이탈은
        #   비트 0 이라 flush 없이 나간다.
        _res_wrap = bool(self.res and seg and not _res_calc)   # 잔류로 못 내면 그 특수화만 괄호
        import os as _os
        if _os.environ.get("DSLC_DBGCALC") and seg and not self.res:
            import sys as _sys
            _sys.stderr.write("CALC %s kinds=%s\n" % (self.fname(op, mem, sp), sorted(set(str(p_.get("kind")) for p_ in places.values()))))
        # ★§flags-resident 규칙 1 — 몸은 중립 모드를 먼저 시도하고, 못 하면 되감는다 (`calc.neutral_lines`).
        _mk = lambda: calc.CalcGen(self, op, consts, places, W, seg, body,
                                   mem=mem, res=_res_calc, res_wrap=_res_wrap)
        _neu = bool(seg and not _res_wrap)
        if seg:
            self.opproc_stash(op, mem, sp, _mk, cps, _res_calc)
        if not cps:
            _outs = calc.neutral_lines(_mk, [None]) if _neu else [_mk().run()]
            for ln in _outs[0]:
                self.w(ln)
        else:
            # ★★문맥 비트마다 본문을 «따로» 굽는다.  PE·VM 은 블록 캐시 키에
            #   있어 한 번역본 안에서 고정이므로, 여기서 접으면 조건이 통째로
            #   사라진다 — 리얼모드 판에는 V86 검사의 바이트가 **하나도 없다**.
            #   (`fw`(CS.D)가 이미 지나는 길과 같은 자리다.)
            _combos = list(itertools.product(*[(0, 1) for _ in cps]))
            _cbs = [dict(zip(cps, combo)) for combo in _combos]
            if _neu:
                _outs = calc.neutral_lines(_mk, _cbs)
            else:
                _outs = []
                for _cb in _cbs:
                    gg = _mk(); gg.ctxbind = _cb
                    _outs.append(gg.run())
            for n, combo in enumerate(_combos):
                cond = " && ".join("%s == %du" % (self.PRIM_CTX[p][0], v)
                                   for p, v in zip(cps, combo))
                self.w("    %s (%s) {" % ("if" if n == 0 else "} else if", cond))
                for ln in _outs[n]:
                    self.w("    " + ln)
            self.w("    } else { return 0; }   /* 못 오는 조합 */")
        self.w("    return %s;" % ("jlink_rec_end(e, R)" if seg else "1"))
        self.w("}")
        self.w("")

    SPEC_ARGS = ("jit_emit_t *e", "jit_block_t *b", "UINT8 *memcount", "UINT32 k",
                 "UINT8 *flags_live")
    # ★§flags-resident — 몸은 명령 경계(호스트 EFLAGS = 게스트 플래그)에서 들어온다: 잔류는 인자가 아니라 몸 안의
    #   지역 사실이다.  끝 상태를 기록기의 칸(`R->fl`)에 둔다 (`SEG_HEAD`).
    SEG_ARGS = ("jit_emit_t *e", "jlink_rec_t *R")
    SEG_HEAD = "    UINT8 *flags_live = &R->fl; *flags_live = 1u;   /* §flags-resident — 진입 LIVE (명령 안 지역 잔류) */"

    def emit_one(self, op, fam_param, mem, sp, seg=False, mo=None, skip=None):
        """★`mo` 는 «치환체» 다 — `<>` 가 하나도 없는 proc 몸 (`Mono.op`).
        주어지면 **본문의 사실**(자리 종류·폭·계산)을 거기서 읽는다.  안 주어지면
        옛 길(축에서 되찾기 — `MONO_LEGACY`)이다."""
        # ★★본문이 «스크래치 값» 을 쓰면 L2 셰이프가 못 담는다 — 별도 경로로
        #   보낸다.  기존 셰이프는 이 분기를 **거짓으로** 지나므로 calc 코드에 한 줄도
        #   안 닿는다 (그것이 이 갈림의 목적이다).
        # ★★레인 판정은 «축 `if` 를 접은» 본문으로 한다 — 축이 고르는 자리를
        #   `if` 로 적은 몸이 「본문에 `if` 가 있다」는 이유만으로 이리 오면 안
        #   된다 (자리 접근을 안 세운다).  ★family 는 **안 편다**: 편 뒤에 보면
        #   멤버의 `d = d + s` 때문에 레인이 옮는다.
        # ★★E1 R5-b — 잔류 렌더링 상태는 특수화마다 «처음부터».  안 지우면 앞 사본의
        #   자리표시자가 calc 레인(`emit_one_calc`)으로 새어 `load_lines` 가 적재를 건너뛴다.
        self._res_on = False; self._res_ph = {}; self._res_move_done = False
        self._cur_mem_name = mem.name if mem is not None else None   # ★§combo-prune — cook 이름용
        if calc.body_is_calc(op, self.mono_cond(mo), mo.body.stmts if mo is not None else None):
            # ★가족 «대입» 은 레인 갈림 «앞» 에서 끝난다 — calc 레인은 가족도
            #   형식 인자도 모른다 (문서 §②의 «모양»).
            return self.emit_one_calc(op, fam_param, mem, sp, seg,
                                      mo.body.stmts if mo is not None
                                      else self.specialize(op, fam_param, mem), mo=mo,
                                      skip=skip)
        # ★★L2 레인은 「값에 달린 주소」를 **못 낸다** — 더한 값은 calc 이 만들고
        #   (`var` 가 그 집을 정한다) 이 레인엔 그 지도가 없다.  안 막으면 `addhr`
        #   기본값 `0u` 가 그대로 나가 **덧셈이 조용히 사라진다**.
        for _st in (mo.body.stmts if mo is not None else op.body.stmts):
            if isinstance(_st, A.Place) and isinstance(_st.expr, A.Index) \
                    and self.dep_addr_val(_st, _st.expr) is not None:
                raise DslError(
                    "「값에 달린 주소」는 calc 레인의 것이다 — 더한 값이 `var` 여야 "
                    "그 집(레지스터)이 정해진다 (`LANGUAGE.md` §5.2 «값에 달린 주소»)",
                    _st.tok)
        pl = (self.build_plan_mono(mo, op) if mo is not None
              else self.build_plan(op, fam_param, mem))
        binds = self.place_binds(op)
        fixed = self.fixed_binds(op)
        self._fx_index = {i: reg for (_n, i, reg, _w) in fixed}
        idxs = [i for (_n, i, _k) in binds]
        self.set_bind_ord(idxs)
        immp = self.imm_operand(op)
        kinds = dict(sp["kinds"])
        # ★암묵 자리는 «언제나 레지스터» 다 — 인코딩이 안 적었으니 고를 여지가 없다.
        for (_n, i, _r, _w) in fixed:
            kinds[i] = "FIX"
        # ★암묵 «자원» 자리 — 종류가 곧 자원 이름이다.  `load_lines`/`store_lines`
        #   가 그 이름으로 갈린다 (자원 × 방향 표).
        impl = self.implicit_binds(op)
        for (_n, i, r) in impl:
            kinds[i] = r
        # ★번호 «있는» 자리인데 자원이 세그먼트면 종류가 곧 자원이다 — 종류 축이
        #   따로 없다 (인코딩이 고르는 것은 «어느 세그먼트인가» 뿐이다).
        for st_ in op.body.stmts:
            if isinstance(st_, A.Place) and self.place_res(st_.expr) == "SEG":
                for (nm_, i_, _k) in binds:
                    if nm_ == st_.name:
                        kinds[i_] = "SEG"
        W = sp["w"]

        # ★슬롯 배정: 계산의 인수 0 (없으면 되쓰기 원본) 이 RAX, 인수 1 이 RCX.
        #   고정 스크래치 규약은 우리가 고른 설계가 아니라 «강제된 것» 이다 (EA 폼은
        #   축이 아니라 주소는 어떻게 만들어졌든 정해진 레지스터에 앉고, 하류 본문은 그 과정을 모른다).
        #   ★결과가 둘이면 둘째는 RDX 다 — 호스트 곱이 RDX:RAX 를 채운다.
        slot = {}
        if pl.compute:
            # ★★고정 스크래치 규약 (컴파일러 층의 것 — 언어에는 호스트 레지스터가 없다) — 읽기 순서대로 RAX · RCX · R8.
            #   ★영구적인 규약이 아니다 (사용자 확인).  **일관되기만** 하면 되고,
            #     그 일관성이 여기 한 곳에서 나온다 — 아래 기계는 전부 이 표를 읽는다.
            #   ★셋째가 R8 인 이유: RDX 는 MEM 되쓰기의 «값 자리» 규약이 이미
            #     쓰고 있어 겹친다.
            vs = [a[1] for a in pl.compute["args"] if a[0] == "var"]
            for v, r in zip(vs[:3], scratch_slots(pl.compute["prim"], len(vs[:3]))):
                slot[v] = r
            slot[pl.compute["result"]] = "JR_RAX"
            if pl.compute.get("nres", 1) > 1:
                slot["r2_"] = "JR_RDX"
        elif pl.stores:
            # ★계산이 없는 판.  읽은 값이 여럿이면 **읽기 순서대로** 스크래치에
            #   앉힌다 (XCHG 의 교차).
            for n_, (v_, _p_) in enumerate(pl.loads[:3]):
                slot[v_] = SCRATCH[n_]
            # ★★**계산 없는 «교차» 에서만** MEM 자리로 가는 값을 RDX 에 싣는다 (XCHG 의 MEM 목적지).
            #   쓰기 접근이 거기서 값을 받는 것이 규약이다(`store_lines` 가 RDX 면
            #   어댑터를 안 낸다).
            #   ★**되쓰기가 하나인 판(`mov`)에는 적용하지 않는다.**
            if len(pl.stores) > 1:
                for (tp_, tv_) in pl.stores:
                    if kinds.get(tp_) == "MEM" and tv_ in slot:
                        slot[tv_] = "JR_RDX"
            if not slot:
                slot[pl.stores[0][1]] = "JR_RAX"
        for (v, p) in pl.loads:
            if v not in slot:
                raise DslError("emitter 백엔드: 읽은 값 `%s` 가 스크래치에 "
                               "배정되지 않는다 (셰이프 밖)" % v, op.tok)
        L = {slot[v]: (v, p) for (v, p) in pl.loads}
        rax, rcx, rdx = L.get("JR_RAX"), L.get("JR_RCX"), L.get("JR_RDX")
        r8 = L.get("JR_R8")

        args = list(self.SEG_ARGS if seg else self.SPEC_ARGS)
        if seg:
            # ★굽기 레인 — 자리 색인과 즉치를 «맨 숫자» 로 받는다 (위 §굽기 레인).
            args += ["const UINT8 *slots", "const UINT32 *imms"]
        else:
            for i in idxs:
                args.append("const lop_t *op%d" % i)
            # ★암묵 자리는 **인수가 아니다** — 인코딩이 안 적었으니 호출처가 줄
            #   것이 없다.  생성물 안에서 지역 `lop_t` 로 선다.
            if immp is not None:
                args.append("UINT32 imm")
        args += self.res_extra_args(op)
        name = self.fname(op, mem, sp) + ("_seg" if seg else "")
        spec_label = ", ".join(
            (["w=%d" % W] if W is not None else [])
            + (["f=%s" % mem.name] if mem is not None else [])
            + ["%s=%s" % (k, kinds[i]) for (_n, i, k) in binds if k is not None])
        self.w("/* %s<%s> — 생성 축이 굳은 특수화%s. */"
               % (op.name, spec_label, " (세그먼트)" if seg else ""))
        self.w("static int %s(%s)" % (name, ", ".join(args)))
        self.w("{")
        if seg:
            self.w(self.SEG_HEAD)
        if seg:
            # ★굽기 레인 — `imm` 은 «바인딩 순번» 으로 `imms[]` 에서 꺼낸다.
            #   지역 별칭 하나로 두면 본문의 `imm` 쓰임이 그대로 산다.
            if immp is not None:
                self.w("    UINT32 imm = %s;" % self.imm_expr(op, immp, True))
            else:
                self.w("    (void)imms;")
            if not idxs:
                self.w("    (void)slots;")
        pw = {i: (self.place_widths(op).get(i) or W) for i in idxs}
        for (_n, i, _r, fw) in fixed:
            pw[i] = fw or W
        for (_n, i, _r) in impl:
            pw[i] = W
        # ── ★★E1 R5 — 잔류 몸의 «제자리» 렌더링 판정 ────────────────────────
        # 조건: 렌더 판(seg) · 아래 형태 · 자리 종류 (아래 갈래들).
        # 안 맞으면 원본 렌더(파일 정본)로 낸다.
        self._res_on = False; self._res_ph = {}
        _pure_move = (pl.compute is None and len(pl.loads) == 1 and len(pl.stores) == 1
                      and not pl.moves and not pl.constwrites and pl.eaval is None
                      and pl.ccwrite is None and pl.stores[0][1] == pl.loads[0][0]
                      and kinds.get(pl.stores[0][0]) in ("REG", "MEM"))   # MEM 목적지 — R6-c
        _form_ok = (pl.compute is not None
                    and prim_emit(pl.compute["prim"]).get("form")
                        in (None, "unary", "shift", "bit", "bswap", "bitscan", "muldiv", "hdiv", "imul", "movx",
                            "dshift", "sxhi", "lahf", "sahf",    # ★R5-c
                            "callprim",                          # ★R5-d — 겹 호출 (값 인수를 ABI 로, 겹 뒤 집 여덟 되읽기)
                            "ioport",                            # ★R7 — IN/OUT: flush-8 → 겹 둘 → reload-8 (포트는 파일에서)
                            "x87", "x87cc", "x87cmp",            # ★R7 — x87 reg 폼: 바이트 그대로 + x87 포인터(RDI·R11·RSI)
                            "x87m")                              # ★§x87m-res — mem 폼: 구멍이 RSI 에 포인터 · x87 포인터 RDI·R11·RSI · 커밋 겹만 괄호
                        or (pl.compute is not None and prim_emit(pl.compute["prim"]).get("form") in ("simd", "simdr")
                            and not prim_emit(pl.compute["prim"]).get("xmm")))   # ★§mmx-res — MMX: 게이트 겹 없음 · mem 은 [rsi]
        # ★setcc — 계산이 없고 «조건 쓰기» 하나 (`pl.ccwrite`).  목적지가 REG 면 제자리 setcc.
        _setcc_ok = (pl.compute is None and pl.ccwrite is not None
                     and kinds.get(pl.ccwrite[0]) in ("REG", "MEM"))   # MEM — R6-c
        # ★고정 자리(`fixed<w>(idx)`)는 muldiv 에서만 받는다 — 호스트 명령이 그 레지스터를
        #   암묵으로 쓰고, 고정 매핑에서 그 게스트의 집이 정확히 그 호스트다 (EAX→RAX·EDX→RDX).
        _fixed_ok = (not fixed) or (pl.compute is not None
                                    and prim_emit(pl.compute["prim"]).get("form")
                                        in ("muldiv", "hdiv", "movx", "sxhi", "lahf", "sahf", "callprim"))   # ★R5-c/d: 고정 자리 = 집 그대로
        # ★R5-c — XCHG r,r: 계산 없는 «맞바꿈» (적재 둘·저장 둘이 서로 교차).  호스트 `xchg r,r` 한 명령.
        _xchg_ok = (pl.compute is None and len(pl.loads) == 2 and len(pl.stores) == 2
                    and not pl.moves and not pl.constwrites and pl.eaval is None and pl.ccwrite is None
                    and all(kinds.get(pp) == "REG" for (_v, pp) in pl.loads)
                    and all(kinds.get(tp) == "REG" for (tp, _v) in pl.stores)
                    and {pl.stores[0][1], pl.stores[1][1]} == {pl.loads[0][0], pl.loads[1][0]}
                    and pl.stores[0][0] != [pp for (v, pp) in pl.loads if v == pl.stores[0][1]][0])
        self._res_xchg = None
        # ★R7 — XCHG r,m: 맞바꿈의 한쪽이 MEM.  앞 구멍(RMW·RES)이 RSI 에 포인터를 두면
        #   호스트 `xchg [rsi], 집` 한 명령 (암묵 LOCK — 드문 폼이라 받는다; 한 명령이라 RMW 재료 구멍이 된다).
        _xchg_mem_ok = (pl.compute is None and len(pl.loads) == 2 and len(pl.stores) == 2
                        and not pl.moves and not pl.constwrites and pl.eaval is None and pl.ccwrite is None
                        and sorted(kinds.get(pp) for (_v, pp) in pl.loads) == ["MEM", "REG"]
                        and {pl.stores[0][1], pl.stores[1][1]} == {pl.loads[0][0], pl.loads[1][0]}
                        and pl.stores[0][0] != [pp for (v, pp) in pl.loads if v == pl.stores[0][1]][0]
                        and not any(pp in getattr(self, "_far", ()) for (_v, pp) in pl.loads))
        self._res_xchg_mem = None
        # ── ★★E1 R6-c — MEM 자리 «하나» 를 받는다 (DESIGN-RESIDENCY §3-a) ────────────
        # 앞 구멍이 RSI 에 호스트 포인터를 두고 본문이 `[rsi]` 를 메모리 피연산자로 직접
        # 쓴다.  «하나» 인 이유: x86 에 MEM 둘인 폼이 없고, 포인터 자리가 RSI 하나다.
        # 폼마다 호스트 메모리 폼이 있어야 한다 — bitscan(RSI 를 임시로 쓴다) · bswap(메모리
        # 폼 없음) · bit 의 레지스터 비트번호(`bt m,r` 은 비트열 주소지정이라 «값에 달린
        # 주소» 와 겹으로 어긋난다) 는 뺀다.
        _memps = [i for i in idxs if kinds[i] == "MEM"]
        # ★피연산자를 «스스로» 맡는 프리미티브(`owns_operands` — x87m 의 MEM 은 호스트 주소 구멍이 맡는다)는
        #   MEM 자리가 앞 구멍(레시피 0)의 접근이 아니다.
        if pl.compute is not None and prim_emit(pl.compute["prim"]).get("owns_operands"):
            _memps = []
        _memform_ok = False
        # ★R6-d — LEA: 접근이 아니라 «EA 값» 이다.  MEM 자리는 역참조되지 않으므로 포인터 폼이
        #   아니고, 호스트가 집(고정 매핑)에서 `lea home, [...]` 를 곧장 낸다 (레시피 5, hr=RSI 표식).
        #   목적지는 «암묵 W 구멍» — 브릿지가 되쓴다.  플래그를 안 건드린다.
        _lea_ok = (pl.eaval is not None and pl.compute is None and not pl.moves
                   and not pl.constwrites and pl.ccwrite is None and not pl.stores
                   and kinds.get(pl.eaval[0]) == "REG" and kinds.get(pl.eaval[1]) == "MEM")
        self._res_lea = False
        # ★R7 — 종결자 ② jmpind: 계산 없는 «rip 이동».  원천(REG/MEM)을 집/[rsi] 에서 읽어 rip 에
        #   커밋한다 (IPVAL 쓰기).  목적지가 자리가 아니라 rip 이라 `_pure_move` 와 갈린다 — DST
        #   자리표시자가 없고, 커밋은 스크래치(RSI)를 거친다 (`store_lines` IPVAL 갈래).
        #   ★callind/callr/retn 은 스택 겹이라 여기 아니다 (DESIGN-RESIDENCY §12 C 호출 괄호가 처리).
        _ipmove_ok = (pl.compute is None and len(pl.loads) == 1 and len(pl.stores) == 1
                      and not pl.moves and not pl.constwrites and pl.eaval is None
                      and pl.ccwrite is None and pl.stores[0][1] == pl.loads[0][0]
                      and kinds.get(pl.stores[0][0]) == "IPVAL"
                      and kinds.get(pl.loads[0][1]) in ("REG", "MEM"))
        if _lea_ok:
            _memps = []
        if len(_memps) == 1:
            _f = prim_emit(pl.compute["prim"]).get("form") if pl.compute is not None else None
            if _pure_move or _setcc_ok or _ipmove_ok:
                _memform_ok = True
            elif pl.compute is not None and _f in (None, "unary", "shift", "muldiv", "hdiv", "imul", "movx", "callprim", "dshift", "bitscan"):   # ★R7 — dshift [m],r,imm/cl · bsf r,[m] 호스트 폼 있음
                _memform_ok = True
            elif pl.compute is not None and _f == "bit":
                _memform_ok = (rcx is not None and kinds[rcx[1]] == "IMM")   # 즉치 비트번호만
            # ★FAR(w+2) 자리는 잔류 폼이 없다 (접근 기구가 6 을 알지만 [rsi] 폼은 1·2·4 뿐)
            if _memps[0] in getattr(self, "_far", ()):
                _memform_ok = False
        self._res_memp = None
        # ★★R7 — «스택 이동» (push/pop/retn/callind): 스택 자리(STK)는 겹(recipe 3/4)이고 값은 RSI 로
        #   드나든다.  해결자가 그 겹을 flush-8 → call → bail → reload-8 로 감싼다.  본문은 집/[rsi]/즉치와
        #   RSI 사이의 이동뿐이라 전용 렌더(`emit_body_stk_res`)로 낸다.
        _stk_kinds = set(kinds.get(i) for i in list(idxs) + [i_ for (_n_, i_, _r_) in impl]) - {"BRANCH"}
        # ★R7 — 세그먼트 이동(mov_sreg · mov_store_sreg · push_sreg · pop_sreg)도 같은 렌더: SEG 읽기는
        #   파일의 선택자 한 칸(스크래치 없음), SEG 쓰기는 `store_lines_seg_res`(RSI·RDI·R11 만).
        _stk_ok = (pl.compute is None and pl.eaval is None and pl.ccwrite is None
                   and all(kinds.get(d_) == "BRANCH" for (d_, _v_, _po_) in pl.constwrites) and not fixed
                   and ("STK" in _stk_kinds or "SEG" in _stk_kinds)
                   and _stk_kinds <= {"REG", "IMM", "MEM", "STK", "IPVAL", "SEG"}
                   and sum(1 for k_ in kinds.values() if k_ == "MEM") <= 1
                   and len(pl.loads) == 1 and len(pl.stores) == 1 and len(pl.moves) <= 1
                   and all(po_ for (_d_, _s_, po_) in pl.moves))
        self._res_stk = None
        # ★암묵 자원은 원칙적으로 잔류 폼이 없다 — 예외는 R7 의 IPVAL(rip 이동)·STK(스택 이동).
        _impl_ok = ((not impl) or (_ipmove_ok and all(r_ == "IPVAL" for (_n_, _i_, r_) in impl))
                    or (_stk_ok and all(r_ in ("IPVAL", "STK", "BRANCH") for (_n_, _i_, r_) in impl)))
        if self.res and seg and (_form_ok or _pure_move or _setcc_ok or _lea_ok or _xchg_ok or _ipmove_ok or _stk_ok
                                 or _xchg_mem_ok) \
                and _fixed_ok and _impl_ok \
                and all(kinds[i] in ("REG", "IMM", "MEM") or (_stk_ok and kinds[i] == "SEG") for i in idxs) \
                and (not _memps or _memform_ok or _stk_ok or _xchg_mem_ok):
            self._res_on = True
            if _stk_ok:
                self._res_stk = True
            self._res_move_done = False
            self._res_lea = _lea_ok
            self._res_fixhr = set()
            if _xchg_ok:
                _pa, _pb = pl.loads[0][1], pl.loads[1][1]
                _Wx = pw.get(_pa, W) or W
                self._res_xchg = (_pa, _pb, _Wx,
                                  "JR_RBX" if _Wx == 1 else "JR_R12",     # 자리표시자
                                  "JR_RDX" if _Wx == 1 else "JR_R13")
            if _xchg_mem_ok:
                _pr = [pp for (_v, pp) in pl.loads if kinds.get(pp) == "REG"][0]
                _pm = [pp for (_v, pp) in pl.loads if kinds.get(pp) == "MEM"][0]
                _Wx = pw.get(_pr, W) or W
                self._res_xchg_mem = (_pr, _pm, _Wx, "JR_RBX" if _Wx == 1 else "JR_R12")   # 자리표시자
            if _memps:
                self._res_memp = _memps[0]
            if _setcc_ok:
                _dp = pl.ccwrite[0]
                self._res_ph["DST"] = (("MEM" if _dp == self._res_memp else "JR_RBX"), _dp, 1)   # setcc 는 언제나 바이트
            # ★계산의 결과가 «적재되지 않은» REG 자리로 간다 (imul3 · movx) → 목적지 자리표시자.
            if pl.compute is not None:
                _rv = pl.compute["result"]
                _tg = [tp for (tp, tv) in pl.stores if tv == _rv]
                if _tg and kinds.get(_tg[0]) == "REG" and _tg[0] not in [pp for (_v, pp) in pl.loads]:
                    _dp = _tg[0]; _Wd = pw.get(_dp, W) or W
                    self._res_ph["DST"] = (("JR_RBX" if _Wd == 1 else "JR_R12"), _dp, _Wd)
                    self._res_move_done = True          # 계산 명령이 목적지를 직접 쓴다
                elif _tg and kinds.get(_tg[0]) == "FIX" and _tg[0] not in [pp for (_v, pp) in pl.loads]:
                    # ★R5-c — 고정 자리가 목적지 (cbw 의 AX · cwd 의 DX): 자리표시자가 곧 «집» 이다.
                    _dp = _tg[0]; _Wd = pw.get(_dp, W) or W
                    _ix = int(self._fx_index[_dp])
                    self._res_ph["DST"] = ((("%du" % _ix) if _Wd == 1 else self.RES_HOME[_ix]), _dp, _Wd)
                    self._res_fixhr.add("DST")
                    self._res_move_done = True
            # 고정 자리 → «고정 색인의 암묵 구멍» (읽으면 R, 쓰면 W)
            self._res_fixed = []
            for (_n, _i, _reg, _fw) in fixed:
                _rw = (1 if any(_pp == _i for (_v, _pp) in pl.loads) else 0) \
                    | (2 if any(_tp == _i for (_tp, _tv) in pl.stores) else 0)
                self._res_fixed.append((int(_reg), (_fw or W), _rw))
            if _pure_move:
                # ★계산 없는 이동 — 목적지에도 자리표시자가 필요하다 (적재 슬롯이 없다).
                _dp = pl.stores[0][0]; _Wd = pw.get(_dp, W) or W
                self._res_ph["DST"] = (("MEM" if _dp == self._res_memp else
                                        ("JR_RBX" if _Wd == 1 else "JR_R12")), _dp, _Wd)
                self._res_move_done = False
            for _hr in ("JR_RAX", "JR_RCX", "JR_R8"):
                _ent = L.get(_hr)
                if _ent is not None and _ent[1] == self._res_memp:
                    # ★E1 R6-c — MEM 자리: 이름이 «[rsi]» 다.  적재 슬롯이 아니라 포인터.
                    self._res_ph[_hr] = ("MEM", _ent[1], pw.get(_ent[1], W) or W)
                    continue
                if _ent is not None and kinds.get(_ent[1]) == "FIX":
                    # ★R5-c — 고정 자리: 자리표시자가 곧 집 (고정 매핑).  구멍은 `_res_fixed` 가 낸다.
                    _Wf = pw.get(_ent[1], W) or W
                    _ix = int(self._fx_index[_ent[1]])
                    self._res_ph[_hr] = ((("%du" % _ix) if _Wf == 1 else self.RES_HOME[_ix]), _ent[1], _Wf)
                    self._res_fixhr.add(_hr)
                    continue
                if _ent is None or kinds[_ent[1]] != "REG":
                    continue
                _Wp = pw.get(_ent[1], W) or W
                # ★자리표시자 (DESIGN-RESIDENCY §4): w=1 은 REX 없는 낮은 바이트(BL/DL) · w≥2 는 R12/R13.
                #   계산 없는 이동에서는 적재 슬롯(RAX)이 «원천» 이라 DL/R13 을 준다 (목적지가 BL/R12).
                _second = ("DST" in self._res_ph) or _hr != "JR_RAX"
                _ph = (("JR_RDX" if _second else "JR_RBX") if _Wp == 1
                       else ("JR_R13" if _second else "JR_R12"))   # 자리표시자
                # ★암묵 자리 — `shl r/m, cl` 의 카운트는 호스트 CL 이어야 한다.  고정 매핑에서 게스트
                #   ECX 의 집이 RCX 라 자리표시자가 곧 «그 레지스터» 이고 필드가 없다 (implicit 구멍).
                if (_hr == "JR_RCX" and pl.compute is not None
                        and prim_emit(pl.compute["prim"]).get("form") in ("shift", "dshift")):
                    _ph = "JR_RCX"
                if _hr == "JR_R8":
                    _ph = "JR_R14"          # 셋째 자리표시자 (dshift 의 원천)
                self._res_ph[_hr] = (_ph, _ent[1], _Wp)
        # 「집이 산 채로 도는 몸인가」.  잔류로 렌더됐거나(`_res_on`), GP 자리가 하나도 없어 rip 만
        #   만지는 몸이면 괄호가 없고, 아니면 그 특수화만 괄호다 (`_res_wrap_l2`).
        self._res_wrap_l2 = False
        if self.res and seg:
            _nogp = (not idxs and not fixed
                     and all(r_ == "BRANCH" for (_n_, _i_, r_) in impl))
            # 잔류 렌더러가 이 몸을 표현하지 못했다 → 그 특수화만 괄호 (원본 본문, 파일 정본)
            self._res_wrap_l2 = not (self._res_on or _nogp)
        _args = (op, pl, idxs, immp, kinds, W, rax, rcx,
                 self.rmw_operands(op, mem, sp), seg, pw, fixed, slot, rdx, impl, r8)
        if seg and "no_undef" in self.ctx_prims(op):
            # ★§no-undef — 본문을 nu 값마다 «따로» 낸다 (calc 레인이 문맥 갈래를 굽는 모양).  한 벌을
            #   인자로만 가르면 플래그 꼬리가 굽는 시점에 안 갈린다.  갈래마다 끝의 return 을 떼고 하나로 모은다.
            _ret = "    return jlink_rec_end(e, R);"
            _save = self.out
            _outs = []
            for _nv in (0, 1):
                self.out = []
                self._nu = _nv
                self.emit_body(*_args)
                if not self.out or self.out[-1] != _ret:
                    raise DslError("§no-undef: `%s` 의 본문이 `%s` 로 끝나지 않는다" % (op.name, _ret.strip()),
                                   op.tok)
                _outs.append(self.out[:-1])
            self.out = _save
            self._nu = None
            for _nv, _ls in enumerate(_outs):
                self.w("    if (nu == 0u) {" if _nv == 0 else "    } else {   /* nu == 1u */")
                for ln in _ls:
                    self.w("    " + ln if ln else ln)
            self.w("    }")
            self.w(_ret)
        else:
            self.emit_body(*_args)
        self.w("}")
        self.w("")

    @staticmethod
    def prim_abi(c, pe, pl, kinds, pw, W):
        """겹 호출의 규약 사실 — `(nvar, nabi, akind, resw)`.

        ★**여기가 유일한 셈터**다 — 따로 세면 폭 상수가 한 자리 밀리는 류가 조용히 들어온다."""
        # ★★손으로 쓴 `PRIM_EMIT` 항목도 **값 인수를 나를 수 있다** — **선언**이다
        #   (`abi_args`).  선언 없이 인수가 있으면
        #   아래에서 **멈춘다**.  「조용히 떨어뜨림」이 표현 불가능해진다
        #   ([[feedback_nothing_and_failure_must_not_share_a_value]]).
        cargs = list(c["args"]) if (pe.get("synth") or pe.get("abi_args")) else []
        if not cargs and c["args"] and not pe.get("owns_operands"):
            raise DslError(
                "emitter 백엔드: 겹 `%s` 가 값 인수 %d 개를 받는데 규약 자리를 "
                "안 잡는다 — `PRIM_EMIT` 에 `abi_args=True` 를 적어라.  조용히 "
                "떨어뜨리면 그 자리에 **쓰레기가 실린다**"
                % (pe.get("helper", "?"), len(c["args"])), None)
        immv = set(v for (v, p_) in pl.loads if kinds.get(p_) == "IMM")
        ak, nvar = 0, 0
        for n_, (t_, v_) in enumerate(cargs):
            if t_ == "FLAG":
                code = 2 + (FLAG_BIT[v_].bit_length() - 1)
            elif v_ in immv:
                code = 1
            else:
                code = 0
                nvar += 1
            ak |= code << (6 * n_)
        # ★결과를 되싣는 폭은 «목적지 자리» 의 폭이다 — 예컨대 AL 을 읽고 AX 를
        #   쓴다 (읽는 폭 1, 되싣는 폭 2).  프리미티브의 폭으로 재면 AH 가 사라진다.
        resw = W or 4
        if pe.get("face") and pe.get("results", 1) == 1:
            dp = next((p_ for (p_, v_) in pl.stores if v_ == c["result"]), None)
            if dp is not None:
                resw = pw.get(dp) or W or 4
        return (nvar, len(cargs), ak, resw)

    @staticmethod
    def opname(i):
        """자리 → `const lop_t *` 식.  ★암묵 자리는 인수가 아니라 **지역**이다."""
        return "op%d" % i if i >= 0 else "&fx%d_" % (-i)

    # ── ★★족의 `opnd` 는 «바인드 순번» 이다 — 디코더 자리 번호가 아니다 ────
    #
    # 둘이 대개 같아서 안 보이는데 갈리는 자리가 있다 (포트가 디코더 자리 **1** 인데
    # 바인드 순번은 **0**).  구멍의 재료(`voff`)는 바인드 순번으로 칸을 찾으므로,
    # 디코더 번호를 넘기면 **칸을 못 찾고 구멍이 아예 안 난다**.
    # ★표에 없으면 **멈춘다**.  조용히 디코더 번호로 넘어가면 그 족만 구멍이 비고,
    #   나가는 바이트는 멀쩡해 보인다.
    def set_bind_ord(self, idxs):
        self._bind_ord = {i: n for n, i in enumerate(idxs)}

    def mat_of(self, p):
        m = getattr(self, "_bind_ord", {})
        if p not in m:
            raise DslError("자리 %d 의 «바인드 순번» 을 모른다 — 구멍의 재료를 "
                           "못 찾는다 (`set_bind_ord` 가 안 섰다)" % p, None)
        return m[p]

    # ── ★★굽기 레인은 `lop_t` 를 «안 든다» ──────────────────────────────
    #
    # ★렌더 서명이 `(… const UINT8 *slots, const UINT32 *imms)` 다 — 자리 색인 하나면 족하다.
    # ★★변위 규칙은 **한 벌**이다: `jed_slot_disp`.
    # ★calc 레인(`CALC_LANE_OPS`, 비었다)은 `lop_t` 다 — 부르지 않는 갈래를 «표현» 만
    #   바꿔 두면 되살릴 때 조용히 틀린다.
    def disp_expr(self, p, w, seg):
        """그 자리의 «변위» C 식."""
        if not seg:
            return "jit_reg_disp(%s)" % self.opname(p)
        plc = self.PLC_OF_W.get(w) or "JED_PLC_NONE"
        idx = ("%du" % self._fx_index[p]) if p < 0 else "slots[%d]" % self.mat_of(p)
        return "(INT8)jed_slot_disp((const void *)0, %s, %s)" % (plc, idx)

    def slot_expr(self, p, seg):
        """그 자리의 «색인» C 식 (변위가 아니다 — 번호를 겹이 받는 자리)."""
        if not seg:
            return "(UINT32)%s->slot" % self.opname(p)
        return ("%du" % self._fx_index[p]) if p < 0 else "slots[%d]" % self.mat_of(p)

    def imm_expr(self, op, immp, seg):
        """코드 «안» 의 값 — 굽기 레인은 `imms[]` 에서 곧장 읽는다."""
        if not seg:
            return "imm"
        return "imms[%d]" % [i for (_n, i, _k) in self.place_binds(op)].index(immp)

    # ★`JED_PLC_*` — 자리의 «폭» 이 정한다.
    PLC_OF_W = {1: "JED_PLC_GPR1", 2: "JED_PLC_GPR2", 4: "JED_PLC_GPR4"}
    # ★고정 매핑의 집 (DESIGN-RESIDENCY §0) — 고정 자리(`fixed<w>(idx)`)의 자리표시자.
    RES_HOME = ["JR_RAX", "JR_RCX", "JR_RDX", "JR_RBX", "JR_R12", "JR_R13", "JR_R14", "JR_R15"]

    def decl_slot(self, p, w, ind, load):
        """자원 자리의 «값 구멍» 을 **선언한다** (2026-09-08).

        ★암묵 자리(`p < 0`)는 인수가 아니라 **빌드 상수**라 구멍이 아니다.
        ★자리 폭이 어휘 밖이면 선언하지 않는다 (먼 포인터 6 등) — 옛 관측도
          그 자리를 못 냈다.  조용히 틀린 자리를 만들지 않는다.
        ★★오프셋을 인코더마다 «정확히» 준다.  「구멍이 마지막 필드」는 규약이지
          법칙이 아니다 — `je_store` 는 폭 4 에서 상위 32 비트를 0 으로 지우는
          명령을 하나 더 내므로 자리를 **둘** 쓰고 마지막 필드가 **즉치**다:
              …[modrm][disp] C7 [modrm][disp+4] [imm32]
          ∴ 자리는 `len-8`(편차 0) 과 `len-5`(편차 **4**) 다."""
        plc = self.PLC_OF_W.get(w)
        if p < 0 or plc is None:
            return []
        p = self.mat_of(p)
        # ★E1 R3 — 자리의 «읽기/쓰기» 를 구멍에 적는다 (flush·더티 재료).
        rw = "JLINK_RW_R" if load else "JLINK_RW_W"
        def one(size, bias, back):
            return ("%sif (!jlink_rec_val(e, R, JLINK_ROLE_SLOT, %du, %s, %du, %d,"
                    " e->len - %du, %s)) return 0;" % (ind, p, plc, size, bias, back, rw))
        if load or w != 4:
            return [one(1, 0, 1)]
        return [one(1, 0, 8), one(1, 4, 5)]

    @staticmethod
    def imm_size(w):
        """`je_*_ri` 계열이 «코드에 쓰는» 즉치 바이트 수 — 폭이 정하고 값은 안 본다."""
        return 1 if w == 1 else (2 if w == 2 else 4)

    def decl_segfield(self, p, kindfix, field, ind, load=True):
        """세그먼트 캐시의 한 «필드» 를 값 구멍으로 선언한다 (2026-09-08).

        ★변위가 `offsetof(seg) + 색인*sizeof(vm_seg_t) + offsetof(vm_seg_t, F)` 라
          **낮은 바이트**가 색인에 따라 움직인다.  마디 «안쪽» 을 가리키므로 편차가
          그 필드 오프셋이다.  `je_load_d32`/`je_store_d32` 는 disp32 가 마지막이라
          자리는 `e->len - 4` 다."""
        if kindfix or p < 0:
            return []
        bias = ("(INT8)offsetof(vm_seg_t, %s)" % field
                if isinstance(field, str) else "%d" % field)
        return ["%sif (!jlink_rec_val(e, R, JLINK_ROLE_SLOT, %du, JED_PLC_SEG2, 1u,"
                " %s, e->len - 4u, %s)) return 0;"
                % (ind, self.mat_of(p), bias, "JLINK_RW_R" if load else "JLINK_RW_W")]

    def decl_imm(self, mat, size, ind):
        """코드 «안» 의 값(IMM)을 구멍으로 **선언한다** (2026-09-08).

        ★이 계열은 즉치가 인코딩의 **마지막 필드**다 (`je_alu_ri`·`je_shift_ri`·
          `je_bit_ri`·`je_dshift_ri`·`je_test_ri`·`je_imul_rri`·`je_mov_imm` 전부
          실측 확인).  ∴ `e->len - size` 가 그 자리다."""
        if mat is None or mat < 0:
            return []
        mat = self.mat_of(mat)
        return ["%sif (!jlink_rec_val(e, R, JLINK_ROLE_IMM, %du, JED_PLC_NONE, %du, 0,"
                " e->len - %du, 0u)) return 0;" % (ind, mat, size, size)]


    @staticmethod
    def fxdecl(i):
        return "fx%d_" % (-i)

    def memf(self, p, pl, role):
        """★`g_jit_memmask` 카테고리 — «의미론이 아니라 이분 노브의 분류» 다.
        DSL 은 이걸 모르고, 백엔드가 계약(write-set)에서 현행과 «같은» 분할을
        재현한다: 되쓰기=STORE · RMW 목적지 읽기=LOAD · 계산이 없는 순수 이동의
        읽기=LOAD · 계산이 있는 몸의 src 읽기=ALURM · 되쓰기가 없는 몸의
        읽기=CMPTST."""
        if role == "store":
            return "JIT_MEMF_STORE"
        if not pl.stores:
            return "JIT_MEMF_CMPTST"
        if p in pl.dstps:
            return "JIT_MEMF_LOAD"
        if pl.compute is None:
            return "JIT_MEMF_LOAD"
        # ★계산이 «폭 확장뿐» 이면 그건 x86 의 MOV 계열이고 정본도 LOAD 로 센다
        #   (MOVZX/MOVSX).  카테고리는 의미론이 아니라 **이분 노브의 분류**라, 「계산이
        #   있나」가 아니라 「어느 부류의 명령인가」가 답이다 — 그래서 프리미티브
        #   표가 든다.
        if prim_emit(pl.compute["prim"]).get("memcat"):
            return "JIT_MEMF_" + prim_emit(pl.compute["prim"])["memcat"]
        return "JIT_MEMF_ALURM"

    # ── 자리 접근 — 종류가 «빌드 상수» 라 L1 의 분기가 여기서 사라진다 ───
    def acc_lines(self, kind, opnd, hr, defer, memf, ind="    ",
                  from_hr="JLINK_NO_HR", to_hr="JLINK_NO_HR", w="0", strp="0u",
                  add_hr="0u"):
        """★접근 자리 = 코드 구멍.  바이트를 내지 않고 «인수» 를 넘긴다.

        그 인수가 곧 접근의 서술자가 된다 — 표를 손으로 안 적는다.  `fl_at` 은
        이 시점의 잔류이고, 접근은 그걸 «읽기만» 한다 (느린 꼬리 선택).

        ★`from_hr`/`to_hr` 은 **규약**이다: 값이 지금 있는 곳과 이 접근이
        받는 곳.  둘이 다르면 접근 굽기가 어댑터를 낸다 — 몸이 내지 않는다."""
        # ★★구조체를 «통째로» 0 으로 눕히고 시작한다 — 칸을 하나하나 채우면 **패딩
        #   바이트**에 스택 쓰레기가 남는다.  칸은 «전부» 이름으로 채운다.
        # ★`strp` = «움직이는 자리» 의 굳은 사실 한 바이트 (슬롯 | a32 | 세그먼트) ·
        #   `add_hr` = 「값에 달린 주소」의 덧셈 레지스터.
        # ★레시피와 재료(`opnd`)는 인수로 넘긴다.  `opnd` 는 «수» 이거나 «이름»(JLINK_MAX_OPND —
        #   마디를 안 청구한다는 뜻)이라 `%s` 로 낸다.  → `EmBackend.str_segopnd`
        return ["%s{ jlink_acc_t a_; __builtin_memset(&a_, 0, sizeof a_);" % ind,
                "%s  a_.hr = %s;" % (ind, hr),
                "%s  a_.defer = %s; a_.memf = %s; a_.fl_at = *flags_live;"
                % (ind, defer, memf),
                "%s  a_.from_hr = %s; a_.to_hr = %s; a_.w = (UINT8)(%s);"
                % (ind, from_hr, to_hr, w),
                "%s  a_.strp = (UINT8)(%s);" % (ind, strp),
                "%s  a_.add_hr = %s;" % (ind, add_hr),
                "%s  a_.err = 0;" % ind,
                "%s  if (!jlink_rec_acc(e, R, %du, %s, &a_)) return 0; }"
                % (ind, kind, ("%du" % opnd) if isinstance(opnd, int) else opnd)]

    @staticmethod
    def str_segopnd(si):
        """«움직이는 자리» 접근이 세그먼트 **마디**를 청구할 인자 번호.

        ★★못박힌 세그먼트(STOS/SCAS 의 ES · MOVS 의 목적)는 «안» 청구한다 — 그
          자리의 `strp` 상수가 셋을 다 진다.  없는 번호를 넘기면 `jed_arg_voff` 가
          어떤 선언과도 안 맞아 `JLINK_OFF_NONE` 을 낸다 (MOVS 의 쓰기가 원천의
          세그먼트를 집지 않게).
        ★값 세그먼트의 자리 번호가 0 인 것은 **선언이 정본**이다."""
        return "0" if (si and si.get("seg") is None) else "JLINK_MAX_OPND"

    @staticmethod
    def str_pack(si, res=False):
        """«움직이는 자리» 의 굳은 사실 한 바이트 — 슬롯 | a32 | 세그먼트 (+ R5-e 잔류 비트 7).

        ★인코딩을 **여기 한 곳에만** 적는다 (C 쪽이 같은 매크로로 푼다)."""
        if si is None:
            raise DslError("«움직이는 자리» 인데 그 구성을 못 읽었다", None)
        # ★세그먼트가 «값» 이면 그 자리를 0 으로 굽는다 — 세그먼트는 proc 의 세그먼트
        #   열쇠로 온다.
        return ("(%s%s)"
                % ("JLINK_STR_PACK(%du, %du, %s)"
                   % (si["slot"], 1 if si["aw"] == 4 else 0,
                      ("VM_SEG_%s" % si["seg"]) if si["seg"] else "0u"),
                   " | JLINK_STR_RES" if res else ""))

    def load_lines(self, p, hr, pl, kind, W, rmwset, ind="    ", seg=False,
                   kindfix=None, strinfo=None, addhr="0u", res=False, stkb=None):
        """★`W` 는 **그 자리의** 폭이다 (`place_widths`) — proc 의 폭이 아니다.

        ★★«자원 × 방향» 표의 읽기 절반이다.  자원마다 여기 한 칸씩 있고, 없는
          칸이 곧 「이 백엔드가 그 자원을 모른다」다 — 셰이프별 인식기가 아니라."""
        wexpr = "w" if W is None else str(W)
        if kind == "STR":
            # ★★«움직이는 자리» 에서 «읽는다» (LODS/SCAS/MOVS/CMPS).  스택과 **같은
            #   부류**다: `lop_t` 가 없고(주소가 세그먼트 + 인덱스 레지스터), 규칙은
            #   한 벌(`str_probe`/`str_load_ref`)에 있다 → 코드 구멍.  그 구멍을 푸는
            #   쪽이 `k`(bail 자리)를 안다.
            if not seg:
                raise DslError("«움직이는 자리» 는 조각 경로에서만 내린다 — "
                               "인라인 emitter 레인은 비어 있다 (CALC_LANE_OPS)",
                               None)
            return self.acc_lines(7, self.str_segopnd(strinfo), hr, "FALSE",
                                  "JIT_MEMF_LOAD",
                                  ind, w=wexpr, strp=self.str_pack(strinfo, res=res))
        if kind == "STK" and seg:
            # ★★몸에서는 스택 접근을 «안 낸다» — 코드 구멍으로 남긴다 (`k`(bail 자리)는
            #   구멍을 푸는 쪽이 안다 — SMC 지연 bail 과 같은 이유).
            # ★밑이 BP 면 (LEAVE) SP 를 안 만지는 읽기 — 레시피 10.
            return self.acc_lines(10 if stkb == "BP" else 3, 0, hr, "FALSE", "JIT_MEMF_LOAD",
                                  ind, w=wexpr)
        if kind == "STK":
            # ★스택에서 «읽는다» = POP.  접근 기구가 헬퍼 CALL 이라 낼 것은 부르는
            #   자리다 — SP 규칙은 `jit_helper_pop` 한 벌에 있다.
            return ["%sje_mov_rr64  (e, JR_RDI, JR_BASE);" % ind,
                    "%sje_mov_imm   (e, JR_RSI, %s);" % (ind, wexpr),
                    "%sje_movabs    (e, JR_RDX, (UINT64)(UINTN)&g_jit_memscratch);" % ind,
                    "%sje_movabs    (e, JR_RAX, (UINT64)(UINTN)&jit_helper_pop);" % ind,
                    "%sje_call_reg  (e, JR_RAX);" % ind,
                    "%sje_bail_if_fail(e, k);" % ind,
                    "%sje_movabs    (e, JR_RCX, (UINT64)(UINTN)&g_jit_memscratch);" % ind,
                    "%sje_load_base0(e, %s, %s, JR_RCX);" % (ind, hr, wexpr)]
        if kind == "FLAGS":
            # ★**날** rflags 다.  「스택에 올라가는 이미지」로 깎는 것은 PUSHF 의
            #   규칙이지 이 자리의 규칙이 아니다 — 그래서 DSL 본문이 그것을 적고,
            #   여기서는 값을 그대로 준다.
            return ["%sjit_flush_flags(e, flags_live);   /* c->rflags 를 최신으로 */" % ind,
                    "%sje_load(e, %s, 4, JIT_RFLAGS_DISP);" % (ind, hr)]
        if kind == "IPVAL":
            # ★명령 포인터를 «읽는다» = **다음 명령의 주소**.  블록 상대 오프셋은
            #   **배치의 사실**이라 번역 시간 상수로 꽂힌다 (⑵).
            # ★즉치의 «자리와 크기» 는 `je_alu_ri` 만 안다 — 폭으로 정해지고 값에
            #   안 달렸다.  ∴ `e->len - 폭` 으로 유도한다 (오프셋을 손으로 안 적는다).
            # ★절대 rip 즉치 한 명령 (`mov r32, imm32` — 블록 키에 rip 이 있다, DESIGN-CHAIN §2-b).  자리 폭 W 가 2 면 소비자가 하위 16 만 읽는다
            #   (옛 `add r16` 의 감김과 같은 값).  구멍 폭은 언제나 4.
            if not seg:
                return ["%sje_mov_imm(e, %s, next_rip);   /* 다음 명령의 rip (절대) */" % (ind, hr)]
            return ["%s{ je_mov_imm(e, %s, 0u);   /* 다음 명령의 rip (절대, TC 구멍) */" % (ind, hr),
                    "%s  if (!jlink_rec_tc(R, JLINK_TC_NEXT_RIP, 4u, e->len - 4u)) return 0; }" % ind]
        if kind == "IMM":
            # ★굽기 레인은 «이 자리의» 즉치를 바인드 순번으로 읽는다 — 즉치 자리가
            #   둘이면 둘 다 제 구멍이다 (`decl_imm` 도 같은 순번으로 선언한다).
            iv = ("imms[%d]" % self.mat_of(p)) if seg else "imm"
            if self._res_on and "DST" in self._res_ph and hr == "JR_RAX" \
                    and self._res_ph["DST"][0] == "MEM":
                # ★E1 R6-c — `mov [rsi], imm` (앞 구멍은 emit_body 가 먼저 냈다).
                _ph, _dp, _Wd = self._res_ph["DST"]
                self._res_move_done = True
                return ["%sje_mov_m0i(e, %d, %s);   /* [res] mov [rsi], imm */" % (ind, _Wd, iv)] \
                    + self.decl_imm(p, _Wd, ind)
            if self._res_on and "DST" in self._res_ph and hr == "JR_RAX":
                # ★E1 R5-b — `mov R?, imm` 을 목적지 자리표시자에 곧장 (폭 그대로) + OPREG 구멍.
                _ph, _dp, _Wd = self._res_ph["DST"]
                self._res_move_done = True
                return ["%sje_mov_imm_w(e, %d, %s, %s);   /* [res] mov dst, imm */" % (ind, _Wd, _ph, iv),
                        "%sif (!jlink_rec_reg_last(e, R, %du, %s, JLINK_RW_W, %s)) return 0;   /* [res] */"
                        % (ind, self.mat_of(_dp), self.PLC_OF_W[_Wd], _ph)] \
                    + self.decl_imm(p, _Wd, ind)
            return ["%sje_mov_imm(e, %s, %s);" % (ind, hr, iv)] \
                + self.decl_imm(p, 4, ind)
        if kind in ("SEG", "SEGFIX"):
            # ★★세그먼트에서 «읽는» 것은 평범하다 — **선택자 하나**다.  적재도
            #   폴트도 없다 (`segload.dsl` 머리말).  이 칸이 없으면 SEG 읽기가 아래
            #   MEM 갈래로 새어 세그먼트 레지스터를 게스트 메모리처럼 읽는다.
            # ★변위는 강제 disp32 — 자리가 구멍이면 값에 따라 폭이 갈리면 안 되고,
            #   세그먼트 캐시는 +80..168 이라 disp8 에 안 든다 (쓰기와 같은 이유).
            sg = ("VM_SEG_%s" % kindfix) if kindfix else \
                 self.slot_expr(p, seg)
            # ★★자리가 «세그먼트 캐시» 다 — 변위가 disp32 이고 그 **낮은 바이트**가
            #   색인에 따라 움직인다.  마디 «안쪽»(선택자)을 가리키므로 편차가 0 이
            #   아니다: `bias = offsetof(vm_seg_t, selector)`.
            #   ★`je_load_d32` 는 disp32 가 마지막이라 자리는 `e->len - 4` 다.
            # ★★**0 확장이 든다**.  선택자는 2 바이트인데 그 값을 «더 넓은» 자리에 쓰는
            #   몸이 있다 — 16 비트 적재는 상위 절반을 **그대로 두므로** 그 자리에
            #   스크래치의 잔여물이 실린다.
            # ★`je_movx_rr` 를 **마디 선언 뒤**에 놓는다 — 그 선언이 `e->len - 4` 로
            #   disp32 자리를 짚으므로 사이에 바이트가 끼면 안 된다.
            return ["%s{ int segb_ = (int)offsetof(jit_cpu_t, seg)" % ind,
                    "%s                + (int)(%s) * (int)sizeof(vm_seg_t);" % (ind, sg),
                    "%s  je_load_d32(e, %s, 2u, JR_BASE," % (ind, hr),
                    "%s              segb_ + (int)offsetof(vm_seg_t, selector)); }" % ind] \
                + self.decl_segfield(p, kindfix, "selector", ind) \
                + ["%sje_movx_rr(e, %s, %s, 2, 4, FALSE);"
                   "   /* ★선택자는 2 바이트 — 더 넓은 자리에 쓰기 전에 0 확장 */"
                   % (ind, hr, hr)]
        if kind in ("REG", "FIX"):
            # ★E1 R5 — 잔류 몸: 그 자리는 이미 호스트 레지스터에 있다.  적재도 SLOT
            #   구멍도 없다 (REG 구멍은 계산 명령 뒤에서 `jlink_rec_reg_last` 가 적는다).
            if self._res_on and kind == "REG" and hr in self._res_ph:
                return ["%s/* [res] %s 는 제자리(%s) — 적재 없음 */"
                        % (ind, self.opname(p), self._res_ph[hr][0])]
            if self._res_on and kind == "FIX":
                return ["%s/* [res] 고정 자리 %s — 집이 곧 호스트 레지스터, 적재 없음 */" % (ind, self.opname(p))]
            # ★`FIX` 도 여기다 — 암묵 자리는 «언제나 레지스터» 이고, 지역 `lop_t`
            #   의 변위가 빌드 상수라 나가는 바이트가 REG 와 같은 모양이다.
            return ["%sje_load(e, %s, %d, %s);"
                    % (ind, hr, W, self.disp_expr(p, W, seg))] \
                + (self.decl_slot(p, W, ind, True) if kind == "REG" else [])
        # ★★`FAR` — 먼 포인터의 접근은 **`w + 2`** 바이트다 (오프셋 + 선택자).
        #   ★접근 기구는 **6 을 읽는다**.  `lmem_get` 이 한 번역으로 6 을
        #   읽고(`m16:32`), 인라인 fast 경로만 안 탄다 — 호스트에 6 바이트 적재가 없어
        #   둘로 쪼개야 하고 그러려면 둘째 스크래치가 들기 때문이다.  ∴ `w = 4` 가 열렸다.
        #   그 밖의 폭이 생기면 여전히 **이 특수화를 안 낸다** — 「거절 > 침묵」:
        #   접으면 4 를 읽고 선택자가 반만 온다.
        if p in getattr(self, "_far", ()) and W is not None \
                and (W + 2) not in (1, 2, 4, 6):
            return ["%s/* ★FAR 폭 %d — 접근 기구가 1·2·4·6 만 안다.  안 낸다. */"
                    % (ind, W + 2),
                    "%sreturn 0;" % ind]
        mf = self.memf(p, pl, "read")
        # ★§rmw-intent — 이 자리가 «RW 한 번» 인가는 **계약이 말한다** (계약이 접근 모드 R|W|RW 를 싣는다).
        #   검사기가 `reads ∩ writes` 에서 유도하고, 「읽기와 쓰기 사이에 다른 폴트
        #   가능 접근이 없다」까지 증명한 사실이다.  백엔드가 다시 판단하지 않는다.
        # ★★`rmw` 는 **`memf` 의 비트**다 — 칸을 둘로 두면 같은 사실이 두 자리다.
        rmw = rmwset is not None and p in rmwset
        # ★★MEM 읽기의 목적 레지스터는 **RAX/RCX 둘뿐**이다 — 접근 꼬리가 굳은
        #   스텐실이고 그 표(`hrs[2]`)에 그 둘만 구워져 있다.  셋째 스크래치(R8)를
        #   그대로 넘기면 첨자가 표 밖으로 나간다.
        #   ∴ 지원되는 자리로 읽고 «옮긴다».  MEM 읽기는 언제나 맨 앞이라 RAX 를
        #     빌려도 뒤의 적재가 그걸 다시 채운다 (그 재배열이 위에 있다).
        via, mv = hr, []
        if hr not in ("JR_RAX", "JR_RCX"):
            via = "JR_RAX"
            mv = ["%sje_mov_rr64(e, %s, JR_RAX);   /* 스텐실이 못 쓰는 자리로 옮긴다 */"
                  % (ind, hr)]
        if seg and self._res_on and p == self._res_memp:
            # ★★E1 R6-c — 잔류 폼의 «앞 구멍»: 값을 레지스터로 가져오지 않는다.  RSI ← 호스트
            #   포인터(느린 길: &scratch · RDI=0).  본문은 `[rsi]` 를 쓴다.  `hr` 은 문서용.
            # ★R5-d — 겹 호출(callprim)은 값을 «레지스터로» 받아야 한다 (ABI 로 나른다): 구멍 뒤에
            #   `[rsi]` 를 그 스크래치(via: R8 — 집이 아니다)로 싣는다.  0 확장 (겹은 UINT32 를 받는다).
            _ld = []
            if pl.compute is not None and prim_emit(pl.compute["prim"]).get("form") == "callprim":
                _vh = "JR_R8"
                if W == 4:
                    _ld = ["%sje_mov_rm0(e, 4, %s);   /* [res] 겹 인수 ← [rsi] */" % (ind, _vh)]
                else:
                    _ld = ["%sje_movx_rm0(e, %s, %d, 4, FALSE);   /* [res] 겹 인수 ← [rsi] (0 확장) */" % (ind, _vh, W)]
                self._res_ph[hr] = ("JR_R8", p, W)   # 이제부터 이 자리의 값은 R8 에 있다 (자리표시자 아님)
                self._res_memhr = hr
            return self.acc_lines(0, self.mat_of(p), "JR_RSI", "FALSE",
                                  ("(%s | JIT_MEMF_RMW | JIT_MEMF_RES)" % mf) if rmw
                                  else ("(%s | JIT_MEMF_RES)" % mf),
                                  ind, w=str(W), add_hr=addhr) + _ld
        if seg:
            # ★구멍은 지원되는 자리로 읽고, 옮기는 한 줄은 바이트로 굽는다.
            # ★★접근 폭을 **arm 에 굽는다** — 「이 자리에서 옮길 바이트 수」다.
            #   `MEM<w>` 는 `w`, `FAR<w>` 는 `w+2` (오프셋 + 선택자를 한 번에).
            far = p in getattr(self, "_far", ())
            accw = ("(w + 2)" if far else "w") if W is None \
                   else str(W + 2 if far else W)
                # ★★재료의 첨자는 **바인드 순번**이다 — 디코더 번호와 갈리는 자리가 있다
                #   (「값에 달린 주소」).
            return self.acc_lines(0, self.mat_of(p), via, "FALSE",
                                  ("(%s | JIT_MEMF_RMW)" % mf) if rmw else mf,
                                  ind, w=accw, add_hr=addhr) + mv
        return ["%sif (!(g_jit_memmask & %s)) return 0;" % (ind, mf),
                "%sif (!jit_emit_mem_read(e, b, memcount, %s, %s, k, flags_live, %s))"
                % (ind, self.opname(p), via, "TRUE" if rmw else "FALSE"),
                "%s    return 0;" % ind] + mv

    def segfb_lines(self, p, sg, ind, seg, kindfix, areg, treg):
        """세그먼트 적재가 `c->segfb[s]`(구간 4 칸)도 같이 쓴다 (§seg-bounds).

        ★정본은 `jit_segfb_calc`(C) 다 — 여기는 리얼/V86 판(타입 3·한계 FFFF 의 구간 상수)이고,
          PM 은 proc `seg_pm` 이 같은 규칙으로 쓴다.
        ★주소는 세그먼트 «번호» 구멍(`IDX`)에서 유도한다 — `segb_` 슬롯 구멍과
          같은 사실이다.  플래그: 적재 몸은 이미 내린 상태라 `shl`/`add` 를 쓴다."""
        out = ["%sje_mov_imm(e, %s, %s);   /* 세그먼트 번호 → segfb[s] */" % (ind, areg, sg)]
        if seg and not kindfix:
            out.append("%sif (!jlink_rec_idx(e, R, %du, 4u, e->len - 4u)) return 0;" % (ind, p))
        out += ["%sje_shift_ri(e, 4u, 8, %s, 5u);   /* × JIT_SEGFB_SZ */" % (ind, areg),
                "%sje_alu_rr(e, JALU_ADD, 8, %s, JR_BASE);" % (ind, areg)]
        for q in range(4):
            out.append("%sje_mov_imm(e, %s, %s);" % (ind, treg, "0xFFFFu" if q & 1 else "0u"))
            out.append("%sje_store_d(e, %s, 8, %s, JIT_SEGFB_OFF + %d);" % (ind, treg, areg, 8 * q))
        return out

    def store_lines_seg_res(self, p, src, ind, seg, kindfix):
        """★★R7 — 세그먼트 «적재» 의 잔류 렌더 (mov_sreg · pop_sreg · lds 류).

        원본(아래 SEG 갈래)과 **같은 규칙·같은 갈래**(리얼/V86 · PM proc `seg_pm` · 느린 겹)를
        내되, 스크래치가 다르다: 집(RAX/RCX/RDX)을 안 깨고 **RSI(값)·RDI·R11** 만 쓴다.
          · 선택자는 `movzx esi, src16` 으로 RSI 에 앉힌다 (src 가 집 자리표시자든 RSI 든 같다).
          · PM: RDI = 세그먼트 번호 → vcpu `seg_proc[]` 로 proc 을 부른다 · R11 = 임시.
          · 느린 길(겹 `jit_helper_segload`)은 DESIGN-RESIDENCY §12 의 C 호출 괄호: flush-8 → call → bail → reload-8.
            calc 의 지역 값(R8–R10)이 호출을 건널 수 있으므로(`lds` 의 `fp`) 원본의 `push r8`
            과 같은 이유로 R8–R11 을 밀고 되돌린다 (넷 = 32 B, 16 정렬 유지).  bail 은
            flush-8 «뒤» 라 파일이 정본 — homes_live 비트 0 으로 나간다 ✔.
        ★세그먼트 캐시 필드 선언(`decl_segfield`)은 원본과 같은 자리(disp32 = 마지막 4 B)다."""
        sg = ("VM_SEG_%s" % kindfix) if kindfix else self.slot_expr(p, seg)
        out = []
        out.append("%s{ int segb_ = (int)offsetof(jit_cpu_t, seg)" % ind)
        out.append("%s              + (int)(%s) * (int)sizeof(vm_seg_t);" % (ind, sg))
        out.append("%s  je_movx_rr(e, JR_RSI, %s, 2, 4, FALSE);   /* [res] 선택자 → esi (0 확장) */" % (ind, src))
        out.append("%s  if (v86) {                             /* V86 — proc `seg_v86` (선택자 · base · 타입 3 기술자 · segfb) */" % ind)
        out.append("%s    je_mov_imm(e, JR_RDI, %s);   /* 세그먼트 번호 */" % (ind, sg))
        if seg and not kindfix:
            out.append("%s    if (!jlink_rec_idx(e, R, %du, 4u, e->len - 4u)) return 0;" % (ind, p))
        out += [
            "%s    /*@OPV-S@*/ je_store_d(e, JR_R8, 8, JR_BASE, JIT_PSAVE_DISP(0)); je_store_d(e, JR_R9, 8, JR_BASE, JIT_PSAVE_DISP(1)); je_store_d(e, JR_R10, 8, JR_BASE, JIT_PSAVE_DISP(2));" % ind,
            "%s    je_u8(e, 0xFF); je_mem(e, 2u, JR_BASE, JR_RDI, 3u, JIT_SEGPROC_DISP + 48, 0);   /* call [rbp + rdi*8 + seg_proc + 48] → seg_v86 */" % ind,
            "%s    /*@OPV-R@*/ je_load_d(e, JR_R8, 8, JR_BASE, JIT_PSAVE_DISP(0)); je_load_d(e, JR_R9, 8, JR_BASE, JIT_PSAVE_DISP(1)); je_load_d(e, JR_R10, 8, JR_BASE, JIT_PSAVE_DISP(2));" % ind]
        out.append("%s  } else if (!pe) {                      /* 리얼 — 선택자 · base 만 (attrib·limit 보존 = unreal) */" % ind)
        out.append("%s    je_store_d32(e, JR_RSI, 2u, JR_BASE, segb_ + (int)offsetof(vm_seg_t, selector));" % ind)
        out += self.decl_segfield(p, kindfix, "selector", ind + "    ", load=False)
        out.append("%s    je_mov_rr64(e, JR_R11, JR_RSI); je_shift_ri(e, 4u, 4, JR_R11, 4u);   /* shl r11d, 4 (REX 있는 인코더) */" % ind)
        out.append("%s    je_store_d32(e, JR_R11, 8u, JR_BASE, segb_ + (int)offsetof(vm_seg_t, base));" % ind)
        out += self.decl_segfield(p, kindfix, "base", ind + "    ")
        out.append("%s  } else {                               /* PM — 기술자 적재 (잔류) */" % ind)
        out += [
            "%s    { UINT32 sl_[6]; unsigned ns_ = 0, q_;" % ind,
            "%s      je_mov_imm(e, JR_RDI, %s);   /* 세그먼트 번호 */" % (ind, sg)]
        if seg and not kindfix:
            out.append("%s      if (!jlink_rec_idx(e, R, %du, 4u, e->len - 4u)) return 0;" % (ind, p))
        out += [
            "%s      je_alu_ri(e, JALU_CMP, 4, JR_RDI, (UINT32)VM_SEG_SS);" % ind,
            "%s      sl_[ns_++] = je_jcc_fwd(e, 0x4);        /* je → 느린 길 (SS 는 규칙이 다르다) */" % ind,
            # ★§desc-nocache — 캐시 대신 proc `seg_pm` 이 기술자를 인라인으로 걷는다 (DESIGN-PROC §16 ①의 규약).  세그먼트
            #   번호(RDI — 위의 IDX 구멍)로 vcpu `seg_proc[]`(PM 판 주소)를 짚는다 — 번호가 구멍이라 변위를 굽을 수 없다.
            #   proc 은 실패하지 않는다(폴트는 «느린 길» 로) — 셸의 k 는 쓰이지 않는다.  RSI = 0 이면 끝, 아니면 sel|0x10000.
            # ★§opcall — 셸 없이 `call [rbp + rdi*8 + seg_proc]` (세그먼트 번호가 링크 구멍이라 표를 짚는다) · var 는 뒤에 읽힐 때만
            "%s      /*@OPV-S@*/ je_store_d(e, JR_R8, 8, JR_BASE, JIT_PSAVE_DISP(0)); je_store_d(e, JR_R9, 8, JR_BASE, JIT_PSAVE_DISP(1)); je_store_d(e, JR_R10, 8, JR_BASE, JIT_PSAVE_DISP(2));" % ind,
            "%s      je_u8(e, 0xFF); je_mem(e, 2u, JR_BASE, JR_RDI, 3u, JIT_SEGPROC_DISP, 0);   /* call [rbp + rdi*8 + seg_proc] → seg_pm → RSI */" % ind,
            "%s      /*@OPV-R@*/ je_load_d(e, JR_R8, 8, JR_BASE, JIT_PSAVE_DISP(0)); je_load_d(e, JR_R9, 8, JR_BASE, JIT_PSAVE_DISP(1)); je_load_d(e, JR_R10, 8, JR_BASE, JIT_PSAVE_DISP(2));" % ind,
            "%s      je_test_rr(e, 4, JR_RSI, JR_RSI);" % ind,
            "%s      sl_[ns_++] = je_jcc_fwd(e, 0x5);        /* jnz → 느린 길 */" % ind,
            "%s      { UINT32 hit_ = je_jmp_fwd(e);          /* 끝 */" % ind,
            "%s        for (q_ = 0; q_ < ns_; q_++) je_patch_fwd(e, sl_[q_]);" % ind,
            "%s      je_movx_rr(e, JR_RSI, JR_RSI, 2, 4, FALSE);   /* 선택자 (proc 의 느린 길 표지 0x10000 을 벗긴다) */" % ind,
            # ── 느린 길 — 겹 괄호 (DESIGN-RESIDENCY §12).  선택자는 RSI 에 있다 (proc 이 `sel | 0x10000` 으로 돌려준 것을 위에서 벗겼다).
            # ★§call-stub SEGLOAD — 느린 길 전체(flush-8 · R8~R11 보존 · 겹 · 판정 · bail · reload-8)가 전용 스텁.
            #   자리: `push rsi`(선택자 — 스크래치가 모자라 스택으로) · RSI = 세그먼트 번호(IDX 구멍) · EDI = k · call.  스텁이 `ret 8`.
            "%s    je_u8(e, 0x56);   /* push rsi — 선택자 (§call-stub SEGLOAD) */" % ind,
            "%s    je_mov_imm (e, JR_RSI, %s);" % (ind, sg)]
        if seg and not kindfix:
            out.append("%s    if (!jlink_rec_idx(e, R, %du, 4u, e->len - 4u)) return 0;" % (ind, p))
        if seg:
            out += [
                "%s    je_u8(e, 0xBF); je_u32(e, 0u);   /* mov edi, k — 배치가 꽂는다 (ksite) */" % ind,
                "%s    if (!jlink_rec_ksite(e, R, e->len - 4u)) return 0;" % ind]
        else:
            out.append("%s    je_u8(e, 0xBF); je_u32(e, k);   /* mov edi, k */" % ind)
        out += [
            "%s    je_call_mem_d(e, JR_BASE, JIT_CALLSTUB_DISP(JSTUB_IDX(JSTUB_JIT_HELPER_SEGLOAD_SEGLOAD, e->homes_live)));   /* §call-stub SEGLOAD */" % ind,
            "%s      je_patch_fwd(e, hit_); } }" % ind,
            "%s  } }" % ind]
        return out

    def store_lines(self, p, src, kind, W, ind="    ", seg=False, defer=False,
                    kindfix=None, strinfo=None, addhr="0u", res=False):
        """★★«자원 × 방향» 표의 쓰기 절반."""
        wexpr = "w" if W is None else str(W)
        if kind == "STR":
            # ★«움직이는 자리» 에 «쓴다» (STOS/MOVS).  값은 `from_hr` 에 있고
            #   규약 어댑터는 접근 굽기가 낸다.
            if not seg:
                raise DslError("«움직이는 자리» 는 조각 경로에서만 내린다 — "
                               "인라인 emitter 레인은 비어 있다 (CALC_LANE_OPS)",
                               None)
            # ★값이 갈 곳을 «규약» 으로 싣는다 — 접근 굽기가 어댑터를 낸다.
            #   인라인 쓰기(`jit_emit_mem_write_j`)가 값을 RDX 에서 받으므로
            #   MEM 쓰기와 **같은 자리**다.
            # ★★R7 — 잔류 문자열 쓰기는 값이 `str_wval` 칸으로 간다 (recipe 8 RES).
            #   `to_hr=RDX` 규약 어댑터(`mov rdx, rdi`)를 두면 **EDX 의 집을 깬다**.
            #   ∴ 잔류 판은 어댑터 없음.
            return self.acc_lines(8, self.str_segopnd(strinfo), "0u",
                                  "TRUE" if defer else "FALSE",   # ★P1 — 자리 전진이 뒤에 온다 (calc 가 정한다)
                                  "JIT_MEMF_STORE", ind,
                                  from_hr=("JLINK_NO_HR" if res else src),
                                  to_hr=("JLINK_NO_HR" if res else "JR_RDX"), w=wexpr,
                                  strp=self.str_pack(strinfo, res=res))
        if kind == "STK" and seg:
            return self.acc_lines(4, 0, "JLINK_NO_HR", "FALSE",
                                  "JIT_MEMF_STORE", ind, from_hr=src, w=wexpr)
        if kind == "STK":
            # ★스택에 «쓴다» = PUSH.  SP 규칙은 `jit_helper_push` 한 벌에 있다.
            return ["%sje_mov_rr64(e, JR_RSI, %s);" % (ind, src),
                    "%sje_mov_rr64(e, JR_RDI, JR_BASE);" % ind,
                    "%sje_mov_imm (e, JR_RDX, %s);" % (ind, wexpr),
                    "%sje_movabs  (e, JR_RAX, (UINT64)(UINTN)&jit_helper_push);" % ind,
                    "%sje_call_reg(e, JR_RAX);" % ind,
                    "%sje_bail_if_fail(e, k);" % ind]
        if kind == "FLAGS":
            # ★어느 비트가 갱신되는가는 **본문이 마스크로** 말한다 (POPF 의 규칙).
            #   이 자리는 받은 값을 그대로 쓴다.  상위 32 비트는 안 건드린다 —
            #   32 비트 게스트에서 거기는 0 이고, 정본도 마스크 밖을 보존한다.
            return ["%sje_store(e, %s, 4, JIT_RFLAGS_DISP);" % (ind, src)]
        if kind in ("SEG", "SEGFIX") and res:
            return self.store_lines_seg_res(p, src, ind, seg, kindfix)
        if kind in ("SEG", "SEGFIX"):
            # ★★세그먼트에 «쓴다» = 선택자 **적재**.  규칙은 C 겹
            #   (`jit_helper_segload`) 한 벌이고, 여기서는 그 분류를 이 규약으로 옮긴다:
            #   폴트면 **bail** 한다 (VM 이 다시 하고 그때 전달한다).
            #   ★세그먼트 번호는 **번역 시점에 안다** — 못박힌 이름이거나 lop 의
            #     슬롯이라, 즉치로 굽는다.
            sg = ("VM_SEG_%s" % kindfix) if kindfix else \
                 self.slot_expr(p, seg)
            out = []
            # ★★CS·SS 가드를 여기 «두지 않는다» — 그것은 **디코드 시점의 사실**이고,
            #   몸은 자리가 «구멍» 이라 특정 세그먼트를 못 본다.  ∴ 디코더가 진다:
            #     CS — #UD 라 VM 이 낸다 · SS — 1-명령 인터럽트 그림자(`sets_shadow`)를
            #     세워야 하는데 그것은 번역기의 일이다.
            # ★★세그먼트 «적재» 는 **모드마다 하는 일이 다르다** (ARCHITECTURE §6).  `pe`/`v86`
            #   은 블록 캐시 키의 비트라 **번역 시점 상수**이고, 자원이 문맥으로
            #   청구했으므로(`RES_CTX["SEG"]`) 여기서 갈라도 런타임 분기가 «아니다» —
            #   갈래마다 다른 몸이 구워진다.
            #     리얼  — 선택자 + base = sel<<4        (폴트 없음)
            #     V86   — 거기에 attrib=0xF3 · limit=0xFFFF  (폴트 없음)
            #     PM    — 기술자 걷기(프림) + 분류 + bail
            #   ★정본은 `load_seg_realmode`(mmu.c)이고 리얼모드는 attrib·limit 을
            #     **안 건드린다** (그 보존이 unreal/big-real 모드의 전제다).
            out.append("%s{ int segb_ = (int)offsetof(jit_cpu_t, seg)" % ind)
            out.append("%s              + (int)(%s) * (int)sizeof(vm_seg_t);" % (ind, sg))
            out.append("%s  if (!pe || v86) {                      /* 리얼 · V86 */" % ind)
            out.append("%s    je_movx_rr(e, JR_RDX, %s, 2, 4, FALSE);  /* 선택자를 0 확장 */"
                       % (ind, src))
            out.append("%s    je_store_d32(e, JR_RDX, 2u, JR_BASE,"
                       " segb_ + (int)offsetof(vm_seg_t, selector));" % ind)
            out += self.decl_segfield(p, kindfix, "selector", ind + "    ", load=False)
            out.append("%s    je_shl_imm(e, JR_RDX, 4u);" % ind)
            out.append("%s    je_store_d32(e, JR_RDX, 8u, JR_BASE,"
                       " segb_ + (int)offsetof(vm_seg_t, base));" % ind)
            out += self.decl_segfield(p, kindfix, "base", ind + "    ")
            out.append("%s    if (v86) {                           /* 타입 3 데이터 기술자 */" % ind)
            out.append("%s      je_mov_imm(e, JR_RDX, 0xF3u);" % ind)
            out.append("%s      je_store_d32(e, JR_RDX, 2u, JR_BASE,"
                       " segb_ + (int)offsetof(vm_seg_t, attrib));" % ind)
            out += self.decl_segfield(p, kindfix, "attrib", ind + "      ")
            out.append("%s      je_mov_imm(e, JR_RDX, 0xFFFFu);" % ind)
            out.append("%s      je_store_d32(e, JR_RDX, 4u, JR_BASE,"
                       " segb_ + (int)offsetof(vm_seg_t, limit));" % ind)
            out += self.decl_segfield(p, kindfix, "limit", ind + "      ")
            out += self.segfb_lines(p, sg, ind + "      ", seg, kindfix, "JR_RDX", "JR_RAX")
            out.append("%s    }" % ind)
            out.append("%s  } else {                               /* PM — 기술자 적재 */" % ind)
            # ★PM — proc `seg_pm` 이 기술자를 걷는다 (널 선택자 포함).  SS·proc 이 못 한 경우(`sel | 0x10000`)만 아래 겹으로 간다.
            out += [
                    "%s    { UINT32 sl_[6]; unsigned ns_ = 0, q_;" % ind,
                    "%s      je_mov_rr32(e, JR_RCX, %s);             /* sel 사본 */" % (ind, src),
                    "%s      je_alu_ri(e, JALU_AND, 4, JR_RCX, 0xFFFFu);" % ind,
                    "%s      /* ★SS 는 규칙이 다르다(`pm_check_ss`) — 느린 길로. */" % ind,
                    "%s      je_mov_imm(e, JR_RDX, %s);" % (ind, sg)]
            if seg and not kindfix:
                out.append("%s      if (!jlink_rec_idx(e, R, %du, 4u, e->len - 4u))"
                           " return 0;" % (ind, p))
            out += ([
                    "%s      je_alu_ri(e, JALU_CMP, 4, JR_RDX, (UINT32)VM_SEG_SS);" % ind,
                    "%s      sl_[ns_++] = je_jcc_fwd(e, 0x4);        /* je → 느린 길 */" % ind,
                    # ★§desc-nocache — proc `seg_pm` (첫 자리와 같은 모양): RSI = 선택자 · RDX = 세그먼트 번호(위의 IDX 구멍).
                    #   proc 은 RCX(선택자 사본 — 아래 느린 길이 쓴다)를 대피·복구한다.
                    "%s      je_mov_rr_w(e, 4, JR_RSI, JR_RCX);" % ind,
                    "%s      /*@OPV-S@*/ je_store_d(e, JR_R8, 8, JR_BASE, JIT_PSAVE_DISP(0)); je_store_d(e, JR_R9, 8, JR_BASE, JIT_PSAVE_DISP(1)); je_store_d(e, JR_R10, 8, JR_BASE, JIT_PSAVE_DISP(2));" % ind,
                    "%s      je_u8(e, 0xFF); je_mem(e, 2u, JR_BASE, JR_RDX, 3u, JIT_SEGPROC_DISP, 0);   /* call [rbp + rdx*8 + seg_proc] → seg_pm → RSI (§opcall) */" % ind,
                    "%s      /*@OPV-R@*/ je_load_d(e, JR_R8, 8, JR_BASE, JIT_PSAVE_DISP(0)); je_load_d(e, JR_R9, 8, JR_BASE, JIT_PSAVE_DISP(1)); je_load_d(e, JR_R10, 8, JR_BASE, JIT_PSAVE_DISP(2));" % ind,
                    "%s      je_test_rr(e, 4, JR_RSI, JR_RSI);" % ind,
                    "%s      sl_[ns_++] = je_jcc_fwd(e, 0x5);        /* jnz → 느린 길 */" % ind,
                    "%s      { UINT32 hit_ = je_jmp_fwd(e);          /* 끝 */" % ind,
                    "%s        for (q_ = 0; q_ < ns_; q_++) je_patch_fwd(e, sl_[q_]);" % ind])
            out += [
                    # ★★선택자는 **RCX** 에서 온다 — 맨 처음 RCX 로 사본을 떠 둔 것이 이 자리를 위해서다
                    #   (proc 호출을 건너 살아야 한다 — proc 이 RCX 를 대피·복구한다).
                    # ★★겹 호출은 «호출자 저장» 자리를 깬다 — 계산이 이 호출을 «건너»
                    #   쓰는 값이 셋째 스크래치(R8)에 있을 수 있다 (`lds` 의 `fp` 가
                    #   그것이다: 오프셋+선택자를 한 번에 읽어 R8 에 둔다).
                    #   ∴ 자리의 규율이 그것을 진다 — 앞뒤로 지킨다.
                    # ★**둘씩** 미는 것은 16바이트 정렬을 안 흔들려고다.
                    # ★그리고 «되돌린 뒤» 판정한다 — bail 이 이 괄호 «안» 에서 나가면
                    #   스택이 샌다 (`je_epilogue` 는 rsp 를 안 고친다).  `pop` 은
                    #   플래그를 안 건드리므로 `test` 를 뒤로 미뤄도 같다.
                    # ★§call-stub SEGLOAD — 선택자(RCX 사본)를 push 로 넘긴다 (스텁이 `ret 8`)
                    "%s    je_u8(e, 0x51);   /* push rcx — 선택자 (§call-stub SEGLOAD) */" % ind,
                    "%s    je_mov_imm (e, JR_RSI, %s);" % (ind, sg)]
            # ★느린 길에도 같은 «자리의 첨자» 가 나간다 — 두 자리 다 선언한다.
            if seg and not kindfix:
                out.append("%s    if (!jlink_rec_idx(e, R, %du, 4u, e->len - 4u))"
                         " return 0;" % (ind, p))
            # ★★세그먼트 «번호» — 못박힌 이름이면 빌드 상수라 그대로 굽고, 인코딩이
            #   고르면 **값 구멍**이다.  레시피는 `IDX`(자리의 첨자) — `SLOT` 이 아니다:
            #   저쪽은 같은 자리를 «자원 변위» 로 변환한 값이고 여기 겹이 받는 것은
            #   **번호**다.  ★관측으로 못 갈리므로(같은 4 바이트다) **선언**한다.
            # ★`k` 는 블록의 사실이라 몸이 모른다 — ksite 구멍(`mov edi, k`)으로 자리만 남긴다.
            if seg:
                out += [
                    "%s    je_u8(e, 0xBF); je_u32(e, 0u);   /* mov edi, k — 배치가 꽂는다 (ksite) */" % ind,
                    "%s    if (!jlink_rec_ksite(e, R, e->len - 4u)) return 0;" % ind]
            else:
                out.append("%s    je_u8(e, 0xBF); je_u32(e, k);   /* mov edi, k */" % ind)
            out.append("%s    je_call_mem_d(e, JR_BASE, JIT_CALLSTUB_DISP(JSTUB_IDX(JSTUB_JIT_HELPER_SEGLOAD_SEGLOAD, e->homes_live)));   /* §call-stub SEGLOAD */" % ind)
            out.append("%s      je_patch_fwd(e, hit_); } }" % ind)
            out.append("%s  } }" % ind)
            return out
        if kind == "IPVAL":
            # ★rip 에 «쓴다» — 언제나 32비트 커밋.  좁은 값은 **지워 올린다**:
            #   SDM `JMP r/m16` 이 «EIP ← tempEIP AND 0000FFFFH» 라, 상위에 남의
            #   값이 남으면 EIP 가 세그먼트 밖으로 날아간다 (실측: Win95 DIBENG).
            if self._res_on and src in self._res_ph:
                # ★E1 R7 — 잔류 몸(jmpind): 원천은 집(자리표시자) 또는 [rsi].  집을 «깨지 않고»
                #   rip 으로 나르려면 스크래치가 든다 — RSI (cond-rip 의 그 규약: 블록 끝에 죽어 있다).
                #   w=2 는 movzx 로 지워 올린다.  `je_store(…,4)` 가 rip 의 상위 32 비트도 0 으로.
                _phs, _sp, _Ws = self._res_ph[src]
                if _phs == "MEM":
                    if W == 2:
                        _ld = ["%sje_movx_rm0(e, JR_RSI, 2, 4, FALSE);   /* [res] movzx esi, word [rsi] */" % ind]
                    else:
                        _ld = ["%sje_mov_rm0(e, 4, JR_RSI);   /* [res] mov esi, [rsi] */" % ind]
                else:
                    if W == 2:
                        _ld = ["%sje_movx_rr(e, JR_RSI, %s, 2, 4, FALSE);   /* [res] movzx esi, src16 */" % (ind, _phs)]
                    else:
                        _ld = ["%sje_mov_rr_w(e, 4, JR_RSI, %s);   /* [res] mov esi, src32 */" % (ind, _phs)]
                    _ld.append("%sif (!jlink_rec_reg_last(e, R, %du, %s, JLINK_RW_R, %s)) return 0;   /* [res] */"
                               % (ind, self.mat_of(_sp), self.PLC_OF_W[_Ws], _phs))
                return _ld + ["%sje_store(e, JR_RSI, 4, JIT_RIP_DISP);" % ind]
            out = []
            if W == 2:
                out.append("%sje_movx_rr(e, %s, %s, 2, 4, FALSE);" % (ind, src, src))
            out.append("%sje_store(e, %s, 4, JIT_RIP_DISP);" % (ind, src))
            return out
        if kind == "BRANCH":
            # ★분기 «결과» 에 쓴다 — 값이 술어이고, 두 목적지는 배치의 사실이다.
            #   조건 번호는 `ccwrite` 가 따로 낸다 (여기 오는 것은 무조건 분기다).
            # ★폭은 «컴파일 인수» 다 (유효 오퍼랜드 크기 — 명령이 계산한다).
            _tw = W if W is not None else 2
            # ★E1 R7 — 잔류 몸(jmpr)은 rip 누산을 **RSI** 로 (RAX 는 EAX 의 집).  «상수»다 —
            #   cond-rip 의 `resident` 와 같은 이유.  원본은 RAX 그대로.
            _sr = "JR_RSI" if self.res else "JR_RAX"
            # ★목표 rip 은 절대 즉치 (DESIGN-CHAIN §2-b).  감김(tw==2)은 `je_commit_rip` 의 movzx 가 그대로 한다.
            if not seg:
                return ["%sje_mov_imm(e, %s, taken);   /* 분기 목표 rip (절대) */" % (ind, _sr),
                        "%sje_commit_rip(e, %s, %d);" % (ind, _sr, _tw)]
            return ["%s{ je_mov_imm(e, %s, 0u);   /* 분기 목표 rip (절대, TC 구멍) */" % (ind, _sr),
                    "%s  if (!jlink_rec_tc(R, JLINK_TC_TARGET_RIP, 4u, e->len - 4u)) return 0; }" % ind,
                    "%sje_commit_rip(e, %s, %d);" % (ind, _sr, _tw)]
        if kind in ("REG", "FIX"):
            if self._res_on and kind == "REG" and "DST" in self._res_ph:
                # ★E1 R5-b — 계산 없는 이동: 원천이 레지스터면 `mov dst, src` 한 명령 + 구멍 둘,
                #   즉치면 `load_lines` 가 이미 냈다.
                _phd, _dp, _Wd = self._res_ph["DST"]
                if getattr(self, "_res_move_done", False):
                    return ["%s/* [res] 목적지 %s 는 이미 썼다 */" % (ind, _phd)]
                _phs, _sp, _Ws = self._res_ph[src]
                self._res_move_done = True
                if _phs == "MEM":
                    # ★E1 R6-c — `mov R?dst, [rsi]`
                    return ["%sje_mov_rm0(e, %d, %s);   /* [res] mov dst, [rsi] */" % (ind, _Wd, _phd),
                            "%sif (!jlink_rec_reg_last(e, R, %du, %s, JLINK_RW_W, %s)) return 0;   /* [res] */"
                            % (ind, self.mat_of(_dp), self.PLC_OF_W[_Wd], _phd)]
                return ["%sje_mov_rr_w(e, %d, %s, %s);   /* [res] mov dst, src */" % (ind, _Wd, _phd, _phs),
                        "%sif (!jlink_rec_reg_last(e, R, %du, %s, JLINK_RW_W, %s)) return 0;   /* [res] */"
                        % (ind, self.mat_of(_dp), self.PLC_OF_W[_Wd], _phd),
                        "%sif (!jlink_rec_reg_last(e, R, %du, %s, JLINK_RW_R, %s)) return 0;   /* [res] */"
                        % (ind, self.mat_of(_sp), self.PLC_OF_W[_Ws], _phs)]
            if self._res_on and kind == "REG" and src in self._res_ph:
                return ["%s/* [res] %s 는 제자리(%s) — 되쓰기 없음 */"
                        % (ind, self.opname(p), self._res_ph[src][0])]
            if self._res_on and kind == "FIX":
                return ["%s/* [res] 고정 자리 %s — 되쓰기 없음 */" % (ind, self.opname(p))]
            return ["%sje_store(e, %s, %d, %s);"
                    % (ind, src, W, self.disp_expr(p, W, seg))] \
                + (self.decl_slot(p, W, ind, False) if kind == "REG" else [])
        dfr = "TRUE" if defer else "FALSE"
        if seg and self._res_on and p == self._res_memp:
            # ★★E1 R6-c — 잔류 폼의 «뒤 구멍»: 값을 받지 않는다 (본문이 [rsi] 에 이미 썼다).
            #   «느린 길이었으면» 스크래치를 put 한다.  규약 어댑터 없음 (from/to = NO_HR).
            pre = []
            if "DST" in self._res_ph and self._res_ph["DST"][0] == "MEM" \
                    and not getattr(self, "_res_move_done", False):
                # ★계산 없는 이동의 목적지가 MEM — `mov [rsi], R?src` 를 여기서 낸다.
                _phd, _dp, _Wd = self._res_ph["DST"]
                if src in self._res_ph and self._res_ph[src][0] != "MEM":
                    _phs, _sp, _Ws = self._res_ph[src]
                    pre = ["%sje_mov_m0r(e, %d, %s);   /* [res] mov [rsi], src */" % (ind, _Wd, _phs),
                           "%sif (!jlink_rec_reg_last(e, R, %du, %s, JLINK_RW_R, %s)) return 0;   /* [res] */"
                           % (ind, self.mat_of(_sp), self.PLC_OF_W[_Ws], _phs)]
                    self._res_move_done = True
                else:
                    raise DslError("잔류 조각: MEM 목적지 이동의 원천이 자리표시자가 아니다", None)
            return pre + self.acc_lines(1, self.mat_of(p), "0u", dfr,
                                        "(JIT_MEMF_STORE | JIT_MEMF_RES)",
                                        ind, w=wexpr, add_hr=addhr)
        if seg:
            # ★`mov RDX, RAX` 를 여기서 «안» 낸다.  값이 있는 곳(src)과 쓰기
            #   접근이 받는 곳(RDX)을 규약으로 실어 보내면 접근 굽기가 어댑터를
            #   낸다.  몸의 자기 바이트에서 빠지는 것이 요점이다 (어댑터는 링크 층의 것).
            # ★쓰기는 `FAR` 가 없다 (`places.dsl` 이 `readonly` 로 선언한다) —
            #   ∴ 접근 폭이 곧 자리의 폭이다.
            # ★재료의 첨자 = 바인드 순번 (위 `load_lines` 의 주석과 같은 규칙).
            return self.acc_lines(1, self.mat_of(p), "0u", dfr, "JIT_MEMF_STORE",
                                  ind, from_hr=src, to_hr="JR_RDX", w=wexpr,
                                  add_hr=addhr)
        lines = []
        if src != "JR_RDX":
            lines.append("%sje_mov_rr64(e, JR_RDX, %s);" % (ind, src))
        lines.append("%sif (!jit_emit_mem_write(e, b, memcount, %s, k, flags_live, %s))"
                     % (ind, self.opname(p), dfr))
        lines.append("%s    return 0;" % ind)
        return lines

    def emit_assigns(self, pl, kinds, pw, W, rmwset, seg, body, used, post):
        """몸의 «대입» 을 낸다.  ★`post` 가 소스 순서를 지킨다."""
        def add(ls):
            body.extend(ls)
        if pl.eaval is not None and pl.eaval[2] == post:
            (dtp, stp, _) = pl.eaval
            if seg and self._res_on and getattr(self, "_res_lea", False):
                # ★★E1 R6-d — 잔류 LEA: 코드 구멍(레시피 5)에 `hr = RSI` 를 실어 «잔류 폼» 을
                #   표시한다.  호스트가 목적지의 집을 «암묵 W 구멍» 에서 읽어 `lea home,[…]` 를
                #   낸다 — 몸엔 저장도 플래그 비우기도 없다 (`lea` 는 플래그를 안 건드린다).
                _Wd = pw.get(dtp, W) or W
                add(self.acc_lines(5, self.mat_of(stp), "JR_RSI", "FALSE",
                                   "JIT_MEMF_LOAD"))
                body.append("    if (!jlink_rec_reg_implicit(R, %du, %s, JLINK_RW_W)) return 0;"
                            "   /* [res] lea 목적지 — 호스트가 집에 곧장 쓴다 */"
                            % (self.mat_of(dtp), self.PLC_OF_W[_Wd]))
                used.add(stp); used.add(dtp)
                return
            if seg:
                # ★★몸에서는 EA 를 **코드 구멍**으로 남긴다 (kind 5).  바이트
                #   길이가 EA 모양마다 다르므로 «구워» 두면 표본 하나가 박히고
                #   나머지가 전부 어긋난다 — 값 구멍(길이 불변)으로는 못 담는다.
                # ★레시피 5(lea_ea)도 마디를 쓴다 — 같은 규칙이다.
                add(self.acc_lines(5, self.mat_of(stp), "JR_RAX", "FALSE",
                                   "JIT_MEMF_LOAD"))
                # ★구멍은 플래그 중립이다 (§flags-resident — 레시피 5 는 `mov`·`movzx`·`lea` 뿐).
            else:
                body.append("    jit_flush_flags(e, flags_live);   /* EA 산술이 호스트 플래그를 깬다 */")
                body.append("    jit_emit_lea_ea(e, %s);          /* EA → RAX */"
                            % self.opname(stp))
            add(self.store_lines(dtp, "JR_RAX", kinds[dtp], pw.get(dtp, W), seg=seg,
                                 kindfix=self._segfix.get(dtp)))
            used.add(stp); used.add(dtp)
        # ★★뒤 단계 이동의 «원천» 을 **여기서** 읽는다 (선언 자리 = 단계 0).
        #   `post` 는 **쓰기** 순서를 지키려고 있는 것이지 읽기까지 미루라는 뜻이
        #   아니다 — 자리 선언 순서가 계약이다.
        #   ★값이 family 의 겹 호출(C 함수)을 건너야 하므로 스크래치에 스필한다.
        #     캐리-세이브 레지스터가 규약에 아직 없다 (xchg 의 MEM 스필과 같은 수단).
        for (dtp, stp, po) in pl.moves:
            if po != post:
                continue
            if po and stp in getattr(self, "_hoisted", ()):
                add(["    je_movabs(e, JR_RAX, (UINT64)(UINTN)&g_jit_memscratch);",
                     "    je_load_d(e, JR_RAX, 4, JR_RAX, 0);"])
            else:
                add(self.load_lines(stp, "JR_RAX", pl, kinds[stp], pw.get(stp, W),
                                    rmwset, seg=seg,
                                    kindfix=self._segfix.get(stp)))
            add(self.store_lines(dtp, "JR_RAX", kinds[dtp], pw.get(dtp, W), seg=seg,
                                 kindfix=self._segfix.get(dtp)))
            used.add(stp); used.add(dtp)
        for (dtp, _val, po) in pl.constwrites:
            if po != post:
                continue
            add(self.store_lines(dtp, "JR_RAX", kinds[dtp], pw.get(dtp, W), seg=seg,
                                 kindfix=self._segfix.get(dtp)))
            used.add(dtp)

    def emit_body_stk_res(self, op, pl, kinds, W, pw):
        """★★R7 — 스택 이동의 잔류 렌더 (push · pop · retn · callind).

        규약: 값은 언제나 **RSI** 로 드나든다.  STK 겹(코드 구멍 recipe 3/4)은 해결자가
        `flush-8 → call → bail → reload-8` 로 감싸고, PUSH 는 RSI 의 값을, POP 은 RSI 로 값을
        준다.  집(자리표시자 R12)·[rsi](RES 앞/뒤 구멍)·즉치·rip 은 그 앞뒤의 한 줄 이동이다.
        ★callind 의 목표는 push «앞» 에 읽어 `JIT_LET_DISP(0)` 칸에 대피한다 — `call [esp]` 가
          방금 민 반환주소를 읽으면 안 되고(§dsl-read-order), 겹이 RSI 를 깬다."""
        ind = "    "
        out = []
        pw = pw or {}
        (v_, srcp) = pl.loads[0]
        (dstp, _v2) = pl.stores[0]
        ks = kinds.get(srcp); kd = kinds.get(dstp)
        Ws = pw.get(srcp, W) or W; Wd = pw.get(dstp, W) or W
        memp = [i for i, k in kinds.items() if k == "MEM"]
        memp = memp[0] if memp else None

        def ph_of(p):                       # REG 자리의 자리표시자 (w≥2 뿐 — 스택 폭은 2·4)
            return "JR_R12"   # 자리표시자

        def load_to_rsi(p, k, Wp):
            """자리 → RSI (0 확장)."""
            if k == "REG":
                ph = ph_of(p)
                return ["%sje_mov_rr_w(e, 4, JR_RSI, %s);   /* [res] 집 → RSI */" % (ind, ph)
                        if Wp == 4 else
                        "%sje_movx_rr(e, JR_RSI, %s, 2, 4, FALSE);   /* [res] 집(16) → RSI */" % (ind, ph),
                        "%sif (!jlink_rec_reg_last(e, R, %du, %s, JLINK_RW_R, %s)) return 0;   /* [res] */"
                        % (ind, self.mat_of(p), self.PLC_OF_W[Wp], ph)]
            if k == "IMM":
                return ["%sje_mov_imm(e, JR_RSI, imms[%d]);   /* [res] 즉치 → RSI */" % (ind, self.mat_of(p))] \
                    + self.decl_imm(p, 4, ind)
            if k == "MEM":
                return self.acc_lines(0, self.mat_of(p), "JR_RSI", "FALSE",
                                      "(JIT_MEMF_LOAD | JIT_MEMF_RES)", ind, w=str(Wp)) \
                    + ["%sje_mov_rm0(e, 4, JR_RSI);   /* [res] [rsi] → RSI */" % ind if Wp == 4 else
                       "%sje_movx_rm0(e, JR_RSI, 2, 4, FALSE);   /* [res] [rsi](16) → RSI */" % ind]
            if k == "IPVAL":
                # ★다음 명령의 rip 은 절대 즉치 (DESIGN-CHAIN §2-b · Wp=2 면 소비자가 하위 16 만 쓴다 — 옛 `mov si,[rip]; add si` 도 상위는 안 봤다)
                return ["%s{ je_mov_imm(e, JR_RSI, 0u);   /* [res] 다음 명령의 rip (절대, TC 구멍) */" % ind,
                        "%s  if (!jlink_rec_tc(R, JLINK_TC_NEXT_RIP, 4u, e->len - 4u)) return 0; }" % ind]
            if k == "STK":
                return self.acc_lines(3, 0, "JR_RSI", "FALSE", "JIT_MEMF_LOAD", ind, w=str(Wp))
            if k == "SEG":
                # 선택자 한 칸 — 파일에서 RSI 로 (0 확장은 그 갈래가 낸다)
                return self.load_lines(p, "JR_RSI", pl, "SEG", 2, set(), ind=ind, seg=True,
                                       kindfix=self._segfix.get(p), res=True)
            raise DslError("스택 잔류 렌더: 원천 종류 %s" % k, op.tok)

        def store_from_rsi(p, k, Wp):
            """RSI → 자리."""
            if k == "REG":
                ph = ph_of(p)
                return ["%sje_mov_rr_w(e, %d, %s, JR_RSI);   /* [res] RSI → 집 */" % (ind, Wp, ph),
                        "%sif (!jlink_rec_reg_last(e, R, %du, %s, JLINK_RW_W, %s)) return 0;   /* [res] */"
                        % (ind, self.mat_of(p), self.PLC_OF_W[Wp], ph)]
            if k == "MEM":
                # 앞 구멍이 RSI 를 포인터로 쓴다 — 값을 R8 로 옮겨 건넌다 (느린 길이 R8~R10 을 대피한다).
                return ["%sje_mov_rr64(e, JR_R8, JR_RSI);   /* [res] 값 대피 */" % ind] \
                    + self.acc_lines(0, self.mat_of(p), "JR_RSI", "FALSE",
                                     "(JIT_MEMF_STORE | JIT_MEMF_RES)", ind, w=str(Wp)) \
                    + ["%sje_mov_m0r(e, %d, JR_R8);   /* [res] [rsi] ← 값 */" % (ind, Wp)] \
                    + self.acc_lines(1, self.mat_of(p), "0u", "FALSE",
                                     "(JIT_MEMF_STORE | JIT_MEMF_RES)", ind, w=str(Wp))
            if k == "IPVAL":
                return ([] if Wp == 4 else ["%sje_movx_rr(e, JR_RSI, JR_RSI, 2, 4, FALSE);" % ind]) \
                    + ["%sje_store(e, JR_RSI, 4, JIT_RIP_DISP);   /* [res] rip ← RSI */" % ind]
            if k == "STK":
                return self.acc_lines(4, 0, "JLINK_NO_HR", "FALSE", "JIT_MEMF_STORE", ind,
                                      from_hr="JR_RSI", w=str(Wp))
            if k == "SEG":
                return self.store_lines_seg_res(p, "JR_RSI", ind, True, self._segfix.get(p))
            raise DslError("스택 잔류 렌더: 목적지 종류 %s" % k, op.tok)

        out.append("%sjit_flush_flags(e, flags_live);   /* 겹(스택)이 호스트 플래그를 깬다 */" % ind)
        if ks == "STK" and kd in calc.FAULT_KINDS:
            # §sp-undo (calc.needs_sp_undo 와 같은 규칙) — POP 이 SP 를 올린 «뒤» 목적지가 폴트할 수 있다
            out.append("%s/* §sp-undo — 머리에서 (k, SP) 를 적는다 */" % ind)
            out += self.acc_lines(6, 0, "0u", "FALSE", "0u", ind)
        if pl.moves:
            # callind: 목표를 «먼저» 읽어 칸에 대피 → push(IPVAL) → 칸 → rip
            (mdst, msrc, _po) = pl.moves[0]
            km = kinds.get(msrc); Wm = pw.get(msrc, W) or W
            out += load_to_rsi(msrc, km, Wm)
            out.append("%sje_store_d(e, JR_RSI, 8, JR_BASE, JIT_LET_DISP(0));   /* [res] 목표 대피 (§dsl-read-order) */" % ind)
            out += load_to_rsi(srcp, ks, Ws)
            out += store_from_rsi(dstp, kd, Wd)
            out.append("%sje_load_d(e, JR_RSI, 8, JR_BASE, JIT_LET_DISP(0));   /* [res] 목표 복구 */" % ind)
            out += store_from_rsi(mdst, kinds.get(mdst), pw.get(mdst, W) or W)
            return out
        out += load_to_rsi(srcp, ks, Ws)
        out += store_from_rsi(dstp, kd, Wd)
        for (dtp, _val, _po) in pl.constwrites:          # callr: 밀고 «나서» 뛴다 (BRANCH 상수 — rip 누산 RSI)
            out += self.store_lines(dtp, "JR_RAX", kinds[dtp], pw.get(dtp, W), seg=True)
        return out

    def emit_body(self, op, pl, idxs, immp, kinds, W, rax, rcx, rmwset,
                  seg=False, pw=None, fixed=(), slot=None, rdx=None, impl=(),
                  r8=None):
        self.cur_op = op          # ★x87m 의 FOP 재료(셋째 피연산자)를 lowering 이 찾는다
        # ★못박힌 세그먼트 자리 → 그 이름 (LDS→DS …).  내림이 `VM_SEG_<이름>` 을
        #   즉치로 굽는 데 쓴다.
        # ★`emit_assigns` 도 쓰므로 self 에 둔다 (그쪽은 `op` 을 안 받는다).
        self.set_bind_ord(idxs)
        self._segfix = segfix = {i: self.seg_fixed_name(op, nm)
                                 for (nm, i, r) in self.implicit_binds(op)
                                 if r == "SEGFIX"}
        # ★★세그먼트 «적재» 는 `shl` 로 base 를 만들어 **호스트 플래그를 깬다**.
        #   그 플러시를 저장 자리에 두면 **접근보다 뒤**가 되고, 접근을 «구멍으로
        #   남기는» 렌더에서는 그때까지 플래그가 살아 있어 플러시가 한 번 더 나간다.
        #   ∴ `calc` 경로가 하는 것과 같이 **본문 맨 앞**에서 한 번 낸다.
        if any(k in ("SEG", "SEGFIX") for k in kinds.values()):
            body_pre = ["    jit_flush_flags(e, flags_live);"
                        "   /* 세그먼트 적재가 호스트 플래그를 깬다 */"]
        else:
            body_pre = []
        # ★★잔류로 «렌더된» 사본은 집이 산 채로 들어온다 (DESIGN-RESIDENCY §12 «진입»).  굽기 판의 `e` 에
        #   세워 두면 겹 자리의 flush-8(`if (e->homes_live) …`)이 상수로 접힌다.  원본 렌더로
        #   떨어진 특수화(`_res_on` 거짓)는 RAX 를 스크래치로 쓰므로 세우지 않는다.
        if self._res_on and seg:
            body_pre.append("    e->homes_live = 1u;   /* [res] 진입 — 집이 산다 */")
        if getattr(self, "_res_wrap_l2", False):
            body_pre.append("    e->homes_live = 1u;   /* [res-wrap] 진입 — 집이 산다 */")
            body_pre.append("    je_flush_homes(e);   /* [res-wrap] 원본 본문 앞 — 집 → 파일 (본문은 파일이 정본) */")
        # ── ★§dsl-read-order — 「자리 선언 순서가 계약이다 — 원천을 «먼저» 읽는다」
        #
        # `post` 는 **쓰기** 순서를 지키려고 있다 (Plan 주석: 「밀고 나서 뛴다」).
        # 그런데 `emit_assigns` 가 이동 하나를 «읽기+쓰기» 한 덩어리로 내는 바람에
        # 뒤 단계 이동의 **읽기까지** 앞 단계의 부수효과 뒤로 끌려갔다.
        #
        # ★예: 간접 CALL 에서 push(retip) 뒤에 목표를 읽으면, 목표가 스택 위일 때
        #   (`call *(%esp)` — Watcom/DOS4GW 가 흔히 쓴다) 방금 민 리턴주소를 목표로 읽는다.
        #   폴트 경로도 어긋난다 (이미 민 뒤라 bail 후 재실행이 두 번 민다).
        # 뒤 단계 이동은 «원천을 읽는다» — 그 앞에 무엇이든 상태를 바꾸었으면
        # 읽기가 늦은 것이다.  family 의 쓰기(`stores`)가 대표적이다(callind 의 push).
        # ★`constwrites` 만 뒤에 오는 것은 무해하다 (읽을 원천이 없다 — callr 의 `br=1`).
        _late = [(d, s_, po) for (d, s_, po) in pl.moves if po]
        self._need_hoist = bool(
            _late and (pl.stores or pl.compute is not None
                       or any(not po for (_d, _s, po) in pl.moves)
                       or any(not po for (_d, _v, po) in pl.constwrites)))
        self._hoisted = set()
        used = set()
        body = list(body_pre)
        pw = pw or {}
        slot = slot or {}
        # ★★R7 — 스택 이동의 잔류 몸 (push/pop/retn/callind): 전용 렌더.
        if self._res_on and getattr(self, "_res_stk", None):
            for ln in body_pre:
                self.w(ln)
            for ln in self.emit_body_stk_res(op, pl, kinds, W, pw):
                self.w(ln)
            self.w("    return jlink_rec_end(e, R);")
            return
        # ★R7 — XCHG r,m 의 잔류 몸: 앞 구멍(RMW) → xchg [rsi],집 → 뒤 구멍.
        if self._res_on and getattr(self, "_res_xchg_mem", None):
            (_pr, _pm, _Wx, _ph) = self._res_xchg_mem
            body += self.acc_lines(0, self.mat_of(_pm), "JR_RSI", "FALSE",
                                   "(JIT_MEMF_LOAD | JIT_MEMF_RMW | JIT_MEMF_RES)", "    ", w=str(_Wx))
            # §mat-hole — 호스트 `xchg [rsi], 집` 한 명령 (암묵 LOCK — 드문 폼): 본문이 한 명령이라
            #   RMW 재료 구멍이 된다.
            body.append("    je_xchg_m0r(e, %d, %s);   /* [res] xchg [rsi], 집 (LOCK 암묵) */" % (_Wx, _ph))
            body.append("    if (!jlink_rec_reg_last(e, R, %du, %s, (JLINK_RW_R | JLINK_RW_W), %s)) return 0;   /* [res] */"
                        % (self.mat_of(_pr), self.PLC_OF_W[_Wx], _ph))
            body += self.acc_lines(1, self.mat_of(_pm), "0u", "FALSE",
                                   "(JIT_MEMF_STORE | JIT_MEMF_RES)", "    ", w=str(_Wx))
            for ln in body:
                self.w(ln)
            self.w("    return jlink_rec_end(e, R);")
            return
        # ★R5-c — XCHG r,r 의 잔류 몸: 호스트 `xchg` 한 명령 (두 자리 다 RW).
        if self._res_on and getattr(self, "_res_xchg", None):
            (_pa, _pb, _Wx, _pha, _phb) = self._res_xchg
            body.append("    je_xchg_rr_w(e, %d, %s, %s);   /* [res] xchg */" % (_Wx, _pha, _phb))
            body.append("    if (!jlink_rec_reg_last(e, R, %du, %s, (JLINK_RW_R | JLINK_RW_W), %s)) return 0;   /* [res] */"
                        % (self.mat_of(_pa), self.PLC_OF_W[_Wx], _pha))
            body.append("    if (!jlink_rec_reg_last(e, R, %du, %s, (JLINK_RW_R | JLINK_RW_W), %s)) return 0;   /* [res] */"
                        % (self.mat_of(_pb), self.PLC_OF_W[_Wx], _phb))
            for ln in body:
                self.w(ln)
            self.w("    return jlink_rec_end(e, R);")
            return
        # ★MEM 되쓰기는 «있어도 하나» 다 — 결과가 둘인 것은 곱뿐이고 그 둘은 암묵
        #   레지스터다.  둘 이상이 MEM 이면 게이트와 defer 판정이 갈리므로 거절한다.
        memdst = [t for t in pl.dstps if kinds[t] == "MEM"]
        if len(memdst) > 1:
            raise DslError("emitter 백엔드: MEM 되쓰기가 둘 이상인 셰이프는 안 내린다",
                           op.tok)
        dstp = memdst[0] if memdst else (pl.dstps[0] if pl.dstps else None)

        def add(lines):
            body.extend(lines)

        # ★조건부 플래그 효과(그룹 2 의 CL 카운트)는 **먼저 잔류를 비운다** —
        #   꼬리의 병합이 c->rflags 를 «읽어서» 섞으므로 그게 현재값이어야 한다.
        #   순서가 바이트이므로 자리도 계약이다.
        # ★플래그를 «블록 끝» 이 아니라 이 본문에서 커밋해야 하는 두 경우:
        #   ① 조건부(카운트가 런타임) ② 부분(회전 — 보존되는 비트가 있다).
        #   둘 다 커밋이 c->rflags 를 **읽어서 섞으므로** 잔류를 먼저 비워야 한다.
        cond = pl.compute and PRIMS[pl.compute["dsl_prim"]].get("flags_cond")
        # ★§flags-native — 호스트 명령이 게스트 효과를 그대로 내면 조건부·부분 꼬리가 없다.
        _native = (pl.compute is not None
                   and native_flags(pl.compute["dsl_prim"], pl.compute["prim"],
                                    [fl for (fl, _u, _t) in member_undefs(pl.compute["member"])],
                                    nu=self._nu)[0])
        if _native:
            cond = None
        # ★«부분 커밋» 은 보존이 있고 그것을 **마스크로** 지킬 때만이다.  `prime`
        #   전략(INC/DEC)은 보존을 호스트가 들고 오므로 커밋은 «전부» 이고, 커밋할
        #   비트가 하나도 없으면(NOT) 낼 코드 자체가 없다.
        partial = False
        clob = False
        if pl.compute is not None:
            partial = partial_commit(pl.compute["dsl_prim"], pl.compute["prim"], nu=self._nu)
            # ★플래그를 하나도 «내지» 않는데도 잔류를 비워야 하는 경우가 있다:
            #   호스트 형태가 EFLAGS 를 깨면(SAR/SHR) 잔류가 그 자리에서 죽는다.
            #   그건 emit 의 사실이라 프리미티브 표가 든다.
            clob = bool(prim_emit(pl.compute["prim"]).get("clobbers_flags"))

        # ★카테고리 게이트가 **맨 앞**이다 — 바이트를 내는 어떤 것보다도 먼저.
        #   잔류 flush 가 앞서면 카테고리가 꺼졌을 때 «부분 emit 을 남기고» 접는다.
        if seg and memdst:
            # ★렌더 판에는 카테고리 게이트가 «없다» — 접근의 인수(`memf`)로 실린다.
            pass
        elif memdst:
            body.append("    /* 되쓰기 대상의 STORE 카테고리를 «먼저» 본다 — 카테고리가")
            body.append("     * 꺼져 있으면 부분 emit 을 남기지 않고 여기서 접는다. */")
            body.append("    if (!(g_jit_memmask & JIT_MEMF_STORE)) return 0;")

        # ★★이 본문이 CALL 로 나가면 «맨 앞» 에서 이미 비웠다 (반환값이 RAX 에
        #   앉기 전에 비워야 하므로).  이유는 달라도 결과는 하나이니 두 번 안 낸다.
        _will_call = (any(kinds.get(i) == "STK" for i in kinds)
                      or (pl.compute is not None
                          and prim_emit(pl.compute["prim"]).get("form")
                              in ("callprim", "ioport")))
        # ★★잔류 비우기는 **전부 본문 맨 앞**으로 올렸다 (`emit_body` 의 위쪽 블록).
        #   이유는 `cf_in` 프라임과 같다: 이음매가 아니면 브릿지로 옮길 수 없다.
        #   그리고 순서가 «비우고 → 올린다» 여야 브릿지(merge → prime)와 맞는다.

        order = []
        # ★★**호스트 형태가 자기 피연산자를 «직접» 싣는 부류** (§dead-load).
        #
        # RCX/RDX/R8 은 IMM 을 이미 무조건 «안» 싣는다 (아래 세 줄) — 즉치는
        # 인코딩의 필드이지 값 레지스터가 아니라는 규약이 이미 서 있다.  그런데
        # 인수 0(RAX)은 그 예외가 없어 **자기가 실을 형태**까지 일반
        # 적재기가 먼저 실을 수 있다 — 그 값을 아무도 안 읽는다.
        #
        # ∴ 「이 호스트 형태는 자기 피연산자를 소유한다」를 프리미티브가 선언하면
        # (`owns_operands`) 일반 적재기가 손을 뗀다.  `clobbers_flags` 와 같은
        # 부류다 — 의미론이 아니라 **emit 의 사실**이라 표에 산다.
        _own = (pl.compute is not None
                and prim_emit(pl.compute["prim"]).get("owns_operands"))
        if rax is not None and not _own:
            order.append((rax[1], "JR_RAX"))
        if rcx is not None and kinds[rcx[1]] != "IMM" and not _own:
            order.append((rcx[1], "JR_RCX"))
        # ★MEM 자리로 «가는» 값은 RDX 에 앉는다 (쓰기 접근이 거기서 값을 받는다) — 그 적재도 여기서 나와야
        #   한다.  안 그러면 슬롯만 옮기고 **싣는 줄이 사라진다**.
        if rdx is not None and kinds[rdx[1]] != "IMM" and not _own:
            order.append((rdx[1], "JR_RDX"))
        # ★셋째 스크래치 — 규약이 셋으로 넓어졌으니 싣는 줄도 셋이어야 한다.
        #   ★슬롯만 옮기고 적재를 안 내면 «조용히» 값이 안 실린다.
        if r8 is not None and kinds[r8[1]] != "IMM" and not _own:
            order.append((r8[1], "JR_R8"))
        # ★MEM 읽기는 «맨 앞» 이어야 한다 — slow-path 헬퍼 CALL 이 RAX/RCX 를
        #   깨므로, 다른 자리를 먼저 실어 두면 그 값이 조용히 날아간다.
        #   ★개수에 매인 조건은 개수가 늘면 조용히 꺼진다 — 개수를 안 본다.
        _mem = [i for i, (p, _hr) in enumerate(order) if kinds[p] == "MEM"]
        if len(_mem) >= 2:
            # ★폴트 가능한 «읽기» 가 둘이면 재배열의 근거가 없다 — x86 ModRM 이 그 형태를 못 만든다.
            raise DslError("`%s`: 두 자원 읽기가 «둘 다» MEM — x86 에 이 인코딩이 없다" % op.name, op.tok)
        if _mem and _mem[0] != 0:
            order.insert(0, order.pop(_mem[0]))
        # ★★뒤 단계 이동의 «원천» 은 **여기서** 읽는다 — 어떤 자리 적재보다도 먼저.
        #   `post` 는 **쓰기** 순서를 지키려고 있는 것이지 읽기까지 미루라는 뜻이
        #   아니다: 자리 «선언» 순서가 계약이다.
        #   ★값이 그 뒤의 겹 호출(C 함수)을 건너야 하므로 스크래치에 스필한다 —
        #     xchg 의 MEM 스필과 같은 수단이다 (캐리-세이브 규약이 아직 없다).
        if getattr(self, "_need_hoist", False):
            for (_d, _s, _po) in pl.moves:
                if not _po:
                    continue
                add(self.load_lines(_s, "JR_RAX", pl, kinds[_s], pw.get(_s, W),
                                    rmwset, seg=seg,
                                    kindfix=self._segfix.get(_s)))
                add(["    je_movabs (e, JR_RCX, (UINT64)(UINTN)&g_jit_memscratch);",
                     "    je_store_d(e, JR_RAX, 4, JR_RCX, 0);"])
                used.add(_s); self._hoisted.add(_s)
        # ★★E1 R6-c — 쓰기 전용 MEM 자리(mov [m],r · mov [m],imm · setcc m)는 읽기가 없어
        #   적재 순서에 안 든다.  그래도 «앞 구멍»(쓰기 권한으로 변환 → RSI) 은 본문 —
        #   `mov [rsi], imm` 을 내는 IMM 적재까지 포함해 — «앞» 에 서야 한다.  여기서 낸다.
        #   STORE 카테고리가 게이트 절반이다.
        # ★setcc 는 예외 — 그 갈래가 «플래그 올리기»(`je_load_flags`, RSI 를 스크래치로 쓴다)
        #   «뒤» 에 앞 구멍을 낸다.  앞 구멍이 그 앞에 서면 올리기가 RSI(포인터)를 깬다.
        # ★R7 — 겹(callprim)의 결과가 MEM 으로 가는 몸: 앞 구멍을 여기서 내면 겹이
        #   RSI(포인터)를 깬다 → 그 갈래는 겹 «뒤» 에 앞 구멍을 낸다 (아래 callprim 결과 되쓰기).
        # ★MMX GPR 폼(`simdgi`/`simdgo`) — simd 게이트 (EM/TS → #NM · 보류 #MF → bail) 는 **어떤 적재보다도 먼저** 선다:
        #   게이트 스텁은 C 호출이라 스크래치(R8·RSI…)를 깬다 — 메모리 값을 먼저 실어 두면 사라진다.
        _simdg = (pl.compute is not None
                  and prim_emit(pl.compute["prim"]).get("inline") in ("simd_in", "simd_out"))
        if _simdg:
            add(["    jit_flush_flags(e, flags_live);   /* 게이트 스텁이 호스트 플래그를 깬다 — 먼저 파일로 */",
                 "    je_mov_imm (e, JR_RSI, 0u);               /* xmm? = MMX */",
                 "    je_u8(e, 0xBF); je_u32(e, 0u);   /* mov edi, k — 배치가 꽂는다 (§call-stub) */",
                 "    if (!jlink_rec_ksite(e, R, e->len - 4u)) return 0;",
                 "    je_call_mem_d(e, JR_BASE, JIT_CALLSTUB_DISP(JSTUB_IDX(JSTUB_JIT_HELPER_SIMD_GATE_GATE, e->homes_live)));   /* §call-stub */"])
        _memstore_after_call = (pl.compute is not None
                                and prim_emit(pl.compute["prim"]).get("form") == "callprim"
                                and self._res_memp is not None
                                and any(kinds.get(tp_) == "MEM" for (tp_, _tv_) in pl.stores))
        if self._res_on and self._res_memp is not None and pl.ccwrite is None \
                and self._res_memp not in [p_ for (p_, _h) in order] and not _memstore_after_call:
            _mp = self._res_memp
            add(self.acc_lines(0, self.mat_of(_mp), "JR_RSI", "FALSE",
                               "(JIT_MEMF_STORE | JIT_MEMF_RES)", "    ",
                               w=str(pw.get(_mp, W) or W)))
        # ★MMX GPR 폼(`simdgi`/`simdgo`) — 즉치는 «명령 바이트» 라 인라인이 그대로 낸다.  일반 적재로 실으면
        #   `mov dst, imm` 이 게이트 «앞» 에 서서, 게이트가 물러날 때(보류 #MF) 게스트 자리가 즉치로 깨진 채 남는다.
        for (p, hr) in order:
            if _simdg and kinds[p] == "IMM":
                continue
            add(self.load_lines(p, hr, pl, kinds[p], pw.get(p, W), rmwset, seg=seg,
                                kindfix=self._segfix.get(p)))
            if kinds[p] != "IMM" and not (seg and kinds[p] == "MEM"):
                used.add(p)

        # ★`defer` 는 «유도» 된다 (커밋이 무조건·전부인가 × 부분·조건부인가):  커밋이 store 뒤에 «코드로»
        #   나오는 판(부분·조건부)은 store 가 명령의 마지막 효과가 아니다 → SMC 적중
        #   시 store 안에서 bail 하면 그 커밋에 도달하지 못한다(재실행도 없다).
        #   무조건·전부인 판은 잔류로 넘기므로(=store 앞에서 publish) defer 가 없다.
        # ★`defer` 는 「store 가 명령의 **마지막 효과가 아니다**」에서 유도된다.
        #   그 「뒤에 오는 것」은 **플래그 커밋**(부분·조건부)이거나, 교차
        #   되쓰기에서는 **또 다른 store** 다 — SMC 적중 시 즉시
        #   bail 하면 메모리는 갱신되고 레지스터는 안 된 채로 끝난다.
        tail_after_memstore = False
        for n_, (tp_, _tv_) in enumerate(pl.stores):
            if kinds.get(tp_) == "MEM" and n_ + 1 < len(pl.stores):
                tail_after_memstore = True
        defer = bool(((cond or partial) or tail_after_memstore) and memdst)
        # ★★조건을 «바이트로» 굳힌다 (SETcc).  자원 읽기가 0 이고 조건은
        #   **호스트 EFLAGS 에서** 온다.  ∴ 잔류가 없으면 c->rflags 를 호스트로
        #   **올린다** — 지금까지 잔류를 만나면 언제나 비웠는데(flush), 여기는
        #   반대다.  「읽는 쪽은 싣고 쓰는 쪽은 비운다」가 그 사실이다.
        # ★`cc` 는 어디에도 안 적혀 있다 — **멤버 선언 순서**에서 왔다.  호스트가
        #   게스트와 같은 조건 코드를 가지므로 낼 것이 번호 하나뿐이다.
        if pl.ccwrite is not None:
            (ccp, cc) = pl.ccwrite
            body.append("    /* ★조건은 호스트 EFLAGS 에서 읽힌다 — 잔류가 없으면")
            body.append("     * c->rflags 를 «올린다» (비우는 게 아니다). */")
            body.append("    if (!*flags_live) je_load_flags(e, JIT_RFLAGS_DISP);")
            if kinds[ccp] == "BRANCH":
                # ★★같은 술어가 «rip 으로» 굳는다.  SETcc 가 바이트로 굳히는 그
                #   조건 번호를 그대로 쓴다 — 표가 하나다.  두 목적지와 두 폭은
                #   배치의 사실이라 인자로 온다.
                # ★«진짜 분기»: `jcc rel32` 하나.  두 rip 과 폭은 안 쓴다 — 번역 꼬리가 팔마다 rip 을
                #   쓰고 taken 팔의 자리를 rel32 에 채운다 (`JLINK_TC_BRANCH_SITE`).
                body.append("    (void)ft; (void)taken; (void)fw;")
                if not seg:
                    body.append("    je_emit_jcc_site(e, %du, &g_edge_brsite);   /* 진짜 분기 (rip 은 꼬리가) */" % cc)
                else:
                    body.append("    { UINT32 at_br_;")
                    body.append("      je_emit_jcc_site(e, %du, &at_br_);   /* 진짜 분기 (rip 은 꼬리가) */" % cc)
                    body.append("      if (!jlink_rec_tc(R, JLINK_TC_BRANCH_SITE, 4u, at_br_)) return 0; }")
                used.add(ccp)
            elif self._res_on and kinds[ccp] == "MEM" and ccp == self._res_memp:
                # ★E1 R6-c — 잔류: 앞 구멍(쓰기 변환 → RSI) 은 플래그 올리기 «뒤» 에 —
                #   올리기가 RSI 를 스크래치로 쓰고, 구멍의 브래킷이 올린 플래그를 지킨다.
                #   그다음 `setcc [rsi]` 그 자리에, 뒤 구멍이 put-if-slow.
                add(self.acc_lines(0, self.mat_of(ccp), "JR_RSI", "FALSE",
                                   "(JIT_MEMF_STORE | JIT_MEMF_RES)", "    ",
                                   w=str(pw.get(ccp, W) or W)))
                body.append("    je_setcc_m0(e, %du);   /* [res] setcc [rsi] */" % cc)
                self._res_move_done = True         # 값은 setcc 가 이미 [rsi] 에 썼다
                add(self.store_lines(ccp, "JR_RDX", kinds[ccp], pw.get(ccp, W),
                                     seg=seg, defer=defer,
                                     kindfix=segfix.get(ccp)))
            elif self._res_on and kinds[ccp] == "REG" and "DST" in self._res_ph:
                # ★E1 R5-b — 잔류: `setcc r8` 제자리 (REX 없음, 답 0~7 = 게스트 바이트).
                _phd, _dp, _Wd = self._res_ph["DST"]
                body.append("    je_setcc_r(e, %du, %s);   /* [res] */" % (cc, _phd))
                body.append("    if (!jlink_rec_reg_last(e, R, %du, JED_PLC_GPR1, JLINK_RW_W, %s)) return 0;   /* [res] */"
                            % (self.mat_of(_dp), _phd))
                used.add(ccp)
            elif kinds[ccp] in ("REG", "FIX"):
                # ★목적지가 게스트 슬롯이면 **계산과 되쓰기가 한 명령**이다 —
                #   호스트 `setcc m8` 이 그 자리에 바로 쓴다.  인식기의
                #   「계산 → 되쓰기」가 여기서 한 줄로 접힌다.
                body.append("    je_setcc_mem(e, %du, %s);"
                            % (cc, self.disp_expr(ccp, pw.get(ccp, W), seg)))
                if kinds[ccp] == "REG":
                    body += self.decl_slot(ccp, 1, "    ", True)
                used.add(ccp)
            else:
                # ★MEM 이면 0/1 을 «만들어» 두고 쓰기 접근에 넘긴다.  값을 RDX 에
                #   두는 것이 규약이라(store 가 거기서 받는다) 어댑터가 안 생긴다.
                body.append("    je_mov_imm(e, JR_RDX, 0);")
                body.append("    je_mov_imm(e, JR_RAX, 1);")
                body.append("    je_cmovcc(e, %du, JR_RDX, JR_RAX);   /* RDX = cc ? 1 : 0 */"
                            % cc)
                add(self.store_lines(ccp, "JR_RDX", kinds[ccp], pw.get(ccp, W),
                                     seg=seg, defer=defer,
                                     kindfix=segfix.get(ccp)))
                if not (seg and kinds[ccp] == "MEM"):
                    used.add(ccp)
        else:
            # ★★뒤 단계 이동의 «원천» 은 **여기서** 읽는다 — family 가 값을 RAX 에
            #   올리기 «전» 이라야 한다 (뒤로 가면 retip 이 덮인다).  이 자리가 곧
            #   DSL 의 `place` 선언 자리다.  값은 겹 호출(C 함수)을 건너야 하므로
            #   스크래치에 스필한다 — xchg 의 MEM 스필과 같은 수단이다.
            add(self.compute_lines(pl, immp, kinds, W, rax, rcx, pw, seg, r8))
            self.emit_assigns(pl, kinds, pw, W, rmwset, seg, body, used, False)
            # ★되쓰기가 «여럿» 일 수 있다 — 순서가 계약이다(아래 절반 먼저).  값이
            #   있는 호스트 레지스터는 계획이 정한 슬롯이고, 여기서 다시 고르지 않는다.
            for n_, (tp, tv) in enumerate(pl.stores):
                # ★값이 앉은 스크래치는 **계획이 정했다** — 여기서 다시 고르지 않는다.
                src_hr = "JR_RDX" if tv == "r2_" else slot.get(tv, "JR_RAX")
                # ★★MEM store 를 «건너» 살아야 할 값이 있으면 스필한다 (XCHG 의 교차).
                #   그 store 의 느린 경로가 헬퍼-CALL 을 하고, 그게 RAX 를 깬다.
                #   ★주소 레지스터로 RCX 를 쓰는 것은 그 시점에 RCX 가 죽어 있기 때문이다 (MEM 으로
                #   가는 값은 RDX 에 있다).
                spill = []
                if kinds[tp] == "MEM":
                    for (_tp2, tv2) in pl.stores[n_ + 1:]:
                        hr2 = "JR_RDX" if tv2 == "r2_" else slot.get(tv2, "JR_RAX")
                        if hr2 == "JR_RAX":
                            spill.append(hr2)
                if spill:
                    body.append("    /* ★이 store 를 «건너» 살아야 할 값이 있다 —")
                    body.append("     * 느린 경로의 헬퍼-CALL 이 RAX 를 깬다. */")
                    body.append("    je_movabs(e, JR_RCX, (UINT64)(UINTN)&g_jit_memscratch);")
                    body.append("    je_store_d(e, JR_RAX, %d, JR_RCX, 0);"
                                % pw.get(tp, W))
                add(self.store_lines(tp, src_hr, kinds[tp], pw.get(tp, W),
                                     seg=seg, defer=defer,
                                     kindfix=segfix.get(tp)))
                if spill:
                    body.append("    je_movabs(e, JR_RAX, (UINT64)(UINTN)&g_jit_memscratch);")
                    body.append("    je_load_d(e, JR_RAX, %d, JR_RAX, 0);"
                                % pw.get(tp, W))
                if not (seg and kinds[tp] == "MEM"):
                    used.add(tp)
        # ★★family 호출 «뒤» 에 온 대입 — 소스 순서를 지킨다.  CALL 이 그 자리다:
        #   밀고(위) 나서 뛴다(여기).  뒤집으면 스택 폴트에도 rip 이 이미 옮겨진다.
        self.emit_assigns(pl, kinds, pw, W, rmwset, seg, body, used, True)

        if cond or partial:
            if cond and cond != "count_nz":
                raise DslError("emitter 백엔드가 모르는 조건부 플래그 규칙 `%s`" % cond,
                               pl.compute["member"].tok)
            # ★마스크는 «보존 집합의 여집합» 이다 — 여기서 유도되지 손으로 안 적는다.
            # ★`undef` 로 «선언된» 비트는 커밋 마스크에서 뺀다 — 보존이다.
            # ★섞을 비트 = 커밋 대상 ∩ «우리가 내는 호스트 형태가 실제로 쓰는» 비트.
            #
            # ★「미정의니까 실리콘이 준 답이 정답」은 **호스트 명령이 그 비트를 쓸
            #   때만** 참이다.  시프트는 참이다(호스트 SHL 이 OF·AF 를 쓴다) — 그래서
            #   정본 핸들러도 no-undefined 모드에서 같은 값을 계산한다.  BT 계열은
            #   거짓이다: 호스트 BT 도 OF/SF/AF/PF 를 «안 쓴다».  그 비트를 섞으면
            #   JIT 자신의 잔재가 게스트 플래그가 된다 (정본 ih_bt_family 는 CF 만 쓴다).
            #   ∴ 프리미티브가 `hostf` 로 «호스트가 쓰는 비트» 를 밝힌다 (기본 = 전부).
            _pe = prim_emit(pl.compute["dsl_prim"])
            _hf = _pe.get("hostf")
            _cm = commit_mask(pl.compute["dsl_prim"], self._nu)
            mx = mask_expr(_cm & set(_hf) if _hf is not None else _cm)
            # ★이 형태가 플래그를 «직접» 썼으면 호스트 플래그에서 다시 섞지 않는다 —
            #   방금 쓴 것을 덮는다 (SAHF: 값이 자리에서 왔다).
            if _pe.get("skip_commit"):
                mx = None
            if cond:
                body.append("    /* ★조건부 커밋 — x86 은 카운트가 0 이면 플래그를 «안")
                body.append("     * 바꾼다».  호스트 플래그를 먼저 붙잡고(다음 명령이")
                body.append("     * 깨기 전에), 카운트를 물어, 0 이 아닐 때만 %s 를"
                            % mx)
                body.append("     * c->rflags 에 섞는다. */")
                # ★붙잡는 임시는 RSI (P2 — RDX 는 게스트 EDX 의 집, `shl edx, cl` 이면 결과가 거기 있다).
                body.append("    je_u8(e, 0x9C); je_u8(e, 0x5E);   /* pushfq ; pop rsi */")
                # ★플래그를 «먼저» 붙잡고 그다음 카운트를 다시 싣는다 — 재적재는
                #   mov 라 플래그를 안 건드리지만 순서가 바이트다.
                if rcx is not None and kinds[rcx[1]] == "REG" and memdst:
                    body.append("    /* MEM store 의 헬퍼 CALL 이 RCX(=카운트)를 깼다 → 다시 싣는다 */")
                    body += self.load_lines(rcx[1], "JR_RCX", pl, "REG",
                                            pw.get(rcx[1], W), rmwset, seg=seg)
                body.append("    je_test_ri(e, 1, JR_RCX, 0x1Fu);")
                body.append("    { UINT32 skip_ = je_jcc_fwd(e, 0x4);   /* JZ → 불변 */")
                body.append("      je_flags_merge_reg(e, JIT_RFLAGS_DISP, JR_RSI, %s);"
                            % mx)
                body.append("      je_patch_fwd(e, skip_); }")
            elif mx is None:
                pass          # ★이 형태가 직접 썼다 — 위에서 이미 낸다
            else:
                body.append("    /* ★부분 커밋 — 이 연산자는 %s 만 낸다.  나머지는"
                            % mx)
                body.append("     * **보존**되므로(미정의가 아니다) c->rflags 의 그 비트를")
                body.append("     * 살려 두고 마스크한 것만 섞는다. */")
                if mx is not None:
                    body.append("    je_flags_merge_mask(e, JIT_RFLAGS_DISP, %s);" % mx)

        # ★★플래그 «직접 쓰기» 의 바이트 (CLC/STC/CMC/CLD/STD).  자리도 계산도 없는 proc 의 유일한
        #   산출물이다.  우변이 셋으로 못박혀 있으므로(`0` · `1` · `~FLAG.x`) 낼
        #   호스트 형태도 셋이고, 그 셋이 정확히 AND · OR · XOR 이다 —
        #   **언어의 축과 emit 의 축이 여기서 겹친다.**
        #   ★폭 4 는 proc 의 축이 아니라 **rflags 슬롯의 폭**이다 (이 proc 에 폭 축이
        #   없다).  자원의 폭이지 명령의 폭이 아니라서 상수로 선다.
        _cf_only = bool(pl.flagwrites) and all(fl == "CF" and (kind != "toggle" or src == "CF")
                                               for (fl, kind, src) in pl.flagwrites)
        _sys_only = bool(pl.flagwrites) and all(fl not in ARITH_FLAGS and (kind != "toggle" or src not in ARITH_FLAGS)
                                                for (fl, kind, src) in pl.flagwrites)
        if pl.flagwrites and seg and _cf_only:
            # ★§flags-resident 규칙 2 — 게스트 CF 대입은 호스트 EFLAGS 에 곧바로 (`clc`·`stc`·`cmc`).
            #   나머지 산술 비트는 호스트에 있어야 하므로 죽어 있으면 먼저 올린다 → 잔류 LIVE 로 끝난다.
            body.append("    if (!*flags_live) je_load_flags(e, JIT_RFLAGS_DISP);")
            for (fl, kind, src) in pl.flagwrites:
                body.append("    %s(e);   /* FLAG.CF %s — 호스트에서 (규칙 2) */"
                            % ({"clear": "je_clc", "set": "je_stc"}.get(kind, "je_cmc"),
                               {"clear": "= 0", "set": "= 1"}.get(kind, "= ~FLAG.CF")))
            body.append("    *flags_live = 1;")
        elif pl.flagwrites:
            # ★R7 — 잔류 몸은 RAX(EAX 의 집)를 못 쓴다: 스크래치 RSI.
            _fr = "JR_RSI" if (self.res and seg) else "JR_RAX"
            # ★시스템 비트만 쓰면 파일이 그 비트의 집이다 — 산술 비트가 호스트에 살아 있어도 된다
            #   (`calc.SYSFLAG_TAG`: 뒤의 flush 판정이 이 RMW 를 괄호로 감쌀 수 있다).
            _tag = ("   /* %s */" % calc.SYSFLAG_TAG) if (seg and _sys_only) else ""
            body.append("    je_load(e, %s, 4, JIT_RFLAGS_DISP);%s" % (_fr, _tag))
            for (fl, kind, src) in pl.flagwrites:
                bit = FLAG_BIT[src if kind == "toggle" else fl]
                if kind == "clear":
                    body.append("    je_alu_ri(e, JALU_AND, 4, %s, ~0x%Xu);"
                                "   /* FLAG.%s = 0 */" % (_fr, bit, fl))
                elif kind == "set":
                    body.append("    je_alu_ri(e, JALU_OR,  4, %s, 0x%Xu);"
                                "    /* FLAG.%s = 1 */" % (_fr, bit, fl))
                else:
                    body.append("    je_alu_ri(e, JALU_XOR, 4, %s, 0x%Xu);"
                                "   /* FLAG.%s = ~FLAG.%s */" % (_fr, bit, fl, src))
            body.append("    je_store(e, %s, 4, JIT_RFLAGS_DISP);%s" % (_fr, _tag))

        if defer:
            # ★SMC 지연 bail — store 는 커밋됐고 플래그도 다 섰다.  ★`k` 는 몸이
            #   모르므로(배치 시점의 값) 렌더 판에서는 **코드 구멍**이다 —
            #   접근과 같은 통로(kind=2)를 쓴다.
            body.append("    /* ★SMC 지연 bail — store 가 이 명령의 마지막 효과가 아니다:")
            body.append("     * 플래그 커밋이 뒤에 온다.  저장도 커밋도 끝난 여기서 나간다. */")
            # ★bail 의 CMP 가 호스트 EFLAGS 를 깬다 — 잔류가 살아 있으면 먼저 비운다.
            #   ★부분·조건부 판은 본문 «앞» 에서 이미 비웠으므로 그 줄이 필요 없다;
            #   필요한 것은 교차처럼 앞에서 안 비운 판뿐이다.
            # ★★이건 「자기 바이트」이지 구멍이 아니다 — 구멍이 되는 것은 `k` 를 쓰는 bail 뿐이다.
            # ★잔류 비우기는 «맨 앞» 으로 올렸다 (`_needflush`) — 여기서 내면
            #   몸의 **꼬리**에 붙어 이음매가 아니게 된다.
            if seg:
                body += self.acc_lines(2, 0, "0u", "FALSE", "0u")
            else:
                body.append("    je_bail_if_selfmod(e, k, (UINT64)(UINTN)&g_selfmod_hit);")

        # 안 쓰이는 인수는 특수화가 «지웠다» 는 증거다 — (void) 로 명시한다.
        voids = ([] if seg else
                 ["(void)%s;" % self.opname(i) for i in idxs if i not in used])
        if immp is not None and not any(kinds[i] == "IMM" for i in kinds):
            voids.append("(void)imm;")
        if not any(kinds[i] == "MEM" for i in kinds):
            if seg:
                voids.append("(void)R;")
            else:
                voids += ["(void)b;", "(void)memcount;", "(void)k;"]
            # ★플래그 직접 쓰기는 계산이 «없으면서» flags_live 를 쓴다 —
            #   잔류를 비워야 하므로.  「계산이 없으면 안 쓴다」가 앞 일곱의 우연이다.
            if pl.compute is None and not pl.flagwrites and pl.ccwrite is None:
                voids.append("(void)flags_live;")
        if voids:
            self.w("    " + " ".join(voids))
        # ★암묵 자리를 «지역» 으로 세운다 — 인코딩에 없으니 인수로 올 수 없고,
        #   그 변위는 **빌드 상수**다 (`lop_t acc; set_reg_lop(&acc, 0, w);`).
        for (nm, i, reg, fw) in fixed:
            if not seg:
                self.w("    lop_t %s; set_reg_lop(&%s, %d, %d);   /* %s — 암묵 자리 */"
                       % (self.fxdecl(i), self.fxdecl(i), reg, fw or W, nm))
        # ★★잔류 비우기는 **본문 맨 앞**이다.  `jit_flush_flags` 는 RAX/RCX 를
        #   스크래치로 쓰므로, 값이 이미 거기 앉은 뒤에 부르면 그 값을 깬다.
        _calls = (any(kinds.get(i) == "STK" for i in kinds)
                  or (pl.compute is not None
                      and prim_emit(pl.compute["prim"]).get("form")
                          in ("callprim", "ioport")))
        # ★★잔류를 비워야 하는 갈래는 여섯이고 «한 사실의 여섯 얼굴» 이다:
        #   CALL 로 나간다 · 조건부/부분 커밋 · 호스트 형태가 EFLAGS 를 깬다 ·
        #   플래그가 곧 산출물이다 · SMC 지연 bail 의 CMP 가 깬다(xchg) ·
        #   LAHF 가 `c->rflags` 를 읽는다.  전부 여기 «맨 앞» 에서 한 줄로 낸다 —
        #   자리마다 내면 이음매가 아니게 되어 브릿지로 옮길 수 없다.
        _needflush = bool(_will_call or cond or partial or clob or pl.flagwrites
                          or tail_after_memstore
                          or (pl.compute is not None
                              and prim_emit(pl.compute["prim"]).get("form") == "lahf"))
        if _calls or _needflush:
            self.w("    jit_flush_flags(e, flags_live);   /* 잔류를 먼저 앉힌다 */")
        # ★★CF 프라임도 **맨 앞**이다 — 앞선 접근(코드 구멍) «뒤» 에 서면 이음매가
        #   아니게 된다.
        #   ★안전하다: 앞에 서는 것은 자리 적재와 MEM 접근뿐이고 둘 다 호스트
        #     플래그를 안 건드린다 (접근은 pushfq 로 «플래그 투명» 하다).
        _cfin = (pl.compute is not None and not _native
                 and prim_emit(pl.compute["prim"]).get("cf_in"))
        if _cfin:
            self.w("    if (!*flags_live) je_load_cf(e, JIT_RFLAGS_DISP);")
        # ★★게이트를 여기서 «안» 낸다 — V86 IOPL 게이트는 PUSHF/POPF 의 규칙이지
        #   `FLAGS` 자리의 성질이 아니다.  각 몸이 `raise`/`unmodeled` 로 적는다.
        for ln in body:
            self.w(ln)
        # ── ★§dsl-read-order — 「필요하다」 대 「올렸다」 ──────────────────────
        #   자리 선언 순서가 계약이다: 뒤 단계 이동의 **원천 읽기**는 선언 자리에서
        #   나야 하고 «쓰기만» 미뤄야 한다.  둘이 어긋나면 조용히 틀린 코드다.
        if getattr(self, "_need_hoist", False):
            _srcs = {s_ for (_d, s_, po) in pl.moves if po}
            if _srcs - getattr(self, "_hoisted", set()):
                raise DslError(
                    "emitter 백엔드(§dsl-read-order): `%s` 의 뒤 단계 이동 원천을 "
                    "선언 자리로 못 올렸다 — 앞 단계가 상태를 바꾼 뒤에 읽는다"
                    % op.name, op.tok)
        # ★렌더 판은 «마지막 세그먼트를 닫고» 끝난다 — 그게 몸의 끝이다.
        if getattr(self, "_res_wrap_l2", False):
            self.w("    je_load_homes(e);   /* [res-wrap] 원본 본문 뒤 — 파일 → 집 */")
        self.w("    return %s;" % ("jlink_rec_end(e, R)" if seg else "1"))

    def x87_ptr_lines(self, xi, mem_opnd, seg, ind="    ", fop_opnd=None):
        """★★§x87-ptr — 네이티브 FP 명령 «뒤» 의 x87 포인터 (FIP/FCS/FOP · FDP/FDS).

        x87 은 FIP/FCS/FOP(+메모리 폼이면 FDP/FDS)를 「마지막 비-제어 FP 명령」의 것으로
        들고, env 저장 명령이 그것을 게스트에게 준다.  64 비트 실리콘은 마스크된 op 에서
        그것을 기록하지 않으므로 사본(`g_x87_ptrs`)을 우리가 든다 — 그 바이트는 프리미티브의
        의미론으로 몸 안에 산다.

        ★**호스트 EFLAGS 를 한 비트도 안 건드린다** — FCOMI 가 방금 쓴 플래그(`hostf`)
          와 FCMOV 가 읽는 플래그가 이 뒤에 산다.  mov·movzx·lea 만 쓴다.
        ★**명령 «뒤»** 다 — 앞이면 SIGFPE 로 안 돈 waiting op 이 사본을 덮어 #MF
          핸들러가 엉뚱한 FIP 를 본다 (§x87-silicon-trap).
        ★FOP = (op & 7) << 8 | modrm 를 즉치에서 **플래그 없이** 만든다: 같은 즉치
          구멍(2 바이트)을 `mov ax, imm16` 로 한 번 더 굽고, `movzx ecx, ah`(modrm)
          와 `lea ecx, [rax - 0xD8]`(op ≥ D8 이라 cl = op & 7) 로 바이트 둘을 낸다.
        ★FIP = 이 명령의 rip (`cur_rip`, 배치의 사실 — 절대 즉치, DESIGN-CHAIN §2-b), 16 비트 CS 면 `movzx` 로 감는다
          (정본 `x87_track_ptrs` 의 `rip & 0xFFFF`).
        ★FDP/FDS(mem-form) — 오프셋은 `lea_ea` 코드 구멍(레시피 5)이 op 뒤에서 다시
          세고(게스트 GPR 은 x87 op 이 안 건드린다 — 같은 값), 세그먼트 번호는
          값 구멍(`JLINK_ROLE_SEG`)으로 받아 `c->seg[n].selector` 를
          읽는다 (`vm_seg_t` 16 B: `lea ecx,[rcx+rcx]` 뒤 scale 8)."""
        o = []
        if self.res and seg and (mem_opnd is None or self._res_on):
            # ★R7 — 잔류 몸: 집(RAX/RCX/RDX)을 안 깬다.  RDX→R11 · RAX→RDI · RCX→RSI.  플래그 불변은 그대로
            #   (mov·movzx·lea 만).  modrm 바이트는 flag-free 로 뽑는다: edi 를 칸에 내리고 그 +1 바이트를 movzx.
            fo = xi if fop_opnd is None else fop_opnd
            fv = "imm" if fop_opnd is None else ("imms[%d]" % self.mat_of(fop_opnd) if seg else "imm2")
            o.append("%s/* ── §x87-ptr — 포인터 그림자 (op 뒤, 플래그 불변) — [res] 스크래치 RDI·R11·RSI ── */" % ind)
            o.append("%sje_movabs(e, JR_R11, JSYM_ADDR(X87_PTRS, g_x87_ptrs));" % ind)
            # ★§x87-fop-raw — 원래 두 바이트를 즉치 한 번에 (FOP 로 푸는 일은 읽는 쪽 `x87_fop_of_raw`).  REX.B 가 R11 을 짚는다.
            o.append("%sje_u8(e, 0x66); je_u8(e, 0x41); je_u8(e, 0xC7); je_u8(e, 0x43); je_u8(e, (UINT8)offsetof(x87_ptrs_t, fop_raw));"
                     "   /* mov word [r11+fop_raw], imm16 */" % ind)
            o.append("%sje_u16(e, (UINT16)%s);   /* opcode | ModRM << 8 — 값 구멍 */" % (ind, fv))
            o.append("%sif (!jlink_rec_val(e, R, JLINK_ROLE_IMM, %du, JED_PLC_NONE, 2u, 0, e->len - 2u, 0u)) return 0;" % (ind, self.mat_of(fo)))
            o.append("%sje_loadzx16(e, JR_RDI, JR_BASE, (int)offsetof(jit_cpu_t, seg)"
                     " + (int)VM_SEG_CS * (int)sizeof(vm_seg_t) + (int)offsetof(vm_seg_t, selector));" % ind)
            o.append("%sje_store_d(e, JR_RDI, 2, JR_R11, (int)offsetof(x87_ptrs_t, fcs));" % ind)
            o.append("%s{ je_mov_imm(e, JR_RDI, 0u);   /* 이 명령의 rip (절대, TC 구멍) = FIP */" % ind)
            o.append("%s  if (!jlink_rec_tc(R, JLINK_TC_CUR_RIP, 4u, e->len - 4u)) return 0; }" % ind)
            o.append("%sif (rw == 2u) je_movx_rr(e, JR_RDI, JR_RDI, 2u, 4u, FALSE);   /* 0xFFFF 감김 */" % ind)
            o.append("%sje_store_d(e, JR_RDI, 4, JR_R11, (int)offsetof(x87_ptrs_t, fip));" % ind)
            if mem_opnd is not None:
                # ★§x87m-res — FDP: EA 오프셋을 «집에서» 다시 센다 (레시피 5 의 RDI 갈래 — `lea edi,[집…]`, 플래그 중립).
                #   FDS: 세그먼트 번호(값 구멍) → c->seg[n].selector — RSI·RDI 만.
                o += self.acc_lines(5, self.mat_of(mem_opnd), "JR_RDI", "FALSE", "JIT_MEMF_LOAD", ind)
                o.append("%sje_movabs(e, JR_R11, JSYM_ADDR(X87_PTRS, g_x87_ptrs));" % ind)
                o.append("%sje_store_d(e, JR_RDI, 4, JR_R11, (int)offsetof(x87_ptrs_t, fdp));" % ind)
                o.append("%sje_mov_imm(e, JR_RSI, imms[0]);   /* 세그먼트 번호 — 값 구멍 (되검사 시드) */" % ind)
                o.append("%sif (!jlink_rec_val(e, R, JLINK_ROLE_SEG, %du, JLINK_PLC_NONE, 4u, 0, e->len - 4u, JLINK_RW_R)) return 0;"
                         % (ind, self.mat_of(mem_opnd)))
                o.append("%sje_u8(e, 0x8D); je_u8(e, 0x34); je_u8(e, 0x36);   /* lea esi, [rsi+rsi] */" % ind)
                o.append("%sje_rex_x(e, 4u, JR_RDI, JR_RSI, JR_BASE); je_u8(e, 0x0F); je_u8(e, 0xB7);" % ind)
                o.append("%sje_mem(e, JR_RDI, JR_BASE, JR_RSI, 3u, (int)offsetof(jit_cpu_t, seg) + (int)offsetof(vm_seg_t, selector), 0);"
                         "   /* movzx edi, word [base + rsi*8 + disp] */" % ind)
                o.append("%sje_store_d(e, JR_RDI, 2, JR_R11, (int)offsetof(x87_ptrs_t, fds));" % ind)
            return o
        o.append("%s/* ── §x87-ptr — 포인터 그림자 (op 뒤, 플래그 불변) ── */" % ind)
        o.append("%sje_movabs(e, JR_RDX, JSYM_ADDR(X87_PTRS, g_x87_ptrs));" % ind)
        # FOP — reg-form 은 게스트 두 바이트 그 즉치, mem-form 은 «원래» 두 바이트(`o2`)
        #   (o0 의 ModRM 은 [rax] 로 고쳐져 mod/rm 이 없다).
        fo = xi if fop_opnd is None else fop_opnd
        fv = "imm" if fop_opnd is None else ("imms[%d]" % self.mat_of(fop_opnd) if seg else "imm2")
        # ★§x87-fop-raw — 원래 두 바이트를 즉치 한 번에 (FOP 로 푸는 일은 읽는 쪽).
        o.append("%sje_u8(e, 0x66); je_u8(e, 0xC7); je_u8(e, 0x42); je_u8(e, (UINT8)offsetof(x87_ptrs_t, fop_raw));"
                 "   /* mov word [rdx+fop_raw], imm16 */" % ind)
        o.append("%sje_u16(e, (UINT16)%s);   /* opcode | ModRM << 8 */" % (ind, fv))
        if seg:
            o += self.decl_imm(fo, 2, ind)
        # FCS
        o.append("%sje_loadzx16(e, JR_RAX, JR_BASE, (int)offsetof(jit_cpu_t, seg)"
                 " + (int)VM_SEG_CS * (int)sizeof(vm_seg_t) + (int)offsetof(vm_seg_t, selector));" % ind)
        o.append("%sje_store_d(e, JR_RAX, 2, JR_RDX, (int)offsetof(x87_ptrs_t, fcs));" % ind)
        # FIP
        if seg:
            o.append("%s{ je_mov_imm(e, JR_RAX, 0u);   /* 이 명령의 rip (절대, TC 구멍) = FIP */" % ind)
            o.append("%s  if (!jlink_rec_tc(R, JLINK_TC_CUR_RIP, 4u, e->len - 4u)) return 0; }" % ind)
        else:
            o.append("%sje_mov_imm(e, JR_RAX, cur_rip);   /* 이 명령의 rip (절대) */" % ind)
        o.append("%sif (rw == 2u) je_movx_rr(e, JR_RAX, JR_RAX, 2u, 4u, FALSE);   /* 0xFFFF 감김 */" % ind)
        o.append("%sje_store_d(e, JR_RAX, 4, JR_RDX, (int)offsetof(x87_ptrs_t, fip));" % ind)
        if mem_opnd is not None:
            # FDP — EA 오프셋을 op 뒤에서 다시 센다 (플래그를 깨지만 x87m 은 잔류가 죽어 있다)
            o += self.acc_lines(5, self.mat_of(mem_opnd), "JR_RAX", "FALSE", "JIT_MEMF_LOAD", ind)
            o.append("%sje_movabs(e, JR_RDX, JSYM_ADDR(X87_PTRS, g_x87_ptrs));   /* 구멍이 RDX 를 썼을 수 있다 */" % ind)
            o.append("%sje_store_d(e, JR_RAX, 4, JR_RDX, (int)offsetof(x87_ptrs_t, fdp));" % ind)
            # FDS — 세그먼트 번호(값 구멍) → c->seg[n].selector
            # ★세그먼트 값 구멍의 자리 — `imms[0]` 칸 (`calc.py` `token_stmt` 와 같은 관용구).
            o.append("%sje_mov_imm(e, JR_RCX, imms[0]);   /* 세그먼트 번호 — 값 구멍 (되검사 시드) */" % ind)
            if seg:
                o.append("%sif (!jlink_rec_val(e, R, JLINK_ROLE_SEG, %du, JLINK_PLC_NONE, 4u, 0, e->len - 4u, JLINK_RW_R)) return 0;"
                         % (ind, self.mat_of(mem_opnd)))
            o.append("%sje_u8(e, 0x8D); je_u8(e, 0x0C); je_u8(e, 0x09);   /* lea ecx, [rcx+rcx] */" % ind)
            # ★base 를 원시 바이트로 박지 않는다 — `JR_BASE` 가 RBX→RBP 로 옮긴 P1 에서 이 줄이
            #   유일하게 남아 게스트 EBX 를 base 로 읽었다 (Win95 크래시로 발견).  인코더로 낸다.
            o.append("%sje_rex_x(e, 4u, JR_RAX, JR_RCX, JR_BASE); je_u8(e, 0x0F); je_u8(e, 0xB7);" % ind)
            o.append("%sje_mem(e, JR_RAX, JR_BASE, JR_RCX, 3u, (int)offsetof(jit_cpu_t, seg) + (int)offsetof(vm_seg_t, selector), 0);"
                     "   /* movzx eax, word [base + rcx*8 + disp] */" % ind)
            o.append("%sje_store_d(e, JR_RAX, 2, JR_RDX, (int)offsetof(x87_ptrs_t, fds));" % ind)
        return o

    def compute_lines(self, pl, immp, kinds, W, rax, rcx, pw=None, seg=False,
                      r8=None):
        c = pl.compute
        if c is None:
            return []
        pw = pw or {}
        out = []
        pe = prim_emit(c["prim"])
        # ★**프리미티브의 폭 = 첫 인수 «자리» 의 폭**.  거의 언제나 축과
        #   같지만(값 자리의 폭이 곧 축인 셰이프들), MOVZX/MOVSX 는 갈린다.
        sw = W
        a0 = next((v for (t, v) in c["args"] if t == "var"), None)
        if a0 is not None:
            p0 = next((p for (v, p) in pl.loads if v == a0), None)
            sw = pw.get(p0, W) or W
        dead = not any(v == c["result"] for (_t, v) in pl.stores)
        # ★★호스트 형태가 «이미» 목적지를 안 쓰는 부류가 있다 (BT).
        #   `sub`→`cmp` 처럼 «플래그 전용 쌍» 을 고를 필요가 없다: BT 자체가 CF 만
        #   내고 자리를 안 건드린다.  그걸 `dead_ok` 로 적는다 — 없으면 인식기가
        #   「플래그 전용 형태가 없다」로 옳게 거절한다 (그 거절 자체는 유지한다).
        if dead and pe["flag_alu"] is None and not pe.get("dead_ok"):
            raise DslError("emitter 백엔드: `%s` 의 결과가 안 쓰이는데 이 "
                           "프리미티브에는 «플래그 전용» 호스트 형태가 없다"
                           % c["prim"], c["member"].tok)
        # ★`FLAG.CF` 읽기(`cf_in`)의 프라임은 여기서 «안» 낸다 — 본문 맨 앞으로
        #   올렸다 (`emit_body`).  여기서 내면 앞선 접근(코드 구멍) 뒤에 서서
        #   이음매가 아니게 되고, 그러면 브릿지로 옮길 수 없다.
        use_test = dead and pe["flag_alu"] == "TEST"
        alu = pe["flag_alu"] if (dead and not use_test) else pe["alu"]
        rcx_is_imm = (rcx is not None and kinds[rcx[1]] == "IMM")
        def _rec(hr, rw):
            if hr not in self._res_ph:
                return []
            if hr in getattr(self, "_res_fixhr", ()):
                return []          # ★R5-c — 고정 자리의 구멍은 `_res_fixed` 가 낸다 (끝에서)
            _ph, _p, _Wp = self._res_ph[hr]
            if _ph == "MEM":
                return []          # ★R6-c — 메모리 자리엔 REG 구멍이 없다 (포인터는 앞 구멍의 것)
            return ["    if (!jlink_rec_reg_last(e, R, %du, %s, %s, %s)) return 0;   /* [res] */"
                    % (self.mat_of(_p), self.PLC_OF_W[_Wp], rw, _ph)]
        _RW = "(JLINK_RW_R | JLINK_RW_W)"
        if pe.get("form") == "unary":
            _dn = self._res_ph["JR_RAX"][0] if ("JR_RAX" in self._res_ph) else "JR_RAX"
            if _dn == "MEM":
                out.append("    %s_m0(e, %d);   /* [res] unary [rsi] */" % (pe["je"], W))
            else:
                out.append("    %s(e, %d, %s);" % (pe["je"], W, _dn))
            if "JR_RAX" in self._res_ph and _dn != "MEM":
                _ph, _p, _Wp = self._res_ph["JR_RAX"]
                out.append("    if (!jlink_rec_reg_last(e, R, %du, %s, (JLINK_RW_R | JLINK_RW_W), %s)) return 0;   /* [res] */"
                           % (self.mat_of(_p), self.PLC_OF_W[_Wp], _ph))
        elif pe.get("form") == "shift":
            # ★그룹 2 는 «카운트가 둘째 피연산자» 다 — 값 레지스터가 아니라
            #   인코딩의 imm8(또는 CL)이다.  ∴ RCX 로 «싣지» 않는다.
            _dn = self._res_ph["JR_RAX"][0] if ("JR_RAX" in self._res_ph) else "JR_RAX"
            if rcx_is_imm and _dn == "MEM":
                out.append("    je_shift_m0i(e, %du, %d, (UINT8)imm);   /* [res] shift [rsi], imm */"
                           % (pe["sub"], W))
            elif rcx_is_imm:
                out.append("    je_shift_ri(e, %du, %d, %s, (UINT8)imm);"
                           % (pe["sub"], W, _dn))
            elif _dn == "MEM":
                out.append("    je_shift_m0cl(e, %du, %d);   /* [res] shift [rsi], cl */" % (pe["sub"], W))
            else:
                # ★카운트는 «호스트 CL» 로 온다.  값 레지스터 배정이 이미 인수 1 을
                #   RCX 에 앉혔으므로 여기 추가로 옮길 것이 없다 — 그게 고정
                #   스크래치 규약이 사 주는 것이다.
                out.append("    je_shift_cl(e, %du, %d, %s);" % (pe["sub"], W, _dn))
            if "JR_RAX" in self._res_ph and _dn != "MEM":
                _ph, _p, _Wp = self._res_ph["JR_RAX"]
                out.append("    if (!jlink_rec_reg_last(e, R, %du, %s, (JLINK_RW_R | JLINK_RW_W), %s)) return 0;   /* [res] */"
                           % (self.mat_of(_p), self.PLC_OF_W[_Wp], _ph))
            if not rcx_is_imm and "JR_RCX" in self._res_ph:
                _ph, _p, _Wp = self._res_ph["JR_RCX"]
                out.append("    if (!jlink_rec_reg_implicit(R, %du, %s, JLINK_RW_R)) return 0;   /* [res] CL — 암묵 자리 */"
                           % (self.mat_of(_p), self.PLC_OF_W[_Wp]))
            if rcx_is_imm:
                out += self.decl_imm(rcx[1], 1, "    ")
        elif pe.get("form") == "bit":
            # ★비트 번호가 «즉치» 면 0F BA /sub ib, «레지스터» 면 0F A3/AB/B3/BB /r.
            #   시프트와 같은 갈림이라 같은 판정(`rcx_is_imm`)을 쓴다.
            _dn = self._res_ph["JR_RAX"][0] if ("JR_RAX" in self._res_ph) else "JR_RAX"
            _sn = self._res_ph["JR_RCX"][0] if ("JR_RCX" in self._res_ph) else "JR_RCX"
            if rcx_is_imm and _dn == "MEM":
                out.append("    je_bit_m0i(e, %du, %d, (UINT8)imm);   /* [res] bt [rsi], imm */" % (pe["sub"], W))
                out += self.decl_imm(rcx[1], 1, "    ")
            elif rcx_is_imm:
                out.append("    je_bit_ri(e, %du, %d, %s, (UINT8)imm);" % (pe["sub"], W, _dn))
                out += _rec("JR_RAX", "JLINK_RW_R" if dead else _RW)
                out += self.decl_imm(rcx[1], 1, "    ")
            else:
                out.append("    je_bit_rr(e, 0x%02Xu, %d, %s, %s);" % (pe["op2"], W, _dn, _sn))
                out += _rec("JR_RAX", "JLINK_RW_R" if dead else _RW) + _rec("JR_RCX", "JLINK_RW_R")
        elif pe.get("form") == "bitscan":
            # ★목적지(RAX)는 «입력» 이다 — 원천이 0 이면 그대로 남는다.  원천(RCX)
            #   위에서 제자리로 찾고(원천은 이 뒤로 죽는다) 0 이 아닐 때만 옮긴다.
            if self._res_on and ("JR_RCX" in self._res_ph and self._res_ph["JR_RCX"][0] == "MEM"):
                # ★R7 — 원천이 [rsi] (잔류 MEM 폼): `bsf r11, [rsi]` 로 찾고 (RSI 는 포인터라 못 쓴다) 옮긴다.
                _dn = self._res_ph["JR_RAX"][0] if ("JR_RAX" in self._res_ph) else "JR_RAX"
                out.append("    je_bscan_rm0(e, 0x%02Xu, %d, JR_R11);   /* [res] ZF ← ([rsi] == 0) · r11 = idx */"
                           % (pe["op2"], W))
                out.append("    je_cmovcc_w(e, 0x5u, %d, %s, JR_R11);      /* cmovnz dst, idx */"
                           % (W, _dn))
                out += _rec("JR_RAX", _RW)
            elif self._res_on:
                # ★잔류: 원천은 게스트 레지스터 «그 자체» 라 위에서 못 찾는다 — RSI 에 찾고 옮긴다.
                _dn = self._res_ph["JR_RAX"][0] if ("JR_RAX" in self._res_ph) else "JR_RAX"
                _sn = self._res_ph["JR_RCX"][0] if ("JR_RCX" in self._res_ph) else "JR_RCX"
                out.append("    je_bscan_rr(e, 0x%02Xu, %d, JR_RSI, %s);   /* ZF ← (src == 0) */"
                           % (pe["op2"], W, _sn))
                out += _rec("JR_RCX", "JLINK_RW_R")
                out.append("    je_cmovcc_w(e, 0x5u, %d, %s, JR_RSI);      /* cmovnz dst, idx */"
                           % (W, _dn))
                out += _rec("JR_RAX", _RW)
            else:
                out.append("    je_bscan_rr(e, 0x%02Xu, %d, JR_RCX, JR_RCX);   /* ZF ← (src == 0) */"
                           % (pe["op2"], W))
                out.append("    je_cmovcc_w(e, 0x5u, %d, JR_RAX, JR_RCX);      /* cmovnz dst, idx */"
                           % W)
        elif pe.get("form") == "x87":
            # ★★낼 것은 **게스트의 두 바이트 그대로**다 (같은 실리콘이 계산하므로 결과가 정의상 일치한다).  자리에 «싣지»
            #   않는다 — 값이 레지스터로 갈 일이 없고, 곧장 코드가 된다.
            #   자리표시자 두 바이트를 놓고 그 위를 값 구멍이 덮는다: 즉치는 x86
            #   인코딩의 마지막 필드라는 `decl_imm` 의 전제가 여기서도 참이고
            #   (몸의 «끝» 이다), 리틀엔디언이라 `op | modrm<<8` 이 곧 게스트
            #   순서로 놓인다.
            _xi = rax[1] if rax else (rcx[1] if rcx else 0)
            # ★자리표시자는 0 이 아니라 즉치 값이다 (다른 프리미티브의 `je_mov_imm` 과 같다).
            if seg:
                out.append("    if (!jlink_rec_trap(e, R, *flags_live)) return 0;   /* §x87-silicon-trap — waiting op 자리 */")
            out.append("    je_u8(e, (UINT8)imm); je_u8(e, (UINT8)(imm >> 8));"
                       "   /* 게스트 opcode|modrm */")
            out += self.decl_imm(_xi, 2, "    ")
            out += self.x87_ptr_lines(_xi, None, seg)
        elif pe.get("form") in ("x87cc", "x87cmp"):
            # ── ★★FCMOVcc · FCOMI — 두 바이트는 같고 계약만 다르다 ──────────
            #
            # ★`x87cc` — 조건이 **호스트 EFLAGS 에서** 읽힌다.  잔류가 없으면
            #   `c->rflags` 를 올린다 (`setcc` 가 같은 자리에서 하는 그것).
            # ★`x87cmp` — 명령이 호스트 산술 플래그를 **쓴다** — 잔류를 세운다.
            _xi = rax[1] if rax else (rcx[1] if rcx else 0)
            if pe["form"] == "x87cc":
                out.append("    if (!*flags_live) je_load_flags(e, JIT_RFLAGS_DISP);")
            if seg:
                out.append("    if (!jlink_rec_trap(e, R, *flags_live)) return 0;   /* §x87-silicon-trap — waiting op 자리 */")
            out.append("    je_u8(e, (UINT8)imm); je_u8(e, (UINT8)(imm >> 8));"
                       "   /* 게스트 opcode|modrm */")
            out += self.decl_imm(_xi, 2, "    ")
            out += self.x87_ptr_lines(_xi, None, seg)
            # ★`x87cmp` 의 `*flags_live = 1` 은 **여기서 안 낸다** — `hostf` 가
            #   「이 형태가 산술 여섯을 덮는다」로 이미 낸다.  손으로 또 적으면
            #   같은 사실의 둘째 사본이다.
        elif pe.get("form") == "x87m":
            # ── ★★mem-form — 「주소를 세우는 구멍」 + 「같은 두 바이트」 ──────
            #
            # 첫 인수는 reg-form 과 똑같이 값 구멍(게스트 opcode|modrm)이고, 둘째는
            # **자리**다.  그 자리에 대해 내는 것은 적재도 저장도 아니라 «호스트
            # 주소»이고, 그것이 레시피 9 다 — 게이트(PG·페이지 걸침·TLB·권한·
            # 쓰기면 SMC·워치포인트)는 정수 경로의 것 한 벌 그대로이고 마지막 한
            # 줄만 `lea` 로 갈린다.
            # ★★전송 길이와 방향을 **여기서 안 센다** — 구멍을 푸는 쪽이 그 두 바이트에
            #   정본 표를 대고 읽는다.  세면 옵코드 표의 둘째 사본이 된다.
            # ★자리는 몸에게 «재료» 다 (세그먼트·유효주소).
            if rax is None or rcx is None:
                raise DslError("x87m: 인수가 둘이어야 한다 (두 바이트 · 피연산자 자리)", None)
            _xi, _mi = rax[1], rcx[1]
            out += self.acc_lines(9, self.mat_of(_mi), "JLINK_NO_HR", "FALSE",
                                  "JIT_MEMF_LOAD")
            # ★★§mem-b — x87 mem 폼의 구멍은 «플래그를 산 채로» 돌려준다: B 판은 빠른 길이 플래그
            #   중립이고, 느린 길(과 A 판)은 구멍 «안» 에서 칸에 앉혔다가 끝에서 되올린다 (`jit_emit_x87_ptr` 의 keep).
            #   ∴ 여기서 잔류를 내리지 «않는다».
            # ★SIMD 폼(아래)은 앞에 게이트 겹이 있어 그대로 내린다 — 구멍은 x87 폼만 «keep» 이다.
            if self._res_on:
                # ★§mat-hole — 잔류 폼의 두 바이트(게스트 자리 `[rsi]` 를 읽고 쓰는 x87 명령)는 레시피 9 의 «재료» 다: 구멍이
                #   포인터 뒤에 명령을 내고(창이면 gs) 트랩 자리를 그 머리로 돌려준다.  `je_x87_m0` 가 재료 머리 표식이다.
                out.append("    if (!jlink_rec_mat_begin(e, R)) return 0;   /* §mat-hole — 재료 시작 (x87 명령) */")
                out.append("    je_x87_m0(e);   /* §mat-hole — x87 재료 머리 (창 꼴의 gs 는 구멍이 붙인다) */")
            if seg:
                out.append("    if (!jlink_rec_trap(e, R, *flags_live)) return 0;   /* §x87-silicon-trap — waiting op 자리 */")
            out.append("    je_u8(e, (UINT8)imm); je_u8(e, (UINT8)(imm >> 8));"
                       "   /* 게스트 opcode|modrm — ModRM 은 [rsi] 로 고쳐 온다 (구멍이 RSI 에 포인터) */")
            out += self.decl_imm(_xi, 2, "    ")
            if self._res_on:
                out.append("    if (!jlink_rec_mat_end(e, R, 0u)) return 0;   /* §mat-hole — 재료 끝 */")
            # ★셋째 피연산자(원래 opcode|ModRM)가 FOP 의 재료다 — 바인드 목록에서 찾는다.
            _fo = None
            for (_n_, _i_, _k_) in self.place_binds(self.cur_op):
                if _i_ not in (_xi, _mi):
                    _fo = _i_
            out += self.x87_ptr_lines(_xi, _mi, seg, fop_opnd=_fo)
            # ★§x87-stage-wb — 걸친 저장의 되쓰기 (해결자가 staging 으로 받았으면 예약이 있다; 없으면 무).
            #   op «뒤» — 실리콘이 staging 에 썼다.  x87 상주 중 C 호출은 x87 을 안 건드린다.
            # ★§mem-b — 예약이 있을 때만(느린 길이 staging 으로 받았을 때만) 부른다.  `jrcxz` 로 물어 플래그를 안 깨고,
            #   부를 때는 브래킷으로 감싼다 (RAW 겹은 판정이 없어 바일하지 않는다).  wrap 몸이라 RCX 는 집이 아니다.
            if self._res_on:
                # ★§x87m-res — 걸친 저장의 되쓰기는 코드 구멍(레시피 12 `x87_wb`)이 맡는다: 몸은 방향을 모르고(여덟 조합이
                #   같은 바이트) 구멍을 푸는 쪽은 안다 — 읽기 폼이면 0 바이트, 쓰기 폼이면 예약 검사 + 드물 때만 공용 스텁 `call`.
                out += self.acc_lines(12, 0, "JLINK_NO_HR", "FALSE", "JIT_MEMF_STORE")
            else:
                out.append("    je_movabs(e, JR_RCX, JSYM_ADDR(X87_WB_LEN, g_x87_wb_len));")
                out.append("    je_load_d(e, JR_RCX, 4, JR_RCX, 0);")
                out.append("    { UINT32 wb_ = je_jrcxz_fwd(e);   /* 예약 없음(0) → 건너뛴다 */")
                out.append("      je_eflags_save(e);")
                out.append("      je_mov_rr64(e, JR_RDI, JR_BASE);")
                out.append("      je_call_mem_d(e, JR_BASE, JIT_CALLSTUB_DISP(JSTUB_IDX(JSTUB_JIT_X87_STAGE_COMMIT_RAW, 0u)));   /* 걸친 저장 흘리기 (§call-stub RAW — wrap 몸) */")
                out.append("      je_eflags_restore(e);")
                out.append("      je_patch_fwd8(e, wb_); }")
                # ★되쓰기가 지금 블록을 덮었으면 (`jit_x87_stage_commit` 의 표식) 이 명령 끝에서 k 로 — 레시피 2 (C 가 k+1).
                out += self.acc_lines(2, 0, "0u", "FALSE", "0u")
        elif pe.get("form") in ("simd", "simdr"):
            # ── ★R3 MMX/SSE (`simd.dsl`) — x87m/x87 의 그 모양, 바이트가 셋/넷(+imm8) ──
            #   ① 게이트 겹: `jit_helper_simd_gate(c, insn)` — 3-상태 (GO / FAULT 예약 / BAIL).
            #      즉치의 값으로 접두사·op2 를 알아 MMX/SSE 를 가른다.  상주 상태에서 부르므로
            #      겹은 live 레지스터(fnstsw/stmxcsr)를 읽는다 (fpu.c).
            #   ② mem 폼: 레시피 9(호스트 주소 → RAX).  길이·방향·정렬은 해결자 표.
            #   ③ 바이트: 즉치 그대로(`0F op2 ModRM` / `pfx 0F op2 ModRM`) — ModRM 은 mem 폼에서
            #      `[rax]` 로 고쳐 온다.  imm8 폼은 한 바이트 구멍이 하나 더.
            if rax is None:
                raise DslError("simd: 첫 인수(명령 바이트)가 있어야 한다", None)
            _xi = rax[1]
            _n  = pw.get(_xi, 3) or 3                      # 즉치 폭 = 낼 바이트 수 (2·3·4)
            _mi = rcx[1] if (pe["form"] == "simd" and rcx is not None) else None
            _ii = None
            if pe.get("imm8"):
                _ii = (r8[1] if pe["form"] == "simd" else rcx[1]) if (r8 if pe["form"] == "simd" else rcx) else None
                if _ii is None:
                    raise DslError("simd_i: imm8 자리가 있어야 한다", None)
            if pe["form"] == "simd" and _mi is None:
                raise DslError("simd: 둘째 인수(피연산자 자리)가 있어야 한다", None)
            _iv = ("imms[%d]" % self.mat_of(_xi)) if seg else "imm"
            # ① 게이트 — MMX/XMM 은 «몸의 상수» 다 (프리미티브가 갈린다: `simd` / `simd_x`)
            # §call-stub — 게이트 겹은 공용 GATE 스텁 (rdi=c·판정·bail 은 스텁 몸; wrap 몸이라 e->homes_live 는 0)
            # ★게이트 스텁의 판정·되감기(`test eax,eax` · `add rsp`)가 호스트 EFLAGS 를 깬다 — 잔류(게스트 플래그)를 «먼저»
            #   파일로 내린다.  안 내리면 뒤 구멍(레시피 9)의 flush 가 깨진 값을 파일에 적는다 (smcflag movq: PF 가 섰다).
            # ★§mmx-nogate — MMX(xmm=0)는 게이트 겹이 없다: x87 와 같은 상주 계약이라 CR0.EM|TS 는 상주 구간 머리의
            #   가드(`jed_fp_bridge` → `jit_emit_fpblock_prologue`)가, 보류 #MF 는 실리콘이 낸다 (MMX 는 x87 대기 op 처럼
            #   보류 예외에서 #MF — 트랩 자리를 아래 바이트 머리에 적는다, §x87-silicon-trap).  SSE 는 MXCSR·OSFXSR 판정이 남는다.
            if pe.get("xmm"):
                out.append("    jit_flush_flags(e, flags_live);   /* 게이트 겹이 호스트 플래그를 깬다 — 먼저 파일로 */")
                out.append("    je_mov_imm (e, JR_RSI, %du);               /* xmm? */" % int(pe.get("xmm", 0)))
                out.append("    je_u8(e, 0xBF); je_u32(e, 0u);   /* mov edi, k — 배치가 꽂는다 (§call-stub) */")
                out.append("    if (!jlink_rec_ksite(e, R, e->len - 4u)) return 0;")
                out.append("    je_call_mem_d(e, JR_BASE, JIT_CALLSTUB_DISP(JSTUB_IDX(JSTUB_JIT_HELPER_SIMD_GATE_GATE, e->homes_live)));   /* §call-stub */")
            # ② 접근 (mem 폼)
            if _mi is not None:
                out += self.acc_lines(9, self.mat_of(_mi), "JLINK_NO_HR", "FALSE", "JIT_MEMF_LOAD")
                if pe.get("xmm"):
                    out.append("    *flags_live = 0;   /* 구멍 안의 flush 가 잔류를 죽인다 */")
                # ★§mmx-res — MMX 는 구멍이 keep (플래그를 산 채로 돌려준다, x87m 과 같다)
            # ③ XMM 상주 — x87 상주(XSAVE 성분 0)는 XMM 을 안 싣는다.  SSE 폼은 몸이 스스로
            #    게스트 XMM/MXCSR 을 올리고 내린다 (`jit_simd_xmm_enter/leave`, fpu.c).  사이에 C 호출이
            #    «없어야» 한다 — 호스트 주소(RAX)는 vcpu 칸에 잠깐 둔다.
            if pe.get("xmm"):
                if _mi is not None:
                    out.append("    je_store_d(e, JR_RAX, 8, JR_BASE, JIT_LET_DISP(0));   /* 호스트 주소 대피 */")
                out.append("    je_mov_rr64(e, JR_RDI, JR_BASE);")
                out.append("    je_call_mem_d(e, JR_BASE, JIT_CALLSTUB_DISP(JSTUB_IDX(JSTUB_JIT_SIMD_XMM_ENTER_RAW, 0u)));   /* §call-stub RAW */")
                if _mi is not None:
                    out.append("    je_load_d(e, JR_RAX, 8, JR_BASE, JIT_LET_DISP(0));   /* 호스트 주소 복구 */")
            # ④ 바이트
            if not pe.get("xmm") and seg:
                out.append("    if (!jlink_rec_trap(e, R, *flags_live)) return 0;   /* §x87-silicon-trap — MMX 도 보류 #MF 를 낸다 */")
            out.append("    " + " ".join("je_u8(e, (UINT8)(%s >> %d));" % (_iv, 8 * q) for q in range(_n))
                       + "   /* 게스트 바이트 그대로 */")
            out += self.decl_imm(_xi, _n, "    ")
            if _ii is not None:
                _jv = ("imms[%d]" % self.mat_of(_ii)) if seg else "imm2"
                out.append("    je_u8(e, (UINT8)%s);   /* imm8 */" % _jv)
                out += self.decl_imm(_ii, 1, "    ")
            if pe.get("xmm"):
                out.append("    je_mov_rr64(e, JR_RDI, JR_BASE);")
                out.append("    je_call_mem_d(e, JR_BASE, JIT_CALLSTUB_DISP(JSTUB_IDX(JSTUB_JIT_SIMD_XMM_LEAVE_RAW, 0u)));   /* (걸친 저장의 되쓰기도 이 안에서) §call-stub RAW */")
                out += self.acc_lines(2, 0, "0u", "FALSE", "0u")   # ★되쓰기가 지금 블록을 덮었으면 k 로 (레시피 2)
            elif _mi is not None and self._res_on:
                # ★§mmx-res — 잔류 판의 되쓰기는 코드 구멍(레시피 12): 읽기 폼 0 바이트 · 쓰기 폼은 예약 검사 + 드물 때만 스텁 (x87m 과 같다)
                out += self.acc_lines(12, 0, "JLINK_NO_HR", "FALSE", "JIT_MEMF_STORE")
            elif _mi is not None:
                # ★MMX mem 폼 — 걸친 저장의 되쓰기 (§x87-stage-wb).  MMX 는 x87 상주(성분 0)라 C 호출이 안전하다.
                # ★§mmx-nogate — 예약이 있을 때만 부른다 (x87m 비잔류 판과 같은 모양: `jrcxz` 로 물어 플래그를 안 깬다).
                out.append("    je_movabs(e, JR_RCX, JSYM_ADDR(X87_WB_LEN, g_x87_wb_len));")
                out.append("    je_load_d(e, JR_RCX, 4, JR_RCX, 0);")
                out.append("    { UINT32 wb_ = je_jrcxz_fwd(e);   /* 예약 없음(0) → 건너뛴다 */")
                out.append("      je_eflags_save(e);")
                out.append("      je_mov_rr64(e, JR_RDI, JR_BASE);")
                out.append("      je_call_mem_d(e, JR_BASE, JIT_CALLSTUB_DISP(JSTUB_IDX(JSTUB_JIT_X87_STAGE_COMMIT_RAW, 0u)));   /* 걸친 저장 흘리기 (§call-stub RAW) */")
                out.append("      je_eflags_restore(e);")
                out.append("      je_patch_fwd8(e, wb_); }")
                out += self.acc_lines(2, 0, "0u", "FALSE", "0u")   # ★되쓰기가 지금 블록을 덮었으면 k 로 (레시피 2)
        elif pe.get("form") == "x87env":
            # ── ★env 폼 넷 — 「주소를 세우는 구멍」 + 겹 ─────────────
            #
            # `x87m` 과 같은 구멍(레시피 9: 호스트 주소가 RAX)인데, 그 주소를 실리콘이
            # 아니라 **겹**에 건넨다 — 이미지 한 덩어리를 포맷에 맞춰 옮기는 규칙이
            # 정본(`fpu.c`)에 있고 몸은 부르는 자리다.  길이는 구멍을 푸는 쪽이 즉치의
            # 세째 바이트(유효 오퍼랜드 크기)로 안다 — `x87m` 의 두 바이트 표 옆 한 줄.
            # ★3-상태 꼬리는 `x87ldcw` 와 같다: 0 진행 · 1 폴트(#NM, 겹이 무장) · 2 못 냄.
            if rax is None or rcx is None:
                raise DslError("x87env: 인수가 둘이어야 한다 (즉치 · 피연산자 자리)", None)
            _xi, _mi = rax[1], rcx[1]
            out += self.acc_lines(9, self.mat_of(_mi), "JLINK_NO_HR", "FALSE",
                                  "JIT_MEMF_LOAD")
            out.append("    *flags_live = 0;   /* 구멍 안의 flush 가 잔류를 죽인다 */")
            # §call-stub — GATE 스텁: 호스트 주소는 R11 이 나른다(스텁이 rdx←r11), rdi=c·판정·bail 은 스텁 몸
            out.append("    je_mov_rr64(e, JR_R11, JR_RAX);            /* 호스트 주소 → 인자 1 (R11 → RDX) */")
            out.append("    je_mov_imm (e, JR_RSI, imm);               /* opcode|modrm|opsz<<16 */")
            out += self.decl_imm(_xi, 4, "    ")
            out.append("    je_u8(e, 0xBF); je_u32(e, 0u);   /* mov edi, k — 배치가 꽂는다 (§call-stub) */")
            out.append("    if (!jlink_rec_ksite(e, R, e->len - 4u)) return 0;")
            out.append("    je_call_mem_d(e, JR_BASE, JIT_CALLSTUB_DISP(JSTUB_IDX(JSTUB_%s_GATE, e->homes_live)));   /* §call-stub */"
                       % pe["helper"].upper())
        elif pe.get("form") == "ioport":
            # ★★정본과 «같은 순서» 다: 권한 검사(실패면 bail) → rip 전진 → 전송.
            #   ★rip 을 «맨 앞» 에 올리지 않는다 — 그 앞의 폴백 가능성이 끝난 뒤다.
            _pi = rcx[1] if rcx else (rax[1] if rax else 0)
            def _port(reg):
                if kinds.get(_pi) == "IMM":
                    return ("    je_mov_imm (e, %s, imm);   /* 코드 «안» 의 값 */\n" % reg
                            + "\n".join(self.decl_imm(_pi, 4, "    ")))
                return "\n".join(
                    ["    je_load(e, %s, 2, %s);" % (reg, self.disp_expr(_pi, 2, seg))]
                    + self.decl_slot(_pi, 2, "    ", True))
            # ★★§call-stub INOUT — 「권한 검사(bail) → rip 전진 → 전송 → rip 되돌림」 이 통째로 전용 스텁
            #   (`jit.c` JSTUB_RET_INOUT, rip 폭 2/4 가 축).  자리 = 포트(RSI) · R11D = 폭|in<<8|imm<<9 · R10D = next_rip(TC 구멍, 절대)
            #   · EDI = k · call.  정본과 «같은 순서» 는 스텁 몸이 지킨다.
            #   ★포트 값(DX 의 집)은 스텁이 flush 하기 «전» 에 읽어도 같은 값이다 — 집이 정본이고 flush 는 그것을 파일에
            #     내릴 뿐이다.  비잔류(집 죽음)면 파일에서 읽는다.
            out.append("    /* ①②③④ — 스텁 몸 (§call-stub INOUT).  자리: 포트 · 폭|플래그 · next_rip(절대) · k */")
            if kinds.get(_pi) == "IMM" or not (self.res and seg):
                out.append(_port("JR_RSI"))
            else:
                # ★★포트 = DX.  집이 살아 있으면 **집(RDX, 고정 매핑)** 에서 읽는다 — 파일은 스텁의 flush-8 «뒤» 에야 최신이다
                #   집이 죽어 있으면 파일이 정본.
                #   ★자리 구멍(SLOT)은 파일 갈래에만 — 집 갈래는 바이트가 안 변한다 (DX 고정).  둘은 굽기 시점 `if` 라 한쪽만 구워진다.
                out.append("    if (e->homes_live) { je_movx_rr(e, JR_RSI, JR_RDX, 2u, 4u, FALSE); }   /* esi = dx (집 — 고정 매핑 RDX) */")
                out.append("    else {")
                out += ["    " + l for l in _port("JR_RSI").split("\n")]
                out.append("    }")
            out.append("    je_mov_imm (e, JR_R11, (UINT32)(%su%s%s));   /* 폭 | in<<8 | imm<<9 */"
                       % (W if W else 1,
                          " | 0x100u" if pe["is_in"] else "",
                          " | 0x200u" if kinds.get(_pi) == "IMM" else ""))
            if seg:
                out.append("    { je_mov_imm (e, JR_R10, 0u);   /* next_rip — TC 구멍 (절대) */")
                out.append("      if (!jlink_rec_tc(R, JLINK_TC_NEXT_RIP, 4u, e->len - 4u)) return 0; }")
                out.append("    je_u8(e, 0xBF); je_u32(e, 0u);   /* mov edi, k — 배치가 꽂는다 (ksite) */")
                out.append("    if (!jlink_rec_ksite(e, R, e->len - 4u)) return 0;")
            else:
                out.append("    je_mov_imm (e, JR_R10, next_rip);")
                out.append("    je_u8(e, 0xBF); je_u32(e, k);   /* mov edi, k */")
            out.append("    je_call_mem_d(e, JR_BASE, JIT_CALLSTUB_DISP(JSTUB_IDX(rw == 4u ? JSTUB_JIT_HELPER_INOUT_RW4 : JSTUB_JIT_HELPER_INOUT_RW2, e->homes_live)));   /* §call-stub INOUT */")
        elif (pe.get("form") == "callprim" and seg
              and pe["ret"] in ("fault", "bail", "value", "gate")
              and self.prim_abi(c, pe, pl, kinds, pw, W)[0] <= 3
              and self.prim_abi(c, pe, pl, kinds, pw, W)[1] <= 5):
            # ── ★★겹 호출을 **몸이 굽는다** ────────────────────────────────────────
            #
            # 배치 시점에 «모르는» 것은 즉치와 `k` 둘뿐이고 둘 다 구멍이 있으므로
            # (`k` 는 `ksite` 전용 값 구멍), 나머지(이동 계획·상수·꼬리 모양)는 특수화마다
            # 상수라 굽힌다.
            # ★겹 주소는 `JSYM_ADDR`.
            # ★★§call-stub (사용자 결정 A) — 잔류 몸의 겹은 «공용 스텁» 을 부른다.
            #   자리엔 인자(집이 아닌 스크래치 RSI·R11·R10·R8·R9)와 `mov edi,k` · `call [rbp+STUB]` 만 남고,
            #   flush-8 · rdi=c · RDX/RCX 규약 자리 채우기 · movabs+call · 판정 · bail 꼬리 · reload-8 은
            #   스텁 몸(`jit.c` §call-stub, 헬퍼×ret×homes 마다 한 벌)에 있다.
            #   ★RDX·RCX 는 집이라 자리에서 쓰면 flush 앞에 집을 깬다 — 그래서 R11·R10 이 나른다
            #     (`_late`; 스텁이 `mov rdx,r11 ; mov rcx,r10` 을 낸다).
            # (§call-stub — rdi=c 는 스텁 몸에.  비잔류(wrap 몸)도 같은 스텁: homes 축 0 이라 flush/reload 만 빠진다)
            # ── ★인수를 규약 자리로 — **생성 시점에 편다** ──────────────────────
            #
            # 계획(값·즉치·플래그 + 순환 해소)의 `akind`/`nabi` 는 특수화마다 **상수**라
            # 여기서 펴진다.
            # ★순서가 규약이다: ① 값 이동(목적지가 아직 원천이면 미룬다 — RCX 가
            #   둘째 스크래치이자 셋째 규약 자리다) → ② 즉치 → ③ 플래그.
            _ABI5 = ("JR_RSI", "JR_RDX", "JR_RCX", "JR_R8", "JR_R9")
            _SCR3 = ("JR_RAX", "JR_RCX", "JR_R8")
            # §call-stub — 비잔류 갈래의 이동 계획도 «나르는» 자리로 (RDX→R11 · RCX→R10).  잔류 갈래는 `_late` 가 이미 그 자리다.
            if not self._res_on:
                _ABI5 = tuple({"JR_RDX": "JR_R11", "JR_RCX": "JR_R10"}.get(r_, r_) for r_ in _ABI5)
            _nvar, _nabi, _ak, _resw = self.prim_abi(c, pe, pl, kinds, pw, W)
            _codes = [(_ak >> (6 * i)) & 0x3F for i in range(_nabi)]
            _src, _nv = [], 0
            for _cd in _codes:
                if _cd == 0:
                    _src.append(_SCR3[_nv]); _nv += 1
                else:
                    _src.append(None)
            _pend = [i for i, v in enumerate(_src) if v is not None]
            _done = set()
            if self._res_on:
                # ── ★★R5-d — 잔류 몸: 원천이 «집/자리표시자» 다 (DESIGN-RESIDENCY §2-c) ──
                # 이동 순서를 emit 시점에 못 정한다 (자리표시자가 RCX/RDX 로 패치될 수 있다).
                # ∴ RDX·RCX 로 갈 인수는 먼저 임시(R11·RDI)에, RSI·R8·R9(집이 아니다)로 갈 인수는
                # 곧장, 마지막에 RDX·RCX 를 채운다.  폭 < 4 는 0 확장 (겹은 UINT32 를 받는다).
                # 바이트 자리표시자는 REX 없는 목적지(RSI·RDI)로만 읽는다 (DESIGN-RESIDENCY §4).
                _late = {"JR_RDX": "JR_R11", "JR_RCX": "JR_R10"}   # ★RDI 는 `c`(인자 0)라 임시로 못 쓴다
                def _mv_zx(dst_, ent_):
                    _phs, _p_, _Ws = ent_
                    _rec_ = (["    if (!jlink_rec_reg_last(e, R, %du, %s, JLINK_RW_R, %s)) return 0;   /* [res] */"
                              % (self.mat_of(_p_), self.PLC_OF_W[_Ws], _phs)]
                             if (kinds.get(_p_) == "REG" and _phs != "JR_R8") else [])
                    # ★구멍은 자리표시자를 «든 명령» 바로 뒤에 적는다 — 뒤에 mov 가 하나 더 오면 그게 «마지막 명령» 이 된다.
                    if _Ws == 4 or _phs == "JR_R8":
                        out.append("    je_mov_rr_w(e, 4, %s, %s);   /* [res] 겹 인수 */" % (dst_, _phs)); out.extend(_rec_)
                    elif _Ws == 2:
                        out.append("    je_movx_rr(e, %s, %s, 2, 4, FALSE);   /* [res] 겹 인수 (0 확장) */" % (dst_, _phs)); out.extend(_rec_)
                    elif dst_ == "JR_RSI":
                        out.append("    je_movx_rr_lo8(e, %s, %s, 4, FALSE);   /* [res] 겹 바이트 인수 */" % (dst_, _phs)); out.extend(_rec_)
                    else:
                        # ★바이트 자리표시자는 REX 없는 목적지로만 읽는다 → RSI 를 거친다.  RDI 는 `c` 라 못 쓴다.
                        #   순서가 이것을 보장한다: RSI 로 가는 인수(arg 0)를 «맨 마지막» 에 낸다.
                        out.append("    je_movx_rr_lo8(e, JR_RSI, %s, 4, FALSE);   /* [res] 겹 바이트 인수 (RSI 경유) */" % _phs); out.extend(_rec_)
                        out.append("    je_mov_rr64(e, %s, JR_RSI);" % dst_)
                _lat = []
                for _i in _pend:
                    if _src[_i] not in self._res_ph:
                        raise DslError("잔류 겹 인수의 자리를 모른다 (`%s`)" % pe["helper"], None)
                    if _ABI5[_i] in _late:
                        _mv_zx(_late[_ABI5[_i]], self._res_ph[_src[_i]]); _lat.append((_ABI5[_i], _late[_ABI5[_i]]))
                for _i in _pend:
                    if _ABI5[_i] not in _late and _ABI5[_i] != "JR_RSI":
                        _mv_zx(_ABI5[_i], self._res_ph[_src[_i]])
                for _i in _pend:
                    if _ABI5[_i] == "JR_RSI":
                        _mv_zx(_ABI5[_i], self._res_ph[_src[_i]])
                # (§call-stub — R11/R10 → RDX/RCX 의 «늦은» 이동은 스텁 안에 있다)
                _done = set(_pend)
            while len(_done) < len(_pend):
                _moved = False
                for _i in _pend:
                    if _i in _done:
                        continue
                    if any(_j not in _done and _src[_j] == _ABI5[_i]
                           for _j in _pend):
                        continue          # 목적지가 아직 «원천» 이다
                    if _src[_i] != _ABI5[_i]:
                        out.append("    je_mov_rr64(e, %s, %s);" % (_ABI5[_i], _src[_i]))
                    _done.add(_i); _moved = True
                if not _moved:
                    raise DslError("겹 인수 이동이 순환이다 (`%s`)" % pe["helper"], None)
            # ★`decl_imm` 은 **자리(param)** 를 받는다 — 변수 이름이 아니다.
            #   (`mat_of` 가 바인드 순번으로 옮긴다.)
            _immv = [p_ for (v_, p_) in pl.loads if kinds.get(p_) == "IMM"]
            # §call-stub — 잔류면 규약 자리 대신 «나르는» 자리 (RDX→R11 · RCX→R10)
            _CARRY = {"JR_RDX": "JR_R11", "JR_RCX": "JR_R10"}          # 잔류·비잔류 둘 다 — 스텁이 rdx←r11·rcx←r10 을 무조건 낸다
            _ABI5 = tuple(_CARRY.get(r_, r_) for r_ in _ABI5)
            for _i, _cd in enumerate(_codes):
                if _cd == 1 and pe.get("inline") in ("simd_in", "simd_out"):
                    continue              # ★MMX GPR 폼 — 즉치는 «명령 바이트» 다: 아래 인라인이 그대로 낸다
                if _cd == 1:
                    # ★즉치는 **실제 값을 굽고** 자리를 선언한다.
                    out.append("    je_mov_imm (e, %s, imm);" % _ABI5[_i])
                    out += self.decl_imm(_immv[0] if _immv else None, 4, "    ")
                elif _cd >= 2:            # 플래그 — c->rflags 에서 0/1 을 만든다
                    out.append("    je_load  (e, %s, 4, JIT_RFLAGS_DISP);" % _ABI5[_i])
                    if _cd > 2:
                        out.append("    je_shift_ri(e, 5u, 4, %s, %du);"
                                   % (_ABI5[_i], _cd - 2))
                    out.append("    je_alu_ri(e, JALU_AND, 4, %s, 1u);" % _ABI5[_i])
            _n = _nabi
            if pe.get("warg"):
                out.append("    je_mov_imm (e, %s, %du);   /* 폭 */" % (_ABI5[_n], W or 0))
                _n += 1
            # §call-stub — `mov edi,k`(ksite 구멍, value 는 k 가 없다) + `call [rbp+STUB(헬퍼,ret,homes)]`.
            #   ★ret 은 이름에 든다 — C 쪽 표(`jit_stubs.inc`)의 이름과 어긋나면 컴파일이 깨진다.
            #   ★비잔류(wrap 몸)도 같은 스텁 — `e->homes_live` 가 0 이라 flush/reload 없는 칸을 고른다.
            if pe.get("inline"):
                # ★★§x87-chain-pm — 겹 대신 실리콘 한 명령 (RDI = 결과 칸, 스크래치).  집·플래그를 안 건드린다.
                out.append("    je_movabs (e, JR_RDI, JSYM_ADDR(RES2, g_dsl_res2));")
                if pe["inline"] in ("simd_in", "simd_out"):
                    _sp = _immv[0] if _immv else None
                    if _sp is None:
                        raise DslError("simdg: 명령 바이트 즉치가 있어야 한다", None)
                    _sn = pw.get(_sp, 3) or 3
                    out.append("    " + " ".join("je_u8(e, (UINT8)(imm >> %d));" % (8 * q) for q in range(_sn))
                               + "   /* 게스트 바이트 그대로 — GPR 칸 = ESI */")
                    out += self.decl_imm(_sp, _sn, "    ")
                    if pe["inline"] == "simd_out":
                        out.append("    je_u8(e, 0x89); je_u8(e, 0x37);   /* mov [rdi], esi — 얼굴 칸 */")
                elif pe["inline"] == "ldcw":
                    out.append("    je_store_d(e, %s, 2, JR_RDI, 0);   /* [res2] ← 새 CW */" % _ABI5[0])
                    if seg:
                        out.append("    if (!jlink_rec_trap(e, R, *flags_live)) return 0;   /* §x87-silicon-trap — FLDCW 는 대기 명령 */")
                    out.append("    je_u8(e, 0xD9); je_u8(e, 0x2F);   /* fldcw [rdi] */")
                else:
                    out.append("    je_u8(e, 0xC7); je_u8(e, 0x07); je_u32(e, 0u);   /* mov dword [rdi], 0 */")
                    out.append("    je_u8(e, 0x%02X); je_u8(e, 0x3F);   /* %s [rdi] */"
                               % ((0xD9, "fnstcw") if pe["inline"] == "stcw" else (0xDD, "fnstsw")))
            if pe.get("inline"):
                pass
            elif pe["ret"] != "value":
                out.append("    je_u8(e, 0xBF); je_u32(e, 0u);   /* mov edi, k — 배치가 꽂는다 */")
                out.append("    if (!jlink_rec_ksite(e, R, e->len - 4u)) return 0;")
            if not pe.get("inline"):
              out.append("    je_call_mem_d(e, JR_BASE, JIT_CALLSTUB_DISP(JSTUB_IDX(JSTUB_%s_%s, e->homes_live)));   /* §call-stub */"
                       % (pe["helper"].upper(), pe["ret"].upper()))
            # ★`value` 는 꼬리가 «없다» — RAX 가 결과이고 일반 되쓰기가 받는다.
            #   거절이 없으므로 bail 자리도 `ksite` 도 안 난다.
            #   ★★early return 을 쓰면 **뒤의 잔류 처리를 건너뛴다** (`*flags_live = 0`
            #     — 「겹이 c->rflags 에 직접 썼다」).  그래서 갈래로 감싼다.
            # ── 꼬리 — ★**순서가 규약**이다 ────────────────────────────────────────
            #   ① 폴트/게이트 판정 → ② 결과 되싣기 → ③ bail 판정.
            #   ★②가 ①과 ③ «사이» 인 것이 규약이다: 되싣기가 RAX 를 덮으므로
            #     판정이 그 앞이어야 하고, bail 은 반환값을
            #     안 먹으므로 뒤여도 된다.
            def _bail_tail(pfx):
                out.append("%s{ UINT32 kat_;   /* `mov eax, imm32` 의 즉치 — ★epilogue «뒤» 에 잰다 (R7) */" % pfx)
                out.append("%s  je_epilogue(e, 0u); kat_ = e->k_at;   /* ★꼬리 길이는 집의 생사에 달렸다 — 프리미티브가 적은 자리 */" % pfx)
                out.append("%s  if (!jlink_rec_ksite(e, R, kat_)) return 0; }" % pfx)

            if True:
                pass                      # §call-stub — 판정·폴트·bail 은 스텁 안 (아래 결과 되싣기만 자리에)
            elif pe["ret"] == "fault":
                out.append("    je_u8(e, 0x84); je_u8(e, 0xC0);              /* test al, al */")
                out.append("    { UINT32 s_ok_ = je_jcc_fwd(e, 0x5);         /* jne → OK */")
                out.append("      /* ★거절 — 폴트를 세우고 bail.  rip 은 이 명령에 남는다. */")
                out.append("      je_raise_fault(e, %du, %d);" % (pe["vec"], pe["err"]))
                _bail_tail("      ")
                out.append("      je_patch_fwd(e, s_ok_); }")
            elif pe["ret"] == "gate":
                # ★**3-상태**라 `eax` 전체를 본다 — 0 이 «진행» 이다.  폴트인지 못
                #   냄인지는 겹이 이미 갈랐으므로 벡터를 다시 안 적는다.
                out.append("    je_u8(e, 0x85); je_u8(e, 0xC0);              /* test eax, eax */")
                out.append("    { UINT32 s_ok_ = je_jcc_fwd(e, 0x4);         /* je → 진행 */")
                _bail_tail("      ")
                out.append("      je_patch_fwd(e, s_ok_); }")
            # ② 결과 되싣기 — 겹의 «얼굴» 이 `g_dsl_res2` 에 둔 것을 집는다.
            #    (결과가 둘이거나, 하나인데 반환값을 거절이 먹은 경우.)
            if self._res_on:
                # ★R5-d — 결과를 RSI/RDI 에 받아 둔다 (집 되읽기가 RAX/RDX 를 덮기 전에).
                if pe.get("results", 1) > 1 or pe.get("face"):
                    out.append("    je_movabs (e, JR_RDI, JSYM_ADDR(RES2, g_dsl_res2));")
                    out.append("    je_load_d (e, JR_RSI, %du, JR_RDI, 0);   /* [res] 결과 ① */" % _resw)
                    if pe.get("results", 1) > 1:
                        out.append("    je_load_d (e, JR_RDI, %du, JR_RDI, 8);   /* [res] 결과 ② */" % _resw)
                elif pe["ret"] == "value":
                    pass                  # §call-stub — 스텁이 reload-8 «앞» 에 `mov rsi, rax` 를 냈다
            elif pe.get("results", 1) > 1 or pe.get("face"):
                out.append("    je_movabs (e, JR_RCX, JSYM_ADDR(RES2, g_dsl_res2));")
                out.append("    je_load_d (e, JR_RAX, %du, JR_RCX, 0);" % _resw)
                if pe.get("results", 1) > 1:
                    out.append("    je_load_d (e, JR_RDX, %du, JR_RCX, 8);" % _resw)
            if False and pe["ret"] == "bail":   # §call-stub — bail 은 스텁 안
                out.append("    je_u8(e, 0x84); je_u8(e, 0xC0);              /* test al, al */")
                out.append("    { UINT32 s_ok_ = je_jcc_fwd(e, 0x5);         /* jne → OK */")
                _bail_tail("      ")
                out.append("      je_patch_fwd(e, s_ok_); }")
            if self._res_on:
                # ★★겹 뒤 — 집 여덟은 스텁이 파일에서 되읽었다 (homes 축이 1 이면; 0 이면 죽은 채다 — 상태 불변).
                #   그다음 결과를 집에 쓴다 — bail 뒤라야 한다 (bail 은 스텁 안에서 블록을 버렸다).
                out.append("    /* §call-stub — reload-8 은 스텁 안 (homes_live 는 진입 때 그대로) */")
                for (_tp, _tv) in pl.stores:
                    _srcr = "JR_RDI" if _tv == "r2_" else "JR_RSI"
                    _Wt = pw.get(_tp, W) or W
                    if kinds.get(_tp) == "FIX":
                        _ix = int(self._fx_index[_tp])
                        if _Wt >= 2:
                            out.append("    je_mov_rr_w(e, %d, %s, %s);   /* [res] 결과 → 고정 자리 */" % (_Wt, self.RES_HOME[_ix], _srcr))
                        else:
                            out.append("    je_store_d(e, %s, 1, JR_BASE, JIT_LET_DISP(0));" % _srcr)
                            out.append("    je_load(e, %du, 1, (INT8)JIT_LET_DISP(0));   /* [res] 결과 → 고정 바이트 자리 */" % _ix)
                    elif kinds.get(_tp) == "REG":
                        _ent = next((e_ for k_, e_ in self._res_ph.items() if e_[1] == _tp), None)
                        if _ent is None:
                            raise DslError("잔류 겹 결과의 REG 자리에 자리표시자가 없다 (`%s`)" % pe["helper"], None)
                        _phd = _ent[0]
                        if _Wt >= 2:
                            out.append("    je_mov_rr_w(e, %d, %s, %s);   /* [res] 결과 → 집 */" % (_Wt, _phd, _srcr))
                        else:
                            out.append("    je_store_d(e, %s, 1, JR_BASE, JIT_LET_DISP(0));" % _srcr)
                            out.append("    je_load(e, %s, 1, (INT8)JIT_LET_DISP(0));   /* [res] 결과 → 집의 바이트 */" % _phd)
                        out.append("    if (!jlink_rec_reg_last(e, R, %du, %s, JLINK_RW_W, %s)) return 0;   /* [res] */"
                                   % (self.mat_of(_tp), self.PLC_OF_W[_Wt], _phd))
                    elif kinds.get(_tp) == "MEM" and _tp == self._res_memp:
                        # ★R7 — 결과 → [rsi]: 값을 R8 로 옮기고(앞 구멍이 RSI 를 포인터로 쓴다, 느린 길이 R8 을 대피)
                        #   앞 구멍 → `mov [rsi], r8` → 뒤 구멍은 일반 되쓰기(store_lines)가 낸다.
                        out.append("    je_mov_rr64(e, JR_R8, %s);   /* [res] 겹 결과 대피 */" % _srcr)
                        out += self.acc_lines(0, self.mat_of(_tp), "JR_RSI", "FALSE",
                                              "(JIT_MEMF_STORE | JIT_MEMF_RES)", "    ", w=str(_Wt))
                        out.append("    je_mov_m0r(e, %d, JR_R8);   /* [res] [rsi] ← 겹 결과 */" % _Wt)
                    else:
                        raise DslError("잔류 겹 결과의 자리 종류 %s 는 아직 안 받는다" % kinds.get(_tp), None)
                self._res_move_done = True
        elif pe.get("form") == "callprim":
            # ★★규칙을 **다시 적지 않는다** — C 겹을 부른다.
            if self._res_on:
                out.append("    if (e->homes_live) je_flush_homes(e);   /* [res] 겹 `%s` 앞 — 집 → 파일 */" % pe["helper"])
            out.append("    je_mov_rr64(e, JR_RDI, JR_BASE);")
            # ★★겹 호출 규약 — `겹(c, a1[, a2, a3], w)`.  SysV 정수 인자는
            #   RDI·RSI·RDX·RCX·R8 이고 RDI 는 `c` 다.
            #   ★인자의 «출처» 가 둘이다: 자리 읽기(고정 스크래치 RAX/RCX 에 앉아
            #     있다)와 **플래그**(`c->rflags` 에서 바로 만든다).
            _ABI = ["JR_RSI", "JR_RDX", "JR_RCX", "JR_R8", "JR_R9"]
            _args = list(c["args"]) if pe.get("synth") else []
            if len(_args) > len(_ABI):
                raise DslError("겹 호출 규약이 값 인자 %d 개를 못 나른다 (최대 %d)"
                               % (len(_args), len(_ABI)), c["member"].tok)
            # ★자리 읽기가 앉는 고정 스크래치 — 배정을 **여기서 다시 정하지
            #   않는다**.  `scratch_slots()` 가 정하고 적재도 그 답을 쓴다.
            _vars = [v_ for (t_, v_) in _args if t_ == "var"]
            _scr = scratch_slots(c["prim"], len(_vars))
            _vslot = dict(zip(_vars, _scr))
            # ★★즉치 인수는 스크래치에 **실려 있지 않다** — `order` 가 IMM 자리를
            #   일부러 안 싣는다 (ALU 형태는 imm 을 인코딩에 박으므로).  겹 호출은
            #   그 예외라 여기서 «규약 자리에 직접» 세운다.  안 그러면 배정만 있고
            #   값이 없는 레지스터를 옮겨 «쓰레기» 가 인수로 간다.
            _immv = set(v_ for (v_, p_) in pl.loads if kinds.get(p_) == "IMM")
            # ① 자리 값을 먼저 옮긴다.  ★★스크래치와 규약 자리가 **겹친다**
            #   (RCX 는 둘째 스크래치이자 셋째 규약 자리다).  그래서 순서를 고정으로
            #   두면 안 된다 — 아직 «원천» 으로 남아 있는 레지스터를 덮어쓰는 이동은
            #   미룬다.  입력이 셋인 겹(div·shld)이 정확히 이 형태다.
            if self._res_on:
                # ── ★★R5-d — 잔류 몸의 인수 나르기 (DESIGN-RESIDENCY §2-c) ──────────────
                # 원천이 «집/자리표시자» 라 이동 순서를 emit 시점에 못 정한다 (자리표시자가
                # RCX/RDX 로 패치될 수 있다).  ∴ RDX·RCX 로 갈 인수는 먼저 임시(R11·RDI)에 두고,
                # RSI·R8·R9(집이 아니다)로 갈 인수는 곧장, 마지막에 RDX·RCX 를 채운다.
                # 폭 < 4 는 0 확장해 나른다 (겹은 UINT32 를 받는다).  바이트 자리표시자는
                # REX 없는 목적지(RSI·RDI)로만 읽는다 (DESIGN-RESIDENCY §4).
                _late = {"JR_RDX": "JR_R11", "JR_RCX": "JR_R10"}   # ★RDI 는 `c`(인자 0)라 임시로 못 쓴다
                _pend = []
                def _src_of(v_):
                    # 이 인수의 값이 «지금 어디 있나» — 자리표시자/집/R8(MEM 에서 실은 것)
                    for _hr_, _ent_ in self._res_ph.items():
                        if _hr_ == "DST":
                            continue
                        if _ent_[1] == next((p_ for (vv_, p_) in pl.loads if vv_ == v_), None):
                            return _ent_
                    raise DslError("잔류 겹 인수 `%s` 의 자리를 모른다" % v_, c["member"].tok)
                def _mv_zx(dst_, ent_):
                    _phs, _p_, _Ws = ent_
                    _rec_ = (["    if (!jlink_rec_reg_last(e, R, %du, %s, JLINK_RW_R, %s)) return 0;   /* [res] */"
                              % (self.mat_of(_p_), self.PLC_OF_W[_Ws], _phs)]
                             if (kinds.get(_p_) == "REG" and _phs != "JR_R8") else [])
                    if _Ws == 4 or _phs == "JR_R8":
                        out.append("    je_mov_rr_w(e, 4, %s, %s);   /* [res] 겹 인수 */" % (dst_, _phs)); out.extend(_rec_)
                    elif _Ws == 2:
                        out.append("    je_movx_rr(e, %s, %s, 2, 4, FALSE);   /* [res] 겹 인수 (0 확장) */" % (dst_, _phs)); out.extend(_rec_)
                    elif dst_ == "JR_RSI":
                        out.append("    je_movx_rr_lo8(e, %s, %s, 4, FALSE);   /* [res] 겹 바이트 인수 */" % (dst_, _phs)); out.extend(_rec_)
                    else:
                        out.append("    je_movx_rr_lo8(e, JR_RSI, %s, 4, FALSE);   /* [res] 겹 바이트 인수 (RSI 경유) */" % _phs); out.extend(_rec_)
                        out.append("    je_mov_rr64(e, %s, JR_RSI);" % dst_)
                for n_, (t_, v_) in enumerate(_args):
                    if t_ != "var" or v_ in _immv:
                        continue
                    if _ABI[n_] in _late:
                        _mv_zx(_late[_ABI[n_]], _src_of(v_)); _pend.append((_ABI[n_], _late[_ABI[n_]]))
                for n_, (t_, v_) in enumerate(_args):
                    if t_ != "var" or v_ in _immv:
                        continue
                    if _ABI[n_] not in _late and _ABI[n_] != "JR_RSI":
                        _mv_zx(_ABI[n_], _src_of(v_))
                for n_, (t_, v_) in enumerate(_args):
                    if t_ == "var" and v_ not in _immv and _ABI[n_] == "JR_RSI":
                        _mv_zx(_ABI[n_], _src_of(v_))
                for (_d_, _s_) in _pend:
                    out.append("    je_mov_rr64(e, %s, %s);   /* [res] 겹 인수 (늦게) */" % (_d_, _s_))
                _mv = []
            else:
                _mv = [(_ABI[n_], _vslot[v_], n_ + 1)
                       for n_, (t_, v_) in enumerate(_args)
                       if t_ == "var" and v_ not in _immv and _vslot[v_] != _ABI[n_]]
            while _mv:
                _live = set(src for (_, src, _n) in _mv)
                _rdy = [m for m in _mv if m[0] not in _live]
                if not _rdy:
                    # 표 둘의 모양상 못 나오지만, «조용히» 그 사실에 기대지 않는다.
                    raise DslError("겹 호출 인자 이동이 순환한다", c["member"].tok)
                for m in _rdy:
                    out.append("    je_mov_rr64(e, %s, %s);   /* 인자 %d */" % m)
                _mv = [m for m in _mv if m not in _rdy]
            # ①' 즉치 인자 — 이동이 **다 끝난 뒤** 세운다.  규약 자리가 아직
            #   누군가의 «원천» 일 수 있어서다 (스크래치와 규약이 겹친다).
            for n_, (t_, v_) in enumerate(_args):
                if t_ == "var" and v_ in _immv:
                    out.append("    je_mov_imm (e, %s, imm);   /* 인자 %d — 즉치 */"
                               % (_ABI[n_], n_ + 1))
                    out += self.decl_imm(immp, 4, "    ")
            # ② 플래그 인자 — `c->rflags` 에서 0/1 로 만든다 (레지스터를 안 읽는다)
            for n_, (t_, v_) in enumerate(_args):
                if t_ != "FLAG":
                    continue
                bit = FLAG_BIT[v_]
                sh = bit.bit_length() - 1
                out.append("    je_load  (e, %s, 4, JIT_RFLAGS_DISP);   /* FLAG.%s */"
                           % (_ABI[n_], v_))
                if sh:
                    out.append("    je_shift_ri(e, 5u, 4, %s, %d);   /* shr */"
                               % (_ABI[n_], sh))
                out.append("    je_alu_ri(e, JALU_AND, 4, %s, 1u);" % _ABI[n_])
            # ③ 값 인자 뒤에 «상수» 인자가 붙는다 — 폭, 그다음 부호.
            #   ★자리는 **세어서** 정한다 (값 인자 수가 겹마다 다르다).
            _tail = []
            if pe.get("warg"):
                # ★폭은 «축» 이 아니라 **첫 인수 자리**가 정한다 (위 `sw`).
                #   축을 그대로 쓰면 폭 축이 없는 셰이프(BCD — 자리가 `fixed<2>`)
                #   에서 0 이 나가고, 겹이 폭 0 으로 돈다.
                _tail.append(("0" if sw is None else str(sw), "폭"))
            if pe.get("sgn") is not None:
                _tail.append(("%du" % pe["sgn"], "부호"))
            if len(_args) + len(_tail) > len(_ABI):
                raise DslError("겹 호출 규약이 인자 %d 개를 못 나른다 (최대 %d)"
                               % (len(_args) + len(_tail), len(_ABI)),
                               c["member"].tok)
            for _i, (_v, _why) in enumerate(_tail):
                out.append("    je_mov_imm (e, %s, %s);   /* %s */"
                           % (_ABI[len(_args) + _i], _v, _why))
            if pe.get("inline"):
                raise DslError("§x87-chain-pm: 바로 실행 판(`inline`)은 조각(seg) 갈래만 안다", None)
            out.append("    je_movabs  (e, JR_RAX, (UINT64)(UINTN)&%s);" % pe["helper"])
            out.append("    je_call_reg(e, JR_RAX);")
            if pe["ret"] == "fault":
                out.append("    je_u8(e, 0x84); je_u8(e, 0xC0);              /* test al, al */")
                out.append("    { UINT32 s_ok_ = je_jcc_fwd(e, 0x5);         /* jne → OK */")
                out.append("      /* ★거절 — 폴트를 세우고 bail.  rip 은 이 명령에 남는다. */")
                out.append("      je_raise_fault(e, %du, %d);" % (pe["vec"], pe["err"]))
                out.append("      je_epilogue(e, k);")
                out.append("      je_patch_fwd(e, s_ok_); }")
            _resw = self.prim_abi(c, pe, pl, kinds, pw, W)[3]
            if self._res_on:
                # ── ★★R5-d — 결과를 RSI/RDI 에 받아 두고, 집 여덟을 되읽은 «뒤» 집에 쓴다 ──
                if pe.get("results", 1) > 1:
                    out.append("    je_movabs (e, JR_RDI, (UINT64)(UINTN)&g_dsl_res2);")
                    out.append("    je_load_d (e, JR_RSI, %d, JR_RDI, 0);" % _resw)
                    out.append("    je_load_d (e, JR_RDI, %d, JR_RDI, 8);" % _resw)
                elif pe.get("face"):
                    out.append("    je_movabs (e, JR_RDI, (UINT64)(UINTN)&g_dsl_res2);")
                    out.append("    je_load_d (e, JR_RSI, %d, JR_RDI, 0);" % _resw)
                elif pe["ret"] == "value":
                    out.append("    je_mov_rr64(e, JR_RSI, JR_RAX);   /* [res] 결과 */")
            elif pe.get("results", 1) > 1:
                # ★결과 둘을 스크래치에서 되싣는다 — 계획이 정한 자리로.
                out.append("    je_movabs (e, JR_RCX, (UINT64)(UINTN)&g_dsl_res2);")
                out.append("    je_load_d (e, JR_RAX, %d, JR_RCX, 0);" % _resw)
                out.append("    je_load_d (e, JR_RDX, %d, JR_RCX, 8);" % _resw)
            elif pe.get("face"):
                # ★결과가 «하나» 인데도 얼굴을 쓰는 부류 — 거절이 반환값을 먹어
                #   결과가 out 으로 밀린 겹이다 (AAM).  같은 자리에서 되싣는다.
                out.append("    je_movabs (e, JR_RCX, (UINT64)(UINTN)&g_dsl_res2);")
                out.append("    je_load_d (e, JR_RAX, %d, JR_RCX, 0);" % _resw)
            if pe["ret"] == "bail":
                out.append("    je_u8(e, 0x84); je_u8(e, 0xC0);              /* test al, al */")
                out.append("    { UINT32 s_ok_ = je_jcc_fwd(e, 0x5);         /* jne → OK */")
                out.append("      je_epilogue(e, k);                         /* 못 냈다 → bail */")
                out.append("      je_patch_fwd(e, s_ok_); }")
            # "value" 는 RAX 에 결과가 있고 일반 기계의 되쓰기가 받는다.
            if self._res_on:
                # ★겹 뒤 — 집 여덟을 파일에서 되읽는다 (겹이 무엇을 썼든 파일이 정본).  그다음 결과를
                #   집에 쓴다 (bail 뒤라야 한다 — bail 은 블록을 버린다).  일반 되쓰기는 안 낸다.
                out.append("    je_load_homes(e);   /* [res] 겹 뒤 되읽기 — 집이 다시 산다 (R7 reload-8) */")
                for (_tp, _tv) in pl.stores:
                    _srcr = "JR_RDI" if _tv == "r2_" else "JR_RSI"
                    _Wt = pw.get(_tp, W) or W
                    if kinds.get(_tp) == "FIX":
                        _ix = int(self._fx_index[_tp])
                        if _Wt >= 2:
                            out.append("    je_mov_rr_w(e, %d, %s, %s);   /* [res] 결과 → 고정 자리 */" % (_Wt, self.RES_HOME[_ix], _srcr))
                        else:
                            out.append("    je_store_d(e, %s, 1, JR_BASE, JIT_LET_DISP(0));" % _srcr)
                            out.append("    je_load(e, %du, 1, (INT8)JIT_LET_DISP(0));   /* [res] 결과 → 고정 바이트 자리 */" % _ix)
                    elif kinds.get(_tp) == "REG":
                        _ent = next((e_ for k_, e_ in self._res_ph.items() if e_[1] == _tp), None)
                        if _ent is None:
                            raise DslError("잔류 겹 결과의 REG 자리에 자리표시자가 없다", c["member"].tok)
                        _phd = _ent[0]
                        if _Wt >= 2:
                            out.append("    je_mov_rr_w(e, %d, %s, %s);   /* [res] 결과 → 집 */" % (_Wt, _phd, _srcr))
                        else:
                            out.append("    je_store_d(e, %s, 1, JR_BASE, JIT_LET_DISP(0));" % _srcr)
                            out.append("    je_load(e, %s, 1, (INT8)JIT_LET_DISP(0));   /* [res] 결과 → 집의 바이트 */" % _phd)
                        out.append("    if (!jlink_rec_reg_last(e, R, %du, %s, JLINK_RW_W, %s)) return 0;   /* [res] */"
                                   % (self.mat_of(_tp), self.PLC_OF_W[_Wt], _phd))
                    else:
                        raise DslError("잔류 겹 결과의 자리 종류 %s 는 아직 안 받는다" % kinds.get(_tp), c["member"].tok)
                self._res_move_done = True
        elif pe.get("form") == "lahf":
            # ★AH ← (rflags & 0xD5) | 0x02.  잔류 비우기는 «맨 앞» 에서 이미 냈다
            #   (`_needflush` 의 lahf 갈래) — 여기서 내면 첫 적재 뒤에 서서
            #   이음매가 아니게 된다.
            if self._res_on and "DST" in self._res_ph:
                # ★R5-c — AH 는 집(RAX)의 위 바이트: RSI 에서 만들어 칸을 거쳐 AH 로 (REX 없는 바이트 mov).
                # ★4 바이트로 읽는다 — `je_load` 의 w=1 은 REX 를 안 내서 hr=6 이 DH 가 된다 (게스트 EDX 를 깬다).
                out.append("    je_load  (e, JR_RSI, 4, JIT_RFLAGS_DISP);   /* [res] EFLAGS 는 32 */")
                out.append("    je_alu_ri(e, JALU_AND, 4, JR_RSI, 0xD5u);")
                out.append("    je_alu_ri(e, JALU_OR,  4, JR_RSI, 0x02u);")
                out.append("    je_store_d(e, JR_RSI, 1, JR_BASE, JIT_LET_DISP(0));")
                out.append("    je_load(e, %s, 1, (INT8)JIT_LET_DISP(0));   /* [res] → AH */" % self._res_ph["DST"][0])
            else:
                out.append("    je_load  (e, JR_RAX, 1, JIT_RFLAGS_DISP);")
                out.append("    je_alu_ri(e, JALU_AND, 4, JR_RAX, 0xD5u);")
                out.append("    je_alu_ri(e, JALU_OR,  4, JR_RAX, 0x02u);")
        elif pe.get("form") == "sahf" and native_flags(c["dsl_prim"], c["prim"])[0]:
            # ★§flags-native — 잔류에서 게스트 EAX 의 집이 호스트 RAX 라 호스트 AH = 게스트 AH 다.
            #   호스트 `sahf` 한 명령이 SF·ZF·AF·PF·CF 를 세우고 OF 를 안 건드린다 = 게스트 SAHF.
            if not (self._res_on and self._res_ph.get("JR_RAX", ("",))[0] == "4u"):
                raise DslError("§flags-native: sahf — 게스트 AH 가 호스트 AH 에 없다 (잔류가 아니다).  "
                               "호스트 한 명령으로 못 내는데 판정은 네이티브다", c["member"].tok)
            out.append("    je_u8(e, 0x9E);   /* [res] sahf — 호스트 AH = 게스트 AH (§flags-native) */")
            out += _rec("JR_RAX", "JLINK_RW_R")
        elif pe.get("form") == "sahf":
            # ★rflags ← (rflags & ~0xD5) | (AH & 0xD5).  값이 **자리에서** 오므로
            #   호스트 플래그 병합(`je_flags_merge_mask`)이 아니라 «레지스터» 병합이다.
            if self._res_on and "JR_RAX" in self._res_ph:
                out.append("    je_movx_rr_lo8(e, JR_RSI, %s, 4, FALSE);   /* [res] esi ← AH */" % self._res_ph["JR_RAX"][0])
                out.append("    je_flags_merge_reg(e, JIT_RFLAGS_DISP, JR_RSI, 0xD5u);")
            else:
                out.append("    je_flags_merge_reg(e, JIT_RFLAGS_DISP, JR_RAX, 0xD5u);")
        elif pe.get("form") == "bswap":
            # ★폭 2 는 호스트 BSWAP 이 미정의다 — `rol ax,8` 이 그 일을 정확히 한다.
            _dn = self._res_ph["JR_RAX"][0] if ("JR_RAX" in self._res_ph) else "JR_RAX"
            if W == 4:
                out.append("    je_bswap32(e, %s);" % _dn)
            else:
                out.append("    je_shift_ri(e, 0u, 2, %s, 8);   /* rol ax,8 */" % _dn)
            out += _rec("JR_RAX", _RW)
        elif pe.get("form") == "dshift":
            # ★★배정이 이 형태를 «가능하게» 만든 자리다 (`pin`).  호스트
            #   `SHLD r/m, r, CL` 은 카운트를 **CL 에서** 읽으므로 셋째 인수를
            #   RCX 에 못박았고, 그래서 원천이 남은 자리(R8)로 밀린다.
            # ★ModRM 은 reg=원천 · rm=목적지다.  목적지가 MEM 이어도 우리 규약이
            #   먼저 RAX 로 싣고 되쓰므로 언제나 레지스터-직접 형태로 낸다.
            _sv = r8[0] if r8 is not None else None
            if _sv is None:
                raise DslError("dshift: 원천이 스크래치에 안 앉았다 "
                               "(배정이 바뀌었나)", c["member"].tok)
            _dn = self._res_ph["JR_RAX"][0] if ("JR_RAX" in self._res_ph) else "JR_RAX"
            _sn = self._res_ph["JR_R8"][0] if ("JR_R8" in self._res_ph) else "JR_R8"
            if rcx_is_imm and _dn == "MEM":
                # ★R7 — 목적지가 [rsi] (잔류 MEM 폼): `shld [rsi], 집, imm`
                out.append("    je_dshift_m0ri(e, 0x%02Xu, %d, %s, (UINT8)imm);   /* [res] dshift [rsi], src, imm */"
                           % (pe["op2"], W, _sn))
                out += _rec("JR_R8", "JLINK_RW_R")
                out += self.decl_imm(rcx[1], 1, "    ")
            elif rcx_is_imm:
                out.append("    je_dshift_ri(e, 0x%02Xu, %d, %s, %s, (UINT8)imm);"
                           % (pe["op2"], W, _dn, _sn))
                out += _rec("JR_RAX", _RW) + _rec("JR_R8", "JLINK_RW_R")
                out += self.decl_imm(rcx[1], 1, "    ")
            elif _dn == "MEM":
                out.append("    je_dshift_m0cl(e, 0x%02Xu, %d, %s);   /* [res] dshift [rsi], src, cl */"
                           % (pe["op2cl"], W, _sn))
                out += _rec("JR_R8", "JLINK_RW_R")
                if "JR_RCX" in self._res_ph:
                    _ph, _p, _Wp = self._res_ph["JR_RCX"]
                    out.append("    if (!jlink_rec_reg_implicit(R, %du, %s, JLINK_RW_R)) return 0;   /* [res] CL — 암묵 자리 */"
                               % (self.mat_of(_p), self.PLC_OF_W[_Wp]))
            else:
                out.append("    je_dshift_cl(e, 0x%02Xu, %d, %s, %s);"
                           % (pe["op2cl"], W, _dn, _sn))
                out += _rec("JR_RAX", _RW) + _rec("JR_R8", "JLINK_RW_R")
                if "JR_RCX" in self._res_ph:
                    _ph, _p, _Wp = self._res_ph["JR_RCX"]
                    out.append("    if (!jlink_rec_reg_implicit(R, %du, %s, JLINK_RW_R)) return 0;   /* [res] CL — 암묵 자리 */"
                               % (self.mat_of(_p), self.PLC_OF_W[_Wp]))
        elif pe.get("form") == "modeq":
            # ★필드를 읽어 «비트만» 남긴다.  플래그를 안 건드린다 — `and` 가
            #   호스트 EFLAGS 를 깨므로 잔류가 있으면 먼저 비운다.
            # ★마스크가 «폭» 도 겸한다 — 8 비트 적재(0x8A)는 상위를 그대로 두므로
            #   뒤의 AND 가 없으면 잔재가 남는다.  둘은 한 쌍이다.
            out.append("    jit_flush_flags(e, flags_live);   /* AND 가 호스트 플래그를 깬다 */")
            # ★`_d` 판이다 — 뒤쪽 필드(cpl·cr0·cr4)는 disp8 밖이고, 감기면
            #   **다른 필드**를 읽는다 (실측: cpl 이 EDX 를, cr4 가 EAX 를 읽었다).
            out.append("    je_load_d(e, JR_RAX, %d, JR_BASE, %s);"
                       % (pe["w"], pe["disp"]))
            if pe["shift"]:
                out.append("    je_shift_ri(e, 5u, 4, JR_RAX, %d);   /* shr */"
                           % pe["shift"])
            # ★마스크가 «폭 전부»(32 비트 적재)면 AND 가 항등이다 — 안 낸다 (calc 와 같다).
            if not (pe["w"] == 4 and pe["mask"] == 0xFFFFFFFF):
                out.append("    je_alu_ri(e, JALU_AND, 4, JR_RAX, %du);" % pe["mask"])
        elif pe.get("form") == "movx":
            # ★목적지 폭은 **자리가** 정한다 (`fixed<2>(0)` = AX).  여기서 다시
            #   적지 않는다 — 같은 사실의 둘째 사본이 안 생긴다.
            # ★★**읽는 폭도 자리가 정한다**.  `W`(축)는 `sx` 에서만 맞는다 — 거기서는
            #   축이 곧 읽는 폭이다.  MOVZX/MOVSX 는 **축이 쓰는 폭**이고 읽는 폭은
            #   opcode 가 정하므로 둘이 갈린다.  ∴ 「프리미티브의 폭 = 첫 인수 자리의 폭」.
            dw = pw.get(pl.stores[0][0], W) if pl.stores else W
            if self._res_on and "DST" in self._res_ph:
                _phd, _dp, _Wd = self._res_ph["DST"]
                _sn0 = self._res_ph["JR_RAX"][0] if ("JR_RAX" in self._res_ph) else "JR_RAX"
                _sg = "TRUE" if pe.get("sign", True) else "FALSE"
                if _sn0 == "MEM":
                    # ★R6-c — `movzx/movsx R?dst, [rsi]` 한 줄 (바이트 원천도 REX 함정이 없다: rm 이 메모리다)
                    out.append("    je_movx_rm0(e, %s, %d, %d, %s);   /* [res] movx dst, [rsi] */"
                               % (_phd, sw, dw, _sg))
                elif sw == 1:
                    # ★바이트 원천은 REX 가 있으면 안 되고(AH..BH) 목적지 R12+ 는 REX 가 필요하다 —
                    #   x86 에서 `movzx r12d, ah` 는 없다.  RSI 를 거친다 (2 명령).
                    out.append("    je_movx_rr_lo8(e, JR_RSI, %s, 4, %s);   /* [res] movzx esi, src8 */" % (_sn0, _sg))
                    out += _rec("JR_RAX", "JLINK_RW_R")
                    out.append("    je_mov_rr_w(e, %d, %s, JR_RSI);" % (_Wd, _phd))
                else:
                    out.append("    je_movx_rr(e, %s, %s, %d, %d, %s);" % (_phd, _sn0, sw, dw, _sg))
                    out += _rec("JR_RAX", "JLINK_RW_R")
                if "DST" not in getattr(self, "_res_fixhr", ()):
                    out.append("    if (!jlink_rec_reg_last(e, R, %du, %s, JLINK_RW_W, %s)) return 0;   /* [res] */"
                               % (self.mat_of(_dp), self.PLC_OF_W[_Wd], _phd))
            else:
                out.append("    je_movx_rr(e, JR_RAX, JR_RAX, %d, %d, %s);"
                           % (sw, dw, "TRUE" if pe.get("sign", True) else "FALSE"))
        elif pe.get("form") == "sxhi":
            # ★아래 자리의 «부호만» 위 자리에 펼친다.  호스트 형태가 폭마다 갈리는
            #   것은 x86 의 사실이다 — 폭 4 는 SAR 한 번, 폭 2 는 넓힌 뒤 밀어
            #   내린다 (16비트 SAR 로는 위 워드를 못 만든다).
            if self._res_on and "DST" in self._res_ph:
                # ★R5-c — 집에서 집으로: EAX 의 부호를 RSI 에 펴서 DST(EDX/DX)에 쓴다.
                _phd = self._res_ph["DST"][0]
                if W == 4:
                    out.append("    je_mov_rr_w(e, 4, JR_RSI, JR_RAX);   /* [res] */")
                    out.append("    je_shift_ri(e, 7u, 4, JR_RSI, 31);   /* SAR esi,31 */")
                    out.append("    je_mov_rr_w(e, 4, %s, JR_RSI);" % _phd)
                else:
                    out.append("    je_movx_rr(e, JR_RSI, JR_RAX, 2, 4, TRUE);   /* [res] movsx esi, ax */")
                    out.append("    je_shift_ri(e, 5u, 4, JR_RSI, 16);   /* shr */")
                    out.append("    je_mov_rr_w(e, 2, %s, JR_RSI);" % _phd)
            elif W == 4:
                out.append("    je_shift_ri(e, 7u, 4, JR_RAX, 31);   /* SAR eax,31 */")
            else:
                out.append("    je_movx_rr(e, JR_RAX, JR_RAX, 2, 4, TRUE);")
                out.append("    je_shr_imm(e, JR_RAX, 16);")
        elif pe.get("form") == "muldiv":
            # ★1-피연산자 곱 — 누산기와 결과가 **인코딩에 없다**.  호스트도 똑같이
            #   RDX:RAX 를 못박고 있으므로 낼 것은 `/sub` 하나뿐이다.
            _sn = self._res_ph["JR_RCX"][0] if ("JR_RCX" in self._res_ph) else "JR_RCX"
            if _sn == "MEM":
                out.append("    je_muldiv_m0(e, %du, %d);   /* [res] mul [rsi] */" % (pe["sub"], W))
            else:
                out.append("    je_muldiv(e, %du, %d, %s);" % (pe["sub"], W, _sn))
            out += _rec("JR_RCX", "JLINK_RW_R")
            pass   # (고정 자리의 구멍은 아래 공통 꼬리가 낸다 — R5-c)
        elif pe.get("form") == "hdiv":
            # ★나눗셈 — 제수는 «고정이 아닌» 유일한 적재 (divx: 셋째 = R8 슬롯 · divx8: 둘째 = RCX 슬롯).
            #   그 한 명령(ESI ← 0 확장)에 자리표시자를 쓰고 곧장 구멍을 기록한다; 뒤는 C 쪽 한 함수.
            _dh = [h_ for h_ in ("JR_RAX", "JR_RCX", "JR_R8")
                   if h_ in self._res_ph and h_ not in getattr(self, "_res_fixhr", ())]
            _dimm = None                                   # ★§bigproc — 제수가 즉치 자리 (proc 판 — 셸이 값으로 넘긴다 · parg)
            if not _dh:
                _ds = r8 if pe.get("w8") is None and r8 is not None else rcx
                for _cand in (r8, rcx):
                    if _cand is not None and kinds.get(_cand[1]) == "IMM":
                        _dimm = _cand; break
            if len(_dh) != 1 and _dimm is None:
                raise DslError("hdiv 는 고정 아닌 적재가 정확히 하나여야 한다 (%d)" % len(_dh), c["member"].tok)
            _sn = self._res_ph[_dh[0]][0] if _dh else "IMM"
            if _dimm is not None:
                out.append("    je_mov_imm(e, JR_RSI, imms[%d]);   /* §bigproc — 제수 ← 즉치 (proc 판은 값 인자 칸) */" % self.mat_of(_dimm[1]))
                out += self.decl_imm(_dimm[1], 4, "    ")
            elif _sn == "MEM":
                if W == 4:
                    out.append("    je_mov_rm0(e, 4, JR_RSI);   /* [res] 제수 ← [rsi] */")
                else:
                    out.append("    je_movx_rm0(e, JR_RSI, %d, 4, FALSE);   /* [res] 제수 ← [rsi] (0 확장) */" % W)
            elif W == 4:
                out.append("    je_mov_rr_w(e, 4, JR_RSI, %s);   /* [res] 제수 */" % _sn)
            elif W == 2:
                out.append("    je_movx_rr(e, JR_RSI, %s, 2, 4, FALSE);   /* [res] 제수 (0 확장) */" % _sn)
            else:
                out.append("    je_movx_rr_lo8(e, JR_RSI, %s, 4, FALSE);   /* [res] 제수 — 바이트 자리표시자는 REX 없이 */" % _sn)
            if _dh: out += _rec(_dh[0], "JLINK_RW_R")
            out.append("    if (!je_div_res(e, R, %d, %s)) return 0;   /* 조립기: #DE 거르기 · div/idiv rsi · 집에 되쓰기 · 플래그 무늬 */"
                       % (W, "TRUE" if pe["sgn"] else "FALSE"))
        elif pe.get("form") == "imul":
            # ★즉치 폼은 «세 자리» 다 — 목적지가 원천과 다르므로 dst 를 미리 싣지
            #   않는다.  호스트도 그 모양을 그대로 갖고 있다 (69/6B: r ← r/m × i).
            _sn0 = self._res_ph["JR_RAX"][0] if ("JR_RAX" in self._res_ph) else "JR_RAX"
            _sn1 = self._res_ph["JR_RCX"][0] if ("JR_RCX" in self._res_ph) else "JR_RCX"
            if rcx_is_imm:
                _dn = self._res_ph["DST"][0] if ("DST" in self._res_ph) else "JR_RAX"
                if _sn0 == "MEM":
                    out.append("    je_imul_rm0i(e, %d, %s, imm);   /* [res] imul dst, [rsi], imm */" % (W, _dn))
                else:
                    out.append("    je_imul_rri(e, %d, %s, %s, imm);" % (W, _dn, _sn0))
                if "DST" in self._res_ph:
                    _phd, _dp, _Wd = self._res_ph["DST"]
                    out.append("    if (!jlink_rec_reg_last(e, R, %du, %s, JLINK_RW_W, %s)) return 0;   /* [res] */"
                               % (self.mat_of(_dp), self.PLC_OF_W[_Wd], _phd))
                out += _rec("JR_RAX", "JLINK_RW_R")
                out += self.decl_imm(rcx[1], 2 if W == 2 else 4, "    ")
            elif _sn1 == "MEM":
                out.append("    je_imul_rm0(e, %d, %s);   /* [res] imul dst, [rsi] */" % (W, _sn0))
                out += _rec("JR_RAX", _RW)
            else:
                out.append("    je_imul_rr(e, %d, %s, %s);" % (W, _sn0, _sn1))
                out += _rec("JR_RAX", _RW) + _rec("JR_RCX", "JLINK_RW_R")
        elif rcx_is_imm or use_test or True:
            # ★E1 R5 — 잔류 몸이면 피연산자 이름이 자리표시자다 (`_res_ph`).  명령 «뒤» 에
            #   REG 구멍을 적는다 — 어느 필드에 갔나는 인코더 부기가 말한다.
            _dn = self._res_ph["JR_RAX"][0] if ("JR_RAX" in self._res_ph) else "JR_RAX"
            _sn = self._res_ph["JR_RCX"][0] if ("JR_RCX" in self._res_ph) else "JR_RCX"
            # ★R6-c — 어느 쪽이 «[rsi]» 인가로 호스트 폼이 갈린다: r,m · m,r · m,imm.
            if rcx_is_imm:
                if _dn == "MEM":
                    out.append("    %s(e, %s%d, imm);   /* [res] op [rsi], imm */"
                               % ("je_test_m0i" if use_test else "je_alu_m0i",
                                  "" if use_test else (alu + ", "), W))
                elif use_test:
                    out.append("    je_test_ri(e, %d, %s, imm);" % (W, _dn))
                else:
                    out.append("    je_alu_ri(e, %s, %d, %s, imm);" % (alu, W, _dn))
            elif _dn == "MEM" or _sn == "MEM":
                _rn = _sn if _dn == "MEM" else _dn        # 레지스터 쪽
                if use_test:
                    out.append("    je_test_m0r(e, %d, %s);   /* [res] test [rsi], r */" % (W, _rn))
                elif _dn == "MEM":
                    out.append("    je_alu_m0r(e, %s, %d, %s);   /* [res] op [rsi], r */" % (alu, W, _rn))
                else:
                    out.append("    je_alu_rm0(e, %s, %d, %s);   /* [res] op r, [rsi] */" % (alu, W, _rn))
            elif use_test:
                out.append("    je_test_rr(e, %d, %s, %s);" % (W, _dn, _sn))
            else:
                out.append("    je_alu_rr(e, %s, %d, %s, %s);" % (alu, W, _dn, _sn))
            for _hr, _rw in (("JR_RAX", "JLINK_RW_R" if dead else "(JLINK_RW_R | JLINK_RW_W)"),
                             ("JR_RCX", "JLINK_RW_R")):
                if _hr in self._res_ph and self._res_ph[_hr][0] != "MEM":
                    _ph, _p, _Wp = self._res_ph[_hr]
                    out.append("    if (!jlink_rec_reg_last(e, R, %du, %s, %s, %s)) return 0;   /* [res] */"
                               % (self.mat_of(_p), self.PLC_OF_W[_Wp], _rw, _ph))
            if rcx_is_imm:
                out += self.decl_imm(rcx[1], self.imm_size(W), "    ")
        # ★R5-c — 고정 자리의 «고정 색인 암묵 구멍» — 어느 폼이든 계산 «뒤» 한 번 (읽으면 R, 쓰면 W).
        if self._res_on:
            _RWN = {1: "JLINK_RW_R", 2: "JLINK_RW_W", 3: "(JLINK_RW_R | JLINK_RW_W)"}
            for (_idx, _fw, _rw) in getattr(self, "_res_fixed", []):
                out.append("    if (!jlink_rec_reg_fixedidx(R, %du, %s, %s)) return 0;   /* [res] 고정 자리 */"
                           % (_idx, self.PLC_OF_W[_fw], _RWN.get(_rw, "JLINK_RW_R")))
        # ★잔류는 «3-상태» 의 하나다.  플래그가 셋 중 하나로 설명돼야
        #   하고(유도·보존·미정의), **잔류로 넘길 수 있는 것은 그중 하나뿐**이다:
        #   무조건 · 전부 덮을 때.  나머지는 본문 «끝» 에서 커밋한다 (emit_body).
        P = PRIMS[c["dsl_prim"]]
        # ★넷째 상태 «조건부 유도» 도 「설명됐다」로 센다 — emitter 는 조건을 안
        #   본다 (같은 바이트다).  조건을 푸는 것은 카운트를 런타임 값으로 갖는
        #   헬퍼 C 의 몫이다.
        covered = set(P["derives"]) | set(P.get("preserves", set())) \
                | set(P.get("derives_when", {}))
        covered |= set(fl for (fl, _u, _t) in member_undefs(c["member"]))
        if not covered >= set(ARITH_FLAGS):
            raise DslError("emitter 백엔드: `%s` 가 산술 플래그의 «일부» 만 설명한다 — "
                           "유도되거나 보존되거나 undef 여야 한다"
                           % c["prim"], c["member"].tok)
        keep = P.get("preserves", set())
        commit = set(ARITH_FLAGS) - keep
        if not commit and not P.get("flags_cond"):
            # ★퇴화 — 커밋할 비트가 없다 (NOT).  낼 코드가 없고 잔류도 안 건드린다.
            pass
        elif native_flags(c["dsl_prim"], c["prim"],
                          [fl for (fl, _u, _t) in member_undefs(c["member"])], nu=self._nu)[0]:
            # ★§flags-native — 호스트 명령이 게스트 효과(보존·조건부 포함)를 그대로 냈다.
            out.append("    *flags_live = 1;   /* §flags-native — 호스트 `%s` 가 게스트 플래그를 그대로 냈다 */"
                       % host_insn(c["prim"]))
        elif P.get("flags_cond") or partial_commit(c["dsl_prim"], c["prim"], nu=self._nu):
            # ★조건부이거나 부분이면 잔류를 **안 남긴다**: 「호스트 EFLAGS 가 게스트
            #   플래그다」가 조건부로/일부만 참이면 그건 잔류가 아니라 함정이다.
            #   ★부분의 판정은 `partial_commit` 한 벌 — 본문 끝의 커밋 꼬리와 같은 답.
            pass
        else:
            if prim_emit(c["prim"]).get("form") == "callprim":
                # ★겹이 `c->rflags` 에 «직접» 썼다 — 호스트 잔류가 없다.
                #   여기서 잔류를 주장하면 블록 끝 merge 가 그것을 덮는다.
                out.append("    *flags_live = 0;   /* 겹이 c->rflags 에 직접 썼다 */")
            else:
                out.append("    *flags_live = 1;   /* 산술 6 개를 전부 덮는다 → 블록 끝 merge */")
        # ★네이티브 경로에서 `undef` 는 «아무것도 안 낸다»: 실리콘이 준 비트가 정답이다.
        for (fl, _u, _t) in member_undefs(c["member"]):
            if fl in preserved(c["dsl_prim"], self._nu):
                continue                    # ★§no-undef 문맥에서는 보존이다 (위 커밋이 지킨다)
            out.append("    /* FLAG.%s = undef — 네이티브 경로에서는 낼 코드가 없다:" % fl)
            out.append("     * 실리콘이 실제로 준 비트가 곧 정답이다. */")
        return out
