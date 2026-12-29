/*
 * tools/tests/cpu/pm/tcpuflat.c
 *
 * §flat-guard 의 판정 축 — 데이터 세그먼트 적재가 «블록 키의 FLAT 비트» 를 블록 «안에서» 뒤집는 경우.
 *
 * FLAT(= PE ∧ ¬VM ∧ ES·SS·DS 셋 다 평탄) 블록은 세 세그먼트의 게이트와 `+ base` 를 번역 시간 상수로 접는다.
 * 그래서 FLAT 블록 안에서 DS 를 비평탄 셀렉터로 바꾸면, 그 명령 «뒤» 에서 블록을 떠나지 않는 한 다음 접근이
 * base 를 빼먹고 엉뚱한 선형 주소를 읽고 쓴다.  다른 PM 시험은 셀렉터가 전부 `.COM` 기준 base 라 FLAT 이 한 번도
 * 서지 않는다 — 이 시험이 없으면 그 경로를 아무도 안 본다 (§flat-guard 를 끈 변이가 tcpuc32·tcpus32·tcpusegp·
 * tcpumemp·tcpupm32 를 전부 통과했다).
 *
 * 폼 (PM16 코드 · CPL0 · IF=0, 코드는 SMC 버퍼):
 *   fl2nf_rd — ES·SS·DS 를 평탄(0x18, SS 는 B=1 · ESP = 선형)으로 → `jmp $+2` 로 블록을 끊어 다음 블록이 FLAT 으로
 *              번역되게 → 그 블록 안에서 `mov ds,0x10`(비평탄) → 곧바로 `mov al,[g_probe]` → ES(평탄)로 결과를
 *              선형 주소에 쓴다.
 *   fl2nf_wr — 같은 자리에서 `mov [g_probe2],al` 로 쓰고, 복귀 뒤 비평탄 주소로 되읽는다.
 *   nf2fl_rd — 비평탄 블록에서 ES·SS 를 평탄으로 만든 뒤 `mov ds,0x18` → 곧바로 선형 주소로 읽는다 (FLAT 이 서는
 *              방향 — 결과는 어느 쪽이든 맞아야 한다).
 * 값은 판마다 바꿔 16 번.  ★자기검사(selfcheck P/F)다 — JIT 빌드의 체크섬은 두 레그가 다 JIT 이고(자기 대조),
 * 스윕은 블록을 1 명령으로 강제해 «블록 안에서 FLAT 이 뒤집히는» 자리를 정의상 못 만든다.  정답은 시험이 안다.
 */
#include "testcpu_common.h"

extern unsigned short read_cs(void);
#pragma aux read_cs = "mov ax, cs" value [ax] modify exact [ax];

/* ---- descriptor tables (as tcpupmf) ------------------------------------ */
#define GDT_ENTS    4
static unsigned char  g_gdt[GDT_ENTS * 8];
static unsigned char  g_idt[8 * 32];
static unsigned char  g_gdtr[6];
static unsigned char  g_idtr[6];
static unsigned long  g_linbase;

static unsigned short g_pmfvec;            /* fault vector (0xFFFF = none)        */
static unsigned short g_pmferr;            /* fault error code                    */
static unsigned short g_pmresume;          /* epilogue offset (fault resume IP)   */
static unsigned long  g_results[16];
static unsigned g_sweep, g_count;

static void w16(unsigned char *p, unsigned v) { p[0]=(unsigned char)(v&0xFF); p[1]=(unsigned char)(v>>8); }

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
{
    p[0]=(unsigned char)(limit&0xFF);           p[1]=(unsigned char)(limit>>8);
    p[2]=(unsigned char)(linbase&0xFF);         p[3]=(unsigned char)((linbase>>8)&0xFF);
    p[4]=(unsigned char)((linbase>>16)&0xFF);   p[5]=(unsigned char)((linbase>>24)&0xFF);
}

/* ---- PM IDT fault-capture handlers (SMC, as tcpupmf) ------------------- */
static unsigned char  g_pmhandler[1280];
static unsigned short g_gate_off[32];

static int has_errcode(int v)
{
    return (v == 8 || v == 10 || v == 11 || v == 12 || v == 13 || v == 14 || v == 17);
}

