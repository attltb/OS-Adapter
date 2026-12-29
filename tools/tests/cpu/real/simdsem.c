/* tools/tests/cpu/real/simdsem.c
 *
 * §simd-sem — MMX/SSE «게이트» 의미론 (DESIGN-P4-CLASS C1) 을 실리콘과 맞댄다.
 *
 * ★축 — 같은 .COM 을 두 레그에서 돌려 자기 줄을 통째로 대조한다 (campaign 의 SEM 판정):
 *   골든 레그 → HV = 호스트 실리콘 (정본) · JIT 레그 → 우리 번역.
 *   ★P4 부품이 필요하다 (SSE · FXSR) — ini 가 machine = i845 · cpu_model = pentium4.
 *
 * 재는 것:
 *   ① 예외 순서 — MMX (PADDB) · SSE (ADDPS) · SSE2 (PADDD xmm) · FXSAVE · FXRSTOR 를
 *      CR0.EM / CR0.TS / CR4.OSFXSR 조합마다 돌려 «어느 벡터가 났나» (#UD 6 · #NM 7 · #GP 13).
 *   ② FXSAVE 가 쓰는 바이트 — OSFXSR=0/1 에서 0xCC 로 채운 512 B 에 무엇이 남나
 *      (MXCSR · XMM0-7 영역 · 예약 288-511).  ★MXCSR_MASK (28-31) 는 안 잰다: 호스트 값
 *      (AMD 0x2FFFF) 이 부품 값 (0xFFFF) 과 다른 것이 HV 축의 알려진 차이다.
 *   ③ FXRSTOR — 예약 MXCSR 비트 → #GP 이고 아무것도 안 바뀌나 · OSFXSR=0 이면 XMM 을 안 싣나.
 *
 * ★명령은 자기 수정 버퍼에 바이트로 쓴다 (Watcom 은 SSE 니모닉을 모른다).  버퍼 =
 *   CR0/CR4 를 판 값으로 → 시험 명령 → 매직 쓰기 → CR0/CR4 복구 → ret.  폴트는 벡터마다
 *   작은 ISR 이 받아 벡터를 적고 «그 명령만» 건너뛴다 (매직이 없으면 MAGIC-FAIL).
 *
 * Build:  make build/tests/simdsem.com && tools/build-testcpu-fixture.sh simdsem
 * Run:    experiments/ini/cpu/simdsem-rm.ini
 */
#include "test_lib.h"

static unsigned long  g_cr0s, g_cr4s;       /* 시작 때 값 (복구용) */
static unsigned long  g_cr0v, g_cr4v;       /* 이 판의 값 */
static volatile unsigned char g_vec;        /* 0xFF = 폴트 없음 */
static volatile unsigned char g_magic;
static unsigned int   g_ilen;
static unsigned char  g_code[96];
static unsigned char  g_isr[3][24];
static unsigned int   g_ivt_save[3][2];
static const unsigned char VECS[3] = { 6, 7, 13 };

static unsigned char  g_fxraw[512 + 15];
static unsigned int   g_fx;                 /* 16 정렬 오프셋 */
static unsigned char  g_pat[16 + 15];
static unsigned int   g_pa;                 /* 16 정렬 무늬 A */
static unsigned char  g_pbraw[16 + 15];
static unsigned int   g_pb;                 /* 16 정렬 무늬 B */
static unsigned char  g_mraw[64 + 15];
static unsigned int   g_m;                  /* 16 정렬 · 48 B 무늬 (⑤ 16 B 접근) */

unsigned int read_ds_(void);
#pragma aux read_ds_ = "mov ax, ds" value [ax] modify exact [ax];
unsigned long get_cr0_(void);
#pragma aux get_cr0_ = "mov eax, cr0" "mov edx, eax" "shr edx, 16" value [dx ax] modify exact [ax dx];
unsigned long get_cr4_(void);
#pragma aux get_cr4_ = "mov eax, cr4" "mov edx, eax" "shr edx, 16" value [dx ax] modify exact [ax dx];
void call_near_(unsigned int off);
#pragma aux call_near_ = "call ax" parm [ax] modify [ax bx cx dx si di];

