/*
 * tools/tests/tcpuspan.c
 *
 * Page-SPAN far-pointer load exerciser — the CLS_SPAN arm of the TESTCPU oracle.
 * Verifies ih do_lxs' split memory read when the far pointer STRADDLES a 4 KB
 * page boundary (jit lin_read_split per-byte path; §2.6 "페이지-스팬 far
 * 포인터 로드", commit 5923b9a; SR @3ef:139b, les @29d6:f2ca).
 *
 * Two teeth, both with the HV as oracle (no static golden):
 *   (1) FAULT placement — the straddle reaches into a NOT-PRESENT page; the #PF
 *       must report CR2 = the first byte IN THE BAD PAGE, not the access start.
 *   (2) BYTE routing — the two straddled pages map to NON-ADJACENT physical
 *       frames (the test page is remapped to a separate "alt" frame), so a
 *       contiguous-physical read (the bug lin_read_split prevents) yields a
 *       different selector/offset than the per-page-translated read.  Identity
 *       mapping would make split-vs-contiguous indistinguishable.
 *
 * Stack-frame straddles (PUSHA/far-CALL push into a bad page) are NOT here: this
 * is CPL0->CPL0 with no stack switch, so a #PF while SP sits at the bad page
 * double-faults on the handler's own frame push.  Those need a TSS-switch
 * harness (pmi-style) — deferred.
 *
 * Built on tcpupf.c's machinery: PM16 + the guest's own paging (PD + identity
 * PT over the low 4 MB) + the 6b #PF capture handler (vec/err/CR2).
 */
#include "testcpu_common.h"

extern unsigned short read_cs(void);
#pragma aux read_cs = "mov ax, cs" value [ax] modify exact [ax];

/* ---- descriptor tables ------------------------------------------------- */
#define SEL_CODE16 0x08
#define SEL_DATA16 0x10
static unsigned char  g_gdt[8 * 4];
static unsigned char  g_idt[8 * 32];
static unsigned char  g_gdtr[6];
static unsigned char  g_idtr[6];
static unsigned long  g_linbase;

/* ---- page tables + the straddle window (4 KB-aligned views) ------------ */
static unsigned char  g_pdblock[8192];
static unsigned char  g_ptblock[8192];
static unsigned char  g_spanblock[3 * 4096];   /* two adjacent aligned pages: lo + test */
static unsigned char  g_altblock[8192];        /* the non-adjacent "alt" frame          */
static unsigned long  g_pd_lin, g_pt_lin;
static unsigned long  g_lo_lin, g_test_lin, g_alt_lin;   /* linear == phys (identity)    */
static unsigned short g_lo_idx, g_test_idx, g_alt_idx;
static unsigned char *g_pt;

/* ---- #PF capture (verbatim from tcpupf.c) ------------------------------ */
static unsigned short g_pfvec;             /* 14 = #PF, 0xFFFF = no fault          */
static unsigned short g_pferr;
static unsigned long  g_cr2;
static unsigned short g_pfresume;
static unsigned short g_hoff[32];
static unsigned char  g_pmhandler[1024];
static unsigned g_sweep, g_count;          /* run mode (set in main before build_handlers,
                                            * which sweep-gates a fault-entry marker) */

/* ---- recordings -------------------------------------------------------- */
static unsigned long g_out_eax;            /* the split-read value (zero-extended) */

static void set_desc(unsigned char *d, unsigned long base, unsigned long limit,
                     unsigned char access, unsigned char flags)
{
    d[0]=(unsigned char)(limit&0xFF); d[1]=(unsigned char)((limit>>8)&0xFF);
    d[2]=(unsigned char)(base&0xFF);  d[3]=(unsigned char)((base>>8)&0xFF);
    d[4]=(unsigned char)((base>>16)&0xFF); d[5]=access;
    d[6]=(unsigned char)((flags&0xF0)|((limit>>16)&0x0F)); d[7]=(unsigned char)((base>>24)&0xFF);
}
static void set_gate(unsigned char *g, unsigned short off, unsigned short sel, unsigned char type)
{ g[0]=(unsigned char)(off&0xFF); g[1]=(unsigned char)(off>>8); g[2]=(unsigned char)(sel&0xFF); g[3]=(unsigned char)(sel>>8); g[4]=0; g[5]=type; g[6]=0; g[7]=0; }
static void w16(unsigned char *p, unsigned v) { p[0]=(unsigned char)(v&0xFF); p[1]=(unsigned char)(v>>8); }
static void w32(unsigned char *p, unsigned long v)
{ p[0]=(unsigned char)v; p[1]=(unsigned char)(v>>8); p[2]=(unsigned char)(v>>16); p[3]=(unsigned char)(v>>24); }
static void put_pseudo(unsigned char *p, unsigned long limit, unsigned long linbase)
{ p[0]=(unsigned char)(limit&0xFF); p[1]=(unsigned char)(limit>>8); w32(&p[2], linbase); }

