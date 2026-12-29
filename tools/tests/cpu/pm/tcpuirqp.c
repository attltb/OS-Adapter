/*
 * tools/tests/cpu/pm/tcpuirqp.c   (COM: TCPUIRQP.COM — 8.3-constrained name)
 *
 * IRQ-DELIVERY scenario oracle — PROTECTED-MODE arm (per-mode split of the
 * CLS_IRQ family, DESIGN-TESTCPU-MODES §6.1/§7.3).  The real-mode sibling
 * (boundary/tcpuirq.c) verifies IVT vectoring; this one verifies the SAME
 * asynchronous-interrupt machinery delivered through a PM IDT interrupt gate to
 * a ring-0 handler: eligibility (IF gate, STI shadow), the pushed CS:IP:FLAGS
 * frame, PIC priority over piled-up lines, EOI/nesting, and IRET resumption —
 * i.e. the jit's `jit_deliver_intr_pm` path, distinct from the real-mode
 * `jit_deliver_irq` path the real COM exercises.
 *
 * SCOPE (v1): CPL0 same-ring delivery.  A same-privilege 16-bit interrupt gate
 * pushes FLAGS/CS/IP (no SS:SP switch) and does NOT reload DS — so the ISR frame
 * layout and stub are byte-identical to the real-mode COM, and the scenario
 * builders / isr_body / fold are REUSED verbatim.  Only the vectoring scaffold
 * changes: a real->PM16 entry stub + IDT interrupt gates (type 0x8E) instead of
 * the IVT.  (CPL3 inter-ring delivery — the TSS SS0:ESP0 stack switch + SS:ESP
 * push — is the next axis; it needs a ring-3 drop and is deferred.)
 *
 * WHY PM CAN USE THE DIFFERENTIAL (unlike V86): KVM delivers PM IRQs faithfully,
 * so the checksum (HV-golden vs jit) and marker-bounded sweep both apply — the
 * timing-INVARIANT fold (counts/order/IF-predicate/IP-window/nesting/STI-shadow)
 * is what makes the block-boundary landing latitude a non-issue (§6.1).  Genuine
 * host-time (k×100µs) async forms are sweep-skipped (raw landing is leg-timing-
 * dependent) but still checksummed on invariants.  V86 delivery, which has no
 * faithful HV golden (KVM #GPs on V86 async injection), is a separate COM.
 *
 * ISR = raw stub (SMC bytes): push es;pusha;mov bp,sp; capture [bp+18]=IP /
 * [bp+22]=FLAGS + line into globals; near-call the C body; popa;pop es;iret.
 * A PM same-ring interrupt gate preserves DS (= our data16 selector), so near
 * data access in the body works exactly as in real mode.
 *
 * Uses IRQ lines 3/4/5 (master PIC, vectors 0x0B-0x0D): idle under
 * DBG_TSC_PAUSE, unmasked in the IMR for the suite and restored after.
 */
#include "testcpu_common.h"   /* e9 logging, fold, out/in helpers, sti/cli_int */

extern unsigned short read_cs(void);
#pragma aux read_cs = "mov ax, cs" value [ax] modify exact [ax];
extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];

#define PIC1_CMD  0x20
#define PIC1_IMR  0x21
#define PIC_EOI   0x20
#define IRQ_BASE_VEC 0x08              /* master PIC ICW2 (BIOS standard) */

#define SEL_CODE0 0x08
#define SEL_DATA0 0x10
#define NIDT      0x48

/* ---- descriptor tables -------------------------------------------------- */
static unsigned char  g_gdt[8 * 8];
static unsigned char  g_idt[NIDT * 8];
static unsigned char  g_gdtr[6];
static unsigned char  g_idtr[6];
static unsigned char  g_idtr_real[6];
static unsigned long  g_linbase;
static unsigned short g_comseg;

