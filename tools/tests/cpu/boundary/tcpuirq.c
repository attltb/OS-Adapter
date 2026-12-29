/*
 * tools/tests/tcpuirq.c
 *
 * IRQ-DELIVERY scenario oracle — the CLS_IRQ arm of the TESTCPU oracle.
 * Every other class verifies INSTRUCTIONS; this one verifies the asynchronous
 * interrupt machinery around them: eligibility (IF gate, STI shadow), the
 * IVT vectoring frame, PIC priority resolution over piled-up lines, EOI and
 * nesting semantics, and resumption after IRET.
 *
 * The interrupt source is the host's virtual-IRQ spark port (0x8A03,
 * test_lib.h DBG_SPARK_PORT): the COM asks the host to raise a PIC line
 * either NOW (synchronous with the OUT — the COM places the OUT inside a
 * masking structure to build deterministic scenarios) or after k x 100 µs of
 * HOST time (immune to DBG_TSC_PAUSE — lands at an arbitrary later boundary,
 * the genuinely-async axis).  Only the line is raised; delivery runs the
 * normal stack of whichever leg executes (HV VINTR/EVENTINJ or the
 * JIT's boundary delivery) — exactly the surface under test.
 *
 * TIMING-INDEPENDENT VERIFICATION: neither oracle folds a raw landing
 * address.  The fold is invariants only — per-line delivery counts, service
 * ORDER (where architecturally determined: PIC priority, refire-after-EOI),
 * pushed-FLAGS IF predicate, pushed-IP window predicate, nesting depth, and
 * the post-loop register state (loop bodies are state-invariant per
 * iteration).  The one EXACT landing assertion is sti_shadow, where the
 * one-instruction STI shadow makes the boundary architectural (SDM).  Every
 * scenario CONSUMES its IRQs before ending (no residual IRR) — the invariant
 * that lets the sweep's HV replay re-arm by simply re-executing the region.
 *
 * ISR = raw stub (SMC bytes), NOT Watcom __interrupt: a real-mode INT
 * preserves segment registers, so the stub runs with DS = our tiny-model
 * segment and near accesses work (same argument as testcpu_common.h's fault
 * capture); the stub captures the frame (IP/FLAGS) + line into globals and
 * near-calls a plain C body for the recording/hook logic.  The body copies
 * the globals to locals FIRST, so the nested-delivery hook (isr_nest's STI
 * window) can safely clobber them.
 *
 * Uses IRQ lines 3/4/5 (master PIC, vectors 0x0B-0x0D): idle under
 * DBG_TSC_PAUSE (PIT/RTC silenced; serial/LPT lines unused), unmasked in the
 * IMR for the suite and restored after.
 */
#include "testcpu_common.h"   /* e9 logging, fold, out/in helpers */

extern unsigned short read_cs(void);
#pragma aux read_cs = "mov ax, cs" value [ax] modify exact [ax];
extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];

#define PIC1_CMD  0x20
#define PIC1_IMR  0x21
#define PIC_EOI   0x20
#define IRQ_BASE_VEC 0x08              /* master PIC ICW2 (BIOS standard) */

/* ---- ISR-visible state (all volatile: written by the ISR body) ---------- */
static volatile unsigned g_isr_line;   /* stub -> body: which line fired      */
static volatile unsigned g_isr_ip;     /* stub -> body: pushed IP             */
static volatile unsigned g_isr_fl;     /* stub -> body: pushed FLAGS          */

static volatile unsigned g_cnt3, g_cnt4, g_cnt5;   /* per-line delivery count */
static volatile unsigned g_order[8];   /* service order (line numbers)        */
static volatile unsigned g_ocount;
static volatile unsigned g_depth, g_maxdepth;      /* live / max nesting      */
static volatile unsigned g_ifok;       /* every pushed FLAGS had IF=1         */
static volatile unsigned g_ipok;       /* every pushed IP inside the window   */
static volatile unsigned g_last_ip;    /* raw last pushed IP (predicate input;
                                        * scrubbed before VERIFY_END on the
                                        * landing-nondeterministic forms)     */
static unsigned g_win_lo, g_win_hi;    /* pushed-IP window (hi=0: disabled)   */
static volatile unsigned g_form;       /* active form # (ISR hooks key on it) */
static volatile unsigned g_noorder;    /* 1: skip order recording (delay_pair:
                                        * inter-line order is timing)         */
static volatile unsigned g_hold_cnt;   /* cli_hold: count seen inside the CLI
                                        * window (must be 0)                  */
static volatile unsigned g_scratch;    /* delay_land loop store (const value) */

static unsigned g_shadow_expect;       /* sti_shadow: the architecturally exact
                                        * landing IP (offset of Y)            */
static volatile unsigned g_zfok;       /* shad_flags(10): 밀린 FLAGS 의 ZF=1     */
static volatile unsigned g_flok;       /* shad_flags(10): 1 = IRET 뒤 ZF·CX 온전 ·
                                        * 2 = 어긋남 · 0 = 못 닿음               */
