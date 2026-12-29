/* §simd-mmio — see simd_mmio.h.  The rules here were kvm.c's (11-30); the backends now only supply memory and state. */
#include "guest/cpu/x86/simd_mmio.h"
#include "guest/mmio.h"
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif

void simd_mmio_piece(UINT64 gpa, UINT8 *hva, UINT8 *buf, UINT32 n, BOOLEAN wr)
{
    if (hva) { if (wr) memcpy(hva, buf, n); else memcpy(buf, hva, n); return; }
    for (UINT32 o = 0; o < n; ) {
        UINT32 c = n - o >= 4 ? 4 : n - o >= 2 ? 2 : 1;
        UINT32 v = 0;
        if (wr) memcpy(&v, buf + o, c);
        if (!mmio_try_access((UINT32)(gpa + o), wr, c, &v))
            mmio_absorb_unclaimed((UINT32)(gpa + o), wr, c, &v);
        if (!wr) memcpy(buf + o, &v, c);
        o += c;
    }
}

/* Stub (SysV on every host: rdi = guest fx, rsi = operand, rdx = host fx save area):
 *   fxsave [rdx] · fxrstor [rdi] · INSN [rsi] · fxsave [rdi] · fxrstor [rdx] · ret
 * The host's whole FPU/SSE state (Windows' callee-saved XMM6–15 included) is saved and restored around the guest's. */
typedef void (__attribute__((sysv_abi)) *simd_stub_fn)(UINT8 *gfx, UINT8 *buf, UINT8 *hfx);
static simd_stub_fn simd_stub_build(const UINT8 *pfx, UINT32 npfx, const UINT8 *opc, UINT32 nop, UINT8 reg)
{
    static UINT8 *page;
    if (!page) {
#ifdef _WIN32
        page = (UINT8 *)VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
#else
        page = mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (page == MAP_FAILED) page = NULL;
#endif
        if (!page) return NULL;
    }
    UINT8 *p = page;
    *p++ = 0x0F; *p++ = 0xAE; *p++ = 0x02;                 /* fxsave  [rdx] */
    *p++ = 0x0F; *p++ = 0xAE; *p++ = 0x0F;                 /* fxrstor [rdi] */
    memcpy(p, pfx, npfx); p += npfx;
    memcpy(p, opc, nop);  p += nop;
    *p++ = (UINT8)((reg << 3) | 6);                        /* mod 00 · rm 110 = [rsi] */
    *p++ = 0x0F; *p++ = 0xAE; *p++ = 0x07;                 /* fxsave  [rdi] */
    *p++ = 0x0F; *p++ = 0xAE; *p++ = 0x0A;                 /* fxrstor [rdx] */
    *p++ = 0xC3;
#ifdef _WIN32
    FlushInstructionCache(GetCurrentProcess(), page, (SIZE_T)(p - page));
#endif
    return (simd_stub_fn)(void *)page;
}

/* Memory-operand direction and size of an x87 (D8–DF) or 0F-map MMX/SSE instruction: 1 = load,
 * 2 = store, 0 = not handled (state/env forms, GPR or flag results, immediates, RMW). */
