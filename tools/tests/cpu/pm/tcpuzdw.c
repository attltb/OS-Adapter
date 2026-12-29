/*
 * tools/tests/cpu/pm/tcpuzdw.c
 *
 * §zdw oracle — CPL3 + PAGING ON + ES·SS·DS all EXPAND-DOWN (B=1, base 0): the
 * Win32-under-Win9x segment shape (Win95's flat data selector: limit 0xD880,
 * access 0xF6).  The JIT puts blocks in that mode (ZD ∧ CPL3 ∧ PG) on a separate
 * «ZD window» that SHARES the user window's page tables except its lowest 16
 * pages, and drops the per-access lower-bound gate: an access at or below the
 * segment limit lands in those empty pages and faults, and the fault handler
 * marks it as a gate failure so the canonical slow path (`mem_get`) decides
 * #GP / #SS exactly (docs/cpu/DESIGN-SHADOW-PT.md §9).  ZD needs limit ≤ 0xFFFF
 * for that (bigger limits are the general class — gated).
 *
 * ★Why a class of its own.  No other oracle runs ring 3 with paging on and ALL
 * THREE of ES/SS/DS expand-down: tcpusegp is CPL0 (ES only), tcpusslu runs PG
 * off, tcpumemu uses a flat expand-up user selector.  Without this class the
 * gate-less path — and every fallback it can take (window fill, low-page fault,
 * device-page patch to the gated non-window stub, flat-guard exit on a segment
 * reload) — is reached by no gate at all.
 *
 * Scaffold = tcpumemu (32-bit TSS + outer IRETD to ring 3 + per-vector ring-0
 * capture stubs that jmp to recover).  Paging: low 4 MB identity USER, plus the
 * test page aliased at linear 0x300000 (T_LIN) so a VALID high offset exists
 * regardless of where DOS loaded the COM.  ★No ring-3 WRITE ever targets low
 * memory: write forms probe only «below the limit» (fault — nothing written), the
 * T page, and the 4 GB wrap (fault).  Low VALID offsets (limit+1, 0xFFF0) are
 * READ-only and their values are NOT folded (DOS memory differs between legs) —
 * only the fault decision is.
 *
 * Per case (PRNG): limit L of the DS/ES/SS selector (0x0FFF / 0xD880 / 0xFFFF /
 * 0x10000 — the last is NOT ZD with the §zdw window on), probe offset kind, EAX
 * value, T page contents.  Fold = vector + error code (+ CR2 for #PF) + for
 * T-page probes the loaded value and the T dword the write would hit.
 */
#include "testcpu_common.h"   /* e9 logging, PRNG, fold */

extern unsigned short read_cs(void);
#pragma aux read_cs = "mov ax, cs" value [ax] modify exact [ax];
extern void load_tr(unsigned short s);
#pragma aux load_tr = 0x0F 0x00 0xD8 parm [ax] modify exact [ax];

#define SEL_CODE0  0x08    /* code16 CPL0                                  */
#define SEL_DATA0  0x10    /* data16 CPL0 — C stack / DS                   */
#define SEL_STK32  0x18    /* data32 FLAT B=1 DPL0 — ring-0 stack          */
#define SEL_CODE3  0x23    /* code16 DPL3                                  */
#define SEL_FLAT3  0x2B    /* data32 FLAT B=1 DPL3 — ring-3 FS (records)   */
#define SEL_TSS    0x30    /* 32-bit TSS                                   */
#define SEL_ZD0    0x3B    /* GDT[7..10] | RPL3 — expand-down B=1 DPL3     */
#define NZD        4
#define NIDT       0x48
#define T_LIN      0x00300000ul   /* test page alias (PTE[0x300]) */

static const unsigned long g_lims[NZD] = { 0x00FFFul, 0x0D880ul, 0x0FFFFul, 0x10000ul };

static unsigned char  g_gdt[11 * 8];
static unsigned char  g_idt[NIDT * 8];
static unsigned char  g_gdtr[6], g_idtr[6], g_idtr_real[6];
static unsigned char  g_tss[104];
static unsigned long  g_linbase;

static unsigned char  g_stkA[256];
static unsigned char  g_stk0[256];

static unsigned char  g_pdblock[8192], g_ptblock[8192], g_testblock[8192];
static unsigned long  g_pd_lin, g_pt_lin, g_test_lin;
static unsigned char *g_pt;
static unsigned char *g_test;             /* aligned test page (C view)   */
static unsigned char  g_pgon[48], g_pgoff[24];

/* per-case inputs — ring 3 reads them through CS (code16 DPL3 is readable) */
static unsigned long  g_espA, g_esp3, g_seed_fld, g_ss3;
static unsigned short g_zsel, g_zsel2;
static unsigned long  g_off, g_eax;
static unsigned long  g_val;               /* ring-3 result (written via FS)  */

static unsigned short g_saved_sp;
static unsigned short g_pmfvec, g_pmferr;
static unsigned long  g_pmfcr2;
static unsigned long  g_results[48];
static unsigned g_sweep, g_count;
static unsigned char  g_kind_cur;          /* offset kind of the current case */