static int has_errcode(int v)
{ return (v==8||v==10||v==11||v==12||v==13||v==14||v==17); }

static void build_handlers(void)
{
    int v, n = 0;
    unsigned base = (unsigned)(void*)g_pmhandler;
    for (v = 0; v < 32; v++) {
        g_hoff[v] = (unsigned short)(base + n);
        /* sweep: END marker (E6 E9) at the fault-handler entry — a straddle that
         * reaches a not-present page #PFs and never reaches the post-access END, so
         * it closes the region here with the exception frame + CR2 live (see tcpupmf/pf). */
        if (g_sweep) { g_pmhandler[n++]=0xE6; g_pmhandler[n++]=0xE9; }
        g_pmhandler[n++]=0x55; g_pmhandler[n++]=0x50; g_pmhandler[n++]=0x89; g_pmhandler[n++]=0xE5; /* push bp;ax;mov bp,sp */
        g_pmhandler[n++]=0xC7; g_pmhandler[n++]=0x06; w16(&g_pmhandler[n],(unsigned)(void*)&g_pfvec); n+=2; w16(&g_pmhandler[n],(unsigned)v); n+=2;
        if (has_errcode(v)) {
            g_pmhandler[n++]=0x8B; g_pmhandler[n++]=0x46; g_pmhandler[n++]=0x04;                     /* mov ax,[bp+4] (err) */
            g_pmhandler[n++]=0xA3; w16(&g_pmhandler[n],(unsigned)(void*)&g_pferr); n+=2;
            g_pmhandler[n++]=0x0F; g_pmhandler[n++]=0x20; g_pmhandler[n++]=0xD0;                     /* mov eax,cr2 */
            g_pmhandler[n++]=0x66; g_pmhandler[n++]=0xA3; w16(&g_pmhandler[n],(unsigned)(void*)&g_cr2); n+=2;
            g_pmhandler[n++]=0xA1; w16(&g_pmhandler[n],(unsigned)(void*)&g_pfresume); n+=2;          /* mov ax,[resume] */
            g_pmhandler[n++]=0x89; g_pmhandler[n++]=0x46; g_pmhandler[n++]=0x06;                     /* mov [bp+6],ax (IP) */
            g_pmhandler[n++]=0x58; g_pmhandler[n++]=0x5D; g_pmhandler[n++]=0x83; g_pmhandler[n++]=0xC4; g_pmhandler[n++]=0x02; g_pmhandler[n++]=0xCF; /* pop ax;bp;add sp,2;iret */
        } else {
            g_pmhandler[n++]=0xC7; g_pmhandler[n++]=0x06; w16(&g_pmhandler[n],(unsigned)(void*)&g_pferr); n+=2; w16(&g_pmhandler[n],0u); n+=2;
            g_pmhandler[n++]=0xA1; w16(&g_pmhandler[n],(unsigned)(void*)&g_pfresume); n+=2;
            g_pmhandler[n++]=0x89; g_pmhandler[n++]=0x46; g_pmhandler[n++]=0x04;
            g_pmhandler[n++]=0x58; g_pmhandler[n++]=0x5D; g_pmhandler[n++]=0xCF;
        }
    }
}

/* ---- enable/disable paging (PG+WP) SMC --------------------------------- */
static unsigned char g_pgon[40], g_pgoff[16];
static void build_pg(unsigned long pd_phys)
{
    int n = 0;
    g_pgon[n++]=0x66; g_pgon[n++]=0xB8; w32(&g_pgon[n], pd_phys); n+=4;
    g_pgon[n++]=0x0F; g_pgon[n++]=0x22; g_pgon[n++]=0xD8;
    g_pgon[n++]=0x0F; g_pgon[n++]=0x20; g_pgon[n++]=0xC0;
    g_pgon[n++]=0x66; g_pgon[n++]=0x0D; w32(&g_pgon[n], 0x80010000ul); n+=4;   /* PG|WP */
    g_pgon[n++]=0x0F; g_pgon[n++]=0x22; g_pgon[n++]=0xC0;
    g_pgon[n++]=0xEB; g_pgon[n++]=0x00; g_pgon[n++]=0xC3;
    n = 0;
    g_pgoff[n++]=0x0F; g_pgoff[n++]=0x20; g_pgoff[n++]=0xC0;
    g_pgoff[n++]=0x66; g_pgoff[n++]=0x25; w32(&g_pgoff[n], 0x7FFEFFFFul); n+=4;
    g_pgoff[n++]=0x0F; g_pgoff[n++]=0x22; g_pgoff[n++]=0xC0; g_pgoff[n++]=0xC3;
}