static void w16(unsigned char *p, unsigned v) { p[0]=(unsigned char)(v&0xFF); p[1]=(unsigned char)(v>>8); }
static void w32(unsigned char *p, unsigned long v)
{ p[0]=(unsigned char)v; p[1]=(unsigned char)(v>>8); p[2]=(unsigned char)(v>>16); p[3]=(unsigned char)(v>>24); }
static void set_desc(unsigned char *d, unsigned long base, unsigned long limit,
                     unsigned char access, unsigned char flags)
{
    d[0]=(unsigned char)(limit&0xFF);        d[1]=(unsigned char)((limit>>8)&0xFF);
    d[2]=(unsigned char)(base&0xFF);         d[3]=(unsigned char)((base>>8)&0xFF);
    d[4]=(unsigned char)((base>>16)&0xFF);   d[5]=access;
    d[6]=(unsigned char)((flags&0xF0)|((limit>>16)&0x0F));
    d[7]=(unsigned char)((base>>24)&0xFF);
}
static void set_gate(unsigned char *g, unsigned short off, unsigned short sel, unsigned char type)
{
    g[0]=(unsigned char)(off&0xFF);  g[1]=(unsigned char)(off>>8);
    g[2]=(unsigned char)(sel&0xFF);  g[3]=(unsigned char)(sel>>8);
    g[4]=0; g[5]=type; g[6]=0; g[7]=0;
}
static void put_pseudo(unsigned char *p, unsigned long limit, unsigned long linbase)
{ p[0]=(unsigned char)(limit&0xFF); p[1]=(unsigned char)(limit>>8); w32(&p[2], linbase); }

/* ---- ISR-visible state (all volatile: written by the ISR body) ---------- */
static volatile unsigned g_isr_line, g_isr_ip, g_isr_fl;
static volatile unsigned g_cnt3, g_cnt4, g_cnt5;
static volatile unsigned g_order[8];
static volatile unsigned g_ocount;
static volatile unsigned g_depth, g_maxdepth;
static volatile unsigned g_ifok;       /* every pushed FLAGS had IF=1 */
static volatile unsigned g_ipok;       /* every pushed IP inside the window */
static volatile unsigned g_last_ip;
static unsigned g_win_lo, g_win_hi;
static volatile unsigned g_form;
static volatile unsigned g_noorder;
static volatile unsigned g_hold_cnt;
static volatile unsigned g_scratch;
static volatile unsigned g_spurious;   /* any unexpected vector 0..31 fired (must be 0) */
static unsigned g_shadow_expect;
static unsigned long g_results[16];
static unsigned g_sweep, g_count;

/* ---- ISR body (plain C, near data) — REUSED verbatim from the real COM --- */
static void isr_body(void)
{
    unsigned line = g_isr_line, ip = g_isr_ip, fl = g_isr_fl;   /* copy FIRST */

    g_depth++;
    if (g_depth > g_maxdepth) g_maxdepth = g_depth;
    if (!g_noorder && g_ocount < 8) { g_order[g_ocount] = line; g_ocount++; }
    if (line == 3)      g_cnt3++;
    else if (line == 4) g_cnt4++;
    else                g_cnt5++;
    if (!(fl & 0x0200u)) g_ifok = 0;
    g_last_ip = ip;
    if (g_win_hi && !(ip >= g_win_lo && ip < g_win_hi)) g_ipok = 0;

    if (g_form == 5 && line == 4 && g_cnt4 == 1)
        out_word(DBG_SPARK_PORT, 0x0004);              /* isr_refire */

    if (g_form == 6 && line == 4) {                    /* isr_nest */
        volatile unsigned spin = 0;
        out_word(DBG_SPARK_PORT, 0x0003);
        sti_int();
        while (g_cnt3 == 0 && ++spin < 30000u) ;
        cli_int();
    }

    out_byte(PIC1_CMD, PIC_EOI);
    g_depth--;
}

/* ---- raw ISR stubs (one per line 3/4/5) --------------------------------- *
 * Frame from a PM same-ring 16-bit interrupt gate is FLAGS/CS/IP (no SS:SP),
 * identical to a real-mode INT — so the stub is byte-identical to the real COM.
 * [bp+18]=IP, [bp+20]=CS, [bp+22]=FLAGS after push es;pusha;mov bp,sp. */
static unsigned char  g_ibuf[96];
static unsigned short g_isr_off[3];
static void w16b(unsigned char *p, unsigned v) { p[0]=(unsigned char)(v&0xFF); p[1]=(unsigned char)(v>>8); }

