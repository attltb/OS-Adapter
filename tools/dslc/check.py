"""dslc 의미 검사기.

돌리는 검사 다섯:

  ① 모든 경로가 `done` 이나 폴트로 끝나는가                     (암묵 완료는 없다)
  ② `commit` 뒤로 폴트 가능 연산이 없는가                        (CFG 도달성)
  ③ `raise` 열의 순서가 «표현» 에 새겨지는가                     (백엔드가 재배열 못 한다)
  ④ 산술 플래그 6 개가 전부 유도되거나 `undef` 로 선언됐는가
  ⑤ 검사는 **특수화마다** 돈다
  ⑥ 결과가 쓰이지 않는 «자원 읽기» 가 없는가
  ⑦ 접근 «모드» 유도 + RMW 병합 합법성
  ⑧ import — 타입 · 형태(값/조각) · «쓸 수 있는 자리» · 죽은 어휘

★⑧ 값이 «어디에 꽂힐 수 있나» 를 타입이 정하므로 `MEM<w>[reg]` 가 문법이 아니라
**타입**으로 거절된다.

★그리고 **`fn` 을 «독립» 으로도 검사한다** — 자리 레인 proc 이 없는 헤더도 0 개를
검사하고 통과하지 않게.

★⑥ — 자원 읽기는 관측 가능하다 (MMIO 부수효과 · A/D 비트 · #AC).  결과가 안 쓰이는
읽기는 거절한다 (「최적화가 지우겠지」에 기대지 않는다).

★⑤ 가 나머지를 정밀하게 만든다.  `rm<w>` 의 모양이 REG 인 특수화에서는 그
접근이 폴트하지 않으므로 ② 가 통과하고, MEM 특수화에서는 걸린다 — optional 타입
없이 「이 특수화에는 이 이름이 없다」가 정확히 판정된다.
"""

from .lexer import DslError
from . import dslast as A

ARITH_FLAGS = ("CF", "PF", "AF", "ZF", "SF", "OF")