static void w16(unsigned char *p, unsigned v) { p[0] = (unsigned char)(v & 0xFF); p[1] = (unsigned char)(v >> 8); }
static void w32(unsigned char *p, unsigned long v)
{ p[0]=(unsigned char)v; p[1]=(unsigned char)(v>>8); p[2]=(unsigned char)(v>>16); p[3]=(unsigned char)(v>>24); }
static unsigned long r32(const unsigned char *p)
{ return (unsigned long)p[0] | ((unsigned long)p[1] << 8) | ((unsigned long)p[2] << 16) | ((unsigned long)p[3] << 24); }

static void set_desc(unsigned char *d, unsigned long base, unsigned long limit,
                     unsigned char access, unsigned char flags)
{
    d[0] = (unsigned char)(limit & 0xFF);        d[1] = (unsigned char)((limit >> 8) & 0xFF);
    d[2] = (unsigned char)(base & 0xFF);         d[3] = (unsigned char)((base >> 8) & 0xFF);
    d[4] = (unsigned char)((base >> 16) & 0xFF); d[5] = access;
    d[6] = (unsigned char)((flags & 0xF0) | ((limit >> 16) & 0x0F));
    d[7] = (unsigned char)((base >> 24) & 0xFF);
}
static void set_gate(unsigned char *g, unsigned short off, unsigned short sel, unsigned char type)
{
    g[0] = (unsigned char)(off & 0xFF);  g[1] = (unsigned char)(off >> 8);
    g[2] = (unsigned char)(sel & 0xFF);  g[3] = (unsigned char)(sel >> 8);
    g[4] = 0; g[5] = type; g[6] = 0; g[7] = 0;
}
static void put_pseudo(unsigned char *p, unsigned long limit, unsigned long linbase)
{
    p[0] = (unsigned char)(limit & 0xFF);           p[1] = (unsigned char)(limit >> 8);
    p[2] = (unsigned char)(linbase & 0xFF);         p[3] = (unsigned char)((linbase >> 8) & 0xFF);
    p[4] = (unsigned char)((linbase >> 16) & 0xFF); p[5] = (unsigned char)((linbase >> 24) & 0xFF);
}

/* ---- handlers + recover (as tcpumemu; error code captured for 8,10..14,17) -- */
/* ★코드는 «쓰는 변수와 다른 페이지» 에 — 같은 4 KB 에 케이스마다 쓰는 변수가 있으면 매 케이스가 SMC 가 되어 JIT 의 보통 블록
 *   길 (§zdw 가 바꾼 길) 을 거의 안 탄다 (첫 판: 시험 전체에서 ZDW 자리 7 개).  시나리오 · 처리기 코드를 4 KB 정렬 구역에 몰고 앞뒤를 비운다. */
#define SCN_SZ 176
static unsigned char  g_codebuf[43 * SCN_SZ + 1200 + 4 * 4096];   /* 43 = NFORMS · 뒤에 도우미 페이지 (g_code + 0x4000) */
static unsigned char *g_help;              /* 도우미 페이지 — [0] = ret (링 3 이 실행) · +0x800 = 쓰기 과녁 */
static unsigned char *g_code;              /* 4 KB 정렬 (선형) 구역 시작 */
static unsigned char *g_hbuf;
static int            g_hn;
static unsigned short g_recover;
static unsigned short g_fault_off[32];
static void hb(unsigned char v) { g_hbuf[g_hn++] = v; }
static void hw(unsigned v)      { hb((unsigned char)(v & 0xFF)); hb((unsigned char)(v >> 8)); }

static void build_handlers(void)
{
    int v;
    unsigned base = (unsigned)(void *)g_hbuf;
    g_hn = 0;
    g_recover = (unsigned short)(base + g_hn);
    if (g_sweep) { hb(0xE6); hb(0xE9); }             /* out 0xE9,al  END marker   */
    hb(0xB8); hw(SEL_DATA0);                         /* mov ax,SEL_DATA0          */
    hb(0x8E); hb(0xD8); hb(0x8E); hb(0xC0);          /* mov ds,ax ; mov es,ax     */
    hb(0x8E); hb(0xE0); hb(0x8E); hb(0xE8);          /* mov fs,ax ; mov gs,ax     */
    hb(0x8E); hb(0xD0);                              /* mov ss,ax                 */
    hb(0x8B); hb(0x26); hw((unsigned)(void *)&g_saved_sp);  /* mov sp,[g_saved_sp] */
    hb(0x5B); hb(0x5F); hb(0x5E); hb(0x5D);          /* pop bx; di; si; bp        */
    hb(0xFC); hb(0xC3);                              /* cld; ret                  */
    for (v = 0; v < 32; v++) {
        int rel;
        g_fault_off[v] = (unsigned short)(base + g_hn);
        hb(0xB8); hw(SEL_DATA0);                     /* mov ax,SEL_DATA0          */
        hb(0x8E); hb(0xD8);                          /* mov ds,ax                 */
        hb(0xC7); hb(0x06); hw((unsigned)(void *)&g_pmfvec); hw((unsigned)v);
        if (v == 8 || (v >= 10 && v <= 14) || v == 17) {
            hb(0x67); hb(0x8B); hb(0x04); hb(0x24);  /* mov ax,[esp]  (error code low word) */
            hb(0xA3); hw((unsigned)(void *)&g_pmferr);
        }
        if (v == 14) {
            hb(0x0F); hb(0x20); hb(0xD0);            /* mov eax,cr2               */
            hb(0x66); hb(0xA3); hw((unsigned)(void *)&g_pmfcr2);
        }
        rel = (int)g_recover - (int)(base + g_hn + 3);
        hb(0xE9); hw((unsigned)rel);                 /* jmp recover               */
    }
}

