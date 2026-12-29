/*
 * tools/tests/cpu/v86/v86_entry.h — **엔진 통째로 V86 에서 돌리는 골격**.
 *
 * ★왜 있나.  tcpuv86*(IOPL 가름·특권·페이징 오라클)만으로는 V86 에서 도는 조각이 그 오라클이 닿는 몇십 개뿐이다.
 *   「V86 은 실모드를 비춘다」(세그먼트 = sel<<4) 이므로 실모드 엔진(`real/testcpu.c` 류)의
 *   run_suite 를 **그대로 V86(IOPL=3) 에서** 돌리면 int·mem·ctl·str·stk 카탈로그 전부가
 *   v86 열에 온다 — 조각의 V861 문맥(pushf/popf/cli/sti/lds… 와 모든 PE1_V861)이 실제로 놓인다.
 *
 * ★모양 (tcpuv86.c 의 모니터를 «한 번» 들어가는 꼴로):
 *   real main → 스텁(PM16, ltr) → `v86_go` (CPL0): 모니터 SS:SP 저장, 9 dword V86 프레임
 *   (GS FS DS ES SS ESP EFLAGS(VM|IOPL3) CS EIP) 를 밀고 `o32 iret` → **V86 의 `v86_entry`**:
 *   `call run_suite` (실모드 C 코드 — 포트 I/O 도 IOPL=3 이라 그대로) → `int 0x30` →
 *   IDT[0x30] 링0 «떠나기» 핸들러: 모니터 SS:SP 복원 + `jmp far [g_cont]` → v86_go 가 `ret`
 *   → 스텁이 PE 를 내리고 실모드로 → `[testcpu] end`.
 *   V86 안의 폴트(#GP #UD #DE #BR …)는 IDT 의 32 비트 게이트(DPL3)로 링0 에 온다: 프레임
 *   [EIP][CS][EFLAGS][ESP][SS][ES][DS][FS][GS] (+errcode).  핸들러는 DS(널이 됐다)를 data16 으로
 *   싣고 `g_fault_vec` 를 적고 프레임의 EIP 를 `g_resume_ip` 로 고쳐 `o32 iret` — 엔진의 실모드
 *   폴트 규약(IVT 훅)과 «같은 관측» 이다.  sweep 이면 핸들러 머리에 END 마커.
 * ★LDTR 은 널로 (pm_lldt_null 과 같은 이유 — TI=1 무작위 선택자의 비결정성).
 * ★엔진의 main 은 뺀다(TESTCPU_ENGINE_NO_MAIN); 드라이버 main 이 여기 `v86_main()` 을 부른다.
 *
 * 쓰는 법:  #define TESTCPU_TABLE "…"  → #define TESTCPU_ENGINE_NO_MAIN → #include "../real/<engine>.c"
 *           → #include "v86_entry.h" → void main(void) { v86_main("<tag>"); }
 */
#ifndef V86_ENTRY_H
#define V86_ENTRY_H

extern unsigned short read_cs(void);
#pragma aux read_cs = "mov ax, cs" value [ax] modify exact [ax];
extern void pm_lldt_null(void);
#pragma aux pm_lldt_null = 0x31 0xC0 0x0F 0x00 0xD0 modify exact [ax];   /* xor ax,ax; lldt ax */

void run_suite(void);        /* 아래 정의 — v86_build_go 가 주소를 쓴다 */

#define V86_SEL_CODE16 0x08
#define V86_SEL_DATA16 0x10
#define V86_SEL_TSS    0x18
#define V86_LEAVE_VEC  0x30

static unsigned char  v86_gdt[8 * 4];
static unsigned char  v86_idt[8 * (V86_LEAVE_VEC + 1)];
static unsigned char  v86_gdtr[6], v86_idtr[6];
/* ★★V86 의 IN/OUT 은 IOPL 이 아니라 **TSS 의 I/O 허가 비트맵**이 가른다 (SDM 20.2.7 — IOPL 은
 *   CLI/STI/PUSHF/POPF/INT/IRET 만).  엔진의 e9 로그·디버그 포트가 V86 안에서 돌므로 전 포트
 *   허가(비트 0) 비트맵 8 KB + 끝 0xFF 를 TSS 뒤에 붙인다.  (첫 판: 첫 OUT e9 가 #GP(0).) */
