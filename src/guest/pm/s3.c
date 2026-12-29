/*
 * pm/s3.c — ACPI S3 (Suspend-to-RAM) entry/exit, R-PM-3.2 stub.
 *
 * Entry path:
 *   piix4_acpi PM1_CNT SLP_TYP=1 + SUS_EN=1
 *     -> pm_s3_enter()
 *       1. Locate FACS in guest RAM (RSDP -> RSDT -> FADT -> FACS).
 *          DEBUG_MODE: fall back to a developer-injected fake FACS
 *          so the wake path can be exercised before track B publishes
 *          real ACPI tables via fw_cfg.
 *       2. Read FACS.FirmwareWakingVector.
 *       3. Queue VM_RESET_S3_WAKE.  The run loop's top calls pm_s3_reexec
 *          (§s3-carry below — RAM kept, devices at power-on, SeaBIOS resume).
 *          Only if the carry cannot be written: a CPU reset (vc_do_reset —
 *          RAM and devices kept) and pm_s3_resume_cpu points CS:IP at FWV
 *          (real-mode 16-bit jump; CS = FWV>>4, IP = FWV&0xF).
 *          ★§s3-wake (2026-12-07): it used to redirect CS:IP in place, from
 *          inside the OUT handler, leaving the CPU in whatever mode the OS
 *          slept from.  XP sleeps from protected mode + paging → it ran linear
 *          0x1000 in the kernel's address space → STOP 0xD1
 *          (0x1000, 0xFF, 0, 0) → reboot (seen on the Windows box runner, all
 *          engines).  Real S3 loses CPU power: the OS's waking vector is
 *          entered from a reset CPU in real mode (ACPI 1.0b §9.3.2).
 *          ★§s3-carry (same day, user A): the CPU-only wake left the devices
 *          awake — XP + Voodoo3 then STOP 0xEA (3dfxvs waiting on a CMDFIFO).
 *          Known gap: the vcpu ops have no EFER write, so EFER (LME · NXE)
 *          survives — irrelevant to 32-bit guests, a 64-bit guest's wake
 *          trampoline may care.
 *
 * The PM1_STS RSM/PWRBTN bits are set by the caller (piix4_acpi)
 * after pm_s3_enter returns, matching the surface the guest's _WAK
 * method expects on resume.
 *
 * NOT YET implemented: snapshot save/restore around the simulated
 * sleep (deferred — RAM is preserved on real S3 anyway), actual host
 * PM1a_CNT_BLK write (R-PM-3.4), wake-handler trampoline that hands
 * control back from a real host wake event (R-PM-3.5).
 */

#include "guest/pm/s3.h"
#include "guest/command.h"     /* mem_read*, mem_write* */
#include "driver/acpi_pm.h"    /* host_enter_s3 */
#include "tools/serial.h"
#include "tools/debug/config.h"  /* DEBUG_MODE */
#include "vm.h"                /* vcpu, vcpu_set_seg, vcpu_set_rip */
#include "guest/chipset/shadow.h"  /* §s3-carry */
#include "guest/pci/pci_emu.h"
#include "guest/pci/piix4_acpi.h"
#include "guest/cmos/cmos.h"
#include "guest/irq/vapic.h"   /* vapic_s3_* */
#include "driver/acpi_pm.h"    /* host_reset_warm */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* RSDP signature: "RSD PTR "  (8 bytes, two 32-bit halves). */
#define RSDP_SIG_LO  0x20445352U   /* "RSD " */
#define RSDP_SIG_HI  0x20525450U   /* "PTR " */

/* SDT signatures (little-endian 4 ASCII bytes). */
#define SIG_FADT     0x50434146U   /* "FACP" */
#define SIG_FACS     0x53434146U   /* "FACS" */

/* RSDP can be either:
 *   - in the first 1 KB of the EBDA (pointer at 0x040E << 4), or
 *   - in 0xE0000..0xFFFFF (the F-segment / high BIOS area).
 * ACPI 1.0b §5.2.5.1.  We scan both at 16-byte stride. */
