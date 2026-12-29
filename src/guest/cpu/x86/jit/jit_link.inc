/* ── JIT 링커 — 손 스텐실을 «놓고 채우는» 층 ──────────────────────────────────
 *
 * ★손으로 쓴 «한 벌» 이다.  조각(`jlink_frag_t`) = jit.c 가 부팅에 굽는 손 꼬리 스텐실 · 놓기 = `jlink_place`.
 *   지금 굽는 조각은 값 구멍(편 그릇 · k)과 내보내는 rel32 만 든다 — 코드 구멍·재료 갈래를 드는 조각은 없다.
 *
 *   ① 조각을 «놓는다»        — memcpy
 *   ② 값 구멍을 «채운다»      — 길이 불변.  바이트만
 *   ③ 코드 구멍에 «꽂는다»    — 해결자 `jit_link_access`.  ★길이가 가변이 되는 유일한 자리
 *   ④ 점프를 재배치한다       — 건너뛴 코드 구멍의 순증 길이만 더한다
 *   ⑤ 내보내는 rel32 의 «놓인» 자리를 돌려준다
 *
 * ★좌표는 **조각 상대 하나**다 — 놓을 때 «삽입 델타» 를 더한다:
 *
 *     delta_before(o) = Σ (hlen[s] − size[s])  for hole[s].at + size[s] <= o
 *
 * ★경계 규칙은 `<=` 다: 삽입 지점과 «같은» 오프셋의 바이트는 꽂힌 코드 **뒤**에 온다.
 * ★proc 굽기(jit.c `jit_proc_acc`)는 놓기 없이 해결자를 곧장 부른다 — 레시피 2 · 6 · 7 · 8.
 * ★링커는 `jit_cpu_t` 를 모른다 — 자원 레이아웃은 호스트(jit_link_host.inc)가 준다.
 *
 * ── 「거절 > 침묵」 ────────────────────────────────────────────────────────
 *
 * 채울 수 없는 구멍·넘치는 버퍼는 전부 **0 을 돌려준다**.  ★조용히 반쯤 놓지 않는다.
 */


/* ── 잔류 «효과» — 값이 아니라 효과다 ───────────────────────────────────
 *   브릿지 뒤의 잔류를 `live` 라 하면:   DEAD → 0        LIVE → 1        KEEP → live
 *   값은 놓기가 푼다 (`jlink_frame`). */
#define JLINK_FLE_KEEP    0u   /* 그대로 흘린다 — 잔류를 안 건드린다 */
#define JLINK_FLE_LIVE    1u   /* 언제나 낸다 */
#define JLINK_FLE_DEAD    2u   /* 언제나 죽인다 (자기가 `c->rflags` 에 앉혔다) */

/* ── x87 «상주» 계약 — 위 잔류 효과의 거울 ──────────────────────────────────
 *   요구(`fp_req`)와 효과(`fp_eff`), 경계 연산을 내는 브릿지(`jed_fp_bridge`).
 * ★`ANY` 가 기본값(0)이다 — 정수 코드는 게스트 FP 가 얹혀 있는 동안에도 안전하다. */
#define JLINK_FP_ANY      0u   /* 상관없다 — 상주 여부가 이 조각의 동작을 안 바꾼다 */
#define JLINK_FP_RESIDENT 1u   /* 게스트 FP 가 호스트 FPU 에 «얹혀» 있어야 한다 */
#define JLINK_FP_FLUSHED  2u   /* 얹혀 있으면 «안» 된다 — 이미지를 직접 본다 */

#define JLINK_FPE_KEEP    0u   /* 상주 상태를 안 건드린다 */
#define JLINK_FPE_LIVE    1u   /* 나갈 때 얹혀 있다 */
#define JLINK_FPE_DEAD    2u   /* 나갈 때 내려져 있다 */

/* ── 구멍의 «자리» 하나 — 자리마다 바이트 번호가 0 에서 시작하고, `bias` 도 자리마다다. */
typedef struct {
    UINT16 off;     /* ★조각 «안» 의 오프셋 — 좌표가 하나다 (R1a) */
    INT8   bias;    /* 출처 식의 편차 — ★SLOT 일 때만 뜻이 있다.  ★REG 는 «REX 바이트까지의 거리»(음수) */
    UINT8  kind;    /* ★REG 구멍의 «필드»(`JLINK_RF_*`).  다른 레시피는 0 */
    /* ★§place-rt — 놓기가 자리마다 다시 세던 것 (처음 놓을 때 `jlink_rt_derive` 가 한 번 채운다) */
    UINT8  rt_mat;  /* 이 자리가 «시작하는» 재료 구멍 번호 · 0xFF = 재료 밖 */
    UINT8  rt_bad;  /* 재료와 «일부만» 겹친다 (bit0 = off · bit1 = off+bias 의 REX 자리) — 놓기가 거절한다 */
    UINT8  rt_nb;   /* off 앞에서 끝나는 코드 구멍 수 (삽입 델타의 첨자) */
    UINT8  rt_nbb;  /* off+bias 앞에서 끝나는 코드 구멍 수 */
} jlink_loc_t;

/* ── 레지스터 구멍 — 값 구멍의 한 레시피 ─────────────────────────────────
 * 재료는 SLOT 과 같은 «자리 + 색인» 이고, 변위 대신 그 게스트 레지스터의 **집**(호스트 레지스터 번호)을
 * ModRM/SIB/옵코드의 3 비트 + REX 1 비트에 «패치» 한다 (길이 불변 — REX 는 통째로 다시 쓴다).
 * `bias` 는 그 자리에서 REX 바이트까지의 거리다. */
#define JLINK_RF_REG    1u   /* ModRM.reg  (bits 5:3) + REX.R */
#define JLINK_RF_RM     2u   /* ModRM.rm   (bits 2:0) + REX.B — mod=11 레지스터 직접 */
#define JLINK_RF_BASE   3u   /* SIB.base   (bits 2:0) + REX.B */
#define JLINK_RF_INDEX  4u   /* SIB.index  (bits 5:3) + REX.X */
#define JLINK_RF_OPREG  5u   /* 옵코드 하위 3 비트 (B8+r · 50+r …) + REX.B */
/* 구멍의 «읽기/쓰기» — SLOT(메모리 파일 직접 접근)과 REG(잔류 가정) 둘 다 든다.
 * 링커가 더티 계승·flush 집합을 세는 재료다. */
#define JLINK_RW_R      1u
#define JLINK_RW_W      2u
/* ★REG 구멍의 `size` 는 언제나 0 (비트 패치). */

/* REG 구멍의 «현재 값» 을 바이트에서 읽는다. */
static __attribute__((unused)) UINT8 jlink_reg_field_read(const UINT8 *buf, UINT32 p, INT8 rexbias, UINT8 kind)
{
    UINT8 rex = rexbias ? buf[(UINT32)((INT32)p + rexbias)] : 0x40u, lo, hi;
    switch (kind) {
    case JLINK_RF_REG:   lo = (UINT8)((buf[p] >> 3) & 7u); hi = (UINT8)((rex >> 2) & 1u); break;
    case JLINK_RF_INDEX: lo = (UINT8)((buf[p] >> 3) & 7u); hi = (UINT8)((rex >> 1) & 1u); break;
    default:             lo = (UINT8)(buf[p] & 7u);        hi = (UINT8)(rex & 1u);        break;
    }
    return (UINT8)(lo | (hi << 3));
}

/* ★REG 구멍 하나를 «패치» 한다 — 3 비트 + REX 1 비트.  REX 는 통째로 다시 쓴다.
 *   0 = 그 자리에 REX 가 없다 (굽기 결함 — 조용히 넘기지 않는다). */
static int jlink_reg_patch(UINT8 *buf, UINT32 p, INT8 rexbias, UINT8 kind, UINT8 hr)
{
    UINT32 rp = (UINT32)((INT32)p + rexbias);
    UINT8 hi = (UINT8)((hr >> 3) & 1u), lo = (UINT8)(hr & 7u), rexbit;
    if (rexbias == 0) {                        /* ★REX 없는 자리 (w=1) — 답은 0~7 뿐 */
        if (hr >= 8u) return 0;
        switch (kind) {
        case JLINK_RF_REG: case JLINK_RF_INDEX: buf[p] = (UINT8)((buf[p] & ~0x38u) | (lo << 3)); return 1;
        case JLINK_RF_RM: case JLINK_RF_BASE: case JLINK_RF_OPREG: buf[p] = (UINT8)((buf[p] & ~0x07u) | lo); return 1;
        default: return 0;
        }
    }
    if ((buf[rp] & 0xF0u) != 0x40u) return 0;
    switch (kind) {
    case JLINK_RF_REG:   buf[p] = (UINT8)((buf[p] & ~0x38u) | (lo << 3)); rexbit = 0x04u; break;
    case JLINK_RF_INDEX: buf[p] = (UINT8)((buf[p] & ~0x38u) | (lo << 3)); rexbit = 0x02u; break;
    case JLINK_RF_RM:
    case JLINK_RF_BASE:
    case JLINK_RF_OPREG: buf[p] = (UINT8)((buf[p] & ~0x07u) | lo);        rexbit = 0x01u; break;
    default: return 0;
    }
    buf[rp] = (UINT8)((buf[rp] & ~rexbit) | (hi ? rexbit : 0u));
    return 1;
}

/* (입력 선언 `jlink_var_t` 와 인수 바이트열 상한은 `jit_internal.h`.) */

/* 값 구멍의 레시피 — 번호는 `JLINK_RCP_VAL_BASE` 를 더해 쓴다. */
#define JLINK_ROLE_SLOT  0u   /* 자원 자리 — 변위 한 바이트 */
#define JLINK_ROLE_IMM   1u   /* 코드 안의 값 — `size` 바이트, 리틀엔디언 */
/* 자리의 «첨자» — 변위가 아니라 번호 그대로. */
#define JLINK_ROLE_IDX   2u
/* 원천 세그먼트 번호 (접두사가 덮은 값) — 값 그대로. */
#define JLINK_ROLE_SEG   3u
/* 레지스터 구멍 — 번호는 TC 구간 뒤다 (`JLINK_RCP_IS_TC` 가 안 삼키게). */
#define JLINK_ROLE_REG   12u
#define JLINK_MAX_VAR    JLINK_MAX_OPND
/* 한 값 구멍의 «자리» 수 상한. */
#define JLINK_MAX_LOC    6u

/* `memf` 바이트의 «게이트 절반».  의도 비트(`JIT_MEMF_RMW` · `JIT_MEMF_RES`)는 이 밖에 산다 (jit_link_host.inc 의 단언). */
#define JLINK_MEMF_GATE  0x0Fu

/* 접근 레시피 하나의 «호출 프레임» — 해결자(`jit_link_access`)가 읽는다.  놓기는 구멍에서 세우고(`jlink_frame`),
 * proc 굽기는 생성된 proc 방출 함수가 채워 넘긴다. */
