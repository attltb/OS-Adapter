/* tools/tests/cpu/real/smcflag.c
 *
 * §smc-flag — 「블록이 자기 바이트를 고치는 store 로 bail 할 때, 그 명령의
 * 플래그가 살아남는가」를 결정적으로 가른다.
 *
 * 왜 이 시험이 있나:
 *   `lmem_put_jit`(jit.c:439)의 실패 사유는 둘이고 뜻이 반대다.
 *     ① lmem_put 실패  = 폴트가 «이미 발생», 명령은 무산 → 나중에 재실행
 *     ② SMC 적중       = 저장이 «커밋됐고» 블록 자기 바이트를 고쳤다.
 *                        run loop 은 cum[done+1] 로, 즉 **그 store 뒤로** 재개한다
 *                        (jit.c:367) — ★그 명령을 **다시 실행하지 않는다**
 *   ∴ ②에서 게스트가 볼 상태가 호스트 EFLAGS 에만 남아 있으면 그대로 사라진다.
 *
 *   `emit_alu2`(jit.c:2459)는 `*flags_live = 1` 을 **store 앞**에 두어 실패 꼬리가
 *   플래그를 되살려 merge 한다.  `emit_shift`(jit.c:2483~)는 플래그 커밋이 전부
 *   **store 뒤**다 → ②로 bail 하면 그 코드에 도달하지 못한다.
 *
 * 설계 — 네 칸.  한 축(SMC 유무) × 한 축(ADD=대조군 / SHL=용의자):
 *   · `*-nosmc` 는 «측정 채널» 이 옳음을 보인다 (pushf 로 읽은 값이 맞는가).
 *   · `*-smc`   가 판정이다.  ADD 만 맞고 SHL 이 틀리면 원인이 SMC bail 일반이
 *                아니라 **emit_shift 의 커밋 순서**로 좁혀진다.
 *
 * 판정 축: 같은 .COM 을 JIT 레그와 HV(골든·정본) 레그에서 돌려 대조한다
 *   (tools/testcpu-pivot-campaign.sh 의 SEM 판정).  HV 레그엔 블록도 SMC bail 도
 *   없으므로 언제나 규격대로다.
 *
 * ★`[selfmod]` 호스트 로그 줄이 안 나오면 ②경로가 «안 탄» 것이고, 그때 이 시험은
 *   무결이 아니라 **무효**다 (그 사실을 그대로 보고해야 한다).
 *
 * Build:  make build/tests/smcflag.com && tools/build-testcpu-fixture.sh smcflag
 * Run:    experiments/ini/cpu/smcflag-rm.ini
 */
#include "test_lib.h"

/* 코드 버퍼.  tiny 모델이라 CS=DS — 자료이자 코드다. */
static unsigned char cb[64];
static unsigned char dat;            /* SMC 아닌 판의 목적지 (코드 밖) */
static unsigned int  g_flags;
static unsigned char g_al;

/* popf 로 심는 씨앗: IF=1, 예약비트1=1, 산술 6 개 전부 0.
 * ∴ 시험 뒤 CF/ZF/OF 가 1 이면 «명령의 플래그가 살아남았다» 는 뜻이다. */
#define SEED 0x0202u

static int put16(int n, unsigned int v)
{
    cb[n++] = (unsigned char)(v & 0xFFu);
    cb[n++] = (unsigned char)(v >> 8);
    return n;
}

/* 버퍼를 짓는다.  구조:
 *     mov bx, SEED / push bx / popf        ← c->rflags 를 씨앗으로.  잔류 0
 *     <op> byte [T], <1>                   ← 목적지가 MEM 인 그 명령
 *     mov al, imm0                         ← T 가 이 imm 바이트를 가리키면 SMC
 *     pushf / pop bx / mov [g_flags],bx / mov [g_al],al / ret
 *
 * ★`mov al, imm0` 이 «증인» 이다: SMC 판에서 al==0 이면 패치된 바이트로 재디코드
 *   됐다는 뜻(=②경로가 탔다), al==imm0 이면 구워진 디코드가 그대로 돌았다는 뜻. */
