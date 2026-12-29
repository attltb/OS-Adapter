/*
 * tools/tests/cpu/pm/tcputspf.c
 *
 * 태스크 스위치 «커밋 뒤» 서술자 읽기의 페이지 없음 — JIT §tss-switch (handlers.c
 * tss_post_desc_fault).  커밋 뒤 LDT·SS·CS·데이터 세그 서술자를 읽다가 페이지가 없으면
 * #PF (오류 코드 0 = 슈퍼바이저 읽기 · P=0, CR2 = 빠진 선형) 이고, 새 태스크 문맥에서 전달된다.
 * #TS 는 한도·타입·P 비트 검사 몫이다.  정본 셋이 같다: Bochs fetch_raw_descriptor2 →
 * system_read_qword · 86Box readmemw(0, …) · QEMU cpu_ldl_kernel_ra.
 *
 *   · jmp_ldt_pf — 새 TSS 의 CS/SS/DS/ES 가 LDT(TI=1)를 가리키고 LDT base 가 매핑 안 된
 *     페이지(PDE[1]=0) → #PF CR2 = LDT base + 8
 *   · jmp_gdt_pf — 새 TSS 의 LDT 셀렉터가 가리키는 GDT 항목 자체가 매핑 안 된 페이지 → #PF
 *     CR2 = 그 항목 (CWSDPMI 위 IVAN 이 낸 모양: 클라이언트가 자기 GDT 페이지를 지웠다)
 *
 * 골든: KVM 의 태스크 스위치 에뮬레이터는 두 경우 모두 스위치를 아예 안 한다 (jmp 가 NOP —
 * 실측 2026-10-21, tcputss 에 넣어 HV 레그가 TR·CR0.TS·busy 를 그대로 둔 것을 봤다).  그래서
 * HV 대조가 아니라 JIT 레그 자기검사다 — 정답은 위 정본 셋의 일치.
 *
 * #PF 는 IDT 태스크 게이트로 핸들러 태스크 H 가 받는다 — 반쯤 적재된 새 태스크의 SS 로
 * 스택을 쓰면 오라클마다 갈리므로 깨끗한 스택을 가진 태스크로 받는다.  H 는 vec·오류 코드·
 * CR2·백링크(= 폴트 난 태스크)·폴트 태스크의 저장 EIP 를 적고 회복으로 간다.
 *
 * 뼈대(장면 · 회복 · PM 진입 스텁)는 tcputss.c 와 같다.
 */
#include "testcpu_common.h"

extern unsigned short read_cs(void);
#pragma aux read_cs = "mov ax, cs" value [ax] modify exact [ax];

#define SEL_CODE0   0x08
#define SEL_DATA0   0x10
#define SEL_STK32   0x18
#define SEL_TSS_A   0x20
#define SEL_TSS_B   0x28
#define SEL_TSS_C   0x30   /* 286 TSS */
#define SEL_TGATE_B 0x38   /* GDT 태스크 게이트 → TSS_B */
#define SEL_TSS_LIM 0x40   /* limit 0x66 → #TS */
#define SEL_TSS_NP  0x48   /* P=0 → #NP */
#define SEL_TSS_B3  0x50   /* DPL3 avail 386 TSS */
#define SEL_CODE3   0x5B
#define SEL_STK3    0x63
#define SEL_TSS_BAD 0x68   /* image EIP > CS.limit → 커밋 뒤 #GP(0) */
#define SEL_TSS_A16 0x70   /* 286 TSS «현재» — 16→16 스위치용 (★KVM 골든은 새 TSS 타입으로 저장 포맷까지 정하므로 32↔16 혼합은 오라클이 못 된다) */
#define SEL_TSS_P   0x78   /* 새 태스크: CS/SS/DS → LDT_PF (매핑 안 된 페이지) */
#define SEL_TSS_Q   0x80   /* 새 태스크: LDT 셀렉터 = g_sel_far (GDT 항목이 매핑 안 된 페이지) */
#define SEL_TSS_H   0x88   /* #PF 핸들러 태스크 (IDT[14] 태스크 게이트) */
#define SEL_LDT_PF  0x90   /* LDT, base = LIN_UNMAPPED */
#define SEL_LDT_IN  0x0C   /* LDT 안 1 번 · RPL 0 */
#define LIN_UNMAPPED 0x00400000UL   /* PDE[1] = 0 */
#define NGDT        19
#define NIDT        0x48
#define VEC_TG      0x46   /* IDT 태스크 게이트 (INT n) */

static unsigned char  g_gdt[NGDT * 8];
static unsigned char  g_idt[NIDT * 8];
static unsigned char  g_gdtr[6], g_idtr[6], g_idtr_real[6];
static unsigned char  g_tssA[128], g_tssB[128], g_tssC[128], g_tssB3[128], g_tssBad[128], g_tssA16[128];
static unsigned char  g_tssP[128], g_tssQ[128], g_tssH[128], g_stkH[256];
/* jmp_gdt_pf: GDT 사본을 정렬 페이지의 «끝 0x100 바이트» 에 두고 그 다음 페이지(구멍)를 비운다 —
 * 셀렉터 GDT2_FAR 의 항목이 정확히 구멍 첫 8 바이트.  블록 12KB = 정렬 페이지 + 구멍 페이지가 다 안에. */
#define GDT2_FAR    0x0100
static unsigned char  g_gdt2block[12288];
static unsigned char *g_gdt2;             /* near 포인터 (사본 자리) */
static unsigned char  g_gdtr_big[6];      /* lgdt: base = 사본 · 한도 0xFFFF */
static unsigned short g_sel_far = GDT2_FAR;
/* 페이지 테이블 (4KB 정렬은 넉넉히 잡은 블록 안에서 — tcpupf 와 같다) */
static unsigned char  g_pdblock[8192], g_ptblock[8192];
static unsigned long  g_pd_lin, g_pt_lin, g_hole_lin, g_gdt2_lin;
static unsigned char  g_pgon[32], g_pgoff[32];
static unsigned long  g_linbase;
static unsigned char  g_stkA[256], g_stkB[256], g_stkC[256], g_stk0[256], g_stk3[256];
static unsigned short g_saved_sp;