typedef struct {
    UINT8 hr;       /* 목적 호스트 레지스터 (읽기) */
    UINT8 defer;
    /* `memf` — 아래 절반(`JLINK_MEMF_GATE`)은 접근 카테고리, 위 절반은 해결자만 읽는 «의도» (RMW · RES). */
    UINT8 memf;
    /* 이 자리의 잔류 — 프레임에서는 값(0/1).  구멍은 «효과»(`JLINK_FLE_*`)를 들고 `jlink_frame` 이 푼다. */
    UINT8 fl_at;
    /* 규약 — 값이 «지금» 있는 곳(from_hr)과 받는 곳(to_hr).  다르면 링커가 규약 어댑터를 낸다 (`jlink_adapt`). */
    UINT8 from_hr;
    UINT8 to_hr;
    /* 접근의 «폭» */
    UINT8 w;
    /* «에러코드» — -1 = 없음이라 부호 있는 칸이다. */
    INT8  err;
    /* `prim` — 겹 호출 레시피의 «겹 번호» (상수). */
    UINT8 prim;
    /* 「값에 달린 주소」(`MEM<w>[seg : ea + v]`)의 덧셈 레지스터 번호 (규약 `R8`–`R11`) · 0 = 덧셈 없음. */
    UINT8 add_hr;
    /* «움직이는 자리»(STR)의 굳은 사실 한 바이트 — 인덱스 슬롯 | a32 | 세그먼트 (아래). */
    UINT8 strp;
    /* 재료의 «마디» 둘 — 세그먼트 · 유효주소 (안 쓰는 칸은 `JLINK_OFF_NONE`). */
    UINT8 seg_off, ea_off;
} jlink_acc_t;

/* (`JLINK_MAX_ARGB` — 인수 바이트열 상한 — 는 `jit_internal.h`) */

#define JLINK_NO_HR  0xFFu     /* 값을 넘기지 않는다 (읽기 접근) */

/* ── «움직이는 자리» 의 굳은 사실 한 바이트 (레시피 7·8) ─────────────────
 * 인덱스 슬롯(3 비트) · 주소 크기(1) · 세그먼트(3) · 잔류(비트 7).  정의는 `jit_internal.h` —
 * 생성된 proc 방출 함수와 해결자가 같은 매크로를 쓴다. */

/* 한 조각이 굽는 절대 주소 칸 수. */
#define JLINK_MAX_RELOC  8u
/* ── 번역 시간 상수 — «배치» 가 채운다.  `k` = 이 명령이 블록에서 몇 번째인가. */
#define JLINK_TC_BLOCK_K  0u
/* «배치가 아는 64 비트 값» (8 B) — 편 그릇 `jea_pack`.  배치마다 달라진다. */
#define JLINK_TC_JEA     1u
/* ── 배치의 사실 «rip» — **절대 rip** 이다 ───────────────────────────────
 * 진입 rip 이 블록 키에 들어 번역 시간 상수다 (`g_xlate_rip + cum[k] + …`).  16 비트 CS 의 감김은
 * 소비자가 한다 (`je_commit_rip` 의 movzx).
 *
 *     NEXT_RIP    = **다음 명령**의 rip
 *     TARGET_RIP  = **분기 목표**의 rip */
#define JLINK_TC_NEXT_RIP    2u
#define JLINK_TC_TARGET_RIP  3u
/* ── 블록의 «위치» 둘 (§blk-const) — 자기수정 판정 「이 쓰기가 [blk_gpa, blk_gpa+nbytes) 안인가」 ──
 *     BLOCK_GPA    배치가 안다 (`H->blk_gpa`).
 *     BLOCK_NBYTES 배치는 **모른다** — 놓을 때 자리표시자를 굽고 번역 끝에서 채운다.
 * ★★자리표시자가 **0 이 아니라 `0xFFFFFFFF`** 인 것이 설계다: 채우기를 빠뜨리면
 *   `cmp/jb` 가 **항상** 성립해 전부 깔때기로 간다 = 느려질 뿐 **틀리지 않는다**.
 *   → [[feedback_prefer_the_failure_you_can_see]] */
#define JLINK_TC_BLOCK_GPA    4u
#define JLINK_TC_BLOCK_NBYTES 5u
/* ★§x87-ptr — «이 명령» 의 rip (절대값 = 진입 rip + `b->cum[k]`).  NEXT_RIP 의
 *   짝이고 같은 부류: 배치만 안다.  x87 조각이 FIP 를 적는 데 쓴다. */
#define JLINK_TC_CUR_RIP         6u
/* ★«분기 자리»: 조건 종결자(jcc·loop·jcxz)의 `jcc rel32` 의 rel32.  값이 아니라 **자리**다 — 놓기는 0 을
 *   쓰고 놓인 오프셋을 `H->brsite_out` 으로 돌려준다; 번역 꼬리(§2-c 둘째 자리)가 taken 팔을 내며 그 rel32 를 채운다.
 *   rip 두 개(폴스루·taken)는 조각이 아니라 꼬리가 팔마다 `mov dword [rip], imm32` 로 쓴다. */
#define JLINK_TC_BRANCH_SITE     7u
/* ★§pacer — 조각 출구의 이탈값 `mov esi, imm32` (done = k).  `BLOCK_K` 와 같은 k 에 그 출구의 사이클 칸을 얹는다
 *   (`JIT_RET_CYC_SHIFT`, 페이서가 꺼지면 0) — 스텁 인자 `mov edi, k` 는 여전히 `BLOCK_K` 다.  번호 8 은 레시피가
 *   `JLINK_RCP_REG`(28)와 겹쳐 9 다. */
#define JLINK_TC_EXIT_K          9u
/* ★§opcall — proc 을 부르는 `call rel32` 의 rel32.  그 자리에 proc 표 첨자가 구워져 있고, 놓기가 첨자를 읽어
 *   «재배치 자리» 로 적고(0 을 쓴다) 블록 배치가 rel32 를 채운다 (스텁 `call` 과 같은 길). */
#define JLINK_TC_PROC_CALL      10u
/* ★§opproc — 세그먼트 «레지스터» 열쇠(표지 비트 30)의 proc 첨자 힌트 (0xFFFFFFFF = 없음 → 놓기가 거절한다) */
static UINT32 g_jlink_proc_ix_hint = 0xFFFFFFFFu;
#define JLINK_TCM(kind)       ((UINT16)(1u << (kind)))   /* `jlink_frag_t.tcmask` 의 비트 */
/* ── ★★rip 의 «끝» — 조각 헤더 `ripf` 의 비트 (계약 `advances_rip`/`sets_rip`/`repeats`) ──
 *   DONE  — `done` 에 닿았고 rip 을 안 썼다: 번역기가 누적 모델로 rip 을 올린다
 *   SETS  — rip 자리(`BRANCH`/`IPVAL`)에 썼다: 이 명령이 rip 을 정했다 → 블록 끝
 *   AGAIN — `again` 이 있다: 같은 자리로 되돈다 (REP)
 *   셋 다 0 — 끝까지 못 간다 (`raise` 뿐인 UD): 이 명령까지 하고 끊는다 (`ends_soft`) */
#define JLINK_RIP_DONE   1u
#define JLINK_RIP_SETS   2u
#define JLINK_RIP_AGAIN  4u
/* 채우기 전의 값 — 「아직 모른다」이고, 그 뜻이 «전부 slow» 다. */
#define JLINK_BLK_NBYTES_OPEN 0xFFFFFFFFu

/* 코드 구멍을 «건너뛰는» rel32 자리 — 구멍 쪽에 적는다.  놓을 때 건너뛴 구멍의 순증 길이만 더한다
 * (자리가 삽입 지점보다 앞이면 더하고, 뒤면 뺀다). */
#define JLINK_MAX_REL    4u
typedef struct {
    UINT16 off;     /* rel32 가 사는 자리 — 조각 상대 */
} jlink_rel_t;

/* ── ★내보내는 rel32 (R2a) — 「목표를 **소비자가** 정한다」 ────────────────
 *
 * 구멍의 `rel[]` 은 「내 안의 구멍을 건너뛰는 rel 을 보정한다」이지 「목표를 네가 정해라」가
 * 아니다.  세그먼트 게이트의 `jcc → slow` 처럼 **목표가 조각 밖**인 분기는 조각이
 * 변위를 굽을 수 없고, 놓은 «뒤» 에 호출처가 `je_patch_fwd` 로 메운다.
 *
 * ★조각은 그 자리의 «좌표» 만 들고, 놓기가 **최종 절대 자리**로 바꿔 내보낸다
 *   (삽입 델타가 이미 더해진 값).  받을 그릇이 없으면 **거절한다** — 내보낼 자리를
 *   가진 조각을 조용히 놓으면 그 분기가 0 을 가리킨 채 남는다. */
#define JLINK_MAX_EXIT   8u   /* 열린 쓰기 꼬리가 느린 분기 다섯을 «내보낸다» */
typedef struct {
    UINT16 off;     /* rel32 가 사는 자리 — 조각 상대 */
} jlink_exit_t;

/* ── 주소 (R1b) — «앱 초기화 1 회» 에 채워진다 ────────────────────────────
 * ★채운 뒤에도 **표를 지우지 않는다** (문서 §2.6): 지우면 파일의 뜻이 「초기화가
 *   돌았는가」에 달리고, 그 구분 안 되는 두 상태가 이 프로젝트가 물린 부류다. */
#define JLINK_ADDR_DATA  0u   /* 절대 8 바이트 데이터 주소 */
#define JLINK_MAX_ADDR   JLINK_MAX_RELOC
#define JLINK_MAX_ALOC   4u
typedef struct {
    UINT8 kind, sym, nloc, _r;
    jlink_loc_t loc[JLINK_MAX_ALOC];
} jlink_addr_t;

/* ── 코드 구멍의 «재료» — 레시피별 arm (판별자 = 구멍의 `recipe`) ───────────
 * ★크기는 «합» 이 아니라 «최대» 이고 `raw` 가 못박는다.
 * ★`from_hr`/`to_hr` · `fl_at` 은 레시피와 무관해 구멍의 공통 칸이다. */
