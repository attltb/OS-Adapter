/*
 * tools/tests/cpu/pm/pm_entry.h
 *
 * Shared PM-entry scaffold for the cpu/pm/ TESTCPU harnesses — the reusable
 * one-time real->PM16->real machinery that every PM class hand-rolled a copy of
 * (DESIGN-TESTCPU-ORACLE §8 / DESIGN-TESTCPU-MODES §8, "converge the PM entry
 * stub").  This header is a MENU of byte-emitters + composite builders, not a
 * monolith: each class pulls the pieces it needs and keeps its own build_engine
 * prologue/epilogue, set_case/fold_out, driver loop, and forms .inc.
 *
 * Faithfulness contract: the composite builders take the caller's global
 * addresses as parameters and emit the SAME instruction structure each class
 * open-coded, so a migrated harness produces byte-identical behavior — the
 * per-form checksum folds CAPTURED VALUES (not code addresses), so it is
 * invariant across the extraction (proven by re-running the class campaign and
 * comparing cksum= lines pre/post migration).
 *
 * Each cpu/pm/ harness is its own translation unit compiled to a standalone
 * .COM, so the `static` definitions here get a private copy per class — no
 * cross-TU linkage conflict.  Include AFTER testcpu_common.h.
 *
 * Covers the pm16/pf/pmf/pmc/s32/span family (sti;ret tail, no real-IDT
 * restore).  The pmi/pm32 variant additionally restores the real-mode IDTR
 * before STI and carries a TSS + LTR; those config knobs (tss_width, load_tr,
 * idtr_real restore) are intentionally NOT wired here yet — they migrate later
 * when those classes are pulled onto this header.
 */
#ifndef TESTCPU_PM_ENTRY_H
#define TESTCPU_PM_ENTRY_H

extern unsigned short read_cs(void);
#pragma aux read_cs = "mov ax, cs" value [ax] modify exact [ax];
/* ★★널 LDT (무작위 TI=1 선택자를 싣는 폼 — 예: `tcpuc32k pop_fs32`).  리셋 LDTR 은 실리콘도
 *   KVM 도 «selector 0 · base 0 · limit FFFF · present» 라 **TI=1 선택자가 걸러지지 않고**
 *   선형 0..FFFF(IVT·BDA·DOS 데이터) 를 기술자로 읽는다 — 그 바이트는 시간에 따라 바뀌어
 *   (BDA 틱 등) 같은 프로그램이 판마다 다른 결과를 낸다 (HV 골든도 두 값).  무작위 선택자를
 *   세그먼트 레지스터에 싣는 드라이버는 PM 진입 직후 LDTR 을 널로 — TI=1 은 언제나 #GP(sel).
 *   (tcpupop/tcpusegs 는 진짜 LDT 를 싣는다 — 같은 이유.)  wcc -0 이라 원바이트. */
extern void pm_lldt_null(void);
#pragma aux pm_lldt_null = 0x31 0xC0 0x0F 0x00 0xD0 modify exact [ax];   /* xor ax,ax; lldt ax */

/* ---- little-endian field writers --------------------------------------- */
static void w16(unsigned char *p, unsigned v)
{ p[0] = (unsigned char)(v & 0xFF); p[1] = (unsigned char)(v >> 8); }
static void w32(unsigned char *p, unsigned long v)
{ p[0]=(unsigned char)v; p[1]=(unsigned char)(v>>8); p[2]=(unsigned char)(v>>16); p[3]=(unsigned char)(v>>24); }

/* ---- descriptor / gate / pseudo-descriptor builders -------------------- */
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
{ p[0] = (unsigned char)(limit & 0xFF); p[1] = (unsigned char)(limit >> 8); w32(&p[2], linbase); }

/* Vectors that push a CPU error code onto the fault frame (386 exceptions). */
static int has_errcode(int v)
{ return (v==8||v==10||v==11||v==12||v==13||v==14||v==17); }

/* ---- real -> PM16 -> run_suite() -> real SMC stub ---------------------- *
 * 83-byte template: cli / lgdt / lidt / set PE / far jmp to pm_entry / load
 * data16 selectors / call run_suite / RELOAD data16 into ds/es/ss/fs/gs / clear
 * PE / far jmp to real / reload real selectors (ds/es/ss/fs/gs = cs) / lidt
 * real / sti / ret.  Patch sites: [4]=&gdtr, [9]=&idtr, [20]=pm_entry off,
 * [34]=&run_suite, [60]=real off, [62]=real seg, [79]=&real_idtr. */