static void install(void)
{
    unsigned int __far *ivt = (unsigned int __far *)0;
    unsigned int seg = read_ds_(), off;
    int v, n;
    irq_off();
    for (v = 0; v < 3; v++) {
        unsigned char *b = g_isr[v];
        n = 0;
        b[n++] = 0x55;                                   /* push bp        */
        b[n++] = 0x8B; b[n++] = 0xEC;                    /* mov bp,sp      */
        b[n++] = 0x50;                                   /* push ax        */
        b[n++] = 0xA1;                                   /* mov ax,[g_ilen] */
        off = (unsigned int)&g_ilen; b[n++] = off & 0xFF; b[n++] = off >> 8;
        b[n++] = 0x01; b[n++] = 0x46; b[n++] = 0x02;     /* add [bp+2],ax  */
        b[n++] = 0xC6; b[n++] = 0x06;                    /* mov byte [g_vec],imm */
        off = (unsigned int)&g_vec; b[n++] = off & 0xFF; b[n++] = off >> 8;
        b[n++] = VECS[v];
        b[n++] = 0x58;                                   /* pop ax         */
        b[n++] = 0x5D;                                   /* pop bp         */
        b[n++] = 0xCF;                                   /* iret           */
        g_ivt_save[v][0] = ivt[VECS[v] * 2]; g_ivt_save[v][1] = ivt[VECS[v] * 2 + 1];
        ivt[VECS[v] * 2] = (unsigned int)(void *)b; ivt[VECS[v] * 2 + 1] = seg;
    }
}
static void uninstall(void)
{
    unsigned int __far *ivt = (unsigned int __far *)0;
    int v;
    for (v = 0; v < 3; v++) { ivt[VECS[v] * 2] = g_ivt_save[v][0]; ivt[VECS[v] * 2 + 1] = g_ivt_save[v][1]; }
}

static void put16(unsigned char *b, int *n, unsigned int v) { b[(*n)++] = (unsigned char)(v & 0xFF); b[(*n)++] = (unsigned char)(v >> 8); }
static void ld_cr(unsigned char *b, int *n, unsigned long *src, unsigned char crmod)
{
    b[(*n)++] = 0x66; b[(*n)++] = 0xA1; put16(b, n, (unsigned int)src);   /* mov eax,[src] */
    b[(*n)++] = 0x0F; b[(*n)++] = 0x22; b[(*n)++] = crmod;               /* mov crN,eax   */
}

/* 버퍼를 짓고 부른다.  ins = 시험 명령 바이트.  EM/TS/OSFXSR 은 이 판 값. */
static void run_ins(const unsigned char *ins, unsigned int len, unsigned int em, unsigned int ts, unsigned int osfxsr)
{
    int n = 0;
    unsigned int i;
    g_cr0v = (g_cr0s & ~0x0CUL) | (em ? 0x04UL : 0UL) | (ts ? 0x08UL : 0UL);
    g_cr4v = (g_cr4s & ~0x0200UL) | (osfxsr ? 0x0200UL : 0UL);
    ld_cr(g_code, &n, &g_cr0v, 0xC0);
    ld_cr(g_code, &n, &g_cr4v, 0xE0);
    for (i = 0; i < len; i++) g_code[n++] = ins[i];
    g_code[n++] = 0xC6; g_code[n++] = 0x06; put16(g_code, &n, (unsigned int)&g_magic); g_code[n++] = 0xA5;
    ld_cr(g_code, &n, &g_cr0s, 0xC0);
    ld_cr(g_code, &n, &g_cr4s, 0xE0);
    g_code[n++] = 0xC3;
    g_ilen = len; g_vec = 0xFF; g_magic = 0;
    call_near_((unsigned int)(void *)g_code);
}

/* 명령 바이트 짓기 — [disp16] 폼은 ModRM mod=00 rm=110 */
static unsigned int mk_m(unsigned char *b, const unsigned char *head, unsigned int hn, unsigned char reg, unsigned int addr)
{
    unsigned int n = 0, i;
    for (i = 0; i < hn; i++) b[n++] = head[i];
    b[n++] = (unsigned char)(0x06 | (reg << 3));
    b[n++] = (unsigned char)(addr & 0xFF); b[n++] = (unsigned char)(addr >> 8);
    return n;
}

static void line_vec(const char *tag, unsigned int em, unsigned int ts, unsigned int osfxsr)
{
    log_str("[simdsem] "); log_str(tag);
    log_str(" em="); log_dec(em); log_str(" ts="); log_dec(ts); log_str(" osfxsr="); log_dec(osfxsr);
    log_str(" vec="); log_hex8(g_vec);
    log_str(g_magic == 0xA5 ? " ok" : " MAGIC-FAIL"); log_nl();
}