static int simd_classify(UINT8 o1, UINT8 o2, UINT8 reg, int px /*0 none · 1 66 · 2 F3 · 3 F2*/, int *sz)
{
    if (o1 >= 0xD8 && o1 <= 0xDF) {
        switch (o1) {
        case 0xD8: *sz = 4; return 1;
        case 0xDA: *sz = 4; return 1;
        case 0xDC: *sz = 8; return 1;
        case 0xDE: *sz = 2; return 1;
        case 0xD9: if (reg == 0) { *sz = 4; return 1; } if (reg == 2 || reg == 3) { *sz = 4; return 2; }
                   if (reg == 5) { *sz = 2; return 1; } if (reg == 7) { *sz = 2; return 2; } return 0;
        case 0xDB: if (reg == 0) { *sz = 4; return 1; } if (reg >= 1 && reg <= 3) { *sz = 4; return 2; }
                   if (reg == 5) { *sz = 10; return 1; } if (reg == 7) { *sz = 10; return 2; } return 0;
        case 0xDD: if (reg == 0) { *sz = 8; return 1; } if (reg >= 1 && reg <= 3) { *sz = 8; return 2; }
                   if (reg == 7) { *sz = 2; return 2; } return 0;
        case 0xDF: if (reg == 0) { *sz = 2; return 1; } if (reg >= 1 && reg <= 3) { *sz = 2; return 2; }
                   if (reg == 4 || reg == 6) { *sz = 10; return reg == 4 ? 1 : 2; }
                   if (reg == 5) { *sz = 8; return 1; } if (reg == 7) { *sz = 8; return 2; } return 0;
        }
        return 0;
    }
    if (o1 != 0x0F) return 0;
    int v = px == 1 ? 16 : 8;                              /* MMX m64 · 66 = XMM m128 */
    switch (o2) {
    case 0x10: case 0x28: *sz = px == 2 ? 4 : px == 3 ? 8 : 16; return px >= 2 && o2 == 0x28 ? 0 : 1;   /* movups/ss/sd · movaps */
    case 0x11: case 0x29: *sz = px == 2 ? 4 : px == 3 ? 8 : 16; return px >= 2 && o2 == 0x29 ? 0 : 2;
    case 0x2B: if (px >= 2) return 0; *sz = 16; return 2;                       /* movntps/pd */
    case 0x12: case 0x16: if (px >= 2) return 0; *sz = 8; return 1;            /* movlps/hps · lpd/hpd */
    case 0x13: case 0x17: if (px >= 2) return 0; *sz = 8; return 2;
    case 0x14: case 0x15: if (px >= 2) return 0; *sz = 16; return 1;           /* unpck */
    case 0x6E: if (px >= 2) return 0; *sz = 4; return 1;                       /* movd */
    case 0x7E: if (px == 3) return 0; if (px == 2) { *sz = 8; return 1; } *sz = 4; return 2;   /* movd · F3 movq */
    case 0x6F: if (px == 3) return 0; *sz = px ? 16 : 8; return 1;              /* movq · movdqa/u */
    case 0x7F: if (px == 3) return 0; *sz = px ? 16 : 8; return 2;
    case 0xD6: if (px != 1) return 0; *sz = 8; return 2;                       /* movq m64, xmm */
    case 0xE7: if (px >= 2) return 0; *sz = v; return 2;                       /* movntq · movntdq */
    }
    if ((o2 >= 0x51 && o2 <= 0x5F) && o2 != 0x5A && o2 != 0x5B) {               /* SSE arithmetic / logic */
        if (o2 >= 0x54 && o2 <= 0x57 && px >= 2) return 0;
        if ((o2 == 0x52 || o2 == 0x53) && (px == 1 || px == 3)) return 0;
        *sz = px == 2 ? 4 : px == 3 ? 8 : 16; return 1;
    }
    if (px >= 2) return 0;
    if ((o2 >= 0x60 && o2 <= 0x6B) || (o2 >= 0x74 && o2 <= 0x76) ||
        (o2 >= 0xD1 && o2 <= 0xD5) || (o2 >= 0xD8 && o2 <= 0xDF) || (o2 >= 0xE0 && o2 <= 0xE5) ||
        (o2 >= 0xE8 && o2 <= 0xEF) || (o2 >= 0xF1 && o2 <= 0xF6) || (o2 >= 0xF8 && o2 <= 0xFE) ||
        (px == 1 && (o2 == 0x6C || o2 == 0x6D))) {
        if (o2 == 0xFF) return 0;
        *sz = v; return 1;                                 /* MMX / SSE2 integer: mm|xmm ← op(·, mem) */
    }
    return 0;
}