static void build_handlers(void)
{
    int v, n = 0;
    unsigned base = (unsigned)(void *)g_pmhandler;
    for (v = 0; v < 32; v++) {
        g_gate_off[v] = (unsigned short)(base + n);
        if (g_sweep) { g_pmhandler[n++] = 0xE6; g_pmhandler[n++] = 0xE9; }   /* END marker at delivery */
        g_pmhandler[n++] = 0x55; g_pmhandler[n++] = 0x50;             /* push bp; push ax  */
        g_pmhandler[n++] = 0x89; g_pmhandler[n++] = 0xE5;             /* mov bp,sp         */
        g_pmhandler[n++] = 0xC7; g_pmhandler[n++] = 0x06;             /* mov word [pmfvec],v */
        w16(&g_pmhandler[n], (unsigned)(void *)&g_pmfvec); n += 2;
        w16(&g_pmhandler[n], (unsigned)v); n += 2;
        if (has_errcode(v)) {
            g_pmhandler[n++] = 0x8B; g_pmhandler[n++] = 0x46; g_pmhandler[n++] = 0x04;  /* mov ax,[bp+4] (err) */
            g_pmhandler[n++] = 0xA3; w16(&g_pmhandler[n], (unsigned)(void *)&g_pmferr); n += 2;
            g_pmhandler[n++] = 0xA1; w16(&g_pmhandler[n], (unsigned)(void *)&g_pmresume); n += 2;
            g_pmhandler[n++] = 0x89; g_pmhandler[n++] = 0x46; g_pmhandler[n++] = 0x06;  /* mov [bp+6],ax (IP) */
            g_pmhandler[n++] = 0x58; g_pmhandler[n++] = 0x5D;                          /* pop ax; pop bp */
            g_pmhandler[n++] = 0x83; g_pmhandler[n++] = 0xC4; g_pmhandler[n++] = 0x02;  /* add sp,2 (errcode) */
            g_pmhandler[n++] = 0xCF;                                                  /* iret */
        } else {
            g_pmhandler[n++] = 0xC7; g_pmhandler[n++] = 0x06;                          /* mov word [pmferr],0 */
            w16(&g_pmhandler[n], (unsigned)(void *)&g_pmferr); n += 2; w16(&g_pmhandler[n], 0u); n += 2;
            g_pmhandler[n++] = 0xA1; w16(&g_pmhandler[n], (unsigned)(void *)&g_pmresume); n += 2;
            g_pmhandler[n++] = 0x89; g_pmhandler[n++] = 0x46; g_pmhandler[n++] = 0x04;  /* mov [bp+4],ax (IP) */
            g_pmhandler[n++] = 0x58; g_pmhandler[n++] = 0x5D; g_pmhandler[n++] = 0xCF;  /* pop ax; pop bp; iret */
        }
    }
}

/* ---- PM-entry SMC stub: real -> PM16 -> run_suite() -> real (tcpupmf) --- */
/* ★실모드 IDTR 복원.  PM 을 나온 뒤 `sti` 하는데 IDTR 이 여전히 PM IDT 를
 *   가리키면 첫 IRQ 가 PM 게이트 바이트를 IVT 로 읽는다 (HV 골든 레그 DELIVERY_EV/EMULATION 내부 오류 —
 *   타이밍에 따라 간헐적).  tcpupmi 와 같은 복원 — limit 0x3FF, base 0. */
static const unsigned char g_idtr_real[6] = { 0xFF, 0x03, 0, 0, 0, 0 };
static const unsigned char g_stub_tmpl[] = {
    0xFA,
    0x0F, 0x01, 0x16, 0x11, 0x11,
    0x0F, 0x01, 0x1E, 0x22, 0x22,
    0x0F, 0x20, 0xC0, 0x0C, 0x01, 0x0F, 0x22, 0xC0,
    0xEA, 0x33, 0x33, 0x08, 0x00,
    0xB8, 0x10, 0x00,
    0x8E, 0xD8, 0x8E, 0xC0, 0x8E, 0xD0,
    0xB8, 0x55, 0x55,
    0xFF, 0xD0,
    0x0F, 0x20, 0xC0, 0x24, 0xFE, 0x0F, 0x22, 0xC0,
    0xEA, 0x66, 0x66, 0x77, 0x77,
    0x8C, 0xC8,
    0x8E, 0xD8, 0x8E, 0xC0, 0x8E, 0xD0,
    0x0F, 0x01, 0x1E, 0x44, 0x44,       /* 59: lidt [g_idtr_real] patch @62 */
    0xFB, 0xC3,
};
static unsigned char g_stub[96];