#define V86_TSS_IOMAP 104
static unsigned char  v86_tss[V86_TSS_IOMAP + 8192 + 1];
static unsigned char  v86_ring0[512];
static unsigned long  v86_linbase;
static unsigned short v86_comseg;
static unsigned short v86_save_ss, v86_save_sp;
static unsigned char  v86_cont[4];
static unsigned char  v86_hbuf[1536];
static unsigned short v86_hoff[V86_LEAVE_VEC + 1];
static unsigned char  v86_go_buf[96];
static unsigned char  v86_entry_buf[32];
static unsigned char  v86_stub[112];
static unsigned       v86_sweep_flag;

static void v86_w16(unsigned char *p, unsigned v) { p[0] = (unsigned char)(v & 0xFF); p[1] = (unsigned char)(v >> 8); }
static void v86_w32(unsigned char *p, unsigned long v)
{ p[0]=(unsigned char)v; p[1]=(unsigned char)(v>>8); p[2]=(unsigned char)(v>>16); p[3]=(unsigned char)(v>>24); }
static void v86_set_desc(unsigned char *d, unsigned long base, unsigned long limit,
                         unsigned char access, unsigned char flags)
{
    d[0]=(unsigned char)(limit&0xFF); d[1]=(unsigned char)((limit>>8)&0xFF);
    d[2]=(unsigned char)(base&0xFF);  d[3]=(unsigned char)((base>>8)&0xFF);
    d[4]=(unsigned char)((base>>16)&0xFF); d[5]=access;
    d[6]=(unsigned char)((flags&0xF0)|((limit>>16)&0x0F)); d[7]=(unsigned char)((base>>24)&0xFF);
}
static void v86_set_gate32(unsigned char *g, unsigned long off, unsigned short sel, unsigned char type)
{
    g[0]=(unsigned char)(off&0xFF); g[1]=(unsigned char)((off>>8)&0xFF);
    g[2]=(unsigned char)(sel&0xFF); g[3]=(unsigned char)(sel>>8);
    g[4]=0; g[5]=type;
    g[6]=(unsigned char)((off>>16)&0xFF); g[7]=(unsigned char)((off>>24)&0xFF);
}
static void v86_put_pseudo(unsigned char *p, unsigned long limit, unsigned long linbase)
{ p[0]=(unsigned char)(limit&0xFF); p[1]=(unsigned char)(limit>>8); v86_w32(&p[2], linbase); }
static int v86_has_errcode(int v) { return (v==8||v==10||v==11||v==12||v==13||v==14||v==17); }