/* ---- access executor: split-read the straddle into (E)AX, capture ------ *
 * Plain `mov ax/eax,[disp16]` exercises jit lin_read_split directly (no
 * segment load to defer to the VM — do_lxs' PM seg-load would fall back, hiding
 * the read split; lin_*_split is the shared core of both far-ptr loads and
 * stack-frame spans). */
static unsigned char g_codebuf[40];

typedef struct { const char *tag; int width; int is_wr; int oplen; unsigned char op[2]; } spanform_t;

static void run_one(const spanform_t *t, unsigned short disp, unsigned long val)
{
    int i, n = 0;
    g_codebuf[n++]=0x66; g_codebuf[n++]=0x31; g_codebuf[n++]=0xC0;          /* xor eax,eax        */
    if (t->is_wr) {
        g_codebuf[n++]=0x66; g_codebuf[n++]=0xB8; w32(&g_codebuf[n], val); n+=4;  /* mov eax,val     */
        for (i = 0; i < t->oplen; i++) g_codebuf[n++] = t->op[i];           /* (66) 89            */
        g_codebuf[n++]=0x06; w16(&g_codebuf[n], disp); n+=2;               /* [disp16],(e)ax     */
        if (t->width == 4) g_codebuf[n++]=0x66;                            /* re-read the store  */
        g_codebuf[n++]=0x8B; g_codebuf[n++]=0x06; w16(&g_codebuf[n], disp); n+=2; /* mov (e)ax,[disp16] */
    } else {
        for (i = 0; i < t->oplen; i++) g_codebuf[n++] = t->op[i];           /* (66) 8B            */
        g_codebuf[n++]=0x06; w16(&g_codebuf[n], disp); n+=2;               /* (e)ax,[disp16]     */
    }
    g_pfresume = (unsigned short)((unsigned)(void*)g_codebuf + n);          /* #PF resume = the store (skips a write's re-read) */
    g_codebuf[n++]=0x66; g_codebuf[n++]=0xA3; w16(&g_codebuf[n],(unsigned)(void*)&g_out_eax); n+=2; /* mov [eax_out],eax */
    g_codebuf[n++]=0xC3;
    g_pfvec = 0xFFFF; g_pferr = 0; g_cr2 = 0;
    ((void (*)(void))(void *)g_codebuf)();
}

/* ---- scenario / pointer placement -------------------------------------- */
#define SCN_ALT     0   /* test page present, remapped to the alt frame (routing) */
#define SCN_NP_TEST 1   /* test page not present (straddle-into-bad fault)        */
#define SCN_NP_LO   2   /* lo page not present (fault at the access start)        */
#define NSCN 3

static void wr8(unsigned long lin, unsigned char v)
{ *(unsigned char *)(unsigned)(lin - g_linbase) = v; }   /* DS base = linbase => near */

static void invlpg_pages(void)
{
    unsigned char ib[16]; int n = 0, i;
    ib[n++]=0xBB; w16(&ib[n],(unsigned short)(g_lo_lin   - g_linbase)); n+=2;
    ib[n++]=0x0F; ib[n++]=0x01; ib[n++]=0x3F;                 /* invlpg [bx] */
    ib[n++]=0xBB; w16(&ib[n],(unsigned short)(g_test_lin - g_linbase)); n+=2;
    ib[n++]=0x0F; ib[n++]=0x01; ib[n++]=0x3F;
    ib[n++]=0xC3;
    for (i=0;i<n;i++) g_codebuf[i]=ib[i];
    ((void (*)(void))(void *)g_codebuf)();
}

/* Program the mapping AND write the 4 pointer bytes, in fault-safe order:
 * identity-reset first (so every C write lands), place the bytes, THEN flip to
 * the scenario's mapping.  For SCN_ALT the test-page bytes go to the alt frame
 * while the identity test frame keeps a 0xFF DECOY — so a contiguous-physical
 * read (the bug) yields a different selector than the per-page-split read. */