/* 패드(목적지) 관측 */
static unsigned long  g_cB_eax, g_cB_edi, g_cB_efl, g_cB_err;
static unsigned short g_cB_tr, g_cB_ldt, g_cB_cr0, g_cB_link, g_cB_sp, g_cB_ss;
static unsigned char  g_cB_busyA, g_cB_busyB;
static unsigned short g_cC_ax, g_cC_di, g_cC_fl, g_cC_tr;
static unsigned char  g_cC_busyA, g_cC_busyC;
/* 복귀 뒤(A) 관측 */
static unsigned long  g_cA_eax, g_cA_edi, g_cA_efl, g_cA_beip, g_cA_befl, g_cA_beax, g_cA_aefl, g_cA_aecx;
static unsigned short g_cA_tr, g_cA_cr0, g_cA_link, g_cA_blink, g_cA_sp;
static unsigned char  g_cA_busyA, g_cA_busyB, g_cA_busyC;
static unsigned short g_pmfvec, g_pmferr;
static unsigned long  g_pfcr2, g_cH_peip;  /* 핸들러 태스크 H 의 관측: CR2 · 폴트 난 태스크의 저장 EIP */
static unsigned short g_cH_link;           /* H 의 백링크 = 폴트 난 태스크 */
static unsigned char  g_retkind;          /* 패드 B 의 복귀: 0 jmp A · 1 iret · 2 pop err + EIP+2 + iret */
static unsigned long  g_results[16];
static unsigned g_sweep, g_count;
static unsigned long  g_seed_eax, g_seed_edi;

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
{
    p[0]=(unsigned char)(limit&0xFF);           p[1]=(unsigned char)(limit>>8);
    p[2]=(unsigned char)(linbase&0xFF);         p[3]=(unsigned char)((linbase>>8)&0xFF);
    p[4]=(unsigned char)((linbase>>16)&0xFF);   p[5]=(unsigned char)((linbase>>24)&0xFF);
}
static unsigned lin_of(void *p) { return (unsigned)p; }   /* DATA0/CODE0 base = linbase → near offset */

/* ---- 코드 버퍼: 핸들러 · 패드 · 회복 --------------------------------- */
static unsigned char  g_hbuf[2048];
static int            g_hn;
static unsigned short g_capture;         /* INT 0x45 (ring 3 → ring 0): A 쪽 관측 뒤 회복 */
static unsigned short g_padB, g_padC, g_padH, g_recover, g_captA;
static unsigned short g_fault_off[32];

static void hb(unsigned char v) { g_hbuf[g_hn++] = v; }
static void hw(unsigned v)      { hb((unsigned char)(v&0xFF)); hb((unsigned char)(v>>8)); }
static void hd(unsigned long v) { hw((unsigned)(v & 0xFFFF)); hw((unsigned)(v >> 16)); }

/* 공용 «A 쪽 관측» 조각 — 장면 끝과 INT 0x45 캡처 둘이 부른다 (near call). */
static void emit_captA(void)
{
    g_captA = (unsigned short)(lin_of(g_hbuf) + g_hn);
    hb(0xB8); hw(SEL_DATA0); hb(0x8E); hb(0xD8);                 /* mov ax,DATA0; mov ds,ax */
    hb(0x66); hb(0xA3); hw(lin_of(&g_cA_eax));                   /* mov [cA_eax],eax */
    hb(0x66); hb(0x89); hb(0x3E); hw(lin_of(&g_cA_edi));         /* mov [cA_edi],edi */
    hb(0x66); hb(0x9C); hb(0x66); hb(0x8F); hb(0x06); hw(lin_of(&g_cA_efl));   /* pushfd; pop dword [cA_efl] */
    hb(0x0F); hb(0x00); hb(0xC8); hb(0xA3); hw(lin_of(&g_cA_tr));            /* str ax; mov [cA_tr],ax */
    hb(0x0F); hb(0x01); hb(0xE0); hb(0xA3); hw(lin_of(&g_cA_cr0));           /* smsw ax; mov [cA_cr0],ax */
    hb(0xA0); hw(lin_of(&g_gdt[SEL_TSS_A + 5])); hb(0xA2); hw(lin_of(&g_cA_busyA));
    hb(0xA0); hw(lin_of(&g_gdt[SEL_TSS_B + 5])); hb(0xA2); hw(lin_of(&g_cA_busyB));
    hb(0xA0); hw(lin_of(&g_gdt[SEL_TSS_C + 5])); hb(0xA2); hw(lin_of(&g_cA_busyC));
    hb(0xA1); hw(lin_of(&g_tssA[0]));  hb(0xA3); hw(lin_of(&g_cA_link));      /* A 백링크 */
    hb(0xA1); hw(lin_of(&g_tssB[0]));  hb(0xA3); hw(lin_of(&g_cA_blink));     /* B 백링크 */
    hb(0x66); hb(0xA1); hw(lin_of(&g_tssB[0x20])); hb(0x66); hb(0xA3); hw(lin_of(&g_cA_beip));
    hb(0x66); hb(0xA1); hw(lin_of(&g_tssB[0x24])); hb(0x66); hb(0xA3); hw(lin_of(&g_cA_befl));
    hb(0x66); hb(0xA1); hw(lin_of(&g_tssB[0x28])); hb(0x66); hb(0xA3); hw(lin_of(&g_cA_beax));
    hb(0x66); hb(0xA1); hw(lin_of(&g_tssA[0x24])); hb(0x66); hb(0xA3); hw(lin_of(&g_cA_aefl));   /* A 의 저장 EFLAGS·ECX (INT/CALL 스위치가 적은 것) */
    hb(0x66); hb(0xA1); hw(lin_of(&g_tssA[0x2C])); hb(0x66); hb(0xA3); hw(lin_of(&g_cA_aecx));
    hb(0xC3);                                                    /* ret */
}