static const unsigned char H_MOVUPS[] = { 0x0F, 0x10 };   /* movups xmm,[m] */
static const unsigned char H_AE[]     = { 0x0F, 0xAE };   /* /0 fxsave · /1 fxrstor */

static void set_xmm0(unsigned int addr)        /* OSFXSR=1 에서 movups xmm0,[addr] */
{
    unsigned char b[8]; unsigned int n = mk_m(b, H_MOVUPS, 2, 0, addr);
    run_ins(b, n, 0, 0, 1);
}
static void fxsave_to(unsigned int osfxsr)
{
    unsigned char b[8]; unsigned int n = mk_m(b, H_AE, 2, 0, g_fx);
    run_ins(b, n, 0, 0, osfxsr);
}
static void fxrstor_from(unsigned int osfxsr)
{
    unsigned char b[8]; unsigned int n = mk_m(b, H_AE, 2, 1, g_fx);
    run_ins(b, n, 0, 0, osfxsr);
}

static unsigned long h_(unsigned long h, unsigned int v) { return (h ^ (v & 0xFFu)) * 16777619UL; }
static unsigned long hash_rng(unsigned int lo, unsigned int hi)
{
    unsigned char *p = (unsigned char *)g_fx;
    unsigned long h = 2166136261UL;
    unsigned int i;
    for (i = lo; i < hi; i++) h = h_(h, p[i]);
    return h;
}
static void fill_cc(void) { unsigned char *p = (unsigned char *)g_fx; unsigned int i; for (i = 0; i < 512; i++) p[i] = 0xCC; }
static unsigned long rd32(unsigned int off)
{
    unsigned char *p = (unsigned char *)g_fx + off;
    return (unsigned long)p[0] | ((unsigned long)p[1] << 8) | ((unsigned long)p[2] << 16) | ((unsigned long)p[3] << 24);
}
static void wr32(unsigned int off, unsigned long v)
{
    unsigned char *p = (unsigned char *)g_fx + off;
    p[0] = (unsigned char)v; p[1] = (unsigned char)(v >> 8); p[2] = (unsigned char)(v >> 16); p[3] = (unsigned char)(v >> 24);
}