static void setup_case(int scn, unsigned long ea, unsigned long val, int width)
{
    unsigned char b[4]; int i;
    b[0]=(unsigned char)val; b[1]=(unsigned char)(val>>8);
    b[2]=(unsigned char)(val>>16); b[3]=(unsigned char)(val>>24);
    w32(&g_pt[(unsigned)g_lo_idx   * 4], g_lo_lin   | 0x63);   /* identity-reset both */
    w32(&g_pt[(unsigned)g_test_idx * 4], g_test_lin | 0x63);
    invlpg_pages();
    for (i = 0; i < width; i++) {                             /* lo-page bytes (real) */
        unsigned long bl = ea + (unsigned long)i;
        if (bl < g_test_lin) wr8(bl, b[i]);
    }
    if (scn == SCN_ALT) {
        for (i = 0; i < width; i++) {                        /* test-page bytes: DECOY then remap */
            unsigned long bl = ea + (unsigned long)i;
            if (bl >= g_test_lin) wr8(bl, 0xFF);             /* identity test frame = 0xFF decoy  */
        }
        w32(&g_pt[(unsigned)g_test_idx * 4], g_alt_lin | 0x63);
        invlpg_pages();
        for (i = 0; i < width; i++) {                        /* real bytes into the alt frame     */
            unsigned long bl = ea + (unsigned long)i;
            if (bl >= g_test_lin) wr8(g_alt_lin + (bl - g_test_lin), b[i]);
        }
    } else if (scn == SCN_NP_TEST) {
        w32(&g_pt[(unsigned)g_test_idx * 4], 0ul); invlpg_pages();
    } else { /* SCN_NP_LO */
        w32(&g_pt[(unsigned)g_lo_idx * 4], 0ul); invlpg_pages();
    }
}

/* ---- forms: split read/write of `width` bytes at the straddle EA -------- */
static const spanform_t g_forms[] = {
    { "mov_r16", 2, 0, 1, { 0x8B, 0x00 } },     /* mov ax,[disp16]      (lin_read_split)  */
    { "mov_r32", 4, 0, 2, { 0x66, 0x8B } },     /* mov eax,[disp16]                       */
    { "mov_w16", 2, 1, 1, { 0x89, 0x00 } },     /* mov [disp16],ax      (lin_write_split) */
    { "mov_w32", 4, 1, 2, { 0x66, 0x89 } },     /* mov [disp16],eax                       */
};
#define NFORMS (int)(sizeof(g_forms) / sizeof(g_forms[0]))
#define WR_BEFORE 0xA5A5A5A5ul   /* writes pre-fill the straddle with this so the store dirties RAM */

/* the data value placed at the straddle (low `width` bytes are read back) */
static const unsigned long g_vals[] = { 0x00000000ul, 0x12345678ul, 0xDEADBEEFul, 0xFFFFFFFFul };
#define NVAL (int)(sizeof(g_vals) / sizeof(g_vals[0]))

static unsigned long fold_out(unsigned long h)
{
    h = fold(h, g_out_eax);
    h = fold(h, (unsigned long)g_pfvec);
    h = fold(h, (unsigned long)g_pferr);
    h = fold(h, g_cr2);
    return h;
}

static unsigned long g_results[NFORMS];

static unsigned long compute_cksum(const spanform_t *t)
{
    unsigned long h = 0x811c9dc5UL; int scn, k, o;
    for (scn = 0; scn < NSCN; scn++)
        for (k = 1; k < t->width; k++)                       /* straddle k:(width-k) */
            for (o = 0; o < NVAL; o++) {
                unsigned long ea = g_test_lin - (unsigned long)k;
                setup_case(scn, ea, t->is_wr ? WR_BEFORE : g_vals[o], t->width);
                run_one(t, (unsigned short)(ea - g_linbase), g_vals[o]);
                h = fold_out(h);
            }
    return h;
}
/* SWEEP: body-bounding E6 E9 (OUT 0xE9,AL) markers in the codebuf — START right after
 * the xor eax,eax setup (so the region brackets the straddling access alone), END right
 * after it (before the result capture).  A straddle into a not-present page #PFs and
 * never reaches the post-access END; build_handlers placed an END marker at the fault-
 * handler entry, closing the region at the delivery point (frame + CR2 live).  undef
 * mask = 0, so no DBG_VERIFY_UNDEF_PORT write. */