typedef union {
    /* `w` = **접근 폭** (`MEM<w>` 는 w · `FAR<w>` 는 w+2) · 마디 둘(seg · ea) · `add` = 「값에 달린 주소」의
     *   덧셈 레지스터 (0 = 없음). */
    struct { UINT8 hr, w, memf, seg, ea, add; } mem_r;    /* 0 mem_read  */
    /*                              */      /* 1 — ★빈 arm */
    /*                              */      /* 2 smc_bail — ★빈 arm */
    struct { UINT8 hr, w;        } pop;     /* 3 pop  */
    struct { UINT8 w;            } push;    /* 4 push */
    struct { UINT8 hr, ea;       } lea;     /* 5 lea_ea — 마디 하나 */
    /*                              */      /* 6 sp_undo — ★빈 arm (§sp-undo) */
    /* ★10 bp_read — 스택 «폭» 으로 접히는 SS:(E)BP 읽기 (LEAVE).  SP 는 안 만진다.
     *   pop 과 같은 재료(hr·w) — 주소의 밑이 SP 가 아니라 BP 일 뿐. */
    struct { UINT8 hr, w;        } bp_r;    /* 10 bp_read */
    /* «움직이는 자리»(문자열) — `strp` 한 바이트가 슬롯·주소크기·세그먼트 셋을 진다.  `seg` = 마디 오프셋 —
     *   세그먼트가 못박힌 폼(STOS/SCAS)은 `JLINK_OFF_NONE` 이고 `strp` 상수가 다 진다. */
    struct { UINT8 hr, w, strp, seg; } str_r;   /* 7 str_load  */
    struct { UINT8 w, strp, seg, defer; } str_w;   /* 8 str_store — `defer`: 자리 전진이 저장 «뒤» 에 온다 (SMC 지연, P1) */
    /* 9 x87_ptr — x87 mem-form 피연산자의 «호스트 주소».  재료는 마디 둘 (`mem_read` 와 같은 자리). */
    struct { UINT8 seg, ea;          } x87p;    /* 9 x87_ptr   */
    /* ★13 lin_addr (§invlpg-lin, 2026-10-04) — MEM 피연산자의 «선형 주소» 를 접근 없이 hr 로 (세그 base + EA, 32 비트
     *   감김 · 한계 검사 없음 — INVLPG 는 세그먼트 예외를 안 낸다).  재료는 마디 둘(`mem_read` 와 같은 자리) + hr. */
    struct { UINT8 hr, seg, ea;      } lin;     /* 13 lin_addr */
    /* ★«맨몸» — 크기를 이 칸이 못박고, memcmp·memset 이 이것을 쓴다. */
    UINT8 raw[6];
} jlink_mat_t;


/* ── 레시피 번호 — 코드 구멍 0..13 · 값 구멍 16.. (떨어뜨려 둔 것은 둘이 섞였을 때 조용히 통하지 않게). */
#define JLINK_RCP_VAL_BASE  16u
#define JLINK_RCP_SLOT      (JLINK_RCP_VAL_BASE + JLINK_ROLE_SLOT)
#define JLINK_RCP_IMM       (JLINK_RCP_VAL_BASE + JLINK_ROLE_IMM)
#define JLINK_RCP_IDX       (JLINK_RCP_VAL_BASE + JLINK_ROLE_IDX)
#define JLINK_RCP_SEG       (JLINK_RCP_VAL_BASE + JLINK_ROLE_SEG)
#define JLINK_RCP_REG       (JLINK_RCP_VAL_BASE + JLINK_ROLE_REG)   /* 28 */
/* ── «블록의 사실» 도 값 구멍이다 — 재료가 인수가 아니라 배치의 문맥에서 온다 (`H->k` · `H->jea` · rip …).
 *   번호 = `JLINK_RCP_TC_BASE + JLINK_TC_*`. */
#define JLINK_RCP_TC_BASE   (JLINK_RCP_VAL_BASE + 4u)
#define JLINK_RCP_BLOCK_K   (JLINK_RCP_TC_BASE + JLINK_TC_BLOCK_K)
#define JLINK_RCP_JEA  (JLINK_RCP_TC_BASE + JLINK_TC_JEA)
#define JLINK_RCP_NEXT_RIP     (JLINK_RCP_TC_BASE + JLINK_TC_NEXT_RIP)
#define JLINK_RCP_TARGET_RIP   (JLINK_RCP_TC_BASE + JLINK_TC_TARGET_RIP)
#define JLINK_RCP_BLOCK_GPA (JLINK_RCP_TC_BASE + JLINK_TC_BLOCK_GPA)
#define JLINK_RCP_BLOCK_NB  (JLINK_RCP_TC_BASE + JLINK_TC_BLOCK_NBYTES)
#define JLINK_RCP_CUR_RIP      (JLINK_RCP_TC_BASE + JLINK_TC_CUR_RIP)
#define JLINK_RCP_BRANCH_SITE  (JLINK_RCP_TC_BASE + JLINK_TC_BRANCH_SITE)
#define JLINK_RCP_EXIT_K       (JLINK_RCP_TC_BASE + JLINK_TC_EXIT_K)
#define JLINK_RCP_PROC_CALL    (JLINK_RCP_TC_BASE + JLINK_TC_PROC_CALL)
#define JLINK_RCP_IS_TC(r)  (((r) >= JLINK_RCP_TC_BASE && (r) <= JLINK_RCP_BRANCH_SITE) || (r) == JLINK_RCP_EXIT_K || (r) == JLINK_RCP_PROC_CALL)
/* ── 구멍은 두 종류 ─────────────────────────────────────────────────────
 * 코드 구멍은 **기구를 낸다** (길이 가변 — 삽입 지점 `at` · 그것을 건너뛰는 `rel`).
 * 값 구멍은 **자리에 값을 쓴다** (길이 불변 — `size` · 자리 목록 `loc`). */

/* 코드 구멍 — 「여기서 기구를 낸다」.  길이가 가변이다. */
typedef struct {
    UINT8  recipe;      /* JLINK_RCP_* (0..13) */
    UINT8  nrel;
    UINT8  from_hr, to_hr;   /* ★규약 — 레시피와 무관하게 링커가 읽는다 */
    UINT8  fl_at;            /* ★이 자리의 잔류 «효과» (`JLINK_FLE_*`) */
    /* ★§win-frag — 이 구멍 «바로 뒤» 명령이 `[rsi]` 접근이면 그 사실 (`JE_WFA_*`)과 길이·목적 레지스터 (`wfl`).  0 = 접근이 아니다. */
    UINT8  wfa, wfl;
    /* ★§mat-hole — 구멍의 «크기».  0 = 위치만 (레시피 바이트가 그 자리에 끼워진다) · > 0 = 조각 바이트 [at, at+size) 가
     *   «재료» — 링크 때 레시피 바이트로 대체된다 (값 구멍은 재료보다 먼저 채운다). */
    UINT8  size;
    UINT16 at;               /* 삽입 지점 */
    jlink_mat_t m;           /* 레시피별 재료 arm */
    jlink_rel_t rel[JLINK_MAX_REL];  /* 이 구멍을 «건너뛰는» rel32 자리 */
} jlink_chole_t;
static const jlink_chole_t *g_jl_cur_hole;   /* §win-frag — 놓기가 지금 채우는 코드 구멍 (해결자가 `wfa` 를 본다) */

/* ── 값 구멍의 «재료» arm — 인수 바이트열의 마디 «오프셋» ─────────────────────
 * SLOT 은 자리(`JED_PLC_*`)를 함께 든다 — `GPR<1>[4]` = AH · `GPR<4>[4]` = ESP 라 색인만으로 안 닫힌다.
 * ★`csize` 는 «그릇» 의 바이트 수다 (`size` 는 코드에 쓰는 바이트 수 — 다르다). */
typedef union {
    struct { UINT8 off, csize; } imm;   /* IMM  — 그 마디의 값을 꺼낸다 */
    struct { UINT8 off;        } idx;   /* IDX  — 색인을 그대로 (그릇 1 B) */
    struct { UINT8 off, plc;   } slot;  /* SLOT — 색인 + **자리** (`JED_PLC_*`) */
    /*                         */       /* TC — ★빈 arm (재료가 배치 문맥에서 온다) */
    /* ★«맨몸» — 크기를 이 칸이 못박고, memcmp·memset·직렬화가 이것을 쓴다. */
    UINT8 raw[2];
} jlink_vmat_t;

/* 「선언에 없다」 = `JLINK_OFF_NONE` (jit_internal.h) — 오프셋 0 은 «첫 바이트» 이기도 하다. */

/* 값 구멍 — 「이 자리들에 이 값을 쓴다」.  길이가 불변이다. */
typedef struct {
    UINT8  recipe;      /* JLINK_RCP_SLOT · IMM · IDX · TC_* — «기구» */
    UINT8  size;        /* 1·2·4·8 — 쓰는 바이트 수.  ★«자리의 폭» 이 아니다 */
    UINT8  nloc;
    UINT8  rw;          /* ★`JLINK_RW_*` — SLOT·REG 가 든다.  나머지는 0 */
    jlink_vmat_t m;     /* ★레시피별 «재료» — 코드 구멍의 `m` 과 같은 규율 */
    jlink_loc_t loc[JLINK_MAX_LOC];
} jlink_vhole_t;


/* 「인수 바이트열의 어느 마디인가」 — 재료를 «안 쓰는» 레시피(TC)는 0 이다. */
static UINT8 jlink_vmat_of(const jlink_vhole_t *v)
{
    return (v->recipe == JLINK_RCP_SLOT || v->recipe == JLINK_RCP_REG) ? v->m.slot.off
         : (v->recipe == JLINK_RCP_IMM)  ? v->m.imm.off
         : (v->recipe == JLINK_RCP_IDX)  ? v->m.idx.off
         : (v->recipe == JLINK_RCP_SEG)  ? v->m.idx.off : 0u;
}

/* 그 마디의 «그릇» 바이트 수 — IMM 만 축마다 다르다 (나머지는 1 B 잎이다). */
static UINT8 jlink_vmat_csize(const jlink_vhole_t *v)
{
    return (v->recipe == JLINK_RCP_IMM) ? v->m.imm.csize : 1u;
}

/* 코드 구멍 둘이 «같은 재료» 인가 — 재료(`m.raw`)·규약·잔류만 본다 (자리 `at`·`loc`·`rel` 은 안 본다).
 * ★`recipe` 가 같아야 arm 이 같은 뜻이므로 **먼저** 본다. */
static __attribute__((unused)) int jlink_mat_same(   /* 앱 빌드엔 쓰는 곳이 없다 */
    const jlink_chole_t *x, const jlink_chole_t *y)
{
    return x->recipe == y->recipe
        && x->from_hr == y->from_hr && x->to_hr == y->to_hr
        && x->fl_at == y->fl_at
        && !__builtin_memcmp(x->m.raw, y->m.raw, sizeof x->m.raw);
}

/* ── 조각 하나 — 머리는 «고정», 배열은 «가변» ──────────────────────────────
 * ★같은 구조체가 «굽기 자리»(`jlink_scratch_t` 에 묶는다)와 «저장»(`jlink_pack` 이 아레나로 딱 맞게) 둘 다에 쓰인다. */