/* ---- forms ----------------------------------------------------------------
 * op: 0 r8 · 1 r16 · 2 r32 · 3 w8 · 4 w32 · 5 add [m],eax (RMW) · 6 es:r32 · 7 es:w32 ·
 *     8 ss:r32 · 9 ss:w32 · 10 movsd (ES:EDI=probe ← DS:ESI=T) · 11 lodsd (DS:ESI=probe) ·
 *     12 push eax (ESP=probe) · 13 pop eax (ESP=probe) · 14 dev-then-probe read (same site:
 *     first 0xA0000 = VGA device → window fault «ours» → the site is patched to the gated
 *     non-window stub; then the probe) · 15 DS reload inside the block, then r32
 * wr: the form writes (probe kinds restricted to fault / T / wrap).                         */
typedef struct { const char *tag; unsigned char op, wr; } form_t;
static const form_t g_forms[] = {
    { "zd_r8",   0, 0 }, { "zd_r16",  1, 0 }, { "zd_r32",  2, 0 },
    { "zd_w8",   3, 1 }, { "zd_w32",  4, 1 }, { "zd_rmw",  5, 1 },
    { "zd_esr",  6, 0 }, { "zd_esw",  7, 1 }, { "zd_ssr",  8, 0 }, { "zd_ssw",  9, 1 },
    { "zd_movs",10, 1 }, { "zd_lods",11, 0 }, { "zd_push",12, 1 }, { "zd_pop", 13, 0 },
    { "zd_devx",14, 0 }, { "zd_reld",15, 0 },
    /* 다른 명령 꼴 — §stub2 자리 말고 B 판 (창 꼬리) 길로 갈 수 있는 것들 */
    { "zd_mvzx",16, 0 }, { "zd_cmp", 17, 0 }, { "zd_addr",18, 0 },
    { "zd_inc", 19, 1 }, { "zd_movi",20, 1 }, { "zd_xchg",21, 1 },
    /* 장치 뒤 같은 자리 (고친 판의 하한) — 명령 꼴별 */
    { "zd_dvzx",22, 0 }, { "zd_dvcm",23, 0 }, { "zd_dvad",24, 0 },
    /* 장치 뒤 같은 자리 — proc 레시피 (jpr) 길로 가는 꼴: RMW · inc · LODS (자리 전용 판정 · 물러서기 스텁의 §zdw 서두) */
    { "zd_dvrm",25, 1 }, { "zd_dvin",26, 1 }, { "zd_dvls",27, 0 },
    /* 장치 뒤 같은 자리 — 그 밖의 명령 꼴 (어느 접근 길로 가든 고친 판의 하한을 문다) */
    { "zd_dvts",28, 0 }, { "zd_dvsx",29, 0 }, { "zd_dvim",30, 0 }, { "zd_dvbt",31, 0 },
    { "zd_dvxr",32, 1 }, { "zd_dvsh",33, 1 }, { "zd_dvng",34, 1 }, { "zd_dvxa",35, 1 },
    { "zd_dvcx",36, 1 }, { "zd_dvst",37, 1 }, { "zd_dvph",38, 0 }, { "zd_dvb8",39, 0 },
    /* «코드 페이지에 쓰기» 뒤 같은 자리 — 링 3 이 한 번 실행한 다른 페이지 (도우미) 의 빈 곳에 `mov [m], bh` (W1 kernel32 의 꼴:
     *   SMC 보호 폴트 → 자리 전용 판정으로 고침 · §zdw 서두가 하한을 문다) · 그 뒤 하한 아래 */
    { "zd_smcb",40, 1 }, { "zd_smcd",41, 1 },
    /* 장치 뒤 같은 자리 `mov [m], bh` — 자리 전용 판정의 «빠른 장치 판정» 이 게이트 실패 (상위 1…1) 를 «통과» 로 읽던 결함을 문다
     *   (§zdw 와 무관하게 있던 것 · 2026-11-11 고침) */
    { "zd_dvbh",42, 1 },
};
#define NFORMS (int)(sizeof(g_forms) / sizeof(g_forms[0]))