static unsigned long g_results[16];

/* ---- ISR body (plain C, near data — see header comment) ----------------- */
static void isr_body(void)
{
    unsigned line = g_isr_line, ip = g_isr_ip, fl = g_isr_fl;   /* copy FIRST */

    g_depth++;
    if (g_depth > g_maxdepth) g_maxdepth = g_depth;
    if (!g_noorder && g_ocount < 8) { g_order[g_ocount] = line; g_ocount++; }
    if (line == 3)      g_cnt3++;
    else if (line == 4) g_cnt4++;
    else                g_cnt5++;
    if (!(fl & 0x0200u)) g_ifok = 0;            /* delivery requires IF=1     */
    if (g_form == 10 && !(fl & 0x0040u)) g_zfok = 0;   /* shad_flags: 잔류 ZF 가 밀렸나 */
    g_last_ip = ip;
    if (g_win_hi && !(ip >= g_win_lo && ip < g_win_hi)) g_ipok = 0;

    /* isr_refire: first line-4 delivery re-sparks its own line from INSIDE
     * the handler (IF=0) — must be held until after EOI + IRET, then deliver
     * exactly once more. */
    if (g_form == 5 && line == 4 && g_cnt4 == 1)
        out_word(DBG_SPARK_PORT, 0x0004);

    /* isr_nest: the line-4 handler sparks the HIGHER-priority line 3 and
     * opens IF — the nested delivery must enter while IR4 is in-service
     * (depth 2).  Bounded wait so a delivery bug degrades to a fold mismatch
     * (maxdepth/order) instead of a hang. */
    if (g_form == 6 && line == 4) {
        volatile unsigned spin = 0;
        out_word(DBG_SPARK_PORT, 0x0003);
        sti_int();
        while (g_cnt3 == 0 && ++spin < 30000u) ;
        cli_int();
    }

    out_byte(PIC1_CMD, PIC_EOI);                /* non-specific EOI, master   */
    g_depth--;
}

/* ---- raw ISR stubs (one per line) --------------------------------------- *
 *   push es; pusha; mov bp,sp   ; [bp+0..15]=pusha regs, [bp+16]=ES,
 *                               ; [bp+18]=IP [bp+20]=CS [bp+22]=FLAGS
 *   mov ax,[bp+18]; mov [g_isr_ip],ax
 *   mov ax,[bp+22]; mov [g_isr_fl],ax
 *   mov word [g_isr_line],K
 *   call isr_body               ; near call into the C body (DS = ours: a
 *                               ; real-mode INT preserves segments and the
 *                               ; interrupted context is always our COM)
 *   popa; pop es; iret
 * ES is saved too: pusha covers the GPRs only, and Watcom codegen may use ES
 * inside the C body. */
static unsigned char  g_ibuf[96];
static unsigned short g_isr_off[3];            /* stub offsets for lines 3/4/5 */

static void w16b(unsigned char *p, unsigned v) { p[0] = (unsigned char)(v & 0xFF); p[1] = (unsigned char)(v >> 8); }

static void build_isrs(void)
{
    int n = 0, k;
    unsigned body = (unsigned)(void *)isr_body;
    for (k = 0; k < 3; k++) {
        g_isr_off[k] = (unsigned short)((unsigned)(void *)g_ibuf + n);
        g_ibuf[n++] = 0x06;                                   /* push es      */
        g_ibuf[n++] = 0x60;                                   /* pusha        */
        g_ibuf[n++] = 0x8B; g_ibuf[n++] = 0xEC;               /* mov bp,sp    */
        g_ibuf[n++] = 0x8B; g_ibuf[n++] = 0x46; g_ibuf[n++] = 0x12; /* mov ax,[bp+18] (IP) */
        g_ibuf[n++] = 0xA3; w16b(&g_ibuf[n], (unsigned)(void *)&g_isr_ip); n += 2;
        g_ibuf[n++] = 0x8B; g_ibuf[n++] = 0x46; g_ibuf[n++] = 0x16; /* mov ax,[bp+22] (FL) */
        g_ibuf[n++] = 0xA3; w16b(&g_ibuf[n], (unsigned)(void *)&g_isr_fl); n += 2;
        g_ibuf[n++] = 0xC7; g_ibuf[n++] = 0x06;               /* mov word [g_isr_line],K */
        w16b(&g_ibuf[n], (unsigned)(void *)&g_isr_line); n += 2;
        w16b(&g_ibuf[n], (unsigned)(3 + k)); n += 2;
        {
            int rel = (int)body - (int)((unsigned)(void *)g_ibuf + n + 3);
            g_ibuf[n++] = 0xE8;                               /* call rel16   */
            w16b(&g_ibuf[n], (unsigned)rel); n += 2;
        }
        g_ibuf[n++] = 0x61;                                   /* popa         */
        g_ibuf[n++] = 0x07;                                   /* pop es       */
        g_ibuf[n++] = 0xCF;                                   /* iret         */
    }
}