typedef struct {
    /* `nopnd` = 인자 수 · `nchole` = 코드 구멍 수 · `naddr` = 절대 주소 칸 수 */
    UINT8  nopnd, nchole, naddr;
    /* 집 계약 — 1 = 집이 산 채로 돈다 · 2 = wrap (머리 flush-8 · 꼬리 reload-8, 구멍은 집이 죽은 자리) · 0 = 잔류 폼 없음 */
    UINT8  homes;
    UINT8  nexit;                     /* ★내보내는 rel32 자리 수 (R2a) */
    UINT8  memf_all;                  /* 접근 카테고리의 합 — 앞에서 «한 번에» 본다 */
    UINT8  built;
    /* x87 상주 계약 (`JLINK_FP_*` · `JLINK_FPE_*`) — 기본값 0 = ANY · KEEP. */
    UINT8  fp_req, fp_eff;
    /* ★§x87-silicon-trap — 실리콘 트랩 자리가 있다 (x87 waiting op — #MF).  놓기가 그 «놓인» 자리를 `H->trap_out` 으로
     *   돌려준다 — 시그널 핸들러가 rip 을 `k` 로 되돌리는 재료다. */
    UINT8  fp_trap;
    /* 그 트랩 자리에서의 잔류 «효과» (`JLINK_FLE_*`) — 조각 전체의 `fl_eff` 로 추정하면 틀린다. */
    UINT8  trap_fl;
    /* rip 의 «끝» (`JLINK_RIP_*`) — 놓는 쪽이 「블록 끝」·「이 명령까지」를 여기서 유도한다. */
    UINT8  ripf;
    /* 이 조각이 든 «배치의 사실» 구멍 종류 — 비트 = `JLINK_TC_*`. */
    UINT16 tcmask;
    UINT16 trap_at;                   /* 트랩 자리 (조각 상대) */
    UINT16 len;                       /* 조각의 «자기» 바이트 수 (구멍 제외) */
    UINT16 cap;                       /* `bytes` 자리의 용량 (놓인 것은 len 과 같다) */
    /* ★§place-rt — 조각의 고정 사실인데 놓을 때마다 다시 세던 것.  처음 놓을 때 `jlink_rt_derive` 가 한 번 채운다 (_rt_ok). */
    UINT8  _rt_ok, _rt_res, _rt_has_w, _rt_anym, _rt_order;
    /* ★§place-rt — 인수 바이트열의 자리: 피연산자 i 의 REG · IMM(+그릇 크기) · SEG · EA 마디 오프셋 (없으면 JLINK_OFF_NONE).  `rt_aok` 로 한 번. */
    UINT8  rt_aok, rt_immask, rt_reg[3], rt_imm[3], rt_isz[3], rt_seg[3], rt_ea[3];
    UINT8         *bytes;
    /* ★입력 선언 (C1) — 「무엇을 넘겨야 하나」.  구멍이 «아니다». */
    UINT8          nvar;
    jlink_var_t   *var;               /* [nvar] */
    /* 구멍 — 종류마다 배열 하나.  코드 구멍은 `at` 오름차순. */
    UINT8          nvhole;
    jlink_chole_t *chole;             /* [nchole] — 코드 구멍 */
    jlink_vhole_t *vhole;             /* [nvhole] — 값 구멍 */
    /* 절대 주소 칸 — 부팅 굽기면 0. */
    jlink_addr_t  *addr;              /* [naddr] */
    jlink_exit_t  *exit;              /* [nexit] — 목표를 소비자가 정하는 rel32 */
} jlink_frag_t;

/* ── 굽기 자리 — ★**한 벌만 산다**.  저장은 딱 맞는 크기로 가므로 상한을 넉넉히 잡는다. */
#define JLINK_CAP_BYTES  1024u
/* 한 조각의 «코드 구멍» 수 상한. */
#define JLINK_CAP_CODE    12u
/* ★레시피 «수» — 구멍 수 상한(`JLINK_CAP_CODE`)과 다른 수다 (레시피 번호로 색인하는 표의 크기).  0..12:
 *   0 mem_read · 1 mem_write · 2 smc_bail · 3 pop · 4 push · 5 lea_ea · 6 sp_undo · 7 str_load · 8 str_store ·
 *   9 x87_ptr · 10 bp_read · 11 mem_mid · 12 x87_wb · 13 lin_addr */
#define JLINK_RCP_N       14u
/* 굽기 자리의 «입력 선언» 칸. */
#define JLINK_CAP_VAR    6u
/* 한 조각의 «값 구멍» 상한 — 블록의 사실(TC)도 같은 배열에 산다. */
#define JLINK_CAP_HOLE   (JLINK_CAP_VAR + JLINK_CAP_CODE + 4u)
#define JLINK_CAP_ADDR   JLINK_MAX_ADDR
#define JLINK_CAP_EXIT   JLINK_MAX_EXIT
typedef struct {
    UINT8          bytes[JLINK_CAP_BYTES];
    jlink_var_t    var[JLINK_CAP_VAR];        /* ★입력 선언 (C1) */
    jlink_addr_t   addr[JLINK_CAP_ADDR];
    jlink_exit_t   exit[JLINK_CAP_EXIT];
    jlink_chole_t  chole[JLINK_CAP_CODE];     /* 코드 구멍 */
    jlink_vhole_t  vhole[JLINK_CAP_HOLE];     /* 값 구멍 */
} jlink_scratch_t;

/* 굽기 자리에 묶는다 — 이 뒤로 `f` 는 «쓸 수 있는» 조각이다. */
static void jlink_bind(jlink_frag_t *f, jlink_scratch_t *sc)
{
    __builtin_memset(f, 0, sizeof *f);
    f->bytes = sc->bytes;  f->cap    = (UINT16)JLINK_CAP_BYTES;
    f->var    = sc->var;
    f->addr   = sc->addr;
    f->exit   = sc->exit;
    f->chole  = sc->chole;
    f->vhole  = sc->vhole;
}

/* ── 아레나 — 구운 조각이 «딱 맞게» 사는 곳 ───────────────────────────────
 * ★모자라면 **소리낸다**.  조용히 안 실으면 「지원 안 함」이 「안 구워짐」 뒤에
 *   숨는다 — 이 파일이 반복해서 피해 온 그 모양이다. */
typedef struct { UINT8 *base; UINT32 used, cap, fail; } jlink_arena_t;

static void *jlink_alloc(jlink_arena_t *a, UINT32 n, UINT32 align)
{
    UINT32 at = (a->used + (align - 1u)) & ~(align - 1u);
    if (!n) return (void *)0;
    if (at + n > a->cap) { a->fail++; return (void *)0; }
    a->used = at + n;
    return a->base + at;
}

/* 아레나 한 벌.  모자라면 `jlink_alloc` 이 세고 굽기가 그 조각을 **안 싣는다**. */
#ifndef JLINK_ARENA_BYTES
#define JLINK_ARENA_BYTES  (1024u * 1024u)
#endif
static UINT8 g_jlink_arena_buf[JLINK_ARENA_BYTES];
static jlink_arena_t g_jlink_arena = { g_jlink_arena_buf, 0u, JLINK_ARENA_BYTES, 0u };

/* 아레나 여유를 «한 줄» 남긴다 — 다 싣고 난 뒤에 부른다. */
static void jlink_arena_report(void)
{
    JLOGF("[jit] §jlink-arena: %lu/%lu B (%lu%%) · 못 준 것 %lu\n",
                  (UINT64)g_jlink_arena.used, (UINT64)g_jlink_arena.cap,
                  (UINT64)(g_jlink_arena.used * 100u / g_jlink_arena.cap),
                  (UINT64)g_jlink_arena.fail);
}

/* 굽기 자리의 조각을 아레나로 «딱 맞게» 옮긴다.  못 옮기면 0 (호출처가 안 싣는다). */
static int jlink_pack(const jlink_frag_t *b, jlink_arena_t *a, jlink_frag_t *out)
{
    jlink_frag_t f = *b;
    f.cap = f.len;
    f.var    = (jlink_var_t *)jlink_alloc(a, b->nvar * (UINT32)sizeof(jlink_var_t), 4u);
    f.addr   = (jlink_addr_t *)jlink_alloc(a, b->naddr * (UINT32)sizeof(jlink_addr_t), 2u);
    f.exit   = (jlink_exit_t *)jlink_alloc(a, b->nexit * (UINT32)sizeof(jlink_exit_t), 2u);
    f.bytes  = (UINT8 *)jlink_alloc(a, f.len, 1u);
    if ((b->nvar && !f.var)
        || (b->naddr && !f.addr)
        || (b->nexit && !f.exit) || (f.len && !f.bytes)) return 0;
    if (b->nvar)  __builtin_memcpy(f.var, b->var, b->nvar * sizeof *f.var);
    if (b->naddr) __builtin_memcpy(f.addr, b->addr, b->naddr * sizeof *f.addr);
    if (b->nexit) __builtin_memcpy(f.exit, b->exit, b->nexit * sizeof *f.exit);
    /* 구멍은 굽기 자리에서 이미 서 있다 — 팩은 옮기기만 한다. */
    f.chole = b->nchole ? (jlink_chole_t *)jlink_alloc(
                              a, b->nchole * (UINT32)sizeof(jlink_chole_t), 2u)
                        : (jlink_chole_t *)0;
    if (b->nchole && !f.chole) return 0;
    if (b->nchole) __builtin_memcpy(f.chole, b->chole, b->nchole * sizeof *f.chole);
    f.vhole = b->nvhole ? (jlink_vhole_t *)jlink_alloc(
                              a, b->nvhole * (UINT32)sizeof(jlink_vhole_t), 2u)
                        : (jlink_vhole_t *)0;
    if (b->nvhole && !f.vhole) return 0;
    if (b->nvhole) __builtin_memcpy(f.vhole, b->vhole, b->nvhole * sizeof *f.vhole);
    if (f.len)    __builtin_memcpy(f.bytes, b->bytes, f.len);
    *out = f;
    return 1;
}

/* ── 호스트 = «배치의 사실» 한 벌 ──────────────────────────────────────────
 * 해결자 `jit_link_access` · 채우개 `jlink_vfill` · 어댑터 `je_mov_rr64` 는 이름으로 부른다.
 * ★`acc` 가 NULL 이면 «문맥이 없는 놓기» 다 — TC 구멍(k·jea·블록 상수)뿐인 조각만 그렇게 놓인다;
 *   재료를 읽는 구멍이 있으면 채우개가 거절한다. */
typedef struct {
    UINT32       k;
    /* 이 명령을 놓기 «시작할 때» 의 잔류 (브릿지가 지난 뒤).  접근의 `fl_at` 효과를
     * 값으로 푸는 데 쓴다 — 조각은 효과만 굽는다. */
    UINT8        live;
    /* 인수 바이트열 — 배치(`var[].off`)를 아는 것은 조각(`st`)이다.  NULL 이면 «인수가 없는 호출자» (proc 굽기). */
    const jlink_frag_t *st;
    const UINT8        *args;
    /* ★rip 셋 — «다음 명령»·«분기 목표»·«이 명령» 의 **절대 rip** (진입 rip 이 블록 키라 번역 시간 상수 — DESIGN-CHAIN §2-b).
     *   `k` 와 같은 부류의 «배치의 사실» 이고, `tcs` 로 꽂힌다. */
    UINT32 next_rip, target_rip;
    UINT32 cur_rip;                        /* ★§x87-ptr — FIP (JLINK_TC_CUR_RIP) */
    UINT32 *trap_out;                      /* ★§x87-silicon-trap — 놓인 트랩 자리 (출력) */
    UINT32 *brsite_out;                    /* ★놓인 `jcc rel32` 의 rel32 자리 (출력, JLINK_TC_BRANCH_SITE) */
    /* ★§term-smc (2026-09-29, 사용자: 「블록 종결자는 SMC 체크 면역이어도 된다」) — 조각이 rip 을 쓰면(`SETS`) 블록이
     *   그 명령에서 끝나 막을 «다음 명령» 이 없다: 저장은 스탬프만 올리고 bail 하지 않는다(DEFER).  표지가 섰으면 조각 끝에서
     *   k+1(= ninsn) 로 나가 C 가 정리한다 — 분기 목표가 산다.  `term_store` = 이 조각에 저장이 놓였다 (출력). */
    UINT8   term, term_store;
} jit_acc_ctx_t;

