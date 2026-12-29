/* ── 블록·접근 카테고리의 «어휘» (jit.c 가 include 한다) ─────
 *
 * 방출 함수의 서명이 `jit_block_t *` 를 쓰고 접근 서술자가 `JIT_MEMF_*` 를 싣는다.
 * ───────────────────────────────────────────────────────────────────────── */

#define JIT_MEMF_LOAD   0x1u
#define JIT_MEMF_STORE  0x2u
#define JIT_MEMF_ALURM  0x4u
#define JIT_MEMF_CMPTST 0x8u
/* §rmw-intent — 「이 읽기는 RMW 목적지다」.  마스크 게이트는 LOAD 로 하고
 * 접근만 쓰기 의도로 발급한다 — 쓸 수 없는 페이지에서 RMW 는 읽기 단계에서 쓰기 #PF 로
 * 폴트해야 한다 (실리콘은 그때 A 비트도 산술 플래그도 안 남긴다). */
#define JIT_MEMF_RMW    0x10u
/* ★「이 접근은 잔류 폼이다」 (DESIGN-RESIDENCY §3-a).  앞 구멍(recipe 0)은
 * 값을 레지스터로 «가져오지» 않고 **RSI = 호스트 포인터**(느린 길: `&g_jit_memscratch`,
 * RDI = 0)를 만든다 (재료 접근 헬퍼 — 쓰기·RMW 는 커밋까지 그 구멍이 낸다).
 * 게이트 절반(`JLINK_MEMF_GATE`) 밖이다 — RMW 와 같은 이유. */
#define JIT_MEMF_RES    0x20u
/* ★§novar (2026-09-27) — 「이 구멍 «뒤» 로 proc var(R8~R10)를 읽는 코드가 없다」.  컴파일러(`mark_novar`)가 보수적으로
 * 판정해 찍고, 링커가 느린 길 셸을 고른다: 비트가 있으면 셸이 R8~R10 을 대피하지 않는다.  비트 없음(손으로 쓴 자리
 * 포함)이 기본이고 그쪽이 안전하다 (셋 다 대피).  게이트 절반 밖이다. */
#define JIT_MEMF_NOVAR  0x80u

#define JIT_MAX_LINES   8u                   /* 128B SMC lines a block may span */
/* ★명령 수 «캡» 은 없다 (2026-09-17, 사용자 결정) — 블록은 종결자·페이지·라인 예산(8×128 B)·
 *   호스트 바이트 캡(8 K)으로만 끝난다.  실측: 종결자 99.9 %, 블록당 2~5 명령 — 64 캡에 닿는 블록이
 *   없어 캡은 뜻이 없었고, `cum[65]` 를 블록 구조체에 들고 있는 값(65,536 × 130 B)만 냈다.
 *   이 수는 이제 «배열 상한» 이다: 게스트 폭 ≤ 8 라인 = 1024 B 라 명령 ≤ 1024 (1 바이트 명령). */
#define JIT_MAX_INSN    (JIT_MAX_LINES * 128u)
/* ★블록 캐시가 65,536 개라 블록당 1 바이트가 64 KB 다 — 여기 무엇을 더하는 것은 언제나 비싸다. */
#define JIT_CHAIN_MAX   256u                 /* max blocks chained per dispatcher
                                              * entry — a liveness backstop so the
                                              * main loop's boundary work runs even
                                              * if no preempt/IRQ flag trips */

/* A block returns the count of fully-committed guest instructions (==
 * ninsn on full success; < ninsn when a memory access bailed mid-block).
 * ★이탈값(ESI) 은 세 칸이다 (DESIGN-CHAIN §6): 비트 0–10 = done (≤ JIT_MAX_INSN + 1) · 11–13 = 이탈 «종류» ·
 *   14–31 = §pacer 출구 사이클 (`JIT_RET_CYC` — 페이서가 꺼졌거나 엣지·STALE 이면 0).  사이클은 출구 즉치에 같이 굽혀
 *   드라이버가 홉마다 표를 읽지 않는다 (칸 경계는 jit_emit.h).  C 는 반드시 이 매크로로 읽고 `JIT_RET` 로 만든다. */