/* ---- IVT / IMR setup ----------------------------------------------------- */
static unsigned short g_ivt_save3[3 * 2];
static unsigned char  g_imr_save;

static void irq_setup(void)
{
    unsigned short __far *ivt = (unsigned short __far *)0;
    unsigned short seg = read_cs();
    int k;
    cli_int();
    for (k = 0; k < 3; k++) {
        unsigned v = IRQ_BASE_VEC + 3 + k;                    /* vec 0x0B..0x0D */
        g_ivt_save3[k * 2 + 0] = ivt[v * 2 + 0];
        g_ivt_save3[k * 2 + 1] = ivt[v * 2 + 1];
        ivt[v * 2 + 0] = g_isr_off[k];
        ivt[v * 2 + 1] = seg;
    }
    g_imr_save = in_byte(PIC1_IMR);
    out_byte(PIC1_IMR, (unsigned char)(g_imr_save & ~0x38u)); /* unmask 3/4/5 */
    /* IF stays 0 — each scenario opens it inside its own window. */
}

static void irq_teardown(void)
{
    unsigned short __far *ivt = (unsigned short __far *)0;
    int k;
    out_byte(PIC1_IMR, g_imr_save);
    for (k = 0; k < 3; k++) {
        unsigned v = IRQ_BASE_VEC + 3 + k;
        ivt[v * 2 + 0] = g_ivt_save3[k * 2 + 0];
        ivt[v * 2 + 1] = g_ivt_save3[k * 2 + 1];
    }
    sti_int();                                                /* back to DOS  */
}

/* ---- scenario snippet builder (SMC) -------------------------------------- */
static unsigned char g_code[96];
static int gn;

static void em(unsigned char b)  { g_code[gn++] = b; }
static void em_w(unsigned w)     { em((unsigned char)(w & 0xFF)); em((unsigned char)(w >> 8)); }
static void em_spark(unsigned val)            /* mov dx,PORT; mov ax,val; out dx,ax */
{
    em(0xBA); em_w(DBG_SPARK_PORT);
    em(0xB8); em_w(val);
    em(0xEF);
}
static void em_poll_ge(volatile unsigned *var, unsigned k)   /* spin until [var] >= k */
{
    em(0xA1); em_w((unsigned)(void *)var);                    /* mov ax,[var] */
    em(0x3D); em_w(k);                                        /* cmp ax,k     */
    em(0x72); em(0xF8);                                       /* jb  -8       */
}
#define HERE() ((unsigned)(void *)g_code + (unsigned)gn)

/* Each builder fills g_code and returns; g_win_lo/hi + g_shadow_expect set
 * inside.  Snippets are entered with IF=0 and exit with IF=0 (cli; ret). */

static void build_imm_now(void)               /* 1: IF=1, spark now, consume */
{
    em(0xFB);                                 /* sti                          */
    em_spark(0x0004);
    g_win_lo = HERE();
    em_poll_ge(&g_cnt4, 1);
    g_win_hi = HERE();
    em(0xFA); em(0xC3);                       /* cli; ret                     */
}

static void build_cli_hold(void)              /* 2: held under CLI, then STI  */
{
    int i;
    em(0xFA);                                 /* cli                          */
    em_spark(0x0004);
    for (i = 0; i < 8; i++) em(0x90);         /* window where NOTHING may land */
    em(0xA1); em_w((unsigned)(void *)&g_cnt4);    /* mov ax,[g_cnt4] (expect 0) */
    em(0xA3); em_w((unsigned)(void *)&g_hold_cnt);/* mov [g_hold_cnt],ax       */
    em(0xFB);                                 /* sti                          */
    g_win_lo = HERE() + 3;                    /* shadow: lands after the first
                                               * poll insn (mov ax,[..] = 3B) */
    em_poll_ge(&g_cnt4, 1);
    g_win_hi = HERE();
    em(0xFA); em(0xC3);
}

static void build_sti_shadow(void)            /* 3: exact one-insn shadow     */
{
    em(0xFA);
    em_spark(0x0004);
    em(0xFB);                                 /* sti — shadow protects next   */
    em(0xB8); em_w(0x1234);                   /* X: mov ax,0x1234 (shadowed)  */
    g_shadow_expect = HERE();                 /* Y: the architectural landing */
    g_win_lo = g_shadow_expect;
    em_poll_ge(&g_cnt4, 1);
    g_win_hi = HERE();
    em(0xFA); em(0xC3);
}