/* Decode → effective address → load / run / store. */
BOOLEAN simd_mmio_exec(const simd_mmio_in_t *in, UINT8 *gfx_io, simd_mmio_mem_fn mem, void *ctx, simd_mmio_out_t *o)
{
    const UINT8 *ib = in->ib; const UINT32 il = in->il;
    BOOLEAN d32 = in->cs_db && (in->cr0 & 1) && !(in->rflags & (1u << 17));
    BOOLEAN a32 = d32, p66 = FALSE, pf2 = FALSE, pf3 = FALSE;
    int seg = -1; UINT32 i = 0;
    for (;; i++) {
        if (i >= il) return FALSE;
        UINT8 b = ib[i];
        if (b == 0x66) p66 = TRUE;
        else if (b == 0x67) a32 = !d32;
        else if (b == 0xF2) pf2 = TRUE, pf3 = FALSE;
        else if (b == 0xF3) pf3 = TRUE, pf2 = FALSE;
        else if (b == 0x26) seg = 0; else if (b == 0x2E) seg = 1; else if (b == 0x36) seg = 2;
        else if (b == 0x3E) seg = 3; else if (b == 0x64) seg = 4; else if (b == 0x65) seg = 5;
        else break;                                  /* LOCK (F0) falls out here and fails below */
    }
    UINT8 opc[2]; UINT32 nop;
    if (ib[i] >= 0xD8 && ib[i] <= 0xDF) { opc[0] = ib[i]; nop = 1; }
    else if (ib[i] == 0x0F && i + 1 < il)  { opc[0] = 0x0F; opc[1] = ib[i + 1]; nop = 2; }
    else return FALSE;
    i += nop;
    if (i >= il) return FALSE;
    UINT8 modrm = ib[i++];
    UINT8 mod = modrm >> 6, reg = (modrm >> 3) & 7, rm = modrm & 7;
    if (mod == 3) return FALSE;
    int px = pf3 ? 2 : pf2 ? 3 : p66 ? 1 : 0, sz = 0;
    int dir = simd_classify(opc[0], nop == 2 ? opc[1] : 0, reg, nop == 2 ? px : 0, &sz);
    if (!dir) return FALSE;

    /* Effective address. */
    const UINT64 *gpr = in->gpr;
    UINT32 ea = 0; int dseg = 3;                                       /* DS */
    if (a32) {
        BOOLEAN nobase = FALSE;
        if (rm == 4) {
            if (i >= il) return FALSE;
            UINT8 sib = ib[i++], sc = sib >> 6, ix = (sib >> 3) & 7, bs = sib & 7;
            if (ix != 4) ea += (UINT32)gpr[ix] << sc;
            if (bs == 5 && mod == 0) nobase = TRUE;
            else { ea += (UINT32)gpr[bs]; if (bs == 4 || bs == 5) dseg = 2; }
        } else if (rm == 5 && mod == 0) nobase = TRUE;
        else { ea += (UINT32)gpr[rm]; if (rm == 5) dseg = 2; }
        if (nobase || mod == 2) { if (i + 4 > il) return FALSE; INT32 d; memcpy(&d, ib + i, 4); ea += (UINT32)d; i += 4; }
        else if (mod == 1) { if (i + 1 > il) return FALSE; ea += (UINT32)(INT32)(INT8)ib[i]; i += 1; }
    } else {
        static const signed char b16[8] = { 3, 3, 5, 5, -1, -1, 5, 3 }, x16[8] = { 6, 7, 6, 7, 6, 7, -1, -1 };
        UINT32 e = 0;
        if (rm == 6 && mod == 0) { if (i + 2 > il) return FALSE; UINT16 d; memcpy(&d, ib + i, 2); e = d; i += 2; }
        else {
            if (b16[rm] >= 0) e += (UINT16)gpr[b16[rm]];
            if (x16[rm] >= 0) e += (UINT16)gpr[x16[rm]];
            if (rm == 2 || rm == 3 || rm == 6) dseg = 2;
            if (mod == 2) { if (i + 2 > il) return FALSE; INT16 d; memcpy(&d, ib + i, 2); e += (UINT32)(INT32)d; i += 2; }
            else if (mod == 1) { if (i + 1 > il) return FALSE; e += (UINT32)(INT32)(INT8)ib[i]; i += 1; }
        }
        ea = e & 0xFFFF;
    }
    if (seg < 0) seg = dseg;
    UINT32 lin = (UINT32)(in->seg_base[seg] + ea);

    static UINT8 gfx[512] __attribute__((aligned(16))), hfx[512] __attribute__((aligned(16)));
    static UINT8 buf[16] __attribute__((aligned(16)));
    memcpy(gfx, gfx_io, 512);
    UINT16 fsw; memcpy(&fsw, gfx + 2, 2);
    UINT32 mxcsr; memcpy(&mxcsr, gfx + 24, 4);
    /* A pending unmasked x87 exception would raise #MF on the HOST stub (the real CPU would have
     * delivered it before the access, so we never see it); unmasked SSE exceptions could raise #XM
     * on the host.  Neither is ours to run. */
    if (fsw & 0x80) return FALSE;
    if (nop == 2 && (mxcsr & 0x1F80) != 0x1F80) return FALSE;
    memset(buf, 0, sizeof buf);
    if (dir == 1 && !mem(ctx, lin, buf, (UINT32)sz, FALSE)) return FALSE;
    static const UINT8 pfxb[4] = { 0, 0x66, 0xF3, 0xF2 };
    UINT8 pf = pfxb[nop == 2 ? px : 0];
    simd_stub_fn fn = simd_stub_build(&pf, pf ? 1 : 0, opc, nop, reg);
    if (!fn) return FALSE;
    UINT8 keep[24]; memcpy(keep, gfx, sizeof keep);
    fn(gfx, buf, hfx);
    /* The stub's fxsave recorded HOST pointers in the x87 last-instruction / last-operand fields.
     * x87 ops get the guest's (FOP · CS:EIP · DS:operand); MMX/SSE ops leave them as they were. */
    if (nop == 1) {
        UINT16 fop = (UINT16)(((opc[0] & 7) << 8) | modrm);
        UINT32 eip = (UINT32)in->rip, dp = ea;
        UINT16 cs = in->seg_sel[1], ds = in->seg_sel[seg];
        memcpy(gfx + 6, &fop, 2);
        memcpy(gfx + 8, &eip, 4);  memcpy(gfx + 12, &cs, 2); memset(gfx + 14, 0, 2);
        memcpy(gfx + 16, &dp, 4);  memcpy(gfx + 20, &ds, 2); memset(gfx + 22, 0, 2);
    } else memcpy(gfx + 6, keep + 6, 18);
    if (dir == 2 && !mem(ctx, lin, buf, (UINT32)sz, TRUE)) return FALSE;
    memcpy(gfx_io, gfx, 512);
    o->dir = dir; o->sz = sz; o->lin = lin; o->len = i;
    o->new_rip = d32 ? (UINT32)(in->rip + i) : (UINT16)(in->rip + i);
    return TRUE;
}