#define g_scn_f(f) (g_code + (unsigned)(f) * SCN_SZ)
static unsigned char *g_sb;
static int            g_sn;
static void se(unsigned char v) { g_sb[g_sn++] = v; }
static void sw(unsigned v)      { se((unsigned char)(v & 0xFF)); se((unsigned char)(v >> 8)); }
static void sd(unsigned long v)
{ se((unsigned char)v); se((unsigned char)(v >> 8)); se((unsigned char)(v >> 16)); se((unsigned char)(v >> 24)); }

/* 같은 자리 접근 몸 (devx 의 sub) — 0 mov eax,[ebx] · 1 movzx eax,word [ebx] · 2 cmp [ebx],eax · 3 add eax,[ebx] ·
 *   4 add [ebx],eax · 5 inc dword [ebx] · 6 lodsd (esi ← ebx) */
static void emit_subbody(unsigned char b)
{
    switch (b) {
    case 1:  se(0x66); se(0x67); se(0x0F); se(0xB7); se(0x03); break;
    case 2:  se(0x66); se(0x67); se(0x39); se(0x03); break;
    case 3:  se(0x66); se(0x67); se(0x03); se(0x03); break;
    case 4:  se(0x66); se(0x67); se(0x01); se(0x03); break;
    case 5:  se(0x66); se(0x67); se(0xFF); se(0x03); break;
    case 6:  se(0x66); se(0x89); se(0xDE); se(0x66); se(0x67); se(0xAD); break;
    case 7:  se(0x66); se(0x67); se(0x85); se(0x03); break;                /* test [ebx],eax      */
    case 8:  se(0x66); se(0x67); se(0x0F); se(0xBF); se(0x03); break;      /* movsx eax,word [ebx] */
    case 9:  se(0x66); se(0x67); se(0x0F); se(0xAF); se(0x03); break;      /* imul eax,[ebx]      */
    case 10: se(0x66); se(0x67); se(0x0F); se(0xA3); se(0x03); break;      /* bt [ebx],eax        */
    case 11: se(0x66); se(0x67); se(0x31); se(0x03); break;                /* xor [ebx],eax       */
    case 12: se(0x66); se(0x67); se(0xD1); se(0x23); break;                /* shl dword [ebx],1   */
    case 13: se(0x66); se(0x67); se(0xF7); se(0x1B); break;                /* neg dword [ebx]     */
    case 14: se(0x66); se(0x67); se(0x0F); se(0xC1); se(0x03); break;      /* xadd [ebx],eax      */
    case 15: se(0x66); se(0x67); se(0x0F); se(0xB1); se(0x0B); break;      /* cmpxchg [ebx],ecx   */
    case 16: se(0x67); se(0x0F); se(0x94); se(0x03); break;                /* setz byte [ebx]     */
    case 17: se(0x66); se(0x67); se(0xFF); se(0x33); se(0x66); se(0x58); break;   /* push dword [ebx] ; pop eax */
    case 19: se(0x67); se(0x88); se(0x3B); break;                          /* mov [ebx],bh        */
    case 20: se(0x67); se(0x88); se(0x33); break;                          /* mov [ebx],dh        */
    case 18: se(0x67); se(0x8A); se(0x03); break;                          /* mov al,[ebx]        */
    default: se(0x66); se(0x67); se(0x8B); se(0x03); break;
    }
}
static void emit_devx_at(unsigned char b, unsigned long first)
{
    int c1, c2, j;
    se(0x66); se(0x89); se(0xDA);                                 /* mov edx,ebx       */
    se(0x66); se(0xBB); sd(first);                                /* mov ebx,first     */
    se(0xE8); c1 = g_sn; sw(0);                                   /* call sub          */
    se(0x66); se(0x89); se(0xD3);                                 /* mov ebx,edx       */
    se(0xE8); c2 = g_sn; sw(0);                                   /* call sub          */
    se(0xEB); j = g_sn; se(0);                                    /* jmp over sub      */
    w16(&g_sb[c1], (unsigned)(g_sn - (c1 + 2)));
    w16(&g_sb[c2], (unsigned)(g_sn - (c2 + 2)));
    emit_subbody(b);                                              /* sub: 접근          */
    se(0xC3);                                                     /*      ret          */
    g_sb[j] = (unsigned char)(g_sn - (j + 1));
}
static void emit_devx(unsigned char b) { emit_devx_at(b, 0x000A0000ul); }
/* 도우미 페이지를 한 번 실행 (블록이 서서 SMC 보호가 걸리게) 한 뒤 그 빈 곳에 쓰고 · 같은 자리로 탐침 */
static void emit_smcx(unsigned char b, unsigned base)
{
    se(0xE8); sw((unsigned)((unsigned)(void *)g_help - (base + (unsigned)g_sn + 2u)));   /* call 도우미 (ret) */
    emit_devx_at(b, g_linbase + (unsigned long)(unsigned)(void *)g_help + 0x800ul);
}
static unsigned g_scn_base;
static void emit_payload(unsigned char op)
{
    switch (op) {
    case 0:  se(0x67); se(0x8A); se(0x03); break;                          /* mov al,[ebx]      */
    case 1:  se(0x67); se(0x8B); se(0x03); break;                          /* mov ax,[ebx]      */
    case 2:  se(0x66); se(0x67); se(0x8B); se(0x03); break;                /* mov eax,[ebx]     */
    case 3:  se(0x67); se(0x88); se(0x03); break;                          /* mov [ebx],al      */
    case 4:  se(0x66); se(0x67); se(0x89); se(0x03); break;                /* mov [ebx],eax     */
    case 5:  se(0x66); se(0x67); se(0x01); se(0x03); break;                /* add [ebx],eax     */
    case 6:  se(0x26); se(0x66); se(0x67); se(0x8B); se(0x03); break;      /* mov eax,es:[ebx]  */
    case 7:  se(0x26); se(0x66); se(0x67); se(0x89); se(0x03); break;      /* mov es:[ebx],eax  */
    case 8:  se(0x36); se(0x66); se(0x67); se(0x8B); se(0x03); break;      /* mov eax,ss:[ebx]  */
    case 9:  se(0x36); se(0x66); se(0x67); se(0x89); se(0x03); break;      /* mov ss:[ebx],eax  */
    case 10: se(0x66); se(0xBE); sd(T_LIN + 0x20ul);                       /* mov esi,T+0x20    */
             se(0x66); se(0x89); se(0xDF);                                 /* mov edi,ebx       */
             se(0x66); se(0x67); se(0xA5); break;                          /* movsd             */
    case 11: se(0x66); se(0x89); se(0xDE);                                 /* mov esi,ebx       */
             se(0x66); se(0x67); se(0xAD); break;                          /* lodsd             */
    case 12: se(0x66); se(0x89); se(0xDC);                                 /* mov esp,ebx       */
             se(0x66); se(0x50); break;                                    /* push eax          */
    case 13: se(0x66); se(0x89); se(0xDC);                                 /* mov esp,ebx       */
             se(0x66); se(0x58); break;                                    /* pop eax           */
    case 14: emit_devx(0); break;                                          /* dev then probe, same site */
    case 16: emit_subbody(1); break;                                       /* movzx eax,word [ebx] */
    case 17: emit_subbody(2); break;                                       /* cmp [ebx],eax     */
    case 18: emit_subbody(3); break;                                       /* add eax,[ebx]     */
    case 19: se(0x66); se(0x67); se(0xFF); se(0x03); break;                /* inc dword [ebx]   */
    case 20: se(0x66); se(0x67); se(0xC7); se(0x03); sd(0x13579BDFul); break;   /* mov dword [ebx],imm */
    case 21: se(0x66); se(0x67); se(0x87); se(0x03); break;                /* xchg [ebx],eax    */
    case 22: emit_devx(1); break;
    case 23: emit_devx(2); break;
    case 24: emit_devx(3); break;
    case 25: emit_devx(4); break;
    case 26: emit_devx(5); break;
    case 27: emit_devx(6); break;
    case 28: case 29: case 30: case 31: case 32: case 33: case 34: case 35:
    case 36: case 37: case 38: case 39: emit_devx((unsigned char)(op - 21)); break;
    case 40: emit_smcx(19, g_scn_base); break;
    case 41: emit_smcx(20, g_scn_base); break;
    case 42: emit_devx_at(19, 0x000A0000ul); break;
    case 15: se(0x2E); se(0xA1); sw((unsigned)(void *)&g_zsel2);           /* mov ax,cs:[zsel2] */
             se(0x8E); se(0xD8);                                           /* mov ds,ax         */
             se(0x66); se(0x67); se(0x8B); se(0x03); break;                /* mov eax,[ebx]     */
    }
}