#define RSDP_HI_SCAN_LO  0xE0000U
#define RSDP_HI_SCAN_HI  0xFFFF0U
#define EBDA_PTR_GPA     0x040EU   /* word: paragraph (segment) of EBDA */

/* FADT field offsets (ACPI 1.0). */
#define FADT_OFF_FIRMWARE_CTRL  36   /* 32-bit phys addr of FACS */

/* FACS field offsets. */
#define FACS_OFF_LENGTH         4    /* 32-bit FACS length */
#define FACS_OFF_FWV            12   /* 32-bit FirmwareWakingVector */

#if DEBUG_MODE >= 1
/* DEBUG-only fallback: when the real RSDP/RSDT/FADT walk turns up
 * nothing (track B hasn't published ACPI yet), pm_s3_enter pretends
 * the FACS lives at this GPA — populated by pm_s3_dev_inject_fake_facs. */
static UINT32 dev_facs_gpa;
#endif

static UINT32 scan_for_rsdp(UINT32 lo, UINT32 hi)
{
    for (UINT32 a = lo; a + 8 <= hi; a += 16) {
        if (mem_read32(a)     == RSDP_SIG_LO &&
            mem_read32(a + 4) == RSDP_SIG_HI)
            return a;
    }
    return 0;
}

static UINT32 find_rsdp(void)
{
    UINT16 ebda_seg = mem_read16(EBDA_PTR_GPA);
    if (ebda_seg) {
        UINT32 ebda = (UINT32)ebda_seg << 4;
        UINT32 r = scan_for_rsdp(ebda, ebda + 1024);
        if (r) return r;
    }
    return scan_for_rsdp(RSDP_HI_SCAN_LO, RSDP_HI_SCAN_HI);
}

static UINT32 find_fadt_via_rsdt(UINT32 rsdt)
{
    UINT32 length = mem_read32(rsdt + 4);
    if (length < 36) return 0;
    UINT32 end = rsdt + length;
    for (UINT32 e = rsdt + 36; e + 4 <= end; e += 4) {
        UINT32 tbl = mem_read32(e);
        if (mem_read32(tbl) == SIG_FADT) return tbl;
    }
    return 0;
}

static UINT32 find_facs(void)
{
    UINT32 rsdp = find_rsdp();
    if (!rsdp) return 0;

    UINT32 rsdt = mem_read32(rsdp + 16);
    if (!rsdt) return 0;

    UINT32 fadt = find_fadt_via_rsdt(rsdt);
    if (!fadt) return 0;

    UINT32 facs = mem_read32(fadt + FADT_OFF_FIRMWARE_CTRL);
    if (!facs) return 0;
    if (mem_read32(facs) != SIG_FACS) return 0;
    return facs;
}

static UINT32 g_s3_fwv;   /* §s3-wake — the vector the queued wake lands on */

/* Real-mode CS:IP redirect to a 32-bit linear address.
 *
 * Per ACPI 1.0b §5.2.7.1, the firmware resumes the OS by jumping to
 * FACS.FirmwareWakingVector with the CPU in real mode.  We pick the
 * canonical decomposition CS = (linear >> 4), IP = (linear & 0xF) so
 * CS<<4 + IP == linear; CS.base must be set to match selector<<4 since
 * vCPU segment shadow may already hold a stale base from the OUT path. */
static void redirect_vcpu_to_linear(UINT32 linear)
{
    vm_seg_t cs = vcpu_seg(vcpu, VM_SEG_CS);
    cs.selector = (UINT16)(linear >> 4);
    cs.base     = (UINT64)cs.selector << 4;
    /* limit / attrib are real-mode: vc_do_reset ran first (§s3-wake). */
    vcpu_set_seg(vcpu, VM_SEG_CS, cs);
    vcpu_set_rip(vcpu, linear & 0xF);
}