/* ★★실모드 IDTR 복원 (2026-09-12).  PM 을 나온 뒤 `sti` 하는데 IDTR 이 여전히 PM IDT 를
 *   가리키고 있었다 — 실리콘은 실모드 IRQ 도 **IDTR.base** 의 IVT 로 벡터하므로 첫 IRQ 가
 *   PM 게이트 바이트를 IVT 로 읽어 트리플 폴트/행 (tcpuiret·tcpuspan 골든 레그가 테스트
 *   «뒤» 에 죽거나 멈춰 판정기를 흔들었다).  우리 JIT 은 IVT 를 0:0 으로 고정해 이 실수를
 *   가렸다.  ∴ 되돌아온 직후 `lidt [pm_real_idtr]` (limit 0x3FF, base 0).
 *   tcpupmi/pm32 변종은 자기 스텁에 이미 있었다.
 * ★★PE 를 끄기 «전에» 데이터 세그먼트를 0x10 으로 다시 싣는다 (2026-10-06).  실리콘은 실모드에서
 *   세그먼트를 실어도 base 만 바꾸고 숨은 한계·속성은 그대로 둔다 (unreal mode 의 원리).  run_suite 가
 *   남긴 ES·SS(tcpumemp 의 expand-down SEL_ED · SS 한계 폼)가 실모드로 넘어가 DOS 의 첫 push 가 #SS →
 *   그 배달의 push 가 또 폴트 → 삼중 폴트였다 — HV 골든 레그가 `end` 뒤 웜 리셋을 되풀이해 g 줄 수가
 *   i 의 몇 배가 됐고(CKSUM-FAIL), JIT 레그는 같은 자리에서 갭으로 멈췄다.  FS·GS 도 같이: 실모드에서
 *   DS 와 같은 값으로 둔다. */
static const unsigned char pm_real_idtr[6] = { 0xFF, 0x03, 0, 0, 0, 0 };
#define PM_STUB_LEN 83
static const unsigned char pm_stub_tmpl[PM_STUB_LEN] = {
    0xFA,                               /*  0: cli                            */
    0x0F, 0x01, 0x16, 0x11, 0x11,       /*  1: lgdt [gdtr]        patch @4    */
    0x0F, 0x01, 0x1E, 0x22, 0x22,       /*  6: lidt [idtr]        patch @9    */
    0x0F, 0x20, 0xC0,                   /* 11: mov eax,cr0                    */
    0x0C, 0x01,                         /* 14: or al,1                        */
    0x0F, 0x22, 0xC0,                   /* 16: mov cr0,eax                    */
    0xEA, 0x33, 0x33, 0x08, 0x00,       /* 19: jmp 0x08:pm_entry  off @20     */
    0xB8, 0x10, 0x00,                   /* 24: mov ax,0x10  (data16 sel)      */
    0x8E, 0xD8, 0x8E, 0xC0, 0x8E, 0xD0, /* 27: mov ds/es/ss,ax                */
    0xB8, 0x55, 0x55,                   /* 33: mov ax,&run_suite  patch @34   */
    0xFF, 0xD0,                         /* 36: call ax                        */
    0xB8, 0x10, 0x00,                   /* 38: mov ax,0x10  — sane caches for real mode */
    0x8E, 0xD8, 0x8E, 0xC0, 0x8E, 0xD0, /* 41: mov ds/es/ss,ax                */
    0x8E, 0xE0, 0x8E, 0xE8,             /* 47: mov fs/gs,ax                   */
    0x0F, 0x20, 0xC0,                   /* 51: mov eax,cr0                    */
    0x24, 0xFE,                         /* 54: and al,0xFE                    */
    0x0F, 0x22, 0xC0,                   /* 56: mov cr0,eax                    */
    0xEA, 0x66, 0x66, 0x77, 0x77,       /* 59: jmp seg:real  off@60 seg@62    */
    0x8C, 0xC8,                         /* 64: mov ax,cs                      */
    0x8E, 0xD8, 0x8E, 0xC0, 0x8E, 0xD0, /* 66: mov ds/es/ss,ax                */
    0x8E, 0xE0, 0x8E, 0xE8,             /* 72: mov fs/gs,ax                   */
    0x0F, 0x01, 0x1E, 0x44, 0x44,       /* 76: lidt [pm_real_idtr] patch @79  */
    0xFB,                               /* 81: sti                            */
    0xC3,                               /* 82: ret                            */
};