static void run_one_diff(const spanform_t *t, unsigned short disp, unsigned long val)
{
    int i, n = 0;
    g_codebuf[n++]=0x66; g_codebuf[n++]=0x31; g_codebuf[n++]=0xC0;          /* xor eax,eax        */
    g_codebuf[n++]=0xE6; g_codebuf[n++]=0xE9;                               /* START marker       */
    if (t->is_wr) {
        g_codebuf[n++]=0x66; g_codebuf[n++]=0xB8; w32(&g_codebuf[n], val); n+=4;  /* mov eax,val     */
        for (i = 0; i < t->oplen; i++) g_codebuf[n++] = t->op[i];           /* (66) 89            */
        g_codebuf[n++]=0x06; w16(&g_codebuf[n], disp); n+=2;               /* [disp16],(e)ax     */
        if (t->width == 4) g_codebuf[n++]=0x66;                            /* re-read the store  */
        g_codebuf[n++]=0x8B; g_codebuf[n++]=0x06; w16(&g_codebuf[n], disp); n+=2; /* mov (e)ax,[disp16] */
    } else {
        for (i = 0; i < t->oplen; i++) g_codebuf[n++] = t->op[i];           /* (66) 8B            */
        g_codebuf[n++]=0x06; w16(&g_codebuf[n], disp); n+=2;               /* (e)ax,[disp16]     */
    }
    g_codebuf[n++]=0xE6; g_codebuf[n++]=0xE9;                               /* END marker (non-fault) */
    g_pfresume = (unsigned short)((unsigned)(void*)g_codebuf + n);          /* #PF resume = the capture (skips a write's re-read) */
    g_codebuf[n++]=0x66; g_codebuf[n++]=0xA3; w16(&g_codebuf[n],(unsigned)(void*)&g_out_eax); n+=2; /* mov [eax_out],eax */
    g_codebuf[n++]=0xC3;
    g_pfvec = 0xFFFF; g_pferr = 0; g_cr2 = 0;
    ((void (*)(void))(void *)g_codebuf)();
}

static void compute_sweep(const spanform_t *t)
{
    int scn, k, o;
    for (scn = 0; scn < NSCN; scn++)
        for (k = 1; k < t->width; k++)
            for (o = 0; o < NVAL; o++) {
                unsigned long ea = g_test_lin - (unsigned long)k;
                setup_case(scn, ea, t->is_wr ? WR_BEFORE : g_vals[o], t->width); /* prime (outside region) */
                run_one_diff(t, (unsigned short)(ea - g_linbase), g_vals[o]);
            }
}

/* ---- PM16 entry stub ---------------------------------------------------- */
/* ★실모드 IDTR 복원.  PM 을 나온 뒤 `sti` 하는데 IDTR 이 여전히 PM IDT 를
 *   가리키면 첫 IRQ 가 PM 게이트 바이트를 IVT 로 읽는다 (HV 골든 레그 DELIVERY_EV/EMULATION 내부 오류 —
 *   타이밍에 따라 간헐적).  tcpupmi 와 같은 복원 — limit 0x3FF, base 0. */
static const unsigned char g_idtr_real[6] = { 0xFF, 0x03, 0, 0, 0, 0 };
static const unsigned char g_stub_tmpl[] = {
    0xFA,
    0x0F,0x01,0x16,0x11,0x11, 0x0F,0x01,0x1E,0x22,0x22,
    0x0F,0x20,0xC0,0x0C,0x01,0x0F,0x22,0xC0,
    0xEA,0x33,0x33,0x08,0x00,
    0xB8,0x10,0x00,0x8E,0xD8,0x8E,0xC0,0x8E,0xD0,
    0xB8,0x55,0x55,0xFF,0xD0,
    0x0F,0x20,0xC0,0x24,0xFE,0x0F,0x22,0xC0,
    0xEA,0x66,0x66,0x77,0x77,
    0x8C,0xC8,0x8E,0xD8,0x8E,0xC0,0x8E,0xD0,
    0x0F,0x01,0x1E,0x44,0x44,       /* 59: lidt [g_idtr_real] patch @62 */
    0xFB,0xC3,
};
static unsigned char g_stub[96];

extern void run_suite(void);