# ── 프리미티브 — DSL 은 불투명 C 를 부르지 않는다 ─────────────────────────────────────────────────────
# 'derives' = 이 연산자가 x86 규격으로 «유도» 하는 플래그.  나머지는 저작하거나
# `undef` 로 선언해야 한다 (④ 전수 검사).
#
# ★AND/OR/XOR 의 AF 가 빠져 있는 것은 오타가 아니다 — SDM 이 논리 연산의 AF 를
#   미정의로 둔다.  그래서 이 표 하나가 ④ 를 «실제로 무는» 검사로 만든다.
PRIMS = {
    "add":  dict(arity=2, derives=set(ARITH_FLAGS), reads_cf=False),
    "sub":  dict(arity=2, derives=set(ARITH_FLAGS), reads_cf=False),
    "addc": dict(arity=3, derives=set(ARITH_FLAGS), reads_cf=True),
    "subb": dict(arity=3, derives=set(ARITH_FLAGS), reads_cf=True),
    "and":  dict(arity=2, derives={"CF", "PF", "ZF", "SF", "OF"}, reads_cf=False),
    "or":   dict(arity=2, derives={"CF", "PF", "ZF", "SF", "OF"}, reads_cf=False),
    "xor":  dict(arity=2, derives={"CF", "PF", "ZF", "SF", "OF"}, reads_cf=False),
    # ── 시프트 — ★OF 는 «조건부로» 유도된다 ────────────────
    #
    # OF 는 **count==1 에서만 정의**되고 count>1 은 SDM 이 미정의로 둔다.
    #
    # ★이걸 프리미티브 둘(`shl1`/`shln`)로 가르지 않는다 — 조건은 `derives_when`
    #   자리에 적고, 그러면 계급이 **없다**.  그게 중요한 이유:
    #   계급을 두면 「이 카운트가 1인가」를 **고르는 쪽마다** 다시 판정해야 하는데,
    #   jit.c 는 마스킹한 뒤(`imm & 0x1F`) 보고 핸들러 선택기는 디코드된 imm8 을
    #   본다 — `shl al,0x21` 에서 이미 갈린다.  ★사본이 «생길 수 있다» 가 아니라
    #   첫 사본부터 어긋난다.
    #
    # ★계급은 emitter 에겐 아무 일도 안 한다 (같은 `sub`, 같은 바이트 — 게이트가
    #   「계급 바이트 동일=예」로 확인했다).  헬퍼에겐 전부인데, 헬퍼는 카운트를
    #   **런타임 값으로 갖고 있다**.  ∴ 조건은 헬퍼 안에서 푼다.
    #
    # `derives_when` = 「이 플래그는 그 조건에서만 정의된다」.  ④ 전수 검사에는
    # 「설명됐다」로 세고, 헬퍼 C 가 조건을 코드로 내고 오라클 마스크도 그때만 세운다.
    # ★AF 는 언제나 미정의라 멤버가 `undef` 로 선언해야 통과한다.
    # ★count==0 은 여기 «없다»: 번역기가 앞에서 걸러 이 proc 에 안 온다.
    "shl": dict(arity=2, derives={"CF", "PF", "ZF", "SF"}, reads_cf=False,
                derives_when={"OF": "count_one"}),
    "shr": dict(arity=2, derives={"CF", "PF", "ZF", "SF"}, reads_cf=False,
                derives_when={"OF": "count_one"}),
    "sar": dict(arity=2, derives={"CF", "PF", "ZF", "SF"}, reads_cf=False,
                derives_when={"OF": "count_one"}),
    # ★셋째 계급 — 카운트가 **런타임**이다 (그룹 2 의 D2/D3, CL 카운트).
    #
    # 「count==0 이면 아무 플래그도 안 바뀐다」가 정적으로 안 풀린다 → **효과가
    # 조건부**다.  그 조건부성이 `flags_cond` 이고, 백엔드가 그걸 읽어 「계산 뒤에
    # 플래그를 붙잡아 두고 카운트가 0 이 아닐 때만 c->rflags 에 병합」을 낸다.
    # ★`derives` 는 「이 연산자가 낼 수 «있는» 플래그」다 — 조건이 성립할 때의 집합.
    #   ④ 전수 검사는 그대로 돈다(덮이거나 undef 로 선언되거나).
    # ★OF 가 여기서는 «언제나» undef 다: count==1 인지 정적으로 모른다.
    "shlv": dict(arity=2, derives={"CF", "PF", "ZF", "SF"}, reads_cf=False,
                 flags_cond="count_nz"),
    "shrv": dict(arity=2, derives={"CF", "PF", "ZF", "SF"}, reads_cf=False,
                 flags_cond="count_nz"),
    "sarv": dict(arity=2, derives={"CF", "PF", "ZF", "SF"}, reads_cf=False,
                 flags_cond="count_nz"),
    # ── 회전 (ROL/ROR/RCL/RCR) — ★**셋째 상태: «보존»** ─────────────────────
    #
    # 회전은 CF(와 count==1 의 OF)만 건드리고 **SF/ZF/AF/PF 는 손대지 않는다.**
    # 그건 「미정의」가 아니다 — 규격이 «안 바뀐다» 고 못박은 것이다.  둘을 한
    # 값으로 말하면 안 된다: `undef` 는 「우리 마음대로, 오라클은 그만 비교」이고
    # `preserves` 는 「그대로 남는다, 오라클은 **계속** 비교한다」이다.
    #
    # ★그리고 이 집합이 곧 **merge 마스크**다 — 커밋할 비트 = 산술 6 개 −
    #   preserves.  회전이면 {CF,OF} = 0x801 이고 손으로 쓴 emit_shift 의 그 상수와
    #   같다.  마스크를 따로 적지 않는다 (같은 사실의 두 번째 사본이 안 생긴다).
    #
    # ★RCL/RCR 은 CF 를 «읽는다» — addc/subb 와 같은 자리다 (arity 3, FLAG.CF).
    "rol": dict(arity=2, derives={"CF"}, reads_cf=False,
                preserves={"PF", "AF", "ZF", "SF"}, derives_when={"OF": "count_one"}),
    "rolv": dict(arity=2, derives={"CF"}, reads_cf=False,
                 preserves={"PF", "AF", "ZF", "SF"}, flags_cond="count_nz"),
    "ror": dict(arity=2, derives={"CF"}, reads_cf=False,
                preserves={"PF", "AF", "ZF", "SF"}, derives_when={"OF": "count_one"}),
    "rorv": dict(arity=2, derives={"CF"}, reads_cf=False,
                 preserves={"PF", "AF", "ZF", "SF"}, flags_cond="count_nz"),
    "rcl": dict(arity=3, derives={"CF"}, reads_cf=True,
                preserves={"PF", "AF", "ZF", "SF"}, derives_when={"OF": "count_one"}),
    "rclv": dict(arity=3, derives={"CF"}, reads_cf=True,
                 preserves={"PF", "AF", "ZF", "SF"}, flags_cond="count_nz"),
    "rcr": dict(arity=3, derives={"CF"}, reads_cf=True,
                preserves={"PF", "AF", "ZF", "SF"}, derives_when={"OF": "count_one"}),
    "rcrv": dict(arity=3, derives={"CF"}, reads_cf=True,
                 preserves={"PF", "AF", "ZF", "SF"}, flags_cond="count_nz"),
    # ── 잇대어 미는 시프트 (SHLD/SHRD) — ★arity 3 의 셋째가 «자리» 다 ────────
    #
    # 플래그 규칙은 시프트와 **같은 모양**이다 (CF/SF/ZF/PF 유도 · OF 는 count==1
    # 에서만 · AF 는 미정의).  ∴ 표에 새 열이 하나도 안 는다 — 그게 이 슬라이스를
    # 부팅 갭 목록의 첫 칸으로 고른 이유다.
    #
    # ★`rcl`/`rcr` 과 갈리는 자리: 저기는 arity 3 의 셋째가 `FLAG.CF` 였고 여기는
    #   **원천 자리**다.  `reads_cf=False` 가 그 사실을 말한다.
    "shld": dict(arity=3, derives={"CF", "PF", "ZF", "SF"}, reads_cf=False,
                 derives_when={"OF": "count_one"}),
    "shrd": dict(arity=3, derives={"CF", "PF", "ZF", "SF"}, reads_cf=False,
                 derives_when={"OF": "count_one"}),
    # ★CL 계급 — 카운트가 런타임이라 OF 가 «언제나» 미정의다 (shlv 와 같은 자리).
    "shldv": dict(arity=3, derives={"CF", "PF", "ZF", "SF"}, reads_cf=False,
                  flags_cond="count_nz"),
    "shrdv": dict(arity=3, derives={"CF", "PF", "ZF", "SF"}, reads_cf=False,
                  flags_cond="count_nz"),
    # ── 한 자리 (INC/DEC/NOT/NEG) — ★`preserves` 를 다른 각도에서 다시 태운다 ──
    #
    # INC/DEC 는 **CF 를 보존**한다 (ADD/SUB 1 과 거기서만 다르다).  회전이 넷을
    # 보존하는 것과 «같은 선언» 이다 — 호스트 명령도 같은 비트를 보존하므로 파일에서 섞을 일이
    # 없다 (판정은 `embackend.native_flags`, §flags-native).
    # ★`inv`(x86 의 NOT)는 **플래그를 하나도 안 건드린다** → 보존이 여섯 전부.
    #   그러면 커밋 마스크가 비어 낼 코드가 없다 — 퇴화가 규칙에서 나온다.
    "inc": dict(arity=1, derives={"PF", "AF", "ZF", "SF", "OF"}, reads_cf=False,
                preserves={"CF"}),
    "dec": dict(arity=1, derives={"PF", "AF", "ZF", "SF", "OF"}, reads_cf=False,
                preserves={"CF"}),
    "inv": dict(arity=1, derives=set(), reads_cf=False,
                preserves=set(ARITH_FLAGS)),
    "neg": dict(arity=1, derives=set(ARITH_FLAGS), reads_cf=False),
    # ── 곱셈 (넷째 셰이프) — ★«보존» 이 그룹 2 밖에서 처음 선다 ────────────────
    #
    # IMUL 2/3-피연산자: dst = 잘린 부호곱.  CF=OF=1 ⟺ 전체 곱이 잘린 결과의
    # 부호확장과 «다르다» (= 잘림이 값을 바꿨다).  그게 이 부류의 규칙 전부이고,
    # ★그 규칙의 사본은 이 프리미티브(와 그 C 하강) 한 벌이다.
    #
    # ★SF/ZF/AF/PF 는 SDM 이 **미정의**로 둔다 — 멤버가 `undef` 로 적고, 평소에는 호스트 명령이 낸 비트를
    #   그대로 둔다 (§flags-native: 호스트 `imul`/`mul` 한 명령).
    # ★`nu_preserves` — §no-undef(검증) 문맥에서만 그 넷을 **보존**한다: 마스크 커밋(0x801)으로 c->rflags 의
    #   넷을 살린다 (미정의를 비결정으로 두지 않는다 — 그 마스크가 HV 스윕을 통과한다).  `undef_dep` 라 이 프리미티브를 쓰는 proc 은
    #   nu = 0/1 두 판으로 굽힌다.
    "imul": dict(arity=2, derives={"CF", "OF"}, reads_cf=False,
                 undef_dep=True, nu_preserves={"PF", "AF", "ZF", "SF"}),
    # ── 넓히는 곱 — ★**결과가 둘이다** (D 단, mul 이관) ──────────────────────
    #
    # 1-피연산자 MUL/IMUL 은 누산기와 src 를 곱해 **폭 2배**의 곱을 낸다.  폭 2·4 에서
    # 그 곱은 자원 «둘» (acc + DX/EDX)에 실린다 — 그래서 `results=2` 이고, DSL 이
    # `lo, hi = mulx(a, s)` 로 쓴다.  두 문으로 쪼개면 «곱을 두 번 한다» 는 거짓말이다.
    #
    # ★폭 1 은 결과가 **AX 하나**다 (자원이 하나이므로 `results=1`).  「폭에 따라
    #   결과 수가 다르다」를 한 프리미티브에 담을 자리가 표에 없고, 담으면 고르는
    #   쪽마다 다시 판정하게 된다 (시프트가 카운트 계급을 두지 않는 이유와 같다).  ∴ 계급을
    #   나눈다 — ★단 **의미론은 하나**이고 C 하강이 그것을 한 함수로 갖는다.
    #
    # 플래그는 `imul` 과 같다: CF=OF=1 ⟺ 위쪽 절반이 «의미 있는» 비트를 갖는다
    # (부호 없으면 0 이 아님, 부호 있으면 아래 절반의 부호확장이 아님).
    # SF/ZF/AF/PF 는 SDM 이 미정의다 — `imul` 과 같은 자리 (평소 호스트 그대로 · §no-undef 에서만 보존).
    "mulx":   dict(arity=2, results=2, derives={"CF", "OF"}, reads_cf=False,
                   undef_dep=True, nu_preserves={"PF", "AF", "ZF", "SF"}),
    "imulx":  dict(arity=2, results=2, derives={"CF", "OF"}, reads_cf=False,
                   undef_dep=True, nu_preserves={"PF", "AF", "ZF", "SF"}),
    "mulx8":  dict(arity=2, derives={"CF", "OF"}, reads_cf=False,
                   undef_dep=True, nu_preserves={"PF", "AF", "ZF", "SF"}),
    "imulx8": dict(arity=2, derives={"CF", "OF"}, reads_cf=False,
                   undef_dep=True, nu_preserves={"PF", "AF", "ZF", "SF"}),
    # ── 숨은 상태 읽기/쓰기 (CPUID/RDTSC/RDMSR/WRMSR/SMSW) ──────────────────
    #
    # ★`inout` 과 **같은 부류**다: 규칙이 우리 층 밖(`cpuid_compute` · MSR 백엔드 ·
    #   CR0)에 있고 DSL 이 적는 것은 「무엇이 어느 방향으로 오가나」다.  ∴ 자원 배치를
    #   DSL 이 다시 적지 않는다 — 그러면 둘째 사본이 된다.
    # ★RDTSC/RDMSR/WRMSR 은 CPL 가드가 있어 «거절» 한다 (#GP(0)).  CPUID 는 없다.
    # ★플래그를 하나도 안 건드린다.
    # ★★모드 «조회» — 캐시 키에 없는 문맥(CPL·IOPL·VME)을 런타임에 묻는다.
    #   키에 있는 것(CS.D·PE·VM)은 컴파일러가 굽지만, 이 셋은 한 블록 안에서
    #   변하므로 굳힐 수 없다.  ∴ 언어가 물을 수 있어야 규칙이 겹으로 안 숨는다.
    #   플래그를 하나도 안 건드리고 거절도 없다 — 그냥 필드 읽기다.
    "cpl":   dict(arity=0, derives=set(), reads_cf=False, preserves=set(ARITH_FLAGS)),
    "iopl":  dict(arity=0, derives=set(), reads_cf=False, preserves=set(ARITH_FLAGS)),
    "pe":    dict(arity=0, derives=set(), reads_cf=False, preserves=set(ARITH_FLAGS)),
    "v86":   dict(arity=0, derives=set(), reads_cf=False, preserves=set(ARITH_FLAGS)),
    "vme":   dict(arity=0, derives=set(), reads_cf=False, preserves=set(ARITH_FLAGS)),
    "pvi":   dict(arity=0, derives=set(), reads_cf=False, preserves=set(ARITH_FLAGS)),   # CR4.PVI (§vme-vif)
    # ★§cpu-part — 부품 «조회»: EFLAGS.ID 가 쓰기 가능하면 ID 비트 값, 아니면 0 (CPUID 없는 486).
    #   번역 동안 안 변하지만 캐시 키에 없으니 굽지 않고 필드를 읽는다 (`modeq` — 겹 아님).
    "idbit": dict(arity=0, derives=set(), reads_cf=False, preserves=set(ARITH_FLAGS)),
    # ★§no-undef — 「미정의 비트를 HV(실리콘)와 같게 내나」.  `pe()`·`v86()` 처럼 **문맥**이다: 쓰는 proc 만
    #   두 판(nu = 0/1)으로 굽히고, 번역 시점의 실행 설정(`JIT_NO_UNDEFINED` · 검증 무장)으로 고른다.
    #   ★프리미티브가 `undef_dep=True` 를 들면 그 프리미티브를 쓰는 proc 이 이 문맥을 «암묵으로» 청구한다 —
    #   의미가 노브에 따라 갈리는 사실은 프리미티브 한 곳에 적고, `.dsl` 은 필요할 때만 직접 묻는다.
    "no_undef": dict(arity=0, derives=set(), reads_cf=False, preserves=set(ARITH_FLAGS)),
    # ★인터럽트 그림자·블록 종결자 여부는 DSL 이 아니라 디코더 소관이다
    #   (`jit_insn_facts_t` 의 `fx->sets_shadow`).
    "cpuid": dict(arity=0, derives=set(), reads_cf=False, preserves=set(ARITH_FLAGS)),
    # ★`loop $` 의 접기 — 카운터(먼저 줄인다: 0 이면 한 바퀴 전체)를 모델 CPU 속도로 소비하고 남은 수를
    #   돌려준다 (초인종이 울리면 0 이 아닐 수 있다).  규칙(모델 사이클 표 · 시간 환산)은 겹 한 벌이다.
    "spin_loop": dict(arity=1, derives=set(), reads_cf=False, preserves=set(ARITH_FLAGS),
                      volatile=True),
    # ── ★★x87 «제어» — 우리 fxsave 이미지의 워드 읽기.
    #   `x87`(reg-form 패스스루)와 **다른 부류**다: 호스트 FPU 를 안 건드리고,
    #   그래서 «상주» 계약도 안 진다.  DSL 이 적는 것은 「이 워드가 자리로 간다」
    #   뿐이고 값 규칙과 게이트(CR0.EM|TS → #NM)는 `fpu.c` 한 벌이다.
    #   ★플래그를 하나도 안 건드린다.
    "x87stcw": dict(arity=0, derives=set(), reads_cf=False,
                    preserves=set(ARITH_FLAGS)),
    "x87stsw": dict(arity=0, derives=set(), reads_cf=False,
                    preserves=set(ARITH_FLAGS)),
    # ★§x87-chain-pm — PM «바로 실행» 판 (의미는 겹 판과 같다; 갈리는 것은 emit 뿐).
    "x87stcw_n": dict(arity=0, derives=set(), reads_cf=False,
                      preserves=set(ARITH_FLAGS)),
    "x87stsw_n": dict(arity=0, derives=set(), reads_cf=False,
                      preserves=set(ARITH_FLAGS)),
    "x87ldcw_n": dict(arity=1, derives=set(), reads_cf=False,
                      preserves=set(ARITH_FLAGS), volatile=True),
    # ★자리도 결과도 없는 둘.  «효과» 만 있다 (FNCLEX 는 SW 의 예외 비트를
    #   지우고, FWAIT 은 보류된 오류를 보고한다).  플래그는 안 건드린다.
    "x87clex": dict(arity=0, derives=set(), reads_cf=False,
                    preserves=set(ARITH_FLAGS), volatile=True),
    "x87wait": dict(arity=0, derives=set(), reads_cf=False,
                    preserves=set(ARITH_FLAGS), volatile=True),
    # FSETPM/FENI/FDISI — 게이트만 (387+ 무동작 — 8087/287 전용 명령이라 Duke3D 처럼 그냥 부르는 코드가 있다).
    "x87nop":  dict(arity=0, derives=set(), reads_cf=False,
                    preserves=set(ARITH_FLAGS), volatile=True),
    # ★CW 를 «쓰는» 둘.  값 규칙(마스크 강제 · 토글 감지)은 `fpu.c` 한 벌이고
    #   「이 명령이 블록을 끝낸다」는 **디코더**가 진다 (`fx->ends_soft`) — 언어는
    #   그 둘 중 어느 것도 모른다.
    "x87ldcw": dict(arity=1, derives=set(), reads_cf=False,
                    preserves=set(ARITH_FLAGS), volatile=True),
    "x87init": dict(arity=0, derives=set(), reads_cf=False,
                    preserves=set(ARITH_FLAGS), volatile=True),
    # ── ★장치 포트 전송.  «자리» 가 아니라 프리미티브다 (사용자 결정).
    #   규칙은 `jit_helper_inout` 한 벌이고(그 안에 e9 마커·pacing 까지 있다),
    #   DSL 이 적는 것은 「무엇이 어느 방향으로 오가나」뿐이다.
    #   ★`device` — 장치 콜백이 CPU 상태를 스냅샷할 수 있으므로 **호출 «전» 에
    #     rip 이 다음 명령**이어야 한다 (SMM 이 재개 RIP 을 SMRAM 에 저장한다).
    #     자리의 성질이 아니라 프리미티브의 성질이라 여기 산다.
    #   ★플래그는 하나도 안 건드린다.
    "portin":  dict(arity=1, derives=set(), reads_cf=False,
                    preserves=set(ARITH_FLAGS), device=True, volatile=True),
    "portout": dict(arity=1, derives=set(), reads_cf=False,
                    preserves=set(ARITH_FLAGS), device=True, volatile=True),
    # ★★INS/OUTS 의 «한 원소» — 인수는 «움직이는 자리» 다 (포트 DX 는 암묵 자리라
    #   인수가 아니다).  겹 한 벌(`jit_helper_strio_elem`)이 끝점 해결부터 전송까지
    #   진다 — 모든 IO 접근이 통하는 경로는 `ioport_dispatch` 하나이고 JIT 도 그것을
    #   부른다.  ★포트를 «자리» 로 모형화하지 않는 이유는 `inout.dsl` 머리말과 같다.
    "strio_in":  dict(arity=1, derives=set(), reads_cf=False,
                      preserves=set(ARITH_FLAGS), device=True, volatile=True),
    "strio_out": dict(arity=1, derives=set(), reads_cf=False,
                      preserves=set(ARITH_FLAGS), device=True, volatile=True),
    # ── ★★네이티브 x87 (reg-form 패스스루) ───────────
    #
    # 인수 하나는 «게스트의 두 바이트»(옵코드 | ModRM<<8)이고, 낼 것은 그 두
    # 바이트뿐이다 — 64비트 모드에서 D8..DF 의 reg 인코딩이 게스트의 것과 같고,
    # 같은 실리콘이 계산하므로 초월함수·C1·비정규수까지 정의상 일치한다.
    #
    # ★**플래그를 하나도 안 건드린다** — 이 자리가 드는 것은 `x87_reg_class` 의
    #   PLAIN 뿐이다.  FCMOV(게스트 ZF/PF/CF 를 읽는다)와 FCOMI(호스트 산술
    #   플래그를 쓴다)는 계약이 달라 **여기 없다** (`x87.dsl` 머리말).
    # ★`volatile` — 이 프리미티브의 «효과» 는 결과값이 아니라 호스트 FPU 의
    #   상태 변화다.  병합하거나 없애면 관측된다.
    # ★★진짜 계약은 플래그가 아니라 **상주**다: 「게스트 FP 가 호스트
    #   FPU 에 얹혀 있어야 하고, 얹은 채로 나간다」.  그것은 이 표가 아니라
    #   emitter 백엔드가 `fp_req`/`fp_eff` 로 낸다 (선언이지 관측이 아니다).
    "x87": dict(arity=1, derives=set(), reads_cf=False,
                preserves=set(ARITH_FLAGS), volatile=True),
    # ── ★★mem-form (X4) — 인수가 **둘**이다: 게스트의 두 바이트와 «피연산자 자리».
    #
    # 뒤엣것은 값이 아니라 **재료**다.  낼 코드는 그 자리의 «호스트 주소» 를 세우는
    # 접근 기구(코드 구멍)이고, x87 명령이 그 주소를 자기 피연산자로 쓴다.
    # ★그래서 자리를 «읽지도 쓰지도» 않는다 — 읽고 쓰는 것은 실리콘이다.  자리는
    #   그 접근이 어디를 가리키는지를 말하는 정보 전달 인자다 (`lea` 의 `src` 와
    #   같은 자리이고, `offset`/`seg` 이 「구멍이 아니라 정보 전달 인자」인 것과
    #   같은 규율).
    # ★길이(2·4·8·10)와 방향은 **여기 없다**: 그 둘은 첫 인수의 두 바이트가 이미
    #   말하고, 정본 표는 `fpu.c:x87_mem_len` 한 벌이다.
    "x87m": dict(arity=2, derives=set(), reads_cf=False,
                 preserves=set(ARITH_FLAGS), volatile=True),
    # ── ★`simd` — MMX/SSE 의 실리콘 위임 (`simd.dsl`).  `x87m`/`x87` 과 같은 계약:
    #   자리는 «세우되 읽지도 쓰지도» 않는다 (실리콘이 읽고 쓴다), 플래그는 안 건드린다.
    #   `_i` = imm8 이 따로 온다 (셋째/둘째 인수 — 1 바이트 즉치 자리).
    #   `_x` = XMM(SSE) — 게이트가 다르다 (OSFXSR/MXCSR 대 보류 #MF/CW).
    "simd":     dict(arity=2, derives=set(), reads_cf=False, preserves=set(ARITH_FLAGS), volatile=True),
    "simd_x":   dict(arity=2, derives=set(), reads_cf=False, preserves=set(ARITH_FLAGS), volatile=True),
    "simd_i":   dict(arity=3, derives=set(), reads_cf=False, preserves=set(ARITH_FLAGS), volatile=True),
    "simd_xi":  dict(arity=3, derives=set(), reads_cf=False, preserves=set(ARITH_FLAGS), volatile=True),
    "simdr":    dict(arity=1, derives=set(), reads_cf=False, preserves=set(ARITH_FLAGS), volatile=True),
    # ★GPR 폼 (MOVD · PINSRW · PEXTRW · PMOVMSKB) — 자리가 «값» 이다: 일반 적재기/저장기가 레지스터·메모리를
    #   맡고 실리콘은 ESI 를 GPR 칸으로 쓴다.  `simdgi(s, insn)` = 값을 받는다 · `d = simdgo(insn)` = 값을 낸다.
    "simdgi":   dict(arity=2, derives=set(), reads_cf=False, preserves=set(ARITH_FLAGS), volatile=True),
    "simdgo":   dict(arity=1, derives=set(), reads_cf=False, preserves=set(ARITH_FLAGS), volatile=True),
    "simdr_x":  dict(arity=1, derives=set(), reads_cf=False, preserves=set(ARITH_FLAGS), volatile=True),
    "simdr_i":  dict(arity=2, derives=set(), reads_cf=False, preserves=set(ARITH_FLAGS), volatile=True),
    "simdr_xi": dict(arity=2, derives=set(), reads_cf=False, preserves=set(ARITH_FLAGS), volatile=True),
    # ★env 폼 넷 — `x87m` 과 같은 두 인수(즉치 · 자리)인데 자리는 실리콘이
    #   아니라 **겹**이 읽고 쓴다 (이미지 한 덩어리).  길이는 즉치의 세째 바이트.
    "x87env": dict(arity=2, derives=set(), reads_cf=False,
                   preserves=set(ARITH_FLAGS), volatile=True),
    # ★FXSAVE/FXRSTOR m512: env 폼과 같은 계약 (즉치 · 자리는 겹이 읽고 쓴다).
    "fxsr":   dict(arity=2, derives=set(), reads_cf=False,
                   preserves=set(ARITH_FLAGS), volatile=True),
    # ── ★★x87 reg-form 의 «나머지 둘» (X6) — 갈리는 것은 **플래그 계약**뿐이다.
    #
    # 낼 바이트는 `x87` 와 똑같다 (게스트의 두 바이트).  그런데 PLAIN 과 달리:
    #   `x87cc`  (FCMOVcc)      — 게스트 ZF/PF/CF 를 **읽는다** → 잔류가 없으면
    #                             `c->rflags` 를 호스트로 올려야 한다 (`fl_req=RD_ALL`)
    #   `x87cmp` (FCOMI/FUCOMI) — 호스트 산술 플래그를 **쓴다** → 블록 경계에서
    #                             병합해야 한다 (`fl_eff=LIVE`)
    "x87cc":  dict(arity=1, derives=set(), reads_cf=True,
                   preserves=set(ARITH_FLAGS), volatile=True),
    "x87cmp": dict(arity=1, derives=set(ARITH_FLAGS), reads_cf=False,
                   preserves=set(), volatile=True),
    # ── ★종결자 (`flow.dsl`) — **새 rip 이 반환값**이다 (얼굴).  걷기 안의
    #   CS·SS:ESP·EFLAGS 변화는 암묵 자리.  전부 물러날 수 있다 (정본의 STEP_FALLBACK).
    #   INT/IRET/RSM 은 EFLAGS 전부를 바꿀 수 있다 → 보존 0.
    "swint":  dict(arity=2, results=1, bails=True, derives=set(ARITH_FLAGS), reads_cf=False,
                   preserves=set(), volatile=True),
    "iret":   dict(arity=2, results=1, bails=True, derives=set(ARITH_FLAGS), reads_cf=False,
                   preserves=set(), volatile=True),
    "rsm":    dict(arity=2, results=1, bails=True, derives=set(ARITH_FLAGS), reads_cf=False,
                   preserves=set(), volatile=True),
    "retf":   dict(arity=2, results=1, bails=True, derives=set(), reads_cf=False,
                   preserves=set(ARITH_FLAGS), volatile=True),
    # ★직접 far 는 인수 셋 — 오프셋 · (셀렉터 | ilen<<16) · next (2026-09-11).
    "callf":  dict(arity=3, results=1, bails=True, derives=set(), reads_cf=False,
                   preserves=set(ARITH_FLAGS), volatile=True),
    "jmpf":   dict(arity=3, results=1, bails=True, derives=set(), reads_cf=False,
                   preserves=set(ARITH_FLAGS), volatile=True),
    "callfi": dict(arity=3, results=1, bails=True, derives=set(), reads_cf=False,
                   preserves=set(ARITH_FLAGS), volatile=True),
    "jmpfi":  dict(arity=3, results=1, bails=True, derives=set(), reads_cf=False,
                   preserves=set(ARITH_FLAGS), volatile=True),
    # ★ENTER — 즉치 둘(alloc · level)을 받는 겹.  스택 폴트면 물러난다.
    "enter": dict(arity=2, bails=True, derives=set(), reads_cf=False,
                  preserves=set(ARITH_FLAGS), volatile=True),
    # ── ★TSC · MSR — 거절이 «없다»: 권한은 부르는 proc 이
    #   로 앞에 세운다.  대신 **물러날 수 있다**(`bails`): 백엔드가 그 MSR 을 모르면
    #   (실리콘의 #GP) 이 층은 손을 떼고 VM 이 한다 — 폴트가 아니라 폴백이다.
    #   산출/입력(EDX:EAX · ECX)은 암묵 자리라 겹이 진다 (`cpuid` 와 같은 부류).
    "rdtsc": dict(arity=0, bails=True, derives=set(), reads_cf=False,
                  preserves=set(ARITH_FLAGS), volatile=True),
    "rdmsr": dict(arity=0, bails=True, derives=set(), reads_cf=False,
                  preserves=set(ARITH_FLAGS), volatile=True),
    "wrmsr": dict(arity=0, bails=True, derives=set(), reads_cf=False,
                  preserves=set(ARITH_FLAGS), volatile=True),
    # ── ★숨은 레지스터 «읽기» — 겹이 아니라 CPU 구조체의 필드 하나다.
    #   `cpl()`·`pe()` 와 같은 부류(emit 은 `modeq` 형태)이되 **모드 조회가 아니다**:
    #   명령의 산출물이다.  권한(CR 읽기는 CPL0 전용)은 부르는 proc 이 따로
    #   세운다 — 읽기 자체는 거절이 없다.  플래그를 하나도 안 건드린다.
    "gdtr_base":  dict(arity=0, derives=set(), reads_cf=False, preserves=set(ARITH_FLAGS)),
    "gdtr_limit": dict(arity=0, derives=set(), reads_cf=False, preserves=set(ARITH_FLAGS)),
    "idtr_base":  dict(arity=0, derives=set(), reads_cf=False, preserves=set(ARITH_FLAGS)),
    "idtr_limit": dict(arity=0, derives=set(), reads_cf=False, preserves=set(ARITH_FLAGS)),
    "cr0": dict(arity=0, derives=set(), reads_cf=False, preserves=set(ARITH_FLAGS)),
    # ★LDTR/TR 의 선택자 — SLDT/STR.  같은 «숨은 레지스터 읽기» (필드 한 칸).
    "ldtr_sel": dict(arity=0, derives=set(), reads_cf=False, preserves=set(ARITH_FLAGS)),
    "tr_sel":   dict(arity=0, derives=set(), reads_cf=False, preserves=set(ARITH_FLAGS)),
    "cr2": dict(arity=0, derives=set(), reads_cf=False, preserves=set(ARITH_FLAGS)),
    "cr3": dict(arity=0, derives=set(), reads_cf=False, preserves=set(ARITH_FLAGS)),
    "cr4": dict(arity=0, derives=set(), reads_cf=False, preserves=set(ARITH_FLAGS)),
    # ── ★GDTR/IDTR «적재» — 겹 한 벌 (`jit_helper_lgdt/lidt`).  값 규칙(24 비트
    #   마스크)은 proc 몸이 들고, 겹은 자원 규칙(dtr_dirty)만 진다.
    #   권한은 부르는 proc 이 세운다.  «효과» 만 있다 — 자리도 결과도 없다.
    "ldgdt": dict(arity=2, derives=set(), reads_cf=False,
                  preserves=set(ARITH_FLAGS), volatile=True),
    "ldidt": dict(arity=2, derives=set(), reads_cf=False,
                  preserves=set(ARITH_FLAGS), volatile=True),
    # ── ★스택 포인터 «더 밀기» — RET imm16 의 마지막 문장.  폭(SS.D)이
    #   런타임 사실이라 언어가 `sp = sp + n` 을 못 적고, 호스트 형태(`je_sp_add_r`)가
    #   그 접기를 진다.  «효과» 만 있다 — 자리도 결과도 거절도 없고 플래그도 안 건드린다.
    "spadd": dict(arity=1, derives=set(), reads_cf=False,
                  preserves=set(ARITH_FLAGS), volatile=True),
    # ★스택 포인터 «놓기» — LEAVE 의 `(E)SP ← (E)BP + w`.  `spadd` 의 형제: 폭(SS.D)이
    #   런타임 사실이라 호스트 형태(`je_sp_set_r`)가 접는다.  «효과» 만 있다.
    "spset": dict(arity=1, derives=set(), reads_cf=False,
                  preserves=set(ARITH_FLAGS), volatile=True),
    # ★§spstub — 위 둘의 스텁 판: 접기를 스텁 한 벌(`call rel32`)이 진다.
    "spadd_s": dict(arity=1, derives=set(), reads_cf=False,
                    preserves=set(ARITH_FLAGS), volatile=True),
    "spset_s": dict(arity=1, derives=set(), reads_cf=False,
                    preserves=set(ARITH_FLAGS), volatile=True),
    # ★§short-rep — REP 원소 하나의 페이서 청구 (`cyc_left -= 비용[ev]`).  인수 = 빌드 상수 (CPU_EV_REP_INS 부터의 순번).
    #   «효과» 만 있다 — 자리도 결과도 거절도 없고 호스트 플래그도 안 깬다 (lea).
    "pace_rep": dict(arity=1, derives=set(), reads_cf=False,
                     preserves=set(ARITH_FLAGS), volatile=True),
    # ── ★CR «쓰기» — 겹 한 벌 (`jit_helper_wrcr`).  자원 규칙(TLB ·
    #   디코드 캐시 CR 셋)이라 DSL 이 다시 적을 것이 아니다.  인수 = (CR 번호, 값).
    #   권한은 부르는 proc 이 세운다.  «효과» 만 있다 — 플래그도 안 건드린다.
    "wrcr":  dict(arity=2, derives=set(), reads_cf=False,
                  preserves=set(ARITH_FLAGS), volatile=True),
    # ★INVLPG — TLB 비우기.  인수 = 그 «선형 주소» (`lin(m)`, §invlpg-lin).  결과는 없다.
    "invlpg": dict(arity=1, derives=set(), reads_cf=False,
                   preserves=set(ARITH_FLAGS), volatile=True),
    # ★`lin(m)` (§invlpg-lin) — MEM 자리의 «선형 주소» 를 값으로 (세그 base + EA).  ★자리를 «읽지 않는다» — 접근도 세그먼트
    #   한계 검사도 없다 (INVLPG 의 피연산자).  그래서 계약에 읽기가 안 적힌다 (`expr` 의 Call 갈래가 인수를 평가하지 않는다).
    "lin":  dict(arity=1, derives=set(), reads_cf=False,
                 preserves=set(ARITH_FLAGS)),
    # ★DR 읽기/쓰기 — 별칭 규칙(DR4/5 · CR4.DE → #UD)이 겹 안이라 물러날 수
    #   있다.  읽기는 값도 낸다 (얼굴).
    "rddr":  dict(arity=1, results=1, bails=True, derives=set(), reads_cf=False,
                  preserves=set(ARITH_FLAGS), volatile=True),
    "wrdr":  dict(arity=2, bails=True, derives=set(), reads_cf=False,
                  preserves=set(ARITH_FLAGS), volatile=True),
    # ── ★기술자 적재 — LLDT/LTR.  걷기·적재·busy 되쓰기가 겹 한 벌.
    #   «물러날 수 있다»(`bails`): 걷다 폴트면 VM 이 낸다.  게이트는 부르는 proc 의 것.
    "lldt":  dict(arity=1, bails=True, derives=set(), reads_cf=False,
                  preserves=set(ARITH_FLAGS), volatile=True),
    "ltr":   dict(arity=1, bails=True, derives=set(), reads_cf=False,
                  preserves=set(ARITH_FLAGS), volatile=True),
    # ── ★셀렉터 «질의» — LAR/LSL/VERR/VERW/ARPL.  답은 **ZF** 이고 겹이
    #   c->rflags 에 직접 쓴다 (`derives={ZF}` — 호스트 플래그가 아니라 겹의 효과).
    #   LAR/LSL/ARPL 은 값도 낸다 (ZF=1 일 때만 뜻이 있다).  기술자 읽기가 #PF 면 물러난다.
    "lar":   dict(arity=1, results=1, bails=True, derives={"ZF"}, reads_cf=False,
                  preserves=set(ARITH_FLAGS) - {"ZF"}, volatile=True),
    "lsl":   dict(arity=1, results=1, bails=True, derives={"ZF"}, reads_cf=False,
                  preserves=set(ARITH_FLAGS) - {"ZF"}, volatile=True),
    "verr":  dict(arity=1, bails=True, derives={"ZF"}, reads_cf=False,
                  preserves=set(ARITH_FLAGS) - {"ZF"}, volatile=True),
    "verw":  dict(arity=1, bails=True, derives={"ZF"}, reads_cf=False,
                  preserves=set(ARITH_FLAGS) - {"ZF"}, volatile=True),
    # ★HLT — 겹이 «기다리고» 새 rip 을 낸다 (인수 = 다음 명령 주소).  권한은
    #   부르는 proc 이 앞에 세운다.  물러날 수 있다 (IF=0 · UI 정지 · 리셋 · 스핀 캡).
    #   플래그는 안 건드린다.
    "halt":   dict(arity=1, results=1, bails=True, derives=set(), reads_cf=False,
                   preserves=set(ARITH_FLAGS), volatile=True),
    # ── 비트 하나 (BT/BTS/BTR/BTC) — ★`preserves` 와 «미정의» 가 한 멤버에 ────
    #
    # CF 만 낸다.  ZF 는 **보존**되고(규격) OF/SF/AF/PF 는 미정의라 멤버가 `undef` 로
    # 선언한다.  셋째 상태와 미정의가 같은 자리에 서는 첫 부류다.
    "bt":  dict(arity=2, derives={"CF"}, reads_cf=False, preserves={"ZF"}),
    "bts": dict(arity=2, derives={"CF"}, reads_cf=False, preserves={"ZF"}),
    "btr": dict(arity=2, derives={"CF"}, reads_cf=False, preserves={"ZF"}),
    "btc": dict(arity=2, derives={"CF"}, reads_cf=False, preserves={"ZF"}),
    # ── 바이트 순서 뒤집기 — ★플래그를 하나도 안 건드린다 (`inv` 와 같은 자리) ──
    "bswap": dict(arity=1, derives=set(), reads_cf=False, preserves=set(ARITH_FLAGS)),
    # ── 비트 찾기 (BSF/BSR) — ★**목적지가 첫 인수**다 ───────────────
    #
    # 원천이 0 이면 결과는 «그 목적지 값 그대로» 이고 ZF=1 — 그래서 arity 가 2 다.
    # ZF 만 낸다.  나머지 다섯은 미정의라 멤버가 `undef` 로 선언한다 (`preserves`
    # 는 비었다 — «보존» 이 아니라 «미정의» 다).
    "bsf": dict(arity=2, derives={"ZF"}, reads_cf=False, preserves=set()),
    "bsr": dict(arity=2, derives={"ZF"}, reads_cf=False, preserves=set()),
    # ── ★★순수 «값» 연산자 (2026-09-09) — 족 프리미티브가 아니라 **`val` 산술**이다 ──
    #
    # 판정 기준 넷을 다 만족하는 것만 여기 온다 (`ARCHITECTURE.md` §4-a 의 규약이
    # 서는 근거): ① 순수하다 ② 결과가 하나다 ③ 폭을 자기가 안 정한다(자리가 정한다)
    # ④ 레지스터를 못박지 않는다.  하나라도 어기면 프리미티브다 (`/` `%` 는
    # RDX:RAX 를 물고 결과가 둘이고 #DE 로 폴트해서 셋을 어긴다).
    #
    # ★`asr` 을 «`sar`» 이라 부르지 «않는다».  `sar` 은 위 그룹-2 족이 이미 쓰는
    #   이름이고 **그쪽은 플래그를 낸다** — 같은 이름이 두 뜻이면 읽는 쪽이 문맥을
    #   보고 갈라야 하고, 그게 조용히 틀리는 자리다.
    # ★그리고 `>>` 를 산술로 «바꾸지» 않는다: 오늘 `>>` 는 SHR 이고 그 뜻으로 쓰인
    #   자리가 넷이다(`segload` 의 `fp >> (8*w)`).  뜻을 조용히 바꾸면 그 넷이 소리
    #   없이 달라진다.  ∴ 어느 쪽인지가 **소스에 보이게** 이름을 나눈다.
    # ★첫 소비자 = `bit.dsl` 의 BT 계열 MEM 폼.  SDM 상 비트 오프셋은 메모리
    #   베이스일 때 **부호 있는 값**이라(−2³¹…2³¹−1) 논리 시프트로는 주소가 어긋난다.
    "sext": dict(arity=1, bargs=1, derives=set(), reads_cf=False,
                 preserves=set(ARITH_FLAGS)),
    # ★`zext<w>` — `sext<w>` 의 쌍둥이 (첫 소비자 XLAT).  8·16 비트 GPR
    #   읽기는 «부분 적재»(`mov al,[…]`)라 상위가 잔재다 — 그 값을 주소 산술에
    #   넣으려면 넓히는 연산자가 소스에 보여야 한다.  `sext` 와 같은 넷을 만족한다.
    "zext": dict(arity=1, bargs=1, derives=set(), reads_cf=False,
                 preserves=set(ARITH_FLAGS)),
    "asr":  dict(arity=2, derives=set(), reads_cf=False,
                 preserves=set(ARITH_FLAGS)),
    # ── 플래그 ↔ 누산기 (LAHF/SAHF) ────────────────────────────────────────
    #
    # ★LAHF 는 플래그를 **읽어** AH 에 담는다 — 플래그를 하나도 «내지» 않으므로
    #   보존이 여섯이다.  SAHF 는 반대로 AH 에서 **다섯을 싣는다**(CF/PF/AF/ZF/SF);
    #   OF 는 SAHF 가 안 건드리므로 보존이다.
    # ★arity **0** — LAHF 는 AH 를 안 읽는다.  폭은 대입 대상이 준다
    #   (`smsw` 와 같은 모양).  1 로 두면 소스가 없는 읽기를 주장하게 되고,
    #   그 읽기가 죽은 적재로 새어 나온다 (§dead-load).
    "lahf": dict(arity=0, derives=set(), reads_cf=False, preserves=set(ARITH_FLAGS)),
    "sahf": dict(arity=1, derives={"CF", "PF", "AF", "ZF", "SF"}, reads_cf=False,
                 preserves={"OF"}),
    # ── 십진 보정 (AAA/AAS/DAA/DAS/AAD) — ★**들어오는 플래그가 «계산의 입력»** ──
    #
    # `flagop` 은 플래그를 쓰기만 하고 `setcc` 는 읽기만 한다.  여기는
    # 들어오는 AF(그리고 DAA/DAS 는 CF 도)가 보정 여부를 «정한다» — `rcl` 의
    # carry-in 과 같은 자리이고, 읽는 플래그가 CF 말고 **AF** 인 것이 처음이다.
    #
    # ★플래그는 여섯을 **다 낸다**.  SDM 은 이 부류의 OF(그리고 AAA/AAS 의 SF/ZF/PF)
    #   를 미정의로 두지만, 「미정의를 비결정으로 두지 않는다」가 우리 규칙이고
    #   정본이 그 무늬를 실측(markverify)으로 못박아 두었다 — 이관은 그 결정까지
    #   베낀다.  ∴ `derives` 가 여섯이고 `preserves` 는 비어 있다.
    # ── 나눗셈 (1-피연산자 DIV/IDIV) — ★**계산이 «거절» 할 수 있다** ─────────
    #
    # 나눗셈은 못 하는 입력이 있다 (제수 0 · 몫 넘침).  그때 x86 은 #DE 를 내고,
    # **아무 자리도 안 건드린 채** #DE 를 예약하고 빠져나간다 (호스트 `div/idiv`
    # 폼 `je_div_res_proc` — 겹은 없다).
    #
    # ★`refuses="<폴트>"` 가 그 사실이고 — ★★값이 **어느 폴트인가**를 말한다.
    #   백엔드는 이 프리미티브를 **문**으로 내린다:
    #   계산이 실패하면 자리에 **쓰기 전에** 빠져나간다.  #DE 는 폴트라 그 명령이
    #   «아무것도 안 한 것» 이어야 하고, 그 순서가 여기서 유도된다.
    #
    # ★플래그 — 규격은 여섯을 다 미정의로 두는데 우리는 **고정 무늬**를 낸다
    #   (SF/ZF/PF 지우고 AF 세우고 CF/OF 는 그대로).  근거는 실측(divprobe 777)과
    #   Cyrix 지문 사건이다 (div.dsl 머리말).  ∴ 규격의 사본이 아니라 **우리
    #   구현의 약속**이고, `imul` 의 §no-undef 보존과 같은 자리다.
    "divx":   dict(arity=3, results=2, refuses="DE",
                   derives={"AF", "SF", "ZF", "PF"}, reads_cf=False,
                   preserves={"CF", "OF"}),
    "idivx":  dict(arity=3, results=2, refuses="DE",
                   derives={"AF", "SF", "ZF", "PF"}, reads_cf=False,
                   preserves={"CF", "OF"}),
    # ★폭 1 — 피제수가 자리 하나(AX)라 arity 가 2 다.  결과는 여전히 둘(AL·AH).
    "divx8":  dict(arity=2, results=2, refuses="DE",
                   derives={"AF", "SF", "ZF", "PF"}, reads_cf=False,
                   preserves={"CF", "OF"}),
    "idivx8": dict(arity=2, results=2, refuses="DE",
                   derives={"AF", "SF", "ZF", "PF"}, reads_cf=False,
                   preserves={"CF", "OF"}),
    # ── 부호 확장 (CBW/CWDE/CWD/CDQ) — ★**플래그를 하나도 안 낸다** ───────────
    #
    # `sx`   : 아래 자리를 «넓혀» 같은 누산기의 넓은 자리로  (AL→AX · AX→EAX)
    # `sxhi` : 아래 자리의 **부호만** 위 자리에 펼친다        (AX→DX · EAX→EDX)
    #
    # ★보존이 여섯 전부다 — `inv`(NOT)와 같은 자리이고, 그러면 커밋 마스크가 비어
    #   낼 코드가 없다.  퇴화가 규칙에서 그냥 나온다.
    # ★★단 `sxhi` 는 **호스트 형태가 EFLAGS 를 깬다** (SAR/SHR 을 쓴다).  그건
    #   의미론이 아니라 emit 의 사실이라 `PRIM_EMIT` 이 든다 (`clobbers_flags`).
    #   손으로 쓴 정본의 `jit_flush_flags` 가 그것이다.
    "sx":   dict(arity=1, derives=set(), reads_cf=False,
                 preserves=set(ARITH_FLAGS)),
    # ── 폭 확장 (MOVZX/MOVSX) — ★`zx` 가 여기서 처음 선다 ──────────────
    #
    # ★`sx` 와 «같은 프리미티브» 다 — 상위 비트에 무엇이 들어가는지만 다르다.
    #   그래서 `sx` 를 MOVSX 가 그대로 쓴다: 「아래 폭의 값을 부호로 채워 넓힌다」는
    #   CBW 와 MOVSX 에서 같은 규칙이고, 그 사실이 «둘째 사본이 없다» 로 나온다.
    # ★`zx` 는 `alu2` 의 `mov` 와 헷갈리기 쉽다.  갈리는 자리는 **폭**이다:
    #   `mov` 는 두 자리의 폭이 같을 때의 이동이고, 폭이 다르면 상위 비트가
    #   «선택» 이라 언어가 이름을 붙여야 한다.
    "zx":   dict(arity=1, derives=set(), reads_cf=False,
                 preserves=set(ARITH_FLAGS)),
    "sxhi": dict(arity=1, derives=set(), reads_cf=False,
                 preserves=set(ARITH_FLAGS)),
}