EFI_STATUS pm_s3_enter(void)
{
    serial_print("[S3] enter\n");

    UINT32 facs = find_facs();
#if DEBUG_MODE >= 1
    if (!facs && dev_facs_gpa) {
        facs = dev_facs_gpa;
        serial_printf("[S3] (dev) using injected FACS at %x\n",
                      (UINT64)facs);
    }
#endif

    if (!facs) {
        serial_print("[S3] FACS not found; stub return — guest resumes after OUT\n");
        return EFI_SUCCESS;
    }

    UINT32 fwv = mem_read32(facs + FACS_OFF_FWV);
    serial_printf("[S3] FACS at %x, FirmwareWakingVector=%x\n",
                  (UINT64)facs, (UINT64)fwv);

    /* Real host sleep — gated off in dev builds, see acpi_pm.c.  Order
     * matters: enter sleep BEFORE the vCPU FWV redirect so the guest
     * resumes its wake handler only after the host wakes back up. */
    host_enter_s3();

    if (!fwv) {
        serial_print("[S3] FWV is zero — guest did not arm a wake vector; "
                     "stub return\n");
        return EFI_SUCCESS;
    }

    if (fwv >= 0x100000U) {
        serial_printf("[S3] FWV %x outside 1 MB — protected-mode wake "
                      "(X_FWV) not yet implemented\n", (UINT64)fwv);
        return EFI_UNSUPPORTED;
    }

    g_s3_fwv = fwv;
    vm_request_reset(VM_RESET_S3_WAKE);   /* the loop top resets the CPU, then pm_s3_resume_cpu */
    return EFI_SUCCESS;
}

void pm_s3_resume_cpu(void)
{
    redirect_vcpu_to_linear(g_s3_fwv);
    serial_printf("[S3] wake — CPU reset, real mode CS=%x IP=%x (linear=%x)\n",
                  (UINT64)(g_s3_fwv >> 4), (UINT64)(g_s3_fwv & 0xF), (UINT64)g_s3_fwv);
}

/* ================================================================== */
/* §s3-carry — devices reset, RAM kept (2026-12-07 사용자 A)            */
/* ================================================================== */
/*
 * Real S3 cuts power to everything but DRAM: on the wake every device is at power-on, and the BIOS's resume path
 * (reset vector → CMOS 0x0F = 0xFE → restore the chipset → FACS waking vector) hands the CPU back to the OS, which
 * re-initialises its devices (86Box acpi.c: device_reset_all(DEVICE_PCI) · resetx86 · QEMU pc_machine_wakeup →
 * qemu_devices_reset).  Our «every device at power-on» is the chipset-reset path we already have: re-exec the VMM
 * (host/reset.c).  What must cross the re-exec is what real S3 keeps:
 *   · guest RAM (flat, 0xA0000-0xFFFFF excepted — that window is VGA · the shadow below) — non-zero pages only
 *   · the shadow RAM (shadow_s3_save — SeaBIOS's F-segment copy with HaveRunPost=1, its run-time variables
 *     (PiixPmBDF …), the option ROMs) with its PAM attributes: QEMU's i440FX does not reset PAM either (SeaBIOS
 *     fw/shadow.c qemu_reboot says so), which is what makes SeaBIOS's resume path reachable on a reset
 *   · the host bridge's chipset registers (0:0.0 40h-FFh: PAM · DRB · SMRAM …) — replayed through its write hook
 *   · every function's PCI header (BARs · bridge windows · IRQ line · command) — what the period BIOS's resume path
 *     restores from its saved table; SeaBIOS's resume path does not re-run PCI init, and XP does not re-write the
 *     display adapter's BARs
 *   · CMOS (battery — host/reset.c flushes it) with 0x0F = 0xFE, and PM1_STS WAK_STS (the resume well)
 * SeaBIOS's s3_resume then re-programs the PM function (pci_resume: PIIX4 PM · ICH2 LPC) and jumps to the vector.
 */