static void build_scenarios(void)
{
    int f;
    for (f = 0; f < NFORMS; f++) {
        unsigned base = (unsigned)(void *)g_scn_f(f);
        int patch;
        g_sb = g_scn_f(f); g_sn = 0;
        se(0x55); se(0x56); se(0x57); se(0x53);                     /* push bp; si; di; bx   */
        se(0x89); se(0x26); sw((unsigned)(void *)&g_saved_sp);      /* mov [g_saved_sp],sp   */
        se(0xB8); sw(SEL_STK32);                                    /* mov ax,SEL_STK32      */
        se(0x8E); se(0xD0);                                         /* mov ss,ax             */
        se(0x66); se(0x8B); se(0x26); sw((unsigned)(void *)&g_espA);
        se(0x66); se(0xFF); se(0x36); sw((unsigned)(void *)&g_seed_fld);
        se(0x66); se(0x9D);                                         /* popfd                 */
        if (g_sweep) { se(0xE6); se(0xE9); }                        /* START marker          */
        se(0x0F); se(0x20); se(0xD8); se(0x0F); se(0x22); se(0xD8); /* mov cr3,cr3 (flush)   */
        se(0x66); se(0xFF); se(0x36); sw((unsigned)(void *)&g_ss3); /* push dword SS3        */
        se(0x66); se(0xFF); se(0x36); sw((unsigned)(void *)&g_esp3);
        se(0x66); se(0xFF); se(0x36); sw((unsigned)(void *)&g_seed_fld);
        se(0x66); se(0x68); sd(SEL_CODE3);
        se(0x66); se(0x68); patch = g_sn; sd(0);
        se(0x66); se(0xCF);                                         /* iretd → ring 3        */
        w32(&g_scn_f(f)[patch], (unsigned long)(base + g_sn));
        /* ring 3 */
        se(0x2E); se(0xA1); sw((unsigned)(void *)&g_zsel);          /* mov ax,cs:[zsel]      */
        se(0x8E); se(0xD8); se(0x8E); se(0xC0);                     /* mov ds,ax ; mov es,ax */
        se(0xB8); sw(SEL_FLAT3); se(0x8E); se(0xE0);                /* mov fs,SEL_FLAT3      */
        se(0x2E); se(0x66); se(0x8B); se(0x1E); sw((unsigned)(void *)&g_off);   /* mov ebx,cs:[off] */
        se(0x2E); se(0x66); se(0xA1); sw((unsigned)(void *)&g_eax);             /* mov eax,cs:[eax] */
        g_scn_base = base;
        emit_payload(g_forms[f].op);
        se(0x64); se(0x67); se(0x66); se(0xA3);                     /* mov fs:[g_val],eax    */
        sd(g_linbase + (unsigned long)(unsigned)(void *)&g_val);
        se(0xCD); se(0x45);                                         /* int 0x45 → recover    */
        se(0xF4);
    }
}

