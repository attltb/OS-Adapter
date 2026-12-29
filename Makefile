CC		= gcc

BUILDDIR	= build

# The Linux+KVM userspace VMM (the pivot) — the sole emulator build since the
# bare-metal EFI app was retired; `make new` launches it (dev-box mode).
# Rules live in vmm.mk, included below once $(BUILDDIR) is defined.
KVM_VMM		= $(BUILDDIR)/kvm-vmm
KVM_VMM_DRM	= $(BUILDDIR)/kvm-vmm-drm

# `make help` — the targets whose line ends in `## <group>: <what it does>`, in the order of the groups here.
.DEFAULT_GOAL := pivot
.PHONY: help
help:
	@for g in "build:Build" "run:Run a machine" "compare:Compare with another emulator" "check:Check" "ship:Make something to install" "setup:This computer"; do \
	  echo; echo "$${g#*:}"; \
	  sed -n "s/^\([a-z0-9-]*\):.*## $${g%%:*}: \(.*\)/\1\t\2/p" Makefile | while IFS="$$(printf '\t')" read -r n d; do printf '  make %-17s %s\n' "$$n" "$$d"; done; done
	@echo; echo "Default CONFIG = $(CONFIG).  Without a window, for scripts: tools/prun.sh.  All tools: tools/INDEX.md"

# ================================================================== #
# Experiment config (shared across make new / make new-dos / qrun.sh) #
# ================================================================== #
#
# See experiments/README.md for schema.  Override with CONFIG=...:
#   make new-dos                                   (default.ini)
#   make new-dos CONFIG=experiments/udvd2.ini      (ad-hoc variant)
#
# Convenience wrappers (new-dev, new-dos-dev) pin CONFIG internally.
CONFIG		?= experiments/ini/freedos/default.ini
CFG_GET		= $(shell tools/config.py get $(CONFIG) $(1))


# SeaBIOS — the guest's system BIOS (POST · INT 10h-1Ah) as a 256KB ROM image, built
# out-of-tree under third_party/seabios and embedded into the VMM as a C array.
SEABIOS_DIR	= third_party/seabios
SEABIOS_BIN	= $(SEABIOS_DIR)/out/bios.bin
SEABIOS_INC	= $(BUILDDIR)/seabios.inc
# The 486 Class product board's SeaBIOS (machine = 486vlb, no PCI): the same tree with
# CONFIG_MALLOC_UPPERMEMORY off, so its run-time data lives in low memory instead of
# E8800-EFFFF — the SiS 471 has one write-protect bit for the whole shadow window, and
# EMM386 needs the ROMs read-only (docs/device/DESIGN-486-CLASS.md §4).
SEABIOS_ISA_CFG	= $(SEABIOS_DIR)/.config-isa
SEABIOS_ISA_BIN	= $(SEABIOS_DIR)/out-isa/bios.bin
SEABIOS_ISA_INC	= $(BUILDDIR)/seabiosisa.inc

# SeaVGABIOS — built from the same SeaBIOS source tree but with a
# VGABIOS-specific config.  Gets padded to the next power of two (64KB)
# so it fits a single PCI expansion ROM BAR, then embedded the same way
# as the main BIOS.  Our VGA device (0:2.0, vendor 0x1234 device 0x1111)
# registers the padded blob via pci_register_option_rom().
SEAVGABIOS_CFG		= $(SEABIOS_DIR)/.config-vga
SEAVGABIOS_BIN		= $(SEABIOS_DIR)/out-vga/vgabios.bin
SEAVGABIOS_PADDED	= $(BUILDDIR)/vgabios-64k.bin
SEAVGABIOS_INC		= $(BUILDDIR)/seavgabios.inc
SEAVGABIOS_SIZE		= 65536

# S3 ViRGE/DX VBIOS — our own open implementation (vgasrc/s3virge.c backend,
# SeaVGABIOS frame), built from the same SeaBIOS tree with an S3 config and
# embedded as the option ROM for the S3 video path (setup_cfg
# video_card=s3_virge).  Shippable — replaces the earlier dev-only embed of
# the real 86c375 ROM.  `make S3VBIOS_REAL=1` still embeds the real ROM
# (gitignored 86Box set, dev boxes only) for A/B comparison against the open
# implementation — but prefer the RUN-time knob below ($(VIRGE_REAL_INC)),
# which needs no rebuild.
S3VBIOS_CFG		= $(SEABIOS_DIR)/.config-vga-s3
S3VBIOS_BIN		= $(SEABIOS_DIR)/out-vga-s3/vgabios.bin
S3VBIOS_REAL_SRC	= tools/86box/roms/video/s3virge/86c375_1.bin
S3VBIOS_INC		= $(BUILDDIR)/s3vbios.inc
S3VBIOS_SIZE		= 65536

# The REAL ViRGE/DX ROM as a second blob, selectable per-run from the ini
# (`video_bios = real`) — the same contract Cirrus and the Trio64 have, and it
# exists for the same reason: a verification run holds the FIRMWARE constant so
# that a difference is the device rather than the environment.  86c375_1.bin is
# exactly the ROM 86Box's virge_dx_pci loads (see tools/86run.sh gfxcard map).
#
# ★A run-time knob rather than S3VBIOS_REAL=1, because the ViRGE axes need
# OPPOSITE constants: the differential fuzz wants the oracle's firmware on both
# sides, while a vbiosreg-class scenario inverts it to judge the VBIOS we ship.
# With a build-time switch those two cannot sit in one sweep.
VIRGE_REAL_SRC		= $(S3VBIOS_REAL_SRC)
VIRGE_REAL_INC		= $(BUILDDIR)/virgereal.inc
# 3dfx Voodoo3 2000 PCI — the ROM 86Box's voodoo3_2k_pci runs (DESIGN-P4-CLASS §4 V1).
# Same run-time shape: embedded when the dev-box rom set is there, else a zero stub.
V3_REAL_SRC		= tools/86box/roms/video/voodoo/2k11sd.rom
V3_REAL_INC		= $(BUILDDIR)/v3real.inc
# Voodoo3 VBIOS — our own open implementation (vgasrc/banshee.c on the SeaVGABIOS frame · DESIGN-P4-CLASS V8),
# the firmware voodoo3_2k_pci runs unless the ini asks for the real ROM (`video_bios = real`) or Setup has a
# ROM File.  Mode tables: tools/gen-banshee-modes.py from docs/ref/vbios/voodoo3-vbios-regdump.log.
BNSVBIOS_CFG		= $(SEABIOS_DIR)/.config-vga-banshee
BNSVBIOS_BIN		= $(SEABIOS_DIR)/out-vga-banshee/vgabios.bin
BNSVBIOS_INC		= $(BUILDDIR)/bnsvbios.inc

# S3 Trio64 VBIOS — our own open implementation (vgasrc/s3trio64.c backend on
# the SeaVGABIOS frame), built from the same SeaBIOS tree with a Trio64 config
# and embedded as the option ROM for video_card = s3_trio64.  This is what
# ships.  The staging that got here is the one project_s3_open_vbios used for
# the ViRGE: attach the ROM 86Box runs, bring the CARD up against it, and write
# the open VBIOS last — the real ROM stays available as the A/B axis below.
TRIO64VBIOS_CFG		= $(SEABIOS_DIR)/.config-vga-trio64
TRIO64VBIOS_BIN		= $(SEABIOS_DIR)/out-vga-trio64/vgabios.bin
TRIO64VBIOS_INC		= $(BUILDDIR)/trio64vbios.inc

# «기본 카드» (video_card = std, 제품 기본값) — SeaVGABIOS 의 Bochs/QEMU std-VGA 판 (vgasrc/bochsvga.c,
# DISPI 0x1CE/0x1CF · PCI 1234:1111).  VBE 3.0 + 선형 프레임버퍼는 이 카드만 광고한다 — 기간 카드 셋
# (Cirrus · Trio64 · ViRGE) 은 실 ROM 처럼 VBE 1.2 다 (docs/device/VBE-ROM-DIFF.md).
STDVBIOS_CFG		= $(SEABIOS_DIR)/.config-vga-bochs
STDVBIOS_BIN		= $(SEABIOS_DIR)/out-vga-bochs/vgabios.bin
STDVBIOS_INC		= $(BUILDDIR)/stdvbios.inc
# §v2 (DESIGN-PARAVIRT-DEVICES V2) — the two paravirt display cards' VBIOS: bochs-display (vgasrc/bochsdisplay.c ·
# no legacy VGA · text emulated in the framebuffer · 1234:1111 class 0380h) and virtio-vga (bochsvga.c's virtio
# variant · std VGA + DISPI · LFB = BAR0 · 1af4:1050).  Both as QEMU builds them.
DISPVBIOS_CFG		= $(SEABIOS_DIR)/.config-vga-display
DISPVBIOS_BIN		= $(SEABIOS_DIR)/out-vga-display/vgabios.bin
DISPVBIOS_INC		= $(BUILDDIR)/dispvbios.inc
VIOVBIOS_CFG		= $(SEABIOS_DIR)/.config-vga-virtio
VIOVBIOS_BIN		= $(SEABIOS_DIR)/out-vga-virtio/vgabios.bin
VIOVBIOS_INC		= $(BUILDDIR)/viovbios.inc
# §x3 (DESIGN-PARAVIRT-DEVICES X3) — VMware SVGA II's VBIOS: bochsvga.c's VMware variant (std VGA + DISPI on the ports ·
# LFB = BAR1 · 15ad:0405) — QEMU's vgabios-vmware.bin.
VMSVBIOS_CFG		= $(SEABIOS_DIR)/.config-vga-vmware
VMSVBIOS_BIN		= $(SEABIOS_DIR)/out-vga-vmware/vgabios.bin
VMSVBIOS_INC		= $(BUILDDIR)/vmsvbios.inc
# 같은 카드의 ISA 판 — 486 Class (PCI 없는 보드) 의 C0000 ISA 옵션 ROM.  QEMU 의 vgabios-isavga 와 같은 꼴:
# VGA_STANDARD_VGA · VGA_PCI 끔 · VBE 없음 (docs/device/DESIGN-486-CLASS.md §2).  32 KB.
ISAVBIOS_CFG		= $(SEABIOS_DIR)/.config-vga-isa
ISAVBIOS_BIN		= $(SEABIOS_DIR)/out-vga-isa/vgabios.bin
ISAVBIOS_INC		= $(BUILDDIR)/isavbios.inc
# 486 보드의 Cirrus GD5428 (VLB) 오픈 VBIOS — Cirrus 백엔드를 PCI 머리 없이 (.config-vga-cl-isa).
CLISAVBIOS_CFG		= $(SEABIOS_DIR)/.config-vga-cl-isa
CLISAVBIOS_BIN		= $(SEABIOS_DIR)/out-vga-cl-isa/vgabios.bin
CLISAVBIOS_INC		= $(BUILDDIR)/clisavbios.inc
# 같은 ISA 카드의 실 ROM — 86Box `vga` (IBM VGA) 가 싣는 ibm_vga.bin 의 0x2000 부터 24 KB (vid_vga.c rom_init 과 같은 자리).
# 486 계측 보드의 `video_bios = real` (dev 박스 전용 · gitignore 된 86Box ROM 세트).
ISAVGA_REAL_SRC		= tools/86box/roms/video/vga/ibm_vga.bin
ISAVGA_REAL_INC		= $(BUILDDIR)/isavgareal.inc
# 486 보드의 Cirrus GD5428 (VLB) `video_bios = real` — 86Box cl_gd5428_migrated_vlb 의 Generic BIOS
# («CL-GD542X VGA BIOS 1.41», 64 KB 파일의 앞 32 KB = 86Box 가 싣는 크기).  dev 박스 전용.
CL5428_REAL_SRC		= tools/86box/roms/video/cirruslogic/vlbusjapan.BIN
CL5428_REAL_INC		= $(BUILDDIR)/cl5428real.inc

# The REAL Trio64 ROM as a second blob, selectable per-run from the ini
# (`video_bios = real`) — same contract Cirrus has.  Verification runs want the
# same firmware as the oracle: 86c764x1.bin is exactly the ROM 86Box's
# s3_trio64_pci uses, so with `video_bios = real` both axes run identical
# firmware and a CRC difference is the device rather than the environment.
TRIO64_REAL_SRC		= tools/86box/roms/video/s3/86c764x1.bin
TRIO64_REAL_INC		= $(BUILDDIR)/trio64real.inc

# Cirrus GD5446 VBIOS — default is the SeaVGABIOS Cirrus backend (above).
# `make CIRRUS_VBIOS_REAL=1` embeds the real GD5446 ROM 86Box uses instead
# (gitignored 86Box rom set, dev boxes only) for A/B comparison — isolates
# whether a Cirrus-path defect lives in SeaVGABIOS or in our emulation.
CIRRUS_VBIOS_REAL_SRC	= tools/86box/roms/video/cirruslogic/5446bv.vbi

# The real GD5446 ROM as a SECOND Cirrus blob, selectable per-run from the ini
# (`video_bios = real`) instead of only at build time.  Verification runs want
# the same firmware as the oracle: different VBIOS means a different text font,
# a different default palette and different register init, and every one of
# those shows up as a CRC gap that is the environment rather than our
# emulation.  Embedded only when the (gitignored) 86Box rom set is present —
# dev boxes only, never shipped — otherwise a zero-length stub so the build and
# the `real` option both degrade gracefully.
CIRRUS_REAL_INC		= $(BUILDDIR)/cirrusreal.inc

.PHONY: cirrusreal-force
cirrusreal-force:
$(CIRRUS_REAL_INC): cirrusreal-force | $(BUILDDIR)
	@if [ -f $(CIRRUS_VBIOS_REAL_SRC) ]; then 	  cp $(CIRRUS_VBIOS_REAL_SRC) $(BUILDDIR)/cirrusreal-64k.bin; 	  truncate -s $(SEAVGABIOS_SIZE) $(BUILDDIR)/cirrusreal-64k.bin; 	  { printf '__attribute__((aligned(4096))) static const unsigned char cirrusreal_blob[] = {\n'; 	    xxd -i < $(BUILDDIR)/cirrusreal-64k.bin; 	    printf '};\n'; 	    printf 'static const unsigned int cirrusreal_blob_len = %d;\n' $(SEAVGABIOS_SIZE); 	  } > $@.tmp; 	  echo "  [CIRRUSROM] embedded real GD5446 ROM — selectable via ini video_bios=real (dev-only)"; 	else 	  { printf '__attribute__((aligned(4096))) static const unsigned char cirrusreal_blob[1] = { 0 };\n'; 	    printf 'static const unsigned int cirrusreal_blob_len = 0;\n'; 	  } > $@.tmp; 	  echo "  [CIRRUSROM] $(CIRRUS_VBIOS_REAL_SRC) absent — video_bios=real unavailable"; 	fi; 	cmp -s $@.tmp $@ 2>/dev/null && rm -f $@.tmp || mv $@.tmp $@

# VMM build rules (src/ -> $(BUILDDIR)/kvm-vmm).  Needs $(BUILDDIR); defines no
# target that the rest of this file also defines.
include vmm.mk

# Generated C header exposing $(CONFIG) values as CFG_* macros.
GENERATED_CONFIG_H	= $(BUILDDIR)/generated_config.h