/* ── 링0 핸들러 (V86 폴트 → 기록 + 재개 · 0x30 → 모니터로 떠나기) ─────────────────── */
static void v86_build_handlers(void)
{
    int v, n = 0;
    unsigned base = (unsigned)(void *)v86_hbuf;
    for (v = 0; v <= V86_LEAVE_VEC; v++) {
        v86_hoff[v] = (unsigned short)(base + n);
        if (v86_sweep_flag) { v86_hbuf[n++] = 0xE6; v86_hbuf[n++] = 0xE9; }   /* END 마커 (링0 → OUT 무조건) */
        v86_hbuf[n++]=0xB8; v86_hbuf[n++]=V86_SEL_DATA16; v86_hbuf[n++]=0x00;   /* mov ax,data16 */
        v86_hbuf[n++]=0x8E; v86_hbuf[n++]=0xD8;                                 /* mov ds,ax (널이 됐다) */
        if (v == V86_LEAVE_VEC) {
            v86_hbuf[n++]=0xA1; v86_w16(&v86_hbuf[n],(unsigned)(void*)&v86_save_ss); n+=2;   /* mov ax,[save_ss] */
            v86_hbuf[n++]=0x8E; v86_hbuf[n++]=0xD0;                                          /* mov ss,ax */
            v86_hbuf[n++]=0x8B; v86_hbuf[n++]=0x26; v86_w16(&v86_hbuf[n],(unsigned)(void*)&v86_save_sp); n+=2;
            v86_hbuf[n++]=0xFF; v86_hbuf[n++]=0x2E; v86_w16(&v86_hbuf[n],(unsigned)(void*)v86_cont); n+=2;  /* jmp far [cont] */
            continue;
        }
        /* 폴트: push bp; push ax; mov bp,sp → [bp+4] = errcode|EIP … 32 비트 프레임 */
        v86_hbuf[n++]=0x55; v86_hbuf[n++]=0x50; v86_hbuf[n++]=0x89; v86_hbuf[n++]=0xE5;
        v86_hbuf[n++]=0xC6; v86_hbuf[n++]=0x06; v86_w16(&v86_hbuf[n],(unsigned)(void*)&g_fault_vec); n+=2;
        v86_hbuf[n++]=(unsigned char)v;                                          /* mov byte [g_fault_vec],v */
        v86_hbuf[n++]=0xA1; v86_w16(&v86_hbuf[n],(unsigned)(void*)&g_resume_ip); n+=2;   /* mov ax,[g_resume_ip] */
        if (v86_has_errcode(v)) {
            v86_hbuf[n++]=0x89; v86_hbuf[n++]=0x46; v86_hbuf[n++]=0x08;        /* mov [bp+8],ax (EIP.lo, errcode 위) */
            v86_hbuf[n++]=0x58; v86_hbuf[n++]=0x5D;                            /* pop ax; pop bp */
            v86_hbuf[n++]=0x83; v86_hbuf[n++]=0xC4; v86_hbuf[n++]=0x04;        /* add sp,4 (errcode 32 비트) */
        } else {
            v86_hbuf[n++]=0x89; v86_hbuf[n++]=0x46; v86_hbuf[n++]=0x04;        /* mov [bp+4],ax (EIP.lo) */
            v86_hbuf[n++]=0x58; v86_hbuf[n++]=0x5D;                            /* pop ax; pop bp */
        }
        v86_hbuf[n++]=0x66; v86_hbuf[n++]=0xCF;                                /* o32 iret → V86 재개 */
    }
}