static const unsigned char g_stub_tmpl[] = {
    0xFA, 0x0F, 0x01, 0x16, 0x11, 0x11, 0x0F, 0x01, 0x1E, 0x22, 0x22,
    0x0F, 0x20, 0xC0, 0x0C, 0x01, 0x0F, 0x22, 0xC0, 0xEA, 0x33, 0x33, 0x08, 0x00,
    0xB8, 0x10, 0x00, 0x8E, 0xD8, 0x8E, 0xC0, 0x8E, 0xD0, 0xB8, 0x55, 0x55, 0xFF, 0xD0,
    0x0F, 0x20, 0xC0, 0x24, 0xFE, 0x0F, 0x22, 0xC0, 0xEA, 0x66, 0x66, 0x77, 0x77,
    0x8C, 0xC8, 0x8E, 0xD8, 0x8E, 0xC0, 0x8E, 0xD0, 0x0F, 0x01, 0x1E, 0x88, 0x88, 0xFB, 0xC3,
};
static unsigned char g_stub[96];

static void build_pg(void)
{
    int n = 0;
    g_pgon[n++]=0x66; g_pgon[n++]=0xB8; w32(&g_pgon[n], g_pd_lin); n+=4;   /* mov eax,pd     */
    g_pgon[n++]=0x0F; g_pgon[n++]=0x22; g_pgon[n++]=0xD8;                  /* mov cr3,eax    */
    g_pgon[n++]=0x0F; g_pgon[n++]=0x20; g_pgon[n++]=0xC0;                  /* mov eax,cr0    */
    g_pgon[n++]=0x66; g_pgon[n++]=0x0D; w32(&g_pgon[n], 0x80010000UL); n+=4; /* or PG|WP      */
    g_pgon[n++]=0x0F; g_pgon[n++]=0x22; g_pgon[n++]=0xC0;
    g_pgon[n++]=0xC3;
    n = 0;
    g_pgoff[n++]=0x0F; g_pgoff[n++]=0x20; g_pgoff[n++]=0xC0;
    g_pgoff[n++]=0x66; g_pgoff[n++]=0x25; w32(&g_pgoff[n], 0x7FFEFFFFUL); n+=4;
    g_pgoff[n++]=0x0F; g_pgoff[n++]=0x22; g_pgoff[n++]=0xC0;
    g_pgoff[n++]=0xC3;
}

#define NPRNG 600

/* probe offset kinds: 0 L−1 · 1 L · 2 L+1 (low, read only) · 3 T page · 4 4 GB wrap (0xFFFFFFFD) ·
 *   5 0xFFF0 (low, read only) · 6 L+4 (push: writes [L..L+3] → fault) */
static unsigned long probe_off(unsigned char k, unsigned long L, unsigned char op)
{
    switch (k) {
    case 0: return L - 1ul;
    case 1: return L;
    case 2: return L + 1ul;
    case 3: return (op == 12) ? T_LIN + 0x14ul : T_LIN + 0x10ul;
    case 4: return 0xFFFFFFFDul;
    case 5: return 0xFFF0ul;
    default: return L + 4ul;
    }
}
static unsigned char pick_kind(const form_t *t)
{
    static const unsigned char rk[6] = { 0, 1, 2, 3, 4, 5 };
    static const unsigned char wk[4] = { 0, 1, 3, 4 };
    static const unsigned char pk[4] = { 0, 1, 3, 6 };     /* push */
    static const unsigned char ok[4] = { 0, 1, 2, 3 };     /* pop · devx · reld */
    if (t->op == 12) return pk[prng16() & 3u];
    if (t->op == 13 || t->op == 14 || t->op == 15 || (t->op >= 22 && !t->wr)) return ok[prng16() & 3u];
    if (t->wr) return wk[prng16() & 3u];
    return rk[prng16() % 6u];
}