# ── 게스트 명령 의미론 DSL ────────────────────────────────────────────────────
# 소스 하나(.dsl)에서 ① 검사 → ② proc 방출 함수 (build/dsl_*_emit.inc).  검사가 실패하면
# 빌드가 «멈춘다» — 그게 이 물건의 요점이다(검사는 백엔드보다 앞에서 — 모든 백엔드가 같은 게이트를 지난다).
DSL_ALU2_SRC		= src/guest/cpu/x86/jit/dsl/alu2.dsl
DSL_ALU2_EMIT		= $(BUILDDIR)/dsl_alu2_emit.inc
# ★★§dsl-mono — 「`<>` 가 하나도 안 남는가」를 **트리 전체에서 열거**한다.
#   단일화의 계약이 그것 하나이고, 통과하면 컴파일러 본체가 «컴파일 인자» 를
#   몰라도 된다.  ★표본이 아니라 열거라 `.dsl` 이 늘면 게이트도 저절로 커진다.
DSL_ALL_SRCS		= $(wildcard src/guest/cpu/x86/jit/dsl/*.dsl)
DSL_MONO_CHECKED	= $(BUILDDIR)/dsl_mono.checked
# `unary` (INC/DEC/NOT/NEG 메모리 RMW).
DSL_UNARY_SRC		= src/guest/cpu/x86/jit/dsl/unary.dsl
DSL_UNARY_EMIT		= $(BUILDDIR)/dsl_unary_emit.inc
# `string` (STOS/LODS/SCAS/MOVS/CMPS · REP 런).
DSL_STRING_SRC		= src/guest/cpu/x86/jit/dsl/string.dsl
DSL_STRING_EMIT		= $(BUILDDIR)/dsl_string_emit.inc


# `div` (1-피연산자 DIV/IDIV).
DSL_DIV_SRC		= src/guest/cpu/x86/jit/dsl/div.dsl
DSL_DIV_EMIT		= $(BUILDDIR)/dsl_div_emit.inc

# `strio` (REP INS/OUTS).
DSL_STRIO_SRC		= src/guest/cpu/x86/jit/dsl/strio.dsl
DSL_STRIO_EMIT		= $(BUILDDIR)/dsl_strio_emit.inc

# frame (PUSHA/POPA) · segload · stack · bcd (AAA/AAS/DAA/DAS/AAD/AAM).
DSL_FRAME_SRC		= src/guest/cpu/x86/jit/dsl/frame.dsl
DSL_FRAME_EMIT		= $(BUILDDIR)/dsl_frame_emit.inc
DSL_SEGLOAD_SRC		= src/guest/cpu/x86/jit/dsl/segload.dsl
DSL_SEGLOAD_EMIT	= $(BUILDDIR)/dsl_segload_emit.inc
DSL_STACK_SRC		= src/guest/cpu/x86/jit/dsl/stack.dsl
DSL_STACK_EMIT		= $(BUILDDIR)/dsl_stack_emit.inc
DSL_BCD_SRC		= src/guest/cpu/x86/jit/dsl/bcd.dsl
DSL_BCD_EMIT		= $(BUILDDIR)/dsl_bcd_emit.inc


DSL_MEMSLOW_SRC		= src/guest/cpu/x86/jit/dsl/memslow.dsl
DSL_MEMSLOW_EMIT	= $(BUILDDIR)/dsl_memslow_emit.inc

DSL_SYSF_SRC		= src/guest/cpu/x86/jit/dsl/sysflag.dsl
DSL_SYSF_EMIT		= $(BUILDDIR)/dsl_sysflag_emit.inc


# ★sysdesc (LAR/LSL).
DSL_SYSD_SRC		= src/guest/cpu/x86/jit/dsl/sysdesc.dsl
DSL_SYSD_EMIT		= $(BUILDDIR)/dsl_sysdesc_emit.inc

# ★flow (종결자 — INT/IRET · PM far RET/CALL/JMP).  「rip 은 값이다」.
DSL_FLOW_SRC		= src/guest/cpu/x86/jit/dsl/flow.dsl
DSL_FLOW_EMIT		= $(BUILDDIR)/dsl_flow_emit.inc
# ★§17 — 장치 proc (DESIGN-PROC §17): Cirrus 빠른 창

# ★시그니처 어휘 — 그릇·필드 번호 (`dsl_sigvocab.inc`).  ★소유자가 «파일 하나»
#   여야 한다: 족마다 include 가 달라 족별로 매기면 같은 이름이 다른 번호가 된다
#   (실측: 9 개짜리 어휘와 5 개짜리 어휘가 나와 `index`·`shift` 가 갈렸다).
DSL_SIGVOCAB = $(BUILDDIR)/dsl_sigvocab.inc
# 검증 표는 유도 폼(gen_dslcover.py · 고정 목록 dslcover_forms.py)을 품는다.
TESTCPU_GEN_DEPS	= tools/gen_dslcover.py tools/dslcover_forms.py
# jem — 소스에서 생성하는 방출 함수 (docs/cpu/DESIGN-JIT-EMIT-C.md).  생성기가 GNU as 로 템플릿을 어셈블한다.
JEM_DIR			= src/guest/cpu/x86/jit/emit
JEM_GEN			= $(BUILDDIR)/jem_res.inc $(BUILDDIR)/jem_mem.inc $(BUILDDIR)/jem_alu.inc $(BUILDDIR)/jem_reg.inc $(BUILDDIR)/jem_fe.inc $(BUILDDIR)/jem_flow.inc $(BUILDDIR)/jem_gen.inc $(BUILDDIR)/jem_guard.inc $(BUILDDIR)/jem_tail.inc $(BUILDDIR)/jem_macc.inc
# cconst 은 프로젝트 헤더로 값을 얻는다 — 헤더가 바뀌면 다시 낸다
JEM_HDRS		= src/guest/cpu/x86/jit/jit_regdisp.inc src/guest/cpu/x86/jit/jit_engine.h src/guest/cpu/x86/jit/jit_internal.h src/guest/cpu/x86/jit/jit_emit.h
# The window prefix differs between Linux and Windows (§win-fs): a build dir that made one is not reused for the other
# (2026-12-27: a Linux VMM with the Windows pieces — the JIT died at its first window access).
.PHONY: FORCE
FORCE:
$(BUILDDIR)/.jem-os: FORCE | $(BUILDDIR)
	@echo '$(if $(filter Windows_NT,$(OS)),win,linux)' | cmp -s - $@ || echo '$(if $(filter Windows_NT,$(OS)),win,linux)' > $@
$(BUILDDIR)/jem_%.inc: $(JEM_DIR)/%.jem $(wildcard $(JEM_DIR)/*.jem) tools/jemgen.py $(JEM_HDRS) $(BUILDDIR)/.jem-os | $(BUILDDIR)   # `use` 로 다른 jem 의 헬퍼를 펼친다 — 전부에 의존
	python3 tools/jemgen.py $< $@ --report $(BUILDDIR)/jem_$*.report $(if $(filter Windows_NT,$(OS)),--winseg,)   # §win-fs
DSL_GEN			= $(JEM_GEN) $(DSL_SIGVOCAB) \
			  $(DSL_ALU2_EMIT) \
			  $(DSL_UNARY_EMIT) \
			  $(DSL_STRING_EMIT) \
			  $(DSL_DIV_EMIT) \
			  $(DSL_STRIO_EMIT) $(DSL_BCD_EMIT) \
			  $(DSL_STACK_EMIT) $(DSL_SEGLOAD_EMIT) $(DSL_FRAME_EMIT) \
			  $(DSL_MEMSLOW_EMIT) $(DSL_SYSF_EMIT) \
			  $(DSL_SYSD_EMIT) $(DSL_FLOW_EMIT) \
			  $(DSL_MONO_CHECKED)


# Compiled DSDT — ASL → cpp → IASL → xxd-i header embedded in
# acpi_build.c.  The cd into $(BUILDDIR) before xxd is so the array
# variable name comes out as `dsdt_aml`, not `build_dsdt_aml`.
DSDT_SRC		= src/guest/acpi/dsdt.dsl
DSDT_AML_H		= $(BUILDDIR)/dsdt_aml.h
# P4 — the i845 board's DSDT (_PRT from src/guest/pci/board_i845.inc)
DSDT_I845_SRC		= src/guest/acpi/dsdt_i845.dsl
DSDT_I845_AML_H		= $(BUILDDIR)/dsdt_i845_aml.h

# §vapic (DESIGN-P4-CLASS §6 A5 (a)) — QEMU's kvmvapic option ROM (TPR acceleration for 32-bit Windows XP / 2003 on
# the HV engine), assembled from src/guest/irq/vapic/ and embedded as a C array for fw_cfg «genroms/kvmvapic.bin».
KVMVAPIC_DIR		= src/guest/irq/vapic
KVMVAPIC_INC		= $(BUILDDIR)/kvmvapic.inc

.PHONY: vga-reg knob-check jit-bridge-test check-gui-session all pivot pivot-drm appliance-initramfs clean new new-qemu new-qemu-dev new-drm new-dev new-dos new-dos-dev new-bochs new-bochs-dev bochs-build new-86box new-86box-dev usb usb-dev freedos freedos-clean dev-udev-install asset-check tools-check

# One-time dev-box setup: tell the host desktop (udisks/Thunar) to ignore the loop
# devices `make new` / `new-drm` use for the VMM's image-based disks, so the VMM's
# disk world stays separate from Xubuntu's (no stray partitions auto-mounted on the
# host).  Needs sudo once; survives reboots.  See tools/99-osadapter-loop-ignore.rules.
dev-udev-install:  ## setup: make the desktop ignore our loop devices (sudo)
	sudo cp tools/99-osadapter-loop-ignore.rules /etc/udev/rules.d/99-osadapter-loop-ignore.rules
	sudo udevadm control --reload-rules
	@echo "[dev-udev] installed — host desktop will ignore OS Adapter loop devices"

# Generated headers the dev-box VMM build consumes via -I$(BUILDDIR) (SeaBIOS /
# SeaVGABIOS blobs, config, DSDT).  Built here so `make pivot` regenerates them.

# Trio64 real ROM → C array, same shape as cirrusreal.inc: ALWAYS generated, and
# a zero-length blob when the (gitignored) 86Box rom set is absent so the build
# still works — vga_device.c reports the shortfall instead of silently running
# something else.  The ROM is 32KB and pads to the 64KB option-ROM slot.
.PHONY: trio64real-force
trio64real-force:
$(TRIO64_REAL_INC): trio64real-force | $(BUILDDIR)
	@if [ -f $(TRIO64_REAL_SRC) ]; then \
	  cp $(TRIO64_REAL_SRC) $(BUILDDIR)/trio64real-64k.bin; \
	  truncate -s $(SEAVGABIOS_SIZE) $(BUILDDIR)/trio64real-64k.bin; \
	  { printf '__attribute__((aligned(4096))) static const unsigned char trio64real_blob[] = {\n'; \
	    xxd -i < $(BUILDDIR)/trio64real-64k.bin; \
	    printf '};\n'; \
	    printf 'static const unsigned int trio64real_blob_len = %d;\n' $(SEAVGABIOS_SIZE); \
	  } > $@.tmp; \
	  echo "  [TRIO64ROM] embedded real Trio64 ROM (86c764x1) — video_card=s3_trio64"; \
	else \
	  { printf '__attribute__((aligned(4096))) static const unsigned char trio64real_blob[1] = { 0 };\n'; \
	    printf 'static const unsigned int trio64real_blob_len = 0;\n'; \
	  } > $@.tmp; \
	  echo "  [TRIO64ROM] $(TRIO64_REAL_SRC) absent — video_card=s3_trio64 unavailable"; \
	fi; \
	cmp -s $@.tmp $@ 2>/dev/null && rm -f $@.tmp || mv $@.tmp $@

# ViRGE/DX real ROM → C array, identical shape and identical rationale to the
# Trio64 rule above (always generated; zero-length stub when the gitignored
# 86Box rom set is absent, so vga_device.c reports the shortfall instead of
# quietly running the other firmware).
.PHONY: virgereal-force
virgereal-force:
$(VIRGE_REAL_INC): virgereal-force | $(BUILDDIR)
	@if [ -f $(VIRGE_REAL_SRC) ]; then \
	  cp $(VIRGE_REAL_SRC) $(BUILDDIR)/virgereal-64k.bin; \
	  truncate -s $(SEAVGABIOS_SIZE) $(BUILDDIR)/virgereal-64k.bin; \
	  { printf '__attribute__((aligned(4096))) static const unsigned char virgereal_blob[] = {\n'; \
	    xxd -i < $(BUILDDIR)/virgereal-64k.bin; \
	    printf '};\n'; \
	    printf 'static const unsigned int virgereal_blob_len = %d;\n' $(SEAVGABIOS_SIZE); \
	  } > $@.tmp; \
	  echo "  [VIRGEROM] embedded real ViRGE/DX ROM (86c375_1) — ini video_bios=real"; \
	else \
	  { printf '__attribute__((aligned(4096))) static const unsigned char virgereal_blob[1] = { 0 };\n'; \
	    printf 'static const unsigned int virgereal_blob_len = 0;\n'; \
	  } > $@.tmp; \
	  echo "  [VIRGEROM] $(VIRGE_REAL_SRC) absent — video_bios=real unavailable on s3_virge"; \
	fi; \
	cmp -s $@.tmp $@ 2>/dev/null && rm -f $@.tmp || mv $@.tmp $@

# Voodoo3 2000 real ROM → C array (same shape as virgereal.inc).
.PHONY: v3real-force
v3real-force:
$(V3_REAL_INC): v3real-force | $(BUILDDIR)
	@if [ -f $(V3_REAL_SRC) ]; then \
	  cp $(V3_REAL_SRC) $(BUILDDIR)/v3real-64k.bin; \
	  truncate -s $(SEAVGABIOS_SIZE) $(BUILDDIR)/v3real-64k.bin; \
	  { printf '__attribute__((aligned(4096))) static const unsigned char v3real_blob[] = {\n'; \
	    xxd -i < $(BUILDDIR)/v3real-64k.bin; \
	    printf '};\n'; \
	    printf 'static const unsigned int v3real_blob_len = %d;\n' $(SEAVGABIOS_SIZE); \
	  } > $@.tmp; \
	  echo "  [V3ROM] embedded real Voodoo3 2000 ROM (2k11sd) — video voodoo3_2k_pci"; \
	else \
	  { printf '__attribute__((aligned(4096))) static const unsigned char v3real_blob[1] = { 0 };\n'; \
	    printf 'static const unsigned int v3real_blob_len = 0;\n'; \
	  } > $@.tmp; \
	  echo "  [V3ROM] $(V3_REAL_SRC) absent — voodoo3_2k_pci needs a ROM file (Setup ▶ ROM File)"; \
	fi; \
	cmp -s $@.tmp $@ 2>/dev/null && rm -f $@.tmp || mv $@.tmp $@

# Period system ROM, embedded as a second blob and picked at run time by the
# ini's `system_bios = real`.  Declared HERE and not beside its recipe (which
# lives with the BIOS_ROM section far below) because prerequisites expand as a
# rule is read: PIVOT_GEN_DEPS is consumed a few lines down, so a name defined
# later expands to nothing and the file is silently never generated.
SYSBIOS_REAL_SRC	?= tools/86box/roms/machines/p65up5/NDKN0218.AWD
SYSBIOS_REAL_INC	= $(BUILDDIR)/sysbiosreal.inc
# 486 Class 계측 보드 (machine = vli486sv2g, ASUS VL/I-486SV2GX4 · SiS 471) 의 실 Award ROM — 64 KB,
# 위 p65up5 와 같은 꼴 (dev 박스 전용 · gitignore 된 86Box ROM 세트).  DESIGN-486-CLASS.md §1.
SYSBIOS_486_SRC		?= tools/86box/roms/machines/vli486sv2g/0402.001
SYSBIOS_486_INC		= $(BUILDDIR)/sysbios486.inc

# ---- SHIP=1: a build that may leave this machine ------------------------------
# The period ROMs above (card VBIOSes · Award boards) come from the gitignored
# 86Box set and are copyrighted — ROMs cannot ship with the app (2026-11-18): the
# product reads them from a file the user points at (Setup ▶ ROM File).  A dev box
# that HAS the set embeds them for A/B runs, so «not shipped» needs a switch:
# SHIP=1 points every source at nothing (each rule then writes its zero-length
# stub) and refuses the build-time swaps; `make ship-check` proves the result.
ifeq ($(SHIP),1)
SHIP_NO_ROM := /nonexistent/ship-build-has-no-period-roms
override ISAVGA_REAL_SRC       = $(SHIP_NO_ROM)
override CL5428_REAL_SRC       = $(SHIP_NO_ROM)
override TRIO64_REAL_SRC       = $(SHIP_NO_ROM)
override CIRRUS_VBIOS_REAL_SRC = $(SHIP_NO_ROM)
override S3VBIOS_REAL_SRC      = $(SHIP_NO_ROM)
override VIRGE_REAL_SRC        = $(SHIP_NO_ROM)
override V3_REAL_SRC           = $(SHIP_NO_ROM)
override SYSBIOS_REAL_SRC      = $(SHIP_NO_ROM)
override SYSBIOS_486_SRC       = $(SHIP_NO_ROM)
ifneq ($(strip $(BIOS_ROM)$(filter 1,$(CIRRUS_VBIOS_REAL) $(S3VBIOS_REAL))),)
$(error SHIP=1 with BIOS_ROM / CIRRUS_VBIOS_REAL / S3VBIOS_REAL — those embed a copyrighted ROM)
endif
endif
# Every embedded period ROM must be the zero-length stub (the open VBIOSes ·
# SeaBIOS are ours/LGPL and stay).  Run after a SHIP=1 build, before packaging.
SHIP_ROM_INCS = $(ISAVGA_REAL_INC) $(CL5428_REAL_INC) $(TRIO64_REAL_INC) $(CIRRUS_REAL_INC) $(VIRGE_REAL_INC) \
                $(V3_REAL_INC) $(SYSBIOS_REAL_INC) $(SYSBIOS_486_INC) $(SYSBIOS_NVRAM_INC)
.PHONY: ship-check
ship-check:  ## check: no copyrighted ROM in a SHIP=1 build
	@bad=0; for f in $(SHIP_ROM_INCS); do \
	  if [ ! -f "$$f" ]; then echo "  [ship-check] $$f missing — build first"; bad=1; \
	  elif ! grep -q '_blob_len = 0;' "$$f"; then echo "  [ship-check] ★ $$f embeds a period ROM"; bad=1; fi; \
	done; \
	if grep -q 'seabios_blob_len' $(SEABIOS_INC) && [ -f $(BIOS_ROM_STAMP) ] && [ -n "$$(cat $(BIOS_ROM_STAMP) 2>/dev/null)" ]; then \
	  echo "  [ship-check] ★ $(SEABIOS_INC) carries BIOS_ROM ($$(cat $(BIOS_ROM_STAMP)))"; bad=1; fi; \
	[ $$bad = 0 ] && echo "  [ship-check] OK — no period ROM embedded" || exit 1
# The authored NVRAM that ROM wrote on our devices, embedded ALONGSIDE it so the
# pair travels together.  It used to be staged into the image at build time,
# keyed on the ini that BUILT the disk — but a real-BIOS ini and its SeaBIOS twin deliberately share one disk, so the
# axis that boots it is not the axis that built it.  cmos_init picks it at run
# time from setup_cfg's system_bios instead.
SYSBIOS_NVRAM_INC	= $(BUILDDIR)/sysbiosnvram.inc
export SYSBIOS_REAL_SRC

# Device slots / options catalog (tools/devspec.py → C tables, docs/host/DESIGN-SETUP-LAYOUT.md §2).
DEVSPEC_H	= $(BUILDDIR)/devspec_gen.h
DEVSPEC_INC	= $(BUILDDIR)/devspec_gen.inc
$(DEVSPEC_H) $(DEVSPEC_INC) &: tools/devspec.py tools/gen-devspec.py | $(BUILDDIR)
	python3 tools/gen-devspec.py $(DEVSPEC_H) $(DEVSPEC_INC)

# Setup UI font past ASCII / CP437 (third_party/unifont/README.md).
UNIFONT_C	= $(BUILDDIR)/unifont_gen.c
$(UNIFONT_C): third_party/unifont/unifont-17.0.05.hex.gz tools/gen-unifont.py | $(BUILDDIR)
	python3 tools/gen-unifont.py $< $@

# Spare-monitor log console font (third_party/terminus/README.md).
TERMINUS_C	= $(BUILDDIR)/terminus_gen.c
TERMINUS_PSF	= $(sort $(wildcard third_party/terminus/*.psf.gz))
$(TERMINUS_C): $(TERMINUS_PSF) tools/gen-terminus.py | $(BUILDDIR)
	python3 tools/gen-terminus.py $@ $(TERMINUS_PSF)

PIVOT_GEN_DEPS	= $(UNIFONT_C) $(TERMINUS_C) $(DEVSPEC_H) $(DEVSPEC_INC) $(DSL_GEN) $(SEABIOS_INC) $(SEABIOS_ISA_INC) $(SEAVGABIOS_INC) $(S3VBIOS_INC) $(TRIO64VBIOS_INC) $(STDVBIOS_INC) $(DISPVBIOS_INC) $(VIOVBIOS_INC) $(VMSVBIOS_INC) $(ISAVBIOS_INC) $(CLISAVBIOS_INC) $(ISAVGA_REAL_INC) $(CL5428_REAL_INC) $(CIRRUS_REAL_INC) $(TRIO64_REAL_INC) $(VIRGE_REAL_INC) $(V3_REAL_INC) $(BNSVBIOS_INC) $(SYSBIOS_REAL_INC) $(SYSBIOS_486_INC) $(SYSBIOS_NVRAM_INC) $(GENERATED_CONFIG_H) $(DSDT_AML_H) $(DSDT_I845_AML_H) $(KVMVAPIC_INC)

# Generated headers must EXIST before any object compiles.  vmm.mk leans purely
# on `-MMD -MP` auto-deps, which are only written AFTER a successful compile —
# so the very first build that introduces a new generated .inc races it under
# -j and dies with "no such file".  Order-only (`|`) is exactly the right shape:
# it guarantees existence without inventing a hand-maintained dependency list,
# leaving the compiler the sole authority on when to REBUILD.  (Declared here
# rather than in vmm.mk because prerequisites expand as the rule is read, and
# vmm.mk is included above this line.)
$(VMM_OBJS) $(VMM_OBJS_DRM) $(VGA1_PARTS): | $(PIVOT_GEN_DEPS)

# ... except the embedded images: the auto-deps name them src/guest/vga/../../../build/x.inc, which make does not know to be the
# target build/x.inc, so it looked at their dates before they were made again and one `make` after a ROM edit linked the OLD ROM
# (12-29).  Real prerequisites for the objects that #include them; an unchanged .inc keeps its date (cmp), so nothing extra compiles.
$(filter %/vga_device.o %/bios_init.o %/cmos.o %/vapic.o,$(VMM_OBJS) $(VMM_OBJS_DRM) $(VGA1_PARTS)): $(filter $(BUILDDIR)/%.inc,\
	$(filter-out $(DSL_GEN) $(DEVSPEC_INC),$(PIVOT_GEN_DEPS)))

# Build the VMM (build/kvm-vmm) — the default target.  Ends with the tool list check
# (tools/INDEX.md ↔ tools/) as a warning; it never fails the build.
pivot: $(PIVOT_GEN_DEPS) $(KVM_VMM)  ## build: the program: build/kvm-vmm (what plain `make` does)
	@tools/index-check.py --warn 2>/dev/null || true

# tools/INDEX.md ↔ the files in tools/, and prose naming a tool that is gone.
tools-check:  ## check: tools/INDEX.md against the files in tools/
	@tools/index-check.py

all: pivot $(BUILDDIR)/snap_layout.json

# X2 G5 — the Glide pass-through host beside another VMM (upstream QEMU ivshmem-doorbell): the same executor as the
# VMM's glide_pt device, a peer of the ivshmem server protocol, its own SDL window.  tools/glided/osa-glided.c.
# + OpenGL (Mesa GL PT · SPEC §8): the same executor and EGL backend as the VMM's (mesapt_exec.c · mesapt_cntx.c · qmesa/).
GLIDED_SRC = tools/glided/osa-glided.c src/guest/glidept/glidept_exec.c src/guest/glidept/glidept_wnd.c \
             $(wildcard src/guest/glidept/q3dfx/*.c) \
             src/guest/glidept/mesapt_exec.c src/guest/glidept/mesapt_cntx.c $(wildcard src/guest/glidept/qmesa/*.c)
.PHONY: glided
glided: $(BUILDDIR)/osa-glided
$(BUILDDIR)/osa-glided: $(GLIDED_SRC) src/guest/glidept/glidept_exec.h src/guest/glidept/mesapt_exec.h src/guest/glidept/mesapt_trace.h
	gcc -O2 -g -w -D_GNU_SOURCE -DCONFIG_LINUX -Isrc -Isrc/host/shim -Isrc/guest/glidept/q3dfx -Isrc/guest/glidept/qmesa \
	    $(shell pkg-config --cflags sdl2 egl) \
	    -o $@ $(GLIDED_SRC) $(shell pkg-config --libs sdl2 egl) -ldl -lpthread -lm

# Layout JSON for tools/snap_inspect.py — emits offsetof()/sizeof()
# values that the Python parser needs to walk device-TLV payloads
# (e.g. VGA_SNAP_HEAD_BYTES).  Native-compiled helper using a minimal
# UEFI-type shim; rebuilt whenever the relevant device state headers
# change.  See tools/gen_snap_layout.c.
SNAP_LAYOUT_SRC  := tools/gen_snap_layout.c
SNAP_LAYOUT_DEPS := src/guest/vga/vga_state.h tools/snap_layout_shim/efi.h
$(BUILDDIR)/gen_snap_layout: $(SNAP_LAYOUT_SRC) $(SNAP_LAYOUT_DEPS) | $(BUILDDIR)
	$(CC) -I tools/snap_layout_shim -I src -O2 -Wall -Wextra -o $@ $<
$(BUILDDIR)/snap_layout.json: $(BUILDDIR)/gen_snap_layout
	$< > $@

$(BUILDDIR):
	mkdir -p $@

# SeaBIOS ROM image: built by SeaBIOS's own Makefile, then wrapped in a C
# array for embedding.  We invoke `make` in $(SEABIOS_DIR) which uses the
# committed .config (defconfig — QEMU profile).  The resulting bios.bin is
# the full 256KB BIOS that will replace our host-side handler stubs.
# Always delegate to SeaBIOS's own make, which tracks its sources properly.
# Naming prerequisites here does not work: the first attempt listed only
# .config, so editing romlayout.S rebuilt nothing and the run silently used the
# previous ROM.  Enumerating the source tree instead would just be a longer list
# to get wrong.  The sub-make is a no-op when nothing changed.
.PHONY: seabios-build
seabios-build:
	$(MAKE) -C $(SEABIOS_DIR)
$(SEABIOS_BIN): seabios-build ;

.PHONY: seabios-isa-build
seabios-isa-build:
	$(MAKE) -C $(SEABIOS_DIR) OUT=out-isa/ KCONFIG_CONFIG=$(abspath $(SEABIOS_ISA_CFG))
$(SEABIOS_ISA_BIN): seabios-isa-build ;

$(SEABIOS_ISA_INC): $(SEABIOS_ISA_BIN) seabios-isa-build | $(BUILDDIR)
	@{ printf 'static const unsigned char seabiosisa_blob[] = {\n'; \
	  xxd -i < $(SEABIOS_ISA_BIN); \
	  printf '};\n'; \
	  printf 'static const unsigned int seabiosisa_blob_len = %d;\n' $$(wc -c < $(SEABIOS_ISA_BIN)); \
	} > $@.tmp; \
	cmp -s $@.tmp $@ 2>/dev/null && rm -f $@.tmp || mv $@.tmp $@

# ---- BIOS_ROM: swap the embedded system BIOS for a real period ROM ----------
# Dev-only escape hatch, the system-BIOS twin of `video_bios=real` (which swaps
# SeaVGABIOS for 86Box's real Cirrus/S3 VBIOS).  Point it at a ROM image:
#
#   make new-qemu CONFIG=<ini> \
#       BIOS_ROM=tools/86box/roms/machines/p65up5/NDKN0218.AWD
#
# Why: when a guest behaves differently on our stack than on the 86Box oracle,
# "is it the BIOS or the devices?" is otherwise a guess.  86Box's p65up5_cpknd
# is the SAME board we model (i440FX + PIIX3), so running ITS Award BIOS on OUR
# device emulation splits the question in one run — anything that then still
# differs is ours.  Opened 2026-08-04 chasing Win95's missing secondary IDE
# channel, where SeaBIOS's PnP BIOS (function 0x60 only, everything else
# FUNCTION_NOT_SUPPORTED) is the leading suspect.
#
# Geometry: bios_init() maps a 256KB image with the low 128KB shadowed at
# 0xE0000 and the reset vector at image offset 0x3FFF0.  Award images are 128KB,
# so pad into the UPPER half (0xFF fill below) — then the reset vector and the
# E-segment shadow both land exactly where the loader expects, and no C changes
# are needed.  A 256KB ROM is embedded as-is.
#
# ★첫 실측 (2026-08-04, NDKN0218.AWD + installed-hdos62.ini):
#   게스트가 리셋 벡터에서 **실행은 시작한다** (인터프리터/JIT 가동, take-over
#   도달).  그러나 화면 출력이 없고 로그상 `set VGA mode` 0회 · 디스크 명령 0회 ·
#   `Booting from` 0회 — 즉 **비디오 초기화 이전의 초기 칩셋 단계에서 멈춘다.**
#   그래서 이 경로는 아직 오라클로 못 쓴다.  다음 진단은 POST 코드다:
#   dma.c:541 이 포트 0x80 쓰기를 `[DMA] [POST] 0x..` 로 이미 찍으므로, 그 클래스만
#   **기본 on 으로 임시 변경**해서(콘솔 토글은 POST 시점에 닿지 못한다) 마지막
#   코드를 Award POST 표와 대조하면 어느 초기화에서 죽는지 바로 나온다.
#   실제 BIOS 는 SeaBIOS 가 건드리지 않는 칩셋 레지스터를 찌르고 ESCD 를 위해
#   플래시 파트를 기대한다 — 실패한 POST 자체가 "우리가 아직 모델링하지 않은
#   칩셋 표면"을 가리키는 결과다.
BIOS_ROM ?=
BIOS_ROM_STAMP := $(BUILDDIR)/.bios-rom.stamp
.PHONY: bios-rom-force
bios-rom-force:
$(BIOS_ROM_STAMP): bios-rom-force | $(BUILDDIR)
	@sig="$(BIOS_ROM)"; \
	  if [ -n "$(BIOS_ROM)" ]; then \
	    sig="$$sig $$(sha1sum "$(BIOS_ROM)" 2>/dev/null | cut -d' ' -f1)"; fi; \
	  if [ ! -f $@ ] || [ "$$(cat $@)" != "$$sig" ]; then \
	    printf '%s\n' "$$sig" > $@; \
	    echo "  [BIOS-ROM] selection changed -> re-embed ($(if $(BIOS_ROM),$(BIOS_ROM),SeaBIOS))"; \
	  fi

$(SEABIOS_INC): $(SEABIOS_BIN) $(BIOS_ROM_STAMP) | $(BUILDDIR)
	@src="$(SEABIOS_BIN)"; \
	if [ -n "$(BIOS_ROM)" ]; then \
	  [ -f "$(BIOS_ROM)" ] || { echo "BIOS_ROM not found: $(BIOS_ROM)" >&2; exit 1; }; \
	  sz=$$(wc -c < "$(BIOS_ROM)"); \
	  pad="$(BUILDDIR)/bios-rom-256k.bin"; \
	  case "$$sz" in \
	    262144) cp "$(BIOS_ROM)" "$$pad" ;; \
	    131072) head -c 131072 /dev/zero | tr '\000' '\377' > "$$pad"; \
	            cat "$(BIOS_ROM)" >> "$$pad" ;; \
	    *) echo "BIOS_ROM must be 128KB or 256KB, got $$sz" >&2; exit 1 ;; \
	  esac; \
	  src="$$pad"; \
	  echo "  [BIOS-ROM] ★ embedding $(BIOS_ROM) ($$sz B) INSTEAD OF SeaBIOS"; \
	fi; \
	{ printf 'static const unsigned char seabios_blob[] = {\n'; \
	  xxd -i < "$$src"; \
	  printf '};\n'; \
	  printf 'static const unsigned int seabios_blob_len = %d;\n' $$(wc -c < "$$src"); \
	} > $@

# ---- system_bios = real: the period ROM as a SECOND system-BIOS blob --------
# The run-time twin of BIOS_ROM= above, and the exact shape cirrusreal.inc /
# virgereal.inc already use for video: ALWAYS generated, embedding the ROM when
# the (gitignored, dev-box-only) 86Box rom set is present and a zero-length stub
# otherwise, so the build works everywhere and bios/init.c reports the shortfall
# instead of silently running the other firmware.
#
# Why a run-time knob when BIOS_ROM= already exists: BIOS_ROM= *replaces*
# SeaBIOS for the whole build, so the two axes cannot coexist and nothing at run
# time knows which firmware is in play.  That blindness is not cosmetic — the
# CMOS seeder has to behave differently under a foreign BIOS (it owns the NVRAM
# layout; see cmos_init) and could not tell.  BIOS_ROM= stays for pointing at an
# arbitrary ROM file; prefer this key for the p65up5 Award axis.
.PHONY: sysbiosreal-force
sysbiosreal-force:
$(SYSBIOS_REAL_INC): sysbiosreal-force | $(BUILDDIR)
	@pad=""; \
	if [ -f "$(SYSBIOS_REAL_SRC)" ]; then \
	  sz=$$(wc -c < "$(SYSBIOS_REAL_SRC)"); \
	  pad="$(BUILDDIR)/sysbios-real-256k.bin"; \
	  case "$$sz" in \
	    262144) cp "$(SYSBIOS_REAL_SRC)" "$$pad" ;; \
	    131072) head -c 131072 /dev/zero | tr '\000' '\377' > "$$pad"; \
	            cat "$(SYSBIOS_REAL_SRC)" >> "$$pad" ;; \
	    *) echo "  [SYSBIOSROM] $(SYSBIOS_REAL_SRC) is $$sz B (need 128K or 256K)" \
	            "— system_bios=real unavailable"; pad="" ;; \
	  esac; \
	fi; \
	if [ -n "$$pad" ]; then \
	  { printf 'static const unsigned char sysbiosreal_blob[] = {\n'; \
	    xxd -i < "$$pad"; \
	    printf '};\n'; \
	    printf 'static const unsigned int sysbiosreal_blob_len = %d;\n' \
	           $$(wc -c < "$$pad"); \
	  } > $@.tmp; \
	  echo "  [SYSBIOSROM] embedded $(SYSBIOS_REAL_SRC) — selectable via ini machine=p65up5 (dev-only)"; \
	else \
	  { printf 'static const unsigned char sysbiosreal_blob[1] = { 0 };\n'; \
	    printf 'static const unsigned int sysbiosreal_blob_len = 0;\n'; \
	  } > $@.tmp; \
	  [ -f "$(SYSBIOS_REAL_SRC)" ] || \
	    echo "  [SYSBIOSROM] $(SYSBIOS_REAL_SRC) absent — machine=p65up5 unavailable"; \
	fi; \
	cmp -s $@.tmp $@ 2>/dev/null && rm -f $@.tmp || mv $@.tmp $@

# IBM VGA 실 ROM (위 ISAVGA_REAL_SRC) — 없으면 길이 0 판.
.PHONY: isavgareal-force
isavgareal-force:
$(ISAVGA_REAL_INC): isavgareal-force | $(BUILDDIR)
	@if [ -f "$(ISAVGA_REAL_SRC)" ]; then \
	  { printf 'static const unsigned char isavgareal_blob[] = {\n'; \
	    tail -c +8193 "$(ISAVGA_REAL_SRC)" | head -c 24576 | xxd -i; \
	    printf '};\n'; \
	    printf 'static const unsigned int isavgareal_blob_len = %d;\n' $$(tail -c +8193 "$(ISAVGA_REAL_SRC)" | head -c 24576 | wc -c); \
	  } > $@.tmp; \
	  echo "  [ISAVGAREAL] embedded $(ISAVGA_REAL_SRC) +0x2000 (vga · video_bios = real)"; \
	else \
	  { printf 'static const unsigned char isavgareal_blob[1] = { 0 };\n'; \
	    printf 'static const unsigned int isavgareal_blob_len = 0;\n'; } > $@.tmp; \
	fi; \
	cmp -s $@.tmp $@ 2>/dev/null && rm -f $@.tmp || mv $@.tmp $@

# Cirrus GD5428 VLB 실 ROM (위 CL5428_REAL_SRC 의 앞 32 KB) — 없으면 길이 0 판.
.PHONY: cl5428real-force
cl5428real-force:
$(CL5428_REAL_INC): cl5428real-force | $(BUILDDIR)
	@if [ -f "$(CL5428_REAL_SRC)" ]; then \
	  { printf 'static const unsigned char cl5428real_blob[] = {\n'; \
	    head -c 32768 "$(CL5428_REAL_SRC)" | xxd -i; \
	    printf '};\n'; \
	    printf 'static const unsigned int cl5428real_blob_len = %d;\n' $$(head -c 32768 "$(CL5428_REAL_SRC)" | wc -c); \
	  } > $@.tmp; \
	  echo "  [CL5428REAL] embedded $(CL5428_REAL_SRC) 32 KB (cirrus_gd5428_vlb · video_bios = real)"; \
	else \
	  { printf 'static const unsigned char cl5428real_blob[1] = { 0 };\n'; \
	    printf 'static const unsigned int cl5428real_blob_len = 0;\n'; } > $@.tmp; \
	fi; \
	cmp -s $@.tmp $@ 2>/dev/null && rm -f $@.tmp || mv $@.tmp $@

# 486 계측 보드 ROM — 64 KB 를 256 KB 이미지 꼭대기에, 아래는 0xFF (위 규칙과 같은 이미지 꼴).
.PHONY: sysbios486-force
sysbios486-force:
$(SYSBIOS_486_INC): sysbios486-force | $(BUILDDIR)
	@pad=""; \
	if [ -f "$(SYSBIOS_486_SRC)" ]; then \
	  sz=$$(wc -c < "$(SYSBIOS_486_SRC)"); \
	  pad="$(BUILDDIR)/sysbios-486-256k.bin"; \
	  case "$$sz" in \
	    65536|131072|262144) head -c $$((262144 - sz)) /dev/zero | tr '\000' '\377' > "$$pad"; \
	            cat "$(SYSBIOS_486_SRC)" >> "$$pad" ;; \
	    *) echo "  [SYSBIOS486] $(SYSBIOS_486_SRC) is $$sz B (need 64K/128K/256K)"; pad="" ;; \
	  esac; \
	fi; \
	if [ -n "$$pad" ]; then \
	  { printf 'static const unsigned char sysbios486_blob[] = {\n'; \
	    xxd -i < "$$pad"; \
	    printf '};\n'; \
	    printf 'static const unsigned int sysbios486_blob_len = %d;\n' $$(wc -c < "$$pad"); \
	  } > $@.tmp; \
	  echo "  [SYSBIOS486] embedded $(SYSBIOS_486_SRC) — machine = vli486sv2g (dev-only)"; \
	else \
	  { printf 'static const unsigned char sysbios486_blob[1] = { 0 };\n'; \
	    printf 'static const unsigned int sysbios486_blob_len = 0;\n'; \
	  } > $@.tmp; \
	  [ -f "$(SYSBIOS_486_SRC)" ] || echo "  [SYSBIOS486] $(SYSBIOS_486_SRC) absent — machine = vli486sv2g unavailable"; \
	fi; \
	cmp -s $@.tmp $@ 2>/dev/null && rm -f $@.tmp || mv $@.tmp $@

# Authored NVRAM seed for the embedded period ROM (cmos_init installs it when
# the ini selects machine = p65up5).  Keyed by ROM basename exactly as the
# ROM itself is chosen, so overriding SYSBIOS_REAL_SRC cannot pair one
# machine's ROM with another machine's CMOS: no match ⇒ empty blob ⇒ the
# virgin-NVRAM path (checksum error + F1 + a second boot), which is what this
# axis did before the seed existed.  A 512 B cmos_data_t; cmos.c validates the
# magic/version rather than trusting the length.
.PHONY: sysbiosnvram-force
sysbiosnvram-force:
$(SYSBIOS_NVRAM_INC): sysbiosnvram-force | $(BUILDDIR)
	@: > $@.tmp; \
	for pair in "sysbiosnvram:$(SYSBIOS_REAL_SRC)" "sysbios486nvram:$(SYSBIOS_486_SRC)"; do \
	  sym=$${pair%%:*}; rom=$$(basename "$${pair#*:}"); rom=$$(echo "$${rom%.*}" | tr 'A-Z' 'a-z'); seed=""; \
	  for cand in resources/nvram/*"$$rom"*.cmos.bin; do \
	    [ -f "$$cand" ] || continue; seed="$$cand"; break; \
	  done; \
	  if [ -n "$$seed" ]; then \
	    { printf 'static const unsigned char %s_blob[] = {\n' $$sym; \
	      xxd -i < "$$seed"; \
	      printf '};\n'; \
	      printf 'static const unsigned int %s_blob_len = %d;\n' $$sym $$(wc -c < "$$seed"); \
	    } >> $@.tmp; \
	    echo "  [SYSBIOSNVRAM] embedded $$seed (authored seed for $$rom)"; \
	  else \
	    { printf 'static const unsigned char %s_blob[1] = { 0 };\n' $$sym; \
	      printf 'static const unsigned int %s_blob_len = 0;\n' $$sym; \
	    } >> $@.tmp; \
	    echo "  [SYSBIOSNVRAM] no authored seed for '$$rom' under resources/nvram/" \
	         "— that ROM starts from a virgin NVRAM (checksum error + F1)"; \
	  fi; \
	done; \
	cmp -s $@.tmp $@ 2>/dev/null && rm -f $@.tmp || mv $@.tmp $@

# SeaVGABIOS ROM image.  Uses the same source tree but a separate
# output directory and config file so it coexists with the main BIOS
# build.  Padded to 64KB (next power of two ≥ the ~40KB native size)
# because PCI ROM BAR sizing protocol requires a power-of-two extent.
# Padding bytes are zero — harmless trailing space beyond the actual
# option-ROM header size byte.
#
# Delegated through a PHONY target for the same reason $(SEABIOS_BIN) is, and it
# was not: naming $(SEAVGABIOS_CFG) as the only prerequisite meant the ROM was
# rebuilt when the CONFIG changed and never when the SOURCE did.  Measured
# 2026-07-28 — touching vgasrc/clext.c left vgabios.bin byte-identical, so an
# edit to the VGA BIOS silently ran the previous ROM.  That is the file class we
# actually edit (the open S3 VBIOS lives in vgasrc/s3virge.c), which makes this
# the worst place in the tree to have had the gap.  SeaBIOS's own make tracks
# its sources and its .config, so the sub-make is the right authority and is a
# no-op when nothing changed.
.PHONY: seavgabios-build
seavgabios-build:
	$(MAKE) -C $(SEABIOS_DIR) OUT=out-vga/ KCONFIG_CONFIG=$(abspath $(SEAVGABIOS_CFG))
$(SEAVGABIOS_BIN): seavgabios-build ;

$(SEAVGABIOS_PADDED): $(SEAVGABIOS_BIN) | $(BUILDDIR)
	cp $< $@
	truncate -s $(SEAVGABIOS_SIZE) $@

ifeq ($(CIRRUS_VBIOS_REAL),1)
# A/B harness: embed the real GD5446 ROM instead of SeaVGABIOS Cirrus.  Uses a
# throwaway padded copy (never clobbers the default $(SEAVGABIOS_PADDED)) and a
# phony force prereq so it always re-embeds while the flag is set.  To switch
# back to the default open build, `rm $(SEAVGABIOS_INC)` (or `make clean`).
.PHONY: seavgabios-force
seavgabios-force:
$(SEAVGABIOS_INC): seavgabios-force | $(BUILDDIR)
	@if [ ! -f $(CIRRUS_VBIOS_REAL_SRC) ]; then \
	  echo "  [SEAVGABIOS] CIRRUS_VBIOS_REAL=1 but $(CIRRUS_VBIOS_REAL_SRC) absent"; exit 1; \
	fi
	@cp $(CIRRUS_VBIOS_REAL_SRC) $(BUILDDIR)/vgabios-real-64k.bin; \
	truncate -s $(SEAVGABIOS_SIZE) $(BUILDDIR)/vgabios-real-64k.bin; \
	{ printf '__attribute__((aligned(4096))) static const unsigned char seavgabios_blob[] = {\n'; \
	  xxd -i < $(BUILDDIR)/vgabios-real-64k.bin; \
	  printf '};\n'; \
	  printf 'static const unsigned int seavgabios_blob_len = %d;\n' $(SEAVGABIOS_SIZE); \
	} > $@.tmp; \
	echo "  [SEAVGABIOS] embedded REAL $(CIRRUS_VBIOS_REAL_SRC) (A/B run — dev-only, not shipped)"; \
	cmp -s $@.tmp $@ 2>/dev/null && rm -f $@.tmp || mv $@.tmp $@
else
$(SEAVGABIOS_INC): $(SEAVGABIOS_PADDED) | $(BUILDDIR)
	printf '__attribute__((aligned(4096))) static const unsigned char seavgabios_blob[] = {\n' > $@
	xxd -i < $(SEAVGABIOS_PADDED) >> $@
	printf '};\n' >> $@
	printf 'static const unsigned int seavgabios_blob_len = %d;\n' \
	      $$(wc -c < $(SEAVGABIOS_PADDED)) >> $@
endif

# S3 ViRGE/DX VBIOS blob → C array, padded to the 64KB option-ROM slot like
# seavgabios.inc.  Default source = our open s3virge VGABIOS build;
# S3VBIOS_REAL=1 embeds the real 86c375 ROM instead (A/B harness — requires
# the gitignored 86Box rom set).  The s3vbios-force prereq keeps the
# REAL/open switch honest across incremental builds (the recipe only
# rewrites the .inc when the content actually changes).
# PHONY-delegated like seavgabios-build above, and for the identical reason —
# this ROM is BUILT FROM vgasrc/s3virge.c, the file the open-VBIOS work edits,
# and a .config-only prerequisite never noticed.
.PHONY: s3vbios-build
s3vbios-build:
	$(MAKE) -C $(SEABIOS_DIR) OUT=out-vga-s3/ KCONFIG_CONFIG=$(abspath $(S3VBIOS_CFG))
$(S3VBIOS_BIN): s3vbios-build ;

.PHONY: s3vbios-force
s3vbios-force:
ifeq ($(S3VBIOS_REAL),1)
$(S3VBIOS_INC): s3vbios-force | $(BUILDDIR)
	@if [ ! -f $(S3VBIOS_REAL_SRC) ]; then \
	  echo "  [S3VBIOS] S3VBIOS_REAL=1 but $(S3VBIOS_REAL_SRC) absent"; exit 1; \
	fi
	@cp $(S3VBIOS_REAL_SRC) $(BUILDDIR)/s3vbios-64k.bin; \
	truncate -s $(S3VBIOS_SIZE) $(BUILDDIR)/s3vbios-64k.bin; \
	{ printf '__attribute__((aligned(4096))) static const unsigned char s3vbios_blob[] = {\n'; \
	  xxd -i < $(BUILDDIR)/s3vbios-64k.bin; \
	  printf '};\n'; \
	  printf 'static const unsigned int s3vbios_blob_len = %d;\n' $(S3VBIOS_SIZE); \
	} > $@.tmp; \
	echo "  [S3VBIOS] embedded REAL $(S3VBIOS_REAL_SRC) (A/B run — dev-only, not shipped)"; \
	cmp -s $@.tmp $@ 2>/dev/null && rm -f $@.tmp || mv $@.tmp $@
else
$(S3VBIOS_INC): $(S3VBIOS_BIN) s3vbios-force | $(BUILDDIR)
	@cp $(S3VBIOS_BIN) $(BUILDDIR)/s3vbios-64k.bin; \
	truncate -s $(S3VBIOS_SIZE) $(BUILDDIR)/s3vbios-64k.bin; \
	{ printf '__attribute__((aligned(4096))) static const unsigned char s3vbios_blob[] = {\n'; \
	  xxd -i < $(BUILDDIR)/s3vbios-64k.bin; \
	  printf '};\n'; \
	  printf 'static const unsigned int s3vbios_blob_len = %d;\n' $(S3VBIOS_SIZE); \
	} > $@.tmp; \
	echo "  [S3VBIOS] embedded open s3virge VGABIOS ($(S3VBIOS_BIN))"; \
	cmp -s $@.tmp $@ 2>/dev/null && rm -f $@.tmp || mv $@.tmp $@
endif

# S3 Trio64 open VBIOS blob → C array, padded to the 64KB option-ROM slot.
# PHONY-delegated for the same reason the two above are: the ROM is BUILT FROM
# vgasrc/s3trio64.c and a .config-only prerequisite would never notice a source
# edit.  No REAL= switch here — the real Trio64 ROM is selectable at RUN time
# from the ini (`video_bios = real`, $(TRIO64_REAL_INC)), so the A/B needs no
# rebuild.  The ViRGE now has the same run-time knob ($(VIRGE_REAL_INC)); its
# S3VBIOS_REAL=1 build switch is kept only because scenarios still name it.
.PHONY: trio64vbios-build
trio64vbios-build:
	$(MAKE) -C $(SEABIOS_DIR) OUT=out-vga-trio64/ KCONFIG_CONFIG=$(abspath $(TRIO64VBIOS_CFG))
$(TRIO64VBIOS_BIN): trio64vbios-build ;

$(TRIO64VBIOS_INC): $(TRIO64VBIOS_BIN) trio64vbios-build | $(BUILDDIR)
	@cp $(TRIO64VBIOS_BIN) $(BUILDDIR)/trio64vbios-64k.bin; \
	truncate -s $(SEAVGABIOS_SIZE) $(BUILDDIR)/trio64vbios-64k.bin; \
	{ printf '__attribute__((aligned(4096))) static const unsigned char trio64vbios_blob[] = {\n'; \
	  xxd -i < $(BUILDDIR)/trio64vbios-64k.bin; \
	  printf '};\n'; \
	  printf 'static const unsigned int trio64vbios_blob_len = %d;\n' $(SEAVGABIOS_SIZE); \
	} > $@.tmp; \
	echo "  [TRIO64VBIOS] embedded open s3trio64 VGABIOS ($(TRIO64VBIOS_BIN))"; \
	cmp -s $@.tmp $@ 2>/dev/null && rm -f $@.tmp || mv $@.tmp $@

# Voodoo3 open VBIOS blob — the same shape (+ the image's own size: the ROM BAR decodes 32 KB when it fits).
.PHONY: bnsvbios-build
bnsvbios-build:
	$(MAKE) -C $(SEABIOS_DIR) OUT=out-vga-banshee/ KCONFIG_CONFIG=$(abspath $(BNSVBIOS_CFG))
$(BNSVBIOS_BIN): bnsvbios-build ;

$(BNSVBIOS_INC): $(BNSVBIOS_BIN) bnsvbios-build | $(BUILDDIR)
	@cp $(BNSVBIOS_BIN) $(BUILDDIR)/bnsvbios-64k.bin; \
	truncate -s $(SEAVGABIOS_SIZE) $(BUILDDIR)/bnsvbios-64k.bin; \
	{ printf '__attribute__((aligned(4096))) static const unsigned char bnsvbios_blob[] = {\n'; \
	  xxd -i < $(BUILDDIR)/bnsvbios-64k.bin; \
	  printf '};\n'; \
	  printf 'static const unsigned int bnsvbios_blob_len = %d;\n' $(SEAVGABIOS_SIZE); \
	  printf 'static const unsigned int bnsvbios_image_len = %d;\n' $$(stat -c %s $(BNSVBIOS_BIN)); \
	} > $@.tmp; \
	echo "  [BNSVBIOS] embedded open Voodoo3 VGABIOS ($(BNSVBIOS_BIN), $$(stat -c %s $(BNSVBIOS_BIN)) B)"; \
	cmp -s $@.tmp $@ 2>/dev/null && rm -f $@.tmp || mv $@.tmp $@

# «기본 카드» 의 VBIOS blob — 위와 같은 꼴 (소스 편집을 놓치지 않게 PHONY 위임).
.PHONY: stdvbios-build
stdvbios-build:
	$(MAKE) -C $(SEABIOS_DIR) OUT=out-vga-bochs/ KCONFIG_CONFIG=$(abspath $(STDVBIOS_CFG))
$(STDVBIOS_BIN): stdvbios-build ;

$(STDVBIOS_INC): $(STDVBIOS_BIN) stdvbios-build | $(BUILDDIR)
	@cp $(STDVBIOS_BIN) $(BUILDDIR)/stdvbios-64k.bin; \
	truncate -s $(SEAVGABIOS_SIZE) $(BUILDDIR)/stdvbios-64k.bin; \
	{ printf '__attribute__((aligned(4096))) static const unsigned char stdvbios_blob[] = {\n'; \
	  xxd -i < $(BUILDDIR)/stdvbios-64k.bin; \
	  printf '};\n'; \
	  printf 'static const unsigned int stdvbios_blob_len = %d;\n' $(SEAVGABIOS_SIZE); \
	} > $@.tmp; \
	echo "  [STDVBIOS] embedded SeaVGABIOS Bochs std-VGA ($(STDVBIOS_BIN))"; \
	cmp -s $@.tmp $@ 2>/dev/null && rm -f $@.tmp || mv $@.tmp $@

# §v2 — bochs-display · virtio-vga VBIOS blobs (the STDVBIOS pattern).
.PHONY: dispvbios-build viovbios-build
dispvbios-build:
	$(MAKE) -C $(SEABIOS_DIR) OUT=out-vga-display/ KCONFIG_CONFIG=$(abspath $(DISPVBIOS_CFG))
$(DISPVBIOS_BIN): dispvbios-build ;
$(DISPVBIOS_INC): $(DISPVBIOS_BIN) dispvbios-build | $(BUILDDIR)
	@cp $(DISPVBIOS_BIN) $(BUILDDIR)/dispvbios-64k.bin; \
	truncate -s $(SEAVGABIOS_SIZE) $(BUILDDIR)/dispvbios-64k.bin; \
	{ printf '__attribute__((aligned(4096))) static const unsigned char dispvbios_blob[] = {\n'; \
	  xxd -i < $(BUILDDIR)/dispvbios-64k.bin; \
	  printf '};\n'; \
	  printf 'static const unsigned int dispvbios_blob_len = %d;\n' $(SEAVGABIOS_SIZE); \
	} > $@.tmp; \
	echo "  [DISPVBIOS] embedded SeaVGABIOS bochs-display ($(DISPVBIOS_BIN))"; \
	cmp -s $@.tmp $@ 2>/dev/null && rm -f $@.tmp || mv $@.tmp $@
viovbios-build:
	$(MAKE) -C $(SEABIOS_DIR) OUT=out-vga-virtio/ KCONFIG_CONFIG=$(abspath $(VIOVBIOS_CFG))
$(VIOVBIOS_BIN): viovbios-build ;
$(VIOVBIOS_INC): $(VIOVBIOS_BIN) viovbios-build | $(BUILDDIR)
	@cp $(VIOVBIOS_BIN) $(BUILDDIR)/viovbios-64k.bin; \
	truncate -s $(SEAVGABIOS_SIZE) $(BUILDDIR)/viovbios-64k.bin; \
	{ printf '__attribute__((aligned(4096))) static const unsigned char viovbios_blob[] = {\n'; \
	  xxd -i < $(BUILDDIR)/viovbios-64k.bin; \
	  printf '};\n'; \
	  printf 'static const unsigned int viovbios_blob_len = %d;\n' $(SEAVGABIOS_SIZE); \
	} > $@.tmp; \
	echo "  [VIOVBIOS] embedded SeaVGABIOS virtio-vga ($(VIOVBIOS_BIN))"; \
	cmp -s $@.tmp $@ 2>/dev/null && rm -f $@.tmp || mv $@.tmp $@
# §x3 — VMware SVGA II VBIOS blob (the STDVBIOS pattern).
.PHONY: vmsvbios-build
vmsvbios-build:
	$(MAKE) -C $(SEABIOS_DIR) OUT=out-vga-vmware/ KCONFIG_CONFIG=$(abspath $(VMSVBIOS_CFG))
$(VMSVBIOS_BIN): vmsvbios-build ;
$(VMSVBIOS_INC): $(VMSVBIOS_BIN) vmsvbios-build | $(BUILDDIR)
	@cp $(VMSVBIOS_BIN) $(BUILDDIR)/vmsvbios-64k.bin; \
	truncate -s $(SEAVGABIOS_SIZE) $(BUILDDIR)/vmsvbios-64k.bin; \
	{ printf '__attribute__((aligned(4096))) static const unsigned char vmsvbios_blob[] = {\n'; \
	  xxd -i < $(BUILDDIR)/vmsvbios-64k.bin; \
	  printf '};\n'; \
	  printf 'static const unsigned int vmsvbios_blob_len = %d;\n' $(SEAVGABIOS_SIZE); \
	} > $@.tmp; \
	echo "  [VMSVBIOS] embedded SeaVGABIOS VMware SVGA II ($(VMSVBIOS_BIN))"; \
	cmp -s $@.tmp $@ 2>/dev/null && rm -f $@.tmp || mv $@.tmp $@

# ISA 판 기본 카드 VBIOS (위 ISAVBIOS_CFG).
.PHONY: isavbios-build
isavbios-build:
	$(MAKE) -C $(SEABIOS_DIR) OUT=out-vga-isa/ KCONFIG_CONFIG=$(abspath $(ISAVBIOS_CFG))
$(ISAVBIOS_BIN): isavbios-build ;

$(ISAVBIOS_INC): $(ISAVBIOS_BIN) isavbios-build | $(BUILDDIR)
	@{ printf '__attribute__((aligned(4096))) static const unsigned char isavbios_blob[] = {\n'; \
	  xxd -i < $(ISAVBIOS_BIN); \
	  printf '};\n'; \
	  printf 'static const unsigned int isavbios_blob_len = %d;\n' $$(wc -c < $(ISAVBIOS_BIN)); \
	} > $@.tmp; \
	echo "  [ISAVBIOS] embedded SeaVGABIOS ISA std-VGA ($(ISAVBIOS_BIN))"; \
	cmp -s $@.tmp $@ 2>/dev/null && rm -f $@.tmp || mv $@.tmp $@

# ISA/VLB 판 Cirrus VBIOS (위 CLISAVBIOS_CFG) — cirrus_gd5428_vlb 의 기본 (open) 펌웨어.
.PHONY: clisavbios-build
clisavbios-build:
	$(MAKE) -C $(SEABIOS_DIR) OUT=out-vga-cl-isa/ KCONFIG_CONFIG=$(abspath $(CLISAVBIOS_CFG))
$(CLISAVBIOS_BIN): clisavbios-build ;

$(CLISAVBIOS_INC): $(CLISAVBIOS_BIN) clisavbios-build | $(BUILDDIR)
	@{ printf '__attribute__((aligned(4096))) static const unsigned char clisavbios_blob[] = {\n'; \
	  xxd -i < $(CLISAVBIOS_BIN); \
	  printf '};\n'; \
	  printf 'static const unsigned int clisavbios_blob_len = %d;\n' $$(wc -c < $(CLISAVBIOS_BIN)); \
	} > $@.tmp; \
	echo "  [CLISAVBIOS] embedded SeaVGABIOS Cirrus ISA/VLB ($(CLISAVBIOS_BIN))"; \
	cmp -s $@.tmp $@ 2>/dev/null && rm -f $@.tmp || mv $@.tmp $@

# DSL → proc 방출 함수.  컴파일러(tools/dslc/) 가 바뀌어도 다시 돈다 — 검사기가 곧
# 산출물의 일부이므로 «검사기가 바뀌면 재검사» 여야 한다.
# ★헤더 — `include` 로 끌려간다.  이게 바뀌면 **모든** 셰이프가 다시 나야
#   하므로 컴파일러 소스와 같은 자리에 둔다 (안 그러면 조용히 묵은 산출물이
#   남는다 — 이 프로젝트가 여러 번 당한 자리다).
DSL_PRELUDE = src/guest/cpu/x86/jit/dsl/prelude.dsl \
              src/guest/cpu/x86/jit/dsl/types.dsl \
              src/guest/cpu/x86/jit/dsl/places.dsl \
              src/guest/cpu/x86/jit/dsl/flagbits.dsl \
              src/guest/cpu/x86/jit/dsl/priv.dsl
DSLC_SRCS = $(wildcard tools/dslc/*.py) tools/dslc.py $(DSL_PRELUDE)
$(DSL_SIGVOCAB): $(DSLC_SRCS) | $(BUILDDIR)
	python3 tools/dslc.py src/guest/cpu/x86/jit/dsl/prelude.dsl \
	        --out-sigvocab $@ --check-only --quiet

$(DSL_ALU2_EMIT): $(DSL_ALU2_SRC) $(DSLC_SRCS) | $(BUILDDIR)
	python3 tools/dslc.py $< --out-emit $(DSL_ALU2_EMIT)

$(DSL_UNARY_EMIT): $(DSL_UNARY_SRC) $(DSLC_SRCS) | $(BUILDDIR)
	python3 tools/dslc.py $< --out-emit $(DSL_UNARY_EMIT)

$(DSL_STRING_EMIT): $(DSL_STRING_SRC) $(DSLC_SRCS) | $(BUILDDIR)
	python3 tools/dslc.py $< --out-emit $(DSL_STRING_EMIT)

$(DSL_DIV_EMIT): $(DSL_DIV_SRC) $(DSLC_SRCS) | $(BUILDDIR)
	python3 tools/dslc.py $< --out-emit $(DSL_DIV_EMIT)

$(DSL_STRIO_EMIT): $(DSL_STRIO_SRC) $(DSLC_SRCS) | $(BUILDDIR)
	python3 tools/dslc.py $< --out-emit $(DSL_STRIO_EMIT)

$(DSL_FRAME_EMIT): $(DSL_FRAME_SRC) $(DSLC_SRCS) | $(BUILDDIR)
	python3 tools/dslc.py $< --out-emit $(DSL_FRAME_EMIT)

$(DSL_SEGLOAD_EMIT): $(DSL_SEGLOAD_SRC) $(DSLC_SRCS) | $(BUILDDIR)
	python3 tools/dslc.py $< --out-emit $(DSL_SEGLOAD_EMIT)

$(DSL_STACK_EMIT): $(DSL_STACK_SRC) $(DSLC_SRCS) | $(BUILDDIR)
	python3 tools/dslc.py $< --out-emit $(DSL_STACK_EMIT)

$(DSL_BCD_EMIT): $(DSL_BCD_SRC) $(DSLC_SRCS) | $(BUILDDIR)
	python3 tools/dslc.py $< --out-emit $(DSL_BCD_EMIT)

$(DSL_MEMSLOW_EMIT): $(DSL_MEMSLOW_SRC) $(DSLC_SRCS) | $(BUILDDIR)
	python3 tools/dslc.py $< --out-emit $(DSL_MEMSLOW_EMIT)

$(DSL_SYSF_EMIT): $(DSL_SYSF_SRC) $(DSLC_SRCS) | $(BUILDDIR)
	python3 tools/dslc.py $< --out-emit $(DSL_SYSF_EMIT)

$(DSL_SYSD_EMIT): $(DSL_SYSD_SRC) $(DSLC_SRCS) | $(BUILDDIR)
	python3 tools/dslc.py $< --out-emit $(DSL_SYSD_EMIT)

$(DSL_FLOW_EMIT): $(DSL_FLOW_SRC) $(DSLC_SRCS) | $(BUILDDIR)
	python3 tools/dslc.py $< --out-emit $(DSL_FLOW_EMIT)


$(DSL_MONO_CHECKED): $(DSL_ALL_SRCS) $(DSLC_SRCS) tools/dslc-mono-check.py | $(BUILDDIR)
	@python3 tools/dslc-mono-check.py
	@touch $@


# Generated config header — regenerated on EVERY make, replaced only when its
# contents differ.  ★Not `: $(CONFIG)`: that keys on the ini's mtime, so switching
# to an ini OLDER than the header silently kept the previous ini's values
# (CFG_GUEST_SMP → fw_cfg).  The cmp keeps the mtime when nothing changed, so an
# ini edit or switch recompiles fw_cfg.o (its only includer) and nothing else.
.PHONY: generated-config-force
generated-config-force:
$(GENERATED_CONFIG_H): generated-config-force | $(BUILDDIR)
	@tools/config.py dump-header $(CONFIG) > $@.tmp
	@cmp -s $@.tmp $@ && rm -f $@.tmp || { mv $@.tmp $@; echo "  [CONFIG] $@ <- $(CONFIG)"; }

# DSDT compile chain: cpp (macro expansion) → IASL (ASL → AML) → xxd
# (AML → C array).  The aml byte array gets pulled into acpi_build.c.
$(DSDT_AML_H): $(DSDT_SRC) | $(BUILDDIR)
	cpp -P -x c $(DSDT_SRC) > $(BUILDDIR)/dsdt.dsl.i
	iasl -p $(BUILDDIR)/dsdt $(BUILDDIR)/dsdt.dsl.i
	cd $(BUILDDIR) && xxd -i dsdt.aml > dsdt_aml.h

# (-Wa,--divide: i686-elf gas — the Windows CROSS_PREFIX — reads «/» as a comment; Linux gas takes the flag as is)
$(KVMVAPIC_INC): $(KVMVAPIC_DIR)/kvmvapic.S $(KVMVAPIC_DIR)/flat.lds $(KVMVAPIC_DIR)/signrom.py | $(BUILDDIR)
	$(CROSS_PREFIX)gcc -m32 -fno-pie -Wa,--divide -c -x assembler-with-cpp -o $(BUILDDIR)/kvmvapic.o $(KVMVAPIC_DIR)/kvmvapic.S
	$(CROSS_PREFIX)ld -m elf_i386 -nostdlib --build-id=none -T $(KVMVAPIC_DIR)/flat.lds -s -o $(BUILDDIR)/kvmvapic.img $(BUILDDIR)/kvmvapic.o
	$(CROSS_PREFIX)objcopy -O binary -j .text $(BUILDDIR)/kvmvapic.img $(BUILDDIR)/kvmvapic.raw
	python3 $(KVMVAPIC_DIR)/signrom.py $(BUILDDIR)/kvmvapic.raw $(BUILDDIR)/kvmvapic.bin
	@{ printf 'static const unsigned char kvmvapic_blob[] = {\n'; \
	  xxd -i < $(BUILDDIR)/kvmvapic.bin; \
	  printf '};\n'; \
	  printf 'static const unsigned int kvmvapic_blob_len = %d;\n' $$(wc -c < $(BUILDDIR)/kvmvapic.bin); \
	} > $@

$(DSDT_I845_AML_H): $(DSDT_I845_SRC) src/guest/pci/board_i845.inc | $(BUILDDIR)
	cpp -P -x c $(DSDT_I845_SRC) > $(BUILDDIR)/dsdt_i845.dsl.i
	iasl -p $(BUILDDIR)/dsdt_i845 $(BUILDDIR)/dsdt_i845.dsl.i
	cd $(BUILDDIR) && xxd -i dsdt_i845.aml > dsdt_i845_aml.h


clean:  ## build: delete build/, runs and caches included
	rm -rf $(BUILDDIR)

# Dev build (our custom-built FreeDOS kernel, separate image — the freedos-dev library disk)
DEV_DISK_IMG	= experiments/lib/freedos-dev.img

# Build the FreeDOS kernel from tools/disks/freedos-dev/kernel → experiments/lib/freedos-dev.img
freedos: $(DEV_DISK_IMG)

freedos-clean:
	tools/disks/freedos-dev/build-kernel.sh --clean

# ---- Library disks: «one folder = one disk» -------------------------------
# docs/platform/DESIGN-MEDIA-LIBRARY.md §만드는 규칙.  Every disk is
#   experiments/lib/<name>/   its content, as is (top-level «__*» = materials, not on the disk)
#   experiments/lib/<name>.img   the built image, beside it
#   tools/disks/<name>/       optional, tracked: disk.ini (kind / size / label / build / inputs)
# and ONE rule bakes them all (tools/disks/build-disk.sh) — adding a disk touches no Makefile
# line.  An ini attaches one with `disk = <name>`; config.py build-deps lists those images as
# launch prerequisites.
#
# Content stamp, not the file list: make decides by MTIME, and media copied out of an archive
# keeps its HISTORICAL mtime (a 1996 driver disk looks older than an already-built image, so
# it would never land), while a removed file or a non-matching name went undetected entirely.
# build-disk.sh --stamp hashes path + size + mtime of every file; the stamp file is rewritten
# (mtime bumps) only when that changes, so add / remove / resize / edit all rebuild.
.PHONY: libstamp-force
libstamp-force:

LIB_DISKS     := $(shell tools/disks/build-disk.sh --list 2>/dev/null)
LIB_DISK_IMGS := $(LIB_DISKS:%=experiments/lib/%.img)
DISK_STAMPS   := $(BUILDDIR)/disk-stamps

$(DISK_STAMPS)/%.stamp: libstamp-force
	@mkdir -p $(@D); sig=$$(tools/disks/build-disk.sh --stamp $*); \
	  if [ ! -f $@ ] || [ "$$(cat $@)" != "$$sig" ]; then \
	    printf '%s\n' "$$sig" > $@; echo "  [LIB-STAMP] $* changed -> rebuild"; fi

$(LIB_DISK_IMGS): experiments/lib/%.img: $(DISK_STAMPS)/%.stamp tools/disks/build-disk.sh
	tools/disks/build-disk.sh $*

.PHONY: lib-disks doskit
lib-disks: $(LIB_DISK_IMGS)  ## build: bake every asset folder of experiments/lib into a disk image
doskit: experiments/lib/doskit.img

# SETUPCFG.COM — the MS-DOS boot-menu writer doskit carries (tools/disks/doskit/build.sh
# installs it into the folder).
$(BUILDDIR)/doskit/setupcfg.o: tools/doskit/setupcfg.c | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc -q -0 -bt=dos -ms -fr=$@.err -fo=$@ $<
$(BUILDDIR)/doskit/SETUPCFG.COM: $(BUILDDIR)/doskit/setupcfg.o
	$(WATCOM_ENV) wlink option quiet system com file $< name $@

# Debug-asset hygiene, both directions: assets no .ini references any more, and prose
# naming assets that no longer exist.  Both accumulate silently — a master outlives the
# throwaway .ini that gave it meaning, and notes outlive the master they cite — and
# nothing reports either.  Run it after deleting a repro.  Reports only
# (see tools/asset-check.sh).
asset-check:  ## check: disk masters no ini uses, and inis whose master is gone
	@tools/asset-check.sh

# Masters and their snapshots live off the repo disk, under $(OSA_ENV_DIR)
# (osa-paths.conf is the one definition).  experiments/<d> is a symlink to
# $(OSA_ENV_DIR)/<d>, derived from that value here — so ini/tools keep their
# portable experiments/... paths.  The list is OSA_ENV_LINKS in tools/osa-paths.sh.
# env-link refuses to replace a real directory (that would hide its contents).
include osa-paths.conf
-include osa-paths.local.conf
.PHONY: env-link env-check
env-link:  ## setup: keep big assets on another disk (osa-paths.conf)
	@[ -n "$(OSA_ENV_DIR)" ] || { echo "env-link: no OSA_ENV_DIR — put OSA_ENV_DIR=/your/data/folder in osa-paths.local.conf first (osa-paths.conf)" >&2; exit 1; }
	@for d in $$(bash -c '. tools/osa-paths.sh && echo $$OSA_ENV_LINKS'); do \
	  if [ -e experiments/$$d ] && [ ! -L experiments/$$d ]; then \
	    echo "env-link: experiments/$$d is a real directory — move its contents to $(OSA_ENV_DIR)/$$d first" >&2; exit 1; fi; \
	  mkdir -p $(OSA_ENV_DIR)/$$d && ln -sfn $(OSA_ENV_DIR)/$$d experiments/$$d && \
	  echo "env-link: experiments/$$d -> $(OSA_ENV_DIR)/$$d"; done
env-check:
	@bash -c '. tools/osa-paths.sh && osa_env_check' && echo "env-check: experiments/ $(if $(OSA_ENV_DIR),links -> $(OSA_ENV_DIR) )OK"

# Layer 2 in-guest test .COMs — OpenWatcom 16-bit tiny model.  Each
# test/<NAME>.c compiles to build/tests/<NAME>.o, links against the
# shared test_lib.o (LOG / BREAK / hex/dec formatters) into a .COM
# that runs from a DOS prompt and reports via 0xE9 / 0x8A00 to the
# host.  Shared lib + per-test pattern lets new tests add a single
# .c file under tools/tests/ — no Makefile edit needed for the .com
# build itself; the per-test fixture rule still has to be authored.
WATCOM_ENV	= WATCOM=$(CURDIR)/tools/watcom \
		  PATH=$(CURDIR)/tools/watcom/binl64:$(CURDIR)/tools/watcom/binl:$(CURDIR)/tools/watcom/binnt64:$(CURDIR)/tools/watcom/binnt:$$PATH \
		  INCLUDE=$(CURDIR)/tools/watcom/h

TEST_LIB_H	:= tools/tests/test_lib.h

# GENERATED test headers must stay explicit prerequisites.  Auto-dependencies
# (TEST_DEPFLAGS below) are written BY a compile, so on a clean tree there is no
# .d yet and nothing would create a header that does not exist — the first build
# would fail, or worse, compile against a stale committed copy.  Every test
# object gets them; they are generated once and the pattern rule still builds
# only the objects actually asked for.
TEST_GEN_HDRS	:= tools/tests/device/scen_catalog.h

# Per-object header dependencies for the DOS test binaries, written by wcc -ad
# (see TEST_DEPFLAGS).  Same contract as vmm.mk's -MMD/-include for the app:
# any header edit rebuilds exactly the objects that included it.  $(wildcard) is
# a parse-time snapshot, which is correct — a .d that does not exist yet belongs
# to an object that has not been built yet, and that object will be compiled
# regardless.
TEST_DEPS := $(wildcard $(BUILDDIR)/tests/*.d)
-include $(TEST_DEPS)

# Test sources live in per-category subdirs: device/ (device verifiers) and
# cpu/<mode>/ (CPU verifiers split by guest mode — real/pm/v86/boundary), plus
# the shared test_lib.{c,h} at the top.  The .o names stay flat under
# build/tests/, so vpath lets the single pattern rule find each source wherever
# it lives.  Include search: tools/tests (test_lib.h) + cpu/common (shared
# testcpu_common.h / testcpu_engine.h) + the source's own dir $(<D) (for a CPU
# test's co-located generated testcpu_table_*.inc).
TEST_SRCDIRS	:= tools/tests tools/tests/device tools/tests/cpu/real \
		   tools/tests/cpu/pm tools/tests/cpu/v86 tools/tests/cpu/boundary \
		   tools/tests/perf
vpath %.c $(TEST_SRCDIRS)
TEST_INC	= -i=tools/tests -i=tools/tests/cpu/common -i=tools/tests/cpu/shared -i=$(<D)

# Automatic per-object header dependencies, the wcc spelling of gcc's -MMD that
# vmm.mk already uses for the app.  -ad writes a make-style .d naming every
# header the TU actually included; -adt names the target, -add pins the first
# prerequisite to the real source path (wcc otherwise writes the basename and
# leaves make to find it through vpath), -adfs forces '/' separators.
#
# This REPLACES a hand-written list of "which test object depends on which
# shared header", and it replaces it because that list had already drifted:
# svgaback.o was declared to depend on vga_pat.h and vga_stab.h while the source
# also included vga_rep.h, vga_dump.h and vga_hold.h.  Editing one of those three
# would have compiled nothing and left the verifier comparing yesterday's binary
# against today's oracle — the exact failure the fixture stamp below exists to
# stop, one layer further up.  A list a human maintains is a list that drifts;
# the compiler already knows the answer, so ask it.
TEST_DEPFLAGS = -adfs -ad=$@.d -adt=$@ -add=$<

# wcc has no -MP, so add the phony targets by hand: without them, DELETING a
# header leaves every stale .d naming a file with no rule and make refuses to
# build anything until the .d files are removed.
define test_dep_phony
@sed -e 's/^[^:]*: *//' -e 's/[[:space:]]\{1,\}/\n/g' $@.d | sed -e '/^$$/d' -e 's/$$/:/' > $@.d.tmp
@cat $@.d.tmp >> $@.d && rm -f $@.d.tmp
endef

# -fr=$@.err: wcc writes a diagnostics file next to the CWD unless told
# otherwise, so a build with warnings litters the project root with one .err per
# translation unit.  Keeping them beside the object keeps the diagnostics (they
# are the only place wcc's warnings survive a -q build) without the mess.
$(BUILDDIR)/tests/%.o: %.c $(TEST_LIB_H) $(TEST_GEN_HDRS) | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc -q -0 -bt=dos -ms $(TEST_INC) $(TEST_DEPFLAGS) -fr=$@.err -fo=$@ $<
	$(test_dep_phony)

# imulsem exercises IMUL 2/3-피연산자, whose encodings are 386 (0F AF) and 186
# (69/6B) — the shared -0 8086 codegen cannot emit either.  Compiling at -3 also
# buys width 4, which shiftsem could not reach (그 미결을 여기서 닫는다).
$(BUILDDIR)/tests/imulsem.o: tools/tests/cpu/real/imulsem.c $(TEST_LIB_H) $(TEST_GEN_HDRS) | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc -q -3 -bt=dos -ms $(TEST_INC) $(TEST_DEPFLAGS) -fr=$@.err -fo=$@ $<
	$(test_dep_phony)

# mulsem: 폭 4 의 1-피연산자 곱을 재려면 32비트 폼이 든다 — imulsem 과 같은 이유로 -3.
$(BUILDDIR)/tests/mulsem.o: tools/tests/cpu/real/mulsem.c $(TEST_LIB_H) $(TEST_GEN_HDRS) | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc -q -3 -bt=dos -ms $(TEST_INC) $(TEST_DEPFLAGS) -fr=$@.err -fo=$@ $<
	$(test_dep_phony)

# sxsem: CWDE/CDQ 는 386 명령이다 — imulsem·mulsem 과 같은 이유로 -3.
$(BUILDDIR)/tests/sxsem.o: tools/tests/cpu/real/sxsem.c $(TEST_LIB_H) $(TEST_GEN_HDRS) | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc -q -3 -bt=dos -ms $(TEST_INC) $(TEST_DEPFLAGS) -fr=$@.err -fo=$@ $<
	$(test_dep_phony)

# 성능 케이스 커널 (docs/cpu/DESIGN-PERF-CASES.md) — 당대 «최적화된» 386 코드 모양이 목적이라 -3 -ox 에서 인라인
# 확장(`e`)만 뺀 -obmilr -s: `e` 는 호출 커널(lcall)의 call 을 없앴다.
$(BUILDDIR)/tests/perfr.o: tools/tests/perf/perfr.c tools/tests/perf/perf_lib.h $(TEST_LIB_H) | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc -q -3 -fp3 -fpi87 -obmilr -s -bt=dos -ms $(TEST_INC) $(TEST_DEPFLAGS) -fr=$@.err -fo=$@ $<
	$(test_dep_phony)

# V86 전환 단가 (tools/tests/perf/v86cost.c) — RDTSC 를 32 비트 레지스터로 받는다 → -3.
$(BUILDDIR)/tests/v86cost.o: tools/tests/perf/v86cost.c tools/tests/perf/perf_lib.h $(TEST_LIB_H) | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc -q -3 -s -bt=dos -ms $(TEST_INC) $(TEST_DEPFLAGS) -fr=$@.err -fo=$@ $<
	$(test_dep_phony)

# PM32 판 — 같은 perfr.c 를 wcc386 + DOS/4GW 로 (flat, 레지스터 호출, 인라인 확장만 뺀 -ox).
$(BUILDDIR)/tests/perfp.exe: tools/tests/perf/perfr.c tools/tests/perf/perf_lib.h | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc386 -q -3r -fp3 -fpi87 -obmilr -s -bt=dos -mf -i=tools/tests/perf -fr=$(@D)/perfp.o.err -fo=$(@D)/perfp.o $<
	$(WATCOM_ENV) wlink option quiet system dos4g file $(@D)/perfp.o name $@

# Win32 판 — 같은 perfr.c 를 같은 wcc386 플래그로, 대상만 nt (Win95 위 링 3 콘솔 앱 — PERFW.EXE).  커널 기계어는 PERFP 와
#   같고 «환경» 만 다르다 (DOS/4GW 링 0 평탄 ↔ Win95 링 3 · 문맥 전환 · 타이머).  VGA·포트·z0chk·nf 는 빠진다.
$(BUILDDIR)/tests/perfw.exe: tools/tests/perf/perfr.c tools/tests/perf/perf_lib.h | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc386 -q -3r -fp3 -fpi87 -obmilr -s -bt=nt -mf -i=tools/tests/perf -i=tools/watcom/h/nt -fr=$(@D)/perfw.o.err -fo=$(@D)/perfw.o $<
	$(WATCOM_ENV) wlink option quiet system nt file $(@D)/perfw.o name $@

# xchgsem: 32비트 XCHG 폼이 386 명령이다 — sxsem 과 같은 이유로 -3.
$(BUILDDIR)/tests/xchgsem.o: tools/tests/cpu/real/xchgsem.c $(TEST_LIB_H) $(TEST_GEN_HDRS) | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc -q -3 -bt=dos -ms $(TEST_INC) $(TEST_DEPFLAGS) -fr=$@.err -fo=$@ $<
	$(test_dep_phony)

# setsem: SETcc 는 386 명령이다 — sxsem 과 같은 이유로 -3.
$(BUILDDIR)/tests/setsem.o: tools/tests/cpu/real/setsem.c $(TEST_LIB_H) $(TEST_GEN_HDRS) | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc -q -3 -bt=dos -ms $(TEST_INC) $(TEST_DEPFLAGS) -fr=$@.err -fo=$@ $<
	$(test_dep_phony)

# striosem: `rep insw`/`outsw` 와 세그먼트 오버라이드 바이트가 든다 — -3.
$(BUILDDIR)/tests/striosem.o: tools/tests/cpu/real/striosem.c $(TEST_LIB_H) $(TEST_GEN_HDRS) | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc -q -3 -bt=dos -ms $(TEST_INC) $(TEST_DEPFLAGS) -fr=$@.err -fo=$@ $<
	$(test_dep_phony)

# divsem: 폭 4 의 나눗셈과 32비트 피제수 합성이 든다 — sxsem 과 같은 이유로 -3.
$(BUILDDIR)/tests/divsem.o: tools/tests/cpu/real/divsem.c $(TEST_LIB_H) $(TEST_GEN_HDRS) | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc -q -3 -bt=dos -ms $(TEST_INC) $(TEST_DEPFLAGS) -fr=$@.err -fo=$@ $<
	$(test_dep_phony)

# simdsem: CR0/CR4 · 32비트 레지스터가 든다 — -3.  SIMD 명령은 바이트 버퍼로 짓는다.
$(BUILDDIR)/tests/simdsem.o: tools/tests/cpu/real/simdsem.c $(TEST_LIB_H) $(TEST_GEN_HDRS) | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc -q -3 -bt=dos -ms $(TEST_INC) $(TEST_DEPFLAGS) -fr=$@.err -fo=$@ $<
	$(test_dep_phony)

# simdcsem: §simd-cost 측정 도구 (판정 클래스 아님) — CR0/CR4 · 32비트 레지스터 — -3.
$(BUILDDIR)/tests/simdcsem.o: tools/tests/cpu/real/simdcsem.c $(TEST_LIB_H) $(TEST_GEN_HDRS) | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc -q -3 -bt=dos -ms $(TEST_INC) $(TEST_DEPFLAGS) -fr=$@.err -fo=$@ $<
	$(test_dep_phony)

# dshsem: SHLD/SHRD 는 386 명령이고 폭 4 도 든다 — sxsem 과 같은 이유로 -3.
$(BUILDDIR)/tests/dshsem.o: tools/tests/cpu/real/dshsem.c $(TEST_LIB_H) $(TEST_GEN_HDRS) | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc -q -3 -bt=dos -ms $(TEST_INC) $(TEST_DEPFLAGS) -fr=$@.err -fo=$@ $<
	$(test_dep_phony)

# movxsem: MOVZX/MOVSX 는 386 명령이다 — sxsem 과 같은 이유로 -3.
$(BUILDDIR)/tests/movxsem.o: tools/tests/cpu/real/movxsem.c $(TEST_LIB_H) $(TEST_GEN_HDRS) | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc -q -3 -bt=dos -ms $(TEST_INC) $(TEST_DEPFLAGS) -fr=$@.err -fo=$@ $<
	$(test_dep_phony)

# lfbtest needs real 386 instructions (unreal-mode LFB access), so it
# compiles at -3 rather than the shared -0 8086 setting.  It is a device
# test (not a testcpu 8086-encoding oracle), so 386 codegen is correct.
$(BUILDDIR)/tests/lfbtest.o: tools/tests/device/lfbtest.c $(TEST_LIB_H) $(TEST_GEN_HDRS) | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc -q -3 -bt=dos -ms $(TEST_INC) $(TEST_DEPFLAGS) -fr=$@.err -fo=$@ $<
	$(test_dep_phony)

# ioapic (DESIGN-P4-CLASS A1) reaches FEC0_0000 in unreal mode and PCI config with 32-bit CF8 writes — 386
# code, like lfbtest.
$(BUILDDIR)/tests/ioapic.o: tools/tests/device/ioapic.c $(TEST_LIB_H) $(TEST_GEN_HDRS) | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc -q -3 -bt=dos -ms $(TEST_INC) $(TEST_DEPFLAGS) -fr=$@.err -fo=$@ $<
	$(test_dep_phony)
# paehv (C4) — PAE paging from real mode (386 code).
$(BUILDDIR)/tests/paehv.o: tools/tests/cpu/real/paehv.c $(TEST_LIB_H) $(TEST_GEN_HDRS) | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc -q -3 -bt=dos -ms $(TEST_INC) $(TEST_DEPFLAGS) -fr=$@.err -fo=$@ $<
	$(test_dep_phony)
# p4msr (C5) — RDMSR/WRMSR with a variable index (386 code).
$(BUILDDIR)/tests/p4msr.o: tools/tests/device/p4msr.c $(TEST_LIB_H) $(TEST_GEN_HDRS) | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc -q -3 -bt=dos -ms $(TEST_INC) $(TEST_DEPFLAGS) -fr=$@.err -fo=$@ $<
	$(test_dep_phony)
# lapic (A2) — the same, plus RDMSR/WRMSR/CPUID.
$(BUILDDIR)/tests/lapic.o: tools/tests/device/lapic.c $(TEST_LIB_H) $(TEST_GEN_HDRS) | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc -q -3 -bt=dos -ms $(TEST_INC) $(TEST_DEPFLAGS) -fr=$@.err -fo=$@ $<
	$(test_dep_phony)

# s3blit drives the S3 2D engine, whose register file is 32 bits wide and which
# the real driver writes with 32-bit stores.  At the shared -0 setting Watcom
# splits a long store into two word writes, which is a different bus path than
# the one under test, so this compiles at -3 like lfbtest.  No unreal mode is
# needed: the register file is mapped over 0xA0000, addressable in real mode.
$(BUILDDIR)/tests/s3blit.o: tools/tests/device/s3blit.c $(TEST_LIB_H) $(TEST_GEN_HDRS) | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc -q -3 -bt=dos -ms $(TEST_INC) $(TEST_DEPFLAGS) -fr=$@.err -fo=$@ $<
	$(test_dep_phony)

# virgerb (ViRGE/DX readback conformance) reads MMIO and PCI config with single
# 32-bit accesses — same reason as s3blit.  The judging table is a header.
$(BUILDDIR)/tests/virgerb.o: tools/tests/device/virgerb.c tools/tests/device/virgerb_tab.h $(TEST_LIB_H) $(TEST_GEN_HDRS) | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc -q -3 -bt=dos -ms $(TEST_INC) $(TEST_DEPFLAGS) -fr=$@.err -fo=$@ $<
	$(test_dep_phony)

# virge2d (ViRGE/DX S3d 2D exact-pixel conformance) — 32-bit MMIO stores, as above.
$(BUILDDIR)/tests/virge2d.o: tools/tests/device/virge2d.c $(TEST_LIB_H) $(TEST_GEN_HDRS) | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc -q -3 -bt=dos -ms $(TEST_INC) $(TEST_DEPFLAGS) -fr=$@.err -fo=$@ $<
	$(test_dep_phony)

# virgestr (ViRGE/DX streams composition conformance) — same reason.
$(BUILDDIR)/tests/virgestr.o: tools/tests/device/virgestr.c $(TEST_LIB_H) $(TEST_GEN_HDRS) | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc -q -3 -bt=dos -ms $(TEST_INC) $(TEST_DEPFLAGS) -fr=$@.err -fo=$@ $<
	$(test_dep_phony)

# virgeirq (ViRGE/DX interrupt/status conformance) — same reason.
$(BUILDDIR)/tests/virgeirq.o: tools/tests/device/virgeirq.c $(TEST_LIB_H) $(TEST_GEN_HDRS) | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc -q -3 -bt=dos -ms $(TEST_INC) $(TEST_DEPFLAGS) -fr=$@.err -fo=$@ $<
	$(test_dep_phony)

# virge3d (ViRGE/DX S3d 3D conformance) — same reason.
$(BUILDDIR)/tests/virge3d.o: tools/tests/device/virge3d.c $(TEST_LIB_H) $(TEST_GEN_HDRS) | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc -q -3 -bt=dos -ms $(TEST_INC) $(TEST_DEPFLAGS) -fr=$@.err -fo=$@ $<
	$(test_dep_phony)

# virgectl (ViRGE/DX lock / aperture / timing behaviour conformance) — same reason.
$(BUILDDIR)/tests/virgectl.o: tools/tests/device/virgectl.c $(TEST_LIB_H) $(TEST_GEN_HDRS) | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc -q -3 -bt=dos -ms $(TEST_INC) $(TEST_DEPFLAGS) -fr=$@.err -fo=$@ $<
	$(test_dep_phony)

# virgescn (ViRGE/DX scan-out behaviour conformance) — same reason.
$(BUILDDIR)/tests/virgescn.o: tools/tests/device/virgescn.c $(TEST_LIB_H) $(TEST_GEN_HDRS) | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc -q -3 -bt=dos -ms $(TEST_INC) $(TEST_DEPFLAGS) -fr=$@.err -fo=$@ $<
	$(test_dep_phony)

# cl46rb (CL-GD5446 register readback conformance — PCI dwords via CF8/CFC) — same reason.
$(BUILDDIR)/tests/cl46rb.o: tools/tests/device/cl46rb.c $(TEST_LIB_H) $(TEST_GEN_HDRS) | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc -q -3 -bt=dos -ms $(TEST_INC) $(TEST_DEPFLAGS) -fr=$@.err -fo=$@ $<
	$(test_dep_phony)

# cl46scn (CL-GD5446 scan-out / control behaviour conformance) — same reason.
$(BUILDDIR)/tests/cl46scn.o: tools/tests/device/cl46scn.c $(TEST_LIB_H) $(TEST_GEN_HDRS) | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc -q -3 -bt=dos -ms $(TEST_INC) $(TEST_DEPFLAGS) -fr=$@.err -fo=$@ $<
	$(test_dep_phony)

# t64rb (S3 Trio64 register readback / behaviour conformance — PCI dwords) — same reason.
$(BUILDDIR)/tests/t64rb.o: tools/tests/device/t64rb.c tools/tests/device/t64rb_tab.h $(TEST_LIB_H) $(TEST_GEN_HDRS) | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc -q -3 -bt=dos -ms $(TEST_INC) $(TEST_DEPFLAGS) -fr=$@.err -fo=$@ $<
	$(test_dep_phony)

# t64blt (S3 Trio64 Enhanced Commands exact-pixel conformance — out dx,eax / dword MMIO) — same reason.
$(BUILDDIR)/tests/virgemix.o: tools/tests/device/virgemix.c $(TEST_LIB_H) $(TEST_GEN_HDRS) | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc -q -3 -bt=dos -ms $(TEST_INC) $(TEST_DEPFLAGS) -fr=$@.err -fo=$@ $<
	$(test_dep_phony)

$(BUILDDIR)/tests/t64eng.o: tools/tests/device/t64eng.c $(TEST_LIB_H) $(TEST_GEN_HDRS) | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc -q -3 -bt=dos -ms $(TEST_INC) $(TEST_DEPFLAGS) -fr=$@.err -fo=$@ $<
	$(test_dep_phony)

# v3vdump: the Voodoo3's I/O BAR is read a dword at a time (in eax, dx) — -3, like t64lfb.
# Its protected-mode call harness (4F0Ah · V8.5) is GNU as → raw bytes → build/tests/v3vpm.inc.
$(BUILDDIR)/tests/v3vpm.inc: tools/tests/device/v3vpm.S | $(BUILDDIR)
	@mkdir -p $(@D)
	gcc -m32 -c -o $(@D)/v3vpm.o $<
	objcopy -O binary -j .text $(@D)/v3vpm.o $(@D)/v3vpm.bin
	{ printf 'static unsigned char v3vpm[] = {\n'; xxd -i < $(@D)/v3vpm.bin; printf '};\n'; } > $@

$(BUILDDIR)/tests/v3vdump.o: tools/tests/device/v3vdump.c $(BUILDDIR)/tests/v3vpm.inc $(TEST_LIB_H) $(TEST_GEN_HDRS) | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc -q -3 -bt=dos -ms $(TEST_INC) -i=$(BUILDDIR)/tests $(TEST_DEPFLAGS) -fr=$@.err -fo=$@ $<
	$(test_dep_phony)

$(BUILDDIR)/tests/t64lfb.o: tools/tests/device/t64lfb.c $(TEST_LIB_H) $(TEST_GEN_HDRS) | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc -q -3 -bt=dos -ms $(TEST_INC) $(TEST_DEPFLAGS) -fr=$@.err -fo=$@ $<
	$(test_dep_phony)

$(BUILDDIR)/tests/t64irq.o: tools/tests/device/t64irq.c $(TEST_LIB_H) $(TEST_GEN_HDRS) | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc -q -3 -bt=dos -ms $(TEST_INC) $(TEST_DEPFLAGS) -fr=$@.err -fo=$@ $<
	$(test_dep_phony)

$(BUILDDIR)/tests/cl46irq.o: tools/tests/device/cl46irq.c $(TEST_LIB_H) $(TEST_GEN_HDRS) | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc -q -3 -bt=dos -ms $(TEST_INC) $(TEST_DEPFLAGS) -fr=$@.err -fo=$@ $<
	$(test_dep_phony)

$(BUILDDIR)/tests/t64res.o: tools/tests/device/t64res.c $(TEST_LIB_H) $(TEST_GEN_HDRS) | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc -q -3 -bt=dos -ms $(TEST_INC) $(TEST_DEPFLAGS) -fr=$@.err -fo=$@ $<
	$(test_dep_phony)
$(BUILDDIR)/tests/cl46vap.o: tools/tests/device/cl46vap.c $(TEST_LIB_H) $(TEST_GEN_HDRS) | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc -q -3 -bt=dos -ms $(TEST_INC) $(TEST_DEPFLAGS) -fr=$@.err -fo=$@ $<
	$(test_dep_phony)

$(BUILDDIR)/tests/virgeres.o: tools/tests/device/virgeres.c $(TEST_LIB_H) $(TEST_GEN_HDRS) | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc -q -3 -bt=dos -ms $(TEST_INC) $(TEST_DEPFLAGS) -fr=$@.err -fo=$@ $<
	$(test_dep_phony)

$(BUILDDIR)/tests/t64blt.o: tools/tests/device/t64blt.c $(TEST_LIB_H) $(TEST_GEN_HDRS) | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc -q -3 -bt=dos -ms $(TEST_INC) $(TEST_DEPFLAGS) -fr=$@.err -fo=$@ $<
	$(test_dep_phony)

# virsnap drives the ViRGE's two MMIO units (streams processor + S3D file)
# through the same 0xA0000 window, with 32-bit stores AND 32-bit loads — the
# pattern RAM is dword-only on both axes.  Same -3 reason as s3blit.
$(BUILDDIR)/tests/virsnap.o: tools/tests/device/virsnap.c $(TEST_LIB_H) $(TEST_GEN_HDRS) | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc -q -3 -bt=dos -ms $(TEST_INC) $(TEST_DEPFLAGS) -fr=$@.err -fo=$@ $<
	$(test_dep_phony)

# s3hicol drives the same 32-bit 2D register file (hi-colour formats), so it
# needs -3 for the same single-dword-store reason as s3blit.
$(BUILDDIR)/tests/s3hicol.o: tools/tests/device/s3hicol.c $(TEST_LIB_H) $(TEST_GEN_HDRS) | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc -q -3 -bt=dos -ms $(TEST_INC) $(TEST_DEPFLAGS) -fr=$@.err -fo=$@ $<
	$(test_dep_phony)

# strrun exercises the REP MOVS/STOS page-run fast path, and part of that path is
# the 32-bit element size (STOSD/MOVSD).  Those encodings need 386 codegen, same
# reason as lfbtest — it is a directed device-style test, not an 8086 encoding
# oracle, so -3 is correct here.
$(BUILDDIR)/tests/strrun.o: tools/tests/device/strrun.c $(TEST_LIB_H) $(TEST_GEN_HDRS) | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc -q -3 -bt=dos -ms $(TEST_INC) $(TEST_DEPFLAGS) -fr=$@.err -fo=$@ $<
	$(test_dep_phony)

# TESTCPU instruction-template table — generated by the host catalog generator
# (tools/gen-testcpu.py, the encoding authority; assembles each form with nasm
# and asserts the bytes against the catalog).  The .inc is a committed generated
# source; this rule regenerates it when the generator changes.  testcpu.o
# #includes it, so add the dependency explicitly.
tools/tests/cpu/real/testcpu_table.inc: tools/gen-testcpu.py $(TESTCPU_GEN_DEPS)
	python3 $< --class int --out $@
$(BUILDDIR)/tests/testcpu.o: tools/tests/cpu/real/testcpu_table.inc

tools/tests/cpu/shared/testcpu_table_mem.inc: tools/gen-testcpu.py $(TESTCPU_GEN_DEPS)
	python3 $< --class mem --out $@
$(BUILDDIR)/tests/tcpumem.o: tools/tests/cpu/shared/testcpu_table_mem.inc
# ★tcpumemp — PM 폴트 부속(페이징·A/D·span)이 커서 유도 폼까지 얹으면 DGROUP 64 K 를 넘긴다 →
#   손 폼만의 표.  pm16 열의 유도 폼은 tcpup16m 이 든다.
tools/tests/cpu/pm/testcpu_table_memp.inc: tools/gen-testcpu.py $(TESTCPU_GEN_DEPS)
	python3 $< --class mem --no-dsl --out $@
$(BUILDDIR)/tests/tcpumemp.o: tools/tests/cpu/pm/testcpu_table_memp.inc tools/tests/cpu/pm/tcpumemp.c

tools/tests/cpu/real/testcpu_table_str.inc: tools/gen-testcpu.py $(TESTCPU_GEN_DEPS)
	python3 $< --class str --out $@
$(BUILDDIR)/tests/tcpustr.o: tools/tests/cpu/real/testcpu_table_str.inc

tools/tests/cpu/real/testcpu_table_ctl.inc: tools/gen-testcpu.py $(TESTCPU_GEN_DEPS)
	python3 $< --class ctl --out $@
$(BUILDDIR)/tests/tcpuctl.o: tools/tests/cpu/real/testcpu_table_ctl.inc

tools/tests/cpu/real/testcpu_table_stk.inc: tools/gen-testcpu.py $(TESTCPU_GEN_DEPS)
	python3 $< --class stk --out $@
$(BUILDDIR)/tests/tcpustk.o: tools/tests/cpu/real/testcpu_table_stk.inc

tools/tests/cpu/pm/testcpu_table_stk32.inc: tools/gen-testcpu.py $(TESTCPU_GEN_DEPS)
	python3 $< --class stk32 --out $@
$(BUILDDIR)/tests/tcpus32.o: tools/tests/cpu/pm/testcpu_table_stk32.inc

# ★int 카탈로그를 **CS.D=1** 로 (같은 asm, `BITS 32`).  tcpuc32 가 32 비트
#   코드 세그먼트에서 돌린다.
tools/tests/cpu/pm/testcpu_table_c32.inc: tools/gen-testcpu.py $(TESTCPU_GEN_DEPS)
	python3 $< --class int --bits 32 --out $@
$(BUILDDIR)/tests/tcpuc32.o: tools/tests/cpu/pm/testcpu_table_c32.inc tools/tests/cpu/real/testcpu.c
tools/tests/cpu/pm/testcpu_table_c32m.inc: tools/gen-testcpu.py $(TESTCPU_GEN_DEPS)
	python3 $< --class mem --bits 32 --out $@
$(BUILDDIR)/tests/tcpuc32m.o: tools/tests/cpu/pm/testcpu_table_c32m.inc tools/tests/cpu/real/tcpumem.c
tools/tests/cpu/pm/testcpu_table_c32c.inc: tools/gen-testcpu.py $(TESTCPU_GEN_DEPS)
	python3 $< --class ctl --bits 32 --out $@
$(BUILDDIR)/tests/tcpuc32c.o: tools/tests/cpu/pm/testcpu_table_c32c.inc tools/tests/cpu/real/tcpuctl.c
tools/tests/cpu/pm/testcpu_table_c32s.inc: tools/gen-testcpu.py $(TESTCPU_GEN_DEPS)
	python3 $< --class str --bits 32 --out $@
$(BUILDDIR)/tests/tcpuc32s.o: tools/tests/cpu/pm/testcpu_table_c32s.inc tools/tests/cpu/real/tcpustr.c
tools/tests/cpu/pm/testcpu_table_c32k.inc: tools/gen-testcpu.py $(TESTCPU_GEN_DEPS)
	python3 $< --class stk --bits 32 --out $@
$(BUILDDIR)/tests/tcpuc32k.o: tools/tests/cpu/pm/testcpu_table_c32k.inc tools/tests/cpu/real/tcpustk.c
tools/tests/cpu/pm/testcpu_table_c32f.inc: tools/gen-testcpu.py $(TESTCPU_GEN_DEPS)
	python3 $< --class fpu --bits 32 --out $@
$(BUILDDIR)/tests/tcpuc32f.o: tools/tests/cpu/pm/testcpu_table_c32f.inc tools/tests/cpu/real/tcpufpu.c
tools/tests/cpu/pm/testcpu_table_c32g.inc: tools/gen-testcpu.py $(TESTCPU_GEN_DEPS)
	python3 $< --class fpx --bits 32 --out $@
$(BUILDDIR)/tests/tcpuc32g.o: tools/tests/cpu/pm/testcpu_table_c32g.inc tools/tests/cpu/real/tcpufpx.c
tools/tests/cpu/pm/testcpu_table_c32x.inc: tools/gen-testcpu.py $(TESTCPU_GEN_DEPS)
	python3 $< --class mmx --bits 32 --out $@
$(BUILDDIR)/tests/tcpuc32x.o: tools/tests/cpu/pm/testcpu_table_c32x.inc tools/tests/cpu/real/tcpummx.c
tools/tests/cpu/pm/testcpu_table_c32e.inc: tools/gen-testcpu.py $(TESTCPU_GEN_DEPS)
	python3 $< --class sse --bits 32 --out $@
$(BUILDDIR)/tests/tcpuc32e.o: tools/tests/cpu/pm/testcpu_table_c32e.inc tools/tests/cpu/real/tcpusse.c
# ★PM16(CS.D=0) 드라이버: 16 비트 표 그대로 + PM16 골격 (pm16 열).
$(BUILDDIR)/tests/tcpup16.o:  tools/tests/cpu/real/testcpu_table.inc     tools/tests/cpu/real/testcpu.c
$(BUILDDIR)/tests/tcpup16m.o: tools/tests/cpu/shared/testcpu_table_mem.inc tools/tests/cpu/real/tcpumem.c
$(BUILDDIR)/tests/tcpup16c.o: tools/tests/cpu/real/testcpu_table_ctl.inc tools/tests/cpu/real/tcpuctl.c
$(BUILDDIR)/tests/tcpup16s.o: tools/tests/cpu/real/testcpu_table_str.inc tools/tests/cpu/real/tcpustr.c
$(BUILDDIR)/tests/tcpup16k.o: tools/tests/cpu/real/testcpu_table_stk.inc tools/tests/cpu/real/tcpustk.c
$(BUILDDIR)/tests/tcpup16f.o: tools/tests/cpu/real/testcpu_table_fpu.inc tools/tests/cpu/real/tcpufpu.c
$(BUILDDIR)/tests/tcpup16g.o: tools/tests/cpu/real/testcpu_table_fpx.inc tools/tests/cpu/real/tcpufpx.c
$(BUILDDIR)/tests/tcpup16x.o: tools/tests/cpu/real/testcpu_table_mmx.inc tools/tests/cpu/real/tcpummx.c
$(BUILDDIR)/tests/tcpup16e.o: tools/tests/cpu/real/testcpu_table_sse.inc tools/tests/cpu/real/tcpusse.c
# ★V86(VM=1·IOPL=3) 드라이버: 16 비트 표 그대로 + v86_entry.h 골격 (v86 열).
$(BUILDDIR)/tests/tcpu86i.o: tools/tests/cpu/real/testcpu_table.inc       tools/tests/cpu/real/testcpu.c tools/tests/cpu/v86/v86_entry.h
$(BUILDDIR)/tests/tcpu86m.o: tools/tests/cpu/shared/testcpu_table_mem.inc tools/tests/cpu/real/tcpumem.c tools/tests/cpu/v86/v86_entry.h
$(BUILDDIR)/tests/tcpu86c.o: tools/tests/cpu/real/testcpu_table_ctl.inc   tools/tests/cpu/real/tcpuctl.c tools/tests/cpu/v86/v86_entry.h
$(BUILDDIR)/tests/tcpu86s.o: tools/tests/cpu/real/testcpu_table_str.inc   tools/tests/cpu/real/tcpustr.c tools/tests/cpu/v86/v86_entry.h
$(BUILDDIR)/tests/tcpu86k.o: tools/tests/cpu/real/testcpu_table_stk.inc   tools/tests/cpu/real/tcpustk.c tools/tests/cpu/v86/v86_entry.h
$(BUILDDIR)/tests/tcpu86f.o: tools/tests/cpu/real/testcpu_table_fpu.inc tools/tests/cpu/real/tcpufpu.c tools/tests/cpu/v86/v86_entry.h
$(BUILDDIR)/tests/tcpu86g.o: tools/tests/cpu/real/testcpu_table_fpx.inc tools/tests/cpu/real/tcpufpx.c tools/tests/cpu/v86/v86_entry.h
$(BUILDDIR)/tests/tcpu86x.o: tools/tests/cpu/real/testcpu_table_mmx.inc tools/tests/cpu/real/tcpummx.c tools/tests/cpu/v86/v86_entry.h
$(BUILDDIR)/tests/tcpu86e.o: tools/tests/cpu/real/testcpu_table_sse.inc tools/tests/cpu/real/tcpusse.c tools/tests/cpu/v86/v86_entry.h

tools/tests/cpu/real/testcpu_table_fpu.inc: tools/gen-testcpu.py $(TESTCPU_GEN_DEPS)
	python3 $< --class fpu --out $@
$(BUILDDIR)/tests/tcpufpu.o: tools/tests/cpu/real/testcpu_table_fpu.inc

tools/tests/cpu/real/testcpu_table_mmx.inc: tools/gen-testcpu.py $(TESTCPU_GEN_DEPS)
	python3 $< --class mmx --out $@
$(BUILDDIR)/tests/tcpummx.o: tools/tests/cpu/real/testcpu_table_mmx.inc

tools/tests/cpu/real/testcpu_table_sse.inc: tools/gen-testcpu.py $(TESTCPU_GEN_DEPS)
	python3 $< --class sse --out $@
$(BUILDDIR)/tests/tcpusse.o: tools/tests/cpu/real/testcpu_table_sse.inc

tools/tests/cpu/real/testcpu_table_fpx.inc: tools/gen-testcpu.py $(TESTCPU_GEN_DEPS)
	python3 $< --class fpx --out $@
$(BUILDDIR)/tests/tcpufpx.o: tools/tests/cpu/real/testcpu_table_fpx.inc

tools/tests/cpu/pm/testcpu_table_pm16.inc: tools/gen-testcpu.py $(TESTCPU_GEN_DEPS)
	python3 $< --class pm16 --out $@
$(BUILDDIR)/tests/tcpupm16.o: tools/tests/cpu/pm/testcpu_table_pm16.inc

tools/tests/cpu/pm/testcpu_table_pmf.inc: tools/gen-testcpu.py $(TESTCPU_GEN_DEPS)
	python3 $< --class pmf --out $@
$(BUILDDIR)/tests/tcpupmf.o: tools/tests/cpu/pm/testcpu_table_pmf.inc

tools/tests/cpu/pm/testcpu_table_pmc.inc: tools/gen-testcpu.py $(TESTCPU_GEN_DEPS)
	python3 $< --class pmc --out $@
$(BUILDDIR)/tests/tcpupmc.o: tools/tests/cpu/pm/testcpu_table_pmc.inc

tools/tests/cpu/v86/testcpu_table_v86.inc: tools/gen-testcpu.py $(TESTCPU_GEN_DEPS)
	python3 $< --class v86 --out $@
$(BUILDDIR)/tests/tcpuv86.o: tools/tests/cpu/v86/testcpu_table_v86.inc

tools/tests/cpu/pm/testcpu_table_pf.inc: tools/gen-testcpu.py $(TESTCPU_GEN_DEPS)
	python3 $< --class pf --out $@
$(BUILDDIR)/tests/tcpupf.o: tools/tests/cpu/pm/testcpu_table_pf.inc

# ★a32 표도 생성기에 의존해야 한다 — 이 규칙이 없으면 생성기를 고쳐도 커밋된 .inc 가
#   그대로 남아 새 폼(`a32_xlat` 등)이 조용히 안 돈다.
tools/tests/cpu/boundary/testcpu_table_a32.inc: tools/gen-testcpu.py $(TESTCPU_GEN_DEPS)
	python3 $< --class a32 --out $@
$(BUILDDIR)/tests/tcpua32.o: tools/tests/cpu/boundary/testcpu_table_a32.inc

# (The TESTCPU checksum and differential-sweep oracles were once two binaries each
# — a full .com and a -DTESTCPU_LIGHT l.com.  They are now ONE .com per engine that
# picks its mode at the entry break from `chk-cmd testcpu-cfg <checksum|sweep>`, so
# the separate lite targets are gone.)

# The device-scenario binaries are thin stubs that #include a shared runner
# (a_*.c -> appscen.c, *step.c -> its base) plus two shared headers.  There is no
# header dependency tracking here, so editing the runner left every a_*.com at
# the previous revision and the verifier happily compared a stale binary against
# a fresh oracle — measured: a_wolf3d ran without the rb= column the other apps
# already printed.  Name those dependencies so a shared change rebuilds them all.
# Explicit targets, not a pattern: a pattern rule carrying prerequisites and no
# recipe does not add them the way it reads, and the symptom is silent — the
# object keeps its old contents and the verifier compares a stale binary against
# a fresh oracle.
# The catalogue is DERIVED from the recordings, so it has to be rebuilt when one
# changes.  Leaving that to a human is exactly the shape of the stale-binary
# trap this file already documents twice: the header keeps compiling, the COM
# keeps running, and it silently verifies a catalogue that no longer matches
# what the recordings found.
tools/tests/device/scen_catalog.h: tools/scen-catalog-gen.py \
    $(wildcard tools/tests/device/scen_a_*.h)
	@tools/scen-catalog-gen.py

# The per-test "this object depends on these shared headers" list that used to
# live here is GONE — wcc -ad now derives it (see TEST_DEPFLAGS).  It is not a
# simplification: the list had drifted, and a drifted list here is invisible.
# svgaback.o named vga_pat.h and vga_stab.h while the source also included
# vga_rep.h, vga_dump.h and vga_hold.h, so an edit to any of those three
# compiled nothing and the verifier went on comparing a stale binary.
#
# Only the GENERATED header keeps an explicit edge, in TEST_GEN_HDRS above,
# because auto-dependencies cannot bootstrap a file that does not exist yet.

# Tiny .COM linkage.  `system com` (NOT `system dos com` — wcl's -mt
# expands to the bare `com` system; `dos com` selects a small-model
# cstart whose segment relocations the .COM format can't carry, so the
# resulting binary boots into garbage with only W1019/W1087 warnings —
# silenced here by `option quiet`, so the failure mode is a silent hang
# in the guest).  Verified by intercepting wcl's __wcl_00.lnk via a
# wlink shim; see commit c2d370a.  Each test's .o pulls test_lib.o for
# the LOG/BREAK helpers.
# KEEP the .com and its .o.  Both are chained pattern-rule outputs, so make
# treats them as intermediates and deletes them once the fixture is built — and
# then rebuilds them on the next invocation with a fresh mtime, which makes the
# fixture look stale and re-clones 1.1 GB every time.  Worse, a .COM that is
# absent between runs cannot be compared against the copy inside the fixture,
# which is the check that catches the wrong binary reaching the guest.  These
# are a few KB each; keeping them costs nothing and removes a whole class of
# "which binary actually ran" doubt.
.PRECIOUS: $(BUILDDIR)/tests/%.com $(BUILDDIR)/tests/%.o

$(BUILDDIR)/tests/%.com: $(BUILDDIR)/tests/%.o $(BUILDDIR)/tests/test_lib.o
	$(WATCOM_ENV) wlink option quiet system com \
	    file $< file $(BUILDDIR)/tests/test_lib.o name $@

# Layer 2 .COM test fixture — pattern rule.  Reflink-clones the floppy-
# edition installed C: image, injects build/tests/<name>.com at C:\ as
# <NAME>.COM (uppercased), and patches FDAUTO.BAT to run it at AUTOEXEC
# tail.  Source image is never written to.  Lives in build/fixtures/
# (not build/ directly).
#
# Per-test contract: tools/tests/<name>.c exists → build/tests/<name>.com
# via the wcc/wlink pattern rules above → build/fixtures/installed-
# <name>.img via this rule.  Add a new L2 test by dropping a single .c
# into tools/tests/ and writing experiments/<test>.ini; no Makefile edit
# needed.
# Byte offset of the guest FAT partition inside FD14FLP-installed.img (a C: image —
# MBR + one FAT partition, docs/platform/DESIGN-GUEST-DISK.md).  Derived from the
# image's own partition table rather than hardcoded: it was once pinned at sector
# 657471 and silently went stale when the master was rebuilt, so every mcopy below
# addressed a run of zeroes.
# mcopy reported "non DOS media" for the FDAUTO.BAT read and the rule failed —
# or, worse, left a fixture whose .COM was never written (which is why
# lfbtest.img booted to a "Bad command or filename").  Deriving it means a
# future master layout change cannot reintroduce that.
INSTALLED_FIXTURE_OFFSET := $(shell echo $$(( $$(sfdisk -d experiments/masters/installed/FD14FLP-installed.img 2>/dev/null | awk '/start=/{s=$$4} END{gsub(",","",s); print s+0}') * 512 )))

# Fixture-identity stamp.  A fixture's mtime is NOT evidence about its contents:
# the debug harness mcopies DUMP.TXT / HOLD.TXT into it (tools/vga-frames.sh,
# tools/vga-hold.sh), which bumps the image's mtime without changing the .COM
# inside.  When that bump lands after a freshly built binary, make calls the
# fixture up to date and the run silently executes the PREVIOUS .COM.  Measured
# 2026-07-28: .com built 08:24:04, DUMP.TXT injected 08:24:05, and the guest ran
# a binary from 08:22 — two sessions lost time to it, once nearly landing a wrong
# conclusion about the device from a probe that was not the probe on disk.
#
# So decide on CONTENT, not on mtimes: extract the .COM the image actually holds
# and compare its md5 with the one just built (~5 ms — mtools seeks, it does not
# read the 1.1 GB image).  The stamp is rewritten, and its mtime therefore bumped
# past the injected image's, ONLY when they differ or the image is missing, which
# is exactly when the fixture must be rebuilt.  The reason: make's mtime check
# cannot see what is inside a baked image.
#
# The stamp is always LEFT IN PLACE; what carries the verdict is its mtime.
# In sync -> stamp is back-dated to the image, so a later DUMP.TXT injection
# leaves the image newer and nothing rebuilds.  Out of sync -> the stamp keeps
# the current time, which is necessarily newer than any injected image, and the
# fixture rebuilds.  Writing it only on mismatch would have left make deleting
# it as an unused intermediate (it did), and a stamp that comes and goes is one
# more thing that can silently be absent at the moment it matters.
#
# One accepted cost: make counts a prerequisite that appeared where there was
# none as a change, so a hand-deleted stamp buys one needless re-clone.  That is
# the safe direction (unknown -> rebuild) and it is unreachable in practice —
# nothing deletes the stamp, and `make clean` takes the fixture with it anyway.
.PHONY: fixture-identity-force
fixture-identity-force:
.PRECIOUS: $(BUILDDIR)/fixtures/.installed-%.stamp

# ★8.3 OR IT DOES NOT RUN, AND THE FAILURE LOOKS LIKE A PASS.
#
# The fixture's AUTOEXEC calls C:\<STEM>.COM, and mtools stores a stem longer
# than eight characters under a short name (VGAMSET-VIRGE.COM -> VGAMSE~1.COM)
# with the long one only in an LFN entry.  FreeDOS COMMAND.COM cannot resolve
# that without an LFN driver, so the guest never runs the scenario — it sits at
# the prompt.  And a prompt is a STATIC SCREEN, which is exactly what the
# harness's settle detector reads as "the run finished": measured 2026-08-02,
# vgamset-virge came back in seconds with a zero-length report and the sweep
# walked on to the 25-minute oracle axis for a scenario that cannot execute.
#
# Every scenario that predates this is eight or fewer by accident of naming
# (vgafuzz, vgamset, vgatrans, vbiosreg, clsbisec).  The long DESCRIPTIVE names
# live on the ini instead — vgafuzz-trio64.ini boots the short-named vgafuzz
# fixture — so this costs nothing but the discipline of spelling it out.
$(BUILDDIR)/fixtures/.installed-%.stamp: $(BUILDDIR)/tests/%.com fixture-identity-force
	@mkdir -p $(@D)
	@if [ $$(printf '%s' "$*" | wc -c) -gt 8 ]; then \
	    echo "[FIXTURE] $* : name is $$(printf '%s' "$*" | wc -c) chars — DOS 8.3 allows 8."; \
	    echo "          AUTOEXEC would call C:\\$$(echo $* | tr a-z A-Z).COM, which mtools"; \
	    echo "          stores as a ~1 short name that COMMAND.COM cannot resolve."; \
	    echo "          The guest would boot to a prompt and the harness would read that"; \
	    echo "          static screen as a finished run.  Rename the .c; keep the long"; \
	    echo "          name on the ini (see vgafuzz-trio64.ini)."; \
	    exit 1; \
	fi
	@WANT=$$(md5sum $< | cut -d' ' -f1); \
	IMG=$(BUILDDIR)/fixtures/installed-$*.img; \
	UPPER=$$(echo $* | tr a-z A-Z); \
	HAVE=missing; \
	if [ -f $$IMG ]; then \
	    HAVE=$$(MTOOLS_SKIP_CHECK=1 mcopy -n -i $$IMG@@$(INSTALLED_FIXTURE_OFFSET) \
	            ::/$$UPPER.COM - 2>/dev/null | md5sum | cut -d' ' -f1); \
	fi; \
	printf '%s\n' "$$WANT" > $@; \
	if [ "$$HAVE" = "$$WANT" ]; then \
	    touch -r $$IMG $@; \
	else \
	    echo "  [FIXTURE] installed-$*.img holds $$HAVE, want $$WANT -> rebuild"; \
	fi

# The .com stays a NORMAL prerequisite next to the content stamp, on purpose.
# It was briefly order-only — the stamp already compares content, so the mtime
# test only costs a re-clone when a relink happens to produce an identical
# binary.  But the two errors are not the same size: a needless 1.1 GB copy
# costs a second, while a MISSED rebuild silently runs yesterday's binary and
# sends someone debugging a bug that is already fixed.  The cheap test stays as
# a second net, and when the two disagree the answer is always "rebuild".
$(BUILDDIR)/fixtures/installed-%.img: experiments/masters/installed/FD14FLP-installed.img \
                                       $(BUILDDIR)/tests/%.com \
                                       $(BUILDDIR)/fixtures/.installed-%.stamp \
                                       | $(BUILDDIR)
	@mkdir -p $(@D)
	@UPPER=$$(echo $* | tr a-z A-Z); \
	cp --reflink=auto $< $@ && \
	MTOOLS_SKIP_CHECK=1 mcopy -o \
	    -i $@@@$(INSTALLED_FIXTURE_OFFSET) \
	    $(BUILDDIR)/tests/$*.com ::/$$UPPER.COM && \
	MTOOLS_SKIP_CHECK=1 mcopy -i $@@@$(INSTALLED_FIXTURE_OFFSET) \
	    -n ::/FDAUTO.BAT $(BUILDDIR)/fixtures/FDAUTO.$*.in && \
	sed "/^:END/i C:\\\\$$UPPER.COM" \
	    $(BUILDDIR)/fixtures/FDAUTO.$*.in > $(BUILDDIR)/fixtures/FDAUTO.$*.out && \
	MTOOLS_SKIP_CHECK=1 mcopy -o \
	    -i $@@@$(INSTALLED_FIXTURE_OFFSET) \
	    $(BUILDDIR)/fixtures/FDAUTO.$*.out ::/FDAUTO.BAT && \
	rm -f $(BUILDDIR)/fixtures/FDAUTO.$*.in $(BUILDDIR)/fixtures/FDAUTO.$*.out

# Real-mode fixtures — the two tests that the pattern rule above cannot express.
# It appends the .COM to FDAUTO's tail and leaves FDCONFIG alone, so the guest
# comes up on the default menu entry (JEMMEX = V86).  These two must run in REAL
# mode (kbpoll: the interpreter delivers no IRQs under V86 yet; lfbtest: unreal-
# mode LFB access needs real mode), so their builders also rewrite FDCONFIG.SYS
# MENUDEFAULT to menu 4 (HIMEMX only) and put the .COM at FDAUTO's head.  The
# recipe delegates to the script rather than duplicating that; these rules exist
# so `make new-qemu CONFIG=experiments/ini/{input/kbpoll-rm,video/lfbtest}.ini` resolves on its
# own instead of failing with "no rule" until you run the builder by hand.
$(BUILDDIR)/fixtures/kbpoll-rm.img: experiments/masters/installed/FD14FLP-installed.img \
                                       $(BUILDDIR)/tests/kbpoll.com \
                                       tools/build-kbpoll-fixture.sh | $(BUILDDIR)
	tools/build-kbpoll-fixture.sh

# ★testcpu 계열 실모드 픽스처 — `tools/build-testcpu-fixture.sh <class>` 가 만든다.
#   규칙이 «없어서» `make new-qemu CONFIG=experiments/ini/cpu/tcpuirq-rm.ini` 가
#   "no rule" 로 죽었고, 그것이 「image build FAILED」로 기록돼 **그 오라클을 못
#   돌리는 이유**가 되었다 (`64b42de1` — 그리고 그 커밋이 Win95 를 죽였다).
#   스크립트는 내내 멀쩡했다.  ∴ 문을 열어 둔다.
$(BUILDDIR)/fixtures/%-rm.img: experiments/masters/installed/FD14FLP-installed.img \
                                       $(BUILDDIR)/tests/%.com \
                                       tools/build-testcpu-fixture.sh | $(BUILDDIR)
	bash tools/build-testcpu-fixture.sh $*

$(BUILDDIR)/fixtures/lfbtest.img: experiments/masters/installed/FD14FLP-installed.img \
                                       $(BUILDDIR)/tests/lfbtest.com \
                                       tools/build-lfbtest-fixture.sh | $(BUILDDIR)
	tools/build-lfbtest-fixture.sh

# Duke3D VBE 800x600 repro fixture.  Not the .COM
# pattern rule above: nothing is compiled, the injected files are a stashed
# DUKE3D.CFG and an FDAUTO that launches the game.  Named duke800.img rather
# than installed-duke800.img so the installed-%.img pattern (which would demand
# build/tests/duke800.com) does not claim it.
$(BUILDDIR)/fixtures/duke800.img: experiments/masters/installed/FD14FLP-installed.img \
                                       experiments/lib/doskit/SETUP-CF/DUKE3D-vbe800x600.CFG \
                                       tools/build-duke800-fixture.sh | $(BUILDDIR)
	tools/build-duke800-fixture.sh

# Run image — ONE PER INI, named by the ini's path:
#     experiments/ini/win95/koumei-cirrus.ini -> build/run/win95/koumei-cirrus.img
#     experiments/win95-virge-modeset.ini      -> build/run/win95-virge-modeset.img
# Every recipe bakes CONFIG-derived content (TOPOLOGY.INI / SETUP.INI /
# SNAPINIT.BIN) into the image's META, so the image's identity IS the ini.  It
# used to be named by its SOURCE (notdir of boot.image, or blank-<size>[-raw]):
# inis sharing a master or a blank size shared one file, and the next run of a
# sibling wiped your install (Win95 installs, 2026-10).  [experiment] name is not
# the key either — copied inis keep it (11 duplicate groups when measured).
# The path is unique by construction.  An ini outside the repo falls back to its
# basename.  `make run-clean` drops them all (build/ is disposable anyway).
RUN_KEY := $(basename $(patsubst experiments/%,%,$(patsubst experiments/ini/%,%,$(patsubst $(CURDIR)/%,%,$(abspath $(CONFIG))))))
RUN_KEY := $(if $(filter /%,$(RUN_KEY)),$(notdir $(RUN_KEY)),$(RUN_KEY))
# RUN_ROOT — tools/prun.sh · qrun.sh export their own (tools/osa-runlib.sh), so a headless run never
# re-creates the image a `make new` on the same ini has open (the VMM reopens it by path on every reset).
RUN_ROOT ?= $(BUILDDIR)/run
# The run's MACHINE FOLDER (docs/platform/DESIGN-INSTALL-LAYOUT.md) — what the VMM gets
# as META_MOUNT on the dev-box: SETUP/TOPOLOGY/BOOT .INI, CMOS.BIN, SNAPSHOT/,
# SCREENSHOT/, and disks/ — the run's own disk pool, handed over as $OSA_POOL (one ini
# = one machine, so its pool sits under its run folder; an install folder's pool is
# <install>/disks — DESIGN-INSTALL-LAYOUT.md).  Made by tools/make-machine-dir.sh;
# The appliance axes copy it INTO their image ($(APPLIANCE_IMG) — an install folder).
RUN_MACHINE := $(RUN_ROOT)/$(RUN_KEY)

# Library disks get the same reset-at-open as the boot disk: every guest-slot
# library disk the ini attaches (`disk = <name>`, kind = guest: doskit, winkit)
# is attached read-only with a copy-on-write overlay in $(RUN_LIBDIR) (§lib-cow —
# it was a full per-run copy until 2026-10-29), reset at open — see
# tools/run-lib-disks.sh for why (guest writes leaked across inis/cards).
# KEEP=1 keeps this ini's overlay.  The resulting KVM_HOST_DISKS list goes
# through a file so a failed copy fails the recipe instead of handing the VMM
# an empty list (empty = "enumerate every block device").
RUN_LIBDIR   := $(RUN_ROOT)/$(RUN_KEY).lib
RUN_LIB_LIST := $(RUN_LIBDIR).disks
RUN_LIB_PREP = @mkdir -p $(dir $(RUN_LIB_LIST)) && tools/run-lib-disks.sh $(CONFIG) $(RUN_LIBDIR) $(KEEP) > $(RUN_LIB_LIST)
# new / new-drm: the picker-only assets go as their source folders (OSA_FOLDER_VOLUMES), so their images are not baked —
# the appliance axes above attach the images.
RUN_FOLDER_LIST := $(RUN_LIBDIR).folders
RUN_LIB_PREP_FOLDERS = @mkdir -p $(dir $(RUN_LIB_LIST)) && tools/run-lib-disks.sh --folders $(CONFIG) $(RUN_LIBDIR) $(KEEP) > $(RUN_LIB_LIST) \
	&& tools/config.py folder-volumes $(CONFIG) > $(RUN_FOLDER_LIST)

# The guest's own disks ([disk.*] — docs/platform/DESIGN-GUEST-DISK.md): run copies in
# the run folder's disks/, handed to the VMM as $OSA_POOL (the disk pool — the VMM has
# no default for a lone machine folder).  Made with the machine folder: settings and
# guest disks reset together, KEEP=1 keeps both.  make-install-dir.sh moves them into
# the install folder's pool for the appliance axes.
RUN_DATADIR  := $(RUN_MACHINE)/disks

.PHONY: run-clean print-data-dir print-c-img print-machine-dir machine-dir
print-data-dir:
	@echo $(RUN_DATADIR)
print-machine-dir:
	@echo $(RUN_MACHINE)

# ---- [install] — the install folder an ini runs in (tools/config.py _install_validate) ----------
# boot = machine (default): this ini's machine boots, as every ini always has.
# boot = manager: OS Adapter Manager comes up — GRUB's first entry on a fresh install —
# with this ini's machine in machines/ (self = yes) or not (self = no = the first-install
# state), plus `machines = <ini> …`.  The appliance axes (new-qemu · qrun · new-install)
# leave GRUB's default on the Manager; the dev-box axes (make new · prun) run the VMM in
# $(RUN_INSTALL) — an install folder without a kernel — as OSA_MANAGER (tools/osa-runlib.sh
# osa_run_env decides by the folder: one with machines/ in it is an install folder).
# A bad [install] stops here — $(shell) swallows config.py's exit code, and the fallback
# (boot the machine) would quietly answer a different scenario than the ini names.
ifneq ($(wildcard $(CONFIG)),)
ifneq ($(shell tools/config.py get $(CONFIG) install.boot >/dev/null 2>&1 || echo bad),)
$(error [install] in $(CONFIG) is invalid: $(shell tools/config.py get $(CONFIG) install.boot 2>&1))
endif
endif
CFG_INSTALL_BOOT   := $(or $(call CFG_GET,install.boot),machine)
CFG_INSTALL_SELF   := $(or $(call CFG_GET,install.self),yes)
CFG_INSTALL_EXTRA  := $(call CFG_GET,install.machines)
INSTALL_TO_MANAGER := $(filter manager,$(CFG_INSTALL_BOOT))
# make-install-dir's machines + GRUB default.  $(1) = how this ini's own machine goes in
# (`--machine-dir N=DIR` or `--machine N=INI`), $(2) = its name.
INSTALL_MACHINE_ARGS = $(if $(filter yes,$(CFG_INSTALL_SELF)),$(1)) \
    $(foreach i,$(CFG_INSTALL_EXTRA),--machine $(basename $(notdir $(i)))=$(i)) \
    $(if $(INSTALL_TO_MANAGER),--default-manager,--default $(2))
RUN_INSTALL := $(RUN_MACHINE).install
RUN_TARGET  := $(if $(INSTALL_TO_MANAGER),$(RUN_INSTALL),$(RUN_MACHINE))
.PHONY: run-install-dir print-run-target
print-run-target:
	@echo $(RUN_TARGET)
# The dev-box install folder (boot = manager): reset at open like the machine folder
# (KEEP=1 keeps it — machines the Manager made in it stay).
run-install-dir:
	$(if $(KEEP),,@rm -rf $(RUN_INSTALL))
	tools/make-install-dir.sh $(RUN_INSTALL) --no-kernel --no-assets \
	    $(call INSTALL_MACHINE_ARGS,--machine-dir $(notdir $(RUN_KEY))=$(RUN_MACHINE),$(notdir $(RUN_KEY)))
# The guest C:'s run copy — what a script reads/writes to reach the guest's files
# after (or before) a run (the dev-box axes; the appliance image carries its own copy).
print-c-img:
	@echo $(RUN_DATADIR)/$$(tools/config.py c-image-name $(CONFIG))
run-clean:  ## run: delete the run folders (build/run, build/run-headless)
	rm -rf $(BUILDDIR)/run $(BUILDDIR)/run-headless

# ================================================================== #
# Values pulled from $(CONFIG)                                        #
# ================================================================== #
# Resolve the .efi disk + target instance once (instance-target prints
# two lines; head/tail picks each).  Downstream logic sees CFG_* names
# regardless of how the ini is laid out.
CFG_HOST_RAM_MB    := $(call CFG_GET,host.ram_mb)
CFG_HOST_SMP       := $(call CFG_GET,host.smp)
V2_EFI_DISK        := $(shell tools/config.py instance-target $(CONFIG) | head -1)
V2_TARGET_INST     := $(shell tools/config.py instance-target $(CONFIG) | tail -1)
V2_KIND            := $(firstword $(subst ., ,$(V2_EFI_DISK)))
CFG_GUEST_RAM_MB   := $(call CFG_GET,$(V2_TARGET_INST).ram_mb)
CFG_GUEST_SMP      := $(call CFG_GET,$(V2_TARGET_INST).smp)
CFG_GUEST_CPU      := $(call CFG_GET,$(V2_TARGET_INST).cpu)
# Sources of the guest disk images ([disk.*] image = …): masters, and fixtures that
# are make products — prerequisites of the launch targets so a fixture is (re)built
# before the run copies are made.
GUEST_IMG_SOURCES  := $(shell tools/config.py guest-images $(CONFIG) 2>/dev/null | awk -F'\t' '$$2 != "-" {print $$2}')
ifeq ($(V2_KIND),USB)
CFG_BOOT_BUS       := usb
else
CFG_BOOT_BUS       := ide
endif

# The guest PC as QEMU arguments for the native baseline, translated by
# tools/config.py (one token per line; tr folds newlines into a flat list).
DOS_DEVICE_ARGS    = $(shell tools/config.py qemu-devices $(CONFIG) --side native | tr '\n' ' ')

# Pivot dev-box: secondary host disks (non-.efi disks the ini attaches —
# installer ISOs, data sticks) as the pivot's KVM_HOST_DISKS list.  The .efi
# disk is the main disk (OS_ADAPTER_DISK); the pivot's auto-mount routing inserts
# these into guest slots per the meta TOPOLOGY/SETUP, as the EFI app did.
# The list is made at RECIPE time by $(RUN_LIB_PREP) (library disks swapped for
# their run copies), not here at parse time.

# The run's machine folder, from $(CONFIG) (tools/make-machine-dir.sh): reset at open
# (§KEEP below) — KEEP=1 opens it as it stands.  A master's NVRAM (<master>.nvram/ —
# CMOS.BIN · CMOSREAL.BIN) is copied in, since a period BIOS keeps its settings there.
# The guest's disks land in its disks/ (DESIGN-GUEST-DISK.md).
machine-dir: $(CONFIG) $(GUEST_IMG_SOURCES) | $(BUILDDIR)
	@mkdir -p $(dir $(RUN_MACHINE))
	tools/make-machine-dir.sh --config $(CONFIG) $(if $(KEEP),--keep) $(RUN_MACHINE)

# Library disks the ini attaches (`disk = <name>` — the media libraries, doskit, the
# dev-built FreeDOS installer, test fixtures) are build outputs the GPT wrapper does not
# name, so `make` would otherwise launch with a stale or missing one.  config.py
# build-deps emits each one's image path; we tie them in as deps of the launch targets
# (new / new-drm / new-qemu) and the generic library rule bakes them.
INSTALL_MEDIA_DEPS := $(shell tools/config.py build-deps $(CONFIG))
RUN_DISK_DEPS      := $(shell tools/config.py build-deps $(CONFIG) --folders 2>/dev/null)

# KEEP — open the run as it stands instead of remaking it from the ini.
# "Remake vs reuse" is orthogonal to the launch tier (dev-box / DRM / QEMU
# appliance), so it's a single flag shared by new / new-drm / new-qemu rather than
# a separate run-* target per tier.  Unset (default): the machine folder (and the
# appliance image) is remade from $(CONFIG).  KEEP=1: the machine folder keeps its
# disks, CMOS and SNAPSHOT/ (e.g. relaunch DRM on a saved snapshot:
# `make new-drm KEEP=1`).  `usb` is intentionally excluded — it writes a fresh
# appliance image to removable media.
#
# ★KEEP is an OPEN-time contract, not a save one.  It says what state a run
# STARTS from; it never decides whether this run's writes are kept.  The guest
# always writes straight through to the image and nothing is discarded on exit,
# so the default is not "ephemeral" — it is "reset at open".  Consequences that
# surprise people: a KEEP=1 run's writes are still there for the next KEEP=1
# run, AND a default (no-KEEP) run's writes are too — the wipe happens when the
# NEXT no-KEEP run starts, not when this one ends.
#
# The save side is a separate, orthogonal knob: SNAPSHOT=1 (appliance/
# run-disk-qemu.sh) gives QEMU `snapshot=on`, so guest writes land in a
# throwaway overlay and are dropped at exit.  The two compose:
#   (default)            reset at open, writes persist
#   KEEP=1               open as-is,    writes persist
#   SNAPSHOT=1           reset at open, writes dropped
#   KEEP=1 SNAPSHOT=1    open as-is,    writes dropped  (read-only resume)
#
# new-qemu's run state lives in its own image ($(APPLIANCE_IMG) — the machine folder
# is copied INTO it), so KEEP=1 there opens that image as it stands (snapshots and
# guest writes intact).  It still refreshes the kernel + initramfs, and the initramfs
# is where the VMM lives, so `make new-qemu KEEP=1` opens yesterday's data with the
# code you built just now (BUILD_APPLIANCE below).

# `make new` — build the pivot VMM + an ini-derived boot image (ESP + META) and the
# guest disk images ($(RUN_DATADIR)), then launch the pivot in dev-box mode (META via
# the boot image = OS_ADAPTER_DISK, guest disks via $OSA_POOL).  Rebuilt fresh unless
# KEEP=1 (see above).
# Debug knobs forwarded through sudo to the VMM (`make new KVM_X=1 ...`).
#
# sudo drops the environment, so every knob has to be named here to reach the
# process.  One that is NOT listed is not an error — make accepts it, sudo drops
# it, and the run comes back with no trace of it.  That silence has cost a full
# repro cycle: KVM_SCROLL_LOG was set on the command line and the log was empty,
# which reads exactly like "the instrumentation does not fire".
#
# ★목록은 «손으로» 관리하지 않는다 — VMM 소스에서 유도한다 (통일, 2026-08-19).
#
# 전에는 여기 이름을 손으로 적었고, 그 결과 코드가 읽는 149개 중 **16개만** 등록돼
# 있었다.  나머지는 명령줄에 줘도 에러 없이 무시됐다 — 「계측을 켰다고 믿었는데 안
# 켜진」 상태이고, 한 세션에 두 번(KVM_DBG_CLASSES / KVM_DRM_GL) 밟았다.  이제
# `getenv()` 가 곧 등록이라 노브를 새로 만들면 통로는 자동으로 열린다.
#
# 목록이 커져도 전달 비용은 안 커진다: 아래 두 ARGS 는 «설정된 것만» 싣는다
# (`$(if $($(v)),…)`) — cmdline 길이는 사용자가 실제로 준 개수에만 비례한다.
# ★★`getenv()` 리터럴만 긁으면 «이름이 한 다리 건너 오는» 노브를 통째로 놓친다.
#   `f(&x, "KVM_…", …)` 처럼 이름이 **인수**면 위 정규식에 안 걸리고, 그건
#   「명령줄에 줘도 sudo 가 조용히 버린다」는 바로 그 실패 모드다.
# ∴ `KVM_*` **문자열 리터럴**도 함께 긁는다.  과수집은 무해하다 — 아래 ARGS 가
#   «설정된 것만» 싣기 때문이다 (cmdline 길이는 사용자가 준 개수에만 비례한다).
ALL_KNOBS := $(shell { grep -rhoE 'getenv\("[A-Za-z_][A-Za-z0-9_]*"\)' src/ 2>/dev/null \
                       | sed -E 's/getenv\("(.*)"\)/\1/'; \
                       grep -rhoE '"KVM_[A-Z0-9_]+"' src/ 2>/dev/null \
                       | tr -d '"'; } | sort -u)
# 전달하지 «않는» 것.  둘뿐이고 이유가 서로 다르다:
#   · 호스트 세션 변수 — 노브가 아니라 우리가 붙어야 할 세션의 좌표.  값을 지어내면
#     안 되고 사용자 환경에서 그대로 물려받아야 한다 (아래 HOST_SESSION_ENV).
#   · 하니스 배선 — 실행 스크립트/레시피가 «자기가» 채우는 경로·핸들.
KNOB_EXCLUDE := PULSE_SERVER XDG_RUNTIME_DIR PIPEWIRE_REMOTE \
                META_MOUNT OS_ADAPTER_DISK OS_ADAPTER_BOOT_GUID OS_ADAPTER_RESET_DONE \
                KVM_HOST_DISKS KVM_RUN_SECS OSA_POOL OSA_ASSETS OSA_HOST_RO \
                PATH LANG HOME
DEV_RUN_ENV := $(filter-out $(KNOB_EXCLUDE),$(ALL_KNOBS))
DEV_RUN_ENV_ARGS = $(foreach v,$(DEV_RUN_ENV),$(if $($(v)),$(v)=$($(v)) ))
# 같은 목록을 어플라이언스 축으로: 커널 cmdline 의 `osaenv.NAME=VALUE` 토큰.
# ★appliance-init 은 여기 실린 것을 그대로 export 한다 — 저쪽에서 다시 거르면
# «양쪽이 각자 아는 목록» 이 두 개가 되고, 그게 이 통일이 없앤 문제다.
APPLIANCE_ENV_ARGS = $(foreach v,$(DEV_RUN_ENV),$(if $($(v)),osaenv.$(v)=$($(v)) ))

# ---- 실기(베어메탈) 이미지에만 싣는 값 ---------------------------------------
# ★「실기에서만 참인 사실」에 대한 값이 여기 온다.  make usb 만 이걸 붙이고
# new-qemu / new-drm / make new 는 안 붙인다 — 이 세 축은 이미 켜져 있는 화면
# 위의 «창» 에 그리므로, 아래 값이 고치려는 현상 자체가 존재하지 않는다.
#
# POST_WARMUP_MS — 전원 투입 이래 신호를 한 번도 못 받은 모니터는 우리가
#   모드셋한 뒤 링크를 잡는 동안 아무것도 내보내지 않는다.  이 기계는 화면이
#   둘인데 UEFI/GRUB 이 A 를 쓰고 우리는 B 를 받아서, 가상 POST 의 진행형
#   구간(메모리 카운트업 + 체크리스트 등장)이 통째로 그 창 안에 들어가 앉는다 —
#   사용자가 카운트업이 차오르는 것을 단 한 번도 못 봤다.  2026-08-20 실기 실측
#   으로 그 창이 ~2 s.
#
#   ★그런데 기본값은 0 이다 (사용자 결정, 2026-08-20).  홀드는 «맞는 값» 을 아는
#   경우에만 이득인데, 그 값을 알 방법이 없다: 모니터가 언제 그림을 내보내기
#   시작하는지는 DRM/KMS 가 알려주지 않고(커널의 앎은 CRTC 에서 끝난다), 링크를
#   잡는 시간은 패널마다 다르다.  너무 짧으면 여전히 안 보이고, 너무 길면
#   «Memory Test: 0K 에 멈춰 있는 화면» 을 보여주는데 **그 자체가 어색하다** —
#   고치려던 것보다 나쁜 화면을 기본으로 만들 수는 없다.
#
#   그래서 아는 사람이 켜는 값으로 남긴다 (USB 의 GRUB 메뉴에서 `e` 로
#   osaenv.POST_WARMUP_MS=N 을 덧붙여도 된다).
#       make usb POST_WARMUP_MS=1500     (그 기계에 맞는 값으로 구움)
#   재부팅에는 값이 있어도 안 걸린다 (host/reset.c 가 REEXEC 를 남긴다).
#   Setup 이 이 항목을 소유하게 되면 여기서 빠진다.
POST_WARMUP_MS ?= 0
# sudo 가 지워 버리는 «세션 좌표» — 노브가 아니므로 값이 아니라 존재를 물려받는다.
HOST_SESSION_ENV = DISPLAY,XAUTHORITY,XDG_RUNTIME_DIR,PULSE_SERVER,DBUS_SESSION_BUS_ADDRESS,PIPEWIRE_REMOTE
# 명령줄에 준 노브 중 목록에 없는 것 = 오타이거나 죽은 이름.  침묵 대신 경고.
UNREG_ENV = $(strip $(foreach v,$(.VARIABLES),\
              $(if $(filter command line,$(origin $(v))),\
                $(if $(filter KVM_% OSA_% JIT_% VGA_% MPU401_% SB16_% PIT_% IRQ0_% TIMER_%,$(v)),\
                  $(if $(filter $(v),$(DEV_RUN_ENV)),,$(v))))))
WARN_UNREG = $(if $(UNREG_ENV),@echo "  [warn] 코드가 읽지 않는 노브: $(UNREG_ENV) — 오타이거나 사라진 이름이다";)

# ★VMM 을 돌리는 모든 타깃은 이 조각을 «반드시» 거친다.
#
# 타깃마다 손으로 붙이면 하나가 빠지고, 그 타깃에서만 노브가 죽는다 — 2026-08-19 의
# new-drm 이 정확히 그 상태였다: 이름은 등록돼 있는데 타깃이 목록을 안 써서
# UNREG_ENV 경고조차 침묵했다 (경고는 «이름» 을 검사하지 «경로» 를 검사하지 않는다).
# `make knob-check` 가 이제 그 경로까지 본다.
#
# ★KVM_RUN_SECS 는 «하니스 배선» 이라 KNOB_EXCLUDE 에 있고 여기서 한 번만 대입한다
# (중복 대입의 나중 값이 이기는 것에 기대면 읽는 사람이 알 수 없다).  기본 0 = 무한.
# 명령줄에서 주면 그 값이 그대로 들어가며, **그것이 new-drm 의 탈출구다**: 입력이
# 앱에 안 닿는 사고가 나면 화면·키보드로는 못 빠져나오고, 시간 제한이 유일하게
# 남는 자동 종료다 (2026-08-19 실기 사고).  Ctrl+C 도 듣는다 — SIGINT 은 우리가
# 핸들러를 안 거는 신호다(host/reset.c 의 not_routine).
# OSA_MEDIA_OVERLAY_DIR — where guest writes into an image inserted from a picker-only library
# disk land (made / reset by run-lib-disks.sh; DESIGN-MEDIA-LIBRARY.md §붙이는 규칙 Ⓓ).
RUN_KNOBS = KVM_HOST_DISKS="$$(cat $(RUN_LIB_LIST))" OSA_FOLDER_VOLUMES="$$(paste -sd';' $(RUN_FOLDER_LIST))" OSA_POOL=$(abspath $(RUN_DATADIR)) OSA_MEDIA_OVERLAY_DIR=$(abspath $(RUN_LIBDIR))/overlay KVM_RUN_SECS=$(if $(KVM_RUN_SECS),$(KVM_RUN_SECS),0) $(DEV_RUN_ENV_ARGS)

# ── VGA 회귀 «빠른 층» ────────────────────────────────────────────────────
# VGA/렌더를 건드린 커밋마다 돌린다.  장면 목록 = tools/vgareg/scenes.tsv.
#   make vga-reg                      # 표의 장면 전부
#   make vga-reg SCENES="duke3d800-cirrus"
#   make vga-reg KNOBS="KVM_SCROLL_PUSH=0"      # A/B
# 산출물은 프로젝트 루트에 vgareg-*.png / vgareg-*.log / vgareg-summary.txt.
.PHONY: vga-reg
vga-reg:  ## check: video regression scenes               SCENES="<name> …"
	@KNOBS="$(KNOBS)" tools/vgareg/run.sh $(SCENES)

# 통로 점검 — 이름 / 경로 / 어플라이언스 필터를 한 번에 본다.
# ── 스텐실 «브릿지» 단위 검증기 (M2) ─────────────────────────────────────
# 게스트도 KVM 도 없이 실기 CPU 에서 브릿지 바이트를 실행하고 «절대» 오라클로
# 판정한다.  기존 오라클이 브릿지를 구조적으로 못 보기 때문에 따로 있다 —
# SWEEP 은 max_insn=1 이라 스텐실2 가 없다.  상세는 그 파일 머리말.
jit-bridge-test:  ## check: the JIT bridge code, on this CPU
	@cc -O2 -Wall -Wextra -Isrc src/guest/cpu/x86/jit/jit_bridge_test.c -o $(BUILDDIR)/jit-bridge-test
	@$(BUILDDIR)/jit-bridge-test

knob-check:
	@echo "코드가 읽는 이름 : $(words $(ALL_KNOBS))"
	@echo "전달 대상        : $(words $(DEV_RUN_ENV))"
	@echo "제외             : $(KNOB_EXCLUDE)"
	@echo "-- 실행 줄이 공유 매크로(RUN_KNOBS)를 쓰는가:"
	@bad=`grep -n 'dev-run-vmm.sh' Makefile | grep -v 'RUN_KNOBS' || true`; \
	 if [ -n "$$bad" ]; then echo "   ★누락:"; echo "$$bad" | sed 's/^/     /'; exit 1; \
	 else echo "   OK — dev-run-vmm.sh 를 부르는 모든 줄이 RUN_KNOBS 를 지난다"; fi
	@echo "-- 어플라이언스를 굽는 줄이 노브(APPLIANCE_ENV_ARGS)를 싣는가:"
	@bad=`grep -n '^	$$(call BUILD_APPLIANCE' Makefile | grep -v 'APPLIANCE_ENV_ARGS' || true`; \
	 if [ -n "$$bad" ]; then echo "   ★누락:"; echo "$$bad" | sed 's/^/     /'; exit 1; \
	 else echo "   OK — BUILD_APPLIANCE 를 부르는 모든 줄이 APPLIANCE_ENV_ARGS 를 지난다"; fi
	@echo "-- 어플라이언스가 2차 필터를 두지 않는가:"
	@if grep -q 'only KVM_\*/OSA_\*' appliance/appliance-init 2>/dev/null; then \
	   echo "   ★appliance-init 이 아직 자기 목록으로 거른다"; exit 1; \
	 else echo "   OK — cmdline 에 실린 것을 그대로 export 한다"; fi
	@# ★2026-09-24: 노브 개명(2acac788)이 VMM 쪽만 바뀌어 appliance-init 이 옛 이름
	@# (KVM_HOST_DISKS_SCAN_ALL·OSA_GPU_PENDING·KVM_LOG_FILE …)을 내보내고 있었다 —
	@# dev 경로는 이름을 그대로 넘겨 멀쩡했으니 어플라이언스에서만 조용히 끊겼다.
	@echo "-- 어플라이언스가 VMM 에 넘기는 이름을 코드가 읽는가:"
	@bad=""; for v in `grep -oE 'export [A-Za-z_][A-Za-z0-9_]*=' appliance/appliance-init | sed 's/export //;s/=//' | sort -u` \
	                 `grep -ohE 'osaenv\.[A-Z_][A-Z0-9_]*=\$$\(' Makefile | sed 's/osaenv\.//;s/=.*//' | sort -u`; do \
	   case "$$v" in LD_*|LIBGL_*|GBM_*|DRIRC_*|__EGL_*) continue;; esac; \
	   case " $(ALL_KNOBS) " in *" $$v "*) ;; *) bad="$$bad $$v";; esac; \
	 done; \
	 if [ -n "$$bad" ]; then echo "   ★코드가 안 읽는 이름:$$bad"; exit 1; \
	 else echo "   OK — appliance-init export · Makefile osaenv 전부 getenv 목록에 있다"; fi