/* ── v86_go (PM16 CPL0): 프레임을 밀고 V86 으로 · 돌아오면 ret ─────────────────────── */
static unsigned short v86_back_off;
static void v86_build_go(void)
{
    int n = 0, i;
    unsigned long seg, ip = (unsigned)(void *)v86_entry_buf;
    unsigned long frame[9];
    v86_comseg = read_cs();                 /* ★build_tables 보다 먼저 불린다 — 여기서 정한다 (첫 판: CS=0 프레임) */
    seg = v86_comseg;
    v86_go_buf[n++]=0x8C; v86_go_buf[n++]=0x16; v86_w16(&v86_go_buf[n],(unsigned)(void*)&v86_save_ss); n+=2; /* mov [save_ss],ss */
    v86_go_buf[n++]=0x89; v86_go_buf[n++]=0x26; v86_w16(&v86_go_buf[n],(unsigned)(void*)&v86_save_sp); n+=2; /* mov [save_sp],sp */
    /* V86 스택 = 지금 SP 아래 (프레임 9 dword 는 iret 이 걷는다 — 그 아래 64 B 여유) */
    frame[0]=seg; frame[1]=seg; frame[2]=seg; frame[3]=seg; frame[4]=seg;   /* GS FS DS ES SS */
    frame[5]=0;                                                              /* ESP — 아래에서 패치 */
    frame[6]=0x00023002ul;                                                   /* EFLAGS: VM | IOPL=3 | bit1 (IF=0) */
    frame[7]=seg; frame[8]=ip;                                               /* CS EIP */
    for (i = 0; i < 9; i++) {
        if (i == 5) {                                       /* push dword (sp - 64): mov ax,sp; sub ax,64; push 0; push ax → 16 비트 둘로 */
            v86_go_buf[n++]=0x89; v86_go_buf[n++]=0xE0;                    /* mov ax,sp */
            v86_go_buf[n++]=0x2D; v86_w16(&v86_go_buf[n], 64); n+=2;       /* sub ax,64 */
            v86_go_buf[n++]=0x6A; v86_go_buf[n++]=0x00;                    /* push word 0 (ESP.hi) */
            v86_go_buf[n++]=0x50;                                          /* push ax   (ESP.lo) */
            continue;
        }
        v86_go_buf[n++]=0x66; v86_go_buf[n++]=0x68; v86_w32(&v86_go_buf[n], frame[i]); n+=4;   /* push dword */
    }
    /* NT 를 끈다 (방어) — IRET 은 NT=1 이면 «태스크 복귀» 로 가 TSS 백링크에서 폴트한다.
     * pushf; pop bx; and bx,~NT; push bx; popf */
    v86_go_buf[n++]=0x9C; v86_go_buf[n++]=0x5B; v86_go_buf[n++]=0x81; v86_go_buf[n++]=0xE3;
    v86_go_buf[n++]=0xFF; v86_go_buf[n++]=0xBF; v86_go_buf[n++]=0x53; v86_go_buf[n++]=0x9D;
    v86_go_buf[n++]=0x66; v86_go_buf[n++]=0xCF;                            /* o32 iret → V86 */
    v86_back_off = (unsigned short)((unsigned)(void*)v86_go_buf + n);
    v86_go_buf[n++]=0xC3;                                                  /* back: ret (모니터로) */
    /* v86_entry (V86 CPL3): call run_suite; int LEAVE */
    n = 0;
    v86_entry_buf[n++]=0xE8;                                               /* call rel16 */
    v86_w16(&v86_entry_buf[n], (unsigned)((unsigned)(void *)run_suite - ((unsigned)(void *)v86_entry_buf + n + 2))); n+=2;
    v86_entry_buf[n++]=0xCD; v86_entry_buf[n++]=V86_LEAVE_VEC;             /* int 0x30 → 링0 떠나기 */
    v86_entry_buf[n++]=0xF4;                                               /* (닿지 않는다) hlt */
}

/* ── 표 (GDT/IDT/TSS) ───────────────────────────────────────────────────────────── */
static void v86_build_tables(void)
{
    int i;
    unsigned long tss_lin, r0;
    v86_comseg  = read_cs();
    v86_linbase = ((unsigned long)v86_comseg) << 4;
    for (i = 0; i < (int)sizeof(v86_gdt); i++) v86_gdt[i] = 0;
    v86_set_desc(&v86_gdt[V86_SEL_CODE16], v86_linbase, 0xFFFFul, 0x9A, 0x00);
    v86_set_desc(&v86_gdt[V86_SEL_DATA16], v86_linbase, 0xFFFFul, 0x92, 0x00);
    for (i = 0; i < (int)sizeof(v86_tss); i++) v86_tss[i] = 0;    /* 비트맵 0 = 전 포트 허가 */
    v86_tss[sizeof(v86_tss) - 1] = 0xFF;                            /* 비트맵 끝 바이트 */
    r0 = (unsigned long)(unsigned)(void *)v86_ring0 + sizeof(v86_ring0);
    v86_w32(&v86_tss[4], r0);              /* ESP0 */
    v86_w16(&v86_tss[8], V86_SEL_DATA16);  /* SS0  */
    v86_w16(&v86_tss[102], V86_TSS_IOMAP); /* I/O 맵 베이스 */
    tss_lin = v86_linbase + (unsigned)(void *)v86_tss;
    v86_set_desc(&v86_gdt[V86_SEL_TSS], tss_lin, (unsigned long)sizeof(v86_tss) - 1ul, 0x89, 0x00);
    for (i = 0; i <= V86_LEAVE_VEC; i++)
        v86_set_gate32(&v86_idt[i * 8], (unsigned long)v86_hoff[i], V86_SEL_CODE16, 0xEE);   /* 32 비트 · DPL3 */
    v86_put_pseudo(v86_gdtr, sizeof(v86_gdt) - 1, v86_linbase + (unsigned)(void *)v86_gdt);
    v86_put_pseudo(v86_idtr, sizeof(v86_idt) - 1, v86_linbase + (unsigned)(void *)v86_idt);
    v86_w16(&v86_cont[0], v86_back_off); v86_w16(&v86_cont[2], V86_SEL_CODE16);
}