typedef UINT32 (*jit_fn)(jit_cpu_t *c);
#define JIT_RET_DONE(r)     ((UINT32)(r) & 0x7FFu)
#define JIT_RET_KIND(r)     (((UINT32)(r) >> JIT_RET_KIND_SHIFT) & 7u)
#define JIT_RET_CYC(r)      ((UINT32)(r) >> JIT_RET_CYC_SHIFT)
#define JIT_RET(done, kind) ((UINT32)(done) | ((UINT32)(kind) << JIT_RET_KIND_SHIFT))
_Static_assert(JIT_MAX_INSN + 1u <= 0x7FFu, "done 이 이탈값 11 비트를 넘는다");
#define JIT_RET_KIND_PLAIN  0u      /* 종결자 끝 · bail · side-exit — 오늘의 이탈 전부 */
/* ★«장치가 rip 을 바꿨다» — INOUT 스텁이 겹(장치 콜백: APM 포트의 SMM 진입) 뒤에 `c->rip` 이
 *   «다음 명령» 이 아님을 보고 done = k+1 로 나온다.  C 는 rip 을 «올리지 않고»(장치가 정한 값이 정본), 모드 워드를
 *   더럽히고(CS 가 바뀌었다), 경계로 돌아간다 (no_chain 과 같이 초인종).  ★명시적 이탈이어야 한다 — 블록의 rip 은
 *   번역 시간 즉치라, OUT 뒤에 블록을 이어 돌면 낡은 코드가 SMM 상태로 돈다. */
#define JIT_RET_KIND_RIPSET 1u
/* ★직접 엣지 — «어느 엣지로 나왔나» (EDGE0 = 폴스루/단일 · EDGE1 = taken): E 종결자의 스텁이 싣는다.  C 는 다음
 *   조회에서 찾은 블록으로 그 엣지를 «링크» 한다 (첫 통과 = C, 둘째부터 직접 — QEMU goto_tb).  STALE = 블록 머리의
 *   스탬프 자검이 어긋났다(done = 0, rip 그대로): C 가 재조회한다 (살리기 = memcmp 뒤 즉치 갱신 · 아니면 재번역). */
#define JIT_RET_KIND_EDGE0  2u
#define JIT_RET_KIND_EDGE1  3u
#define JIT_RET_KIND_STALE  4u
/* ★«같은 블록 안 점프» (DESIGN-CHAIN §7-f) 의 이탈: 블록 안 루프의 뒤로 가는 팔이 초인종에 걸려 나갔다.  rip 은 블록이 목적지로 썼고
 *   done = 뛴 명령 + 1 (정적 색인 — 되감기·전진 없음), 체인은 이어진다 (JUMPED). */
#define JIT_RET_KIND_JUMPED 5u
/* ★§flat-hop (2026-10-11) — «모드가 바뀌었다, 다음 명령에서 이어라»: §flat-guard 가 ES/SS/DS 적재로 FLAT/Z0 분류가 갈린 것을 보고
 *   `c->rip = 다음 명령` (번역 시간 상수) · `jit_mode_dirty = 1` 을 쓴 뒤 done = k+1 로 나온다.  드라이버는 OUT 하지 않고 모드를 다시
 *   세어 홉한다 — 옛 길(초인종 + side-exit → C)은 Win386 의 V86 트랩마다 두 번씩 C 를 왕복했다 (C 진입의 64 %, 2026-10-11).
 *   C 는 깨끗한 side-exit 로 받는다 (rip 은 절대값이라 다시 써도 같다). */