static void build_isrs(void)
{
    int n = 0, k;
    unsigned body = (unsigned)(void *)isr_body;
    for (k = 0; k < 3; k++) {
        g_isr_off[k] = (unsigned short)((unsigned)(void *)g_ibuf + n);
        g_ibuf[n++] = 0x06;                                   /* push es */
        g_ibuf[n++] = 0x60;                                   /* pusha */
        g_ibuf[n++] = 0x8B; g_ibuf[n++] = 0xEC;               /* mov bp,sp */
        g_ibuf[n++] = 0x8B; g_ibuf[n++] = 0x46; g_ibuf[n++] = 0x12; /* mov ax,[bp+18] */
        g_ibuf[n++] = 0xA3; w16b(&g_ibuf[n], (unsigned)(void *)&g_isr_ip); n += 2;
        g_ibuf[n++] = 0x8B; g_ibuf[n++] = 0x46; g_ibuf[n++] = 0x16; /* mov ax,[bp+22] */
        g_ibuf[n++] = 0xA3; w16b(&g_ibuf[n], (unsigned)(void *)&g_isr_fl); n += 2;
        g_ibuf[n++] = 0xC7; g_ibuf[n++] = 0x06;               /* mov word [g_isr_line],K */
        w16b(&g_ibuf[n], (unsigned)(void *)&g_isr_line); n += 2;
        w16b(&g_ibuf[n], (unsigned)(3 + k)); n += 2;
        {
            int rel = (int)body - (int)((unsigned)(void *)g_ibuf + n + 3);
            g_ibuf[n++] = 0xE8; w16b(&g_ibuf[n], (unsigned)rel); n += 2;   /* call rel16 */
        }
        g_ibuf[n++] = 0x61;                                   /* popa */
        g_ibuf[n++] = 0x07;                                   /* pop es */
        g_ibuf[n++] = 0xCF;                                   /* iret */
    }
}

/* Default handler for every other vector: record the vector into g_spurious
 * (folded, must stay 0) and iret.  A correct suite never triggers it. */
static unsigned char  g_spbuf[24];
static unsigned short g_sp_off;
static void build_spurious(void)
{
    int n = 0;
    g_sp_off = (unsigned short)((unsigned)(void *)g_spbuf);
    g_spbuf[n++]=0x50;                                        /* push ax */
    g_spbuf[n++]=0xB8; w16b(&g_spbuf[n], 1u); n+=2;           /* mov ax,1 */
    g_spbuf[n++]=0xA3; w16b(&g_spbuf[n], (unsigned)(void *)&g_spurious); n+=2; /* mov [g_spurious],ax */
    g_spbuf[n++]=0x58;                                        /* pop ax */
    g_spbuf[n++]=0xCF;                                        /* iret */
}

/* ---- scenario snippet builder (SMC) — REUSED from the real COM ----------- */
static unsigned char g_code[4096u + 128u];   /* ★4 KB 넘게 — `sti_pgend` 가 그림자 명령을 페이지 경계에 걸친다 */
static int gn;
static void em(unsigned char b)  { g_code[gn++] = b; }
static void em_w(unsigned w)     { em((unsigned char)(w & 0xFF)); em((unsigned char)(w >> 8)); }
static void em_spark(unsigned val) { em(0xBA); em_w(DBG_SPARK_PORT); em(0xB8); em_w(val); em(0xEF); }
static void em_poll_ge(volatile unsigned *var, unsigned k)
{
    em(0xA1); em_w((unsigned)(void *)var);                    /* mov ax,[var] */
    em(0x3D); em_w(k);                                        /* cmp ax,k */
    em(0x72); em(0xF8);                                       /* jb -8 */
}
#define HERE() ((unsigned)(void *)g_code + (unsigned)gn)