/* Copy the template into stub[] and patch the seven sites; return stub's near
 * base offset.  The caller supplies its own IDT-gate fill policy and (for the
 * pm16/s32 catch-all) an optional HLT tail at stub[PM_STUB_LEN]. */
static unsigned pm_build_stub(unsigned char *stub, const void *gdtr, const void *idtr,
                              const void *run_suite)
{
    int i;
    unsigned base = (unsigned)(void *)stub;
    for (i = 0; i < PM_STUB_LEN; i++) stub[i] = pm_stub_tmpl[i];
    w16(&stub[4],  (unsigned)gdtr);
    w16(&stub[9],  (unsigned)idtr);
    w16(&stub[20], base + 24);
    w16(&stub[34], (unsigned)run_suite);
    w16(&stub[60], base + 64);
    w16(&stub[62], read_cs());
    w16(&stub[79], (unsigned)(const void *)pm_real_idtr);
    return base;
}

/* ---- PM-IDT fault-capture handler skeleton (CPL0->CPL0, 16-bit gates) --- *
 * For each vector 0..31 emit: push bp; push ax; mov bp,sp; record the vector;
 * for errcode vectors read [bp+4]=err and (if pcr2) mov eax,cr2 -> [pcr2];
 * patch the frame IP to *presume; pop; (add sp,2 to drop errcode) iret.  A
 * faulting access resumes at *presume (the epilogue), leaving vec/err/cr2 in
 * the caller's globals.  When sweep, an END marker (OUT 0xE9,AL) opens each
 * handler entry so the marker-bounded differential closes at the delivery
 * point with the exception frame live.  hoff[v] receives each entry offset. */
static void pm_build_handlers(unsigned char *buf, unsigned short *hoff,
                              void *pvec, void *perr, void *pcr2, void *presume,
                              int sweep)
{
    int v, n = 0;
    unsigned base = (unsigned)(void *)buf;
    for (v = 0; v < 32; v++) {
        hoff[v] = (unsigned short)(base + n);
        if (sweep) { buf[n++]=0xE6; buf[n++]=0xE9; }                 /* END marker */
        buf[n++]=0x55; buf[n++]=0x50; buf[n++]=0x89; buf[n++]=0xE5;  /* push bp;push ax;mov bp,sp */
        buf[n++]=0xC7; buf[n++]=0x06; w16(&buf[n],(unsigned)pvec); n+=2; w16(&buf[n],(unsigned)v); n+=2;
        if (has_errcode(v)) {
            buf[n++]=0x8B; buf[n++]=0x46; buf[n++]=0x04;             /* mov ax,[bp+4] (err) */
            buf[n++]=0xA3; w16(&buf[n],(unsigned)perr); n+=2;
            if (pcr2) {
                buf[n++]=0x0F; buf[n++]=0x20; buf[n++]=0xD0;         /* mov eax,cr2 */
                buf[n++]=0x66; buf[n++]=0xA3; w16(&buf[n],(unsigned)pcr2); n+=2;
            }
            buf[n++]=0xA1; w16(&buf[n],(unsigned)presume); n+=2;     /* mov ax,[presume] */
            buf[n++]=0x89; buf[n++]=0x46; buf[n++]=0x06;             /* mov [bp+6],ax (IP) */
            buf[n++]=0x58; buf[n++]=0x5D; buf[n++]=0x83; buf[n++]=0xC4; buf[n++]=0x02; buf[n++]=0xCF; /* pop ax;pop bp;add sp,2;iret */
        } else {
            buf[n++]=0xC7; buf[n++]=0x06; w16(&buf[n],(unsigned)perr); n+=2; w16(&buf[n],0u); n+=2;
            buf[n++]=0xA1; w16(&buf[n],(unsigned)presume); n+=2;
            buf[n++]=0x89; buf[n++]=0x46; buf[n++]=0x04;             /* mov [bp+4],ax (IP) */
            buf[n++]=0x58; buf[n++]=0x5D; buf[n++]=0xCF;             /* pop ax;pop bp;iret */
        }
    }
}