#define JIT_RET_KIND_MODE   6u
_Static_assert(JIT_RET_KIND_MODE <= 7u, "이탈 종류가 이탈값 3 비트를 넘는다");
typedef struct jit_block_s {
    UINT32 tag;                  /* start gpa (physical key, == dcache key)   */
    UINT8  valid;
    UINT8  mode;                 /* bit0=is32 bit1=PE bit2=VM                  */
    UINT8  nlines;               /* SMC lines covered (≤ JIT_MAX_LINES)        */
    UINT8  ends_branch;          /* terminator wrote c->rip itself (JMP/Jcc/CALL/RET/indirect — 계약의 `sets_rip`)
                                  * — dispatcher must NOT advance RIP by bytes.  ★IN/OUT 은 종결자가 «아니다»
                                  * (창을 열고 블록을 잇는다, jit.c §IN/OUT) — 옛 주석이 그렇게 적혀 있었다 */
    UINT8  no_chain;             /* terminator ends the block but must NOT chain — 경계에서 IRQ 를 재평가해야
                                  * 하는 것들: HLT · IF/IDT/디스크립터/CR 을 만지는 명령 · A0000~FFFFF 코드
                                  * 페이지 안의 OUT(자기 페이지 리맵 위험).  ★보통의 IN/OUT 은 여기 없다 */
    UINT8  mode_dirty;           /* ★§flat-axis — 끝 명령이 ES/SS/DS 를 적재했다: 다 돌았으면 c->jit_mode_dirty (패딩 자리) */
    /* (`ends_halt` 는 사라졌다 — ③ 2026-09-17: HLT 의 겹이 기다리고 rip 을 값으로 내니
     *  IRET 류와 같은 «no_chain 종결자» 다.  파킹 판정이 필요 없다.) */
    UINT16 ninsn;                /* guest instructions translated              */
    UINT32 gen;                  /* g_dc_gen at build (shared flush epoch)     */
    UINT32 nbytes;               /* total guest bytes (RIP advance)            */
    /* ★(DESIGN-CHAIN §2-b) — **진입 rip** 이 키의 셋째 항이다 (gpa · 모드 · rip).  같은 gpa 를 다른
     *   CS:IP 로 밟으면 «다른 블록» 이다 — 그래서 블록 안의 모든 rip(다음 명령·분기 목표·FIP)이 번역 시간
     *   즉치가 된다 (`[c->rip]` 적재 + 델타가 없다).  값은 CS.D 로 마스크한 것(`dc_off`).
     *   첫 스탬프 줄은 `tag >> DC_LINE_SHIFT` 로 «유도» 되므로 칸이 따로 없다. */
    UINT32 rip;
    /* ★`cum[]`(cum[i] = 명령 0..i-1 의 게스트 바이트) 는 코드 트레일러에 산다 — `jit_block_cum(b)`.
     *   구조체에 들면 상한(1025 × 2 B)이 블록마다 붙는다 (2026-09-17: 명령 캡 삭제와 함께 옮겼다). */
    /* ★memargs 표가 «없다» (2026-09-17, 사용자 결정) — 그릇(`jea_t`)은 느린 길의 movabs 즉치로
     *   편 값(`jea_pack`)이 되어 코드 안에 산다.  「블록이 12 칸을 다 썼다」는 사건도 같이 사라졌다. */
    jit_fn fn;                   /* entry into the native arena                */
    /* ★§pacer — 출구 사이클 표의 «fn 기준» 오프셋 (cum 뒤 트레일러, (ninsn+1)×UINT16).  cyc[k] = «명령 k 개를 커밋하고 떠날
     *   때» 의 사이클 (블록 시작부터).  블록 안 출구는 자기 값을 즉치로 이탈값에 싣고(`JIT_RET_CYC` — 안 뛴 폴스루 팔은 덤 없이), 표는 k 를 런타임에
     *   받는 스텁 출구(`je_exit_cyc_dyn`)·SIGFPE·자기수정 덤이 읽는다.  0 = 표 없음 (`JIT_PACE` 꺼짐).
     *   포인터 대신 32 비트라 구조체가 줄 하나에 든다 — `jit_block_cyc`. */
    UINT32 cyc_off;
    UINT16 code_len;             /* host code bytes; 0 = slot owns no region   */
    UINT16 src_len;              /* §exact-inval(bytes): 코드 뒤에 붙여 둔 원본  *
                                  * 바이트 수.  0 = 안 저장.  포인터는 fn+code_len */
    UINT32 src_hash;             /* FNV-1a of consumed guest bytes (JIT_STATS:   *
                                  * re-translate equal hash ⇒ false SMC)        */
    /* ★§x87-silicon-trap — 이 블록의 «트랩 가능 자리» 수.  표는 원본 바이트 «뒤»
     *   (`fn + code_len + src_len`)에 붙어 있다: 블록이 죽으면 같이 죽는다.
     *   x87 이 없는 블록은 0 이고 표도 없다 — 어느 블록에도 실행 비용이 없다. */
    UINT8  nfps;
    /* ★§imm-patch — 즉치 자리표(`jit_impsite_t`)의 칸 수.  표는 fps 표 «뒤», 링크
     *   트레일러 «앞» 에 산다 (`jit_block_imp`).  0 = 표 없음 → 즉치만 바뀐 SMC 도 재번역. */
    UINT8  nimp;
    /* ★§straddle-tail — 마지막 명령이 페이지를 «걸쳤다» (각 명령의 첫 바이트만 시작 페이지 안이면 되므로
     *   걸친 명령은 늘 블록의 끝이고, 꼬리는 다음 선형 페이지 첫머리의 ≤ 14 B = 스탬프 한 줄이다).
     *   그 꼬리의 물리 페이지는 시작 페이지와 이어진다는 보장이 없다 — `tail_pg` 가 번역 때 실제로 읽은
     *   물리 페이지다.  스탬프 줄·원본 바이트·즉치 갱신은 꼬리를 여기서 읽고, 조회는 그 매핑이 아직
     *   같은지 본다 (`jit_block_line` · `jit_block_src_gpa`). */
    UINT8  straddle;
    /* ★§soft-edge — 끝이 «명령 경계에서 그냥 끊긴» 블록이다: `ends_branch` 가 서 있어도 다음 rip 은 번역 시점 상수
     *   (진입 + nbytes)라 C 는 done == ninsn 이어도 rip 을 스스로 옮긴다.  마지막 명령 뒤의 IRQ 창(그림자 끝 · IN/OUT)은
     *   rip 을 쓰는 꼬리 팔 «앞» 에서 나가므로, 안 옮기면 rip 이 진입에 남아 그 블록을 다시 돈다 (패딩 자리). */
    UINT8  soft_edge;
    /* ★§shadow-entry — 그림자(STI · MOV SS · POP SS 뒤 한 명령)를 «안고 들어오는» 번역이었다: 번역기가 `shadow_open` 으로
     *   시작해 첫 명령 뒤에 그림자 정산 + IRQ 창을 놓았다 (블록 안의 `sti ; nop ; cli` 와 같은 기구).  그림자 없이 들어와도
     *   무해하다 (정산은 0 을 0 으로 · 창은 초인종 한 번).  그림자를 안고 들어가려는 C 조회는 이 표시가 없는 블록을
     *   미스로 보고 표시를 켜서 다시 번역한다 — 그래서 설정 명령이 블록 끝에 걸려도 1 명령 경로로 안 간다. */
    UINT8  shadow_entry;
    UINT8  code_cls;             /* size-class index of fn's allocated region  */
    /* ★§smc-guard — 이 슬롯이 장부에 등록돼 있다 (= 노드의 `reg` — 같이 쓴다).  은퇴는 대부분 이미 은퇴한 슬롯에서 불리므로
     *   조회로 캐시에 올라온 이 칸에서 거르고, 흩어진 노드 표는 등록된 블록만 짚는다 (패딩 자리). */
    UINT8  sg_reg;
    UINT8  trl_split;            /* §trl-split — 트레일러가 평행 링에 있다 (코드 링 오프셋 그대로) */
    UINT32 tail_pg;
    /* ★§win-site — 이 블록의 패치된 창 자리들의 «전용 판정» 영역 목록 (머리 [0..7] = 다음 · [8] = 크기 클래스).  블록 코드와
     *   함께 bin 으로 돌아간다 (`jit_wsite_free`). */
    UINT8 *wsite;
} jit_block_t;
/* ★한 칸 = 캐시 줄 하나.  표가 페이지 정렬이고 2-way 집합이 128 B 라, 드라이버의 조회·진입·출구가 짚는 칸(키 · fn · cyc_off ·
 *   ninsn …)이 적중한 블록의 줄 하나에 든다. */