static void build_imm_now(void)               /* 1: IF=1, spark now, consume */
{
    em(0xFB); em_spark(0x0004);
    g_win_lo = HERE(); em_poll_ge(&g_cnt4, 1); g_win_hi = HERE();
    em(0xFA); em(0xC3);
}
static void build_cli_hold(void)              /* 2: held under CLI, then STI */
{
    int i;
    em(0xFA); em_spark(0x0004);
    for (i = 0; i < 8; i++) em(0x90);
    em(0xA1); em_w((unsigned)(void *)&g_cnt4);
    em(0xA3); em_w((unsigned)(void *)&g_hold_cnt);
    em(0xFB);
    g_win_lo = HERE() + 3;                    /* lands after the first poll insn (mov=3B) */
    em_poll_ge(&g_cnt4, 1); g_win_hi = HERE();
    em(0xFA); em(0xC3);
}
static void build_sti_shadow(void)            /* 3: exact one-insn shadow */
{
    em(0xFA); em_spark(0x0004);
    em(0xFB);                                 /* sti — shadow protects next */
    em(0xB8); em_w(0x1234);                   /* X: mov ax,0x1234 (shadowed) */
    g_shadow_expect = HERE(); g_win_lo = g_shadow_expect;
    em_poll_ge(&g_cnt4, 1); g_win_hi = HERE();
    em(0xFA); em(0xC3);
}
/* ★9: MOV SS 의 1 명령 그림자 (tcpuirq 폼 9 를 PM16 으로) — `sti` 의 그림자 명령을 `mov ss,ax` 로 두면 그림자가
 *   «재무장» 돼 착지가 그 다음 한 명령 뒤로 정해진다.  PM 에서 SS 적재는 기술자 적재다. */
static void build_movss_shadow(void)
{
    em(0xFA); em_spark(0x0004);               /* ★em_spark 이 AX 를 덮는다 — 셀렉터는 그 뒤에 */
    em(0x8C); em(0xD0);                       /* mov ax,ss */
    em(0xFB);                                 /* sti — 그림자 무장 */
    em(0x8E); em(0xD0);                       /* mov ss,ax — 그림자 명령이자 재무장 */
    em(0xB8); em_w(0x1234);                   /* X: MOV SS 의 그림자 명령 */
    g_shadow_expect = HERE(); g_win_lo = g_shadow_expect;
    em_poll_ge(&g_cnt4, 1); g_win_hi = HERE();
    em(0xFA); em(0xC3);
}
/* ★10: 그림자 설정 명령이 «블록 끝» — 그림자 명령(`mov ax,imm` 3 B)을 선형 4 KB 경계에 걸쳐 놓는다.  번역기는 걸친
 *   명령 앞에서 블록을 끊으므로 `sti` 가 반드시 블록의 마지막이 되고, 그림자는 블록 경계를 넘는다 (§shadow-entry).
 *   착지는 그대로 «그림자 명령 뒤» 다.  시작에서 `jmp near` 로 그 자리로 뛴다. */