void run_suite(void)
{
    int i;
    unsigned char *pd = g_pdblock + ((unsigned)(g_pd_lin - g_linbase) - (unsigned)(void*)g_pdblock);
    g_pt = g_ptblock + ((unsigned)(g_pt_lin - g_linbase) - (unsigned)(void*)g_ptblock);
    for (i = 0; i < 1024; i++) w32(&g_pt[i*4], ((unsigned long)i << 12) | 0x63);   /* identity, A+D */
    for (i = 0; i < 1024; i++) w32(&pd[i*4], 0);
    w32(&pd[0], g_pt_lin | 0x23);
    build_pg(g_pd_lin);

    ((void (*)(void))(void *)g_pgon)();
    for (i = 0; i < NFORMS; i++) {
        if (g_sweep) compute_sweep(&g_forms[i]);
        else         g_results[i] = compute_cksum(&g_forms[i]);
    }
    /* restore identity before paging off (leave the map clean) */
    w32(&g_pt[(unsigned)g_lo_idx   * 4], g_lo_lin   | 0x63);
    w32(&g_pt[(unsigned)g_test_idx * 4], g_test_lin | 0x63);
    ((void (*)(void))(void *)g_pgoff)();
}

static void build_tables(void)
{
    int i;
    unsigned long span0;
    g_linbase = ((unsigned long)read_cs()) << 4;
    for (i = 0; i < (int)sizeof(g_gdt); i++) g_gdt[i] = 0;
    set_desc(&g_gdt[SEL_CODE16], g_linbase, 0xFFFFul, 0x9A, 0x00);
    set_desc(&g_gdt[SEL_DATA16], g_linbase, 0xFFFFul, 0x92, 0x00);
    for (i = 0; i < 32; i++) set_gate(&g_idt[i*8], g_hoff[i], SEL_CODE16, 0x86);
    g_pd_lin   = (g_linbase + (unsigned)(void*)g_pdblock + 0xFFFul) & ~0xFFFul;
    g_pt_lin   = (g_linbase + (unsigned)(void*)g_ptblock + 0xFFFul) & ~0xFFFul;
    span0      = (g_linbase + (unsigned)(void*)g_spanblock + 0xFFFul) & ~0xFFFul;
    g_lo_lin   = span0;
    g_test_lin = span0 + 0x1000ul;                /* the page immediately above lo */
    g_alt_lin  = (g_linbase + (unsigned)(void*)g_altblock + 0xFFFul) & ~0xFFFul;
    g_lo_idx   = (unsigned short)(g_lo_lin   >> 12);
    g_test_idx = (unsigned short)(g_test_lin >> 12);
    g_alt_idx  = (unsigned short)(g_alt_lin  >> 12);
    put_pseudo(g_gdtr, sizeof(g_gdt)-1, g_linbase + (unsigned)(void*)g_gdt);
    put_pseudo(g_idtr, sizeof(g_idt)-1, g_linbase + (unsigned)(void*)g_idt);
}

static void build_stub(void)
{
    int i;
    unsigned base = (unsigned)(void*)g_stub;
    for (i = 0; i < (int)sizeof(g_stub_tmpl); i++) g_stub[i] = g_stub_tmpl[i];
    w16(&g_stub[4], (unsigned)(void*)g_gdtr);
    w16(&g_stub[9], (unsigned)(void*)g_idtr);
    w16(&g_stub[20], base + 24);
    w16(&g_stub[34], (unsigned)(void*)run_suite);
    w16(&g_stub[47], base + 51);
    w16(&g_stub[49], read_cs());
    w16(&g_stub[62], (unsigned)(const void *)g_idtr_real);
}

void main(void)
{
    unsigned cfg;
    out_word(DBG_IODEBUG, DBG_BREAK_CMD);
    cfg = in_word(DBG_IODEBUG);
    g_sweep = (cfg >> 15) & 1u;
    g_count = cfg & 0x7FFFu;
    (void)g_count; (void)g_alt_idx;
    build_handlers();
    build_tables();
    build_stub();
    e9s("[testcpu] begin n="); e9hex(NFORMS, 2);
    if (g_sweep) e9s(" sweep");
    e9c('\n');
    out_word(DBG_IODEBUG, DBG_TSC_PAUSE_CMD);
    ((void (*)(void))(void *)g_stub)();
    out_word(DBG_IODEBUG, DBG_TSC_RESUME_CMD);
    if (!g_sweep) {
        int i;
        for (i = 0; i < NFORMS; i++) {
            e9s("[testcpu] "); e9s(g_forms[i].tag); e9s(" cksum=");
            e9hex(g_results[i], 8); e9c('\n');
        }
    }
    e9s("[testcpu] end\n");
}