/* 시험할 op — 전부 「목적지가 MEM 인 읽기-고쳐-쓰기」이고 플래그 커밋 방식만 다르다.
 *   ADD   = 대조군.  emit_alu2 — 커밋이 store «앞» (*flags_live = 1)
 *   SHL   = emit_shift 평 시프트 — 커밋이 store «뒤» (*flags_live = 1)
 *   ROL   = emit_shift 회전     — 커밋이 store «뒤» (je_flags_merge_mask, 부분)
 *   SHLCL = emit_shift CL 판    — 커밋이 store «뒤» (조건부 꼬리) */
/*   XCHG  = ★**지연 store 의 원래 주인** (mem XCHG).  store 뒤에 「reg = 옛 메모리
 *           값」이 남는 셰이프라 예전부터 defer + 명령 끝 bail 을 쓴다.  시프트를
 *           고치며 그 기구를 건드렸으므로(인라인 네이티브 store 를 허용) 여기서
 *           같이 검증한다.  ★이 칸만 보고 형식이 다르다: flags 자리의 상위 바이트가
 *           CL(=옛 메모리 값)이고 al 이 패치 증인이다. */
/*   STOS  = ★저장 «뒤» 에 자리 전진(DI)이 오는 셰이프 (P1, 2026-10-01).  저장 자리에서 곧장 k+1 로 나가면 DI 가 안
 *           움직인 채 다음 명령으로 간다.  flags 자리 = DI (기대: T+1), al = 패치 증인 (기대: 저장한 33).
 *   MOVS  = 같은 셰이프, 자리 둘 (SI·DI).  flags 자리 = SI + DI (둘 다 +1 이어야 한다). */
/*   FIST  = x87 저장이 지금 블록의 «명령 바이트» 를 덮는다 (FISTP m16 = 9090h → 뒤 `mov al,77h` 가 NOP 둘).  al = 55
 *           (앞서 세운 값) 이 패치 증인 — 낡은 블록이 계속 돌면 77.  ★즉치만 덮으면 §imm-patch 가 도는 블록의 즉치를 고쳐
 *           이탈 없이도 맞게 나온다 — 그래서 opcode 를 덮는다 (변이로 확인).
 *           옛 판은 명령째 건너뛰었고(P2), 그다음 판은 VM 으로 물러났다 — 지금은 되쓰기 뒤 k+1 로 나간다.
 *   MOVQ  = MMX 저장(SIMD wrap 조각)이 같은 모양으로 덮는다 (MOVQ m64 = NOP 여덟 → `mov al,77h` + NOP 6).  al = 55.
 *   REPSTOS = REP STOSB (AL=90h, CX=8) 가 바로 뒤 8 바이트(`mov al,77h` + NOP 6)를 NOP 으로 덮는다 (P3 — 벌크 런).
 *           al = 90 (mov al,77h 가 지워졌다) · flags 자리 = DI (T+8). */
enum { OP_ADD = 0, OP_SHL, OP_ROL, OP_SHLCL, OP_XCHG, OP_STOS, OP_MOVS, OP_FIST, OP_MOVD, OP_REPSTOS };
static unsigned char src33 = 0x33u;  /* MOVS 의 원천 */
static unsigned char src64[8] = { 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 };   /* MOVQ 의 원천 (NOP 여덟) */
static unsigned int  src16 = 0x9090u;   /* FIST 의 원천 (FILD → FISTP 로 NOP 둘) */
static unsigned char dat8[16];       /* 넓은 저장의 SMC 아닌 목적지 (코드 밖) */