static void set_case(const form_t *t)
{
    unsigned li = prng16() & 3u, li2 = prng16() & 3u, i;
    unsigned long L = g_lims[li];
    unsigned char k = pick_kind(t);
    g_kind_cur = k;
    g_seed_fld = 0x00000002UL;
    g_espA = g_linbase + (unsigned long)(unsigned)(void *)g_stkA + sizeof(g_stkA) - ((prng16() & 7u) << 2);
    g_esp3 = T_LIN + 0xF00ul - ((prng16() & 7u) << 2);                 /* valid for every limit */
    w32(&g_tss[4], g_linbase + (unsigned long)(unsigned)(void *)g_stk0 + sizeof(g_stk0) - ((prng16() & 7u) << 2));
    g_zsel = (unsigned short)(SEL_ZD0 + (li << 3));
    g_zsel2 = (unsigned short)(SEL_ZD0 + (li2 << 3));
    g_ss3 = (unsigned long)g_zsel;
    g_off = probe_off(k, (t->op == 15) ? g_lims[li2] : L, t->op);
    g_eax = ((unsigned long)prng16() << 16) | prng16();
    for (i = 0; i < 0x40u; i += 2u) w16(&g_test[i], prng16());       /* T page head */
    g_val = 0; g_pmfvec = 0xFFFF; g_pmferr = 0; g_pmfcr2 = 0;
}

static unsigned long fold_case(unsigned long h)
{
    h = fold(h, (unsigned long)g_pmfvec);
    h = fold(h, (unsigned long)g_pmferr);
    h = fold(h, g_pmfcr2);
    if (g_kind_cur == 3) {                       /* T page: value + the dwords a write would hit */
        h = fold(h, g_val);
        h = fold(h, r32(&g_test[0x0C]));
        h = fold(h, r32(&g_test[0x10]));
    }
    return h;
}

static void run_one(int f) { ((void (*)(void))(void *)g_scn_f(f))(); }

void run_suite(void)
{
    int f, i;
    g_rng = 0x5A17D00DUL;
    g_pt = g_ptblock + ((unsigned)(g_pt_lin - g_linbase) - (unsigned)(void *)g_ptblock);
    for (i = 0; i < 1024; i++) w32(&g_pt[i * 4], ((unsigned long)i << 12) | 0x67);
    w32(&g_pt[(unsigned)(T_LIN >> 12) * 4], (g_test_lin & ~0xFFFul) | 0x67);   /* T alias */
    {
        unsigned char *pd = g_pdblock + ((unsigned)(g_pd_lin - g_linbase) - (unsigned)(void *)g_pdblock);
        for (i = 0; i < 1024; i++) w32(&pd[i * 4], 0);
        w32(&pd[0], g_pt_lin | 0x27);
    }
    load_tr(SEL_TSS);
    ((void (*)(void))(void *)g_pgon)();
    for (f = 0; f < NFORMS; f++) {
        if (g_sweep) {
            unsigned n = g_count ? g_count : 8, k;
            for (k = 0; k < n; k++) { set_case(&g_forms[f]); run_one(f); }
        } else {
            unsigned long h = 0x811c9dc5UL;
            unsigned n = g_count ? g_count : NPRNG, k;
            for (k = 0; k < n; k++) { set_case(&g_forms[f]); run_one(f); h = fold_case(h); }
            g_results[f] = h;
        }
    }
    ((void (*)(void))(void *)g_pgoff)();
}

extern void run_suite(void);