static void build_handlers(void)
{
    int v, jrel;
    unsigned base = lin_of(g_hbuf);
    int l_err, l_iret, fix1, fix2;

    emit_captA();

    /* ── 패드 B (386 TSS 목적지, CPL0, CS=CODE0) ── */
    g_padB = (unsigned short)(base + g_hn);
    hb(0x66); hb(0xA3); hw(lin_of(&g_cB_eax));                   /* mov [cB_eax],eax */
    hb(0x66); hb(0x89); hb(0x3E); hw(lin_of(&g_cB_edi));         /* mov [cB_edi],edi */
    hb(0x66); hb(0x9C); hb(0x66); hb(0x8F); hb(0x06); hw(lin_of(&g_cB_efl));   /* pushfd; pop dword */
    hb(0x0F); hb(0x00); hb(0xC8); hb(0xA3); hw(lin_of(&g_cB_tr));            /* str */
    hb(0x0F); hb(0x00); hb(0xC0); hb(0xA3); hw(lin_of(&g_cB_ldt));           /* sldt */
    hb(0x0F); hb(0x01); hb(0xE0); hb(0xA3); hw(lin_of(&g_cB_cr0));           /* smsw */
    hb(0xA0); hw(lin_of(&g_gdt[SEL_TSS_A + 5])); hb(0xA2); hw(lin_of(&g_cB_busyA));
    hb(0xA0); hw(lin_of(&g_gdt[SEL_TSS_B + 5])); hb(0xA2); hw(lin_of(&g_cB_busyB));
    hb(0xA1); hw(lin_of(&g_tssB[0]));  hb(0xA3); hw(lin_of(&g_cB_link));     /* B 백링크 */
    hb(0x89); hb(0x26); hw(lin_of(&g_cB_sp));                    /* mov [cB_sp],sp */
    hb(0x8C); hb(0xD0); hb(0xA3); hw(lin_of(&g_cB_ss));          /* mov ax,ss; mov [cB_ss],ax */
    hb(0xA0); hw(lin_of(&g_retkind));                            /* mov al,[retkind] */
    hb(0x3C); hb(0x01); fix1 = g_hn; hb(0x74); hb(0);            /* cmp al,1; je L_iret */
    hb(0x3C); hb(0x02); fix2 = g_hn; hb(0x74); hb(0);            /* cmp al,2; je L_err */
    hb(0xEA); hw(0); hw(SEL_TSS_A);                              /* jmp far TSS_A:0 */
    l_err = g_hn;
    hb(0x66); hb(0x58); hb(0x66); hb(0xA3); hw(lin_of(&g_cB_err));           /* pop eax; mov [cB_err],eax */
    hb(0x66); hb(0x81); hb(0x06); hw(lin_of(&g_tssA[0x20])); hd(2UL);        /* add dword [tssA.eip],2 */
    l_iret = g_hn;
    hb(0xCF);                                                    /* iret (NT=1 → 백링크 복귀) */
    hb(0xF4);
    g_hbuf[fix1 + 1] = (unsigned char)(l_iret - (fix1 + 2));
    g_hbuf[fix2 + 1] = (unsigned char)(l_err  - (fix2 + 2));

    /* ── 패드 C (286 TSS 목적지) — 16 비트 관측만 ── */
    g_padC = (unsigned short)(base + g_hn);
    hb(0xA3); hw(lin_of(&g_cC_ax));                              /* mov [cC_ax],ax */
    hb(0x89); hb(0x3E); hw(lin_of(&g_cC_di));                    /* mov [cC_di],di */
    hb(0x9C); hb(0x8F); hb(0x06); hw(lin_of(&g_cC_fl));          /* pushf; pop word */
    hb(0x0F); hb(0x00); hb(0xC8); hb(0xA3); hw(lin_of(&g_cC_tr));
    hb(0xA0); hw(lin_of(&g_gdt[SEL_TSS_A16 + 5])); hb(0xA2); hw(lin_of(&g_cC_busyA));   /* A16 의 busy */
    hb(0xA0); hw(lin_of(&g_gdt[SEL_TSS_C + 5])); hb(0xA2); hw(lin_of(&g_cC_busyC));
    hb(0xEA); hw(0); hw(SEL_TSS_A16);                            /* jmp far TSS_A16:0 — 16→16 (현재는 A16, tcputss.c 머리말) */
    hb(0xF4);

    /* ── 패드 H (#PF 태스크 게이트의 핸들러 태스크) : vec · err · CR2 · 백링크 · 폴트 태스크의 EIP 뒤 회복 ── */
    g_padH = (unsigned short)(base + g_hn);
    hb(0xC7); hb(0x06); hw(lin_of(&g_pmfvec)); hw(14);           /* mov word [pmfvec],14 */
    hb(0x66); hb(0x58); hb(0xA3); hw(lin_of(&g_pmferr));         /* pop eax; mov [pmferr],ax */
    hb(0x0F); hb(0x20); hb(0xD0); hb(0x66); hb(0xA3); hw(lin_of(&g_pfcr2));   /* mov eax,cr2; mov [pfcr2],eax */
    hb(0xA1); hw(lin_of(&g_tssH[0])); hb(0xA3); hw(lin_of(&g_cH_link));       /* H 백링크 */
    hb(0xA3); hw(lin_of(&g_cH_link));
    hb(0x8B); hb(0xD8);                                          /* mov bx,ax (폴트 태스크 셀렉터) */
    hb(0x66); hb(0xA1); hw(lin_of(&g_tssP[0x20]));               /* mov eax,[tssP.eip] */
    hb(0x81); hb(0xFB); hw(SEL_TSS_P);                           /* cmp bx,TSS_P */
    hb(0x74); hb(4);                                             /* je +4 */
    hb(0x66); hb(0xA1); hw(lin_of(&g_tssQ[0x20]));               /* mov eax,[tssQ.eip] */
    hb(0x66); hb(0xA3); hw(lin_of(&g_cH_peip));
    jrel = 0; fix1 = g_hn; hb(0xE9); hw(0);                      /* jmp recover (아래서 채움) */

    /* ── INT 0x45 (ring 3 → ring 0) : A 관측 뒤 회복 ── */
    g_capture = (unsigned short)(base + g_hn);
    jrel = (int)g_captA - (int)(base + g_hn + 3);
    hb(0xE8); hw((unsigned)jrel);                                /* call captA */
    /* fall through to g_recover */

    /* ── 회복: END 마커 · busy 청소 · ltr A · clts · 세그/SP 복원 · C 로 ── */
    g_recover = (unsigned short)(base + g_hn);
    { int rel = (int)g_recover - (int)(base + fix1 + 3); g_hbuf[fix1 + 1] = (unsigned char)(rel & 0xFF); g_hbuf[fix1 + 2] = (unsigned char)((rel >> 8) & 0xFF); }
    if (g_sweep) { hb(0xE6); hb(0xE9); }
    hb(0xB8); hw(SEL_DATA0); hb(0x8E); hb(0xD8);                 /* mov ax,DATA0; mov ds,ax */
    hb(0x0F); hb(0x01); hb(0x16); hw(lin_of(g_gdtr));            /* lgdt [gdtr] — jmp_gdt_pf 가 늘린 한도를 되돌린다 */
    hb(0xC6); hb(0x06); hw(lin_of(&g_gdt[SEL_TSS_P  + 5])); hb(0x89);
    hb(0xC6); hb(0x06); hw(lin_of(&g_gdt[SEL_TSS_Q  + 5])); hb(0x89);
    hb(0xC6); hb(0x06); hw(lin_of(&g_gdt[SEL_TSS_H  + 5])); hb(0x89);
    hb(0x9C); hb(0x58); hb(0x80); hb(0xE4); hb(0xBF); hb(0x50); hb(0x9D);   /* pushf; pop ax; and ah,~NT; push ax; popf — H 는 NT=1 로 들어온다 */
    hb(0xC6); hb(0x06); hw(lin_of(&g_gdt[SEL_TSS_A  + 5])); hb(0x89);
    hb(0xC6); hb(0x06); hw(lin_of(&g_gdt[SEL_TSS_B  + 5])); hb(0x89);
    hb(0xC6); hb(0x06); hw(lin_of(&g_gdt[SEL_TSS_C  + 5])); hb(0x81);
    hb(0xC6); hb(0x06); hw(lin_of(&g_gdt[SEL_TSS_B3 + 5])); hb(0xE9);
    hb(0xC6); hb(0x06); hw(lin_of(&g_gdt[SEL_TSS_BAD+ 5])); hb(0x89);
    hb(0xC6); hb(0x06); hw(lin_of(&g_gdt[SEL_TSS_A16+ 5])); hb(0x81);
    hb(0xB8); hw(SEL_TSS_A); hb(0x0F); hb(0x00); hb(0xD8);       /* mov ax,TSS_A; ltr ax */
    hb(0x0F); hb(0x06);                                          /* clts */
    hb(0xB8); hw(SEL_DATA0);
    hb(0x8E); hb(0xC0); hb(0x8E); hb(0xE0); hb(0x8E); hb(0xE8);  /* mov es/fs/gs,ax */
    hb(0x8E); hb(0xD0);                                          /* mov ss,ax */
    hb(0x8B); hb(0x26); hw(lin_of(&g_saved_sp));                 /* mov sp,[saved_sp] */
    hb(0x5F); hb(0x5E); hb(0x5D);                                /* pop di; pop si; pop bp */
    hb(0xFC); hb(0xC3);                                          /* cld; ret */

    /* ── 벡터별 폴트 캡처 (인터럽트 게이트, 오류 코드가 있는 벡터만 [esp] 를 읽는다) ── */
    for (v = 0; v < 32; v++) {
        int rel;
        int has_err = (v == 8 || v == 10 || v == 11 || v == 12 || v == 13 || v == 14 || v == 17);
        g_fault_off[v] = (unsigned short)(base + g_hn);
        hb(0xB8); hw(SEL_DATA0); hb(0x8E); hb(0xD8);
        hb(0xC7); hb(0x06); hw(lin_of(&g_pmfvec)); hw((unsigned)v);
        if (has_err) {
            hb(0x67); hb(0x8B); hb(0x04); hb(0x24);              /* mov ax,[esp] */
            hb(0xA3); hw(lin_of(&g_pmferr));
        }
        rel = (int)g_recover - (int)(base + g_hn + 3);
        hb(0xE9); hw((unsigned)rel);
    }
}

