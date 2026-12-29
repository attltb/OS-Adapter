#ifndef GUEST_PM_S3_H
#define GUEST_PM_S3_H

#include <efi.h>

/*
 * pm/s3 — Suspend-to-RAM (ACPI S3) entry/exit orchestration.
 *
 * R-PM-3 sub-round 1 (current): stub.  No actual host sleep.  Captures
 * guest's PM1_CNT SLP_TYP=1 + SLP_EN write, walks the guest ACPI
 * tables to locate FACS.FirmwareWakingVector, and (when implemented)
 * redirects the resumed vCPU to that vector so the guest OS's wake
 * handler runs.  RSM_STS is set on the guest PM1_STS surface as the
 * wake-cause indicator.
 *
 * Future sub-rounds layer on actual host S3 (write SLP_TYP=3 to host
 * PM1a_CNT_BLK + FACS waking vector pointing back into our resume
 * trampoline) and re-init of host devices that don't survive S3
 * (xHCI / NIC / etc.).
 */

/* Called from the guest PIIX4 ACPI handler when it sees
 * PM1_CNT SLP_TYP=1 + SUS_EN=1.  Walks RSDP -> RSDT -> FADT -> FACS
 * in guest RAM, reads FirmwareWakingVector, redirects the vCPU's
 * CS:IP to land on FWV (real-mode jump), and sets the wake-cause
 * bit on the PM1 status surface.  Returns EFI_SUCCESS on the stub
 * path even when the walk fails — guest just resumes after the OUT. */
EFI_STATUS pm_s3_enter(void);
/* §s3-wake — 루프 맨 위가 VM_RESET_S3_WAKE 를 받아 CPU 를 리셋한 «뒤» 부른다: CS:IP = 깨움 벡터 (실모드) */
void pm_s3_resume_cpu(void);

/* §s3-carry (2026-12-07 사용자 A) — the wake as on real HW · 86Box · QEMU: devices reset, RAM kept, firmware resume.
 * pm_s3_reexec (run-loop top): writes guest RAM + shadow + host-bridge config to a file and re-execs the VMM (a fresh
 * image = every device at power-on).  Returns only if the carry could not be written (the caller falls back to the
 * CPU-only wake).  pm_s3_resume_load (vmm_main, new image, before the guest runs): puts them back, CMOS 0x0F = 0xFE
 * (SeaBIOS handle_resume → s3_resume → FACS waking vector), PM1_STS WAK_STS.  TRUE = this boot is an S3 wake.
 * pm_s3_resuming: OSA_S3_RESUME is set (the POST screen is not drawn). */
void    pm_s3_reexec(void);
BOOLEAN pm_s3_resume_load(void);
BOOLEAN pm_s3_resuming(void);

/* ---- Development helpers (DEBUG_MODE only) ---------------------------
 * Until track B publishes real ACPI tables via fw_cfg, the table walk
 * inside pm_s3_enter has nothing to find.  These helpers stage a fake
 * FACS in guest RAM at a chosen GPA so the wake-vector redirect path
 * can be exercised end-to-end through Ctrl+Alt+F8.  Production code
 * never calls them — they're only invoked from input_router under
 * #if DEBUG_MODE >= 1.                                                  */

/* Write a minimal "FACS" structure (signature + length + the supplied
 * FirmwareWakingVector) at facs_gpa in guest RAM, and remember
 * facs_gpa as a DEBUG-mode fallback for find_facs() so the next
 * pm_s3_enter() finds it without walking RSDP/RSDT/FADT. */
void pm_s3_dev_inject_fake_facs(UINT32 facs_gpa, UINT32 fwv_gpa);

/* Place a tiny payload at fwv_gpa: a single HLT (0xF4) followed by an
 * infinite "jmp $" loop so a successful jump to FWV halts the guest
 * deterministically and leaves it in a recognisable state for the
 * test observer (regs frozen on HLT, RIP near fwv_gpa). */
void pm_s3_dev_install_hlt_payload(UINT32 fwv_gpa);

#endif /* GUEST_PM_S3_H */