INFIX_PRIM = {"+": "add", "-": "sub", "&": "and", "|": "or", "^": "xor"}

WIDTHS = (1, 2, 4)
WIDTHS_PROC = (1, 2, 4, 6, 8)   # §proc — 잎으로 접히는 폭까지

# ★**검사 축 ≠ 생성 축**.  아래는 «검사» 축이다 — 의미론이 갈리는 것만 센다.
#   `reg_slot`(0..7)은 여기 «없다»: 어느 레지스터인지가 의미론을 안 바꾼다.  그건
#   생성 축이다.
GENERATION_ONLY = ("reg_slot",)

# ── import 타입 ────────────────────────────────────────────────
#
# ★`use` 가 이 표의 이빨이다.  값이 «어디에 꽂힐 수 있나» 를 타입이 정하므로
#   `MEM<w>[reg]` 나 `GPR<w>[disp]` 가 문법이 아니라 **타입**으로 거절된다.
#
#   여기 없는 이름은 거절한다 — 새 타입은 이 표에 «먼저» 선다.
# ★★구멍 타입은 **소스가 선언한다** (`dsl/types.dsl`).  이 사전은 **비어서 시작하고** Checker 가 프로그램의 newtype
#   선언으로 채운다 — 선언이 하나도 없으면 「알 수 없는 구멍 타입」으로 죽는다
#   (조용히 도는 것보다 낫다).
IMPORT_TYPES = {}

# ── 값 파라미터 타입 ────────────────────────────────
#
# ★번역 타임 인수의 «타입» 이다.  둘의 차이가 곧 셰이프의 차이다:
#   `opnd_index` — 인코딩이 «적은» 자리의 번호.  런타임 `lop_t` 로 온다.
#   `gpr_num`    — 명령이 **못박은** 레지스터의 번호 (암묵 자리).  ★인코딩에
#                  없으므로 런타임 인수가 아니라 **빌드 상수**다.  x86 의
#                  1-피연산자 곱셈이 AL/AX/EAX 와 DX/EDX 를 그렇게 갖는다.
# 값이 «어디에 꽂힐 수 있나» 는 여기 적힌 타입이 정한다 (IMPORT_TYPES 와 같은 이빨).
VPARAM_TYPES = {
    "opnd_index": dict(val_ty="int",      fixed=False),
    "gpr_num":    dict(val_ty="reg_slot", fixed=True),
}

# 산술 피연산자가 될 수 있는 import 타입.  ★`reg_slot`·`imm_val` 은 아니다 —
# 전자는 «어느 자원인가», 후자는 «코드 안의 값» 이라 EA 산술에 섞이면 층이 샌다.
# ★★`offset` 은 불투명 **식별자**다 — 산술에 섞이면 층이 샌다.  `int` 자리에 놓이는
#   것만 허용하고 그 밖에서는 거절한다.
ARITH_TYPES = ("disp_val", "shift_amt")

# ── 특수화 ────────────────────────────────────────────────────────────────
class Spec:
    """빌드 타임 인수 한 벌 (번역 시점이 아니라 «빌드» 시점에 정해지는 값)."""

    def __init__(self, bind):
        self.bind = bind            # param name -> ('width',n) | ('fam',fam,mem) | ('shape',s)

    def label(self):
        parts = []
        for k, v in self.bind.items():
            parts.append("%s=%s" % (k, v[2] if v[0] == "fam" else v[1]))
        return "(" + ", ".join(parts) + ")"



def axis_values(prog_families, prog_axes, p):
    """파라미터 하나의 «검사» 축 값 목록."""
    if p.type_name == "width":
        # ★폭도 «부분집합» 을 갖는다.  IMUL 2/3-피연산자는 x86 에
        #   바이트 폼이 없고, 그 사실을 방어 코드가 아니라 축의 부재로 말한다.
        #   ★그냥 두면 백엔드가 w=1 특수화를 «만들어» 호스트 인코딩이 조용히
        #   어긋난다 (je_imul_rri 는 w=1 을 32비트 폼으로 낸다).
        # ★§proc — proc 의 폭 축은 6·8(먼 포인터·m64)도 받는다: proc 은 폭으로 호스트 인코딩을 안 낸다 (잎으로 접는다).
        ws = WIDTHS_PROC if getattr(p, "proc", False) else WIDTHS
        if p.subset:
            for n in p.subset:
                if n not in ws:
                    raise DslError("폭 축에 `%s` 는 없다 (%s)" % (n, "·".join(str(w) for w in ws)), p.tok)
            return [("width", w) for w in ws if w in p.subset]
        return [("width", w) for w in ws]
    if p.type_name in prog_families:
        fam = prog_families[p.type_name]
        # ★family 에는 «부분집합» 이 없다 — 백엔드 일곱 자리가 `fam.members` 전부를
        #   돈다.  받아 두고 무시하면 `{e|ne}` 를 적은 proc 이 열여섯을 굽는다 (실측
        #   2026-09-11, LOOPE) — 조용히 다른 것이 되므로 **거절**한다.
        if p.subset:
            raise DslError("family `%s` 에는 부분집합을 못 쓴다 — 멤버를 고르려면 "
                           "family 를 따로 선언한다" % fam.name, p.tok)
        return [("fam", p.type_name, m.name) for m in fam.members]
    if p.type_name in prog_axes:
        ax = prog_axes[p.type_name]
        cases = [c.name for c in ax.cases]
        if p.subset:
            for nm in p.subset:
                if nm not in cases:
                    raise DslError("축 `%s` 에 경우 `%s` 가 없다" % (ax.name, nm), p.tok)
            cases = [c for c in cases if c in p.subset]
        return [("case", c, p.type_name) for c in cases]
    raise DslError("알 수 없는 파라미터 타입 `%s`" % p.type_name, p.tok)


def _arith_ty(is_cmp, *vs):
    """산술·비교의 결과 타입.

    ★★한쪽이라도 «런타임 값»(`val`)이면 결과도 `val` 이다 — 빌드 상수끼리만
      접힌다.  이 한 줄이 「구운 값」과 「나가는 코드가 만드는 값」을 가른다."""
    if any(v.ty == "val" for v in vs):
        return "val"
    return "bool" if is_cmp else "int"


def enumerate_specs(prog_families, prog_axes, params):
    names, valsets = [], []
    for p in params:
        if p.binding != "build":
            continue
        if p.type_name in GENERATION_ONLY:
            continue                     # 생성 축 — 의미론이 안 갈린다
        names.append(p.name)
        valsets.append(axis_values(prog_families, prog_axes, p))
    out = []

    def rec(i, acc):
        if i == len(names):
            out.append(Spec(dict(acc)))
            return
        for v in valsets[i]:
            acc[names[i]] = v
            rec(i + 1, acc)
            del acc[names[i]]

    rec(0, {})
    return out


# ── 값 ────────────────────────────────────────────────────────────────────
class Val:
    """검사 시점의 값.  const 가 None 이 아니면 «빌드 타임 상수» 다."""
    __slots__ = ("ty", "const", "operand", "mut")

    def __init__(self, ty, const=None, operand=None, mut=False):
        self.ty = ty                # 'int'|'bool'|'fam'|'case'|'place'|'frag'|import 타입
        self.const = const
        self.operand = operand      # ('fam', name, member) 또는 자리/ import 서술자
        # ★`var` 만 참이다.  `let` 재대입을 «거절» 하려면 검사기가 둘을 갈라야 한다 —
        #   뜻이 다르면 표기도 다르다.
        self.mut = mut