typedef struct {
    jit_acc_ctx_t   *acc;                  /* 인수·k·live — 해결자·채우개의 문맥 (NULL = 문맥 없음) */
    UINT32           k;
    UINT64           jea;
    UINT32           next_rip, target_rip; /* 절대 rip */
    UINT32           cur_rip;              /* ★§x87-ptr — 이 명령의 rip (`JLINK_TC_CUR_RIP`) */
    UINT32          *trap_out;
    UINT32          *brsite_out;           /* ★분기 자리 (출력) */
    UINT32           blk_gpa;
    UINT32          *exits;
    int             *nexits;
} jlink_host_t;
/* 정의는 jit_link_host.inc (이 파일 뒤에 온다). */
static int jit_link_access(jit_emit_t *e, jit_acc_ctx_t *c, UINT8 recipe, const jlink_acc_t *a);
static int jlink_vfill(const jit_acc_ctx_t *c, UINT8 recipe, UINT8 off, UINT8 plc, UINT8 csize, UINT32 *out);

/* ── 규약 어댑터 — ★«항상» 낸다.  최적화 없음 (C3) ────────────────────────
 *
 * 조각 둘을 잇는데 값이 있는 곳과 받는 곳이 다르면 옮긴다.  ★이웃을 보지 않고,
 * 살아 있는지 따지지 않고, 합치지 않는다 — 그 최적화는 이 층의 일이 아니다.
 * 「명령이 안 나가는 유일한 경우」는 from == to, 즉 **어댑터가 항등** 인 때다.
 * 그건 최적화가 아니라 항등 치환의 정의다. */
static int jlink_adapt(jit_emit_t *e, const jlink_acc_t *a)
{
    /* ★★목적지가 «없으면» 옮길 곳이 없다.  `JLINK_NO_HR` 은 「레지스터를 안
     * 적었다」이지 「0xFF 번 레지스터」가 아니다 — 그걸 목적지로 읽으면
     * `mov r15, src` 라는 없는 명령이 나가고(0xFF&8 이 REX.B 를 세운다) 그만큼
     * 조각이 길어진다.  스택(kind 3/4)이 정확히 그 모양이다: `from_hr` 만 싣고
     * 옮기는 일은 **링커의 그 갈래가 직접** 한다 (`je_mov_rr64(RSI, from_hr)`). */
    if (a->from_hr == JLINK_NO_HR || a->to_hr == JLINK_NO_HR
            || a->from_hr == a->to_hr) return 1;
    je_mov_rr64(e, a->to_hr, a->from_hr);        /* 규약 어댑터 — «어떻게» 는 인코딩 하나뿐 (C3) */
    return e->overflow ? 0 : 1;
}

/* 「자리 + 색인 → 변위」 */
typedef INT32 (*jlink_disp_fn)(const void *ctx, UINT8 plc, UINT8 index);
/* 「그 인수의 값이 인수 바이트열의 어디에, 몇 바이트로 담기나」 (`JLINK_OFF_NONE` = 없다) */
typedef UINT8 (*jlink_voff_fn)(const void *ctx, const jlink_frag_t *f,
                               unsigned opnd, UINT8 recipe, UINT8 nth,
                               UINT8 *csize);
/* 자리 번호 0 = 없음 */
#define JLINK_PLC_NONE  0u


/* 삽입 델타 — 오프셋 `o` 앞에서 «꽂힌» 바이트의 합.
 * ★경계는 `<=` 다: 삽입 지점과 같은 오프셋의 바이트는 꽂힌 코드 «뒤» 에 온다. */
static UINT32 jlink_delta(const jlink_frag_t *f, const UINT32 *hlen, UINT32 o)
{
    UINT32 d = 0;
    unsigned s;
    for (s = 0; s < f->nchole; s++)                 /* §mat-hole — 구멍은 재료 [at, at+size) 를 hlen 바이트로 «대체» 한다 */
        if ((UINT32)f->chole[s].at + f->chole[s].size <= o) d += hlen[s] - f->chole[s].size;
    return d;
}

/* 조각 안의 자리 `off` → 놓인 버퍼의 절대 자리.  범위를 벗어나면 0 을 낸다
 * (0 은 «조각의 첫 바이트» 이기도 하므로 성패는 반환값이 아니라 `*ok` 가 말한다). */
static UINT32 jlink_at(const jlink_frag_t *f, const UINT32 *hlen, UINT32 base,
                       UINT32 off, UINT32 need, int *ok)
{
    unsigned s;
    if (off + need > (UINT32)f->len) { *ok = 0; return 0; }
    for (s = 0; s < f->nchole; s++)                 /* §mat-hole — 재료 안은 «놓인 자리» 가 하나가 아니다 (레시피가 사본마다 적는다) */
        if (f->chole[s].size && off + need > f->chole[s].at && off < (UINT32)f->chole[s].at + f->chole[s].size) { *ok = 0; return 0; }
    return base + off + jlink_delta(f, hlen, off);
}

/* ── 배치가 세우는 «호출 프레임» — 구멍(시그니처)에서 해결자에게 넘길 `jlink_acc_t` 를 편다.
 * ★프레임에서 0 으로 남는 칸(그 레시피가 안 쓰는 상수)은 해결자가 안 읽는다. */
static void jlink_frame(jlink_acc_t *fr, const jlink_chole_t *h, UINT8 live)
{
    __builtin_memset(fr, 0, sizeof *fr);
    /* 공통 — 레시피와 무관하게 링커가 읽는 셋. */
    fr->from_hr = h->from_hr;
    fr->to_hr   = h->to_hr;
    /* ★«효과» → 값.  조각은 「fl_in 을 따른다 / 언제나 0 / 언제나 1」만 굽고,
     *   지금의 잔류가 그것을 푼다. */
    fr->fl_at = (UINT8)(h->fl_at == JLINK_FLE_LIVE ? 1u
                      : h->fl_at == JLINK_FLE_DEAD ? 0u : live);
    /* 레시피별 재료 — arm 을 편다. */
    switch (h->recipe) {
    case 0u: fr->hr = h->m.mem_r.hr; fr->w = h->m.mem_r.w;
             fr->memf = h->m.mem_r.memf;
             fr->seg_off = h->m.mem_r.seg; fr->ea_off = h->m.mem_r.ea;
             fr->add_hr = h->m.mem_r.add; break;
    case 2u: break;
    case 3u: fr->hr = h->m.pop.hr; fr->w = h->m.pop.w; break;
    case 4u: fr->w = h->m.push.w; break;
    case 5u: fr->hr = h->m.lea.hr; fr->ea_off = h->m.lea.ea; break;
    case 6u: break;
    case 10u: fr->hr = h->m.bp_r.hr; fr->w = h->m.bp_r.w; break;
    case 7u: fr->hr = h->m.str_r.hr; fr->w = h->m.str_r.w;
             fr->strp = h->m.str_r.strp;
             fr->seg_off = h->m.str_r.seg; break;
    case 8u: fr->w = h->m.str_w.w; fr->strp = h->m.str_w.strp;
             fr->seg_off = h->m.str_w.seg; fr->defer = h->m.str_w.defer; break;
    case 9u: fr->seg_off = h->m.x87p.seg; fr->ea_off = h->m.x87p.ea; break;
    case 13u: fr->hr = h->m.lin.hr; fr->seg_off = h->m.lin.seg; fr->ea_off = h->m.lin.ea; break;   /* §invlpg-lin */
    default: break;
    }
}

/* §strict — `jlink_place` 의 마지막 거절 자리 (소스 줄) 와 그 구멍의 레시피.  죽을 때 찍는다. */
static const char *g_jlink_place_why = "-";
static UINT8 g_jlink_place_recipe = 0xFFu;
static void jlink_hole_bound_note(UINT8 recipe, UINT32 len);   /* jit.c §insn-bound */
/* §imm-patch — IMM 값 구멍 하나가 놓였다: 「디코더의 IMM 필드를 그대로 담았나」 판정 + 자리 기록.
 *   정의는 jit_immpatch.inc. */
static void jimp_note_hole(const jlink_host_t *H, const jlink_frag_t *f, UINT8 m, UINT8 size, UINT32 val, UINT32 p, UINT8 *cnt);
static BOOLEAN jimp_resolve(const jlink_host_t *H, const jlink_frag_t *f, UINT8 m, UINT8 size, UINT32 val, UINT16 *src);
static void jimp_append(UINT8 *cnt, UINT32 p, UINT16 src, UINT8 size);
/* ══ §mat-hole — 구멍의 «재료» (2026-10-04, 사용자 설계) ═════════════════════════════════════════════════════════════
 * 크기 있는 코드 구멍(`jlink_chole_t.size`)의 바이트를 접근 헬퍼에 넘긴다 — 값 구멍을 «먼저» 채운 사본이다.  재료 안의 즉치(§imm-patch)
 *   자리는 여기 적혀 가고, 접근 헬퍼가 재료를 «놓을 때마다» `jlink_mat_put` 이 그 사본의 자리를 기록한다 (빠른 길 · 착지 — 몇 벌이든). */
#define JLINK_MAT_MAX   16u
#define JLINK_MAT_SITES 4u
/* ★재료 = 바이트 (`[rsi]` 꼴) + 명령마다의 접근 사실.  만들 때 바이트를 다 낸다 — 놓는 자리 (접근 헬퍼 `@mat`) 는 복사만 한다.
 *   gen 꼴의 재료는 시작할 때 한 번 만든 정적 레코드다 (`jem_<파일>_mat_init`) — 방출 함수에는 그 주소가 간다.
 *   gs 꼴 (창 판) = 바이트 바로 앞의 `gs` (0x65) 부터 복사.  r11 꼴 (스텁 판 — ModRM 을 레지스터 꼴로 · REX.B) 은 정적 재료면
 *   미리 만든 것 (`r11p` · 없으면 `r11no`), 아니면 그때 만든다 (`jit_mat_r11`).
 *   사실이 없는 재료 (`ni` = 0) 는 proc 굽기 · DSL 링크 프레임 (dslc 산출물) 의 입구다. */