static void build(int op, int smc, unsigned char imm0)
{
    int n = 0, dispat, t;
    /* ★SI·DI 는 호출자(C)의 보존 레지스터다 — STOS/MOVS 가 움직이므로 감싼다 (안 감싸면 다음 줄의 tag 포인터가 깨진다). */
    cb[n++] = 0x56; cb[n++] = 0x57;            /* push si ; push di */
    /* CL — SHLCL 의 카운트(1) · XCHG 의 원천값(0x33). */
    cb[n++] = 0xB9; n = put16(n, (op == OP_XCHG) ? 0x33u : 1u);
    cb[n++] = 0xBB; n = put16(n, SEED);        /* mov bx, SEED */
    cb[n++] = 0x53;                            /* push bx      */
    cb[n++] = 0x9D;                            /* popf         */
    switch (op) {
      case OP_SHL:   cb[n++] = 0xD0; cb[n++] = 0x26; dispat = n; n += 2; break;
      case OP_ROL:   cb[n++] = 0xD0; cb[n++] = 0x06; dispat = n; n += 2; break;
      case OP_SHLCL: cb[n++] = 0xD2; cb[n++] = 0x26; dispat = n; n += 2; break;
      case OP_XCHG:  cb[n++] = 0x86; cb[n++] = 0x0E; dispat = n; n += 2; break;
      case OP_STOS:  cb[n++] = 0xB0; cb[n++] = 0x33;                 /* mov al, 33h */
                     cb[n++] = 0xBF; dispat = n; n += 2;             /* mov di, T   */
                     cb[n++] = 0xAA; break;                          /* stosb       */
      case OP_MOVS:  cb[n++] = 0xBE; n = put16(n, (unsigned int)(void *)&src33);   /* mov si, &src33 */
                     cb[n++] = 0xBF; dispat = n; n += 2;             /* mov di, T   */
                     cb[n++] = 0xA4; break;                          /* movsb       */
      case OP_FIST:  cb[n++] = 0xDB; cb[n++] = 0xE3;                 /* fninit      */
                     cb[n++] = 0xDF; cb[n++] = 0x06; n = put16(n, (unsigned int)(void *)&src16);   /* fild word [src16] */
                     cb[n++] = 0xB0; cb[n++] = 0x55;                 /* mov al, 55h */
                     cb[n++] = 0xDF; cb[n++] = 0x1E; dispat = n; n += 2; break;   /* fistp word [T] */
      case OP_MOVD:  cb[n++] = 0x0F; cb[n++] = 0x6F; cb[n++] = 0x06; n = put16(n, (unsigned int)(void *)src64);   /* movq mm0, [src64] */
                     cb[n++] = 0xB0; cb[n++] = 0x55;                 /* mov al, 55h */
                     cb[n++] = 0x0F; cb[n++] = 0x7F; cb[n++] = 0x06; dispat = n; n += 2;   /* movq [T], mm0 */
                     cb[n++] = 0x0F; cb[n++] = 0x77; break;          /* emms        */
      case OP_REPSTOS: cb[n++] = 0xB9; n = put16(n, 8u);             /* mov cx, 8   */
                     cb[n++] = 0xB0; cb[n++] = 0x90;                 /* mov al, 90h */
                     cb[n++] = 0xBF; dispat = n; n += 2;             /* mov di, T   */
                     cb[n++] = 0xF3; cb[n++] = 0xAA; break;          /* rep stosb   */
      default:       cb[n++] = 0x80; cb[n++] = 0x06; dispat = n; n += 2;
                     cb[n++] = 0x01; break;
    }
    /* 패치 대상 (증인) */
    if (op == OP_FIST)      { t = n; cb[n++] = 0xB0; cb[n++] = 0x77; }                                     /* mov al, 77h ← NOP 둘로 */
    else if (op == OP_MOVD || op == OP_REPSTOS) { int k; t = n; cb[n++] = 0xB0; cb[n++] = 0x77;
                              for (k = 0; k < 6; k++) cb[n++] = 0x90; }                                    /* mov al,77h ; nop×6 */
    else                    { t = n + 1; cb[n++] = 0xB0; cb[n++] = imm0; }                                  /* mov al, imm0 */
    (void)put16(dispat, smc ? (unsigned int)(void *)&cb[t]
                            : (op >= OP_FIST ? (unsigned int)(void *)dat8 : (unsigned int)(void *)&dat));
    if (op == OP_STOS || op == OP_REPSTOS) { cb[n++] = 0x89; cb[n++] = 0xFB; }                          /* mov bx, di */
    else if (op == OP_MOVS) { cb[n++] = 0x89; cb[n++] = 0xF3; cb[n++] = 0x01; cb[n++] = 0xFB; }   /* mov bx, si ; add bx, di */
    else { cb[n++] = 0x9C;                     /* pushf          */
           cb[n++] = 0x5B; }                   /* pop bx         */
    if (op == OP_XCHG) { cb[n++] = 0x88; cb[n++] = 0xCF; }  /* mov bh, cl */
    cb[n++] = 0x89; cb[n++] = 0x1E;            /* mov [g_flags], bx */
    n = put16(n, (unsigned int)(void *)&g_flags);
    cb[n++] = 0xA2;                            /* mov [g_al], al */
    n = put16(n, (unsigned int)(void *)&g_al);
    cb[n++] = 0x5F; cb[n++] = 0x5E;            /* pop di ; pop si */
    cb[n++] = 0xC3;                            /* ret */
}