#define S3C_MAGIC 0x33415343u   /* "CSA3" */

BOOLEAN pm_s3_resuming(void)
{
    const char *e = getenv("OSA_S3_RESUME");
    return e && *e;
}

void pm_s3_reexec(void)
{
    char path[512];
    const char *td = getenv("TEMP");
    if (!td || !*td) td = getenv("TMPDIR");
    if (!td || !*td) td = "/tmp";
    snprintf(path, sizeof path, "%s/osa-s3-%d.bin", td, (int)getpid());
    FILE *f = fopen(path, "wb");
    if (!f) { serial_printf("[S3] carry: cannot write %a — CPU-only wake\n", path); return; }

    const UINT64 ram = (UINT64)g_guest_ram_mb << 20;
    const UINT32 hdr[3] = { S3C_MAGIC, 3, (UINT32)(ram >> 12) };
    BOOLEAN ok = fwrite(hdr, sizeof hdr, 1, f) == 1;
    UINT32 n = 0;
    static const UINT8 zero[EFI_PAGE_SIZE];
    for (UINT32 pg = 0; ok && pg < (UINT32)(ram >> 12); pg++) {
        if (pg >= 0xA0 && pg < 0x100) continue;
        const UINT8 *src = guest_mem_base + ((UINT64)pg << 12);
        if (!memcmp(src, zero, EFI_PAGE_SIZE)) continue;
        ok = fwrite(&pg, 4, 1, f) == 1 && fwrite(src, EFI_PAGE_SIZE, 1, f) == 1;
        n++;
    }
    const UINT32 end = 0xFFFFFFFFu;
    ok = ok && fwrite(&end, 4, 1, f) == 1 && shadow_s3_save(f) == 0;
    pci_device_t *hb = pci_find_device(0, 0, 0);
    UINT8 hbc[PCI_CONFIG_SIZE];
    memset(hbc, 0, sizeof hbc);
    if (hb) memcpy(hbc, hb->config, sizeof hbc);
    ok = ok && fputc(hb ? 1 : 0, f) != EOF && fwrite(hbc, sizeof hbc, 1, f) == 1;
    {   /* every function's config — the resume path replays the BIOS-assigned header (below) */
        const UINT32 ph[2] = { pci_inventory_hash(), (UINT32)pci_device_total() };
        ok = ok && fwrite(ph, sizeof ph, 1, f) == 1;
        for (UINTN i = 0; ok && i < pci_device_total(); i++)
            ok = fwrite(pci_device_at(i)->config, PCI_CONFIG_SIZE, 1, f) == 1;
    }
    ok = ok && vapic_s3_save(f) == 0;
    {   const UINT16 en = piix4_acpi_pm1_en();   /* PM1_EN's resume-well bits (piix4_acpi_s3_woke) */
        ok = ok && fwrite(&en, sizeof en, 1, f) == 1; }   /* format 3 — XP's HAL keeps its patched TPR accesses (IRQL) in the vapic record */
    ok = (fclose(f) == 0) && ok;
    if (!ok) { remove(path); serial_printf("[S3] carry: write failed — CPU-only wake\n"); return; }

    serial_printf("[S3] carry: %u pages (%lu MB) + shadow + host bridge → %a · re-exec (devices at power-on)\n",
                  (UINT64)n, (UINT64)n >> 8, path);
    setenv("OSA_S3_RESUME", path, 1);
    {   /* S3_WAKE_CPU=JIT_ONLY|HV_ONLY|HYBRID (diagnosis) — the woken image runs on that engine: which phase's engine breaks */
        const char *w = getenv("S3_WAKE_CPU");
        if (w && *w) { serial_printf("[S3] wake image engine: CPU=%a (S3_WAKE_CPU)\n", w); setenv("CPU", w, 1); }
    }
    {   /* JIT_RECORD — the woken image records to its own file (the pre-sleep record stays whole) */
        const char *r = getenv("JIT_RECORD");
        if (r && *r) {
            char nr[600]; snprintf(nr, sizeof nr, "%s.wake", r);
            serial_printf("[S3] wake image records to %a\n", nr);
            setenv("JIT_RECORD", nr, 1);
        }
    }
    host_reset_warm();   /* does not return */
}

