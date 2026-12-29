/*
 * tools/tests/lfbtest.c
 *
 * OS Adapter Layer 2 — VBE Linear Frame Buffer (LFB) linear write/readback.
 *
 * The banked VBE path (bank window at 0xA0000) is already covered by
 * vbetest.c (S9).  This test exercises the LFB *linear* axis (R7): set an
 * LFB-capable VBE mode with the LFB bit (mode|0x4000), take the PhysBasePtr
 * the BIOS reports (= the SeaBIOS-assigned PCI BAR0), and write a signature
 * pattern straight to that high physical address, then read it back.
 *
 * Access uses "unreal mode": briefly enter protected mode, load a flat
 * 4GB-limit descriptor into GS, drop back to real mode (GS keeps the big
 * limit) so gs:[edi] with a 32-bit EDI reaches the LFB physical address.
 * Real mode is required (no V86) — the fixture boots the HIMEMX-only menu.
 *
 * Why the offset choices: the KVM backend's sparse himap is 128 x 4KB =
 * 512KB, so a per-page LFB mapping silently overflows past 512KB.  We probe
 * offset 0, 0x80000 (512KB — the himap-cap witness), 0x400000 (4MB), and
 * near the 8MB VRAM end, so partial-coverage bugs FAIL loudly instead of
 * looking like a pass on the first page.  See docs/device/DESIGN-VBE-LFB.md and
 * [[project_vbe_lfb_never_worked]].
 *
 * Reports via 0xE9 LOG + 0x8A00 BREAK (test_lib).  TESTTAG "[LFBTEST]".
 */

#include <i86.h>
#include "test_lib.h"

/* ---- VBE INT 10h helpers (same pragma-aux as vbetest.c) --------------- */

extern unsigned int vbe_get_info(unsigned int es_seg, unsigned int di_off);
#pragma aux vbe_get_info = \
    "mov es, bx" "mov ax, 4F00h" "int 10h" \
    parm [bx] [di] value [ax] modify [es];

extern unsigned int vbe_get_mode_info(unsigned int mode, unsigned int es_seg,
                                      unsigned int di_off);
#pragma aux vbe_get_mode_info = \
    "mov es, bx" "mov ax, 4F01h" "int 10h" \
    parm [cx] [bx] [di] value [ax] modify [es];

extern unsigned int vbe_set_mode(unsigned int mode);
#pragma aux vbe_set_mode = \
    "mov ax, 4F02h" "int 10h" parm [bx] value [ax] modify [];

extern void int10_set_legacy_mode(unsigned char mode);
#pragma aux int10_set_legacy_mode = \
    "mov ah, 00h" "int 10h" parm [al] modify [ax];

/* VBE mode-info block field offsets (VBE 3.0), per vbetest.c. */
#define VMI_ATTR(b)     (*(unsigned int  *)((b) + 0))   /* bit7 = LFB avail */
#define VMI_XRES(b)     (*(unsigned int  *)((b) + 18))
#define VMI_YRES(b)     (*(unsigned int  *)((b) + 20))
#define VMI_BPP(b)      (*(unsigned char *)((b) + 25))
#define VMI_LFB_PHYS(b) (*(unsigned long *)((b) + 40))  /* PhysBasePtr */

#define VBE_ATTR_LFB    0x0080u   /* mode attribute bit 7: LFB available */
#define VBE_MODE_LFB    0x4000u   /* mode|0x4000 = linear framebuffer */

static char vbe_buf[512];

/* ---- unreal-mode flat-GS setup + high-physical poke/peek -------------- */

/* GDT: [0]=null, [1]=flat 4GB data (base0 lim0xFFFFF G=4K B=32 = 4GB). */
unsigned char g_gdt[16];
unsigned char g_gdtr[6];        /* limit(2) + linear base(4) */
unsigned long g_lfb_phys;       /* EDI target (physical) */
unsigned long g_lfb_wval;       /* value to write */
unsigned long g_lfb_rval;       /* value read back */

/* Write g_lfb_wval to physical g_lfb_phys via unreal-mode GS. */
extern void lfb_poke32(void);
#pragma aux lfb_poke32 =        \
    "cli"                       \
    "push ds"                   \
    "lgdt fword ptr g_gdtr"     \
    "mov eax, cr0"              \
    "mov ebx, eax"              \
    "or al, 1"                  \
    "mov cr0, eax"              \
    "mov cx, 8"                 \
    "mov gs, cx"                \
    "mov cr0, ebx"              \
    "mov edi, g_lfb_phys"       \
    "mov eax, g_lfb_wval"       \
    "mov gs:[edi], eax"         \
    "pop ds"                    \
    "sti"                       \
    modify [ax bx cx di];

