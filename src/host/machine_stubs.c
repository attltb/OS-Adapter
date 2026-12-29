/*
 * machine_stubs.c — link stubs for the few symbols that have no backend on
 * the Linux/KVM build.
 *
 * src/vmm_main.c calls the real guest_machine_init() (guest/machine.c), and
 * every device model and host backend links REAL; the notes below record
 * where each one lives.  What this file still supplies is benign stubs for
 * symbols the REAL code references but that have no Linux backend: the WAV
 * capture ring, the host-PIT passthrough, a minimal S4, the DR-based
 * breakpoint infra, and the test-snapshot oracle.
 * Same hand-declared-signature style as vmm_test.c (no device headers pulled);
 * the linker resolves by name, so ABI-compatible signatures suffice.
 */
#include "vm.h"
#include "cpu.h"   /* cpu_vendor — host CPU vendor for the jit.c port */

/* The guest-memory model globals (guest_mem_base / guest_pages[] / perms +
 * g_guest_*) are owned by the real host/kvm_mem.c backend. */

/* ===================================================================== */
/* (1) device-model init — all REAL                                       */
/* ===================================================================== */
/* cmos.c now links REAL (B-meta): cmos_init seeds the virtual RTC from the Linux
 * wall clock (dev-box host_rtc_read) and derives SeaBIOS's RamSize (CMOS 0x34/
 * 0x35) from g_guest_ram_mb, so the configured guest RAM reaches the guest. */
/* ata_dev_init/ata_dev_ioport_init now linked REAL (guest/disk/ata.c). */
/* fdc_dev_init / fdc_dev_ioport_init / fdc_dev_attach now link REAL (guest/disk/
 * fdc.c — the 82077 floppy controller; media via image_disk.c). */
/* i440fx_init is now linked REAL (host/kvm_mem.c backs guest_pages[] + pmm). */
/* vga_device_pci_init / vga_device_init linked REAL (guest/vga/) — map the
 * 0xA0000 VRAM window + register the SeaVGABIOS option ROM, drive vga_render
 * into guest_surface.  The VGA+SMM 0xA0000 overlap is handled by the AS1 SMRAM
 * mapping in kvm.c (kvm_emit_slot). */
/* ne2k_pci_init / ne2k_init / ne2k_apply_setup_cfg now link REAL (net increment
 * 1): the guest NE2000/RTL8029 PCI NIC model (guest/net/ne2k.c).  Its host-net
 * seam (host/net.h) is satisfied by net_stub.o = "no host NIC" until the SLIRP
 * user-mode backend lands (increment 2). */
/* sb16_init now links REAL (audio SB16 backend): sb16.c (DSP+mixer+DMA) + opl3.c
 * (OPL3 FM front end) + nuked_opl3.c (the Nuked OPL3 synth core) register as
 * guest sound sources on audio.c's mixer, which drives the host via host_audio_* →
 * ALSA (alsa_audio.c).  Gated by setup_cfg sb16_enabled / adlib_enabled. */
/* fw_cfg_init is now linked REAL (SeaBIOS reads fw_cfg at POST). */
/* setup_cfg_get now links REAL from src/fs/setup_cfg.c (B-meta) — reads
 * /SETUP.INI off the meta partition; returns NULL until setup_cfg_init(). */

/* ===================================================================== */
/* (2) host-I/O backend touchpoints referenced by the REAL device set      */
/* ===================================================================== */

/* disk_read_sectors/disk_write_sectors/disk_media_*_cd_live now linked REAL
 * (guest/disk/disk.c), as is the PIIX3 IDE bus-master DMA <-> ATA backend
 * (ata_dma_complete / ata_dma_get_request in guest/disk/ata.c). */

/* audio capture ring (DEBUG_MODE WAV dump) stays stubbed; the HDA host output
 * backend (host_audio_*) is now REAL over ALSA in host/alsa.c (§5.1 hda → ALSA). */
void audio_capture_init(void) {}
void audio_capture_push(const void *samples, UINT32 frames) { (void)samples; (void)frames; }
EFI_STATUS audio_capture_dump_wav(void) { return EFI_SUCCESS; }

/* host PIT passthrough — pcspk HOST_PIT backend (unused at AUDIO_MIXER default) */
UINT8 pit_inb(UINT16 port) { (void)port; return 0xFF; }
void pit_outb(UINT16 port, UINT8 val) { (void)port; (void)val; }