/* ---- 장면 (A 쪽) ------------------------------------------------------- */
static unsigned char g_scn[256];
static unsigned char *g_sb;
static int            g_sn;
static int            g_subj_off;        /* 케이스별 subject 바이트 (12 B, nop 채움) */
static int            g_r3_off;          /* ring-3 패드의 jmp far 셀렉터 자리 */
static int            g_r3_land;

static void se(unsigned char v) { g_sb[g_sn++] = v; }
static void sw(unsigned v)      { se((unsigned char)(v&0xFF)); se((unsigned char)(v>>8)); }
static void sd(unsigned long v) { sw((unsigned)(v & 0xFFFF)); sw((unsigned)(v >> 16)); }

static void build_scenario(void)
{
    unsigned base = lin_of(g_scn);
    int rel, i;
    g_sb = g_scn; g_sn = 0;

    se(0x55); se(0x56); se(0x57);                              /* push bp,si,di */
    se(0x89); se(0x26); sw(lin_of(&g_saved_sp));               /* mov [saved_sp],sp */
    se(0xB8); sw(SEL_DATA0); se(0x8E); se(0xE0); se(0x8E); se(0xE8);   /* mov ax,DATA0; mov fs,ax; mov gs,ax — 스텁이 안 건드린 DOS 잔값이 TSS 에 저장되면 되돌아올 때 #TS */
    se(0x66); se(0xB9); sd(0x00C1C1C1UL);                      /* mov ecx,00C1C1C1h */
    se(0x66); se(0xA1); sw(lin_of(&g_seed_eax));               /* mov eax,[seed_eax] */
    se(0x66); se(0x8B); se(0x3E); sw(lin_of(&g_seed_edi));     /* mov edi,[seed_edi] */
    if (g_sweep) { se(0xE6); se(0xE9); }                       /* START */
    g_subj_off = g_sn;
    for (i = 0; i < 12; i++) se(0x90);                         /* subject (patched) */
    rel = (int)g_captA - (int)(base + g_sn + 3);
    se(0xE8); sw((unsigned)rel);                               /* call captA */
    rel = (int)g_recover - (int)(base + g_sn + 3);
    se(0xE9); sw((unsigned)rel);                               /* jmp recover */

    /* ring-3 패드: subject 가 iretd 로 여기에 내려온다 → jmp far <sel>:0 → (돌아오면) int 0x45 */
    g_r3_land = g_sn;
    se(0xEA); sw(0); g_r3_off = g_sn; sw(0);                   /* jmp far <sel>:0 (patched) */
    se(0xCD); se(0x45);                                        /* int 0x45 */
    se(0xF4);
}

/* subject 변종 */
static void set_subject(const unsigned char *b, int n)
{
    int i;
    for (i = 0; i < 12; i++) g_scn[g_subj_off + i] = 0x90;
    for (i = 0; i < n; i++) g_scn[g_subj_off + i] = b[i];
}
/* ring-3 하강 subject: push SS3/ESP3/EFL3/CS3/EIP3 (dword) + iretd = 32 B — 12 B 자리에 안 든다.
 * 그래서 하강 코드는 별도 버퍼에 두고 subject 는 그리로 near jmp 한다. */
static unsigned char g_desc3[64];
static void build_descend3(unsigned sel)
{
    unsigned char *o = g_desc3; int n = 0;
    unsigned long esp3 = (unsigned long)(unsigned)(void *)g_stk3 + sizeof(g_stk3) - 16;
    o[n++]=0x66; o[n++]=0x68; w32(&o[n], SEL_STK3); n+=4;               /* push dword SS3 */
    o[n++]=0x66; o[n++]=0x68; w32(&o[n], esp3); n+=4;                   /* push dword ESP3 */
    o[n++]=0x66; o[n++]=0x68; w32(&o[n], 0x0046UL); n+=4;               /* push dword EFLAGS3 */
    o[n++]=0x66; o[n++]=0x68; w32(&o[n], SEL_CODE3); n+=4;              /* push dword CS3 */
    o[n++]=0x66; o[n++]=0x68; w32(&o[n], (unsigned long)(lin_of(g_scn) + g_r3_land)); n+=4;
    o[n++]=0x66; o[n++]=0xCF;                                           /* iretd → ring 3 */
    w16(&g_scn[g_r3_off], sel);
    {   unsigned char j[3]; int rel = (int)lin_of(g_desc3) - (int)(lin_of(g_scn) + g_subj_off + 3);
        j[0]=0xE9; j[1]=(unsigned char)(rel&0xFF); j[2]=(unsigned char)((rel>>8)&0xFF);
        set_subject(j, 3); }
}