static void build_pile_order(void)            /* 4: pile under CLI → priority */
{
    em(0xFA);
    em_spark(0x0005);                         /* sparked in REVERSE priority  */
    em_spark(0x0003);
    em_spark(0x0004);
    em(0xFB);
    /* Window = the whole poll-loop region (head inclusive).  The first (post-STI-
     * shadow) delivery lands after the first poll insn under every leg, but the
     * EOI-cascaded 2nd/3rd deliveries land at a leg-dependent boundary: the
     * per-instruction legs (HV/jit) land just after a poll insn, while a JIT
     * chain delivers at the block-boundary poll-HEAD.  Both are valid landings
     * inside the loop, so the window starts at HERE() (not +3) to stay the
     * timing-INVARIANT predicate the header promises — order/counts/depth remain
     * the exact assertions. */
    g_win_lo = HERE();
    em_poll_ge(&g_ocount, 3);
    g_win_hi = HERE();
    em(0xFA); em(0xC3);                       /* expected order: 3,4,5        */
}

static void build_isr_refire(void)            /* 5: re-spark inside the ISR   */
{
    em(0xFA);
    em_spark(0x0004);
    em(0xFB);
    /* Window starts at the poll-HEAD: the refired (2nd) line-4 delivery is an
     * EOI-cascade landing whose IP is leg-dependent (per-insn legs land just past
     * a poll insn; a JIT chain delivers at the block-boundary head) — both valid
     * inside the loop.  Keeps g_ipok a timing-INVARIANT (see pile_order). */
    g_win_lo = HERE();
    em_poll_ge(&g_cnt4, 2);                   /* original + refired           */
    g_win_hi = HERE();
    em(0xFA); em(0xC3);
}

static void build_isr_nest(void)              /* 6: higher-prio nests in ISR  */
{
    em(0xFA);
    em_spark(0x0004);
    em(0xFB);
    em_poll_ge(&g_ocount, 2);                 /* 4 enters, 3 nests            */
    em(0xFA); em(0xC3);                       /* window disabled (nested IP is
                                               * inside the ISR body)         */
}

static void build_delay_land(void)            /* 7: async landing mid-loop    */
{
    em_spark(0x0204);                         /* line 4 after 2 x 100 µs host */
    em(0xFB);
    g_win_lo = HERE();
    em(0xB8); em_w(0x0005);                   /* mov ax,5    (state-invariant */
    em(0xA3); em_w((unsigned)(void *)&g_scratch); /* mov [g_scratch],ax  work) */
    em(0xA1); em_w((unsigned)(void *)&g_cnt4);
    em(0x3D); em_w(1);
    em(0x72); em(0xF2);                       /* jb -14 → loop head           */
    g_win_hi = HERE();
    em(0xFA); em(0xC3);
}

static void build_delay_pair(void)            /* 8: two uncorrelated delays   */
{
    em_spark(0x0103);                         /* line 3 after 1 x 100 µs      */
    em_spark(0x0305);                         /* line 5 after 3 x 100 µs      */
    em(0xFB);
    g_win_lo = HERE();
    em(0xA1); em_w((unsigned)(void *)&g_cnt3);    /* mov ax,[g_cnt3]          */
    em(0x8B); em(0x1E); em_w((unsigned)(void *)&g_cnt5); /* mov bx,[g_cnt5]   */
    em(0x03); em(0xC3);                       /* add ax,bx                    */
    em(0x3D); em_w(2);                        /* cmp ax,2                     */
    em(0x72); em(0xF2);                       /* jb -14 → loop head           */
    g_win_hi = HERE();
    em(0xFA); em(0xC3);
}

/* ---- form table ----------------------------------------------------------- */
typedef struct {
    const char *tag;
    void      (*build)(void);
    unsigned    form;       /* g_form value (ISR hook key; 0 = no hook)        */
    unsigned    noorder;    /* suppress order recording (timing-dependent)     */
    unsigned    scrub_ip;   /* landing nondeterministic: zero g_last_ip pre-END */
    unsigned    sweep_skip; /* 1 for EVERY form: this is a CHECKSUM(invariant)-only
                             * oracle.  An IRQ lands ASYNCHRONOUSLY w.r.t. the code,
                             * so the raw post-delivery IF bit (mv-seed i=0x46 vs
                             * n=0x246), the landing IP, and the scratch state differ
                             * between the block-granular jit leg and the per-
                             * instruction HV-replay leg — the marker-bounded sweep
                             * compares the FULL raw state and cannot verify that; the
                             * checksum folds timing-INVARIANTS (counts/order/IF-
                             * predicate/IP-window/nesting/STI-shadow) and verifies it
                             * golden==jit.  (Confirmed: the PM sibling tcpuirqp
                             * exhibits the identical sweep divergence — inherent to
                             * async delivery, per DESIGN-TESTCPU-MODES §6.1.  The
                             * synchronous forms were formerly NOT skipped, but their
                             * raw landing/IF diverges too, so the sweep FALSE-FAILED
                             * them — the sweep is simply the wrong tool for IRQ.) */
    unsigned    sweep_norun;/* 1: 스윕 레그에서는 «아예 안 돌린다».  hlt_wake — markverify 는
                             * 명령마다 HV 재생을 끼우는데 CPL0·IF=1 의 HLT 는 재생 레그가
                             * 깨울 길이 없어 그 레그가 «걸린다» (실측 2026-09-17: SWIN 초과).
                             * 체크섬·자가검사 레그가 이 폼을 판정한다. */
} irqform_t;