typedef struct {
    UINT8  fk, fw, fbad, fdst;  /* 접근 사실: 종류 RD · WR · SELF (0 = 안 적음) · 폭 · 값 레지스터가 스크래치 (REGBAD) · 값을 받는 레지스터 (`je_wfl_dst`) */
    UINT8  len, ioff;           /* 명령 길이 · 즉치 자리 (명령 머리에서) */
} jmat_fact_t;
typedef struct jlink_material_s {
    UINT8  len, nsite, ni, r11no;
    jmat_fact_t f[2];
    struct { UINT8 off, size; UINT16 src; } site[JLINK_MAT_SITES];
    const struct jlink_material_s *r11p;
    UINT8  gs;                                              /* 0x65 — `b` 바로 앞 */
    UINT8  b[JLINK_MAT_MAX];
} jlink_material_t;
_Static_assert(offsetof(jlink_material_t, b) == offsetof(jlink_material_t, gs) + 1u, "재료 gs 꼴 = gs 부터 이어 복사");
static inline void jmat_begin(jlink_material_t *m) { m->len = 0u; m->nsite = 0u; m->ni = 0u; m->r11no = 0u; m->r11p = (const jlink_material_t *)0; m->gs = JIT_WSEG; }
/* 명령 하나 — [66] [REX] o0 [o1 (o0 = 0x0F)] ModRM (md 1 = [rsi + disp8] · 아니면 [rsi]) [disp8] [즉치 il B] */
static inline void jmat_add(jlink_material_t *m, UINT8 p66, UINT8 rex, UINT8 o0, UINT8 o1, UINT8 reg, UINT8 md, UINT8 d8, UINT8 il, UINT32 imm)
{
    jmat_fact_t *f = &m->f[m->ni++];
    UINT8 *b = m->b + m->len, n = 0;
    if (p66) b[n++] = 0x66u;
    if (rex) b[n++] = rex;
    b[n++] = o0;
    if (o0 == 0x0Fu) b[n++] = o1;
    b[n++] = (UINT8)((md ? 0x40u : 0u) | ((reg & 7u) << 3) | 6u);
    if (md) b[n++] = d8;
    f->ioff = n;
    for (UINT8 q = 0; q < il; q++) b[n++] = (UINT8)(imm >> (8u * q));
    f->len = n; f->fk = 0u; f->fw = 0u; f->fbad = 0u; f->fdst = 0u;
    m->len = (UINT8)(m->len + n);
}
/* 방금 더한 명령의 접근 사실 — 종류 · 폭 · 값을 읽는 레지스터 `rd` (스크래치면 REGBAD) · 값을 받는 레지스터 `dst` */
static inline void jmat_fact(jlink_material_t *m, UINT8 kind, UINT8 w, UINT8 rd, UINT8 dst)
{
    jmat_fact_t *n = &m->f[m->ni - 1u];
    n->fk = kind; n->fw = w; n->fbad = (UINT8)(rd == JR_RDI || rd == JR_R11 || rd == JR_RSI || rd == JR_RSP); n->fdst = je_wfl_dst(dst);
}
/* 첫 명령의 사실 → 첫 접근 사실 (`wfa` — 폭 | 종류 | REGBAD · x87 은 SELF) · (`wfl` — 첫 명령 길이 | 값 레지스터 << 4 · x87 은 0) */
static inline UINT8 jmat_wfa1(const jlink_material_t *m)
{ const jmat_fact_t *n = &m->f[0]; return (n->fk == JE_WFA_SELF) ? (UINT8)JE_WFA_SELF : (UINT8)((n->fw & 0xFu) | n->fk | (n->fbad ? JE_WFA_REGBAD : 0u)); }
static inline UINT8 jmat_wfl1(const jlink_material_t *m)
{ const jmat_fact_t *n = &m->f[0]; return (n->fk == JE_WFA_SELF) ? 0u : (UINT8)((n->len & 0xFu) | (n->fdst << 4)); }
/* 첫 명령의 즉치 자리 (재료 머리에서) */
static inline UINT8 jmat_imm_off(const jlink_material_t *m) { return m->f[0].ioff; }
/* `je_rex_b` 와 같은 규칙의 REX (0 = 안 낸다) — 폭 1 이고 레지스터가 4..7 이면 빈 REX 도 낸다 (SPL..DIL) */
static inline UINT8 jmat_rexb(UINT8 w, UINT8 r, UINT8 b)
{
    const UINT8 rex = (UINT8)(0x40u | ((w == 8u) ? 0x08u : 0u) | ((r & 8u) ? 0x04u : 0u) | ((b & 8u) ? 0x01u : 0u));
    return (rex != 0x40u || (w == 1u && ((r & 0xCu) == 4u || (b & 0xCu) == 4u))) ? rex : 0u;
}
/* 옛 원시 함수와 같은 바이트의 재료 — `je_mov_rm0` · `je_mov_m0r` · `je_movx_rm0` · `je_loadzx16_m0` (+disp8) */
static inline void jmat_mov_rm0(jlink_material_t *m, UINT8 w, UINT8 hr)
{ jmat_add(m, w == 2u, jmat_rexb(w, hr, 0u), (UINT8)(w == 1u ? 0x8Au : 0x8Bu), 0u, hr, 0u, 0u, 0u, 0u); jmat_fact(m, JE_WFA_RD, w, JR_NONE, hr); }
static inline void jmat_mov_m0r(jlink_material_t *m, UINT8 w, UINT8 hr)
{ jmat_add(m, w == 2u, jmat_rexb(w, hr, 0u), (UINT8)(w == 1u ? 0x88u : 0x89u), 0u, hr, 0u, 0u, 0u, 0u); jmat_fact(m, JE_WFA_WR, w, hr, JR_NONE); }
static inline void jmat_movx_rm0(jlink_material_t *m, UINT8 hr, UINT8 srcw, UINT8 dstw, BOOLEAN sign)
{ jmat_add(m, dstw == 2u, jmat_rexb(dstw, hr, 0u), 0x0Fu, (UINT8)(sign ? (srcw == 1u ? 0xBEu : 0xBFu) : (srcw == 1u ? 0xB6u : 0xB7u)), hr, 0u, 0u, 0u, 0u);
  jmat_fact(m, JE_WFA_RD, srcw, JR_NONE, hr); }
static inline void jmat_loadzx16_m0(jlink_material_t *m, UINT8 hr, INT8 disp)
{ jmat_add(m, 0u, jmat_rexb(4u, hr, 6u /* RSI */), 0x0Fu, 0xB7u, hr, 1u, (UINT8)disp, 0u, 0u); jmat_fact(m, JE_WFA_RD, 2u, JR_NONE, hr); }
/* x87 mem 폼의 재료 — 게스트 opcode · ModRM (디코더가 `[rsi]` 로 고쳐 온다 — mod 00 · rm 110 이어야).  폭·방향은 그 옵코드가 정한다 (SELF). */
static inline BOOLEAN jmat_x87(jlink_material_t *m, UINT8 op, UINT8 modrm)
{
    if ((modrm & 0xC7u) != 0x06u) return FALSE;
    jmat_add(m, 0u, 0u, op, 0u, (UINT8)(modrm >> 3), 0u, 0u, 0u, 0u);
    m->f[m->ni - 1u].fk = (UINT8)JE_WFA_SELF;
    return TRUE;
}
/* ★사실 없는 바이트 재료 — proc 굽기 · DSL 링크 프레임 (dslc 산출물) 의 입구만 (`jf_mat_hole_core` 가 지킨다). */
static inline void jmat_bytes_proc(jlink_material_t *m, const UINT8 *b, UINT8 len)
{ jmat_begin(m); m->len = len; __builtin_memcpy(m->b, b, len); }
/* `je_muldiv_m0` · `je_shift_m0i` · `je_shift_m0cl` · `je_bit_m0i` · `je_bscan_rm0` */
static inline void jmat_muldiv_m0(jlink_material_t *m, UINT8 sub, UINT8 w)
{ jmat_add(m, w == 2u, jmat_rexb(w, 0u, 0u), (UINT8)(w == 1u ? 0xF6u : 0xF7u), 0u, sub, 0u, 0u, 0u, 0u); }
static inline void jmat_shift_m0i(jlink_material_t *m, UINT8 sub, UINT8 w, UINT8 imm)
{ jmat_add(m, w == 2u, jmat_rexb(w, 0u, 0u), (UINT8)(w == 1u ? 0xC0u : 0xC1u), 0u, sub, 0u, 0u, 1u, imm); }
static inline void jmat_shift_m0cl(jlink_material_t *m, UINT8 sub, UINT8 w)
{ jmat_add(m, w == 2u, jmat_rexb(w, 0u, 0u), (UINT8)(w == 1u ? 0xD2u : 0xD3u), 0u, sub, 0u, 0u, 0u, 0u); }
static inline void jmat_bit_m0i(jlink_material_t *m, UINT8 sub, UINT8 w, UINT8 imm)
{ jmat_add(m, w == 2u, jmat_rexb(w, 0u, 0u), 0x0Fu, 0xBAu, sub, 0u, 0u, 1u, imm); }
static inline void jmat_bscan_rm0(jlink_material_t *m, UINT8 op2, UINT8 w, UINT8 hr)
{ jmat_add(m, w == 2u, jmat_rexb(w, hr, 0u), 0x0Fu, op2, hr, 0u, 0u, 0u, 0u); }
static const jlink_material_t *g_jl_mat;           /* 놓기가 지금 채우는 구멍의 재료 (없으면 NULL — 옛 꼴) */
static UINT32 g_jl_trap_site = 0xFFFFFFFFu;        /* §mat-hole x87 — 재료 «안» 의 트랩 자리를 레시피가 놓은 곳 (빠른 길 사본의 머리, gs 포함) */
/* 재료를 낸다 (gs 면 머리에 0x65 — 창 판).  재료 안 자리를 «이 사본» 의 출력 자리로 기록한다.  돌려주는 값 = 사본의 시작. */
static UINT32 jlink_mat_put(jit_emit_t *e, const jlink_material_t *m, BOOLEAN gs)
{
    const UINT32 at = e->len;
    unsigned q;
    je_blob(e, gs ? &m->gs : m->b, (UINT32)m->len + (gs ? 1u : 0u));
    for (q = 0; q < m->nsite; q++) jimp_append(e->imp_n, at + (gs ? 1u : 0u) + m->site[q].off, m->site[q].src, m->site[q].size);
    return at;
}
/* ★§place-rt — 조각의 고정 사실을 한 번에 유도한다 (처음 놓을 때 · `_rt_ok`).  놓기가 조각마다 다시 세던 것:
 *   집을 만지나(`_rt_res`) · 쓰기 REG 구멍(`_rt_has_w`) · 재료 구멍이 있나(`_rt_anym`) ·
 *   값 구멍 자리마다 «시작하는 재료 구멍 · 재료와 일부 겹침 · 앞에서 끝나는 코드 구멍 수».
 *   ★삽입 델타를 «앞 구멍 수» 로 세려면 코드 구멍의 끝(at + size)이 오름차순이어야 한다 — 어기면(`_rt_order`) 놓기가 거절한다. */