/* Read physical g_lfb_phys via unreal-mode GS into g_lfb_rval. */
extern void lfb_peek32(void);
#pragma aux lfb_peek32 =        \
    "cli"                       \
    "push ds"                   \
    "lgdt fword ptr g_gdtr"     \
    "mov eax, cr0"              \
    "mov ebx, eax"              \
    "or al, 1"                  \
    "mov cr0, eax"              \
    "mov cx, 8"                 \
    "mov gs, cx"                \
    "mov cr0, ebx"              \
    "mov edi, g_lfb_phys"       \
    "mov eax, gs:[edi]"         \
    "mov g_lfb_rval, eax"       \
    "pop ds"                    \
    "sti"                       \
    modify [ax bx cx di];

static void unreal_setup(void)
{
    unsigned long lin;
    int i;
    for (i = 0; i < 8; i++) g_gdt[i] = 0;              /* null desc */
    g_gdt[8]  = 0xFF; g_gdt[9]  = 0xFF;                /* limit 15:0  */
    g_gdt[10] = 0x00; g_gdt[11] = 0x00; g_gdt[12] = 0x00; /* base 23:0 */
    g_gdt[13] = 0x92;                                  /* P|DPL0|data|RW */
    g_gdt[14] = 0xCF;                                  /* G|B|limit19:16=F */
    g_gdt[15] = 0x00;                                  /* base 31:24 */
    lin = ((unsigned long)read_ds() << 4) + (unsigned long)(unsigned)(&g_gdt[0]);
    g_gdtr[0] = 15; g_gdtr[1] = 0;                     /* limit = 16-1 */
    g_gdtr[2] = (unsigned char)(lin);
    g_gdtr[3] = (unsigned char)(lin >> 8);
    g_gdtr[4] = (unsigned char)(lin >> 16);
    g_gdtr[5] = (unsigned char)(lin >> 24);
}

/* ---- test body ------------------------------------------------------- */

#define TAG "[LFBTEST] "
static void tag(const char *k) { log_str(TAG); log_str(k); log_char('='); }

/* Offsets across the 8MB VRAM.  0x80000 = 512KB is the himap-cap witness. */
static const unsigned long probe_off[] = {
    0x00000000UL, 0x00080000UL, 0x00400000UL, 0x007FFFF0UL,
};
#define PROBE_OFF_N (sizeof(probe_off) / sizeof(probe_off[0]))

int main(void)
{
    unsigned int rc, i, j;
    unsigned long lfb_base;
    unsigned int lfb_mode = 0x111;   /* 640x480x16 direct — LFB-capable */
    int all_ok = 1;

    log_str(TAG); log_str("begin\n");

    /* VBE present? */
    for (j = 0; j < 4; j++) vbe_buf[j] = "VBE2"[j];
    for (j = 4; j < 512; j++) vbe_buf[j] = 0;
    rc = vbe_get_info(read_ds(), (unsigned int)vbe_buf);
    tag("info_rc"); log_hex16(rc); log_nl();

    /* Mode info for the LFB mode — check LFB attr + get PhysBasePtr. */
    for (j = 0; j < 512; j++) vbe_buf[j] = 0;
    rc = vbe_get_mode_info(lfb_mode, read_ds(), (unsigned int)vbe_buf);
    lfb_base = VMI_LFB_PHYS(vbe_buf);
    tag("modeinfo"); log_str("mode="); log_hex16(lfb_mode);
    log_str(" rc="); log_hex16(rc);
    log_str(" attr="); log_hex16(VMI_ATTR(vbe_buf));
    log_str(" "); log_dec(VMI_XRES(vbe_buf)); log_char('x');
    log_dec(VMI_YRES(vbe_buf)); log_char('x'); log_dec(VMI_BPP(vbe_buf));
    log_str(" physbase="); log_hex32(lfb_base); log_nl();

    if ((rc & 0xFF00) != 0 || !(VMI_ATTR(vbe_buf) & VBE_ATTR_LFB) || lfb_base == 0) {
        tag("precheck"); log_pass(0);
        log_str(" (mode/LFB-attr/physbase unusable)\n");
        log_str(TAG); log_str("end\n"); halt_guest(); return 0;
    }

    /* Set the mode with the LFB bit. */
    rc = vbe_set_mode(lfb_mode | VBE_MODE_LFB);
    tag("set_lfb_rc"); log_hex16(rc); log_nl();

    /* Write/readback across the VRAM via unreal-mode linear access. */
    unreal_setup();
    for (i = 0; i < PROBE_OFF_N; i++) {
        unsigned long want = 0xA5000000UL | (probe_off[i] & 0x00FFFFFFUL);
        int ok;
        g_lfb_phys = lfb_base + probe_off[i];
        g_lfb_wval = want;
        lfb_poke32();
        g_lfb_rval = 0;
        lfb_peek32();
        ok = (g_lfb_rval == want);
        all_ok = all_ok && ok;
        tag("off"); log_hex32(probe_off[i]);
        log_str(" gpa="); log_hex32(g_lfb_phys);
        log_str(" wrote="); log_hex32(want);
        log_str(" got="); log_hex32(g_lfb_rval);
        log_str(" "); log_pass(ok); log_nl();
    }

    tag("result"); log_pass(all_ok); log_nl();

    /* Leave screen in a known text state. */
    int10_set_legacy_mode(0x03);
    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