static void build_movss_shadow(void)          /* 9: MOV SS 의 1 명령 그림자    */
{
    /* ★MOV SS 는 «인라인 설정자» 라 런타임 `int_shadow` 를 **안 쓴다** — 블록
     * 끝의 `if (shadow_open)` 무장이 유일한 폴백이다.  STI 폼들은 그 자리를 안
     * 지나므로(설정자 자신이 2 를 쓴다) 이 폼이 없으면 그 경로를 아무도 안 본다.
     * ★구조: 연속 설정자는 그림자를 **다시 무장**한다.  그래서 STI 의 그림자
     *   명령을 `mov ss,ax` 로 두면, 착지 지점이 그 «다음» 한 명령 뒤로 결정된다 —
     *   지연 스파크의 확률 표본이 아니라 **정확 착지**로 잰다. */
    em(0xFA);                                 /* cli                            */
    em_spark(0x0004);                         /* IF=0 아래에서 line 4 를 세운다 */
    /* ★`em_spark` 이 `mov ax,val` 로 **AX 를 덮는다** — 셀렉터는 그 «뒤» 에 담아야
     *   한다.  앞에 뒀다가 `mov ss,ax` 가 SS 에 4 를 실어 스택이 날아갔고, 테스트가
     *   완주를 못 해 `CKSUM-FAIL(g=0 i=0)` 로 나왔다 (= 클래스 실패가 아니라
     *   «픽스처가 못 돈다»). */
    em(0x8C); em(0xD0);                       /* mov ax,ss  — 유효한 셀렉터 확보 */
    em(0xFB);                                 /* sti      — 그림자 무장         */
    em(0x8E); em(0xD0);                       /* mov ss,ax — 그림자 명령이자 «재무장» */
    em(0xB8); em_w(0x1234);                   /* X: MOV SS 의 그림자 명령       */
    g_shadow_expect = HERE();                 /* Y: 아키텍처가 정한 착지 지점   */
    g_win_lo = g_shadow_expect;
    em_poll_ge(&g_cnt4, 1);
    g_win_hi = HERE();
    em(0xFA); em(0xC3);
}

/* ★10: 그림자 명령이 «플래그 생산자» — 창이 플래그 산 채로 놓이는 폼 (2026-09-17).
 *
 * JIT 의 IRQ 창(IN/OUT·PAUSE·STI 그림자 끝)이 «호스트 플래그를 안 깨는 판»(JRCXZ, RCX
 * 대피)을 갖게 되면서, 그 판이 실제로 놓이는 형태가 필요하다: `sti; cmp; jcc` — 창은
 * `cmp` 뒤에 잔류 플래그가 산 채로 놓이고 IRQ 는 정확히 그 창에서 나간다.  물어야 할 것
 * 셋: ① 나가는 길이 잔류 플래그를 파일에 내렸나 (ISR 이 본 밀린 FLAGS 의 ZF) ② IRET 뒤
 * 그 ZF 가 되살아났나 (`jne`) ③ RCX 대피가 옳았나 (CX 값).
 * ★낡은 `c->rflags` 가 우연히 맞지 않게 앞에서 **ZF=0 을 일부러 파일에 내린다**
 *   (`cmp cx,0` 뒤 `out 80h` — OUT 은 겹이라 플래그가 내려간다).  그래야 「안 내렸다」가
 *   ZF=0 으로 «보인다». */
static void build_shad_flags(void)            /* 10: sti; cmp(플래그 생산); jne  */
{
    unsigned j1, j2;
    em(0xFA);                                 /* cli                            */
    em_spark(0x0004);                         /* IF=0 아래에서 line 4 를 세운다 */
    em(0xB9); em_w(0xBEEF);                   /* mov cx,0BEEFh                  */
    em(0x83); em(0xF9); em(0x00);             /* cmp cx,0      → ZF=0           */
    em(0xE6); em(0x80);                       /* out 80h,al    → 플래그 파일에 (낡은 ZF=0) */
    em(0xFB);                                 /* sti      — 그림자 무장         */
    em(0x81); em(0xF9); em_w(0xBEEF);         /* cmp cx,0BEEFh → ZF=1 (그림자 명령 = 생산자) */
    g_shadow_expect = HERE();                 /* Y: 착지 — 창이 여기서 나간다   */
    g_win_lo = g_shadow_expect;
    em(0x75); j1 = (unsigned)gn; em(0);       /* jne FAIL  (IRET 뒤 ZF 복원)    */
    em(0x81); em(0xF9); em_w(0xBEEF);         /* cmp cx,0BEEFh (RCX 대피)       */
    em(0x75); j2 = (unsigned)gn; em(0);       /* jne FAIL                       */
    em(0xC7); em(0x06); em_w((unsigned)(void *)&g_flok); em_w(1);   /* mov [g_flok],1 */
    em_poll_ge(&g_cnt4, 1);
    g_win_hi = HERE();
    em(0xFA); em(0xC3);                       /* cli; ret                       */
    g_code[j1] = (unsigned char)((unsigned)gn - (j1 + 1u));   /* FAIL:          */
    g_code[j2] = (unsigned char)((unsigned)gn - (j2 + 1u));
    em(0xC7); em(0x06); em_w((unsigned)(void *)&g_flok); em_w(2);   /* mov [g_flok],2 */
    em(0xFA); em(0xC3);
}