BOOLEAN pm_s3_resume_load(void)
{
    if (!pm_s3_resuming()) return FALSE;
    char path[512];
    snprintf(path, sizeof path, "%s", getenv("OSA_S3_RESUME"));
    FILE *f = fopen(path, "rb");
    BOOLEAN ok = f != NULL;
    UINT32 hdr[3] = {0}, n = 0;
    const UINT32 pages = (UINT32)(((UINT64)g_guest_ram_mb << 20) >> 12);
    ok = ok && fread(hdr, sizeof hdr, 1, f) == 1 && hdr[0] == S3C_MAGIC && hdr[1] == 3 && hdr[2] == pages;
    while (ok) {
        UINT32 pg;
        if (fread(&pg, 4, 1, f) != 1) { ok = FALSE; break; }
        if (pg == 0xFFFFFFFFu) break;
        if (pg >= pages || (pg >= 0xA0 && pg < 0x100)) { ok = FALSE; break; }
        ok = fread(guest_mem_base + ((UINT64)pg << 12), EFI_PAGE_SIZE, 1, f) == 1;
        n++;
    }
    ok = ok && shadow_s3_load(f) == 0;
    int has_hb = ok ? fgetc(f) : EOF;
    UINT8 hbc[PCI_CONFIG_SIZE];
    ok = ok && has_hb != EOF && fread(hbc, sizeof hbc, 1, f) == 1;
    UINT32 ph[2] = {0};
    UINT8 (*pcfg)[PCI_CONFIG_SIZE] = NULL;
    ok = ok && fread(ph, sizeof ph, 1, f) == 1 && ph[0] == pci_inventory_hash() && ph[1] == pci_device_total();
    if (ok) {
        pcfg = malloc((size_t)ph[1] * PCI_CONFIG_SIZE);
        ok = pcfg && fread(pcfg, PCI_CONFIG_SIZE, ph[1], f) == ph[1];
    }
    /* §s3-carry — the vapic (after the shadow: its forced range maps over the PAM state just applied).  Without it the
     * woken image left the TPR record (CB000-CE000) at PAM write-discard: XP's patched HAL wrote IRQL there and read
     * back the stale value → STOP 0xE1 (PopPolicyWorkerThread returned at IRQL 2 · p4/xp-hd 12-07). */
    ok = ok && vapic_s3_load(f) == 0;
    UINT16 pm1_en = 0;
    ok = ok && fread(&pm1_en, sizeof pm1_en, 1, f) == 1;
    if (f) fclose(f);
    if (getenv("JIT_RECORD") && *getenv("JIT_RECORD")) serial_printf("[S3] carry kept for a replay of this wake: %a\n", path);
    else remove(path);
    unsetenv("OSA_S3_RESUME");   /* the next reset is an ordinary one */
    if (!ok) {
        /* RAM is half-written: what follows is a cold boot of a machine whose OS believes it is asleep — say so. */
        serial_printf("[S3] carry: %a unreadable (hdr %x · %u pages · RAM %u pages) — cold boot\n",
                      path, (UINT64)hdr[0], (UINT64)n, (UINT64)pages);
        return FALSE;
    }
    pci_device_t *hb = pci_find_device(0, 0, 0);
    if (hb && has_hb == 1)
        for (UINT32 r = 0x40; r < PCI_CONFIG_SIZE; r++) {
            const UINT8 old = hb->config[r], w = hb->writable[r];
            const UINT8 nv = (UINT8)((old & ~w) | (hbc[r] & w));
            if (nv == old) continue;
            hb->config[r] = nv;
            if (hb->write_cb) hb->write_cb(hb, (UINT8)r, old, nv);
        }
    /* The PCI header the BIOS assigned (BARs · ROM BAR · bus numbers and windows of a bridge · IRQ line · latency),
     * command last — what a period BIOS's resume path restores from its saved table before the OS runs (real S3 loses
     * it; XP does not re-write the display adapter's BARs: measured — the woken Voodoo3 sat at power-on BARs, nothing
     * on screen).  Bus-0 functions first (bridges before what is behind them).  Device-specific registers (40h-FFh)
     * stay at power-on: those are the device's state, the OS re-initialises them (the ICH2 LPC's: SeaBIOS pci_resume). */
    for (int pass = 0; pcfg && pass < 2; pass++)
        for (UINTN i = 0; i < ph[1]; i++) {
            pci_device_t *d = (pci_device_t *)pci_device_at(i);
            if (!d || (d->parent != NULL) != (pass == 1) || d == hb) continue;
            for (UINT32 o = 0x0C; o < 0x40; o += 4) {
                UINT32 v;
                memcpy(&v, &pcfg[i][o], 4);
                pci_cfg_replay(d, (UINT8)o, v, 4);
            }
            UINT16 cmd;
            memcpy(&cmd, &pcfg[i][0x04], 2);
            pci_cfg_replay(d, 0x04, cmd, 2);
        }
    free(pcfg);
    UINT8 cm[128];
    memcpy(cm, cmos_get_ram(), sizeof cm);
    cm[0x0F] = 0xFE;   /* SeaBIOS handle_resume: 0xFE = S3 resume */
    cmos_set_ram(cm);
    piix4_acpi_s3_woke(pm1_en);
    serial_printf("[S3] carry: %u pages + shadow + host bridge back · CMOS 0F=FE · WAK_STS — SeaBIOS resume path\n",
                  (UINT64)n);
    return TRUE;
}