/* ---- FLAT 뒤집기 실행기 ------------------------------------------------ */
#define SEL_NF    0x10                      /* 비평탄 데이터 (base = .COM 선형) */
#define SEL_FLAT  0x18                      /* 평탄 데이터 · 스택 (base 0 · 4 GB · B=1) */
static unsigned char  g_codebuf[160];
static unsigned short g_save_sp;
static volatile unsigned char g_probe, g_probe2, g_res;
static int cn;
static void cb(unsigned char b) { g_codebuf[cn++] = b; }
static void cw(unsigned v) { cb((unsigned char)(v & 0xFF)); cb((unsigned char)(v >> 8)); }
static void cd(unsigned long v) { cw((unsigned)(v & 0xFFFFu)); cw((unsigned)(v >> 16)); }
static unsigned long lin(const volatile void *p) { return g_linbase + (unsigned)(const void *)p; }

/* ES·SS·DS 를 평탄으로 (DS 는 비평탄에서 들어온다: [g_save_sp] 가 그 주소) */
static void go_flat(void)
{
    cb(0x89); cb(0x26); cw((unsigned)(void *)&g_save_sp);          /* mov [g_save_sp],sp */
    cb(0x66); cb(0x0F); cb(0xB7); cb(0xE4);                          /* movzx esp,sp */
    cb(0x66); cb(0x81); cb(0xC4); cd(g_linbase);                     /* add esp,linbase */
    cb(0xB8); cw(SEL_FLAT);                                          /* mov ax,0x18 */
    cb(0x8E); cb(0xD0);                                              /* mov ss,ax */
    cb(0x8E); cb(0xC0);                                              /* mov es,ax */
    cb(0x8E); cb(0xD8);                                              /* mov ds,ax */
}
/* 원래대로 (DS 는 이미 비평탄이라 [g_save_sp] 를 읽을 수 있다) */
static void go_back(void)
{
    cb(0xB8); cw(SEL_NF);                                            /* mov ax,0x10 */
    cb(0x8E); cb(0xD8);                                              /* mov ds,ax */
    cb(0x8E); cb(0xC0);                                              /* mov es,ax */
    cb(0x8E); cb(0xD0);                                              /* mov ss,ax */
    cb(0x66); cb(0x0F); cb(0xB7); cb(0x26); cw((unsigned)(void *)&g_save_sp);   /* movzx esp,word [g_save_sp] */
}
static void run_form(int form)
{
    cn = 0;
    if (g_sweep) { cb(0xE6); cb(0xE9); }                             /* START marker */
    go_flat();
    cb(0xEB); cb(0x00);                                              /* jmp $+2 — 다음 블록은 FLAT 으로 */
    if (form == 0 || form == 1) {
        cb(0xB8); cw(SEL_NF);                                        /* mov ax,0x10 */
        cb(0x8E); cb(0xD8);                                          /* mov ds,ax — FLAT → 비평탄 */
        if (form == 0) {
            cb(0xA0); cw((unsigned)(void *)&g_probe);                /* mov al,[g_probe] (DS = 비평탄) */
        } else {
            cb(0xB0); cb(0x3C);                                      /* mov al,0x3C */
            cb(0xA2); cw((unsigned)(void *)&g_probe2);               /* mov [g_probe2],al (DS = 비평탄) */
            cb(0xA0); cw((unsigned)(void *)&g_probe2);               /* mov al,[g_probe2] */
        }
        cb(0x26); cb(0x67); cb(0xA2); cd(lin(&g_res));               /* mov es:[lin(g_res)],al (ES 평탄 · a32) */
    } else {
        /* nf2fl: DS 만 비평탄으로 돌렸다가(블록 끊김) 다시 평탄으로 — 그 직후 선형 주소로 읽는다 */
        cb(0xB8); cw(SEL_NF); cb(0x8E); cb(0xD8);                    /* mov ds,0x10 */
        cb(0xEB); cb(0x00);                                          /* jmp $+2 — 비평탄 블록 */
        cb(0xB8); cw(SEL_FLAT); cb(0x8E); cb(0xD8);                  /* mov ds,0x18 — 비평탄 → FLAT */
        cb(0x67); cb(0xA0); cd(lin(&g_probe));                       /* mov al,[lin(g_probe)] (a32) */
        cb(0x26); cb(0x67); cb(0xA2); cd(lin(&g_res));               /* mov es:[lin(g_res)],al */
    }
    go_back();
    if (g_sweep) { cb(0xE6); cb(0xE9); }                             /* END marker */
    cb(0xC3);                                                        /* ret */
    g_pmfvec = 0xFFFF; g_pmferr = 0;
    g_pmresume = (unsigned short)((unsigned)(void *)g_codebuf + (unsigned)(cn - 1));
    ((void (*)(void))(void *)g_codebuf)();
}

