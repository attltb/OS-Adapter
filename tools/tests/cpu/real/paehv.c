/*
 * tools/tests/cpu/real/paehv.c — PAE paging under the JIT_ONLY model (DESIGN-P4-CLASS §5.2 C4 · §pae-jit).
 *
 * The JIT walks the PAE tables itself (§pae-jit · 12-02; before that §pae-hv handed the guest to the VM).  This test turns PAE paging on
 * from real mode (PE + PG without a far jump — CS keeps its real-mode cache, the code sits in an identity 2 MB
 * page) and reads a marker through two mappings:
 *   PDPT[0] → PD0[0] = 2 MB identity at 0 · PDPT[1] → PD1[0] = 2 MB at physical 0  (so 4000_0000h + x = x).
 * Through a 2-level walk the same CR3 would read as a page directory of 32-bit entries — the alias would land
 * elsewhere or fault.  Rows: identity read · alias read · alias write seen through the identity map.
 * §clflush rows: CLFLUSH (0F AE /7) through the PAE alias and in real mode — no fault, data unchanged; the log must
 * not carry `§fast-scream` (the JIT emits it instead of handing it to the VM).
 *
 * Reports via 0xE9 LOG + 0x8A00 BREAK (test_lib).  TESTTAG "[PAEHV]".
 */
#include <i86.h>
#include "test_lib.h"

unsigned char g_gdt[16];
unsigned char g_gdtr[6];
unsigned long g_cr3, g_phys, g_rval, g_wval;
volatile unsigned long g_marker = 0x5A5AA5A5UL;
static unsigned char g_pool[3 * 4096 + 4096];

extern void pae_peek(void);
#pragma aux pae_peek = \
    "cli" "push ds" "lgdt fword ptr g_gdtr" \
    "mov eax, cr4" "or eax, 20h" "mov cr4, eax" \
    "mov eax, g_cr3" "mov cr3, eax" \
    "mov eax, cr0" "mov ebx, eax" "or eax, 80000001h" "mov cr0, eax" \
    "mov cx, 8" "mov gs, cx" "mov edi, g_phys" "mov eax, gs:[edi]" "mov g_rval, eax" \
    "mov cr0, ebx" "mov eax, cr4" "and eax, 0FFFFFFDFh" "mov cr4, eax" \
    "pop ds" "sti" modify [ax bx cx di];

extern void pae_poke(void);
#pragma aux pae_poke = \
    "cli" "push ds" "lgdt fword ptr g_gdtr" \
    "mov eax, cr4" "or eax, 20h" "mov cr4, eax" \
    "mov eax, g_cr3" "mov cr3, eax" \
    "mov eax, cr0" "mov ebx, eax" "or eax, 80000001h" "mov cr0, eax" \
    "mov cx, 8" "mov gs, cx" "mov edi, g_phys" "mov eax, g_wval" "mov gs:[edi], eax" \
    "mov cr0, ebx" "mov eax, cr4" "and eax, 0FFFFFFDFh" "mov cr4, eax" \
    "pop ds" "sti" modify [ax bx cx di];

/* §clflush — `clflush gs:[edi]` (65 67 0F AE 3F) under PAE, then read back */
extern void pae_flush(void);
#pragma aux pae_flush = \
    "cli" "push ds" "lgdt fword ptr g_gdtr" \
    "mov eax, cr4" "or eax, 20h" "mov cr4, eax" \
    "mov eax, g_cr3" "mov cr3, eax" \
    "mov eax, cr0" "mov ebx, eax" "or eax, 80000001h" "mov cr0, eax" \
    "mov cx, 8" "mov gs, cx" "mov edi, g_phys" \
    "db 65h, 67h, 0Fh, 0AEh, 3Fh" \
    "mov eax, gs:[edi]" "mov g_rval, eax" \
    "mov cr0, ebx" "mov eax, cr4" "and eax, 0FFFFFFDFh" "mov cr4, eax" \
    "pop ds" "sti" modify [ax bx cx di];

/* §clflush — real mode: `clflush [bx]` (0F AE 3F) */
extern void rm_flush(void);
#pragma aux rm_flush = \
    "mov bx, offset g_marker" "db 0Fh, 0AEh, 3Fh" "mov eax, [bx]" "mov g_rval, eax" modify [ax bx];

#define TAG "[PAEHV] "
static int g_fail;
static void row(const char *k, unsigned long got, unsigned long want)
{
    log_str(TAG); log_str(k); log_str(" got="); log_hex32(got); log_str(" want="); log_hex32(want);
    log_char(' '); log_pass(got == want); log_nl();
    if (got != want) g_fail++;
}

static unsigned long lin_of(void *p) { return ((unsigned long)read_ds() << 4) + (unsigned long)(unsigned)p; }
static void put64(unsigned long lin, unsigned long lo, unsigned long hi)
{
    unsigned long far *q = (unsigned long far *)MK_FP((unsigned)(lin >> 4), (unsigned)(lin & 15));
    q[0] = lo; q[1] = hi;
}

int main(void)
{
    unsigned long base, pdpt, pd0, pd1, m;
    int i;

    log_str(TAG); log_str("begin\n");
    for (i = 0; i < 8; i++) g_gdt[i] = 0;
    g_gdt[8] = 0xFF; g_gdt[9] = 0xFF; g_gdt[10] = 0; g_gdt[11] = 0; g_gdt[12] = 0;
    g_gdt[13] = 0x92; g_gdt[14] = 0xCF; g_gdt[15] = 0;                      /* flat data, 4 GB */
    m = lin_of(&g_gdt[0]);
    g_gdtr[0] = 15; g_gdtr[1] = 0;
    g_gdtr[2] = (unsigned char)m; g_gdtr[3] = (unsigned char)(m >> 8);
    g_gdtr[4] = (unsigned char)(m >> 16); g_gdtr[5] = (unsigned char)(m >> 24);

    base = (lin_of(g_pool) + 4095UL) & ~4095UL;                             /* page-aligned: PDPT · PD0 · PD1 */
    pdpt = base; pd0 = base + 4096UL; pd1 = base + 8192UL;
    for (i = 0; i < 512; i++) { put64(pd0 + i * 8UL, 0, 0); put64(pd1 + i * 8UL, 0, 0); }
    for (i = 0; i < 4; i++) put64(pdpt + i * 8UL, 0, 0);
    put64(pdpt + 0, pd0 | 1UL, 0);
    put64(pdpt + 8, pd1 | 1UL, 0);
    put64(pd0, 0x00000083UL, 0);                                            /* P · RW · PS — 2 MB at 0 */
    put64(pd1, 0x00000083UL, 0);
    g_cr3 = pdpt;

    m = lin_of((void *)&g_marker);
    g_phys = m;               pae_peek(); row("identity.read", g_rval, 0x5A5AA5A5UL);
    g_phys = 0x40000000UL + m; pae_peek(); row("alias.read", g_rval, 0x5A5AA5A5UL);
    g_phys = 0x40000000UL + m; g_wval = 0x13572468UL; pae_poke();
    row("alias.write.seen", g_marker, 0x13572468UL);
    g_phys = 0x40000000UL + m; g_rval = 0; pae_flush(); row("clflush.alias.read", g_rval, 0x13572468UL);
    g_rval = 0; rm_flush(); row("clflush.real.read", g_rval, 0x13572468UL);

    log_str(TAG); log_str("end fail="); log_dec(g_fail); log_nl();
    halt_guest();
    return 0;
}