static void build_sti_pgend(void)
{
    unsigned long lin0 = g_linbase + (unsigned)(void *)g_code;
    unsigned s = (unsigned)((0xFFEul - ((lin0 + 3ul + 9ul) & 0xFFFul)) & 0xFFFul) + 3u;   /* mov 의 선형 하위 12 = FFE */
    em(0xE9); em_w(s - 3u);                   /* jmp near → g_code+s */
    while ((unsigned)gn < s) em(0xCC);        /* 안 도는 자리 */
    em(0xFA); em_spark(0x0004);               /* 7 B */
    em(0xFB);                                 /* sti — 블록의 마지막 */
    em(0xB8); em_w(0x1234);                   /* X: 그림자 명령 — 페이지를 걸친다 */
    g_shadow_expect = HERE(); g_win_lo = g_shadow_expect;
    em_poll_ge(&g_cnt4, 1); g_win_hi = HERE();
    em(0xFA); em(0xC3);
}
static void build_pile_order(void)            /* 4: pile under CLI → priority */
{
    em(0xFA);
    em_spark(0x0005); em_spark(0x0003); em_spark(0x0004);   /* reverse priority */
    em(0xFB);
    g_win_lo = HERE();                        /* head-inclusive (block-boundary landings valid) */
    em_poll_ge(&g_ocount, 3); g_win_hi = HERE();
    em(0xFA); em(0xC3);                       /* expected order: 3,4,5 */
}
static void build_isr_refire(void)            /* 5: re-spark inside the ISR */
{
    em(0xFA); em_spark(0x0004); em(0xFB);
    g_win_lo = HERE();
    em_poll_ge(&g_cnt4, 2); g_win_hi = HERE();
    em(0xFA); em(0xC3);
}
static void build_isr_nest(void)              /* 6: higher-prio nests in ISR */
{
    em(0xFA); em_spark(0x0004); em(0xFB);
    em_poll_ge(&g_ocount, 2);
    em(0xFA); em(0xC3);                        /* window disabled (nested IP in ISR body) */
}
static void build_delay_land(void)            /* 7: async landing mid-loop */
{
    em_spark(0x0204); em(0xFB);
    g_win_lo = HERE();
    em(0xB8); em_w(0x0005);
    em(0xA3); em_w((unsigned)(void *)&g_scratch);
    em(0xA1); em_w((unsigned)(void *)&g_cnt4);
    em(0x3D); em_w(1);
    em(0x72); em(0xF2);
    g_win_hi = HERE();
    em(0xFA); em(0xC3);
}
static void build_delay_pair(void)            /* 8: two uncorrelated delays */
{
    em_spark(0x0103); em_spark(0x0305); em(0xFB);
    g_win_lo = HERE();
    em(0xA1); em_w((unsigned)(void *)&g_cnt3);
    em(0x8B); em(0x1E); em_w((unsigned)(void *)&g_cnt5);
    em(0x03); em(0xC3);
    em(0x3D); em_w(2);
    em(0x72); em(0xF2);
    g_win_hi = HERE();
    em(0xFA); em(0xC3);
}

/* ---- form table --------------------------------------------------------- */
/* sweep_skip is 1 for EVERY form: this is a CHECKSUM(invariant)-only oracle.  The
 * marker-bounded sweep does a full raw-state jit-vs-HV diff, which CANNOT verify
 * IRQ delivery — an IRQ lands asynchronously w.r.t. the code, so the raw landing IP,
 * the post-delivery IF bit, and scratch regs differ between the block-granular jit
 * leg and the per-instruction HV-replay leg (empirically: mv-seed IF i=0x46 vs
 * n=0x246, off=116/rdx).  The invariant fold (counts/order/IF-predicate/IP-window/
 * nesting/STI-shadow) tolerates that latitude and IS verified by the checksum
 * (golden==jit).  The real-mode sibling boundary/tcpuirq.c exhibits the identical
 * sweep divergence — this is inherent to async delivery, not a form bug (§6.1). */
typedef struct {
    const char *tag; void (*build)(void);
    unsigned form, noorder, scrub_ip, sweep_skip;
} irqform_t;
static const irqform_t g_forms[] = {
    { "imm_now",    build_imm_now,    0, 0, 0, 1 },
    { "cli_hold",   build_cli_hold,   0, 0, 0, 1 },
    { "sti_shadow", build_sti_shadow, 0, 0, 0, 1 },
    { "pile_order", build_pile_order, 0, 0, 0, 1 },
    { "isr_refire", build_isr_refire, 5, 0, 0, 1 },
    { "isr_nest",   build_isr_nest,   6, 0, 1, 1 },
    { "delay_land", build_delay_land, 0, 0, 1, 1 },
    { "delay_pair", build_delay_pair, 0, 1, 1, 1 },
    { "movss_shadow", build_movss_shadow, 0, 0, 0, 1 },
    { "sti_pgend",  build_sti_pgend,  0, 0, 0, 1 },
};
#define NFORMS (int)(sizeof(g_forms) / sizeof(g_forms[0]))