/* timer_register_* / timer_unregister now linked REAL (tools/timer.c +
 * timer_timerfd.c backend): PIT/RTC/i8042/ACPI register on the timerfd-driven
 * wheel, audio's host tick runs on a worker thread (DESIGN §2.4). */

/* input: kbd_dev.c / mouse_dev.c now linked REAL (host input abstraction =
 * §5.1 TRANSFORM); the SDL input source feeds them and input_router_set_guest_
 * drains is bridged in sdl_input.c (input_router itself deferred — see there). */

/* topology_get now linked REAL (fs/topology.c). */

/* tsc_pause_begin/end now linked REAL (tools/tsc.c). */

/* vga_mem_ept_update linked REAL (guest/vga/vga_mem.c). */

/* ept_kind_register + snapshot_*_pages_rle now link REAL from tools/snapshot.c
 * (the snapshot engine: EPT-kind registry for cross-boot rebind + the guest-RAM
 * zero-page RLE).  i440fx's PAM DRAM tagging now reaches the real registry. */

/* metadata-partition file I/O (cmos/snapshot read/write at run time) */
/* meta_read / meta_write now link REAL from src/fs/meta.c (B-meta). */

/* acpi_build now links REAL from src/guest/acpi/acpi_build.c: it publishes
 * RSDP/RSDT/FADT/FACS/MADT/DSDT + the romfile-loader script through fw_cfg, the
 * same surface QEMU exposes to SeaBIOS. */
/* boot_cfg now links REAL from src/fs/boot_cfg.c (UI-campaign incr 2): ui_setup
 * reads/writes /BOOT.INI through it.  Returns defaults until boot_cfg_init(). */
/* disk_find now linked REAL (guest/disk/disk.c). */

/* reset / power (tools/snapshot.h backends) */
/* vm_request_reset now links REAL from guest/vm_reset.c (SOFT reset latch). */
/* host_power_off now links REAL from src/host/reset.c (guest soft-off / PWRBTN). */
/* pm_s3_enter now links REAL from guest/pm/s3.c (ACPI S3 suspend-to-RAM:
 * FACS waking-vector redirect + host_enter_s3 kernel suspend, gated). */

/* pm_s4_enter (pivot, minimal S4 — user decision): S4 is NOT a host snapshot.
 * Real hardware S4 just powers off; the GUEST OS saved its RAM to its own
 * hiberfil first and resumes itself ("Windows is resuming…") on the next normal
 * boot via its bootloader — so we do the faithful minimal thing and map SLP_TYP=S4
 * straight to power-off (like S5).  The bare-metal snapshot-based pm_s4_enter
 * (guest/pm/s4.c) is intentionally NOT linked on the pivot. */
void host_power_off(void);
EFI_STATUS pm_s4_enter(void) { host_power_off(); return EFI_SUCCESS; }

/* AP bring-up */

/* ===================================================================== */
/* jit.c links REAL.  Its dependencies that have no Linux backend are     */
/* stubbed here.                                                          */
/* ===================================================================== */

/* CPU vendor — jit uses it for vendor-specific x87 FIP encoding.  On the
 * pivot the relevant CPU is the host (KVM runs the guest on it), so report the
 * host vendor via the cpu.h CPUID inline. */
int vm_get_vendor(void) { return cpu_vendor(); }

/* Debug/verification infra (breakpoint.c DR-based + codepatch_bp.c) — DR/VMCS
 * coupled, not ported to the Linux/KVM build, so stubbed. */
void    bp_set(UINT64 gpa, unsigned type, const char *name) { (void)gpa; (void)type; (void)name; }
void    bp_clear(UINT64 gpa) { (void)gpa; }
BOOLEAN cpbp_arm(vcpu_t *v, UINT32 lin, const char *name) { (void)v; (void)lin; (void)name; return FALSE; }
void    cpbp_disarm_all(vcpu_t *v) { (void)v; }
void    cpbp_set_stop_on_hit(BOOLEAN stop) { (void)stop; }

/* test-snapshot oracle (DEBUG-only device registration) */
void test_snapshot_register_device(const char *name, void *fn) { (void)name; (void)fn; }
void test_snapshot_dump(void) {}

/* serial sinks (serial_print, serial_putc_src, ...) live in the harness
 * (vmm_test.c) so it can route the SeaBIOS debugcon trace to stdout and watch
 * for the banner. */