static void jlink_rt_derive(jlink_frag_t *f)
{
    unsigned s, q, c;
    UINT8 any = 0, hw = 0, anym = 0, ord = 0;
    for (s = 0; s + 1u < f->nchole; s++)
        if ((UINT32)f->chole[s].at + f->chole[s].size > (UINT32)f->chole[s + 1u].at + f->chole[s + 1u].size) ord = 1u;
    for (s = 0; s < f->nvhole; s++)
        if (f->vhole[s].recipe == JLINK_RCP_REG) { any = 1; if (f->vhole[s].rw & JLINK_RW_W) hw = 1; }
    for (s = 0; s < f->nchole; s++) {
        const jlink_chole_t *h = &f->chole[s];
        if (h->size) anym = 1;
        if ((h->recipe == 0u && (h->m.mem_r.memf & JIT_MEMF_RES))
                || (h->recipe == 5u && h->m.lea.hr == JR_RSI)
                || (h->recipe == 7u && JLINK_STR_ISRES(h->m.str_r.strp))
                || (h->recipe == 8u && JLINK_STR_ISRES(h->m.str_w.strp))) any = 1;
    }
    for (s = 0; s < f->nvhole; s++) {
        jlink_vhole_t *v = &f->vhole[s];
        const UINT32 need = v->size ? v->size : 1u;
        for (q = 0; q < v->nloc; q++) {
            jlink_loc_t *l = &v->loc[q];
            const UINT32 o = l->off, ob = (UINT32)((INT32)l->off + l->bias);
            l->rt_mat = 0xFFu; l->rt_bad = 0; l->rt_nb = 0; l->rt_nbb = 0;
            if (o + need > (UINT32)f->len) l->rt_bad |= 1u;
            if (ob + 1u > (UINT32)f->len)  l->rt_bad |= 2u;
            for (c = 0; c < f->nchole; c++) {
                const jlink_chole_t *h = &f->chole[c];
                const UINT32 a = h->at, z = (UINT32)h->at + h->size;
                if (h->size && o >= a && o < z && l->rt_mat == 0xFFu) l->rt_mat = (UINT8)c;
                if (h->size && o + need > a && o < z) l->rt_bad |= 1u;
                if (h->size && ob + 1u > a && ob < z) l->rt_bad |= 2u;
                if (z <= o)  l->rt_nb++;
                if (z <= ob) l->rt_nbb++;
            }
        }
    }
    f->_rt_res = any; f->_rt_has_w = hw; f->_rt_anym = anym; f->_rt_order = ord; f->_rt_ok = 1u;
}

/* ── ★§place-gen — 값 구멍 하나를 놓는다 (`jlink_place` ② 의 몸).  `cum` = 앞 코드 구멍들의 삽입 델타 (없으면 NULL). */
static inline __attribute__((always_inline)) int jlink_vput(jit_emit_t *e, const jlink_frag_t *f, const jlink_host_t *H,
                                                           UINT32 base, const UINT32 *cum, const jlink_vhole_t *v,
                                                           UINT8 recipe, UINT8 plc, UINT8 csize, UINT8 size)
{
    unsigned q, t, m = v->m.raw[0];          /* 재료 마디 — SLOT·REG·IMM·IDX·SEG 모두 첫 바이트 (`jlink_vmat_of`) */
    /* 값은 채우개(`jlink_vfill`)에 «레시피 + 재료 + 자리» 로 묻는다. */
    UINT32 val = 0;
    if (!JLINK_RCP_IS_TC(recipe)) {
        if (!H) { g_jlink_place_why = "jlink_place:1257"; return 0; }                    /* ★거절.  조용히 0 을 안 놓는다 */
        if (!jlink_vfill(H->acc, recipe, (UINT8)m,
                      (UINT8)((recipe == JLINK_RCP_SLOT || recipe == JLINK_RCP_REG) ? plc : JLINK_PLC_NONE),
                      csize, &val))
            { g_jlink_place_why = "jlink_place:1262"; return 0; }
    }
    for (q = 0; q < v->nloc; q++) {
        const jlink_loc_t *l_ = &v->loc[q];
        if (l_->rt_mat != 0xFFu) continue;           /* §mat-hole — 재료 안은 ⓪ 이 채웠다 */
        if (l_->rt_bad & 1u) { g_jlink_place_why = "jlink_place:1267"; return 0; }
        UINT32 p = base + l_->off + (cum ? cum[l_->rt_nb] : 0u);
        /* ★★REG — 값은 «호스트 레지스터 번호» 다 (채우개 = 잔류 상태).  자리마다
         *   필드가 다르고 REX 는 통째로 다시 쓴다.  REX 자리도 «놓인» 좌표로. */
        if (recipe == JLINK_RCP_REG) {
            INT8 rb = 0;
            if (val > 15u) { g_jlink_place_why = "jlink_place:1272"; return 0; }
            if (v->loc[q].bias) {
                if (l_->rt_bad & 2u) { g_jlink_place_why = "jlink_place:1275"; return 0; }
                const UINT32 rp = base + (UINT32)((INT32)l_->off + l_->bias) + (cum ? cum[l_->rt_nbb] : 0u);
                rb = (INT8)((INT32)rp - (INT32)p);
            }
            if (!jlink_reg_patch(e->buf, p, rb, v->loc[q].kind, (UINT8)val))
                { g_jlink_place_why = "jlink_place:1279"; return 0; }
            continue;
        }
        /* ★「즉치인가 자리인가」는 **조각이** 말한다 — 부르는 쪽의 `is_imm`
         *   과 둘이 되면 그 둘이 갈릴 수 있다. */
        if (recipe == JLINK_RCP_IMM) {
            for (t = 0; t < size; t++) e->buf[p + t] = (UINT8)(val >> (8u * t));
            jimp_note_hole(H, f, (UINT8)m, size, val, p, e->imp_n);   /* §imm-patch (imp_n NULL = 블록 없는 판) */
        } else if (recipe == JLINK_RCP_SLOT) {
            e->buf[p] = (UINT8)((INT32)val + v->loc[q].bias);
        } else if (recipe == JLINK_RCP_IDX) {
            /* ★자리의 «첨자» — 변환 없이 그대로.  `bias` 는 뜻이 없다. */
            for (t = 0; t < size; t++) e->buf[p + t] = (UINT8)(val >> (8u * t));
        } else if (recipe == JLINK_RCP_SEG) {
            /* 원천 세그먼트 번호 — 값 그대로 (`IDX` 와 같은 모양). */
            for (t = 0; t < size; t++) e->buf[p + t] = (UINT8)(val >> (8u * t));
        } else if (JLINK_RCP_IS_TC(recipe)) {
            /* ★★블록의 사실 — 재료가 **배치의 문맥**에서 온다 (T1).
             *   자리·길이 규칙은 위의 값 구멍과 «같은 것» 이라 같은 루프에 산다. */
            UINT64 cv;
            if (size > 8u) { g_jlink_place_why = "jlink_place:1302"; return 0; }
            /* ★★마지막 갈래가 **catch-all 이었다** — 새 kind 를 더하면 조용히
             *   `targetd` 가 된다.  전부 명시하고 모르는 것은 거절한다.
             *   → [[feedback_a_new_struct_field_is_silent_in_C]] */
            if      (recipe == JLINK_RCP_BLOCK_K)   cv = H ? (UINT64)H->k : 0u;
            else if (recipe == JLINK_RCP_EXIT_K)    cv = H ? (UINT64)H->k | ((UINT64)(g_je_exit_cyc ? g_je_exit_cyc(H->k, FALSE) : 0u) << JIT_RET_CYC_SHIFT) : 0u;
            else if (recipe == JLINK_RCP_JEA)  cv = H ? H->jea : 0u;
            else if (recipe == JLINK_RCP_NEXT_RIP)   cv = H ? (UINT64)H->next_rip : 0u;
            else if (recipe == JLINK_RCP_TARGET_RIP) cv = H ? (UINT64)H->target_rip : 0u;
            else if (recipe == JLINK_RCP_BLOCK_GPA) cv = H ? (UINT64)H->blk_gpa : 0u;
            else if (recipe == JLINK_RCP_BLOCK_NB)  cv = JLINK_BLK_NBYTES_OPEN;
            else if (recipe == JLINK_RCP_CUR_RIP)    cv = H ? (UINT64)H->cur_rip : 0u;
            else if (recipe == JLINK_RCP_PROC_CALL) {                                     /* ★§opcall — 첨자 → 재배치 자리 */
                const UINT32 raw_ = (UINT32)e->buf[p] | ((UINT32)e->buf[p + 1] << 8) | ((UINT32)e->buf[p + 2] << 16) | ((UINT32)e->buf[p + 3] << 24);
                UINT32 ix_ = raw_ & 0xFFFFu;
                if (size != 4u || ix_ >= JIT_OPPROC_N) { g_jlink_place_why = "jlink_place:proc-call"; return 0; }
                if (e->prc_n && (raw_ & 0x40000000u)) {                                       /* §opproc — 세그먼트 «레지스터» 열쇠: 첨자는 힌트(`g_jlink_proc_ix_hint`)에서 */
                    if (g_jlink_proc_ix_hint >= JIT_OPPROC_N || g_jlink_proc_ix_hint < ix_ || g_jlink_proc_ix_hint > ix_ + ((raw_ >> 16) & 0xFFu)) {   /* 폭 − 1 = 비트 16~23 */
                        g_jlink_place_why = "jlink_place:proc-call(세그 레지스터 열쇠 — 번역기가 준 첨자 없음)"; return 0; }
                    ix_ = g_jlink_proc_ix_hint;
                } else if (e->prc_n && (raw_ & 0x80000000u)) {                                /* §opproc — 세그 열쇠: 인수(비트 24~29)의 세그먼트를 더한다 */
                    UINT32 sv_ = 0;
                    if (!H || !H->acc || !jlink_vfill(H->acc, (raw_ & 0x40000000u) ? JLINK_RCP_IDX : JLINK_RCP_SEG, (UINT8)((raw_ >> 24) & 0x3Fu), JLINK_PLC_NONE, 4u, &sv_) || (sv_ & 7u) > 5u) {
                        g_jlink_place_why = "jlink_place:proc-call(세그 열쇠)"; return 0; }
                    ix_ += sv_ & 7u;
                    if (ix_ >= JIT_OPPROC_N) { g_jlink_place_why = "jlink_place:proc-call"; return 0; }
                }
                if (e->prc_n) {                                                               /* 블록 — 재배치 자리로 */
                    UINT8 *to_ = jit_stkproc_target(ix_, jit_xlate_mode_now());                       /* §stkproc — 모드 워드로 · 창 없는 블록은 비창 판 */
                    if (!to_) { g_jlink_place_why = "jlink_place:proc-call(안 구운 proc)"; return 0; }
                    if (*e->prc_n >= JIT_PRC_MAX) { g_jlink_place_why = "jlink_place:proc-call(가득)"; return 0; }
                    g_prc[*e->prc_n].off = p; g_prc[*e->prc_n].to = to_; g_prc[*e->prc_n].k = H ? H->k : 0u; (*e->prc_n)++;
                    cv = 0u;
                } else cv = raw_;                                                             /* 블록이 없는 판 — 굽은 값 그대로 */
            }
            else if (recipe == JLINK_RCP_BRANCH_SITE) {                                   /* ★분기 자리 — 자리를 돌려주고 0 을 쓴다 */
                if (!H || !H->brsite_out) { g_jlink_place_why = "jlink_place:brsite"; return 0; }   /* 받을 자리가 없으면 거절 */
                *H->brsite_out = p; cv = 0u; }
            else { g_jlink_place_why = "jlink_place:1313"; return 0; }                    /* 모르는 TC → 거절 */
            for (t = 0; t < size; t++)
                e->buf[p + t] = (UINT8)(cv >> (8u * t));
        } else { g_jlink_place_why = "jlink_place:1316"; return 0; }      /* ★모르는 레시피는 거절 — 조용히 넘기지 않는다 */
    }
    return 1;
}