/* ---- TSS 이미지 ---------------------------------------------------------- */
static void seed_tss32(unsigned char *t, unsigned short pad, unsigned char *stk, unsigned long eax_v)
{
    int i;
    for (i = 0; i < 128; i++) t[i] = 0;
    w16(&t[8],    SEL_DATA0);                                 /* SS0 */
    w32(&t[4],    (unsigned long)(unsigned)(void *)g_stk0 + sizeof(g_stk0) - 16);   /* ESP0 */
    w32(&t[0x20], (unsigned long)pad);                        /* EIP */
    w32(&t[0x24], 0x00000046UL);                              /* EFLAGS (IF=0) */
    w32(&t[0x28], eax_v);                                     /* EAX */
    w32(&t[0x2C], 0x0C0C0C0CUL); w32(&t[0x30], 0x0D0D0D0DUL); w32(&t[0x34], 0x0B0B0B0BUL);
    w32(&t[0x38], (unsigned long)(unsigned)(void *)stk + sizeof(g_stkB) - ((prng16() & 7u) << 1)); /* ESP */
    w32(&t[0x3C], 0x0E0E0E0EUL); w32(&t[0x40], 0x51515151UL);
    w32(&t[0x44], eax_v ^ 0xFFFFFFFFUL);                      /* EDI */
    w16(&t[0x48], SEL_DATA0); w16(&t[0x4C], SEL_CODE0); w16(&t[0x50], SEL_DATA0);
    w16(&t[0x54], SEL_DATA0); w16(&t[0x58], 0); w16(&t[0x5C], 0);
    w16(&t[0x60], 0);                                         /* LDT null */
    w16(&t[0x64], 0); w16(&t[0x66], 104);                     /* T=0 · IO map base */
}
static void seed_tss16(unsigned char *t, unsigned short pad, unsigned char *stk, unsigned ax_v)
{
    int i;
    for (i = 0; i < 64; i++) t[i] = 0;
    w16(&t[4],  SEL_DATA0);                                   /* SS0 */
    w16(&t[2],  (unsigned)(void *)g_stk0 + sizeof(g_stk0) - 16);
    w16(&t[14], pad);                                         /* IP */
    w16(&t[16], 0x0046);                                      /* FLAGS */
    w16(&t[18], ax_v);                                        /* AX */
    w16(&t[20], 0x1C1C); w16(&t[22], 0x1D1D); w16(&t[24], 0x1B1B);
    w16(&t[26], (unsigned)(void *)stk + sizeof(g_stkC) - ((prng16() & 7u) << 1));   /* SP */
    w16(&t[28], 0x1E1E); w16(&t[30], 0x5151);
    w16(&t[32], ax_v ^ 0xFFFFu);                              /* DI */
    w16(&t[34], SEL_DATA0); w16(&t[36], SEL_CODE0); w16(&t[38], SEL_DATA0); w16(&t[40], SEL_DATA0);
    w16(&t[42], 0);                                           /* LDT */
}

static void seed_case(void)
{
    int i;
    g_seed_eax = ((unsigned long)prng16() << 16) | prng16();
    g_seed_edi = ((unsigned long)prng16() << 16) | prng16();
    for (i = 0; i < 128; i++) g_tssA[i] = 0;
    w16(&g_tssA[8], SEL_DATA0);
    w32(&g_tssA[4], (unsigned long)(unsigned)(void *)g_stk0 + sizeof(g_stk0) - 16);
    w16(&g_tssA[0x66], 104);
    seed_tss32(g_tssB,   g_padB, g_stkB, ((unsigned long)prng16() << 16) | prng16());
    seed_tss32(g_tssB3,  g_padB, g_stkB, ((unsigned long)prng16() << 16) | prng16());
    seed_tss32(g_tssBad, g_padB, g_stkB, 0x12345678UL);
    w32(&g_tssBad[0x20], 0x00010000UL);                       /* EIP > CODE0.limit → #GP(0) */
    seed_tss16(g_tssC, g_padC, g_stkC, prng16());
    /* 페이징 케이스의 세 TSS — CR3 = PD (태스크 스위치가 적재한다) */
    seed_tss32(g_tssP, g_padB, g_stkB, ((unsigned long)prng16() << 16) | prng16());
    w32(&g_tssP[0x1C], g_pd_lin); w16(&g_tssP[0x60], SEL_LDT_PF);
    w16(&g_tssP[0x48], SEL_LDT_IN); w16(&g_tssP[0x4C], SEL_LDT_IN); w16(&g_tssP[0x50], SEL_LDT_IN); w16(&g_tssP[0x54], SEL_LDT_IN);
    seed_tss32(g_tssQ, g_padB, g_stkB, ((unsigned long)prng16() << 16) | prng16());
    w32(&g_tssQ[0x1C], g_pd_lin); w16(&g_tssQ[0x60], g_sel_far);
    seed_tss32(g_tssH, g_padH, g_stkH, 0);
    w32(&g_tssH[0x1C], g_pd_lin);
    w32(&g_tssH[0x38], (unsigned long)(unsigned)(void *)g_stkH + sizeof(g_stkH) - 16);   /* 고정 ESP (seed_tss32 의 난수 오프셋을 걷는다) */
    g_gdt[SEL_TSS_P + 5] = 0x89; g_gdt[SEL_TSS_Q + 5] = 0x89; g_gdt[SEL_TSS_H + 5] = 0x89;
    for (i = 0; i < NGDT * 8; i++) g_gdt2[i] = g_gdt[i];      /* 사본 — A 는 busy 인 채 (jmp 가 거기서 지운다) */
    g_pfcr2 = g_cH_peip = 0xFFFFFFFFUL; g_cH_link = 0xFFFF;
    for (i = 0; i < 128; i++) g_tssA16[i] = 0;
    w16(&g_tssA16[4], SEL_DATA0);
    w16(&g_tssA16[2], (unsigned)(void *)g_stk0 + sizeof(g_stk0) - 16);
    g_gdt[SEL_TSS_A + 5] = 0x8B; g_gdt[SEL_TSS_B + 5] = 0x89; g_gdt[SEL_TSS_C + 5] = 0x81;   /* A = 현재(busy) — recover 가 ltr A 로 끝낸다 */
    g_gdt[SEL_TSS_B3 + 5] = 0xE9; g_gdt[SEL_TSS_BAD + 5] = 0x89; g_gdt[SEL_TSS_A16 + 5] = 0x81;
    g_cB_eax = g_cB_edi = g_cB_efl = g_cB_err = 0xFFFFFFFFUL;
    g_cB_tr = g_cB_ldt = g_cB_cr0 = g_cB_link = g_cB_sp = g_cB_ss = 0xFFFF;
    g_cB_busyA = g_cB_busyB = 0xFF;
    g_cC_ax = g_cC_di = g_cC_fl = g_cC_tr = 0xFFFF; g_cC_busyA = g_cC_busyC = 0xFF;
    g_cA_eax = g_cA_edi = g_cA_efl = g_cA_beip = g_cA_befl = g_cA_beax = g_cA_aefl = g_cA_aecx = 0xFFFFFFFFUL;
    g_cA_tr = g_cA_cr0 = g_cA_link = g_cA_blink = g_cA_sp = 0xFFFF;
    g_cA_busyA = g_cA_busyB = g_cA_busyC = 0xFF;
    g_pmfvec = 0xFFFF; g_pmferr = 0;
}