# ★VT 에서 `make new` 를 «거부» 한다 (2026-08-19 실기 사고).
#
# VT 에는 X 가 없어 SDL 이 KMSDRM 백엔드를 자동 선택한다.  화면은 정상으로 뜨므로
# `new` 와 `new-drm` 이 **겉보기에 같다** — 그게 이 사고의 원인이었다.  그런데 SDL 축
# 바이너리(build/kvm-vmm)는 `evdev.o` 를 링크하지 않아 `EVIOCGRAB` 도 KEY_POWER 잡기도
# 코드에 아예 없다.  결과는 조용히 통제 불능인 기계다: 키는 뒤의 콘솔로 새고, 전원키는
# 호스트 ACPI 가 먹어 클린 종료 없이 꺼진다 (실제로 그렇게 꺼졌다).
#
# 경고로는 부족하다 — 부팅 로그 수백 줄에 묻힌다.  겉보기가 같은 두 경로를 가르는
# 것은 «막는 것» 뿐이다.
check-gui-session:
	@if [ -z "$$DISPLAY$$WAYLAND_DISPLAY" ] && [ -z "$(ALLOW_SDL_ON_VT)" ]; then \
	    echo ""; \
	    echo "  ★거부: X/Wayland 세션이 없다 — VT 로 보인다."; \
	    echo ""; \
	    echo "  VT 에서 SDL 축(make new)은 KMSDRM 으로 떨어져 화면은 뜨지만 입력을"; \
	    echo "  잡지 못한다 (이 바이너리엔 evdev grab 이 링크돼 있지 않다).  키는 뒤의"; \
	    echo "  콘솔로 새고 전원키는 호스트가 먹는다 = 기계가 통제 불능이 된다."; \
	    echo ""; \
	    echo "  → 실기 표시/입력 티어:  make new-drm CONFIG=$(CONFIG) KVM_RUN_SECS=45"; \
	    echo "  → 그래도 강행:          make new ALLOW_SDL_ON_VT=1"; \
	    echo ""; \
	    exit 1; \
	fi