# ── 자리 레인 proc 몸 한 특수화의 분석 결과 ──────────────────────────────────────────────
class OpContract:
    def __init__(self, op, spec):
        self.op = op
        self.spec = spec
        self.reads = []             # 순서 있는 자원 읽기
        self.writes = []            # 순서 있는 자원 쓰기
        self.may_fault = []         # (자원, where, mode) — 순서가 계약이다 (③)
        self.accesses = []          # ★자원 접근을 «모드» 로 — R | W | RW (⑦)
        self.raises = []            # ★순서가 계약이다 (③)
        # ★「이 경로가 그 경우를 안 낸다」 — 폴트 목록과 «따로» 둔다.
        self.unmodeled = []
        self.commits = []           # commit 진입점 where
        self.holes = []             # 코드 «안» 의 값 — 자원이 아니다
        # ★import — 인스턴스는 «호출 지점마다» 생긴다: `operand` 를 둘 부르면 `reg` 도 둘이다.
        self.imports = []
        self.imp_keys = set()
        # ★인스턴스 → 그 인라인 호출의 «값 인수».  백엔드가 「이 구멍은 어느 피연산자의
        #   것인가」를 **순서 가정 없이** 알아야 한다 (번호는 컴파일러가 유도한다).
        self.inst_args = {}
        self.axes_read = set()      # 이 특수화가 «실제로 본» 축 (구별 세기용)
        self.flags_derived = set()
        self.flags_undef = {}       # flag -> ('assign', 식) | ('keep', None)
        # ★★rip 의 «끝» 셋 — 한 몸이 여럿을 가질 수 있다 (`stos_run` 은 DONE+AGAIN).
        #   `advances_rip` 은 「`done` 을 지났다」가
        #   아니라 **「번역기가 rip 을 올린다」**다 — `done` 에 닿았어도 몸이 rip 자리
        #   (`BRANCH`/`IPVAL`)에 «썼으면» 번역기는 안 올린다 (jcc 가 그렇다).  그래서
        #   `sets_rip` 이 따로 있고, `advances_rip` 은 몸 끝에서 그것으로 정정된다.
        #   ★셋 다 거짓 = 끝까지 못 가는 몸 (`raise` 뿐인 UD) — 소비자(JIT)가 «여기서
        #   끊는다» 를 이것에서 유도한다.  손으로 적는 자리가 없다.
        self.advances_rip = False   # done 에 닿았고 rip 을 안 썼다 = 번역기가 RIP 을 올린다
        self.sets_rip = False       # rip 자리(`BRANCH`/`IPVAL`)에 썼다 = 이 몸이 rip 을 정했다
        self.repeats = False        # again 을 지났다 = rip 그대로 같은 자리로 (REP)
        # ★자리의 «전진» (D 단, string).  되쓰기와 **따로** 싣는다 — 되쓰기는 계산의
        #   결과가 자리에 들어가는 것이고 이것은 자리의 «주소가» 바뀌는 것이라,
        #   한 목록에 뭉치면 소비자가 둘을 구별할 수 없다.
        self.advances = []