static void one(const char *tag, int op, int smc, unsigned char seed_byte)
{
    build(op, smc, seed_byte);
    dat     = seed_byte;                       /* nosmc 판의 목적지 값 */
    g_flags = 0xFFFFu;
    g_al    = 0xAAu;
    ((void (*)(void))(void *)cb)();
    log_str("[smcflag] "); log_str(tag);
    log_str(" al=");    log_hex8(g_al);
    log_str(" flags="); log_hex16(g_flags);
    log_nl();
}

void main(void)
{
    int i;

    irq_off();
    testcpu_arm();                      /* ★BREAK 로 오라클 모드(JIT 레그)를 무장 — test_lib.h */
    log_str("[smcflag] begin  seed="); log_hex16(SEED); log_nl();
    log_str("[smcflag] expect add  : CF|AF|ZF|PF     al=00  (FF+1 = 00)"); log_nl();
    log_str("[smcflag] expect shl  : CF|ZF|PF|OF     al=00  (80<<1 = 00, AF undef)"); log_nl();
    log_str("[smcflag] expect rol  : CF|OF only      al=01  (80 rol 1 = 01)"); log_nl();
    log_str("[smcflag] expect shlcl: CF|ZF|PF|OF     al=00  (cl=1)"); log_nl();
    log_str("[smcflag] expect xchg : flags hi = cl = 80 (옛 메모리 값), al = 패치 증인"); log_nl();
    log_str("[smcflag] expect stos : flags = DI = T+1 · smc 판 al = 33 (패치 증인)"); log_nl();
    log_str("[smcflag] expect movs : flags = SI+DI (둘 다 +1) · smc 판 al = 33"); log_nl();
    log_str("[smcflag] expect fist : smc 판 al = 55 (mov al,77h 가 NOP 이 됐다) · nosmc 77"); log_nl();
    log_str("[smcflag] expect movq : smc 판 al = 55 · nosmc 77"); log_nl();
    log_str("[smcflag] expect rstos: smc 판 al = 90 (mov al,77h 가 지워졌다) · flags = DI = T+8"); log_nl();

    /* 세 번씩 — 첫 판만 다르게 나오는지(번역/무효화 상호작용) 보이게. */
    for (i = 0; i < 3; i++) {
        one("add-nosmc  ", OP_ADD,   0, 0xFFu);
        one("shl-nosmc  ", OP_SHL,   0, 0x80u);
        one("rol-nosmc  ", OP_ROL,   0, 0x80u);
        one("shlcl-nosmc", OP_SHLCL, 0, 0x80u);
        one("add-smc    ", OP_ADD,   1, 0xFFu);
        one("shl-smc    ", OP_SHL,   1, 0x80u);
        one("rol-smc    ", OP_ROL,   1, 0x80u);
        one("shlcl-smc  ", OP_SHLCL, 1, 0x80u);
        one("xchg-nosmc ", OP_XCHG,  0, 0x80u);
        one("xchg-smc   ", OP_XCHG,  1, 0x80u);
        one("stos-nosmc ", OP_STOS,  0, 0x80u);
        one("stos-smc   ", OP_STOS,  1, 0x80u);
        one("movs-nosmc ", OP_MOVS,  0, 0x80u);
        one("movs-smc   ", OP_MOVS,  1, 0x80u);
        one("fist-nosmc ", OP_FIST,  0, 0x80u);
        one("fist-smc   ", OP_FIST,  1, 0x80u);
        one("movq-nosmc ", OP_MOVD,  0, 0x80u);
        one("movq-smc   ", OP_MOVD,  1, 0x80u);
        one("rstos-nosmc", OP_REPSTOS, 0, 0x80u);
        one("rstos-smc  ", OP_REPSTOS, 1, 0x80u);
    }

    log_str("[smcflag] end"); log_nl();
    halt_guest();
}