static int jlink_place(jit_emit_t *e, const jlink_frag_t *f,
                       const jlink_host_t *H, UINT8 live)
{
    UINT32 hlen[JLINK_CAP_CODE];   /* 구멍이 «실제로» 낸 바이트 수 */
    UINT32 base = e->len;         /* 조각이 놓이는 자리 */
    UINT32 src = 0;
    unsigned s, ncode = 0;
    int ok = 1;

    ncode = f->nchole;
    if (ncode > JLINK_CAP_CODE) { g_jlink_place_why = "jlink_place:1211"; return 0; }
    if (!f->_rt_ok) jlink_rt_derive((jlink_frag_t *)f);
    if (f->_rt_order) { g_jlink_place_why = "jlink_place: 코드 구멍의 끝이 오름차순이 아니다 (§place-rt)"; return 0; }
    /* ★내보낼 자리가 있는데 받을 그릇이 없으면 **거절**한다 — 바이트를 하나도 내기
     *   전에 본다.  조용히 놓으면 그 분기가 0 을 가리킨 채 남는다. */
    if (f->nexit && (!H || !H->exits || !H->nexits)) { g_jlink_place_why = "jlink_place:1214"; return 0; }
    /* hlen 은 0 으로 시작한다 — 안 채운 칸을 점프 보정이 더하지 않게. */
    for (s = 0; s < JLINK_CAP_CODE; s++) hlen[s] = 0;
    g_jl_trap_site = 0xFFFFFFFFu;

    /* ⓪ §mat-hole — 재료가 있으면 조각 바이트의 사본에 «재료 안» 값 구멍을 먼저 채운다 (REG · IMM).  재료 밖은 아래 ② 그대로. */
    UINT8 tb_[JLINK_CAP_BYTES];
    jlink_material_t mats_[JLINK_CAP_CODE];
    const UINT8 *fb = f->bytes;
    {   if (f->_rt_anym) {
            if (f->len > JLINK_CAP_BYTES) { g_jlink_place_why = "jlink_place:mat-len"; return 0; }
            __builtin_memcpy(tb_, f->bytes, f->len); fb = tb_;
            for (s = 0; s < ncode; s++) {
                const jlink_chole_t *h = &f->chole[s];
                jmat_begin(&mats_[s]);
                if (!h->size) continue;
                if (h->size > JLINK_MAT_MAX || (UINT32)h->at + h->size > f->len) { g_jlink_place_why = "jlink_place:mat-size"; return 0; }
            }
            for (s = 0; s < f->nvhole; s++) {
                const jlink_vhole_t *v = &f->vhole[s];
                unsigned q, t, c;
                for (q = 0; q < v->nloc; q++) {
                    const UINT32 o = v->loc[q].off;
                    c = v->loc[q].rt_mat;
                    if (c == 0xFFu) continue;                                   /* 재료 밖 — ② 가 놓인 자리에 쓴다 */
                    UINT32 val = 0;
                    if (!H || (v->recipe != JLINK_RCP_REG && v->recipe != JLINK_RCP_IMM)
                            || !jlink_vfill(H->acc, v->recipe, (UINT8)jlink_vmat_of(v),
                                            (UINT8)(v->recipe == JLINK_RCP_REG ? v->m.slot.plc : JLINK_PLC_NONE),
                                            jlink_vmat_csize(v), &val))
                        { g_jlink_place_why = "jlink_place:mat-vhole"; return 0; }   /* 재료 안에는 REG · IMM 만 산다 */
                    if (v->recipe == JLINK_RCP_REG) {
                        if (val > 15u || !jlink_reg_patch(tb_, o, v->loc[q].bias, v->loc[q].kind, (UINT8)val))
                            { g_jlink_place_why = "jlink_place:mat-reg"; return 0; }
                    } else {
                        UINT16 sr = 0;
                        for (t = 0; t < v->size; t++) tb_[o + t] = (UINT8)(val >> (8u * t));
                        if (e->imp_n && jimp_resolve(H, f, (UINT8)jlink_vmat_of(v), v->size, val, &sr) && mats_[c].nsite < JLINK_MAT_SITES) {
                            mats_[c].site[mats_[c].nsite].off = (UINT8)(o - f->chole[c].at);
                            mats_[c].site[mats_[c].nsite].size = v->size; mats_[c].site[mats_[c].nsite].src = sr;
                            mats_[c].nsite++;
                        }
                    }
                }
            }
            for (s = 0; s < ncode; s++)                  /* 재료 = gs 없는 꼴 (창 꼴의 gs 는 레시피가 붙인다) */
                if (f->chole[s].size) {
                    mats_[s].len = f->chole[s].size;
                    __builtin_memcpy(mats_[s].b, tb_ + f->chole[s].at, mats_[s].len);
                }
        }
    }

    /* ① 놓는다 · ③ 코드 구멍에 꽂는다 — 길이가 가변이 되는 유일한 자리다. */
    for (s = 0; s < ncode; s++) {
        UINT32 at = f->chole[s].at;
        const jlink_chole_t *h = &f->chole[s];
        jlink_acc_t ac;
        UINT32 h0;
        /* ★오름차순·범위 — 어기면 거절.  「놓기가 순서에 달린다」를 안 만든다. */
        if (at < src || at > (UINT32)f->len) { g_jlink_place_why = "jlink_place:1227"; return 0; }
        je_blob(e, fb + src, at - src);
        if (e->overflow) { g_jlink_place_why = "jlink_place:1229"; return 0; }
        src = at;
        if (!H || !H->acc) { g_jlink_place_why = "jlink_place:1231"; return 0; }                /* ★거절 — 코드 구멍은 문맥(`H->acc`)이 있어야 한다 */
        /* 프레임을 구멍에서 세운다. */
        jlink_frame(&ac, h, live);
        h0 = e->len;
        if (!jlink_adapt(e, &ac)) { g_jlink_place_why = "jlink_place:1235"; return 0; }          /* 규약 어댑터도 구멍의 일부다 */
        /* wrap 조각(`homes == 2`)의 구멍은 집이 죽은 자리(머리 flush-8 뒤 · 꼬리 reload-8 앞)에 선다 —
         *   블록의 `homes_live` 를 그대로 보이면 구멍이 «집 산» 판을 골라 쓰레기를 파일에 내린다. */
        {   const UINT8 hl0 = e->homes_live;
            int ok_;
            if (f->homes == 2u) e->homes_live = 0u;
            g_jl_cur_hole = h; g_jl_mat = h->size ? &mats_[s] : (const jlink_material_t *)0;
            ok_ = jit_link_access(e, H->acc, h->recipe, &ac);
            g_jl_cur_hole = (const jlink_chole_t *)0; g_jl_mat = (const jlink_material_t *)0;
            e->homes_live = hl0;
            if (!ok_) { g_jlink_place_recipe = h->recipe; return 0; }   /* 이유는 해결자가 적었다 */
        }
        if (e->overflow) { g_jlink_place_why = "jlink_place:1237"; return 0; }
        hlen[s] = e->len - h0;
        jlink_hole_bound_note(h->recipe, hlen[s]);   /* §insn-bound — 실측 최대 + 표 guard (jit.c) */                       /* ★재서 든다 */
        src = at + h->size;                          /* §mat-hole — 재료는 레시피가 «대체» 했다 */
    }
    je_blob(e, fb + src, (UINT32)f->len - src);
    if (e->overflow) { g_jlink_place_why = "jlink_place:1241"; return 0; }
    UINT32 cum[JLINK_CAP_CODE + 1u];                    /* §place-rt — 앞 구멍 s 개의 순증 합 (삽입 델타) */
    cum[0] = 0;
    for (s = 0; s < ncode; s++) cum[s + 1u] = cum[s] + hlen[s] - f->chole[s].size;

    /* ② 값 구멍 — 길이 불변, 바이트만. */
    for (s = 0; s < f->nvhole; s++) {
        const jlink_vhole_t *v = &f->vhole[s];
        if (!jlink_vput(e, f, H, base, cum, v, v->recipe, v->m.slot.plc, jlink_vmat_csize(v), v->size)) return 0;
    }
    /* ★§x87-silicon-trap — waiting op 의 «놓인» 자리를 돌려준다 (구멍 델타 반영). */
    if (f->fp_trap && H && H->trap_out) {
        unsigned c_;
        for (c_ = 0; c_ < ncode; c_++)                  /* §mat-hole — 재료 안의 트랩 자리는 레시피가 놓은 곳 */
            if (f->chole[c_].size && f->trap_at >= f->chole[c_].at && f->trap_at < (UINT32)f->chole[c_].at + f->chole[c_].size) break;
        if (c_ < ncode) {
            if (g_jl_trap_site == 0xFFFFFFFFu) { g_jlink_place_why = "jlink_place: 재료 안 트랩 자리를 레시피가 안 놓았다"; return 0; }
            *H->trap_out = g_jl_trap_site;
        } else
        *H->trap_out = jlink_at(f, hlen, base, f->trap_at, 2u, &ok);
        if (!ok) { g_jlink_place_why = "jlink_place:1322"; return 0; }
    }
    /* ④ 점프 재배치 — 건너뛴 구멍의 «길이만» 더한다.  굽은 변위가 이미
     *   「구멍을 0 으로 센 거리」라 모자란 것이 그것뿐이다.
     * ★부호는 유도한다: 자리가 삽입 지점보다 앞이면 «앞으로» 건너뛴 것이라 더하고,
     *   뒤면 «뒤로» 건너뛴 것이라 뺀다. */
    for (s = 0; s < ncode; s++) {
        unsigned q;
        if (hlen[s] == f->chole[s].size) continue;
        for (q = 0; q < f->chole[s].nrel; q++) {
            UINT32 off = f->chole[s].rel[q].off;
            UINT32 p = jlink_at(f, hlen, base, off, 4u, &ok);
            UINT32 rel;
            if (!ok) { g_jlink_place_why = "jlink_place:1335"; return 0; }
            rel = (UINT32)e->buf[p] | ((UINT32)e->buf[p + 1] << 8)
                | ((UINT32)e->buf[p + 2] << 16) | ((UINT32)e->buf[p + 3] << 24);
            {   const UINT32 net = hlen[s] - f->chole[s].size;     /* §mat-hole — 재료를 대체한 순증 */
                rel += (off < (UINT32)f->chole[s].at) ? net : (UINT32)0u - net; }
            e->buf[p]     = (UINT8)rel;
            e->buf[p + 1] = (UINT8)(rel >> 8);
            e->buf[p + 2] = (UINT8)(rel >> 16);
            e->buf[p + 3] = (UINT8)(rel >> 24);
        }
    }
    /* ⑤ ★내보내는 rel32 — 「목표는 네가 정해라」.  **최종 절대 자리**로 바꿔 준다
     *   (삽입 델타가 이미 더해진 값이라 호출처가 `je_patch_fwd` 에 그대로 쓴다). */
    for (s = 0; s < f->nexit; s++) {
        UINT32 p = jlink_at(f, hlen, base, f->exit[s].off, 4u, &ok);
        if (!ok) { g_jlink_place_why = "jlink_place:1349"; return 0; }
        H->exits[(*H->nexits)++] = p;
    }
    return 1;
}

/* 잔류 계수기 — «잔류 접근을 놓았다» (JIT_STATS 하트비트에 실린다). */
static UINT64 g_jlink_res_placed;