/* ---- arithmetic/no-errcode fault capture (engine g_fault_vec model) ----- *
 * For a PM catalog harness that reuses the shared real-mode engine's fault
 * model (testcpu_common.h: g_fault_vec is a BYTE, resume at g_resume_ip), the
 * catalog itself raises #DE/#BR/#UD/#NM on some seeds (e.g. DIV by 0, BOUND out
 * of range) — those are DEFINED instruction outcomes folded into the checksum,
 * not descriptor faults.  Each vector 0..31 records BYTE [pvec]=v and resumes at
 * *presume (the per-case epilogue); AX is preserved so the captured post-fault
 * state is architectural.  Errcode vectors pop their error code so the IRET
 * frame stays well-formed (a stray #GP won't derail).  Install via 16-bit IDT
 * interrupt gates (type 0x86).  Distinct from pm_build_handlers, which captures
 * the WORD vec+errcode+CR2 for the descriptor / page-fault classes. */
static void pm_build_faultvec_handlers(unsigned char *buf, unsigned short *hoff,
                                       void *pvec, void *presume, int sweep)
{
    int v, n = 0;
    unsigned base = (unsigned)(void *)buf;
    for (v = 0; v < 32; v++) {
        hoff[v] = (unsigned short)(base + n);
        if (sweep) { buf[n++]=0xE6; buf[n++]=0xE9; }                 /* END marker */
        buf[n++]=0x50; buf[n++]=0x55; buf[n++]=0x89; buf[n++]=0xE5;  /* push ax;push bp;mov bp,sp */
        buf[n++]=0xC6; buf[n++]=0x06; w16(&buf[n],(unsigned)pvec); n+=2; buf[n++]=(unsigned char)v; /* mov byte [pvec],v */
        buf[n++]=0xA1; w16(&buf[n],(unsigned)presume); n+=2;         /* mov ax,[presume] */
        if (has_errcode(v)) {
            buf[n++]=0x89; buf[n++]=0x46; buf[n++]=0x06;             /* mov [bp+6],ax (IP above errcode) */
            buf[n++]=0x5D; buf[n++]=0x58;                            /* pop bp; pop ax */
            buf[n++]=0x83; buf[n++]=0xC4; buf[n++]=0x02; buf[n++]=0xCF; /* add sp,2; iret */
        } else {
            buf[n++]=0x89; buf[n++]=0x46; buf[n++]=0x04;             /* mov [bp+4],ax (IP) */
            buf[n++]=0x5D; buf[n++]=0x58; buf[n++]=0xCF;             /* pop bp; pop ax; iret */
        }
    }
}

/* ---- enable-paging (PG+WP) / disable-paging SMC ------------------------ */
static void pm_build_pg(unsigned char *pgon, unsigned char *pgoff, unsigned long pd_phys)
{
    int n = 0;
    pgon[n++]=0x66; pgon[n++]=0xB8; w32(&pgon[n], pd_phys); n+=4;      /* mov eax,pd_phys */
    pgon[n++]=0x0F; pgon[n++]=0x22; pgon[n++]=0xD8;                    /* mov cr3,eax */
    pgon[n++]=0x0F; pgon[n++]=0x20; pgon[n++]=0xC0;                    /* mov eax,cr0 */
    pgon[n++]=0x66; pgon[n++]=0x0D; w32(&pgon[n], 0x80010000ul); n+=4; /* or eax,PG|WP */
    pgon[n++]=0x0F; pgon[n++]=0x22; pgon[n++]=0xC0;                    /* mov cr0,eax */
    pgon[n++]=0xEB; pgon[n++]=0x00;                                    /* jmp short $+2 */
    pgon[n++]=0xC3;                                                    /* ret */

    n = 0;
    pgoff[n++]=0x0F; pgoff[n++]=0x20; pgoff[n++]=0xC0;                 /* mov eax,cr0 */
    pgoff[n++]=0x66; pgoff[n++]=0x25; w32(&pgoff[n], 0x7FFEFFFFul); n+=4; /* and eax,~(PG|WP) */
    pgoff[n++]=0x0F; pgoff[n++]=0x22; pgoff[n++]=0xC0;                 /* mov cr0,eax */
    pgoff[n++]=0xC3;                                                   /* ret */
}

#endif /* TESTCPU_PM_ENTRY_H */
