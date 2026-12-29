#ifndef VMM_H
#define VMM_H

#include "vm.h"

/*
 * vmm.h — Linux VMM entry boot seams (DESIGN-LINUX-KVM-PIVOT §5.3).
 *
 * src/vmm_main.c is pure boot orchestration; the two guest-specific steps stay
 * behind weak hooks so the product (SeaBIOS) and the dev-box (a demo guest /
 * SeaBIOS bring-up harness) supply them.  They split into two phases because
 * firmware placement needs the vCPU to already exist (bios_init remaps the ROM
 * via vm_remap_page → vcpu->ops), while the initial register/segment state must
 * be known to create the vCPU:
 *
 *   vmm_guest_entry()  — return the initial CS:IP / CS base the vCPU starts at.
 *                        Product: the architectural reset vector F000:FFF0
 *                        (CS base 0xF0000), where bios_init maps SeaBIOS.
 *   vmm_load_guest()   — place the guest firmware/image now that the vCPU (and
 *                        thus vcpu->ops for remap) exists.  Product: bios_init()
 *                        copies + maps the SeaBIOS ROM.
 *
 * Plus the §5.4 host-event source registration:
 *   vmm_register_host_sources() — register host event fds (PIT timerfd, …).
 *
 * And the §5.4 storage attach, split into two phases for the Y boot flow
 * (DESIGN §2.1 — the POST screen must read display settings + the logo off the
 * meta partition before it draws, so the host disk must be up first):
 *   vmm_attach_storage_host()  — register the host block device(s) + build the
 *                        primary virtual drive (the meta partition lives on it).
 *                        Runs EARLY, before the entry mounts meta / draws POST.
 *   vmm_attach_storage_guest() — build the guest disk topology + wire it to the
 *                        guest ATA controller so SeaBIOS finds a boot device.
 *                        Runs after guest_machine_init (the controller exists)
 *                        and before the guest runs (CMOS geometry).
 *   Product: from config; dev-box: a loop device / image path.  No-op default =
 *   no disk (SeaBIOS = "No bootable device").
 */
typedef struct {
    UINT16 cs_sel;    /* initial CS selector */
    UINT64 cs_base;   /* initial CS base (real-mode segment << 4, or reset base) */
    UINT64 ip;        /* initial IP */
} vmm_entry_t;

vmm_entry_t vmm_guest_entry(void);
void        vmm_load_guest(void *ram, UINTN size);
void        vmm_register_host_sources(void);
/* SELFTEST 로 걸린 테스트 중 게스트 시작 전 Setup 에서 출발해야 하는 것이 있나 —
 * 있으면 FORCE_SETUP 없이도 Setup 에 들어간다.  vmm_register_host_sources 뒤에 유효. */
BOOLEAN     vmm_selftest_needs_setup(void);
/* SELFTEST=… 에 <name> 이 걸렸나.  처음 묻는 순간 파싱하므로 부팅 순서와 무관하다
 * (fs 는 볼륨 열거 — vmm_register_host_sources 보다 앞 — 에서 묻는다). */
BOOLEAN     vmm_selftest_wanted(const char *name);
void        vmm_attach_storage_host(void);
void        vmm_attach_storage_guest(void);

#endif /* VMM_H */