_Static_assert(sizeof(jit_block_t) == 64u, "jit_block_t 는 캐시 줄 하나 (64 B)");

/* fp-site 한 줄: 호스트 오프셋(블록 코드 상대) → (k, 그 자리의 플래그 잔류).
 * ★`live` 는 트랩 «시점» 의 잔류다 — 그 op 은 아직 안 돌았다.
 * ★`xmem` — 이 op 이 x87/SIMD 메모리 접근의 창 자리(`gs:` 재료)다: 착지는 블록 밖 공용 착지(`g_x87_land`)이고 이 줄이 그 인자다
 *   (`xp` = EA 그릇 · `xlen` = 폭 · `xwf` 하위 4 비트 = 느린 스텁 색인(wflags·2 + homes) · 비트 7 = §win-np 꼬리(push/pop 없음)).
 *   자리 꼬리 nop8 의 rel24 가 이 줄을 짚는다 (nop8 끝 기준) — 고친 자리의 스텁이 거기서 줄을 찾는다. */
typedef struct __attribute__((packed)) { UINT16 off; UINT16 k; UINT8 live; UINT8 homes; UINT8 xwf; UINT8 xmem; UINT16 xlen; UINT64 xp; } jit_fpsite_t;
#define JIT_FPS_K_OFF   2
#define JIT_FPS_XWF_OFF 6
#define JIT_FPS_LEN_OFF 8
#define JIT_FPS_P_OFF   10
/* ★§imm-patch — 즉치 자리 한 줄: 호스트 코드 `off`(블록 상대) 의 `width` 바이트가 게스트 원본
 *   `src`(블록 상대, = 원본 트레일러의 첨자) 의 `width` 바이트를 **그대로** 담고 있다.
 *   놓기가 「IMM 값 구멍이 디코더의 IMM 필드를 변환 없이 담았다」고 판정한 자리만 온다
 *   (jit_immpatch.inc).  게스트가 그 바이트만 고치면 재번역 없이 여기만 갱신한다. */