class Checker:
    _src = '?'
    def __init__(self, prog):
        self.prog = prog
        # ★«지금 family 멤버 본문 안인가».  멤버 본문은 **그 명령의 의미론 그
        #   자체**라 거기 나온 연산자가 x86 플래그를 낸다.  같은 `+` 라도 `fn`
        #   본문(주소 산술 등)의 것은 게스트 플래그를 안 낸다 — 그 둘을 가르는
        #   것이 이 값이다.  중첩되므로 계수기다.
        self._in_member = 0
        self.axes = {a.name: a for a in prog.axes}
        self.fns = {f.name: f for f in prog.fns}
        self.families = {f.name: f for f in prog.families}
        # ── 타입 선언 두 갈래 ────────────────────────────────────────
        # ★★newtype (`type reg_slot = int;`) 은 **구멍 타입을 «내린다»** —
        #   전에는 `IMPORT_TYPES` 라는 고정표에 숨어 있던 것이 소스로 나온다.
        #   표현(`int` / `int<w>` / `->int`)이 옛 `form`·`warg` 두 칸을 대신한다:
        #   화살표가 「코드가 꽂힌다」를, 타입 파라미터가 「폭을 받는다」를 말한다.
        #   ★구조적 별칭이 «아니다»: 이름이 여전히 정체를 지므로 「어디에 꽂힐 수
        #     있나」(`IDX_TYPE`)의 이빨이 그대로 산다.
        decl_h = {}
        for t in getattr(prog, "types", []):
            if t.repr_ is None:
                continue
            if t.name in decl_h:
                raise DslError("`type %s` 를 두 번 정의한다" % t.name, t.tok)
            frag, wexp = t.repr_
            # ★★`form` 셋: value · frag · **opaque**.
            #   opaque = 「DSL 이 안을 안 본다 — 정보 전달 식별자」.  frag(`->int`) 는
            #   지금 선언하는 타입이 없다.
            form = "opaque" if frag == "opaque" else ("frag" if frag else "value")
            decl_h[t.name] = dict(form=form,
                                  warg=bool(t.bparams), use=t.name)
        if decl_h:
            # ★소스가 선언했으면 **그것이 정본**이다 — 고정표를 «덧대지» 않는다.
            #   덧대면 둘이 갈릴 수 있고, 그게 이 언어가 없애려는 형태다.
            IMPORT_TYPES.clear()
            IMPORT_TYPES.update(decl_h)

        # ★레코드 타입 — 빌드 인수에 의존하는 «구멍의 시그니처» (D 단).
        # ★★이름이 겹치면 **거절한다**.  파라미터 타입 자리는 구멍 타입을
        #   «먼저» 보므로, 같은 이름을 쓰면 사용자 정의가 조용히 지고 저 아래에서
        #   엉뚱한 에러가 난다 (실측: `.reg` 를 여기서 쓸 수 없다).
        # ★자원의 선언 — `make_place` 의 갈래가 여기로 왔다 (D 단).
        # ★이름 있는 빌드 상수 — 소스가 선언한다 (플래그 비트 등).
        self.consts = {}
        for cd in getattr(prog, "consts", []):
            if cd.name in self.consts:
                raise DslError("`const %s` 를 두 번 정의한다" % cd.name, cd.tok)
            self.consts[cd.name] = cd.value

        # ── ★런타임 «그릇» 대응표 ──────────────────────────────────
        #
        # 「이 타입이 C 쪽에 무엇으로 실려 오나」.  ★검사는 둘이다:
        #   ①이름이 실재하는 타입인가  ②leaf 타입이 «빠짐없이» 그릇을 갖는가
        self.carriers = {}
        for cd in getattr(prog, "carriers", []):
            if cd.name in self.carriers:
                raise DslError("`carrier %s` 를 두 번 적었다" % cd.name, cd.tok)
            self.carriers[cd.name] = cd
        for cd in getattr(prog, "carriers", []):
            # ★`bool` 은 **원시 이름**이라 `type` 선언이 없다 — 필드 타입 검사가
            #   이미 같은 예외를 두고 있다 (아래 `fl.type_name != "bool"`).  그릇을
            #   붙이는 것은 「그 원시가 몇 바이트로 실려 오나」를 적는 일이고,
            #   `carrier reg_slot = u8` 과 층이 같다.
            if cd.name not in IMPORT_TYPES and cd.name != "bool":
                raise DslError("`carrier %s` — 그런 타입이 없다 (`types.dsl` 을 봐라)"
                               % cd.name, cd.tok)
            for fl in (cd.fields or []):
                if fl.type_name not in IMPORT_TYPES and fl.type_name != "bool":
                    raise DslError("그릇 `%s` 의 필드 `%s` 의 타입 `%s` 가 없다"
                                   % (cd.name, fl.name, fl.type_name), fl.tok)
        if self.carriers:
            miss = [t for t in IMPORT_TYPES if t not in self.carriers]
            if miss:
                raise DslError("그릇이 없는 타입: %s — `types.dsl` 의 `carrier` 표에 "
                               "적어야 조립기가 그 인자를 나를 수 있다"
                               % ", ".join(sorted(miss)), None)

        self.pdecls = {}
        for pd in getattr(prog, "places", []):
            if pd.name in self.pdecls:
                raise DslError("`place %s` 를 두 번 선언한다" % pd.name, pd.tok)
            self.pdecls[pd.name] = pd

        self.rtypes = {}
        for t in getattr(prog, "types", []):
            if t.repr_ is not None:
                continue                      # newtype — 위에서 처리했다
            if t.name in self.rtypes:
                raise DslError("`type %s` 를 두 번 정의한다" % t.name, t.tok)
            for tab, what in ((IMPORT_TYPES, "구멍 타입"),
                              (self.axes, "축 이름"), (self.families, "계열 이름")):
                if t.name in tab:
                    raise DslError(
                        "`type %s` — 그 이름은 이미 %s 이다.  파라미터 타입 "
                        "자리가 그쪽을 «먼저» 보므로 이 정의는 조용히 진다.  "
                        "다른 이름을 써라 (관례: `<쓰는 곳>_h`)" % (t.name, what),
                        t.tok)
            if t.name in ("width", "place"):
                raise DslError("`type %s` — 그 이름은 언어가 쓴다" % t.name, t.tok)
            self.rtypes[t.name] = t

        # ── ★필드 타입은 «leaf» 여야 한다 — 중첩 금지 ────
        #
        # 바인딩이 «(피연산자, 필드)» 2 단이다.  레코드가 레코드를 물면 `o.a.b` 가
        # 되어 그 표현으로 못 닿는다.  ★오늘 실측 중첩은 **0** 이고 그건 우연이
        # 아니다: 복합 타입은 «불투명» 이고 그 안은 레시피의 것이다.
        # ∴ 그 결정이 깨지는 순간 **컴파일이 멈추게** 한다 — 조용히 표현 못 하는
        # 것보다 낫다.  필요해지면 그때 `field` 를 경로로 넓히면 되고, 그 시점엔
        # 「언어 표면이 늘었다」는 신호가 같이 와 있을 것이다.
        for t in self.rtypes.values():
            for fl in (t.fields or []):
                if fl.type_name in self.rtypes:
                    raise DslError(
                        "`%s.%s` 의 타입 `%s` 가 **레코드**다 — 필드 타입은 leaf 여야 "
                        "한다.  바인딩이 «(피연산자, 필드)» 2 단이라 `o.%s.…` 에 못 "
                        "닿는다.  복합이 필요하면 «불투명 타입 + 레시피» 로 간다"
                        % (t.name, fl.name, fl.type_name, fl.name), fl.tok)
                if fl.type_name not in IMPORT_TYPES:
                    raise DslError(
                        "`%s.%s` 의 타입 `%s` 를 모른다 — `types.dsl` 의 leaf 타입이어야 "
                        "한다" % (t.name, fl.name, fl.type_name), fl.tok)
        for f in prog.families:
            seen = set()
            for m in f.members:
                if m.name in seen:
                    raise DslError("family `%s` 에 멤버 `%s` 가 두 번" % (f.name, m.name), m.tok)
                seen.add(m.name)
        self.errors = []
        self.fn_contracts = {}
        self.imp_used = set()
        self.inline_n = 0
        self.cur_inst = 0
        self.res_lets = {}
        self.axes_read = set()
        self.spec_params = set()

    # ── 에러 수집 ────────────────────────────────────────────────────────
    def err(self, msg, node, spec=None):
        where = node.where() if hasattr(node, "where") else "<?>"
        tag = (" 특수화 %s 에서" % spec.label()) if spec is not None else ""
        self.errors.append("%s:%s %s" % (where, tag, msg))

    # ── 진입점 ───────────────────────────────────────────────────────────
    def run(self):
        """전 자리 레인 proc × 전 특수화를 돈다.  결과: {이름: [(Spec, OpContract)]}.

        ★그리고 **fn 도 «독립» 으로 검사한다** — 자리 레인 proc 이 없는 파일도 아무것도
        안 돌린 채 «통과» 하지 않게.  결과는 `self.fn_contracts` 에."""
        result = {}
        self.check_families()
        for op in self.prog.place_procs:
            self.check_op_params(op)
            specs = enumerate_specs(self.families, self.axes, op.params)
            per = []
            for sp in specs:
                ctr = self.check_op(op, sp)
                per.append((sp, ctr))
            result[op.name] = per
        for fn in self.prog.fns:
            self.check_fn_params(fn)
            specs = enumerate_specs(self.families, self.axes, fn.bparams)
            self.fn_contracts[fn.name] = [(sp, self.check_fn(fn, sp)) for sp in specs]
        return result

    @staticmethod
    def expr_results(e):
        """이 식이 내는 결과의 수.  프리미티브 표가 정한다 (기본 1)."""
        # ★튜플은 «항의 수» 다 — 계산이 아니라 값 여럿이다.
        if isinstance(e, A.Tuple):
            return len(e.items)
        if isinstance(e, A.Call) and isinstance(e.fn, A.Name) and e.fn.id in PRIMS:
            return PRIMS[e.fn.id].get("results", 1)
        return 1

    # ── ④ 플래그 전수 검사 ──────────────────────────────────
    @staticmethod
    def flag_write_rhs(e):
        """계산 없는 `FLAG.x = …` 의 우변으로 «허용된» 모양인가.

        `0` · `1` · `~FLAG.<any>` 셋.  ★이 셋이 곧 세 호스트 형태다 (AND · OR ·
        XOR) — 언어의 축과 emit 의 축이 여기서 정확히 겹친다."""
        if isinstance(e, A.IntLit):
            return e.val in (0, 1)
        if isinstance(e, A.Unary) and e.op == "~" \
                and isinstance(e.arg, A.Field) and isinstance(e.arg.base, A.Name) \
                and e.arg.base.id == "FLAG":
            return True
        return False

    @classmethod
    def pure_flag_expr(cls, e):
        """**플래그와 상수만**으로 된 술어 식인가 — 자리가 하나도 안 나온다.

        ★이게 「계산이 아니다」의 판정이다.  `FLAG.CF | FLAG.ZF` 의 `|` 는 `or`
          프리미티브가 **아니다** — 자원을 안 읽고 플래그도 안 내므로 ④ 가
          말할 것이 없다.  **문맥이 어휘를 정한다**: 같은 `|` 가 자리를 물면
          프리미티브이고, 플래그만 물면 술어다.
        ★`||`/`&&` 가 언어에 없는 것이 여기서 값을 한다 — 플래그가 0/1 이라
          `|`/`&` 가 곧 논리이고, 단락 평가라는 «다른 의미» 가 섞일 자리가 없다."""
        if isinstance(e, A.IntLit):
            return True
        if isinstance(e, A.Field) and isinstance(e.base, A.Name) and e.base.id == "FLAG":
            return True
        if isinstance(e, A.Unary) and e.op in ("!", "~"):
            return cls.pure_flag_expr(e.arg)
        if isinstance(e, A.Binary) and e.op in ("|", "&", "^", "==", "!="):
            return cls.pure_flag_expr(e.lhs) and cls.pure_flag_expr(e.rhs)
        return False

    @classmethod
    def member_is_pure_flag(cls, m):
        """이 멤버가 **프리미티브를 하나도 안 쓰는가** — 「계산이 없다」의 판정.

        두 모양이 있고 서로 «짝» 이다 — 하나는 플래그를 쓰고 하나는 읽는다:
          · `FLAG.x = 0|1|~FLAG.y`       — 플래그가 곧 산출물   (CLC 류)
          · `d = <순수 플래그 술어 식>`   — 플래그를 읽어 자리에  (SETcc)

        ★④ 는 「플래그는 연산자에서 유도된다」이고, 그 규칙이 성립하려면 유도할
          **연산이 있어야** 한다.  이 둘에는 없다.  ∴ 「계산이 없을 때만」이 ④ 를
          **깨지 않고** 넓히는 유일한 자리다.  계산이 있는데 손으로도 쓰면 그건 같은
          사실의 둘째 사본이고, 그때는 여전히 거절된다."""
        for st_ in m.body:
            if isinstance(st_, A.Assign) and isinstance(st_.target, A.Field) \
                    and isinstance(st_.target.base, A.Name) and st_.target.base.id == "FLAG":
                continue
            if isinstance(st_, A.Assign) and isinstance(st_.target, A.Name) \
                    and cls.pure_flag_expr(st_.expr):
                continue
            return False
        return bool(m.body)

    def member_prim(self, m):
        """멤버 본문이 쓰는 프리미티브 이름과 `undef` 선언 목록.

        ★한 연산자여야 한다 — 복합식에는 x86 플래그 규칙이 «하나» 로 정해지지 않는다."""
        prim, decls = None, []
        pure_flag = self.member_is_pure_flag(m)
        for st_ in m.body:
            if isinstance(st_, A.Assign) and isinstance(st_.target, A.Field) \
                    and isinstance(st_.target.base, A.Name) and st_.target.base.id == "FLAG":
                if not isinstance(st_.expr, A.Undef):
                    if not pure_flag:
                        self.err("family 멤버의 FLAG 대입은 `undef` 선언만 쓴다 — "
                                 "계산되는 효과는 «연산자에서 유도» 한다 (④).  "
                                 "★직접 쓰기는 «계산이 하나도 없는» 멤버에서만 "
                                 "된다 (그때는 플래그가 곧 산출물이다)", m)
                    elif not self.flag_write_rhs(st_.expr):
                        # ★우변을 **셋으로 못박는다**: `0` · `1` · `~FLAG.x`.
                        #   x86 의 다섯(CLC/STC/CMC/CLD/STD)이 하는 것이 그 전부이고,
                        #   넓게 두면 「플래그 대입이 계산을 숨기는」 판이 표현
                        #   가능해진다 — 그때 ④ 가 새로 샌다.  방어 코드가
                        #   아니라 **문법의 부재**로 막는다.
                        self.err("계산 없는 FLAG 직접 쓰기의 우변은 `0` · `1` · "
                                 "`~FLAG.x` 셋뿐이다", m)
                    continue
                decls.append((st_.target.name, st_.expr, m.tok))
                continue
            e = st_.expr if isinstance(st_, (A.Assign, A.ExprStmt, A.MultiAssign)) \
                else None
            if e is None:
                self.err("family 멤버에는 «자리 대입» · `flags(…)` · `FLAG.x = undef…` "
                         "만 온다", m)
                continue
            # ★계산이 없는 멤버의 자리 대입 — 우변이 순수 플래그 술어다.
            #   프리미티브가 없으므로 ④ 가 말할 것도 없다 (플래그를 안 낸다).
            if pure_flag and self.pure_flag_expr(e):
                continue
            if isinstance(e, A.Call) and isinstance(e.fn, A.Name) and e.fn.id == "flags":
                if len(e.args) != 1:
                    self.err("`flags` 는 인수 하나다", m)
                    continue
                e = e.args[0]
            p2 = self.expr_prim(e, m)
            if p2 is None:
                continue
            if prim is not None:
                self.err("`%s` 가 프리미티브를 둘 이상 쓴다 — 유도할 플래그 규칙이 "
                         "하나로 정해지지 않는다 (④)" % m.name, m)
                continue
            prim = p2
        return prim, decls

    def expr_prim(self, e, m):
        """식 하나가 «프리미티브 한 번» 적용인가 (아니면 None; 복합이면 에러)."""
        if isinstance(e, A.Name):
            return None                      # 자리 하나 — 연산자 없음 (MOV)
        if isinstance(e, A.Tuple):
            # ★값 여럿이 자리에서 곧바로 온다 — 계산이 아니다.  항이 전부
            #   «자리 하나» 여야 한다: 튜플 안에 계산을 숨기면 플래그 규칙이 하나로
            #   안 정해진다 (④ 가 막는 그것).
            for x in e.items:
                if not isinstance(x, A.Name):
                    self.err("튜플 우변의 항은 «자리 하나» 여야 한다 — 계산을 "
                             "숨기면 플래그 규칙이 유도되지 않는다 (④)", m)
            return None
        if isinstance(e, A.Binary):
            if e.op not in INFIX_PRIM:
                self.err("연산자 `%s` 로는 x86 플래그 규칙이 유도되지 않는다" % e.op, m)
                return None
            if isinstance(e.lhs, (A.Binary, A.Unary, A.Call)) or \
               isinstance(e.rhs, (A.Binary, A.Unary, A.Call)):
                self.err("프리미티브 «한 번» 적용이어야 한다 — 복합식에는 유도할 "
                         "플래그 규칙이 하나로 정해지지 않는다 (④)", m)
                return None
            return INFIX_PRIM[e.op]
        if isinstance(e, A.Call) and isinstance(e.fn, A.Name) and e.fn.id in PRIMS:
            if len(e.args) != PRIMS[e.fn.id]["arity"]:
                self.err("`%s` 는 인수 %d 개다" % (e.fn.id, PRIMS[e.fn.id]["arity"]), m)
                return None
            return e.fn.id
        self.err("family 멤버의 식은 프리미티브 한 번 적용이거나 자리 하나여야 한다", m)
        return None

    def check_families(self):
        for f in self.prog.families:
            # ★인수 «0» 은 정상이다 — 자리가 하나도 없는 셰이프가 있다
            #   (CLC/STC/CMC/CLD/STD 는 플래그 자체가 산출물이다).  family 의
            #   규칙은 「인수 이름을 **한 번** 선언한다」이지 「인수가 있어야
            #   한다」가 아니다 — 0 개를 한 번 선언한 것도 그 규칙을 지킨다.
            #   ★`sx` 는 «자리» 가 0 이지만 멤버는 여전히 인수를 받는다 (암묵
            #   자리를 넘긴다).  여기는 넘길 것이 아예 없다.
            _ = f.formals
            for m in f.members:
                # ★빈 본문은 «아무것도 안 한다» 다 — WBINVD/INVD (캐시를 모형화하지 않는다).
                #   proc 몸이 게이트·`done` 을 들고 멤버는 효과만 말하므로 0 도 뜻이 있다.
                if not m.body:
                    continue
                for st_ in m.body:
                    e = st_.expr if isinstance(st_, (A.Assign, A.ExprStmt,
                                                     A.MultiAssign)) else None
                    tgts = ([st_.target] if isinstance(st_, A.Assign)
                            else list(st_.targets) if isinstance(st_, A.MultiAssign)
                            else [])
                    tnames = [n for t in tgts if isinstance(t, A.Name)
                              for n in free_names(t)]
                    for nm in (free_names(e) if e is not None else []) + tnames:
                        if nm not in f.formals:
                            self.err("`%s` 의 본문이 family 인수가 아닌 이름 `%s` 를 쓴다"
                                     % (m.name, nm), m)
                prim, decls = self.member_prim(m)
                declared = {}
                for (fl, und, tk) in decls:
                    if fl not in ARITH_FLAGS:
                        self.err("`%s` 는 산술 플래그가 아니다 (CF/PF/AF/ZF/SF/OF)" % fl, m)
                        continue
                    if fl in declared:
                        self.err("`FLAG.%s` 가 두 번 선언됐다" % fl, m)
                    declared[fl] = und
                if prim is None:
                    if declared:
                        self.err("`%s` 는 연산자가 없어 플래그를 내지 않는데 "
                                 "`undef` 선언이 있다" % m.name, m)
                    continue
                derives = PRIMS[prim]["derives"]
                # ★플래그의 상태는 **셋**이다: 유도된다 · 보존된다 · 미정의다.
                #   ④ 가 요구하는 것은 「셋 중 하나로 설명되는가」이다.
                preserves = PRIMS[prim].get("preserves", set())
                # ★넷째 상태: «조건부로 유도».  「설명됐다」로 세되 `derives` 와는
                #   구별해 둔다 — 헬퍼가 조건을 코드로 내고, 조건이 거짓일 때만
                #   오라클 마스크를 세운다.
                cond_der = set(PRIMS[prim].get("derives_when", {}))
                missing = [fl for fl in ARITH_FLAGS
                           if fl not in derives and fl not in preserves
                           and fl not in cond_der and fl not in declared]
                if missing:
                    self.err("★④ 전수 검사: `%s` 가 내는 플래그 중 %s 가 "
                             "유도되지도 보존되지도 `undef` 로 선언되지도 않았다 — "
                             "저작하려면 표시가 있어야 빠져나갈 수 있다"
                             % (m.name, "/".join(missing)), m)
                over = [fl for fl in declared if fl in derives or fl in cond_der]
                if over:
                    self.err("`%s` 의 %s 는 연산자 `%s` 가 이미 유도한다 — "
                             "`undef` 선언이 유도를 덮으면 오라클이 그 비트를 "
                             "조용히 그만 비교한다"
                             % (m.name, "/".join(over), prim), m)
                kept = [fl for fl in declared if fl in preserves]
                if kept:
                    self.err("`%s` 의 %s 는 연산자 `%s` 가 **보존**한다 — `undef` 로 "
                             "선언하면 「안 바뀐다」를 「마음대로 바뀐다」로 낮춘다.  "
                             "그 둘은 오라클에 반대로 작용한다 (계속 비교 ↔ 그만 비교)"
                             % (m.name, "/".join(kept), prim), m)

    # ── 자리 레인 proc 파라미터 정합성 ───────────────────────────────────────────────
    def check_op_params(self, op):
        seen = {}
        for p in op.params:
            if p.name == "_":
                continue        # ★자리표시자는 여럿일 수 있다
            if p.name in seen:
                self.err("파라미터 `%s` 가 두 번" % p.name, p)
            seen[p.name] = p
        for p in op.params:
            if p.binding == "translate" and p.name == "_":
                continue        # ★안 만지는 피연산자 자리 — 이름도 타입도 없다
            # ★번역 파라미터는 «구멍» 이다 — 레코드 타입이 그 묶음이다 (D 단).
            if p.binding == "translate" and (p.type_name in self.rtypes
                                             or p.type_name in IMPORT_TYPES):
                continue
            if p.type_name not in ("width",) and p.type_name not in self.families \
                    and p.type_name not in self.axes:
                self.err("알 수 없는 파라미터 타입 `%s`" % p.type_name, p)

    def check_fn_params(self, fn):
        """★fn 의 «빌드» 축과 **값 파라미터의 타입**을 본다.

        ★값 파라미터는 번역 타임 인수라 축이 아니지만 그 «타입» 은 센다 — 타입이
        실제로 일을 한다: `gpr_num`
        은 `GPR<w>[…]` 에 꽂힐 수 있고 `opnd_index` 는 못 꽂힌다.  안 세면 오타가
        조용히 «불투명한 정수» 로 먹힌다."""
        seen = set()
        for p in fn.bparams + fn.vparams:
            if p.name in seen:
                self.err("파라미터 `%s` 가 두 번" % p.name, p)
            seen.add(p.name)
        for p in fn.bparams:
            if p.type_name not in ("width",) and p.type_name not in self.families \
                    and p.type_name not in self.axes:
                self.err("알 수 없는 빌드 축 타입 `%s`" % p.type_name, p)
        for p in fn.vparams:
            if p.type_name in self.rtypes or p.type_name in IMPORT_TYPES:
                continue                # ★구멍 (묶음이면 레코드)
            if p.type_name not in VPARAM_TYPES:
                self.err("알 수 없는 값 파라미터 타입 `%s` — %s 뿐이다 "
                         "(레코드 타입도 온다)"
                         % (p.type_name, " · ".join(sorted(VPARAM_TYPES))), p)

    # ── 자리 레인 proc 몸 한 특수화 ─────────────────────────────────────────────────────
    # ── ⑦ 접근 모드 유도 + 병합 합법성 ─────────────────────────────
    #
    # ★같은 자원이 읽기·쓰기 «양쪽» 에 나오면(= reads ∩ writes) 그 접근은 하나(RW)일
    #   수 있다.  실리콘이 RMW 를 쓰기 의도로 «한 번» 검사하는 것이 그것이다 (따로
    #   검사하면 폴트한 RMW 가 A 비트와 산술 플래그를 남긴다 — 병합은 최적화가 아니라 정확성이다).
    #
    # ★그런데 병합은 `may_fault` 를 줄이고 `raises` 순서를 바꾼다 — ③ 의 「순서가
    #   계약이고 백엔드가 재배열하면 안 된다」에 걸리는 그것이다.  ∴ 합법성을 «증명»
    #   해야 한다:
    #
    #       읽기와 쓰기 «사이» 에 다른 폴트 가능 접근이 없을 것.
    #
    #   사이에 있으면 병합이 그 접근의 폴트보다 쓰기의 폴트를 앞으로 당긴다 — 관측
    #   가능한 순서 변경이다.  (alu2 는 dst=MEM ∧ src=MEM 을 이미 거절하지만 그건
    #   «백엔드 사정» 이지 계약 사실이 아니다.  규칙이 스스로 서야 한다.)
    #
    # ★비폴트 접근(GPR 등)이 사이에 있는 것은 무관하다 — 순서 계약은 `raises` 에
    #   대한 것이고, 그래서 판정도 `may_fault` 열 안에서만 본다.
    @staticmethod
    def derive_accesses(ctr):
        mf = ctr.may_fault
        key = lambda r: (r["kind"], r.get("opnd"))
        taken = set()
        out = []
        for i, r in enumerate(mf):
            if i in taken:
                continue
            if r.get("mode") != "read":
                out.append(dict(r)); continue
            # ★**volatile 자원은 병합하지 않는다** (PORT 등).  병합은 「같은
            #   자리를 한 번만 검사한다」인데, 접근 자체가 부수효과인 자원에서는
            #   그것이 **장치 접근을 하나 없애는 것**이라 관측 가능하다.
            if r.get("volatile"):
                out.append(dict(r)); continue
            j = None
            for k in range(i + 1, len(mf)):
                if key(mf[k]) == key(r) and mf[k].get("mode") == "write":
                    j = k; break
            if j is None or j != i + 1:      # 사이에 다른 폴트 가능 접근이 있다
                out.append(dict(r)); continue
            out.append(dict(r, mode="rw")); taken.add(j)
        ctr.accesses = out

    def check_op(self, op, spec):
        ctr = OpContract(op, spec)
        env = self.spec_env(op.params, spec)
        st = dict(committed=False, reachable=True)
        # ★proc 의 «번역» 파라미터 = 이 명령의 구멍.  본문의 `import` 가 여기로 온다.
        for p_ in op.params:
            if p_.binding != "translate" or p_.name == "_":
                continue
            if self.bind_hole_param(p_, env, ctr, st, spec):
                continue
            td_ = self.rtypes.get(p_.type_name)
            if td_ is not None:
                env[p_.name] = Val("record", operand=dict(
                    kind="record", tname=td_.name,
                    fields=self.resolve_record(td_, p_.type_args, env, ctr,
                                               st, spec, p_)))
        self.begin_body(spec)
        self.stmts(op.body.stmts, env, ctr, st, spec)
        self.end_body(ctr, spec)
        # ① 모든 경로가 done 이나 폴트로 끝나야 한다
        if st["reachable"]:
            self.err("★①: op `%s` 의 본문 끝에 도달하는 경로가 있다 — "
                     "모든 경로는 `done` 이나 폴트로 끝나야 한다 "
                     "(암묵 완료는 없다)"
                     % op.name, op, spec)
        self.derive_accesses(ctr)
        # ★rip 의 끝 — `writes` 에서 «유도» 한다 (2층 파생).  손으로 적는 자리가 없다.
        ctr.sets_rip = any(w.get("kind") in ("BRANCH", "IPVAL") for w in ctr.writes)
        if ctr.sets_rip:
            ctr.advances_rip = False     # ★몸이 정한 rip 을 번역기가 안 올린다
        return ctr

    # ── fn 한 특수화 — ★자리 레인 proc 없이도 검사가 «돈다» ──────────────
    def check_fn(self, fn, spec):
        ctr = OpContract(fn, spec)
        env = self.spec_env(fn.bparams, spec)
        for p in fn.vparams:
            if self.bind_hole_param(p, env, ctr,
                                    dict(committed=False, reachable=True), spec):
                continue
            td = self.rtypes.get(p.type_name)
            if td is not None:
                # ★레코드 파라미터 = **구멍 묶음**.  이 패스에서도 펴야 구멍이
                #   «검사된다».
                env[p.name] = Val("record", operand=dict(
                    kind="record", tname=td.name,
                    fields=self.resolve_record(td, p.type_args, env, ctr,
                                               st_ := dict(committed=False,
                                                           reachable=True),
                                               spec, p)))
                continue
            # 번역 타임 인수 — 검사 시점엔 불투명한 값이다 (구멍이 아니다).
            # ★단 «타입» 은 안다.  `gpr_num` 이면 `reg_slot` 이라 GPR 에 꽂힌다.
            env[p.name] = Val(VPARAM_TYPES.get(p.type_name, {}).get("val_ty", "int"))
        st = dict(committed=False, reachable=True)
        self.begin_body(spec)
        sink = [None]
        self.fn_walk(fn.body.stmts, env, ctr, st, spec, sink, fn.ret)
        self.end_body(ctr, spec)
        if sink[0] is None:
            self.err("`%s` 가 이 특수화에서 아무것도 반환하지 않는다" % fn.name, fn, spec)
        else:
            self.check_ret(fn, sink[0], spec)
        self.derive_accesses(ctr)
        return ctr

    def spec_env(self, params, spec):
        env = {}
        for nm, v in self.consts.items():
            env[nm] = Val("int", const=v)
        for p in params:
            v = spec.bind.get(p.name)
            if v is None:
                env[p.name] = Val("int")            # 생성 축 — 검사에선 불투명
            elif v[0] == "width":
                env[p.name] = Val("int", const=v[1])
            elif v[0] == "fam":
                env[p.name] = Val("fam", operand=v)
            elif v[0] == "case":
                env[p.name] = Val("case", operand=v)   # 축의 한 경우
            else:
                env[p.name] = Val("int")
        return env

    def begin_body(self, spec):
        self.res_lets = {}          # 자원 읽기를 담은 let → (노드, 쓰였나)
        self.axes_read = set()
        self.spec_params = set(spec.bind)
        self.inline_n = 0
        self.cur_inst = 0

    def end_body(self, ctr, spec):
        # ⑥ 자원 읽기를 담았는데 한 번도 안 쓰인 이름
        for nm, (node, used) in self.res_lets.items():
            if not used:
                self.err("★⑥: `%s` 는 «자원 읽기» 인데 이 특수화에서 그 값이 "
                         "한 번도 쓰이지 않는다 — 자원 접근은 관측 가능하다"
                         "(MMIO 부수효과 · A/D · #AC).  안 쓸 거면 «읽지 않는» "
                         "본문이어야 한다 — 「최적화가 지우겠지」에 기대지 않는다" % nm, node, spec)
        ctr.axes_read = set(self.axes_read)

    # ── 문 ───────────────────────────────────────────────────────────────
    def stmts(self, lst, env, ctr, st, spec):
        for s in lst:
            if not st["reachable"]:
                self.err("도달할 수 없는 문 — 앞 경로가 이미 이탈했다", s, spec)
                st["reachable"] = True          # 뒤 검사를 계속하기 위해 회복
            self.stmt(s, env, ctr, st, spec)

    def stmt(self, s, env, ctr, st, spec):

        if isinstance(s, A.Place):
            v = self.expr(s.expr, env, ctr, st, spec)
            if v.ty != "place":
                self.err("`place %s = …` 의 오른쪽이 자리가 아니다" % s.name, s, spec)
            env[s.name] = v
            return
        if isinstance(s, A.Return):
            self.err("`return` 은 `fn` 안에서만 쓴다 — op 의 이탈은 "
                     "done/raise/암묵 폴트 셋뿐이다", s, spec)
            return
        if isinstance(s, A.Let):
            # `let a = dst;` — 이름이 이미 자리에 묶여 있으면 expr 이 «읽으면서» 값을 낸다
            bare_res = (isinstance(s.expr, A.Name)
                        and env.get(s.expr.id) is not None
                        and env[s.expr.id].ty == "place")
            v = self.expr(s.expr, env, ctr, st, spec)
            if v.ty == "place":
                # ★`let i = GPR<4>[r];` — 자리가 «값 문맥» 에 왔다 = 읽기.
                #   `place x = …` 만이 자리를 자리로 묶는다.  안 그러면 뒤이은
                #   `i = i & 0xFFFF;` 가 게스트 레지스터 «쓰기» 로 유도된다.
                self.place_access(v.operand, "read", s.expr, ctr, st, spec)
                v = Val("val")
                bare_res = True
            if s.name in env:
                self.err("`%s` 를 다시 선언한다" % s.name, s, spec)
            # ★`var` 는 «흐르는 값» 이다 — 빌드 상수로 시작해도 타입은 런타임 값(`val`)
            #   이다 (`var r = 0; f(r);` 의 `r` 을 멤버가 겹의 결과로 덮고 자리에 쓴다).
            #   초기값의 타입(`int`)을 그대로 붙이면 「자리에 넣는 값은 val 이거나 상수」에서
            #   거절된다.
            ty_ = "val" if (s.mutable and v.ty == "int") else v.ty
            env[s.name] = Val(ty_, const=v.const if not s.mutable else None,
                              operand=v.operand, mut=s.mutable)
            if bare_res:
                self.res_lets[s.name] = (s, False)
            return
        if isinstance(s, A.ExprStmt):
            self.expr(s.expr, env, ctr, st, spec)
            return
        if isinstance(s, A.Assign):
            # ★`FLAG.x = undef(…)` — 값과 「규격상 미정의」선언이 같은 텍스트
            if isinstance(s.target, A.Field) and isinstance(s.target.base, A.Name) \
                    and s.target.base.id == "FLAG" and isinstance(s.expr, A.Undef):
                ctr.flags_undef[s.target.name] = (
                    "assign" if s.expr.val is not None else "keep", s.expr.val)
                ctr.writes.append(dict(kind="FLAG", name=s.target.name,
                                       where=s.where(), undef=True))
                return
            v = self.val(s.expr, env, ctr, st, spec)
            self.assign(s.target, v, env, ctr, st, spec)
            return
        if isinstance(s, A.MultiAssign):
            nres = self.expr_results(s.expr)
            if nres != len(s.targets):
                self.err("이 계산은 결과가 %d 개인데 되쓰기 자리가 %d 개다"
                         % (nres, len(s.targets)), s, spec)
            if isinstance(s.expr, A.Tuple):
                # ★★**값을 다 읽은 «뒤에» 쓴다** (교차 되쓰기 — XCHG).  하나를 쓰고 읽으면
                #   그 값이 이미 덮여 있다.  그 순서가 여기 있고, 그래서 읽기를
                #   **전부 먼저** 돌린 뒤 대입한다 — 계약에도 그 순서로 실린다.
                vs = [self.val(x, env, ctr, st, spec) for x in s.expr.items]
                for t, v in zip(s.targets, vs):
                    self.assign(t, v, env, ctr, st, spec)
                return
            # ★결과가 둘인 계산.  «한 번 계산해 자리 둘에 쓴다» 이므로 읽기도 한 번이다.
            v = self.val(s.expr, env, ctr, st, spec)
            for t in s.targets:
                self.assign(t, v, env, ctr, st, spec)
            return
        # ── ★★S7b — «해결된 런» (token) ────────────────────────────────────
        if isinstance(s, A.Token):
            # ★① 튜플 자리 — `elems((dst,src), cx)` (movs/cmps).  자리 여럿을 한 토큰으로
            #   나란히.  겹침·정합은 bulk_run 이 소유한다(측정 시점).  토큰은 «핸들».
            if isinstance(s.place, list):
                for pn in s.place:
                    pv = env.get(pn)
                    if pv is None or pv.ty != "place":
                        self.err("`elems((…))` — 자리 `%s` 가 없다" % pn, s, spec)
                        return
                    if pv.operand.get("kind") != "STR":
                        self.err("★`elems((…))` 의 자리는 전부 «움직이는 자리»(STR)여야 "
                                 "한다 — `%s` 는 %s 다" % (pn, pv.operand.get("kind")), s, spec)
                        return
                    ctr.may_fault.append(dict(kind="STR-run", place=pn,
                                              opnd=pv.operand.get("opnd"),
                                              width=pv.operand.get("width"),
                                              where=s.where()))
                self.val(s.want, env, ctr, st, spec)          # want = cx (개수 식)
                env[s.name] = Val("token", operand=dict(bulk=True, tuple=list(s.place)))
                self.tokens = getattr(self, "tokens", {})
                self.tokens[s.name] = s.place
                return
            # ★자리는 «움직이는 자리» 여야 한다.  런은 «연속한 원소» 이고, 그
            #   연속성이 성립하는 자리가 STR 뿐이다 (ModRM 자리는 하나짜리다).
            pv = env.get(s.place)
            if pv is None or pv.ty != "place":
                self.err("`elems(%s, …)` — 그런 자리가 없다" % s.place, s, spec)
                return
            if pv.operand.get("kind") != "STR":
                self.err("★`elems` 는 «움직이는 자리»(STR)에만 쓴다 — `%s` 는 %s 다.  "
                         "런은 «연속한 원소» 이고 그 연속성은 인덱스가 움직이는 자리에서만 "
                         "성립한다" % (s.place, pv.operand.get("kind")), s, spec)
                return
            # ★★`elems(<자리>, <토큰>)` — 「저 런에 **맞춰서**」.  길이가 저것 이하이고
            #   **겹치지 않는다**.  겹침이 관측을 바꾸는 부류(MOVS)가 이 폼을 청구한다:
            #   하드웨어는 바이트를 «전파» 하고 벌크는 원본을 읽으므로, 겹치면 런이
            #   애초에 성립하지 않는다.  ★그 증명도 **생성자의 것**이다.
            against = None
            if isinstance(s.want, A.Name) and env.get(s.want.id) is not None \
                    and env[s.want.id].ty == "token":
                against = s.want.id
            else:
                self.val(s.want, env, ctr, st, spec)
            # ★★계약: 이 접근은 폴트할 수 있고(해결이니까) **`count` 는 요청보다
            #   짧을 수 있다**.  본문은 그 수가 무엇이든 n ≥ 1 이면 옳아야 한다 —
            #   그래서 「검사한 만큼만 달린다」가 규율이 아니라 따름정리가 된다.
            # ★계약에 실리는 모양은 다른 접근과 «같다» — 폭도 자리 번호도 함께.
            #   (안 맞추면 계약 직렬화가 `KeyError` 로 죽는다.  실제로 물렸다.)
            ctr.may_fault.append(dict(kind="STR-run", place=s.place,
                                      opnd=pv.operand.get("opnd"),
                                      width=pv.operand.get("width"),
                                      where=s.where()))
            env[s.name] = Val("token", operand=dict(place=s.place, pl=pv.operand,
                                                    against=against))
            self.tokens = getattr(self, "tokens", {})
            self.tokens[s.name] = s.place
            return
        if isinstance(s, A.ForIn):
            tvs = []
            for tn in s.tokens:
                tv = env.get(tn)
                if tv is None or tv.ty != "token":
                    self.err("`for … in %s` — `%s` 는 토큰이 아니다.  이 언어의 `for` 는 "
                             "**토큰을 훑는 것**뿐이고 세는 루프가 아니다"
                             % (tn, tn), s, spec)
                    return
                tvs.append(tv)
            # ★★짝 순회의 이빨: 두 런의 길이가 **어긋날 수 없어야** 한다.  그러려면
            #   하나가 다른 하나에 «맞춰» 만들어졌어야 한다 (`elems(자리, 그 토큰)`).
            #   안 그러면 각자 다른 길이로 잘려 뒤쪽이 남거나 모자란다 — 그건 본문이
            #   고칠 수 없는 종류의 어긋남이라 **여기서 거절한다**.
            if len(s.tokens) == 2:
                a, b = s.tokens
                if tvs[1].operand.get("against") != a and tvs[0].operand.get("against") != b:
                    self.err("★짝 순회의 두 토큰 중 하나는 다른 하나에 «맞춰» "
                             "만들어져야 한다 (`token %s = elems(<자리>, %s);`) — "
                             "그래야 길이가 어긋날 수 없다" % (b, a), s, spec)
            benv = dict(env)
            for vn, tv in zip(s.vars, tvs):
                # ★원소는 그 자리의 «한 칸» 이다 — 자리와 **같은 타입**이라 family
                #   멤버가 그대로 받는다.  n=1 이면 원소 판으로 퇴화한다.
                benv[vn] = Val("place", operand=tv.operand["pl"])
            self.stmts(s.body.stmts, benv, ctr, st, spec)
            if s.cond is not None:
                # ★`while <플래그>` (scan) — 조건은 본문이 **방금 낸** 플래그를 읽는다.  본문은
                #   플래그만 내는 비교 한 문장이어야 한다 (벌크가 원소마다 그것을 되풀이한다).
                c = self.val(s.cond, benv, ctr, st, spec)
                if c.const is not None:
                    self.err("`for … while` 의 조건은 런타임 플래그여야 한다 (상수는 뜻이 없다)", s, spec)
                if len(s.body.stmts) != 1 or not isinstance(s.body.stmts[0], A.ExprStmt) \
                        or not isinstance(s.body.stmts[0].expr, A.Call):
                    self.err("`for … while` 의 본문은 비교 멤버 호출 한 문장이어야 한다 "
                             "(`f(a, b)` — `flags(a - b)`)", s, spec)
            return
        if isinstance(s, A.Advance):
            # ★`advance <자리> by <식>` — 되쓰기가 «아니다».  계산의 결과가 자리에
            #   들어가는 것이 아니라 **자리의 주소가** 바뀐다.  그래서 계약에도
            #   되쓰기가 아니라 «전진» 으로 실린다 (셰이프 인식이 갈리려면 필요하다).
            v = env.get(s.place)
            if v is None or v.ty != "place":
                self.err("`advance %s` — 그런 자리가 없다" % s.place, s, spec)
                return
            if v.operand.get("kind") != "STR":
                self.err("★`advance` 는 «움직이는 자리»(STR)에만 쓴다 — `%s` 는 %s 다"
                         % (s.place, v.operand.get("kind")), s, spec)
                return
            by = self.val(s.by, env, ctr, st, spec)
            ctr.advances.append(dict(place=s.place, idx=v.operand.get("idx"),
                                     asize=v.operand.get("asize"),
                                     where=s.where()))
            return
        if isinstance(s, A.Done):
            ctr.advances_rip = True
            st["reachable"] = False
            return
        if isinstance(s, A.Again):
            # ★«아직 안 끝났다» — rip 을 안 올리고 같은 자리로 돌아온다.  계약에
            #   「이 몸은 되풀이할 수 있다」로 실린다 (REP 의 실기 모양).
            ctr.repeats = True
            st["reachable"] = False
            return
        if isinstance(s, A.Raise):
            # ③ 순서가 계약이다 — 소스 순서 그대로 계약에 실린다.
            ctr.raises.append(dict(vec=s.vec, where=s.where(), index=len(ctr.raises)))
            st["reachable"] = False
            return
        if isinstance(s, A.Trace):
            # ★디버깅용 — 계약에 아무것도 안 싣는다.  인수는 «값» 이어야 한다:
            #   자리를 주면 그 읽기가 접근(폴트 가능)이 되어 계약 밖의 효과가 된다.
            for a in s.args:
                v = self.val(a, env, ctr, st, spec)
                if v.const is None and v.ty not in ("val", "int", "bool"):
                    self.err("`trace` 의 인수는 런타임 값(`val`)이나 빌드 상수여야 "
                             "한다 — `%s` 는 %s 다 (자리는 `let` 으로 먼저 읽는다)"
                             % (getattr(a, "id", "?"), v.ty), a, spec)
            return
        if isinstance(s, A.Unmodeled):
            # ★계약에 «폴트로» 싣지 않는다 — 폴트가 아니다.  게스트가 보는 것은
            #   아무것도 없고, 이 경로가 그 경우를 안 낼 뿐이다.
            ctr.unmodeled.append(dict(why=s.why, where=s.where()))
            st["reachable"] = False
            return
        if isinstance(s, A.Commit):
            ctr.commits.append(s.where())
            was = st["committed"]
            st["committed"] = True
            self.stmts(s.body.stmts, env, ctr, st, spec)
            st["committed"] = was or True
            return
        if isinstance(s, A.If):
            c = self.val(s.cond, env, ctr, st, spec)
            if c.ty != "bool" and c.const is None:
                pass                             # 정수 조건도 허용 (0/비0)
            if c.const is not None:
                # ★⑤: 꺾쇠 인수가 상수이므로 분기가 «풀린다».  안 taken 인
                #   팔은 이 특수화에 존재하지 않는다.
                taken = s.then if c.const else s.els
                if taken is not None:
                    sub = dict(st)
                    self.stmts(taken.stmts, dict(env), ctr, sub, spec)
                    st["reachable"] = sub["reachable"]
                    st["committed"] = sub["committed"]
                return
            a = dict(st)
            self.stmts(s.then.stmts, dict(env), ctr, a, spec)
            b = dict(st)
            if s.els is not None:
                self.stmts(s.els.stmts, dict(env), ctr, b, spec)
            st["reachable"] = a["reachable"] or b["reachable"]
            st["committed"] = a["committed"] or b["committed"]
            return
        self.err("알 수 없는 문", s, spec)

    # ── 대입 ─────────────────────────────────────────────────────────────
    def assign(self, target, val, env, ctr, st, spec):
        if isinstance(target, A.Name):
            v = env.get(target.id)
            if v is None:
                self.err("`%s` 는 선언되지 않았다" % target.id, target, spec)
                return
            if v.ty == "place":
                # ★★자리에 넣는 값은 «런타임 값»(`val`)이거나 **빌드 상수**여야 한다
                #   (2026-09-07, 사용자 결정).  구멍 타입(`imm_val`·`reg_slot`·
                #   `offset` …)은 «자리로 서서 읽혀야» 한다 — `operand<IMM,w>` 가
                #   `HOLE<w>[o.imm]` 을 돌려주는 것이 그 통로다.
                # ★이 검사가 없어서 `lea` 가 `-> int` 로 우회할 수 있었다: 우변의
                #   타입을 **아무도 안 봤다**.
                if val.ty != "val" and val.const is None:
                    self.err("자리에 넣는 값은 «런타임 값»(`val`)이거나 빌드 "
                             "상수여야 한다 — `%s` 는 구멍이라 «자리로 서서» "
                             "읽혀야 한다" % val.ty, target, spec)
                self.place_access(v.operand, "write", target, ctr, st, spec)
                return
            if not v.mut:
                self.err("★`%s` 는 불변이다 — 되대입하려면 `var` 로 선언한다.  "
                         "(`let` 은 «한 번 정해지는 값», `var` 는 «흐르는 값» 이다)"
                         % target.id, target, spec)
                return
            env[target.id] = Val(val.ty, const=None, operand=val.operand, mut=True)
            return
        if isinstance(target, A.Field) and isinstance(target.base, A.Name) \
                and target.base.id == "FLAG":
            ctr.writes.append(dict(kind="FLAG", name=target.name, where=target.where()))
            return
        self.err("이 자리에는 대입할 수 없다", target, spec)

    # ── 자리 접근 ───────────────────────────────────────────
    def place_access(self, pl, mode, node, ctr, st, spec):
        """자리 하나를 읽거나 쓴다.  폴트 가능성·관측 가능성은 «자리의 종류» 가 안다."""
        rec = dict(kind=pl["kind"], width=pl["width"], opnd=pl.get("opnd"),
                   where=node.where(), mode=mode)
        # ★자원의 «성질» 이 접근 레코드까지 실린다 — 병합 판정이 그걸 본다.
        if pl.get("volatile"):
            rec["volatile"] = True
        if mode == "write" and not pl["writable"]:
            self.err("★`%s` 는 쓸 수 없는 자리다 — 구멍은 «코드 안» 의 값이지 "
                     "자원이 아니다" % pl["kind"], node, spec)
            return
        # ★HOLE 은 «자원» 이 아니다 — 번역 타임 상수라 read/write-set 에 안 들어간다 (IMM 피연산자도).
        if pl["kind"] == "HOLE":
            ctr.holes.append(rec)
            return
        (ctr.reads if mode == "read" else ctr.writes).append(rec)
        if not pl["faults"]:
            return
        ctr.may_fault.append(rec)
        if st["committed"]:
            self.err("★②: `commit` 뒤에 폴트 가능한 자원 접근이 있다 "
                     "(%s 접근, 자리=%s) — commit 은 「아무것도 안 변했다」가 아니라 "
                     "「여기 넘어 폴트 없음」이다"
                     % ("쓰기" if mode == "write" else "읽기", pl["kind"]),
                     node, spec)

    # ★첨자의 «타입» 이 자리를 지킨다 — `MEM<w>[reg]` 은 문법이 아니라 타입으로
    #   거절된다.  값이 어디에 꽂힐 수 있나를 타입이 정한다.
    # ★★`IDX_TYPE` 은 없어졌다 — 「어느 첨자를 받나」는 이제 `place` 선언이
    #   말한다 (`dsl/places.dsl`).  전에는 그 사실이 여기 표로 있었고, 같은
    #   사실의 둘째 사본(`IMPORT_TYPES` 의 `use` 칸)이 나란히 있었다.

    SEG_NAMES = ("ES", "CS", "SS", "DS", "FS", "GS")

    def make_place(self, e, env, ctr, st, spec):
        """`GPR<w>[i]` · `MEM<w>[off]` … → 자리.

        ★★사실들이 여기 갈래로 박혀 있었다 — 어느 첨자를 받나 · 쓸 수 있나 ·
          폴트가 나나 · 폭이 굳었나.  이제 **소스의 `place` 선언**이 말한다
          (`dsl/places.dsl`).  ★특히 «폴트가 나나» 는 순서 계약을 낳으므로
          읽는 사람이 볼 수 있어야 한다."""
        pd = self.pdecls.get(e.base)
        if pd is None:
            self.err("모르는 자원 `%s` — `place %s<…>[…];` 로 선언해야 한다"
                     % (e.base, e.base), e, spec)
            return dict(kind=e.base, width=None, opnd=None,
                        writable=False, faults=True)
        w = self.expr(e.width, env, ctr, st, spec).const
        if pd.wfix is not None:
            # ★폭이 굳은 자원 — 쓴 폭이 그것과 다르면 «거절» 한다.  전에는 조용히
            #   덮었고, 그래서 `SEG<4>` 가 아무 말 없이 통과했다 (사용자 지적).
            if w is not None and w != pd.wfix:
                self.err("`%s` 의 폭은 언제나 %d 다 (`%s<%s>` 라고 썼다)"
                         % (e.base, pd.wfix, e.base, w), e, spec)
            w = pd.wfix
        base = dict(kind=e.base, width=w, opnd=None,
                    writable=("readonly" not in pd.attrs),
                    faults=("faulting" in pd.attrs))
        if "volatile" in pd.attrs:
            base["volatile"] = True
        # ★못박힌 세그먼트 — 첨자가 «이름» 이다 (LDS→DS).  인코딩이 고르는 것이
        #   아니라 니모닉이 정하므로 빌드 상수이고, 그래서 CS 일 수가 없다.
        if e.base == "SEG" and isinstance(e.arg, A.Name) \
                and e.arg.id in self.SEG_NAMES:
            base["fixed"] = e.arg.id
            return base
        # ★★첫째 첨자(세그먼트) — 「이 자원이 둘을 받나」는 `place` 선언이 말한다.
        #   선언과 사용이 어긋나면 **거절**한다: 조용히 무시하면 세그먼트가
        #   빠진 접근이 되고, 그건 다른 기계다.
        eseg = getattr(e, "seg", None)
        if pd.segidx is None and eseg is not None:
            self.err("`%s` 는 첨자가 하나다 — `%s<…>[a : b]` 로 쓸 수 없다 "
                     "(`place %s<…>[…]` 선언을 봐라)" % (e.base, e.base, e.base),
                     e, spec)
        elif pd.segidx is not None:
            if eseg is None:
                self.err("★`%s<…>[…]` 는 첨자가 **둘**이다 — `[%s : %s]` 로 써야 한다.  "
                         "게스트 주소는 «세그먼트 : 오프셋» 이다"
                         % (e.base, pd.segidx, pd.idx), e, spec)
            else:
                sv = self.val(eseg, env, ctr, st, spec)
                if sv.ty != pd.segidx:
                    self.err("★`%s<…>[…]` 의 첫째 첨자는 `%s` 여야 하는데 `%s` 다 — "
                             "값이 «어디에 꽂힐 수 있나» 는 타입이 정한다"
                             % (e.base, pd.segidx, sv.ty), e, spec)
                else:
                    base["seg"] = sv.const if sv.const is not None else \
                        (sv.operand if isinstance(sv.operand, str) else None)
        iv = self.val(e.arg, env, ctr, st, spec)
        if pd.idx is not None and iv.ty != pd.idx:
            self.err("★`%s<…>[…]` 의 첨자는 `%s` 여야 하는데 `%s` 다 — 값이 «어디에 "
                     "꽂힐 수 있나» 는 타입이 정한다"
                     % (e.base, pd.idx, iv.ty), e, spec)
        # ★불투명 첨자(MEM·FAR)는 «인스턴스» 로 식별한다 — 호출 지점마다 하나다.
        #   여기서 필요한 것은 「어느 피연산자의 것인가」뿐이다.
        base["opnd"] = (iv.operand if isinstance(iv.operand, str) else None) \
            if (pd.idx and self.hole_form(pd.idx) in ("frag", "opaque")) else iv.const
        return base

    @staticmethod
    def hole_form(tyname):
        e = IMPORT_TYPES.get(tyname)
        return e["form"] if e else "value"


    def make_str_place(self, e, env, ctr, st, spec):
        """`STR<w>[SEG : IDX<a>]` → 자리 (D 단, string).

        ★`MEM` 과 갈리는 것 셋을 여기서 못박는다:
          ① 주소가 ModRM 이 «아니다» — 세그먼트와 인덱스가 이름으로 적혀 있다.
          ② 자리가 **움직인다** — `advance` 가 그 인덱스를 고친다.
          ③ 인덱스는 **주소 크기로 접힌다** — 그 축이 `IDX<a>` 에 붙어 있다.
        ★`faults=True` — #PF·#AC 가 난다.  ★그리고 **세그먼트 한계 검사는 없다**:
          정본(`do_string`)이 `seg_limit_vec` 를 안 부른다.  이관은 규칙을 베끼는
          것이므로 여기서 «넣지» 않는다 — 넣으면 두 축이 갈리고, 그건 이관이
          아니라 동작 변경이다 (별도 건)."""
        w = self.expr(e.width, env, ctr, st, spec).const
        # ★세그먼트가 «값» 이면 그 타입이 `seg_num` 이어야 한다 (D 단, MOVS/CMPS).
        #   ★이것이 이 슬라이스의 이빨이다: 「디코더가 정한 세그먼트」를 아무 int 나
        #   꽂을 수 있으면 자리의 출처가 흐려진다 — `IMPORT_TYPES` 의 `use="STR"` 이
        #   그걸 막는다.
        seg = e.seg
        if not isinstance(seg, str):
            sv = self.expr(seg, env, ctr, st, spec)
            if sv.ty != "seg_num":
                self.err("★`STR[%s : …]` 의 세그먼트가 `seg_num` 이 아니다 (`%s`) — "
                         "못박힌 세그먼트는 **이름**으로 적고(ES/DS/…), 디코더가 정한 "
                         "값은 `import seg: seg_num;` 을 지나야 한다"
                         % (getattr(seg, "id", "?"), sv.ty), e, spec)
        # 주소 크기는 «축» 이어야 한다 — 런타임 값이면 자리가 특수화되지 않는다.
        av = self.expr(e.asize, env, ctr, st, spec)
        if av.ty != "case":
            self.err("★`STR[… : %s<%s>]` 의 주소 크기가 축 값이 아니다 — "
                     "인덱스를 «어느 폭으로 접나» 는 특수화가 정해야 한다"
                     % (e.idx, getattr(e.asize, "id", "?")), e, spec)
        else:
            self.axes_read.add(e.asize.id)
        return dict(kind="STR", width=w, opnd=None, writable=True, faults=True,
                    seg=seg, idx=e.idx,
                    asize=(av.operand[1] if av.ty == "case" else None))

    def make_ip_place(self, e, env, ctr, st, spec):
        """`IPVAL<w>` → 명령 포인터 자리 (D 단, call/ret).

        ★`faults=False` — 근접 제어이동은 폴트를 안 낸다.  세그먼트 한계 위반은
          **다음 인출**에서 나오고 그건 이 명령의 것이 아니다 (정본도 그렇다)."""
        w = self.expr(e.width, env, ctr, st, spec).const
        return dict(kind="IPVAL", width=w, opnd=None, writable=True, faults=False)

    def make_branch_place(self, e, env, ctr, st, spec):
        """`BRANCH<w>` → 분기 결과 자리 (D 단, branch).

        ★`faults=False` — 근접 분기는 폴트를 안 낸다.  세그먼트 한계 위반은 다음
          인출에서 나오고 그건 이 명령의 것이 아니다 (정본도 그렇다).
        ★`writable=True` · 읽기는 «없다» — 분기의 결과를 되읽는 명령이 없다."""
        w = self.expr(e.width, env, ctr, st, spec).const
        return dict(kind="BRANCH", width=w, opnd=None, writable=True, faults=False)

    def make_flags_place(self, e, env, ctr, st, spec):
        """`FLAGS<w>` → **날 rflags**.  규칙이 «하나도» 없는 자리다.

        ★한때 이 자리가 규칙을 셋 들고 있었다 — PUSHF 의 이미지 · POPF 의 필드별
          갱신 · V86 IOPL 게이트.  셋 다 «그 명령의» 규칙이지 이 자리의 성질이
          아니었고, CLI/STI 가 같은 자리를 쓰기 시작하자 그 셋이 그대로 딸려
          나왔다 (게이트가 CLI 를 폴백시켰다).  그것이 증거다: 자리에 명령의
          규칙을 넣으면 다음 소비자에서 틀린다.
        ★`faults=False` — rflags 에 쓰는 것 자체는 폴트를 안 낸다.  폴트는 그것을
          쓰는 명령의 «조건» 이고, 그 조건은 본문이 적는다."""
        w = self.expr(e.width, env, ctr, st, spec).const
        return dict(kind="FLAGS", width=w, opnd=None, writable=True, faults=False)

    def make_stk_place(self, e, env, ctr, st, spec):
        """`STK<w>[SS : SP]` → 스택 자리 (D 단, stack).

        ★`STR` 과 갈리는 것 하나: **주소 크기 축이 없다.**  스택은 `SS.D` 로
          접히고 그건 블록 키에 없어 매 실행 다시 읽는다 — 축이 아니라 **런타임
          사실**이다.  적을 수 없는 것을 적지 않는 것이 그 선언이다.
        ★`faults=True` — 정본(`stack_write`/`stack_read`)이 #SS 한계 · #PF · #AC
          셋을 다 본다.  ★여기서는 한계 검사를 «넣는다» — `STR` 과 반대다.
          정본이 그렇게 하기 때문이다(`seg_access_vec(…, VM_SEG_SS, …)`), 그리고
          그 규칙이 지금 **네 곳에 손으로** 적혀 있다 (`ih_push`/`ih_pop`/
          `jit_helper_push`/`jit_helper_pop`) — 이 셰이프가 합치려는 것이 그것이다.
        ★규율(선감소/후증가와 커밋 순서)은 **읽기냐 쓰기냐에서 유도**된다 —
          자리 자체에는 방향이 없다."""
        w = self.expr(e.width, env, ctr, st, spec).const
        base = getattr(e, "base", "SP")
        return dict(kind="STK", width=w, opnd=None, writable=(base == "SP"), faults=True,
                    seg="SS", idx=base)

    # ── 값 문맥 ────────────────────────────────────────────────────
    def val(self, e, env, ctr, st, spec):
        """식을 «값» 으로 본다.  자리가 값 문맥에 오면 그건 읽기다."""
        v = self.expr(e, env, ctr, st, spec)
        if v.ty == "place":
            self.place_access(v.operand, "read", e, ctr, st, spec)
            # ★★자리를 읽으면 «런타임 값» 이다 — `val` (2026-09-07, 사용자 결정).
            #   `int` 로 두면 「구운 값(구멍)」과 구분이 안 되고, 그 구분이 없어서
            #   `lea` 가 `-> int` 로 우회할 수 있었다.
            return Val("val")
        return v

    # ── import ─────────────────────────────────────────────────────
    def bind_hole_param(self, prm, env, ctr, st, spec):
        """구멍 «하나» 를 파라미터로 — 레코드는 그 묶음이니 같은 규칙의 한 칸이다.

        ★proc 몸의 `import want: run_len;` 이 이 형태로 온다: 구멍이 본문에 숨지
          않고 시그니처에 선다."""
        info = IMPORT_TYPES.get(prm.type_name)
        if info is None:
            return False
        w = (self.expr(prm.type_args[0], env, ctr, st, spec).const
             if prm.type_args else None)
        env[prm.name] = Val(prm.type_name,
                            operand=dict(node=prm, name=prm.name,
                                         type=prm.type_name, form=info["form"],
                                         width=w, inst=self.cur_inst))
        return True

    def resolve_record(self, td, targs, env, ctr, st, spec, tok):
        """이 특수화에서 «있는» 필드만 돌려준다.

        ★가드는 빌드 상수만 본다 — 그래서 특수화가 정해지는 순간 필드의 유무가
          정해진다.  개수가 가변이어도 런타임 의존이 «아니다» (그것이 옛 기각
          사유였다: 「구멍 개수가 가변」).
        ★합(정확히 하나)과 곱(0~N)이 한 형식이다 — 참인 가드의 수만 다르다."""
        if len(targs) != len(td.bparams):
            self.err("`%s` 는 빌드 인수 %d 개를 받는다 (%d 개가 왔다)"
                     % (td.name, len(td.bparams), len(targs)), tok, spec)
            return {}
        tenv = {}
        for prm, a in zip(td.bparams, targs):
            tenv[prm.name] = self.expr(a, env, ctr, st, spec)
        out = {}
        for fld in td.fields:
            if fld.guard is not None:
                g = self.expr(fld.guard, tenv, ctr, st, spec)
                if g.const is None:
                    self.err("★레코드 필드의 가드는 빌드 상수여야 한다 — 런타임 값에 "
                             "기대면 구멍의 «개수» 가 번역 시점에 안 정해진다",
                             fld, spec)
                    continue
                if not g.const:
                    continue          # 이 특수화에는 그 구멍이 «없다»
            info = IMPORT_TYPES.get(fld.type_name)
            if info is None:
                self.err("★알 수 없는 구멍 타입 `%s` — 새 타입은 IMPORT_TYPES 에 "
                         "«먼저» 선다" % fld.type_name, fld, spec)
                continue
            if info["warg"] and not fld.type_args:
                self.err("`%s` 에는 폭 인수가 필요하다 (`%s<w>`)"
                         % (fld.type_name, fld.type_name), fld, spec)
            if not info["warg"] and fld.type_args:
                self.err("`%s` 는 폭 인수를 받지 않는다" % fld.type_name, fld, spec)
            w = (self.expr(fld.type_args[0], tenv, ctr, st, spec).const
                 if fld.type_args else None)
            # ★import 와 «같은 모양» 으로 만든다 — 계약이 갈리면 안 된다.
            # ★★`ty` 가 «타입 이름» 이다 — 값 구멍이든 코드 구멍이든.  둘의 차이
            #   (길이가 고정인가 가변인가)는 **컴파일러가 `form` 으로** 알고,
            #   언어에서는 구멍인 것이 다르지 않다.
            out[fld.name] = Val(fld.type_name,
                                operand=dict(node=fld, name=fld.name,
                                             type=fld.type_name,
                                             form=info["form"], width=w,
                                             inst=self.cur_inst))
        return out

    def use_import(self, v, ctr):
        """★쓰인 import 만 계약에 실린다 — 안 쓰인 것은 «이 특수화에 없다»."""
        d = v.operand
        self.imp_used.add(id(d["node"]))
        key = (id(d["node"]), d["inst"])
        if key in ctr.imp_keys:
            return
        ctr.imp_keys.add(key)
        ctr.imports.append(dict(name=d["name"], type=d["type"], form=d["form"],
                                inst=d["inst"], width=d["width"],
                                where=d["node"].where()))

    # ── fn — 특수화된 채로 «인라인» 한다 (반환 타입이 특수화마다 다르다) ─
    @staticmethod
    def translate_param_pos(ctr, name):
        """proc 의 «번역» 파라미터 중 몇 번째인가 — 그것이 피연산자 번호다."""
        node = getattr(ctr, "op", None)
        n = 0
        for p in getattr(node, "params", []) or []:
            if p.binding != "translate":
                continue
            if p.name == name:
                return n
            n += 1
        return None

    def call_fn(self, fnnode, bargs, args, env, ctr, st, spec,
                argnodes=None):
        fenv = {}
        if len(bargs) != len(fnnode.bparams):
            self.err("`%s` 의 빌드 인수는 %d 개다" % (fnnode.name, len(fnnode.bparams)),
                     fnnode, spec)
            return Val("int")
        if len(args) != len(fnnode.vparams):
            self.err("`%s` 의 인수는 %d 개다" % (fnnode.name, len(fnnode.vparams)),
                     fnnode, spec)
            return Val("int")
        for prm, v in zip(fnnode.bparams, bargs):
            fenv[prm.name] = v
        # ★인스턴스 번호를 «먼저» 올린다 — 레코드 필드가 이 인스턴스의 구멍이라
        #   `cur_inst` 가 그 값이어야 한다 (import 가 본문에서 그랬던 것과 같다).
        self.inline_n += 1
        save_inst = self.cur_inst
        self.cur_inst = self.inline_n
        for prm, v in zip(fnnode.vparams, args):
            # ★★이미 «구멍» 인 값이 넘어왔으면 그대로 문다 — 새 인스턴스를
            #   만들면 같은 구멍이 둘로 세어진다 (계약이 「구멍 2 개」라고 말한다).
            #   proc 몸이 자기 구멍을 fn 으로 흘려보내는 형태가 그것이다.
            if isinstance(v.operand, dict) and v.operand.get("node") is not None:
                fenv[prm.name] = v
                continue
            if self.bind_hole_param(prm, fenv, ctr, st, spec):
                continue
            td = self.rtypes.get(prm.type_name)
            if td is not None:
                # ★레코드 파라미터 — 구멍 묶음이 «시그니처로» 왔다.
                fenv[prm.name] = Val("record", operand=dict(
                    kind="record", tname=td.name,
                    fields=self.resolve_record(td, prm.type_args, fenv, ctr,
                                               st, spec, prm)))
                continue
            # ★리터럴 `0` 은 `int` 로 온다.  파라미터가 `gpr_num` 이면 그 자리에서
            #   `reg_slot` 이 된다 — 「값이 어디에 꽂힐 수 있나」를 타입이 정한다.
            ty = VPARAM_TYPES.get(prm.type_name, {}).get("val_ty", "int")
            fenv[prm.name] = Val(ty, const=v.const) if ty != v.ty else v
        # ★인스턴스는 «호출 지점마다» 생긴다 — `operand` 를 둘 부르면 그
        #   안의 `reg` 도 둘이다.  번호는 컴파일러가 «유도» 한다.
        # ★★피연산자 «번호» 를 여기서 확정한다.
        #   · 옛 표면: 리터럴이 인수로 왔다 (`operand<…>(0)`) → `v.const`
        #   · 새 표면: 구멍 묶음이 왔다 (`operand<…>(d)`) → **proc 의 번역 파라미터
        #     위치**가 번호다.  안 읽히던 `i: opnd_index` 가 하던 일을 순서가
        #     대신하므로, 그 사실을 백엔드가 다시 알아내지 않게 여기서 적는다.
        _av = []
        for n_, v_ in enumerate(args):
            c_ = v_.const
            if c_ is None and argnodes and n_ < len(argnodes) \
                    and isinstance(argnodes[n_], A.Name):
                c_ = self.translate_param_pos(ctr, argnodes[n_].id)
            _av.append(c_)
        ctr.inst_args[self.inline_n] = dict(
            fn=fnnode.name,
            args=_av,
            types=[p.type_name for p in fnnode.vparams])
        sink = [None]
        # ★`fn` 안의 연산자는 «명령의 의미론» 이 아니다 (주소 산술 · 마스크 합성).
        #   멤버에서 헬퍼로 내려가는 동안은 유도를 끈다.
        save_mem = self._in_member
        self._in_member = 0
        self.fn_walk(fnnode.body.stmts, fenv, ctr, st, spec, sink, fnnode.ret)
        self._in_member = save_mem
        self.cur_inst = save_inst
        if sink[0] is None:
            self.err("`%s` 가 이 특수화에서 아무것도 반환하지 않는다" % fnnode.name,
                     fnnode, spec)
            return Val("int")
        return self.check_ret(fnnode, sink[0], spec)

    def fn_walk(self, stmts, fenv, ctr, st, spec, sink, ret=None):
        """`fn` 본문 — ★반환하면 «나머지는 이 특수화에 없다».

        ★분기의 팔들이 env 를 «공유» 한다.  proc 몸과 달리 여기 분기는 빌드 타임
        상수로 접히므로 이 특수화에는 팔이 «하나» 뿐이고, 사본을 뜨면 `var` 의
        흐름이 끊긴다 (`offset` 의 `o` 가 그렇다)."""
        for s_ in stmts:
            if sink[0] is not None:
                return
            if isinstance(s_, A.Return):
                # ★«자리를 반환하나 값을 반환하나» 는 선언된 반환 타입이 정한다.
                #   `-> place<w>` 면 자리를 넘기고(읽지 않는다), 그 밖이면 값이므로
                #   자리가 왔으면 그건 읽기다.
                sink[0] = (self.expr if ret == "place" else self.val)(
                    s_.expr, fenv, ctr, st, spec)
                return
            if isinstance(s_, A.If):
                c = self.val(s_.cond, fenv, ctr, st, spec)
                if c.const is None:
                    self.err("`fn` 안의 분기는 빌드 타임 상수여야 한다 — "
                             "그래야 특수화마다 «하나» 로 접힌다", s_, spec)
                    return
                t = s_.then if c.const else s_.els
                if t is not None:
                    self.fn_walk(t.stmts, fenv, ctr, st, spec, sink, ret)
                continue
            self.stmt(s_, fenv, ctr, st, spec)

    def check_ret(self, fnnode, v, spec):
        """★요구는 «반환 타입» 뿐이다 — 인자 규약은 없다."""
        want = fnnode.ret
        if want is None:
            self.err("`%s` 에 반환 타입이 선언되지 않았다 — 소비자가 볼 수 있는 "
                     "것은 그것뿐이다" % fnnode.name, fnnode, spec)
            return v
        if want == "place":
            if v.ty != "place":
                self.err("`%s` 는 `place` 를 반환한다고 선언됐는데 값(`%s`)을 "
                         "낸다" % (fnnode.name, v.ty), fnnode, spec)
            return v
        if want in IMPORT_TYPES:
            # ★`PLACE_READ_TYPES` 는 정의가 「**자리에서 읽어** 온 값」이라 `val` 이
            #   그 자리의 정확한 타입이다 (예: `port_num` — 두 출처가 다 자리 읽기).
            ok = (v.ty == want) or (want in ARITH_TYPES and v.ty == "int")
            if not ok:
                self.err("`%s` 의 반환값이 `%s` 가 아니다 (`%s`)"
                         % (fnnode.name, want, v.ty), fnnode, spec)
            return Val(want, operand=v.operand if isinstance(v.operand, str) else None)
        if want == "bool":
            # ★런타임 «술어» — 「함의는 이름 붙인 술어로 쓴다」가 실제로
            #   쓰이는 자리다.  같은 조건이 두 명령에 걸치면(CLI/STI 와 POPF 의
            #   `if_writable`) 이름을 붙여 한 곳에 둔다.
            # ★★`bool` 도 «두 가지» 를 겸한다: 빌드 타임 술어(`k is REG` — 접힌다)와
            #   **런타임 술어**(`if_writable()` — 나가는 코드가 판정한다).  후자는
            #   `val` 이다.  받아 주되, 그 겹침을 가르는 것은 별건이다.
            if v.ty not in ("bool", "int", "val"):
                self.err("`%s` 는 `bool` 을 반환한다고 선언됐는데 `%s` 를 낸다"
                         % (fnnode.name, v.ty), fnnode, spec)
            return Val("bool", const=v.const)
        if want == "val":
            # ★★«런타임에 자리에 들어갈 값을 만드는 코드» (2026-09-07, 사용자 결정).
            #   아래 `int` 자리(불투명 타입 = 구멍)와 겹치지 않게 그 뜻에 **이름을 준 것**이다.
            # ★불투명한 것(`offset`)도 여기 온다 — 그때는 «어떤 코드인지 모른다»
            #   이고, 그래서 **호출 자리가 코드 구멍**이 된다 (길이가 거기서 정해진다).
            #   투명한 `val` 은 그냥 인라인이다.  그 갈림이 이제 **타입에 있다**.
            if v.ty not in ("val", "int") and self.hole_form(v.ty) != "opaque":
                self.err("`%s` 는 `val` 을 반환한다고 선언됐는데 `%s` 를 낸다"
                         % (fnnode.name, v.ty), fnnode, spec)
            return Val("val", operand=v.operand if isinstance(v.operand, str) else None)
        if want == "int":
            # ★★«불투명 타입이 `int` 자리에 오는 것 자체가 구멍이다».  값 변환이
            #   아니라 「여기 구멍이 서고, 번역기가 그 재료로 값을 만든다」는 뜻이다.  LEA 가 그 자리다:
            #   `offset` 식별자를 주소«값»으로 쓴다 — MEM 접근이 같은 재료를
            #   주소«자리»로 쓰는 것과 **같은 재료 · 다른 레시피**.
            # ★대가를 여기 적어 둔다: 언어가 지켜 온 「newtype 이지 별칭이 아니다」에
            #   암묵 강제가 하나 생겼다.  ∴ **이 자리에서만** 허용한다 — 불투명
            #   값은 산술에 섞이지 않는다 (`val` 이 연산자에서 거절한다).
            if v.ty == "int":
                return Val("int", const=v.const)
            if self.hole_form(v.ty) == "opaque":
                return Val("int",
                           operand=v.operand if isinstance(v.operand, str) else None)
            self.err("`%s` 는 `int` 를 반환한다고 선언됐는데 `%s` 를 낸다 — 불투명 "
                     "타입만이 «구멍이 선다» 는 뜻으로 이 자리에 올 수 있다"
                     % (fnnode.name, v.ty), fnnode, spec)
            return Val("int")
        self.err("알 수 없는 반환 타입 `%s`" % want, fnnode, spec)
        return v

    # ── 식 ───────────────────────────────────────────────────────────────
    def expr(self, e, env, ctr, st, spec):
        if isinstance(e, A.IntLit):
            return Val("int", const=e.val)
        if isinstance(e, A.BoolLit):
            return Val("bool", const=e.val)
        if isinstance(e, A.Undef):
            self.err("`undef` 는 family 멤버의 플래그 선언에만 온다", e, spec)
            return Val("int")
        if isinstance(e, A.Name):
            v = env.get(e.id)
            if v is None:
                self.err("`%s` 는 선언되지 않았다" % e.id, e, spec)
                return Val("int")
            if v.ty == "place":
                self.place_access(v.operand, "read", e, ctr, st, spec)
                # ★자리 읽기 → «런타임 값».  ★★이 규칙이 **세 곳**에 적혀 있었다
                #   (`val()` · `Let` · 여기) — 그래서 타입이 갈릴 수 있었다.
                return Val("val")
            if e.id in self.spec_params:
                self.axes_read.add(e.id)     # 이 특수화가 «실제로 본» 축
            if isinstance(v.operand, dict) and v.operand.get("node") is not None:
                self.use_import(v, ctr)
            if e.id in getattr(self, "res_lets", {}):
                node, _ = self.res_lets[e.id]
                self.res_lets[e.id] = (node, True)
            return v
        if isinstance(e, A.Index):
            return Val("place", operand=self.make_place(e, env, ctr, st, spec))
        if isinstance(e, A.StrPlace):
            return Val("place", operand=self.make_str_place(e, env, ctr, st, spec))
        if isinstance(e, A.IpPlace):
            return Val("place", operand=self.make_ip_place(e, env, ctr, st, spec))
        if isinstance(e, A.BranchPlace):
            return Val("place", operand=self.make_branch_place(e, env, ctr, st, spec))
        if isinstance(e, A.FlagsPlace):
            return Val("place", operand=self.make_flags_place(e, env, ctr, st, spec))
        if isinstance(e, A.StkPlace):
            return Val("place", operand=self.make_stk_place(e, env, ctr, st, spec))
        if isinstance(e, A.Is):
            v = self.expr(e.val, env, ctr, st, spec)
            if v.ty != "case":
                self.err("`is` 의 왼쪽이 축 값이 아니다", e, spec)
                return Val("bool")
            _, cname, axname = v.operand
            if self.axis_case(axname, e.case) is None:
                self.err("축 `%s` 에 경우 `%s` 가 없다 — 오타가 «항상 거짓» 으로 "
                         "조용히 통과하면 안 된다" % (axname, e.case), e, spec)
                return Val("bool")
            hit = (cname == e.case)
            return Val("bool", const=(not hit) if e.neg else hit)
        if isinstance(e, A.Field):
            base = e.base
            if isinstance(base, A.Name) and env.get(base.id) is not None \
                    and env[base.id].ty == "token":
                if e.name != "count":
                    self.err("★토큰이 가진 것은 `count` 하나다 — «몇 개를 실제로 "
                             "해결했나».  나머지(호스트 주소·GPA)는 접근 기구의 "
                             "것이지 의미론이 아니다", e, spec)
                return Val("int")
            if isinstance(base, A.Name) and base.id == "FLAG":
                ctr.reads.append(dict(kind="FLAG", name=e.name, where=e.where()))
                return Val("val")     # ★런타임 상태를 읽었다
            b = self.expr(base, env, ctr, st, spec)
            if b.ty == "record":
                d = b.operand
                fv = d["fields"].get(e.name)
                if fv is None:
                    have = ", ".join(sorted(d["fields"])) or "(없음)"
                    self.err("★이 특수화의 `%s` 에는 구멍 `%s` 가 «없다» — 있는 것: %s.  "
                             "가드가 그렇게 말한다 (없는 구멍을 쓰면 링커가 채울 것이 "
                             "없다)" % (d["tname"], e.name, have), e, spec)
                    return Val("int")
                self.use_import(fv, ctr)
                d2 = fv.operand
                if d2["form"] in ("frag", "opaque"):
                    # ★불투명 구멍은 «인스턴스 태그» 로 나간다 — 자리(`MEM<w>[…]`)가
                    #   그 태그로 「어느 접근인가」를 가른다.  안 맞추면 §rmw-intent 가
                    #   «읽기·쓰기가 같은 자리인가» 를 못 봐 RMW 의도가 조용히 죽는다.
                    return Val(d2["type"],
                               operand="%s#%d" % (d2["name"], d2["inst"]))
                return fv
            if b.ty == "case":
                # ★의존 축의 페이로드 — 이 특수화의 경우에만 «있다».
                _, cname, axname = b.operand
                case = self.axis_case(axname, cname)
                for (fn_, ft) in (case.fields if case else []):
                    if fn_ == e.name:
                        # ★생성 축(reg_slot 등)은 «값» 은 불투명하되 타입은 있다 —
                        #   그래야 `GPR<w>[k.slot]` 과 `MEM<w>[k.slot]` 이 갈린다.
                        return Val(ft if ft in IMPORT_TYPES else "int")
                self.err("★이 특수화(%s = %s)에는 `%s` 라는 이름이 없다 — "
                         "의존 축의 다른 경우에만 있다"
                         % (base.id if isinstance(base, A.Name) else "?",
                            cname, e.name), e, spec)
                return Val("int")
            if b.ty == "fam":
                _, famname, memname = b.operand
                mem = self.member(famname, memname)
                self.err("family `%s` 에 속성이 없다 (`%s`) — 「읽는가/되쓰는가」는 "
                         "이제 멤버 «본문» 에서 유도된다" % (famname, e.name), e, spec)
                return Val("bool", const=False)
            self.err("`.%s` 를 여기서 쓸 수 없다" % e.name, e, spec)
            return Val("int")
        if isinstance(e, A.Unary):
            v = self.val(e.arg, env, ctr, st, spec)
            self.arith_ok(v, e, spec)
            if v.const is not None:
                if e.op == "!":
                    return Val("bool", const=(not v.const))
                if e.op == "~":
                    return Val("int", const=~v.const)
                if e.op == "-":
                    return Val("int", const=-v.const)
            return Val(_arith_ty(e.op == "!", v))
        if isinstance(e, A.Binary):
            l = self.val(e.lhs, env, ctr, st, spec)
            r = self.val(e.rhs, env, ctr, st, spec)
            # ── ★★`offset + val` — 「값에 달린 주소」 ────
            #
            # ★안을 «보는» 것이 아니라 **합성**이다.  `offset` 은 여전히 불투명하고
            #   (`types.dsl`: 「`=` 가 없다는 것이 곧 안을 안 본다」), 결과도
            #   `offset` 이라 꽂힐 수 있는 자리가 그대로 `MEM`/`FAR` 의 둘째 첨자
            #   하나다 — 이빨이 약해지지 않는다.
            # ★**`+` 하나만** 연다.  `-`·비트연산·`offset + offset` 을 열면 그것이
            #   곧 「안을 본다」이고, 번역기가 조립할 수 없는 모양이 된다.
            # ★그리고 `offset + <빌드 상수>` 도 «안» 연다: 그건 번역 시점 변위라
            #   `offset` 그릇의 `disp` 칸에 접히는 별건이다 (열면 두 길이 생긴다).
            if e.op == "+" and {l.ty, r.ty} == {"offset", "val"}:
                return Val("offset")
            self.arith_ok(l, e, spec)
            self.arith_ok(r, e, spec)
            if l.const is not None and r.const is not None:
                return Val(*self.fold(e.op, l.const, r.const))
            # ★★**연산자에서 유도되는 플래그를 계약에 남긴다** (④).
            #
            # 프리미티브 «호출»(`addc`/`subb` …)만이 아니라 중위 연산자도 플래그를 낸다 —
            #   「호스트 명령이 그냥 내고 **잔류로 남는**」 경로다.
            #
            # ★`INFIX_PRIM` 은 이미 «연산자 → 프리미티브» 표이고 `expr_prim` 이
            #   같은 표로 emit 축을 정한다.  둘째 사본이 아니라 같은 표다.
            # ★★«문맥이 어휘를 정한다» (`pure_flag_expr` 의 규약 그대로):
            #   같은 `|` 라도 자리를 물면 프리미티브고, **플래그만 물면 술어**다.
            #   SETcc/Jcc 의 `FLAG.CF | FLAG.ZF` 가 후자다 — 그걸 안 걸러서 처음에
            #   두 명령이 「CF·OF·PF·SF·ZF 를 **쓴다**」로 나왔다.  읽기만 하는
            #   명령이 쓰기로 잡히면 브릿지가 정반대로 판단한다.
            if self._in_member and e.op in INFIX_PRIM \
                    and not self.pure_flag_expr(e):
                self.apply_prim(INFIX_PRIM[e.op], ctr, e)
            return Val(_arith_ty(e.op in ("==", "!=", "<", ">", "<=", ">="), l, r))
        if isinstance(e, A.Call):
            if isinstance(e.fn, A.Name) and e.fn.id == "bulk_run":
                return self.bulk_run_check(e, env, ctr, st, spec)
            # ★§op-proc (DESIGN-PROC §16 ①) — 자리 레인 proc 몸의 proc 호출.  인자는 «실행 시간 값» 이고(§1 — 소괄호의 뜻이
            #   자리 레인과 갈린다) 결과도 런타임 값(`val`)이다.  `<…>` 는 부르는 proc 의 빌드 축 — 이름(경우)이거나 부르는 쪽의 축(값).
            _pr = next((p_ for p_ in getattr(self.prog, "procs", []) if isinstance(e.fn, A.Name) and p_.name == e.fn.id), None)
            if _pr is not None:
                _vargs = getattr(_pr, "opop", None) is not None and not getattr(_pr, "segkey", False)   # §opproc 값 인자 (즉치 · 다음 주소)
                _mk = getattr(_pr, "memkey", False) and getattr(_pr, "opop", None) is not None   # 메모리 열쇠 + 값 인자 (즉치)
                if (len(e.args) > 3) if _vargs else ((not 1 <= len(e.args) <= 3) if _mk else (len(e.args) != len(_pr.vparams))):
                    self.err("proc `%s` 는 인자 %d 개다" % (_pr.name, len(_pr.vparams)), e, spec)
                for a_ in e.args:
                    # ★§opproc — proc 판에 넘기는 메모리 «자리» 는 읽지 않는다 (셸은 EA 오프셋만 계산한다 — `lin` 과 같다)
                    if getattr(_pr, "memkey", False) and isinstance(a_, A.Name) and env.get(a_.id) is not None and env[a_.id].ty == "place":
                        continue
                    self.val(a_, env, ctr, st, spec)
                for b_ in (e.bargs or []):
                    if isinstance(b_, A.Name) and b_.id in self.spec_params:
                        self.axes_read.add(b_.id)
                return Val("val")
            return self.call(e, env, ctr, st, spec)
        self.err("알 수 없는 식", e, spec)
        return Val("int")

    def bulk_run_check(self, e, env, ctr, st, spec):
        """★`n = bulk_run(f, t, ±w)` — 튜플 토큰 위의 벌크(측정+실행 융합).  결과는
        «실제 접은 수»(int).  f=족 함수(shape) · t=`elems((…))` 튜플 토큰 · ±w=이동량."""
        if len(e.args) not in (3, 4) or not isinstance(e.args[1], A.Name):
            self.err("`bulk_run(f, t, ±w[, cont])` — 인수 셋(scan 은 넷, 둘째는 토큰 이름)이어야 한다", e, spec)
            return Val("int")
        fv = env.get(e.args[0].id) if isinstance(e.args[0], A.Name) else None
        if fv is None:
            self.err("`bulk_run` 의 첫 인수는 족 함수(`f`)여야 한다", e, spec)
        tv = env.get(e.args[1].id)
        if tv is None or tv.ty != "token" or not (tv.operand or {}).get("bulk"):
            self.err("`bulk_run` 의 둘째 인수는 `elems((…))` 로 만든 튜플 토큰이어야 한다",
                     e, spec)
        self.val(e.args[2], env, ctr, st, spec)      # ±w (이동량, 값)
        if len(e.args) >= 4:
            self.val(e.args[3], env, ctr, st, spec)  # cont_zf 리터럴 (scan)
        return Val("int")

    def arith_ok(self, v, node, spec):
        """★`reg_slot`·`imm_val` 은 산술 피연산자가 아니다 — 전자는 «어느 자원인가»,
        후자는 «코드 안의 값» 이라 EA 산술에 섞이면 층이 샌다."""
        if v.ty in IMPORT_TYPES and v.ty not in ARITH_TYPES:
            self.err("`%s` 는 산술 피연산자가 아니다 — 쓸 수 있는 자리는 `%s` 다"
                     % (v.ty, IMPORT_TYPES[v.ty]["use"]), node, spec)
        elif v.ty in ("frag", "fam", "case"):
            self.err("`%s` 는 산술 피연산자가 아니다" % v.ty, node, spec)

    def fold(self, op, a, b):
        # ★★음수를 `>>` 로 접지 않는다 — **접기와 내리기가 갈리는 자리**다.
        #   내리기(`calc.py`)의 `>>` 는 x86 그룹 2 의 **SHR**(논리)이고, 여기
        #   파이썬의 `>>` 는 음수에서 **산술**이다.  즉 같은 연산자가 「접히느냐」에
        #   따라 뜻이 달라진다.  오늘 안 물린 것은 음수가 그 자리에 안 왔을
        #   뿐이다 (`.dsl` 의 `>>` 넷은 전부 피연산자가 런타임이고 «횟수» 만 접힌다).
        #   ∴ 어느 한쪽으로 «조용히» 정하지 않고 **저자에게 묻는다**.
        #   ★`<<` 는 두 보수에서 부호와 무관하므로 그대로 둔다.
        if op == ">>" and isinstance(a, int) and a < 0:
            raise DslError("`>>` 는 **논리** 시프트다 — 음수(%d)를 밀면 접기(산술)와 "
                           "내리기(SHR)가 갈린다.  산술로 밀 뜻이면 그렇게 «적어라»"
                           % a, None)
        table = {
            "+": lambda: ("int", a + b), "-": lambda: ("int", a - b),
            "*": lambda: ("int", a * b),
            "&": lambda: ("int", int(a) & int(b)), "|": lambda: ("int", int(a) | int(b)),
            "^": lambda: ("int", int(a) ^ int(b)),
            "<<": lambda: ("int", int(a) << int(b)), ">>": lambda: ("int", int(a) >> int(b)),
            "==": lambda: ("bool", a == b), "!=": lambda: ("bool", a != b),
            "<": lambda: ("bool", a < b), ">": lambda: ("bool", a > b),
            "<=": lambda: ("bool", a <= b), ">=": lambda: ("bool", a >= b),
            "/": lambda: ("int", a // b if b else 0),
            "%": lambda: ("int", a % b if b else 0),
        }
        return table[op]()

    def axis_case(self, axname, cname):
        for c in self.axes[axname].cases:
            if c.name == cname:
                return c
        return None

    def member(self, famname, memname):
        for m in self.families[famname].members:
            if m.name == memname:
                return m
        raise KeyError(memname)

    def call(self, e, env, ctr, st, spec):
        if isinstance(e.fn, A.Name) and env.get(e.fn.id) is not None \
                and env[e.fn.id].ty == "frag":
            # `frag` 값 — 지금 선언하는 타입이 없다.  하는 일은 「코드 구멍 하나」를 싣는 것뿐이다.
            v = env[e.fn.id]
            if e.args or e.bargs:
                self.err("조각 import 는 인수를 받지 않는다 — 알아야 하면 그 축이 "
                         "소비자로 전파되고 그게 «곱» 이다", e, spec)
            self.use_import(v, ctr)
            d = v.operand
            return Val(d["type"], operand="%s#%d" % (d["name"], d["inst"]))
        if isinstance(e.fn, A.Name) and e.fn.id == "flags":
            # 값은 안 쓰고 플래그만 가져간다 — 안쪽 프리미티브가 효과를 이미 남겼다
            for a in e.args:
                self.expr(a, env, ctr, st, spec)
            return Val("unit")
        if isinstance(e.fn, A.Name) and e.fn.id in self.fns:
            bargs = [self.expr(a, env, ctr, st, spec) for a in (e.bargs or [])]
            args = [self.val(a, env, ctr, st, spec) for a in e.args]
            return self.call_fn(self.fns[e.fn.id], bargs, args, env, ctr, st, spec,
                                argnodes=e.args)
        if isinstance(e.fn, A.Name) and e.fn.id in PRIMS:
            # ★수를 «센다».  선언에 `arity`/`bargs` 를 적어 두고 아무도 안 보면
            #   그건 칸만 는 것이다 — `sext(x)`(폭 없음)가 조용히 통과해 내리기
            #   에서 터진다.  [[project_a_new_struct_field_is_silent_in_C]]
            pr = PRIMS[e.fn.id]
            nb = len(e.bargs or [])
            if nb != pr.get("bargs", 0):
                self.err("`%s` 는 «컴파일 인자»(`<…>`)가 %d 개여야 하는데 %d 개다"
                         % (e.fn.id, pr.get("bargs", 0), nb), e, spec)
            if len(e.args) != pr["arity"]:
                self.err("`%s` 는 인수가 %d 개여야 하는데 %d 개다"
                         % (e.fn.id, pr["arity"], len(e.args)), e, spec)
            for a in (e.bargs or []):
                self.expr(a, env, ctr, st, spec)
            if e.fn.id == "lin":
                # ★§invlpg-lin — 인수는 «MEM 자리의 이름» 이고 읽지 않는다 (평가하면 읽기가 계약에 적힌다).
                a0 = e.args[0] if e.args else None
                if not (isinstance(a0, A.Name) and env.get(a0.id) is not None and env[a0.id].ty == "place"):
                    self.err("`lin` 의 인수는 «자리» 이름이어야 한다 (MEM 피연산자 — 주소만 쓰고 읽지 않는다)", e, spec)
                self.apply_prim(e.fn.id, ctr, e)
                return Val("val")
            for a in e.args:
                self.expr(a, env, ctr, st, spec)
            self.apply_prim(e.fn.id, ctr, e)
            return Val("val")   # ★프리미티브는 «나가는 코드» 가 계산한다
        f = self.expr(e.fn, env, ctr, st, spec)
        if f.ty != "fam":
            self.err("부를 수 없는 것을 불렀다", e, spec)
            return Val("int")
        _, famname, memname = f.operand
        mem = self.member(famname, memname)
        fam = self.families[famname]
        if len(e.args) != len(fam.formals):
            self.err("family `%s` 는 인수 %d 개다 (%d 개를 줬다)"
                     % (famname, len(fam.formals), len(e.args)), e, spec)
            return Val("int")
        # ★인수는 «자리» 다 — 읽기/쓰기는 멤버 본문이 결정한다.  그래서 여기서
        #   미리 읽지 않는다 (읽으면 안 쓰이는 죽은 읽기가 계약에 적힌다).
        argv = []
        for a in e.args:
            if isinstance(a, A.Name) and env.get(a.id) is not None \
                    and env[a.id].ty == "place":
                argv.append(env[a.id])
            else:
                argv.append(self.expr(a, env, ctr, st, spec))
        fenv = dict(env)
        for nm, v in zip(fam.formals, argv):
            fenv[nm] = v
        self._in_member += 1
        for st_ in mem.body:
            self.stmt(st_, fenv, ctr, st, spec)
        self._in_member -= 1
        return Val("unit")

    def apply_prim(self, prim, ctr, node):
        p = PRIMS[prim]
        for fl in sorted(p["derives"]):   # 재현 가능한 산출물을 위해 정렬
            ctr.flags_derived.add(fl)
            ctr.writes.append(dict(kind="FLAG", name=fl, where=node.where()))
        if p["reads_cf"]:
            ctr.reads.append(dict(kind="FLAG", name="CF", where=node.where()))


BUILTIN_CALLS = ("flags",)


def free_names(e):
    """식에 나오는 자유 이름 (FLAG.* 의 base 와 프리미티브 이름은 제외)."""
    out = []

    def walk(x):
        if isinstance(x, A.Name):
            out.append(x.id)
        elif isinstance(x, A.Binary):
            walk(x.lhs); walk(x.rhs)
        elif isinstance(x, A.Unary):
            walk(x.arg)
        elif isinstance(x, A.Call):
            if not (isinstance(x.fn, A.Name)
                    and (x.fn.id in PRIMS or x.fn.id in BUILTIN_CALLS)):
                walk(x.fn)
            for a in x.args:
                walk(a)
        # Field: FLAG.CF 등 — 자원 접근이지 자유 이름이 아니다
    walk(e)
    return out