static unsigned long fold_case(unsigned long h)
{
    h = fold(h, g_cB_eax); h = fold(h, g_cB_edi); h = fold(h, g_cB_efl & 0x00FFFFFFUL); h = fold(h, g_cB_err);
    h = fold(h, g_cB_tr); h = fold(h, g_cB_ldt); h = fold(h, g_cB_cr0 & 0x0Fu); h = fold(h, g_cB_link);
    h = fold(h, g_cB_sp); h = fold(h, g_cB_ss); h = fold(h, g_cB_busyA); h = fold(h, g_cB_busyB);
    h = fold(h, g_cC_ax); h = fold(h, g_cC_di); h = fold(h, g_cC_fl); h = fold(h, g_cC_tr);
    h = fold(h, g_cC_busyA); h = fold(h, g_cC_busyC);
    h = fold(h, g_cA_eax); h = fold(h, g_cA_edi); h = fold(h, g_cA_efl & 0x00FFFFFFUL);
    h = fold(h, g_cA_beip); h = fold(h, g_cA_befl & 0x00FFFFFFUL); h = fold(h, g_cA_beax);
    h = fold(h, g_cA_aefl & 0x00FFFFFFUL); h = fold(h, g_cA_aecx);
    h = fold(h, g_cA_tr); h = fold(h, g_cA_cr0 & 0x0Fu); h = fold(h, g_cA_link); h = fold(h, g_cA_blink);
    h = fold(h, g_cA_busyA); h = fold(h, g_cA_busyB); h = fold(h, g_cA_busyC);
    h = fold(h, g_pmfvec); h = fold(h, g_pmferr);
    h = fold(h, g_pfcr2); h = fold(h, g_cH_link); h = fold(h, g_cH_peip);
    return h;
}

/* ---- 케이스 ---------------------------------------------------------------- */
#define NCASE 15
static const char *const g_case_name[NCASE] = {
    "jmp_tss", "call_tss", "jmp_tgate", "call_tgate", "int_tgate", "gp_tgate",
    "jmp_tss16", "jmp_busy", "jmp_lim", "jmp_np", "jmp_badeip", "r3_jmp_dpl3", "r3_jmp_dpl0",
    "jmp_ldt_pf", "jmp_gdt_pf" };

static void run_case(int k)
{
    static const unsigned char s_jmp_b[]   = { 0xEA, 0,0, SEL_TSS_B, 0 };
    static const unsigned char s_call_b[]  = { 0x9A, 0,0, SEL_TSS_B, 0 };
    static const unsigned char s_jmp_tg[]  = { 0xEA, 0,0, SEL_TGATE_B, 0 };
    static const unsigned char s_call_tg[] = { 0x9A, 0,0, SEL_TGATE_B, 0 };
    static const unsigned char s_int_tg[]  = { 0xCD, VEC_TG };
    static const unsigned char s_gp[]      = { 0xB8, 0xF8, 0x0F, 0x8E, 0xD8 };   /* mov ax,0xFF8; mov ds,ax → #GP(0xFF8) */
    static const unsigned char s_jmp_c[]   = { 0xB8, SEL_TSS_A16, 0, 0x0F, 0x00, 0xD8,   /* mov ax,A16; ltr ax (현재 = 16 비트 TSS) */
                                               0xEA, 0,0, SEL_TSS_C, 0 };
    static const unsigned char s_jmp_a[]   = { 0xEA, 0,0, SEL_TSS_A, 0 };
    static const unsigned char s_jmp_lim[] = { 0xEA, 0,0, SEL_TSS_LIM, 0 };
    static const unsigned char s_jmp_np[]  = { 0xEA, 0,0, SEL_TSS_NP, 0 };
    static const unsigned char s_jmp_bad[] = { 0xEA, 0,0, SEL_TSS_BAD, 0 };
    static const unsigned char s_jmp_p[]   = { 0xEA, 0,0, SEL_TSS_P, 0 };
    unsigned char s_jmp_q[10];                                /* lgdt [gdtr_big]; jmp far TSS_Q:0 */
    s_jmp_q[0]=0x0F; s_jmp_q[1]=0x01; s_jmp_q[2]=0x16; w16(&s_jmp_q[3], lin_of(g_gdtr_big));
    s_jmp_q[5]=0xEA; s_jmp_q[6]=0; s_jmp_q[7]=0; s_jmp_q[8]=SEL_TSS_Q; s_jmp_q[9]=0;

    seed_case();
    e9s("[tss] "); e9s(g_case_name[k]); e9c('\n');
    /* IDT[13]: gp_tgate 만 태스크 게이트, 나머지는 인터럽트 게이트 */
    if (k == 5) set_gate(&g_idt[13*8], 0, SEL_TSS_B, 0x85);
    else        set_gate(&g_idt[13*8], g_fault_off[13], SEL_CODE0, 0x8E);
    /* IDT[14]: 페이징 케이스만 태스크 게이트(→ H) */
    if (k >= 13) set_gate(&g_idt[14*8], 0, SEL_TSS_H, 0x85);
    else         set_gate(&g_idt[14*8], g_fault_off[14], SEL_CODE0, 0x8E);
    g_retkind = 0;
    switch (k) {
    case 0:  set_subject(s_jmp_b,   5); break;
    case 1:  set_subject(s_call_b,  5); g_retkind = 1; break;
    case 2:  set_subject(s_jmp_tg,  5); break;
    case 3:  set_subject(s_call_tg, 5); g_retkind = 1; break;
    case 4:  set_subject(s_int_tg,  2); g_retkind = 1; break;
    case 5:  set_subject(s_gp,      5); g_retkind = 2; break;
    case 6:  set_subject(s_jmp_c,  11); break;
    case 7:  set_subject(s_jmp_a,   5); break;
    case 8:  set_subject(s_jmp_lim, 5); break;
    case 9:  set_subject(s_jmp_np,  5); break;
    case 10: set_subject(s_jmp_bad, 5); break;
    case 11: build_descend3(SEL_TSS_B3); break;
    case 12: build_descend3(SEL_TSS_B);  break;
    case 13: set_subject(s_jmp_p,   5); break;
    case 14: set_subject(s_jmp_q,  10); break;
    }
    if (k >= 13) ((void (*)(void))(void *)g_pgon)();
    ((void (*)(void))(void *)g_scn)();
    if (k >= 13) ((void (*)(void))(void *)g_pgoff)();
}