/* §disp-patch — 자리의 호스트 바이트를 «원본 바이트(폭 width)» 에서 만드는 법.  즉치는 RAW (같은 폭 그대로).  변위는 생성기가
 *   EA 를 낼 때 정한 꼴이다 (emit/ 의 `.jem` — `[@ea(…)]` · 상수 주소 `%gdisp32z/s{}` — tools/jemgen.py): disp32 칸 = 부호 확장 (SX32) ·
 *   a16 상수 주소 = 0 확장 (ZX32) · disp8 칸 = 부호 있는 8 비트 (SX8 — 새 값이 −128..127 밖이면 고칠 수 없다 → 블록을 죽인다). */
enum { JIMP_K_RAW = 0u, JIMP_K_SX32 = 1u, JIMP_K_ZX32 = 2u, JIMP_K_SX8 = 3u };
#define JIMP_SRC_PENDING 0xFFFFu    /* 생성기가 적은 «미해결» 변위 자리 — 명령 끝에서 디코더의 JCF_DISP 로 채운다 (`jimp_resolve_disp`) */
typedef struct __attribute__((packed)) { UINT16 off; UINT16 src; UINT8 width; UINT8 kind; } jit_impsite_t;   /* §disp-patch — kind = JIMP_K_* (호스트 바이트를 원본에서 만드는 법) · width = 원본 폭 */   /* ★homes — 트랩 자리에서 집이 산다 (DESIGN-RESIDENCY §12 SIGFPE: 핸들러가 ucontext 에서 뽑아 파일에 쓴다).  k 는 명령 캡 삭제로 UINT16 */
/* 첫 128 B 스탬프 줄 — 키(`tag`)에서 유도한다 (칸을 따로 두지 않는다). */
static inline UINT32 jit_block_line0(const jit_block_t *b) { return b->tag >> 7u; }   /* DC_LINE_SHIFT */
/* i 번째 스탬프 줄 — 시작 페이지 몫만 (걸친 블록의 꼬리는 마지막 명령 앞의 바이트 검사가 지킨다, §straddle-tail). */
static inline UINT32 jit_block_line(const jit_block_t *b, UINT32 i)
{ return jit_block_line0(b) + i; }
/* 블록의 i 번째 게스트 바이트의 물리 주소 — 시작 페이지를 넘은 몫은 `tail_pg` 에 있다. */
static inline UINT32 jit_block_src_gpa(const jit_block_t *b, UINT32 i)
{ UINT32 a = b->tag + i; return (b->straddle && ((a ^ b->tag) & ~0xFFFu)) ? (b->tail_pg | (a & 0xFFFu)) : a; }
/* 물리 주소 gpa 가 이 블록의 게스트 바이트인가 — 자기 수정 판정의 한 벌 (시작 페이지 몫 + 꼬리 몫). */
static inline BOOLEAN jit_block_covers(const jit_block_t *b, UINT32 gpa)
{
    UINT32 rel = gpa - b->tag;                   /* wraps below tag → fails bound */
    if (!b->straddle) return rel < b->nbytes;
    UINT32 first = 0x1000u - (b->tag & 0xFFFu);
    return rel < first || (gpa - b->tail_pg) < b->nbytes - first;
}
/* ★직접 엣지 — 링크 트레일러 (fps 표 «뒤», 블록마다 한 벌).  `jit_block_t` 에는 0 바이트.
 *   in_head    : 이 블록으로 «들어오는» 엣지 사슬 머리 — 노드 = (블록 번호+1)<<1 | 엣지 번호, 0 = 없음.
 *   edge[i]    : 나가는 엣지 i = 종결자의 «팔» i (0 폴스루·1 taken, 단일 팔 종결자는 0) — 이탈 종류 EDGEi 와 같은 축.
 *                target(같은 인코딩, 0 = 링크 안 됨) · next(목표의 in 사슬 다음) · off(코드 안 `jmp rel32` 의 rel32 오프셋,
 *                **0 = 이 팔은 링크 불가** — 다른 페이지·§loop-pace) · stub(그 엣지의 스텁 오프셋 — 되돌릴 때 rel32 를 여기로).
 *                nedge = 팔 수 0/1/2. */
