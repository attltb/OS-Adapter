#ifndef GUEST_SMM_H
#define GUEST_SMM_H

#include <efi.h>

/*
 * SMM (System Management Mode) emulation.
 *
 * Implements SMI# entry (triggered by PIIX3 APM port 0xB2) and RSM exit.
 * Reuses the existing VM execution loop — no separate SMM loop.
 *
 * Memory model mirrors real hardware:
 *   - 0xA0000-0xBFFFF normally maps to VGA VRAM (via EPT/NPT remap)
 *   - During SMM, the same range maps to main DRAM (the "hidden" SMRAM)
 *   - SMRAM content lives at guest_mem_base + 0xA0000 (always present)
 *
 * References:
 *   Intel 82441FX PMC datasheet, Section 3.2.22 (SMRAM register)
 *   Intel SDM Vol.3, Chapter 34 (System Management Mode)
 *   Bochs: cpu/smm.cc, cpu/smm.h
 *   SeaBIOS: src/fw/smm.c
 */

/* ================================================================== */
/* SMRAM geometry                                                      */
/* ================================================================== */

#define SMRAM_BASE          0xA0000
#define SMRAM_SIZE          (128U * 1024)   /* 128KB: 0xA0000-0xBFFFF */
#define SMRAM_PAGES         (SMRAM_SIZE / 4096)

/* Default SMBASE — Intel hardware reset value.
 * SeaBIOS expects this: its first SMI is a SMBASE relocator stub that
 * runs at 0x38000 (= 0x30000 + 0x8000) and rewrites the saved SMBASE
 * field to BUILD_SMM_ADDR (0xa0000) before issuing RSM.  After that,
 * subsequent SMIs land at 0xa8000 where the real handler lives.
 * (third_party/seabios/src/config.h: BUILD_SMM_INIT_ADDR = 0x30000)
 */
#define SMM_DEFAULT_SMBASE  0x30000

/* SMM entry point offset from SMBASE */
#define SMM_ENTRY_OFFSET    0x8000

/* ================================================================== */
/* i440FX SMRAM register (0x72) bit definitions                        */
/* ================================================================== */

#define SMRAM_D_OPEN        (1U << 6)   /* SMRAM open outside SMM */
#define SMRAM_D_CLS         (1U << 5)   /* SMRAM accessible in SMM only */
#define SMRAM_D_LCK         (1U << 4)   /* Lock (sticky until reset) */
#define SMRAM_G_SMRAME      (1U << 3)   /* Global SMRAM enable */

/* ================================================================== */
/* Save state area offsets (Intel P6 32-bit layout)                    */
/*                                                                     */
/* All offsets are relative to SMBASE (i.e., SMBASE + offset).         */
/* Each field is a DWORD (4 bytes).                                    */
/* Reference: Bochs cpu/smm.cc (non-x86_64 smram_map)                 */
/* ================================================================== */

/* SMBASE and revision */
#define SMM_OFF_SMBASE          0xFEF8
#define SMM_OFF_REVISION        0xFEFC

/* GPRs */
#define SMM_OFF_EAX             0xFFD0
#define SMM_OFF_ECX             0xFFD4
#define SMM_OFF_EDX             0xFFD8
#define SMM_OFF_EBX             0xFFDC
#define SMM_OFF_ESP             0xFFE0
#define SMM_OFF_EBP             0xFFE4
#define SMM_OFF_ESI             0xFFE8
#define SMM_OFF_EDI             0xFFEC

/* EIP, EFLAGS */
#define SMM_OFF_EIP             0xFFF0
#define SMM_OFF_EFLAGS          0xFFF4

/* Control / debug registers */
#define SMM_OFF_CR0             0xFFFC
#define SMM_OFF_CR3             0xFFF8
#define SMM_OFF_CR4             0xFF14
#define SMM_OFF_DR6             0xFFCC
#define SMM_OFF_DR7             0xFFC8