void main(void)
{
    static const unsigned char PADDB[]  = { 0x0F, 0xFC, 0xC1 };          /* paddb mm0,mm1      */
    static const unsigned char EMMS[]   = { 0x0F, 0x77 };                /* emms               */
    static const unsigned char ADDPS[]  = { 0x0F, 0x58, 0xC1 };          /* addps xmm0,xmm1    */
    static const unsigned char PADDDX[] = { 0x66, 0x0F, 0xFE, 0xC1 };    /* paddd xmm0,xmm1    */
    static const unsigned char PSHUFW[] = { 0x0F, 0x70, 0xC1, 0x1B };    /* pshufw mm0,mm1,1Bh */
    unsigned char b[8];
    unsigned int em, ts, os, n, i;

    g_fx = ((unsigned int)(void *)g_fxraw + 15u) & ~15u;
    g_pa = ((unsigned int)(void *)g_pat + 15u) & ~15u;
    g_pb = ((unsigned int)(void *)g_pbraw + 15u) & ~15u;
    for (i = 0; i < 16; i++) { ((unsigned char *)g_pa)[i] = (unsigned char)(0x11 * (i + 1)); ((unsigned char *)g_pb)[i] = (unsigned char)(0xA0 + i); }
    irq_off();
    g_cr0s = get_cr0_() & ~0x0CUL;             /* 시작 상태: EM · TS 끔 */
    g_cr4s = get_cr4_() & ~0x0200UL;
    install();
    testcpu_arm();
    log_str("[simdsem] begin"); log_nl();

    fxsave_to(1);                              /* g_fx 를 지금의 정상 이미지로 (아래 FXRSTOR 판이 0 이미지를 안 싣게) */

    /* ① 예외 순서 */
    for (em = 0; em < 2; em++) for (ts = 0; ts < 2; ts++) for (os = 0; os < 2; os++) {
        run_ins(PADDB,  sizeof PADDB,  em, ts, os); line_vec("paddb  mm ", em, ts, os);
        run_ins(EMMS,   sizeof EMMS,   em, ts, os); line_vec("emms      ", em, ts, os);
        run_ins(PSHUFW, sizeof PSHUFW, em, ts, os); line_vec("pshufw mm ", em, ts, os);
        run_ins(ADDPS,  sizeof ADDPS,  em, ts, os); line_vec("addps  xmm", em, ts, os);
        run_ins(PADDDX, sizeof PADDDX, em, ts, os); line_vec("paddd  xmm", em, ts, os);
        n = mk_m(b, H_AE, 2, 0, g_fx); run_ins(b, n, em, ts, os); line_vec("fxsave    ", em, ts, os);
        n = mk_m(b, H_AE, 2, 1, g_fx); run_ins(b, n, em, ts, os); line_vec("fxrstor   ", em, ts, os);
    }

    /* ② FXSAVE 가 쓰는 바이트 */
    for (os = 0; os < 2; os++) {
        set_xmm0(g_pa);
        fill_cc();
        fxsave_to(os);
        log_str("[simdsem] fxsave-bytes osfxsr="); log_dec(os);
        log_str(" vec="); log_hex8(g_vec);
        log_str(" fcw="); log_hex16((unsigned int)rd32(0));
        log_str(" mxcsr="); log_hex32(rd32(24));
        log_str(" xmm0-7="); log_hex32(hash_rng(160, 288));
        log_str(" rsv288="); log_hex32(hash_rng(288, 512));
        log_nl();
    }

    /* ③ FXRSTOR — 예약 MXCSR · OSFXSR=0 */
    set_xmm0(g_pa);
    fill_cc();
    fxsave_to(1);                              /* 깨끗한 이미지 (MXCSR 1F80h · XMM0 = A) */
    wr32(24, rd32(24) | 0x80000000UL);         /* 예약 비트 31 */
    set_xmm0(g_pb);                            /* 지금 XMM0 = B */
    fxrstor_from(1);
    log_str("[simdsem] fxrstor-rsv vec="); log_hex8(g_vec);
    fill_cc(); fxsave_to(1);
    log_str(" after mxcsr="); log_hex32(rd32(24)); log_str(" xmm0="); log_hex32(hash_rng(160, 176)); log_nl();

    set_xmm0(g_pa);
    fill_cc();
    fxsave_to(1);                              /* 이미지: XMM0 = A */
    wr32(24, 0x00007F80UL);                    /* RC = 11 (쓰는지 보려고) */
    set_xmm0(g_pb);                            /* 지금 XMM0 = B */
    fxrstor_from(0);                           /* OSFXSR=0 */
    log_str("[simdsem] fxrstor-os0 vec="); log_hex8(g_vec);
    fill_cc(); fxsave_to(1);
    log_str(" after mxcsr="); log_hex32(rd32(24)); log_str(" xmm0="); log_hex32(hash_rng(160, 176)); log_nl();

    /* ④ LDMXCSR / STMXCSR (§c2-mxcsr) — 정한 값 (무작위면 bit 17 을 받는 AMD 호스트와 갈린다) */
    {   static const unsigned char H_LD[] = { 0x0F, 0xAE };
        static const unsigned long V[3] = { 0x00007F80UL, 0x00001F80UL | 0x8000UL /* FZ */, 0x80001F80UL /* 예약 */ };
        unsigned int k;
        for (k = 0; k < 3; k++) {
            unsigned char bb[8];
            fill_cc(); wr32(0, V[k]);
            n = mk_m(bb, H_LD, 2, 2, g_fx); run_ins(bb, n, 0, 0, 1);                  /* ldmxcsr [g_fx] */
            log_str("[simdsem] ldmxcsr "); log_hex32(V[k]); log_str(" vec="); log_hex8(g_vec);
            fill_cc();
            n = mk_m(bb, H_LD, 2, 3, g_fx + 64u); run_ins(bb, n, 0, 0, 1);            /* stmxcsr [g_fx+64] */
            log_str(" stmxcsr="); log_hex32(rd32(64)); log_str(" svec="); log_hex8(g_vec);
            for (em = 0; em < 2; em++) for (os = 0; os < 2; os++) {                  /* 게이트: EM · ¬OSFXSR → #UD */
                n = mk_m(bb, H_LD, 2, 3, g_fx + 64u); run_ins(bb, n, em, 0, os);
                log_str(" g"); log_dec(em); log_dec(os); log_str("="); log_hex8(g_vec);
            }
            n = mk_m(bb, H_LD, 2, 3, g_fx + 64u); run_ins(bb, n, 0, 1, 1);
            log_str(" ts="); log_hex8(g_vec); log_nl();
        }
    }

    /* ⑤ 16 B 메모리 피연산자 (§xmm-r2 — 인라인 빠른 길) — 정렬 폼 (MOVAPS · MOVDQA) 은 어긋나면 #GP 이고 안 쓴다 ·
     *   비정렬 폼 (MOVUPS · MOVDQU) 은 어디서나 · 세그 한계 (FFF9h + 15 > FFFFh) 는 #GP.  읽기는 XMM0 해시 · 쓰기는 버퍼 해시. */
    {   static const unsigned char H_LDA[]  = { 0x0F, 0x28 };         /* movaps  xmm,[m] */
        static const unsigned char H_LDU[]  = { 0x0F, 0x10 };         /* movups  xmm,[m] */
        static const unsigned char H_LDDA[] = { 0x66, 0x0F, 0x6F };   /* movdqa  xmm,[m] */
        static const unsigned char H_LDDU[] = { 0xF3, 0x0F, 0x6F };   /* movdqu  xmm,[m] */
        static const unsigned char H_STA[]  = { 0x0F, 0x29 };         /* movaps  [m],xmm */
        static const unsigned char H_STU[]  = { 0x0F, 0x11 };         /* movups  [m],xmm */
        static const unsigned char H_STDA[] = { 0x66, 0x0F, 0x7F };   /* movdqa  [m],xmm */
        static const unsigned char H_STDU[] = { 0xF3, 0x0F, 0x7F };   /* movdqu  [m],xmm */
        static const struct { const char *tag; const unsigned char *h; unsigned int hn; unsigned int st; } F[8] = {
            { "movaps ld", H_LDA, 2, 0 }, { "movups ld", H_LDU, 2, 0 }, { "movdqa ld", H_LDDA, 3, 0 }, { "movdqu ld", H_LDDU, 3, 0 },
            { "movaps st", H_STA, 2, 1 }, { "movups st", H_STU, 2, 1 }, { "movdqa st", H_STDA, 3, 1 }, { "movdqu st", H_STDU, 3, 1 } };
        static const unsigned int OFS[4] = { 0, 1, 8, 16 };
        unsigned int f, o, r;
        unsigned char *mp, v = 0, mg = 0;
        g_m = ((unsigned int)(void *)g_mraw + 15u) & ~15u;
        mp = (unsigned char *)g_m;
        for (f = 0; f < 8; f++) for (o = 0; o < 4; o++) {
            unsigned long h = 2166136261UL;
            for (r = 0; r < 3; r++) {                                 /* 세 번 — 번역된 뒤의 판도 */
                for (i = 0; i < 48; i++) mp[i] = (unsigned char)(0x37 * i + 0x5B + r);
                set_xmm0(g_pb);
                n = mk_m(b, F[f].h, F[f].hn, 0, g_m + OFS[o]); run_ins(b, n, 0, 0, 1);
                v = g_vec; mg = g_magic;                              /* 아래 fxsave 가 덮기 전에 */
                if (F[f].st) { for (i = 0; i < 48; i++) h = h_(h, mp[i]); }
                else { fill_cc(); fxsave_to(1); h ^= hash_rng(160, 176); }
            }
            log_str("[simdsem] m128 "); log_str(F[f].tag); log_str(" +"); log_dec(OFS[o]);
            log_str(" vec="); log_hex8(v); log_str(" h="); log_hex32(h);
            log_str(mg == 0xA5 ? " ok" : " MAGIC-FAIL"); log_nl();
        }
        for (f = 0; f < 4; f++) {                                     /* 세그 한계 — 읽기만 (쓰기 폼은 폴트 안 나면 DS 끝을 덮는다) */
            n = mk_m(b, F[f].h, F[f].hn, 0, 0xFFF9u); run_ins(b, n, 0, 0, 1);
            log_str("[simdsem] m128 "); log_str(F[f].tag); log_str(" FFF9 vec="); log_hex8(g_vec);
            log_str(g_magic == 0xA5 ? " ok" : " MAGIC-FAIL"); log_nl();
        }
    }

    /* 끝: MXCSR 을 기본값으로 (다음 판에 남기지 않게) */
    fill_cc(); fxsave_to(1); wr32(24, 0x00001F80UL); fxrstor_from(1);

    log_str("[simdsem] end"); log_nl();
    uninstall();
    halt_guest();
}