/* 폼마다 16 값 — 정답은 시험이 안다: 읽은 값 = 넣은 값 · 비평탄 주소로 쓴 값은 비평탄 주소에서 되읽힌다 · 폴트 없음 */
static const char *g_form_tag[3] = { "fl2nf_rd", "fl2nf_wr", "nf2fl_rd" };
static unsigned char  g_form_bad[3];
static unsigned short g_form_vec[3];
static void selfcheck(void)
{
    int form, i;
    for (form = 0; form < 3; form++) {
        g_form_bad[form] = 0; g_form_vec[form] = 0xFFFF;
        for (i = 0; i < 16; i++) {
            unsigned char v = (unsigned char)(0x5A + i * 37), want;
            g_probe = v; g_probe2 = 0; g_res = 0xEE;
            run_form(form);
            want = (form == 1) ? 0x3C : v;
            if (g_res != want || (form == 1 && g_probe2 != 0x3C) || g_pmfvec != 0xFFFF) {
                g_form_bad[form]++;
                if (g_pmfvec != 0xFFFF) g_form_vec[form] = g_pmfvec;
            }
        }
    }
}
static void compute_sweep(void)
{
    int form;
    for (form = 0; form < 3; form++) { g_probe = (unsigned char)(0x21 + form); run_form(form); }
}

void run_suite(void)
{
    if (g_sweep) compute_sweep();
    else         selfcheck();
}

/* ---- table / stub builders (real mode, as tcpupmf) --------------------- */
static void build_tables(void)
{
    int i;
    g_linbase = ((unsigned long)read_cs()) << 4;
    for (i = 0; i < (int)sizeof(g_gdt); i++) g_gdt[i] = 0;
    set_desc(&g_gdt[8],  g_linbase, 0xFFFFul, 0x9A, 0x00);   /* code16 */
    set_desc(&g_gdt[16], g_linbase, 0xFFFFul, 0x92, 0x00);   /* data16 — 비평탄 */
    set_desc(&g_gdt[24], 0ul, 0xFFFFFul, 0x92, 0xC0);        /* 평탄 데이터·스택 (G=1 · B=1) */
    put_pseudo(g_gdtr, sizeof(g_gdt) - 1, g_linbase + (unsigned)(void *)g_gdt);
    put_pseudo(g_idtr, sizeof(g_idt) - 1, g_linbase + (unsigned)(void *)g_idt);
}

extern void run_suite(void);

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
    w16(&g_stub[62], (unsigned)(const void *)g_idtr_real);
    for (i = 0; i < 32; i++) set_gate(&g_idt[i * 8], g_gate_off[i], 0x08, 0x86);
}

void main(void)
{
    unsigned cfg;
    out_word(DBG_IODEBUG, DBG_BREAK_CMD);

    cfg = in_word(DBG_IODEBUG);
    g_sweep = (cfg >> 15) & 1u;
    g_count = cfg & 0x7FFFu;

    build_tables();
    build_handlers();
    build_stub();

    e9s("[testcpu] begin n=01");
    e9s(g_sweep ? " sweep\n" : " cksum\n");

    out_word(DBG_IODEBUG, DBG_TSC_PAUSE_CMD);
    ((void (*)(void))(void *)g_stub)();
    out_word(DBG_IODEBUG, DBG_TSC_RESUME_CMD);

    if (!g_sweep) {
        int form, np = 0, nf = 0;
        for (form = 0; form < 3; form++) {
            e9s("[testcpu] "); e9s(g_form_tag[form]);
            if (g_form_bad[form] == 0) { e9s(" pass\n"); np++; }
            else {
                e9s(" FAIL bad="); e9hex(g_form_bad[form], 2);
                e9s(" vec="); e9hex(g_form_vec[form], 4); e9c('\n'); nf++;
            }
        }
        e9s("[testcpu] selfcheck P="); e9hex((unsigned long)np, 2);
        e9s(" F="); e9hex((unsigned long)nf, 2); e9c('\n');
    }
    e9s("[testcpu] end\n");
}