# `make new`'s full log (see the recipe below)
RUN_LOG = $(RUN_MACHINE).log
new: check-gui-session env-check pivot $(if $(DRM),pivot-drm) $(RUN_DISK_DEPS) $(GUEST_IMG_SOURCES)  ## run: a machine in a window                CONFIG=<ini> KEEP=1 DRM=1 CPU=JIT_ONLY|HV_ONLY|HYBRID
	$(WARN_UNREG)
	@# §run-keep: a previous run carrying a user snapshot is moved aside, not reset.
	$(if $(KEEP),,@tools/run-keep.sh $(RUN_MACHINE) $(CONFIG))
	$(MAKE) --no-print-directory machine-dir CONFIG=$(CONFIG)
	$(if $(INSTALL_TO_MANAGER),$(MAKE) --no-print-directory run-install-dir CONFIG=$(CONFIG))
	$(RUN_LIB_PREP_FOLDERS)
	@# The run's whole log also lands in a file beside the run image; earlier runs' logs go
	@# to <run>.logs/<end time>.log (newest 20) — a run the user drove can be read afterwards
	@# without copying the terminal.  The VMM's own exit status is what make sees, not tee's.
	@if [ -f $(RUN_LOG) ]; then mkdir -p $(RUN_LOG:.log=.logs) && \
	    mv -f $(RUN_LOG) $(RUN_LOG:.log=.logs)/$$(date -r $(RUN_LOG) +%Y%m%d-%H%M%S).log && \
	    ls -1t $(RUN_LOG:.log=.logs)/*.log | tail -n +21 | xargs -r rm -f; fi
	@echo "[new] log → $(RUN_LOG)"
	@# The desktop compositor costs ~2 frames on everything the window shows (tools/no-compositor.sh):
	@# off while the VMM runs, back after.  NO_COMPOSITOR=0 leaves it alone.
	@# DRM=1 — the same run on the real-hardware display/input tier (kvm-vmm-drm: KMS page
	@# flips + evdev, as on the appliance USB), typed here with history and clipboard: the
	@# VMM goes to a fresh VT and the desktop comes back when it ends (tools/run-on-vt.sh).
	$(if $(DRM),$(NEW_RUN_DRM),$(NEW_RUN_SDL))

NEW_RUN_DRM = tools/run-on-vt.sh $(RUN_LOG) $(RUN_LOG).rc env $(RUN_KNOBS) $(CURDIR)/tools/dev-run-vmm.sh $(abspath $(RUN_TARGET)) $(abspath $(KVM_VMM_DRM)); rc=$$?; tail -n 15 $(RUN_LOG); echo "[new] DRM run log → $(RUN_LOG) (rc=$$rc)"; exit $$rc
NEW_RUN_SDL = { NO_COMPOSITOR=$(NO_COMPOSITOR) tools/no-compositor.sh sudo --preserve-env=$(HOST_SESSION_ENV) $(RUN_KNOBS) tools/dev-run-vmm.sh $(abspath $(RUN_TARGET)) $(KVM_VMM) 2>&1; echo $$? > $(RUN_LOG).rc; } | tee $(RUN_LOG); exit $$(cat $(RUN_LOG).rc)

# Convenience wrapper: dev-built FreeDOS kernel via default-dev.ini.
new-dev:
	$(MAKE) new CONFIG=experiments/ini/freedos/default-dev.ini

# ================================================================== #
# The appliance image (new-qemu · qrun · usb) — an INSTALL FOLDER    #
# ================================================================== #
#
# docs/platform/DESIGN-INSTALL-LAYOUT.md ② (2026-11-13): GPT = ESP (a standalone GRUB
# holding the install folder's loader.cfg) + ONE volume whose top level IS the install
# folder — boot/ (kernel · initramfs · Mesa · GPU firmware · MIDI · grub/machines.cfg)
# + machines/<ini name>/ (this run's machine folder, hard-linked from $(RUN_MACHINE)).
# No META partition: appliance-init finds the volume by the osa.vol= UUID that
# machines.cfg passes, and binds the machine folder at /meta.
#   firmware (OVMF) -> ESP GRUB -> boot/bzImage + initramfs.gz on the volume -> PID 1
#   (our /init) -> the VMM (kvm-vmm-drm, in the initramfs) -> SeaBIOS -> the guest.
#
# The harness axes (new-qemu · qrun) make that volume ext4: tools/vol-file.sh edits it
# in place, root-free (debugfs) — OSAENV / TRAP / JITBUDGET / qrun --meta-put / meta-get,
# and a KEEP=1 refresh of the kernel + initramfs.  `make usb` makes it exFAT (every OS
# reads it — the user can copy disk images off the stick).
#
# KEEP (an OPEN-time contract — §KEEP above): unset = the image is remade from the ini;
# KEEP=1 = the existing image opens as it stands (the guest's writes, snapshots), with
# its kernel + initramfs + machines.cfg refreshed so it runs the code built now (the
# initramfs carries the VMM).  NO_MESA / NO_GPU / NO_MIDI leave that asset out — CPU
# postfx · firmware framebuffer · a silent MIDI port, all supported.
APPLIANCE_KERNEL  = $(BUILDDIR)/appliance-bzImage
APPLIANCE_IMG     = $(RUN_MACHINE).appliance.img
APPLIANCE_DIR     = $(RUN_MACHINE).appliance
APPLIANCE_MACHINE = $(notdir $(RUN_KEY))
APPLIANCE_ASSET_FLAGS = $(if $(NO_MESA),--no-mesa) $(if $(NO_GPU),--no-gpu) $(if $(NO_MIDI),--no-midi)

# $(call BUILD_APPLIANCE,<volume fs>,<image>,<make-install-dir flags>,<kernel cmdline extras>)
define BUILD_APPLIANCE
	@if [ -n "$(KEEP)" ] && [ -f $(2) ] && tools/vol-file.sh $(2) test /boot/grub/machines.cfg 2>/dev/null; then \
	    echo "[appliance] KEEP=1: $(2) as it stands — kernel · initramfs · machines.cfg refreshed"; \
	    $(if $(filter yes,$(CFG_INSTALL_SELF)),mkdir -p $(APPLIANCE_DIR)/machines/$(APPLIANCE_MACHINE) &&) \
	    tools/make-install-dir.sh $(APPLIANCE_DIR) --boot-only $(if $(INSTALL_TO_MANAGER),--default-manager,--default $(APPLIANCE_MACHINE)) $(3) $(if $(strip $(4)),--kernel-args "$(strip $(4))") >/dev/null && \
	    for f in bzImage initramfs.gz $(if $(INSTALL_TO_MANAGER),,grub/machines.cfg); do tools/vol-file.sh $(2) put $(APPLIANCE_DIR)/boot/$$f /boot/$$f || exit 1; done; \
	else \
	    { [ -z "$(KEEP)" ] || [ ! -f $(2) ]; } || echo "[appliance] KEEP=1 ignored: $(2) is not an install-folder image (old layout?) — remade"; \
	    $(MAKE) --no-print-directory machine-dir CONFIG=$(CONFIG) && \
	    rm -rf $(APPLIANCE_DIR)/machines $(APPLIANCE_DIR)/manager && \
	    tools/make-install-dir.sh $(APPLIANCE_DIR) $(call INSTALL_MACHINE_ARGS,--machine-dir $(APPLIANCE_MACHINE)=$(RUN_MACHINE),$(APPLIANCE_MACHINE)) $(APPLIANCE_ASSET_FLAGS) $(3) \
	        $(if $(strip $(4)),--kernel-args "$(strip $(4))") && \
	    tools/make-install-disk.sh --install $(APPLIANCE_DIR) --out $(2) --fs $(1) --vol-dir / --part-name "OS Adapter"; \
	fi
endef

# A one-line file in the machine folder ON the image (= /meta/<name> to appliance-init):
# value set → written, empty → removed, so a reused (KEEP=1) image never carries a stale one.
#   TRAP=<spec>      — unified trap (docs/debug/DESIGN-TRAP.md), e.g. resume/con
#   JIT_BUDGET=<N>   — JIT-budget bisection (GRUB boots can't vary the cmdline per run)
# $(call APPLIANCE_MFILE,<name>,<value>)
define APPLIANCE_MFILE
	@$(if $(2),printf '%s\n' '$(2)' > $(BUILDDIR)/.metaval && tools/vol-file.sh $(APPLIANCE_IMG) put $(BUILDDIR)/.metaval /machines/$(APPLIANCE_MACHINE)/$(1) && echo "  [appliance] /meta/$(1)=$(2)",tools/vol-file.sh $(APPLIANCE_IMG) rm /machines/$(APPLIANCE_MACHINE)/$(1))
endef

# Thin appliance kernel — heavy build (fetches + compiles the pinned kernel), so
# it is NOT rebuilt unconditionally.  But "only built when absent", which is what
# this rule used to say, is the wrong other extreme: the kernel has three real
# inputs and editing any of them changed nothing.  config-fragment in particular
# is a file we do edit (it carries the KVM/DRM/evdev choices the appliance needs),
# and a kernel that silently stayed at the previous config is the same class of
# lie as a stale .COM — worse, because the symptom shows up as a missing device
# in the guest rather than as a build message.  Naming the three inputs keeps the
# build incremental AND honest; the kernel source tree itself is pinned by
# VERSION, so it cannot drift underneath them.
$(APPLIANCE_KERNEL): appliance/kernel/VERSION appliance/kernel/config-fragment \
                     appliance/kernel/build.sh $(wildcard appliance/kernel/patches/*.patch)
	appliance/kernel/build.sh

# initramfs = busybox + /init + the DRM VMM (+ lib closure) + KVM modules.
# Always refreshed so it carries the current VMM build (the script rebuilds
# kvm-vmm-drm itself); needs the generated SeaBIOS/config/DSDT headers first.
.PHONY: appliance-initramfs appliance-image print-appliance-img print-appliance-machine
# BusyBox, pinned and built by us like the kernel (not the build host's package)
APPLIANCE_BUSYBOX = $(BUILDDIR)/appliance-busybox
$(APPLIANCE_BUSYBOX): appliance/busybox/VERSION appliance/busybox/config-fragment appliance/busybox/build.sh appliance/busybox/fetch.sh
	appliance/busybox/build.sh

appliance-initramfs: $(PIVOT_GEN_DEPS) $(APPLIANCE_BUSYBOX)
	appliance/build-initramfs.sh

# `make new-qemu` — the appliance in QEMU + OVMF.  `make new-qemu HEADLESS=1` for serial-only.
new-qemu: $(APPLIANCE_KERNEL) appliance-initramfs $(INSTALL_MEDIA_DEPS) $(GUEST_IMG_SOURCES)  ## run: boot the whole appliance in QEMU     CONFIG=<ini> KEEP=1 HEADLESS=1
	$(WARN_UNREG)
	$(call BUILD_APPLIANCE,ext4,$(APPLIANCE_IMG),,$(APPLIANCE_ENV_ARGS))
	$(call APPLIANCE_MFILE,JITBUDGET,$(JIT_BUDGET))
	$(call APPLIANCE_MFILE,TRAP,$(TRAP))
	$(RUN_LIB_PREP)
	@# the QEMU window goes through the desktop compositor too — off while it runs (tools/no-compositor.sh)
	IMG=$(APPLIANCE_IMG) PIVOT_HOST_DISKS="$$(cat $(RUN_LIB_LIST))" QEMU_SMP=$(CFG_HOST_SMP) $(if $(HEADLESS),,NO_COMPOSITOR=$(NO_COMPOSITOR) tools/no-compositor.sh) appliance/run-disk-qemu.sh $(if $(HEADLESS),,gui)

# Build-only variant of new-qemu (no run): builds the appliance disk image for
# CONFIG and stops.  Used by tools/qrun.sh, which then launches run-disk-qemu.sh
# under its own detached lifecycle (DESIGN-DEBUG-PIVOT pillar 6).
appliance-image: $(APPLIANCE_KERNEL) appliance-initramfs $(INSTALL_MEDIA_DEPS) $(GUEST_IMG_SOURCES)
	$(call BUILD_APPLIANCE,ext4,$(APPLIANCE_IMG),,$(APPLIANCE_ENV_ARGS))
	$(call APPLIANCE_MFILE,JITBUDGET,$(JIT_BUDGET))
	$(call APPLIANCE_MFILE,TRAP,$(TRAP))

print-appliance-img:
	@echo $(APPLIANCE_IMG)
# the machine's folder on the image's volume: /machines/<this> (= /meta in the appliance)
print-appliance-machine:
	@echo $(APPLIANCE_MACHINE)

# `make new-install` — INSTALL-FOLDER boot (docs/platform/DESIGN-INSTALL-LAYOUT.md ①) under
# QEMU + OVMF: an install folder (tools/make-install-dir.sh — boot/ + machines/<ini name>/)
# copied onto a HOST volume (INSTALL_FS = ntfs | ext4 | exfat) of a test disk whose ESP
# GRUB plays «the host's GRUB» (tools/make-install-disk.sh).  No partition of ours: the
# kernel, initramfs and machine are files on that volume.  KEEP=1 boots the existing disk
# as it stands.  NO_ASSETS=1 skips Mesa / MIDI / GPU firmware (faster to build).
# KARGS="kvm_run_secs=30" adds kernel cmdline tokens (a bounded run powers off by itself).
INSTALL_FS  ?= ntfs
INSTALL_DIR  = $(RUN_ROOT)/install/$(RUN_KEY)
INSTALL_IMG  = $(INSTALL_DIR).$(INSTALL_FS).img
.PHONY: new-install install-disk
install-disk: $(APPLIANCE_KERNEL) appliance-initramfs $(INSTALL_MEDIA_DEPS) $(GUEST_IMG_SOURCES)
	@if [ -n "$(KEEP)" ] && [ -f $(INSTALL_IMG) ]; then \
	    echo "[new-install] KEEP=1: $(INSTALL_IMG) as it stands"; \
	else \
	    rm -rf $(INSTALL_DIR)/machines $(INSTALL_DIR)/manager && \
	    tools/make-install-dir.sh $(INSTALL_DIR) $(call INSTALL_MACHINE_ARGS,--machine $(notdir $(RUN_KEY))=$(CONFIG),$(notdir $(RUN_KEY))) $(if $(NO_ASSETS),--no-assets) \
	        $(if $(strip $(APPLIANCE_ENV_ARGS) $(KARGS)),--kernel-args "$(strip $(APPLIANCE_ENV_ARGS) $(KARGS))") && \
	    tools/make-install-disk.sh --install $(INSTALL_DIR) --out $(INSTALL_IMG) --fs $(INSTALL_FS); \
	fi
new-install: install-disk  ## run: the same from an installed-computer disk   CONFIG=<ini> KEEP=1
	$(WARN_UNREG)
	$(RUN_LIB_PREP)
	IMG=$(INSTALL_IMG) PIVOT_HOST_DISKS="$$(cat $(RUN_LIB_LIST))" QEMU_SMP=$(CFG_HOST_SMP) $(if $(HEADLESS),,NO_COMPOSITOR=$(NO_COMPOSITOR) tools/no-compositor.sh) appliance/run-disk-qemu.sh $(if $(HEADLESS),,gui)

new-qemu-dev:
	$(MAKE) new-qemu CONFIG=experiments/ini/freedos/default-dev.ini

# ================================================================== #
# make new-drm — real-HW display/input tier (DRM-KMS + evdev)         #
# ================================================================== #
#
# Same dev-box run as `make new`, but with the FINAL-tier host backends:
# DRM-KMS scanout (real GPU page-flip) + evdev input — i.e. the pivot driving
# the actual hardware, not QEMU and not SDL/X11.  This is the cheapest "is the
# pivot real?" check before the appliance USB on a separate machine.
#
# REQUIREMENTS: run on a VT (Ctrl+Alt+F3, NOT under X) so DRM master is grantable,
# and as root for /dev/dri + /dev/input access.  Under X / non-root it degrades
# cleanly to headless (the guest still runs; you just get no window).  The build
# runs as you; only the binary is sudo'd, so build artifacts stay user-owned.
pivot-drm: $(PIVOT_GEN_DEPS)
	$(MAKE) --no-print-directory $(KVM_VMM_DRM)

# ★DEV_RUN_ENV_ARGS 를 빠뜨리지 말 것.  2026-08-19 까지 이 타깃에만 없어서, 화이트
# 리스트에 «이름이 등록된» 노브조차 여기서는 조용히 무시됐다 — UNREG_ENV 경고는
# 「목록에 없는 이름」만 잡지 「목록을 안 쓰는 타깃」은 못 잡기 때문이다.  실기 티어가
# 정확히 계측이 가장 필요한 축이라 손해가 컸다.
new-drm: pivot-drm $(RUN_DISK_DEPS)
	$(WARN_UNREG)
	$(MAKE) --no-print-directory machine-dir CONFIG=$(CONFIG)
	$(if $(INSTALL_TO_MANAGER),$(MAKE) --no-print-directory run-install-dir CONFIG=$(CONFIG))
	$(RUN_LIB_PREP_FOLDERS)
	sudo $(RUN_KNOBS) tools/dev-run-vmm.sh $(abspath $(RUN_TARGET)) $(KVM_VMM_DRM)

# Bare-metal USB (DESIGN-INSTALL-LAYOUT.md ②) — the stick a USER gets: the installer's own
# «② Install on a removable drive» (`osa-install usb`) on the installer's payload.  GRUB shows its menu
# (5 s), OS Adapter Manager is in it, the whole stick is used.  (Until 2026-12-16 this wrote
# the qrun test image: hidden menu, 1 s, default pinned to the test machine, 2.3 GB.)
#   make usb USB=/dev/sdX                         as a user's: no machines, the Manager only
#   make usb USB=/dev/sdX USB_MACHINES="a.ini …"  + these machines, as if made in the Manager
#   make usb-image [USB_MACHINES=…] [USB_IMG_MB=4096]   the same stick as a file ($(USB_IMG)),
#                                                 written on a QEMU USB drive — no root
# Knobs given to make (POSTFX_GL=0 …) go on the menu entries' kernel line.
# CONFIG is not used.  DESTRUCTIVE — tools/make-bare-usb.sh asks for the device name.
USB_IMG      = $(BUILDDIR)/usb/os-adapter.usb.img
USB_IMG_MB  ?= 4096
USB_SEED     = $(BUILDDIR)/usb/seed
USB_MACHINES ?=
USB_KARGS    = $(strip $(filter-out osaenv.POST_WARMUP_MS=0,$(APPLIANCE_ENV_ARGS)))
USB_WRITE_ARGS = $(if $(strip $(USB_MACHINES)),--seed $(USB_SEED)) $(if $(USB_KARGS),--kernel-args "$(USB_KARGS)")
.PHONY: usb usb-image usb-seed usb-dev
usb-seed: $(BUILDDIR)/osa-install
	@rm -rf $(BUILDDIR)/usb/seed
	$(if $(strip $(USB_MACHINES)),tools/make-install-dir.sh $(USB_SEED) --no-kernel --no-assets --no-freedos \
	    $(foreach i,$(USB_MACHINES),--machine $(basename $(notdir $(i)))=$(i)))
# New Machine's FreeDOS comes from a master on the library volume; with that not mounted the
# payload is made without it — a stick a user would never get, so stop.
USB_CHECK_FREEDOS = @ls $(BUILDDIR)/payload/FREEDOS/*.OSAD >/dev/null 2>&1 || { \
    echo "make usb: build/payload has no FreeDOS (see the [freedos] line above — is the library volume mounted?)" >&2; exit 1; }
usb-image: install-payload usb-seed  ## ship: that USB drive as an image file
	$(WARN_UNREG)
	$(USB_CHECK_FREEDOS)
	@mkdir -p $(dir $(USB_IMG))
	tools/usb-write-test.sh --bare-metal --size-mb $(USB_IMG_MB) $(USB_WRITE_ARGS) $(USB_IMG)
usb: install-payload usb-seed  ## ship: ★erase a USB drive and make it boot OS Adapter   USB=/dev/sdX
	$(WARN_UNREG)
	$(USB_CHECK_FREEDOS)
	tools/make-bare-usb.sh "$(USB)" $(USB_WRITE_ARGS)

usb-dev:
	$(MAKE) usb USB_MACHINES=experiments/ini/freedos/default-dev.ini USB=$(USB)

# ================================================================== #
# make new-dos — native QEMU+SeaBIOS baseline                         #
# ================================================================== #
#
# Boots boot.image directly (no OS Adapter layer).  The guest sees exactly
# what our emulator WOULD present: the ini's RAM · cards · sound · network · drives
# in QEMU's words, $(DOS_DEVICE_ARGS) (tools/ini_axes.py) + localtime RTC, PS/2 via
# -machine pc.  A card QEMU does not have stops it — the ini's [axis.qemu] says what
# to use there; `tools/config.py runs-on qemu <ini>` = what differs from the ini.
#  Use for triage per DEBUG-INFRA.md §7.6.
#
# snapshot=on keeps the image file pristine across runs.
# -nodefaults: without it QEMU silently adds an empty ide1-cd0 (and floppy0,
# sd0) that make DOS CD drivers report success even when $(CONFIG) specifies
# no CD at all.
# The guest disks come from DOS_DEVICE_ARGS (config.py qemu-devices --side native):
# each [disk.*] C: image as a flat raw — a master's expansion in build/osad-cache, a
# fixture as is, a blank in build/native-blank-* — with snapshot=on so it stays
# pristine.  `img-prep` makes those files (they are only NAMED at parse time).
.PHONY: img-prep
img-prep: $(GUEST_IMG_SOURCES)
	@tools/config.py qemu-devices $(CONFIG) --side native >/dev/null
	@tools/config.py --axis qemu img-prep $(CONFIG)

# isa-debugcon at port 0xE9 captures guest LOG output (e.g. our
# tools/tests/*.com test runners that OUT via 0xE9 LOG / 0x8A00 BREAK)
# into build/native-dos.log — the axis-3 counterpart of qrun.sh's
# host.log and Bochs's bochs.log.  Always-on so Layer 2 .COM tests
# come out of the box; SeaBIOS itself uses port 0x402 for its own
# debugcon, which we leave unwired (no axis-3 vs ours diff is taken
# on SeaBIOS internal chatter).
DOS_NATIVE_LOG	= $(BUILDDIR)/native-dos.log
# QEMU 오디오 = pa (pipewire-pulse · 소리는 그대로 호스트 스피커): QEMU 의 pipewire 백엔드로는 SB16 을 쓰는 앱이 간헐로 멈춘다 (5bed514d6 · 12-13).
DOS_QEMU_BASE	= qemu-system-x86_64 \
		-enable-kvm -cpu $(CFG_GUEST_CPU) \
		-smp $(CFG_GUEST_SMP) \
		-machine pc \
		-display gtk,gl=on \
		-nodefaults \
		$(DOS_DEVICE_ARGS) \
		-rtc base=localtime \
		-chardev file,id=guestdbg,path=$(DOS_NATIVE_LOG) \
		-device isa-debugcon,chardev=guestdbg,iobase=0xe9

# Blank HDD has no MBR → SeaBIOS falls through to CD per default boot
# order, mirroring [boot] priority=0xE0,0x80 in install configs.
new-dos: img-prep  ## compare: the same machine in plain QEMU        CONFIG=<ini>
	$(DOS_QEMU_BASE)

# Convenience wrapper: dev-kernel variant.
new-dos-dev:
	$(MAKE) new-dos CONFIG=experiments/ini/freedos/default-dev.ini

# ================================================================== #
# make new-bochs — Bochs baseline for device-emulation comparison     #
# ================================================================== #
#
# Builds Bochs from tools/bochs/ (auto-rebuild on source change)
# and boots the ini's guest disks via tools/brun.sh.  Used when triaging
# device emulation bugs where Bochs is the reference our code was
# ported from; matching internal state (e.g. CD ATAPI function-level
# behavior) is tighter here than a native-BIOS comparison.
#
# bochs-build is a direct builder wrapper for manual invocation — brun.sh
# already auto-builds internally, so `make new-bochs` alone is sufficient.
bochs-build:
	tools/build-bochs.sh

new-bochs: img-prep  ## compare: the same machine in Bochs             CONFIG=<ini>
new-bochs:
	tools/brun.sh --config $(CONFIG) --no-bg

new-bochs-dev:
	$(MAKE) new-bochs CONFIG=experiments/ini/freedos/default-dev.ini

# ================================================================== #
# make new-86box — 86Box (cycle-accurate) 4th oracle axis             #
# ================================================================== #
#
# Boots the ini's guest disks in the source-built 86Box (tools/86box/) via
# tools/86run.sh, mirroring new-bochs.  86Box is the closest-to-real-HW
# reference — use it when a graphics/timing symptom reproduces on us +
# QEMU + Bochs (which share a virtualization-oriented Cirrus lineage) to
# tell "our bug" from "authentic".  See docs/oracle/ORACLE-86BOX.md.
#
# 86run.sh takes the C: image from config.py 86box-devices (a session copy) and
# injects the fixed device set.
new-86box:  ## compare: the same machine in 86Box             CONFIG=<ini>
	tools/86run.sh --config $(CONFIG) --no-bg

new-86box-dev:
	$(MAKE) new-86box CONFIG=experiments/ini/freedos/default-dev.ini

# make 86box-iolog — the ENABLE_IO_LOG build of the same source.
#
# ★It is a SEPARATE cmake dir on purpose (the oracle binary must not carry
# per-access logging), and that is exactly how it rots: nothing rebuilt it, so a
# day-old binary answered as "the oracle" while the tree had moved on — with a
# graft that dropped modules the tree had since added (2026-08-12; the same run
# is why tools/86run.sh now warns about a stale binary).  This target makes
# refreshing it one word.  Options must match the oracle build or configure
# fails; docs/oracle/ORACLE-86BOX.md carries the canonical line.
86box-iolog:
	cd tools/86box && cmake -S src -B build-iolog -G Ninja -DQT=OFF -DGDBSTUB=OFF \
	    -DRTMIDI=OFF -DMUNT=OFF -DFLUIDSYNTH=OFF -DDISCORD=OFF -DVNC=OFF \
	    -DDEV_BRANCH=OFF -DDYNAREC=ON \
	    -DCMAKE_C_FLAGS=-DENABLE_IO_LOG=1 -DCMAKE_CXX_FLAGS=-DENABLE_IO_LOG=1
	ninja -C tools/86box/build-iolog
	@echo "[86box-iolog] $$(ls -l tools/86box/build-iolog/src/86Box)"

# TICKW.EXE — Win95 GetTickCount 의 오르는 모양 (tools/tests/win/tickw.c, 세 축 대조용)
$(BUILDDIR)/tests/tickw.exe: tools/tests/win/tickw.c | $(BUILDDIR)
	@mkdir -p $(@D)
	$(WATCOM_ENV) wcc386 -q -3r -fp3 -fpi87 -obmilr -s -bt=nt -mf -i=tools/watcom/h/nt -fr=$(@D)/tickw.o.err -fo=$(@D)/tickw.o $<
	$(WATCOM_ENV) wlink option quiet system nt file $(@D)/tickw.o library winmm name $@

# §installer — the installer's payload (tools/make-payload.sh): build/payload/ = an install
# folder's boot/ + the boot USB's GRUB (EFI/BOOTX64.EFI).  PAYLOAD_NO_ASSETS=1 for tests.
.PHONY: install-payload
install-payload: $(APPLIANCE_KERNEL) appliance-initramfs $(BUILDDIR)/osa-install  ## ship: what the installers carry (installers: tools/make-installers.sh)
	tools/make-payload.sh $(if $(PAYLOAD_NO_ASSETS),--no-assets)