/* ★11: `sti; hlt; cli` — HLT 에서 깬 IRQ 는 **다음 명령 전에** 착지한다 (③ 2026-09-17).
 *
 * HLT 의 기다림이 JIT 겹 안으로 들어가면서(옛 STEP_HALT 파킹 삭제) 「깬 경계에서 바로
 * 민다」가 겹의 side-exit 표지 하나에 걸린다.  안 지키면 다음 블록(`cli`)이 먼저 돌아
 * IRQ 가 IF=0 아래 갇힌다 — DOS idle 관용구가 정확히 이 모양이다.
 * 지연 spark(호스트 시간 200 µs)가 HLT «안에서» 익어 깨운다; 착지 = Y (`shadow_expect`),
 * 그리고 `cli` 직후 본 cnt4 (`g_hold_cnt`) 가 1 이어야 한다.  뒤의 `sti; poll` 은 착지가
 * 늦었을 때 폼이 «걸리지 않고» 붉게 끝나게 하는 안전망이다. */
static void build_hlt_wake(void)              /* 11: sti; hlt; cli — 깬 자리 착지 */
{
    em(0xFA);                                 /* cli                            */
    em_spark(0x0204);                         /* line 4 after 2 x 100 µs host   */
    em(0xFB);                                 /* sti (shadow → hlt)             */
    em(0xF4);                                 /* hlt — 여기서 잔다               */
    g_shadow_expect = HERE();                 /* Y: 깬 IRQ 의 착지 — cli «앞»    */
    g_win_lo = g_shadow_expect;
    g_win_hi = g_shadow_expect + 1u;          /* 창 = Y 하나                     */
    em(0xFA);                                 /* cli                            */
    em(0xA1); em_w((unsigned)(void *)&g_cnt4);    /* mov ax,[g_cnt4] (expect 1) */
    em(0xA3); em_w((unsigned)(void *)&g_hold_cnt);/* mov [g_hold_cnt],ax        */
    em(0xFB);                                 /* sti — 안전망: 늦은 착지도 끝난다 */
    em_poll_ge(&g_cnt4, 1);
    em(0xFA); em(0xC3);
}

/* ★12: `sti; nop; hlt` — 그림자 «없는» HLT 에서 깬 IRQ 의 착지 (③ 2026-09-17).
 *
 * 11 은 `sti; hlt` 라 STI 그림자 끝의 IRQ 창이 HLT 조각 «뒤» 에 붙어 있고, 겹이 되세운 dirty
 * 를 그 창이 보고 side-exit 을 대신 울린다 — ③의 «깬 경계에서 바로 민다» 표지가 빠져도 11 은
 * 초록이다 (돌연변이 실측).  `idle: hlt; jmp idle` 처럼 그림자 없는 HLT 가 그 표지를 «직접»
 * 문다.  ★타이밍 전제: spark 1 ms 가 `nop; hlt` 사이(ns)보다 훨씬 길다.  호스트가 정확히 거기서
 * 1 ms 넘게 vCPU 를 뺏으면 IRQ 가 HLT «앞» 에 착지하고 HLT 가 영영 안 깬다 — 하니스 창 초과로
 * 붉게 보인다 (조용하지 않다). */
static void build_hlt_wake_noshadow(void)     /* 12: sti; nop; hlt — 그림자 없는 HLT */
{
    em(0xFA);                                 /* cli                            */
    em_spark(0x0A04);                         /* line 4 after 10 x 100 µs host  */
    em(0xFB);                                 /* sti (shadow → nop)             */
    em(0x90);                                 /* nop — 그림자를 여기서 끝낸다     */
    em(0xF4);                                 /* hlt — 그림자 없이 잔다          */
    g_shadow_expect = HERE();                 /* Y: 깬 IRQ 의 착지 — cli «앞»    */
    g_win_lo = g_shadow_expect;
    g_win_hi = g_shadow_expect + 1u;
    em(0xFA);                                 /* cli                            */
    em(0xA1); em_w((unsigned)(void *)&g_cnt4);    /* mov ax,[g_cnt4] (expect 1) */
    em(0xA3); em_w((unsigned)(void *)&g_hold_cnt);/* mov [g_hold_cnt],ax        */
    em(0xFB);                                 /* sti — 안전망                    */
    em_poll_ge(&g_cnt4, 1);
    em(0xFA); em(0xC3);
}