/* §int-mmio (12-18 · WHPX) — a plain integer MOV between a GPR / an immediate and a trapped page, for a backend whose
 * hypervisor emulator refused it.  Measured: Quake (DOS · Cirrus · HYBRID on WHPX) — `mov [esi+eax*4],ecx` into the VGA
 * window with DS base 10000000h and limit FFFFFFFFh (the linear address wraps past 4 GB to A0000h) ended the run
 * (WHvEmulatorTryMmioEmulation: internal failure, no memory callback).  Forms: 88 89 8A 8B (MOV r/m ↔ r) · C6 C7 /0
 * (MOV r/m, imm) · A0–A3 (MOV AL/eAX ↔ moffs) · MOVS STOS LODS with or without REP (Quake's `rep movsd` from the window
 * hit the same refusal) — at most 4096 elements a call, a REP not done re-executes.  Flags are untouched by these. */
BOOLEAN int_mmio_exec(const simd_mmio_in_t *in, simd_mmio_mem_fn mem, void *ctx, simd_mmio_out_t *o, UINT64 gpr_out[8])
{
    const UINT8 *ib = in->ib; const UINT32 il = in->il;
    BOOLEAN d32 = in->cs_db && (in->cr0 & 1) && !(in->rflags & (1u << 17));
    BOOLEAN a32 = d32, p66 = FALSE;
    int seg = -1; UINT32 i = 0;
    for (;; i++) {
        if (i >= il) return FALSE;
        UINT8 b = ib[i];
        if (b == 0x66) p66 = TRUE;
        else if (b == 0x67) a32 = !d32;
        else if (b == 0x26) seg = 0; else if (b == 0x2E) seg = 1; else if (b == 0x36) seg = 2;
        else if (b == 0x3E) seg = 3; else if (b == 0x64) seg = 4; else if (b == 0x65) seg = 5;
        else if (b == 0xF2 || b == 0xF3) continue;   /* REP: string forms only (checked below) */
        else break;                                  /* LOCK falls out here and fails below */
    }
    const UINT8 op = ib[i++];
    if (op == 0xA4 || op == 0xA5 || op == 0xAA || op == 0xAB || op == 0xAC || op == 0xAD) {   /* MOVS · STOS · LODS */
        BOOLEAN rep = FALSE;
        for (UINT32 j = 0; j + 1 < i; j++) if (ib[j] == 0xF3 || ib[j] == 0xF2) rep = TRUE;
        const int sz = (op & 1) ? ((d32 != p66) ? 4 : 2) : 1;
        const UINT64 am = a32 ? 0xFFFFFFFFull : 0xFFFFull;
        const INT64 step = (in->rflags & 0x400) ? -sz : sz;
        memcpy(gpr_out, in->gpr, 8 * sizeof(UINT64));
        UINT64 cnt = rep ? (gpr_out[1] & am) : 1;
        UINT32 done = 0;
        while (cnt && done < 4096) {                           /* a bounded slice: the rest re-executes (IRQs in between) */
            UINT8 b4[4] = { 0 };
            const UINT32 si = (UINT32)(gpr_out[6] & am), di = (UINT32)(gpr_out[7] & am);
            if (op == 0xA4 || op == 0xA5 || op == 0xAC || op == 0xAD)
                if (!mem(ctx, (UINT32)(in->seg_base[seg < 0 ? 3 : seg] + si), b4, (UINT32)sz, FALSE)) { if (!done) return FALSE; break; }
            if (op == 0xAA || op == 0xAB) memcpy(b4, &gpr_out[0], (size_t)sz);
            if (op == 0xA4 || op == 0xA5 || op == 0xAA || op == 0xAB)
                if (!mem(ctx, (UINT32)(in->seg_base[0] + di), b4, (UINT32)sz, TRUE)) { if (!done) return FALSE; break; }
            if (op == 0xAC || op == 0xAD) {
                UINT32 v = 0; memcpy(&v, b4, (size_t)sz);
                gpr_out[0] = sz == 4 ? v : sz == 2 ? ((gpr_out[0] & ~0xFFFFull) | v) : ((gpr_out[0] & ~0xFFull) | v);
            }
            if (op != 0xAA && op != 0xAB) gpr_out[6] = (gpr_out[6] & ~am) | ((gpr_out[6] + (UINT64)step) & am);
            if (op != 0xAC && op != 0xAD) gpr_out[7] = (gpr_out[7] & ~am) | ((gpr_out[7] + (UINT64)step) & am);
            if (rep) gpr_out[1] = (gpr_out[1] & ~am) | ((gpr_out[1] - 1) & am);
            cnt--; done++;
        }
        o->dir = (op == 0xAC || op == 0xAD) ? 1 : 2; o->sz = sz; o->len = i;
        o->lin = (UINT32)(in->seg_base[0] + (UINT32)(in->gpr[7] & am));
        o->new_rip = cnt ? in->rip : (d32 ? (UINT32)(in->rip + i) : (UINT16)(in->rip + i));   /* a REP not finished stays */
        return TRUE;
    }
    const int osz = (op == 0x88 || op == 0x8A || op == 0xC6 || op == 0xA0 || op == 0xA2) ? 1 : (d32 != p66) ? 4 : 2;
    UINT32 ea = 0; int dseg = 3, reg = 0, dir;
    if (op >= 0xA0 && op <= 0xA3) {                  /* moffs */
        if (a32) { if (i + 4 > il) return FALSE; memcpy(&ea, ib + i, 4); i += 4; }
        else     { if (i + 2 > il) return FALSE; UINT16 d; memcpy(&d, ib + i, 2); ea = d; i += 2; }
        dir = (op & 2) ? 2 : 1;
    } else {
        if (op != 0x88 && op != 0x89 && op != 0x8A && op != 0x8B && op != 0xC6 && op != 0xC7) return FALSE;
        for (UINT32 j = 0; j + 1 < i; j++) if (ib[j] == 0xF2 || ib[j] == 0xF3) return FALSE;
        if (i >= il) return FALSE;
        UINT8 modrm = ib[i++], mod = modrm >> 6, rm = modrm & 7;
        reg = (modrm >> 3) & 7;
        if (mod == 3) return FALSE;
        if ((op == 0xC6 || op == 0xC7) && reg != 0) return FALSE;
        const UINT64 *gpr = in->gpr;
        if (a32) {
            BOOLEAN nobase = FALSE;
            if (rm == 4) {
                if (i >= il) return FALSE;
                UINT8 sib = ib[i++], sc = sib >> 6, ix = (sib >> 3) & 7, bs = sib & 7;
                if (ix != 4) ea += (UINT32)gpr[ix] << sc;
                if (bs == 5 && mod == 0) nobase = TRUE;
                else { ea += (UINT32)gpr[bs]; if (bs == 4 || bs == 5) dseg = 2; }
            } else if (rm == 5 && mod == 0) nobase = TRUE;
            else { ea += (UINT32)gpr[rm]; if (rm == 5) dseg = 2; }
            if (nobase || mod == 2) { if (i + 4 > il) return FALSE; INT32 d; memcpy(&d, ib + i, 4); ea += (UINT32)d; i += 4; }
            else if (mod == 1) { if (i + 1 > il) return FALSE; ea += (UINT32)(INT32)(INT8)ib[i]; i += 1; }
        } else {
            static const signed char b16[8] = { 3, 3, 5, 5, -1, -1, 5, 3 }, x16[8] = { 6, 7, 6, 7, 6, 7, -1, -1 };
            UINT32 e = 0;
            if (rm == 6 && mod == 0) { if (i + 2 > il) return FALSE; UINT16 d; memcpy(&d, ib + i, 2); e = d; i += 2; }
            else {
                if (b16[rm] >= 0) e += (UINT16)gpr[b16[rm]];
                if (x16[rm] >= 0) e += (UINT16)gpr[x16[rm]];
                if (rm == 2 || rm == 3 || rm == 6) dseg = 2;
                if (mod == 2) { if (i + 2 > il) return FALSE; INT16 d; memcpy(&d, ib + i, 2); e += (UINT32)(INT32)d; i += 2; }
                else if (mod == 1) { if (i + 1 > il) return FALSE; e += (UINT32)(INT32)(INT8)ib[i]; i += 1; }
            }
            ea = e & 0xFFFF;
        }
        dir = (op == 0x8A || op == 0x8B) ? 1 : 2;
    }
    if (seg < 0) seg = dseg;
    const UINT32 lin = (UINT32)(in->seg_base[seg] + ea);     /* 32-bit linear: wraps as the CPU does */
    UINT8 buf[4] = { 0 };
    memcpy(gpr_out, in->gpr, 8 * sizeof(UINT64));
    if (op == 0xC6 || op == 0xC7) {                    /* immediate after the address bytes */
        const UINT32 n = osz == 1 ? 1 : osz == 2 ? 2 : 4;
        if (i + n > il) return FALSE;
        memcpy(buf, ib + i, n); i += n;
    } else if (dir == 2) {
        const int r = (op >= 0xA0) ? 0 : reg;
        UINT64 v = (osz == 1 && r >= 4) ? (in->gpr[r - 4] >> 8) : in->gpr[osz == 1 ? r & 3 : r];
        memcpy(buf, &v, (size_t)osz);
    }
    if (!mem(ctx, lin, buf, (UINT32)osz, dir == 2)) return FALSE;
    if (dir == 1) {
        const int r = (op >= 0xA0) ? 0 : reg;
        UINT32 v = 0; memcpy(&v, buf, (size_t)osz);
        if (osz == 4)      gpr_out[r] = v;                                                   /* (32-bit: upper half zero) */
        else if (osz == 2) gpr_out[r] = (gpr_out[r] & ~0xFFFFull) | (v & 0xFFFF);
        else if (r < 4)    gpr_out[r] = (gpr_out[r] & ~0xFFull) | (v & 0xFF);
        else               gpr_out[r - 4] = (gpr_out[r - 4] & ~0xFF00ull) | ((UINT64)(v & 0xFF) << 8);
    }
    o->dir = dir; o->sz = osz; o->lin = lin; o->len = i;
    o->new_rip = d32 ? (UINT32)(in->rip + i) : (UINT16)(in->rip + i);
    return TRUE;
}