typedef struct {
    UINT32 in_head;
    UINT32 edge_target[2], edge_next[2];
    UINT32 edge_rip[2];          /* 엣지 i 의 목표 rip (번역 시간 상수) — 링크 때 «찾은 블록이 그 목표인가» 를 이것으로 확인 */
    UINT16 edge_off[2], edge_stub[2];
    UINT8  nedge;
    UINT8  pad_[2];
} jit_link_t;
/* 영역 배치: 코드 | 원본 트레일러(src_len) | cum (ninsn+1)×UINT16 | [§pacer 출구 사이클 (ninsn+1)×UINT16] | fps 표 | 즉치 자리표(nimp) | 링크 트레일러.  블록이 죽으면 같이 죽는다. */
/* ★§trl-split — 트레일러 바닥: 나뉘었으면 평행 링의 같은 오프셋, 아니면 코드 바로 뒤 */
extern UINT8 *g_jit_ring_pub, *g_trl_ring;
static inline UINT8 *jit_block_trl(const jit_block_t *b)
{ return b->trl_split ? g_trl_ring + ((UINT8 *)(void *)b->fn - g_jit_ring_pub) : (UINT8 *)(void *)b->fn + b->code_len; }
static inline const UINT16 *jit_block_cum(const jit_block_t *b)
{ return (const UINT16 *)(const void *)(jit_block_trl(b) + b->src_len); }
/* §pacer 출구 사이클 표 — NULL = 없음 */
static inline const UINT16 *jit_block_cyc(const jit_block_t *b)
{ return b->cyc_off ? (const UINT16 *)(const void *)((const UINT8 *)(const void *)b->fn + b->cyc_off) : (const UINT16 *)0; }
/* cum 뒤 표들의 시작 — cum + (있으면) 출구 사이클 표 */
static inline UINT32 jit_block_cumtab_bytes(const jit_block_t *b)
{ return ((UINT32)b->ninsn + 1u) * (UINT32)sizeof(UINT16) * (b->cyc_off ? 2u : 1u); }
static inline const jit_fpsite_t *jit_block_fps(const jit_block_t *b)
{ return (const jit_fpsite_t *)(jit_block_trl(b) + b->src_len
                                + jit_block_cumtab_bytes(b)); }
static inline jit_impsite_t *jit_block_imp(const jit_block_t *b)
{ return (jit_impsite_t *)(void *)(jit_block_trl(b) + b->src_len
                                   + jit_block_cumtab_bytes(b)
                                   + (UINT32)b->nfps * (UINT32)sizeof(jit_fpsite_t)); }
static inline jit_link_t *jit_block_link(const jit_block_t *b)
{ return (jit_link_t *)(void *)(jit_block_trl(b) + b->src_len
                                + jit_block_cumtab_bytes(b)
                                + (UINT32)b->nfps * (UINT32)sizeof(jit_fpsite_t)
                                + (UINT32)b->nimp * (UINT32)sizeof(jit_impsite_t)); }