/* ── 스텁: real → PM16 → lldt 0 → ltr → call v86_go → PE 내림 → real (+ IDTR 복원) ── */
static const unsigned char v86_real_idtr[6] = { 0xFF, 0x03, 0, 0, 0, 0 };
static const unsigned char v86_stub_tmpl[] = {
    0xFA,                                   /*  0 cli */
    0x0F, 0x01, 0x16, 0x11, 0x11,           /*  1 lgdt [gdtr]  @4 */
    0x0F, 0x01, 0x1E, 0x22, 0x22,           /*  6 lidt [idtr]  @9 */
    0x0F, 0x20, 0xC0, 0x0C, 0x01, 0x0F, 0x22, 0xC0,   /* 11 PE=1 */
    0xEA, 0x33, 0x33, 0x08, 0x00,           /* 19 jmp 08:pm_entry @20 */
    /* pm_entry @24 */
    0xB8, 0x10, 0x00, 0x8E, 0xD8, 0x8E, 0xC0, 0x8E, 0xD0,   /* 24 mov ax,10; ds/es/ss */
    0x31, 0xC0, 0x0F, 0x00, 0xD0,                           /* 33 xor ax,ax; lldt ax */
    0xB8, 0x18, 0x00, 0x0F, 0x00, 0xD8,                     /* 38 mov ax,18; ltr ax */
    0xB8, 0x55, 0x55, 0xFF, 0xD0,                           /* 44 mov ax,&v86_go; call ax  @45 */
    0x0F, 0x20, 0xC0, 0x24, 0xFE, 0x0F, 0x22, 0xC0,         /* 49 PE=0 */
    0xEA, 0x66, 0x66, 0x77, 0x77,                           /* 57 jmp seg:real  @58 @60 */
    /* real @62 */
    0x8C, 0xC8, 0x8E, 0xD8, 0x8E, 0xC0, 0x8E, 0xD0,         /* 62 mov ax,cs; ds/es/ss */
    0x0F, 0x01, 0x1E, 0x44, 0x44,                           /* 70 lidt [real_idtr] @73 */
    0xFB, 0xC3,                                             /* 75 sti; ret */
};
static void v86_build_stub(void)
{
    int i;
    unsigned base = (unsigned)(void *)v86_stub;
    for (i = 0; i < (int)sizeof(v86_stub_tmpl); i++) v86_stub[i] = v86_stub_tmpl[i];
    v86_w16(&v86_stub[4],  (unsigned)(void *)v86_gdtr);
    v86_w16(&v86_stub[9],  (unsigned)(void *)v86_idtr);
    v86_w16(&v86_stub[20], base + 24);
    v86_w16(&v86_stub[45], (unsigned)(void *)v86_go_buf);
    v86_w16(&v86_stub[58], base + 62);
    v86_w16(&v86_stub[60], read_cs());
    v86_w16(&v86_stub[73], (unsigned)(const void *)v86_real_idtr);
}

/* ★V86 에서 «돌 수 없는» 폼 — 템플릿 «안» 에서 특권 폴트가 나고 그 뒤에 스택을 되돌리는 명령
 *   (popf)이 있는 것.  폴트 재개는 템플릿 «뒤» 라 popf 가 건너뛰어져 에필로그의 스택이 한 워드
 *   어긋난다 (`ret` 가 저장된 BP 로 돌아가 스택 위를 실행 — 첫 판 tcpu86m `lidt_m`).  실모드·
 *   PM16(CPL0) 에선 폴트가 없어 문제가 없다.  건너뛴다 — 로그에 남긴다. */