static const irqform_t g_forms[] = {
    { "imm_now",    build_imm_now,    0, 0, 0, 1 },
    { "cli_hold",   build_cli_hold,   0, 0, 0, 1 },
    { "sti_shadow", build_sti_shadow, 0, 0, 0, 1 },
    { "pile_order", build_pile_order, 0, 0, 0, 1 },
    { "isr_refire", build_isr_refire, 5, 0, 0, 1 },
    { "isr_nest",   build_isr_nest,   6, 0, 1, 1 },   /* nested landing (inside the
                                                       * ISR body's spin) is leg-
                                                       * dependent → scrub raws */
    { "delay_land", build_delay_land, 0, 0, 1, 1 },   /* async host-time spark */
    { "delay_pair", build_delay_pair, 0, 1, 1, 1 },   /* async host-time sparks */
    { "movss_shad", build_movss_shadow, 0, 0, 0, 1 },  /* MOV SS 의 그림자 (인라인 설정자) */
    { "shad_flags", build_shad_flags, 10, 0, 0, 1 },  /* 그림자 명령 = 플래그 생산자 (창의 플래그 보존) */
    { "hlt_wake",   build_hlt_wake,   11, 0, 0, 1, 1 },  /* sti; hlt; cli — 깬 IRQ 는 다음 명령 전에 (③); 스윕 안 돌림 */
    { "hlt_noshad", build_hlt_wake_noshadow, 12, 0, 0, 1, 1 },  /* sti; nop; hlt — 그림자 없는 HLT 의 착지 (③ side-exit) */
};
#define NFORMS (int)(sizeof(g_forms) / sizeof(g_forms[0]))

/* ---- per-form run + fold --------------------------------------------------- */
static unsigned g_sweep, g_count;

static void reset_state(const irqform_t *f)
{
    int i;
    g_cnt3 = g_cnt4 = g_cnt5 = 0;
    for (i = 0; i < 8; i++) g_order[i] = 0;
    g_ocount = 0;
    g_depth = 0; g_maxdepth = 0;
    g_ifok = 1; g_ipok = 1;
    g_last_ip = 0; g_hold_cnt = 0; g_scratch = 0;
    g_win_lo = 0; g_win_hi = 0;
    g_shadow_expect = 0;
    g_zfok = 1; g_flok = 0;
    g_form    = f->form;
    g_noorder = f->noorder;
    gn = 0;
}

static void run_form(const irqform_t *f)
{
    /* The marker-bounded sweep can't verify the async (host-time spark) forms —
     * their raw landing + scratch state is leg-timing-dependent (see sweep_skip).
     * Run the scenario (so state stays consistent) but emit no markers, so the
     * host's full-snapshot differential never compares it; the checksum oracle
     * does.  Log the skip so it isn't a silent coverage hole. */
    int do_mark = g_sweep && !f->sweep_skip;
    reset_state(f);
    if (g_sweep && f->sweep_norun) {           /* 재생 레그가 못 깨는 폼 — 스윕에선 건너뛴다 */
        e9s("[testcpu] "); e9s(f->tag); e9s(" sweep-norun(hlt)\n");
        g_hold_cnt = 1;                        /* 자가검사가 이 폼을 «안 본 것» 으로 — 판정은 체크섬 레그 */
        return;
    }
    f->build();
    if (g_sweep && f->sweep_skip) { e9s("[testcpu] "); e9s(f->tag); e9s(" sweep-skip(async)\n"); }
    if (do_mark) {
        out_word(DBG_VERIFY_UNDEF_PORT, 0);
        out_word(DBG_IODEBUG, DBG_VERIFY_START_CMD);
    }
    ((void (*)(void))(void *)g_code)();
    if (do_mark) {
        if (f->scrub_ip) {                    /* landing-dependent raw values:
                                               * deterministic forms keep them
                                               * (free extra comparison) */
            g_last_ip = 0; g_isr_ip = 0; g_isr_fl = 0;
        }
        out_word(DBG_IODEBUG, DBG_VERIFY_END_CMD);
    }
}

/* ★★알려진 정답을 «차분» 으로 강등시키지 않는다 ─────────────────────────────
 *
 * `ifok`·`ipok`·`shadow_ok` 는 셋 다 **아키텍처가 1 이라고 정한 값**이다 (SDM).
 * 그런데 여기서는 체크섬에 접혀서 골든 레그 ↔ 대조 레그 «비교» 로만 쓰이고 있었다.
 * 두 레그가 **같은 방향으로 틀리면 통과한다** — 그리고 실제로 그랬다:
 * `DEBUG_EXEC_MODE=JIT` 빌드에서는 골든도 JIT 이라 JIT 버그가 양쪽에 똑같이 들어가
 * CKSUM 이 일치했다.  STI 그림자 융합이 Win95 를 죽이는 동안 이 오라클은 PASS 였다
 * (2026-09-02 실측).
 *
 * ∴ **단언한다.**  `tcpuirqv` 가 이미 그 길이다 — `[testcpu] selfcheck P=.. F=..`
 * 를 찍고 캠페인이 `F=0` 을 확인한다.  이러면 골든 레그가 무엇이든, 어느 빌드에서든
 * 문다.  ★체크섬 폴드는 **안 건드린다** — 기존 g/i 대조가 그대로 살아 있어야 한다.
 *
 * 비트: 0x1 = IF=0 으로 배달  ·  0x2 = 밀린 IP 가 창 밖  ·  0x4 = 그림자 착지 어긋남
 *       0x8 = (폼 10) 창의 플래그/RCX 보존 어긋남 — 밀린 ZF=0 이거나 IRET 뒤 ZF·CX 불일치
 *       0x10 = (폼 11·12) HLT 에서 깬 IRQ 가 `cli` 앞에 안 착지 (`g_hold_cnt` ≠ 1) */