static void dump_case(void)
{
    e9s("[tssv] B eax="); e9hex(g_cB_eax, 8); e9s(" edi="); e9hex(g_cB_edi, 8); e9s(" efl="); e9hex(g_cB_efl, 8);
    e9s(" err="); e9hex(g_cB_err, 8); e9s(" tr="); e9hex(g_cB_tr, 4); e9s(" ldt="); e9hex(g_cB_ldt, 4);
    e9s(" cr0="); e9hex(g_cB_cr0, 4); e9s(" link="); e9hex(g_cB_link, 4); e9s(" sp="); e9hex(g_cB_sp, 4);
    e9s(" ss="); e9hex(g_cB_ss, 4); e9s(" bA="); e9hex(g_cB_busyA, 2); e9s(" bB="); e9hex(g_cB_busyB, 2); e9c('\n');
    e9s("[tssv] C ax="); e9hex(g_cC_ax, 4); e9s(" di="); e9hex(g_cC_di, 4); e9s(" fl="); e9hex(g_cC_fl, 4);
    e9s(" tr="); e9hex(g_cC_tr, 4); e9s(" bA="); e9hex(g_cC_busyA, 2); e9s(" bC="); e9hex(g_cC_busyC, 2); e9c('\n');
    e9s("[tssv] A eax="); e9hex(g_cA_eax, 8); e9s(" edi="); e9hex(g_cA_edi, 8); e9s(" efl="); e9hex(g_cA_efl, 8);
    e9s(" beip="); e9hex(g_cA_beip, 8); e9s(" befl="); e9hex(g_cA_befl, 8); e9s(" beax="); e9hex(g_cA_beax, 8);
    e9s(" aefl="); e9hex(g_cA_aefl, 8); e9s(" aecx="); e9hex(g_cA_aecx, 8);
    e9s(" tr="); e9hex(g_cA_tr, 4); e9s(" cr0="); e9hex(g_cA_cr0, 4); e9s(" link="); e9hex(g_cA_link, 4);
    e9s(" blink="); e9hex(g_cA_blink, 4); e9s(" bA="); e9hex(g_cA_busyA, 2); e9s(" bB="); e9hex(g_cA_busyB, 2);
    e9s(" bC="); e9hex(g_cA_busyC, 2); e9s(" vec="); e9hex(g_pmfvec, 4); e9s(" err="); e9hex(g_pmferr, 4); e9c('\n');
    e9s("[tssv] H cr2="); e9hex(g_pfcr2, 8); e9s(" link="); e9hex(g_cH_link, 4); e9s(" peip="); e9hex(g_cH_peip, 8); e9c('\n');
}
/* 자기검사 — 정답 (머리말의 정본 셋) */
static unsigned g_pass, g_fail;
static void check(const char *tag, unsigned long want_cr2, unsigned short want_link)
{
    int ok = g_pmfvec == 14 && g_pmferr == 0 && g_pfcr2 == want_cr2 && g_cH_link == want_link &&
             g_cH_peip == (unsigned long)g_padB;
    e9s("[testcpu] "); e9s(tag);
    if (ok) { g_pass++; e9s(" pass\n"); return; }
    g_fail++;
    e9s(" FAIL vec="); e9hex(g_pmfvec, 4); e9s(" err="); e9hex(g_pmferr, 4);
    e9s(" cr2="); e9hex(g_pfcr2, 8); e9s(" (want "); e9hex(want_cr2, 8);
    e9s(") link="); e9hex(g_cH_link, 4); e9s(" (want "); e9hex(want_link, 4);
    e9s(") peip="); e9hex(g_cH_peip, 8); e9s(" (want "); e9hex((unsigned long)g_padB, 8); e9s(")\n");
}
static void run_selfcheck(void)
{
    int r;
    for (r = 0; r < 3; r++) {
        run_case(13); if (r == 0) dump_case();
        check(r == 0 ? "jmp_ldt_pf" : r == 1 ? "jmp_ldt_pf_r1" : "jmp_ldt_pf_r2", LIN_UNMAPPED + (SEL_LDT_IN & 0xFFF8u), SEL_TSS_P);
        run_case(14); if (r == 0) dump_case();
        check(r == 0 ? "jmp_gdt_pf" : r == 1 ? "jmp_gdt_pf_r1" : "jmp_gdt_pf_r2", g_hole_lin, SEL_TSS_Q);
    }
}

extern void load_tr(unsigned short s);
#pragma aux load_tr = 0x0F 0x00 0xD8 parm [ax] modify exact [ax];

void run_suite(void)
{
    g_rng = 0x12345678UL;
    load_tr(SEL_TSS_A);
    run_selfcheck();
}

/* ---- PM 진입 스텁 (tcpureto 와 동일) --------------------------------------- */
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
    0x0F, 0x01, 0x1E, 0x88, 0x88,
    0xFB, 0xC3,
};
static unsigned char g_stub[96];

static void build_tables(void)
{
    int i;
    g_linbase = ((unsigned long)read_cs()) << 4;
    for (i = 0; i < (int)sizeof(g_gdt); i++) g_gdt[i] = 0;
    set_desc(&g_gdt[SEL_CODE0], g_linbase, 0xFFFFul, 0x9A, 0x00);
    set_desc(&g_gdt[SEL_DATA0], g_linbase, 0xFFFFul, 0x92, 0x00);
    set_desc(&g_gdt[SEL_STK32], 0ul, 0xFFFFFul, 0x92, 0xC0);
    set_desc(&g_gdt[SEL_TSS_A],   g_linbase + lin_of(g_tssA),   127ul, 0x89, 0x00);
    set_desc(&g_gdt[SEL_TSS_B],   g_linbase + lin_of(g_tssB),   127ul, 0x89, 0x00);
    set_desc(&g_gdt[SEL_TSS_C],   g_linbase + lin_of(g_tssC),    63ul, 0x81, 0x00);
    set_gate(&g_gdt[SEL_TGATE_B], 0, SEL_TSS_B, 0x85);
    set_desc(&g_gdt[SEL_TSS_LIM], g_linbase + lin_of(g_tssB),  0x66ul, 0x89, 0x00);
    set_desc(&g_gdt[SEL_TSS_NP],  g_linbase + lin_of(g_tssB),   127ul, 0x09, 0x00);
    set_desc(&g_gdt[SEL_TSS_B3],  g_linbase + lin_of(g_tssB3),  127ul, 0xE9, 0x00);
    set_desc(&g_gdt[SEL_CODE3 & 0xFFF8], g_linbase, 0xFFFFul, 0xFA, 0x00);
    set_desc(&g_gdt[SEL_STK3  & 0xFFF8], g_linbase, 0xFFFFul, 0xF2, 0x00);
    set_desc(&g_gdt[SEL_TSS_BAD], g_linbase + lin_of(g_tssBad), 127ul, 0x89, 0x00);
    set_desc(&g_gdt[SEL_TSS_A16], g_linbase + lin_of(g_tssA16),  63ul, 0x81, 0x00);
    set_desc(&g_gdt[SEL_TSS_P],   g_linbase + lin_of(g_tssP),   127ul, 0x89, 0x00);
    set_desc(&g_gdt[SEL_TSS_Q],   g_linbase + lin_of(g_tssQ),   127ul, 0x89, 0x00);
    set_desc(&g_gdt[SEL_TSS_H],   g_linbase + lin_of(g_tssH),   127ul, 0x89, 0x00);
    set_desc(&g_gdt[SEL_LDT_PF],  LIN_UNMAPPED,                 0xFFul, 0x82, 0x00);
    put_pseudo(g_gdtr, sizeof(g_gdt) - 1, g_linbase + lin_of(g_gdt));
    /* 4KB 정렬 선형 (identity ⇒ 물리) — PD · PT · 구멍(매핑 안 할 페이지) */
    g_pd_lin   = (g_linbase + lin_of(g_pdblock)   + 0xFFFul) & ~0xFFFul;
    g_pt_lin   = (g_linbase + lin_of(g_ptblock)   + 0xFFFul) & ~0xFFFul;
    g_hole_lin = ((g_linbase + lin_of(g_gdt2block) + 0xFFFul) & ~0xFFFul) + 0x1000ul;
    g_gdt2_lin = g_hole_lin - GDT2_FAR;
    g_gdt2     = (unsigned char *)(unsigned)(g_gdt2_lin - g_linbase);
    put_pseudo(g_gdtr_big, 0xFFFFul, g_gdt2_lin);
    put_pseudo(g_idtr, sizeof(g_idt) - 1, g_linbase + lin_of(g_idt));
    put_pseudo(g_idtr_real, 0x3FFul, 0ul);
}