static void reset_state(const irqform_t *f)
{
    int i;
    g_cnt3 = g_cnt4 = g_cnt5 = 0;
    for (i = 0; i < 8; i++) g_order[i] = 0;
    g_ocount = 0; g_depth = 0; g_maxdepth = 0;
    g_ifok = 1; g_ipok = 1;
    g_last_ip = 0; g_hold_cnt = 0; g_scratch = 0;
    g_win_lo = 0; g_win_hi = 0; g_shadow_expect = 0;
    g_form = f->form; g_noorder = f->noorder;
    gn = 0;
}
static void run_form(const irqform_t *f)
{
    int do_mark = g_sweep && !f->sweep_skip;
    reset_state(f);
    f->build();
    if (g_sweep && f->sweep_skip) { e9s("[testcpu] "); e9s(f->tag); e9s(" sweep-skip(async)\n"); }
    if (do_mark) { out_word(DBG_VERIFY_UNDEF_PORT, 0); out_word(DBG_IODEBUG, DBG_VERIFY_START_CMD); }
    ((void (*)(void))(void *)g_code)();
    if (do_mark) {
        if (f->scrub_ip) { g_last_ip = 0; g_isr_ip = 0; g_isr_fl = 0; }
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
 * 비트: 0x1 = IF=0 으로 배달  ·  0x2 = 밀린 IP 가 창 밖  ·  0x4 = 그림자 착지 어긋남 */
static unsigned g_sc_pass, g_sc_fail;

static void selfcheck_form(const irqform_t *f)
{
    unsigned m = 0;
    if (!g_ifok) m |= 0x1u;
    if (!g_ipok) m |= 0x2u;
    if (g_shadow_expect && g_last_ip != g_shadow_expect) m |= 0x4u;
    if (m) {
        g_sc_fail++;
        e9s("[testcpu] SELF-FAIL "); e9s(f->tag); e9s(" mask="); e9hex(m, 2);
        e9s(" last_ip="); e9hex(g_last_ip, 4);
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
    if (g_shadow_expect) shadow_ok = (g_last_ip == g_shadow_expect) ? 1u : 0u;
    h = fold(h, (unsigned long)g_cnt3 | ((unsigned long)g_cnt4 << 8) | ((unsigned long)g_cnt5 << 16));
    h = fold(h, (unsigned long)g_ocount | ((unsigned long)g_maxdepth << 8) | ((unsigned long)g_hold_cnt << 16));
    h = fold(h, (unsigned long)g_ifok | ((unsigned long)g_ipok << 8) | ((unsigned long)shadow_ok << 16));
    h = fold(h, (unsigned long)g_spurious);
    for (i = 0; i < 8; i++) h = fold(h, (unsigned long)g_order[i]);
    (void)f;
    return h;
}

/* ---- run_suite: called from the PM stub, runs the forms in PM16 CPL0 ----- */
void run_suite(void)
{
    int i;
    for (i = 0; i < NFORMS; i++) {
        run_form(&g_forms[i]);
        selfcheck_form(&g_forms[i]);              /* 알려진 정답을 «단언» 한다 */
        g_results[i] = fold_form(&g_forms[i]);
    }
}

/* ---- PM-entry SMC stub: real -> PM16 -> run_suite() -> real -------------- */
static const unsigned char g_stub_tmpl[] = {
    0xFA,                               /*  0: cli */
    0x0F, 0x01, 0x16, 0x11, 0x11,       /*  1: lgdt [g_gdtr]    patch @4 */
    0x0F, 0x01, 0x1E, 0x22, 0x22,       /*  6: lidt [g_idtr]    patch @9 */
    0x0F, 0x20, 0xC0, 0x0C, 0x01, 0x0F, 0x22, 0xC0, /* 11: cr0 |= PE */
    0xEA, 0x33, 0x33, 0x08, 0x00,       /* 19: jmp 0x08:pm_entry  off @20 */
    0xB8, 0x10, 0x00,                   /* 24: mov ax,0x10 */
    0x8E, 0xD8, 0x8E, 0xC0, 0x8E, 0xD0, /* 27: mov ds/es/ss,ax */
    0xB8, 0x55, 0x55,                   /* 33: mov ax,&run_suite  patch @34 */
    0xFF, 0xD0,                         /* 36: call ax */
    0x0F, 0x20, 0xC0, 0x24, 0xFE, 0x0F, 0x22, 0xC0, /* 38: cr0 &= ~PE */
    0xEA, 0x66, 0x66, 0x77, 0x77,       /* 46: jmp seg:real  off@47 seg@49 */
    0x8C, 0xC8,                         /* 51: mov ax,cs */
    0x8E, 0xD8, 0x8E, 0xC0, 0x8E, 0xD0, /* 53: mov ds/es/ss,ax */
    0x0F, 0x01, 0x1E, 0x88, 0x88,       /* 59: lidt [g_idtr_real] patch @62 */
    0xC3,                               /* 64: ret (IF still 0; main sti's) */
};
static unsigned char g_stub[96];

static void build_tables(void)
{
    int i;
    g_comseg  = read_cs();
    g_linbase = ((unsigned long)g_comseg) << 4;
    for (i = 0; i < (int)sizeof(g_gdt); i++) g_gdt[i] = 0;
    set_desc(&g_gdt[SEL_CODE0], g_linbase, 0xFFFFul, 0x9A, 0x00);   /* code16 CPL0 */
    set_desc(&g_gdt[SEL_DATA0], g_linbase, 0xFFFFul, 0x92, 0x00);   /* data16 CPL0 */
    put_pseudo(g_gdtr, sizeof(g_gdt) - 1, g_linbase + (unsigned)(void *)g_gdt);
    put_pseudo(g_idtr, sizeof(g_idt) - 1, g_linbase + (unsigned)(void *)g_idt);
    put_pseudo(g_idtr_real, 0x3FFul, 0ul);
}
static void build_idt(void)
{
    int i;
    for (i = 0; i < (int)sizeof(g_idt); i++) g_idt[i] = 0;
    /* type 0x86 = 16-bit interrupt gate (present, DPL0): pushes a 16-bit
     * FLAGS/CS/IP frame and clears IF — matches the 16-bit ISR stubs.  (NOT 0x8E,
     * the 32-bit gate tcpuv86p uses for its dword V86 frame.) */
    for (i = 0; i < NIDT; i++)                                   /* default: spurious catch */
        set_gate(&g_idt[i*8], g_sp_off, SEL_CODE0, 0x86);
    for (i = 0; i < 3; i++)                                      /* lines 3/4/5 → vec 0x0B..0x0D */
        set_gate(&g_idt[(IRQ_BASE_VEC + 3 + i)*8], g_isr_off[i], SEL_CODE0, 0x86);
}
static void build_stub(void)
{
    int i;
    unsigned base = (unsigned)(void *)g_stub;
    for (i = 0; i < (int)sizeof(g_stub_tmpl); i++) g_stub[i] = g_stub_tmpl[i];
    w16(&g_stub[4],  (unsigned)(void *)g_gdtr);
    w16(&g_stub[9],  (unsigned)(void *)g_idtr);
    w16(&g_stub[20], base + 24);
    w16(&g_stub[34], (unsigned)(void *)run_suite);
    w16(&g_stub[47], base + 51);
    w16(&g_stub[49], read_cs());
    w16(&g_stub[62], (unsigned)(void *)g_idtr_real);
}

/* ---- main --------------------------------------------------------------- */
extern void run_suite(void);
#define PIC2_IMR 0xA1
static unsigned char g_imr_save;

void main(void)
{
    int i;
    unsigned cfg;
    cli_int();
    g_imr_save = in_byte(PIC1_IMR);
    out_byte(PIC1_IMR, (unsigned char)(g_imr_save & ~0x38u));   /* unmask master 3/4/5 */
    out_byte(PIC2_IMR, 0xFF);                                   /* slave fully masked */

    out_word(DBG_IODEBUG, DBG_BREAK_CMD);
    out_word(DBG_IODEBUG, DBG_TSC_PAUSE_CMD);
    cfg = in_word(DBG_IODEBUG);
    g_sweep = (cfg >> 15) & 1u;
    g_count = cfg & 0x7FFFu;
    (void)g_count;

    build_isrs();
    build_spurious();
    build_tables();
    build_idt();
    build_stub();

    e9s("[testcpu] begin n="); e9hex(NFORMS, 2);
    if (g_sweep) e9s(" sweep");
    e9c('\n');

    ((void (*)(void))(void *)g_stub)();          /* enter PM, run the suite, return */

    out_word(DBG_IODEBUG, DBG_TSC_RESUME_CMD);
    out_byte(PIC1_IMR, g_imr_save);
    sti_int();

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