/* Segment selectors (DWORD each, upper 16 bits ignored) */
#define SMM_OFF_ES_SEL          0xFFA8
#define SMM_OFF_CS_SEL          0xFFAC
#define SMM_OFF_SS_SEL          0xFFB0
#define SMM_OFF_DS_SEL          0xFFB4
#define SMM_OFF_FS_SEL          0xFFB8
#define SMM_OFF_GS_SEL          0xFFBC
#define SMM_OFF_TR_SEL          0xFFC4
#define SMM_OFF_LDTR_SEL        0xFFC0

/* Segment bases (DWORD each) */
#define SMM_OFF_ES_BASE         0xFF8C
#define SMM_OFF_CS_BASE         0xFF98
#define SMM_OFF_SS_BASE         0xFFA4
#define SMM_OFF_DS_BASE         0xFF34
#define SMM_OFF_FS_BASE         0xFF40
#define SMM_OFF_GS_BASE         0xFF4C

/* Segment limits (DWORD each) */
#define SMM_OFF_ES_LIMIT        0xFF88
#define SMM_OFF_CS_LIMIT        0xFF94
#define SMM_OFF_SS_LIMIT        0xFFA0
#define SMM_OFF_DS_LIMIT        0xFF30
#define SMM_OFF_FS_LIMIT        0xFF3C
#define SMM_OFF_GS_LIMIT        0xFF48

/* Segment access rights (DWORD each) */
#define SMM_OFF_ES_AR           0xFF84
#define SMM_OFF_CS_AR           0xFF90
#define SMM_OFF_SS_AR           0xFF9C
#define SMM_OFF_DS_AR           0xFF2C
#define SMM_OFF_FS_AR           0xFF38
#define SMM_OFF_GS_AR           0xFF44

/* Descriptor table registers */
#define SMM_OFF_GDTR_BASE       0xFF74
#define SMM_OFF_GDTR_LIMIT      0xFF70
#define SMM_OFF_IDTR_BASE       0xFF58
#define SMM_OFF_IDTR_LIMIT      0xFF54
#define SMM_OFF_TR_BASE         0xFF64
#define SMM_OFF_TR_LIMIT        0xFF60
#define SMM_OFF_TR_AR           0xFF5C
#define SMM_OFF_LDTR_BASE       0xFF80
#define SMM_OFF_LDTR_LIMIT      0xFF7C
#define SMM_OFF_LDTR_AR         0xFF78

/* SMM revision ID: bit 17 set = SMBASE relocation supported */
#define SMM_REVISION_ID         0x00020000

/* ================================================================== */
/* API                                                                 */
/* ================================================================== */

/* Initialize SMM subsystem.  Must be called after VGA VRAM remap. */
void smm_init(void);

/* Trigger SMI: save state, activate SMRAM overlay, jump to entry point.
 * Called from PIIX3 APM handler (port 0xB2 write). */
void smm_enter(void);
/* §smi-log (12-20 user) — the lines of every SMI: only with SMI_LOG=1 (one XP boot = 3100 SMIs = 12,500 lines). */
int  smi_log_on(void);

/* Handle RSM instruction: restore state, deactivate overlay.
 * Returns TRUE if in SMM (success), FALSE if not (caller injects #UD). */
BOOLEAN smm_rsm(void);

/* Query: is the CPU currently in SMM? */
BOOLEAN smm_is_active(void);

/* Query: is the SMRAM overlay currently active (0xA0000-0xBFFFF
 * mapped to DRAM SMRAM rather than VGA VRAM)?  Independent of
 * smm_is_active() — the BIOS opens the overlay (D_OPEN) for setup
 * outside SMM.  Used by VGA EPT management to avoid clobbering
 * the overlay's permissions on mode-register changes. */
BOOLEAN smm_overlay_active(void);

/* Update SMRAM overlay based on i440FX register 0x72 value.
 * Called from i440FX config write handler. */
void smm_update_overlay(UINT8 smram_reg);

#endif /* GUEST_SMM_H */