static int v86_skip(const char *tag)
{
    static const char *const no[] = { "lidt_m", "lidt32_m", 0 };
    int i;
    for (i = 0; no[i]; i++) {
        const char *a = tag, *b = no[i];
        while (*a && *a == *b) { a++; b++; }
        if (!*a && !*b) return 1;
    }
    return 0;
}

/* ── run_suite (실모드 C — V86 에서 돈다) + main ───────────────────────────────────── */
void run_suite(void)
{
    int i;
    g_mv_markers = v86_sweep_flag;
    g_rng     = 0x12345678UL;
    g_imm_rng = 0x9E3779B9UL;
    for (i = 0; i < NTESTS; i++) {
        if (!tag_has(g_tests[i].tag, g_only)) continue;
        if (v86_skip(g_tests[i].tag)) { e9s("[testcpu] skip "); e9s(g_tests[i].tag); e9s(" (v86)\n"); continue; }
        e9s("[testcpu] run "); e9s(g_tests[i].tag); e9c('\n');
        if (v86_sweep_flag) {
            /* ★nosweep 폼(x87 env 저장)은 엔진 main 과 같이 건너뛴다 */
            if (g_tests[i].nosweep) { e9s("[testcpu] "); e9s(g_tests[i].tag);
                                      e9s(" sweep-skip=hv-replay-cannot-hold-x87-ptrs\n"); }
            else run_test_sweep(&g_tests[i]);
        }
        else                run_test(&g_tests[i]);
    }
}

static void v86_main(const char *what)
{
    unsigned cfg;
    unsigned char imr1_save, imr2_save;
    irq_off();
    imr1_save = in_byte(PIC1_IMR); imr2_save = in_byte(PIC2_IMR);
    out_byte(PIC1_IMR, 0xFF); out_byte(PIC2_IMR, 0xFF);
    out_word(DBG_IODEBUG, DBG_BREAK_CMD);
    out_word(DBG_IODEBUG, DBG_TSC_PAUSE_CMD);

    cfg = in_word(DBG_IODEBUG);
    v86_sweep_flag = (cfg >> 15) & 1u;
    g_count = cfg & 0x7FFFu;
    { int wi_;
      for (wi_ = 1; wi_ <= 4; wi_++) {
          unsigned w_;
          out_word(DBG_IODEBUG, DBG_SEL_CMD + wi_);
          w_ = in_word(DBG_IODEBUG);
          g_only[(wi_ - 1) * 2]     = (char)(w_ & 0xFFu);
          g_only[(wi_ - 1) * 2 + 1] = (char)((w_ >> 8) & 0xFFu);
      }
      g_only[8] = 0;
      out_word(DBG_IODEBUG, DBG_SEL_CMD);
    }

    build_engine();
#ifdef ENGINE_SETUP
    ENGINE_SETUP();                /* ★엔진의 1 회 설정 (tcpusse 의 enable_sse: CR0.EM/TS 클리어 + CR4.OSFXSR) —
                                    *   실모드 main 만 부르므로 모드 드라이버가 여기서 부르지 않으면 SSE 가 전부 #UD 다 */
#endif
    v86_build_handlers();
    v86_build_go();
    v86_build_tables();
    v86_build_stub();

    e9s("[testcpu] begin n="); e9hex(NTESTS, 2);
    e9s(v86_sweep_flag ? " sweep count=" : " cksum count=");
    e9hex(g_count ? g_count : (v86_sweep_flag ? (unsigned)NPRNG_SWEEP : (unsigned)NPRNG), 4);
    e9s(" v86 "); e9s(what); e9c('\n');

    ((void (*)(void))(void *)v86_stub)();      /* real → PM16 → V86(run_suite) → PM16 → real */

    e9s("[testcpu] end\n");
    out_word(DBG_IODEBUG, DBG_TSC_RESUME_CMD);
    out_byte(PIC1_IMR, imr1_save); out_byte(PIC2_IMR, imr2_save);
    irq_on();
}

#endif /* V86_ENTRY_H */