static void build_tables(void)
{
    int i;
    g_linbase = ((unsigned long)read_cs()) << 4;
    for (i = 0; i < (int)sizeof(g_gdt); i++) g_gdt[i] = 0;
    set_desc(&g_gdt[1 * 8], g_linbase, 0xFFFFul, 0x9A, 0x00);   /* code16 CPL0          */
    set_desc(&g_gdt[2 * 8], g_linbase, 0xFFFFul, 0x92, 0x00);   /* data16 CPL0          */
    set_desc(&g_gdt[3 * 8], 0ul, 0xFFFFFul, 0x92, 0xC0);        /* data32 FLAT DPL0 B=1 */
    set_desc(&g_gdt[4 * 8], g_linbase, 0xFFFFul, 0xFA, 0x00);   /* code16 DPL3          */
    set_desc(&g_gdt[5 * 8], 0ul, 0xFFFFFul, 0xF2, 0xC0);        /* data32 FLAT DPL3 B=1 */
    set_desc(&g_gdt[6 * 8], g_linbase + (unsigned)(void *)g_tss,
             (unsigned long)(sizeof(g_tss) - 1), 0x89, 0x00);   /* 32-bit TSS           */
    for (i = 0; i < NZD; i++)                                   /* expand-down data DPL3 B=1 (byte granular) */
        set_desc(&g_gdt[(7 + i) * 8], 0ul, g_lims[i], 0xF6, 0x40);
    for (i = 0; i < (int)sizeof(g_tss); i++) g_tss[i] = 0;
    w16(&g_tss[8], SEL_STK32);
    g_pd_lin   = (g_linbase + (unsigned)(void *)g_pdblock   + 0xFFFul) & ~0xFFFul;
    g_pt_lin   = (g_linbase + (unsigned)(void *)g_ptblock   + 0xFFFul) & ~0xFFFul;
    g_test_lin = (g_linbase + (unsigned)(void *)g_testblock + 0xFFFul) & ~0xFFFul;
    g_test = g_testblock + ((unsigned)(g_test_lin - g_linbase) - (unsigned)(void *)g_testblock);
    {   unsigned long cl = (g_linbase + (unsigned)(void *)g_codebuf + 0xFFFul) & ~0xFFFul;
        g_code = g_codebuf + (unsigned)(cl - g_linbase - (unsigned)(void *)g_codebuf);
        g_hbuf = g_code + NFORMS * SCN_SZ;
        g_help = g_code + 0x4000u; g_help[0] = 0xC3; }
    build_pg();
    put_pseudo(g_gdtr, sizeof(g_gdt) - 1, g_linbase + (unsigned)(void *)g_gdt);
    put_pseudo(g_idtr, sizeof(g_idt) - 1, g_linbase + (unsigned)(void *)g_idt);
    put_pseudo(g_idtr_real, 0x3FFul, 0ul);
}

static void build_idt(void)
{
    int i;
    for (i = 0; i < (int)sizeof(g_idt); i++) g_idt[i] = 0;
    for (i = 0; i < 32; i++) set_gate(&g_idt[i * 8], g_fault_off[i], SEL_CODE0, 0x8E);
    set_gate(&g_idt[0x45 * 8], g_recover, SEL_CODE0, 0xEE);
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

/* ★식히기 — COM 이 올라온 물리 페이지에서는 바로 전까지 FreeDOS 코드가 자기 페이지를 고쳐 쓰며 돌았다 (JIT 레그는 부팅부터 JIT).
 *   그 기록으로 JIT 이 그 페이지를 «SMC 로 뜨거운 페이지» (2 초 = SMC 세대 20) 로 보고 창 없이 번역하는데, 시험이 게스트 시간을
 *   멈추면 세대 시계도 멈춰 끝까지 안 식는다 — 그러면 §zdw 의 창 길을 거의 안 탄다 (첫 판: ZDW 모드 블록 26 중 창 판 3).
 *   그래서 시간을 멈추기 «전» 에 VM 출구 없는 순수 CPU 루프 (≈ 40 억 회) 로 식힌다 (두 레그 다 같은 일 · 결과와 무관). */
extern void cool_spin(void);
#pragma aux cool_spin = "mov dx, 60000" "L1: xor cx, cx" "L2: loop L2" "dec dx" "jnz L1" modify exact [cx dx];
extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];
#define PIC1_IMR 0x21
#define PIC2_IMR 0xA1

void main(void)
{
    int i;
    unsigned cfg;
    unsigned char imr1_save, imr2_save;
    irq_off();
    imr1_save = in_byte(PIC1_IMR); imr2_save = in_byte(PIC2_IMR);
    out_byte(PIC1_IMR, 0xFF); out_byte(PIC2_IMR, 0xFF);
    cool_spin();                                 /* 시간이 흐르는 동안 (BREAK · TSC 멈춤 «전») */
    out_word(DBG_IODEBUG, DBG_BREAK_CMD);
    out_word(DBG_IODEBUG, DBG_TSC_PAUSE_CMD);
    cfg = in_word(DBG_IODEBUG);
    g_sweep = (cfg >> 15) & 1u;
    g_count = cfg & 0x7FFFu;
    build_tables();
    build_handlers();
    build_scenarios();
    build_idt();
    build_stub();
    e9s("[testcpu] begin n="); e9hex(NFORMS, 2);
    e9s(g_sweep ? " sweep count=" : " cksum count=");
    e9hex(g_count ? g_count : (g_sweep ? 8u : (unsigned)NPRNG), 4); e9c('\n');
    ((void (*)(void))(void *)g_stub)();
    if (!g_sweep) {
        for (i = 0; i < NFORMS; i++) {
            e9s("[testcpu] "); e9s(g_forms[i].tag); e9s(" cksum=");
            e9hex(g_results[i], 8); e9c('\n');
        }
    }
    e9s("[testcpu] end\n");
    out_word(DBG_IODEBUG, DBG_TSC_RESUME_CMD);
    out_byte(PIC1_IMR, imr1_save); out_byte(PIC2_IMR, imr2_save);
    irq_on();
}