#if DEBUG_MODE >= 1
/* ================================================================== */
/* Development helpers — DEBUG_MODE only                                */
/* ================================================================== */

void pm_s3_dev_inject_fake_facs(UINT32 facs_gpa, UINT32 fwv_gpa)
{
    /* FACS minimal layout (ACPI 1.0b §5.2.6):
     *   0..3   signature "FACS"
     *   4..7   length (>=64 per spec; we write 64)
     *   8..11  hardware signature (0 OK)
     *   12..15 FirmwareWakingVector
     *   16..19 Global Lock
     *   20..23 flags
     *   24..63 reserved
     * The walker only reads signature and FWV, but the guest OS will
     * inspect length and reserved region during a real wake; making it
     * a valid 64-byte block keeps the surface honest. */
    mem_write32(facs_gpa + 0,  SIG_FACS);
    mem_write32(facs_gpa + 4,  64);
    mem_write32(facs_gpa + 8,  0);
    mem_write32(facs_gpa + 12, fwv_gpa);
    for (UINT32 off = 16; off < 64; off += 4)
        mem_write32(facs_gpa + off, 0);

    dev_facs_gpa = facs_gpa;
    serial_printf("[S3] (dev) fake FACS planted at %x, FWV=%x\n",
                  (UINT64)facs_gpa, (UINT64)fwv_gpa);
}

void pm_s3_dev_install_hlt_payload(UINT32 fwv_gpa)
{
    /* Bytes:
     *   F4         hlt
     *   EB FE      jmp $-2  (tight loop in case the guest somehow
     *                        wakes from HLT via a stray IRQ) */
    mem_write8(fwv_gpa + 0, 0xF4);
    mem_write8(fwv_gpa + 1, 0xEB);
    mem_write8(fwv_gpa + 2, 0xFE);
    serial_printf("[S3] (dev) HLT payload installed at %x\n",
                  (UINT64)fwv_gpa);
}
#endif /* DEBUG_MODE >= 1 */