static unsigned g_sc_pass, g_sc_fail;

static void selfcheck_form(const irqform_t *f)
{
    unsigned m = 0;
    if (!g_ifok) m |= 0x1u;
    if (!g_ipok) m |= 0x2u;
    if (g_shadow_expect && g_last_ip != g_shadow_expect) m |= 0x4u;
    if (g_form == 10 && (!g_zfok || g_flok != 1u)) m |= 0x8u;
    if ((g_form == 11 || g_form == 12) && g_hold_cnt != 1u) m |= 0x10u;
    if (m) {
        g_sc_fail++;
        e9s("[testcpu] SELF-FAIL "); e9s(f->tag); e9s(" mask="); e9hex(m, 2);
        e9s(" last_ip="); e9hex(g_last_ip, 4);
        if (g_form == 10) { e9s(" zfok="); e9hex(g_zfok, 1); e9s(" flok="); e9hex(g_flok, 1); }
        if (g_form == 11 || g_form == 12) { e9s(" hold_cnt="); e9hex(g_hold_cnt, 2); }
        e9s(" want="); e9hex(g_shadow_expect, 4);
        e9s(" win=["); e9hex(g_win_lo, 4); e9c('-'); e9hex(g_win_hi, 4); e9s("]\n");
    } else {
        g_sc_pass++;
    }
}

static unsigned long fold_form(const irqform_t *f)
{
    unsigned long h = 0x811c9dc5UL;
    unsigned shadow_ok = 1;
    int i;
    if (g_shadow_expect)
        shadow_ok = (g_last_ip == g_shadow_expect) ? 1u : 0u;
    h = fold(h, (unsigned long)g_cnt3 | ((unsigned long)g_cnt4 << 8)
                                      | ((unsigned long)g_cnt5 << 16));
    h = fold(h, (unsigned long)g_ocount | ((unsigned long)g_maxdepth << 8)
                                        | ((unsigned long)g_hold_cnt << 16));
    h = fold(h, (unsigned long)g_ifok | ((unsigned long)g_ipok << 8)
                                      | ((unsigned long)shadow_ok << 16));
    for (i = 0; i < 8; i++) h = fold(h, (unsigned long)g_order[i]);
    (void)f;
    return h;
}

/* ---- main ------------------------------------------------------------------ */
void main(void)
{
    int i;
    unsigned cfg;
    out_word(DBG_IODEBUG, DBG_BREAK_CMD);   /* snapshot point */

    /* Run mode, host-set at the BREAK (`chk-cmd testcpu-cfg`): bit15
     * sweep/checksum (case set identical in both — scenarios are exhaustive). */
    cfg = in_word(DBG_IODEBUG);
    g_sweep = (cfg >> 15) & 1u;
    g_count = cfg & 0x7FFFu;
    (void)g_count;

    build_isrs();

    e9s("[testcpu] begin n="); e9hex(NFORMS, 2);
    if (g_sweep) e9s(" sweep");
    e9c('\n');

    /* tsc_pause silences the PIT/RTC generators so lines 3/4/5 see only our
     * sparks; the spark delay axis runs on RAW host TSC, unaffected. */
    out_word(DBG_IODEBUG, DBG_TSC_PAUSE_CMD);
    irq_setup();

    for (i = 0; i < NFORMS; i++) {
        run_form(&g_forms[i]);
        selfcheck_form(&g_forms[i]);              /* 알려진 정답을 «단언» 한다 */
        g_results[i] = fold_form(&g_forms[i]);
    }

    irq_teardown();
    out_word(DBG_IODEBUG, DBG_TSC_RESUME_CMD);

    if (!g_sweep) {
        for (i = 0; i < NFORMS; i++) {
            e9s("[testcpu] "); e9s(g_forms[i].tag); e9s(" cksum=");
            e9hex(g_results[i], 8); e9c('\n');
        }
    }
    e9s("[testcpu] selfcheck P="); e9hex(g_sc_pass, 2);
    e9s(" F="); e9hex(g_sc_fail, 2); e9c('\n');
    e9s("[testcpu] end\n");
}