static void build_idt(void)
{
    int i;
    for (i = 0; i < (int)sizeof(g_idt); i++) g_idt[i] = 0;
    for (i = 0; i < 32; i++)
        set_gate(&g_idt[i*8], g_fault_off[i], SEL_CODE0, 0x8E);
    set_gate(&g_idt[0x45*8], g_capture, SEL_CODE0, 0xEE);        /* ring-3 → ring-0 (trap, DPL3) */
    set_gate(&g_idt[VEC_TG*8], 0, SEL_TSS_B, 0x85);              /* INT 0x46: 태스크 게이트 */
}

/* 페이징: low 4MB identity (A+D 미리 — tcpupf 와 같은 까닭) · 구멍 페이지만 비움 · PDE[1] = 0 (LIN_UNMAPPED) */
static void build_paging(void)
{
    int i, n;
    unsigned char *pd = g_pdblock + (unsigned)(g_pd_lin - (g_linbase + lin_of(g_pdblock)));
    unsigned char *pt = g_ptblock + (unsigned)(g_pt_lin - (g_linbase + lin_of(g_ptblock)));
    for (i = 0; i < 1024; i++) w32(&pt[i*4], ((unsigned long)i << 12) | 0x63);
    w32(&pt[(unsigned)(g_hole_lin >> 12) * 4], 0);                /* 구멍 (GDT 사본 바로 뒤) */
    for (i = 0; i < 1024; i++) w32(&pd[i*4], 0);
    w32(&pd[0], g_pt_lin | 0x23);
    n = 0;                                                     /* pgon: cr3 ← PD; cr0.PG */
    g_pgon[n++]=0x66; g_pgon[n++]=0xB8; w32(&g_pgon[n], g_pd_lin); n+=4;
    g_pgon[n++]=0x0F; g_pgon[n++]=0x22; g_pgon[n++]=0xD8;
    g_pgon[n++]=0x0F; g_pgon[n++]=0x20; g_pgon[n++]=0xC0;
    g_pgon[n++]=0x66; g_pgon[n++]=0x0D; w32(&g_pgon[n], 0x80000000ul); n+=4;
    g_pgon[n++]=0x0F; g_pgon[n++]=0x22; g_pgon[n++]=0xC0;
    g_pgon[n++]=0xEB; g_pgon[n++]=0x00; g_pgon[n++]=0xC3;
    n = 0;                                                     /* pgoff */
    g_pgoff[n++]=0x0F; g_pgoff[n++]=0x20; g_pgoff[n++]=0xC0;
    g_pgoff[n++]=0x66; g_pgoff[n++]=0x25; w32(&g_pgoff[n], 0x7FFFFFFFul); n+=4;
    g_pgoff[n++]=0x0F; g_pgoff[n++]=0x22; g_pgoff[n++]=0xC0;
    g_pgoff[n++]=0xEB; g_pgoff[n++]=0x00; g_pgoff[n++]=0xC3;
}

static void build_stub(void)
{
    int i;
    unsigned base = lin_of(g_stub);
    for (i = 0; i < (int)sizeof(g_stub_tmpl); i++) g_stub[i] = g_stub_tmpl[i];
    w16(&g_stub[4],  lin_of(g_gdtr));
    w16(&g_stub[9],  lin_of(g_idtr));
    w16(&g_stub[20], base + 24);
    w16(&g_stub[34], lin_of((void *)run_suite));
    w16(&g_stub[47], base + 51);
    w16(&g_stub[49], read_cs());
    w16(&g_stub[62], lin_of(g_idtr_real));
}

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];
#define PIC1_IMR 0x21
#define PIC2_IMR 0xA1

void main(void)
{
    unsigned cfg;
    unsigned char imr1_save, imr2_save;
    irq_off();
    imr1_save = in_byte(PIC1_IMR); imr2_save = in_byte(PIC2_IMR);
    out_byte(PIC1_IMR, 0xFF); out_byte(PIC2_IMR, 0xFF);
    out_word(DBG_IODEBUG, DBG_BREAK_CMD);

    cfg = in_word(DBG_IODEBUG);
    g_sweep = (cfg >> 15) & 1u;
    g_count = cfg & 0x7FFFu;

    build_tables();
    build_handlers();
    build_scenario();
    build_idt();
    build_stub();
    build_paging();

    e9s("[tssmap] linbase="); e9hex(g_linbase, 8); e9s(" gdt="); e9hex(lin_of(g_gdt), 4);
    e9s(" tssA="); e9hex(lin_of(g_tssA), 4); e9s(" tssB="); e9hex(lin_of(g_tssB), 4);
    e9s(" stkB="); e9hex(lin_of(g_stkB), 4); e9s(" hbuf="); e9hex(lin_of(g_hbuf), 4);
    e9s(" pd="); e9hex(g_pd_lin, 8); e9s(" hole="); e9hex(g_hole_lin, 8); e9s(" gdt2="); e9hex(g_gdt2_lin, 8); e9c('\n');
    e9s("[testcpu] begin n=01");
    e9s(g_sweep ? " sweep\n" : " cksum\n");

    out_word(DBG_IODEBUG, DBG_TSC_PAUSE_CMD);
    ((void (*)(void))(void *)g_stub)();
    out_word(DBG_IODEBUG, DBG_TSC_RESUME_CMD);

    e9s("[testcpu] selfcheck P="); e9hex(g_pass, 2); e9s(" F="); e9hex(g_fail, 2); e9c('\n');
    e9s("[testcpu] end\n");
    out_byte(PIC1_IMR, imr1_save); out_byte(PIC2_IMR, imr2_save);
    irq_on();
}
