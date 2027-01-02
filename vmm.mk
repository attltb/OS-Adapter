# vmm.mk — builds the VMM (src/ as an ordinary hosted Linux program against
# /dev/kvm).  This is the product's only build; the bare-metal EFI app is retired.
# Included by the root Makefile, so `make` drives it directly — no recursive
# $(MAKE) -C, one jobserver, and $(BUILDDIR) shared with everything else.
#
# It lived in tools/kvm-harness/ until 2026-07-17: born as a pivot spike, it
# became the sole build when the EFI app was retired, and never moved.
# src/host/shim/ holds the UEFI-type shims (efi.h/efilib.h) that satisfy vm.h's
# <efi.h> under glibc, plus lock.h, which src/ code includes directly.  They live in
# their own dir, not src/host/, because putting src/host/ on the include path would
# expose src/host/audio.h to shadow src/guest/sound/audio.h.
#
# Object model: OUR sources compile to $(OBJDIR)/<src-relative-path>.o — the object
# tree MIRRORS the source tree, so two files with the same basename in different
# dirs (e.g. host/foo.c + fs/foo.c) never collide.  Local harness/stub .c in this
# dir and vendored libs (zydis/lodepng) stay flat (already uniquely named).
CC      ?= gcc
# ★★포인터 타입이 안 맞으면 **멈춘다** (2026-09-07).
#   `lop_t *` 를 받던 함수를 `jea_t *` 로 바꾸는 중에 호출처 넷이 그대로 남았고,
#   gcc 는 «경고만» 하고 통과시켰다 — 구조체를 다른 타입으로 재해석한 코드가
#   빌드된 것이다.  `§dsl-offset-bytes` 가 `0/60` 으로 잡아 줬지만, 그 게이트가
#   없는 자리에서 같은 일이 나면 조용하다.  ★이 리팩토링이 남은 단(C·D)에서
#   계속 만들어 낼 부류라 아예 표현 불가능하게 만든다.
# ★-Wno-missing-field-initializers (2026-09-18, 사용자: 「버그 리스크 없는 노이즈는 없앤다」): 이 리포는 `jit_emit_t e = { buf, 0,
#   cap, 0, 0, 0 }` 처럼 앞 칸만 위치 초기화하는 관용구가 많고(생성물 포함 ~700 자리), 빠진 칸은 C 규칙대로 0 이다 — 경고가
#   결함을 가리킨 적이 없다.  나머지 -Wextra 는 그대로 (unused·implicit-decl 류는 고쳐서 0 으로 유지한다).
CFLAGS  ?= -O2 -g -Wall -Wextra -Wno-missing-field-initializers -Werror=incompatible-pointer-types
# Auto per-object header deps: -MMD emits $(OBJDIR)/<path>.d listing the real
# (non-system) headers each TU included; -MP adds phony targets so a deleted
# header doesn't wedge the build.  See DEPS/-include below.
DEPFLAGS = -MMD -MP
SHIMDIR  = src/host/shim
INCS     = -I$(SHIMDIR) -I$(HARNESSDIR) -Isrc -I$(BUILDDIR)
SRCDIR   = src
HARNESSDIR = tools/kvm-harness
OBJDIR  := $(BUILDDIR)/vmm-obj

# SDL2 host-display backend.  ALSA host-audio.  SLIRP host-net.  DRM-KMS display.
SDL_CFLAGS = $(shell pkg-config --cflags sdl2)
SDL_LIBS   = $(shell pkg-config --libs sdl2)
ALSA_LIBS  = $(shell pkg-config --libs alsa 2>/dev/null || echo -lasound) -lm
SLIRP_CFLAGS = $(shell pkg-config --cflags slirp)
SLIRP_LIBS   = $(shell pkg-config --libs slirp)
# GPU postfx (render/gl_postfx.c) — GLES 3.0 via Mesa.  Both tiers link it;
# the SDL tier creates the context today, the DRM tier gets its GBM/EGL
# context in a later step (until then gl_postfx_active() is FALSE and the CPU
# postfx path runs unchanged).
GBM_CFLAGS  = $(shell pkg-config --cflags gbm egl)
GBM_LIBS    = $(shell pkg-config --libs gbm egl)
GLES_CFLAGS = $(shell pkg-config --cflags glesv2)
GLES_LIBS   = $(shell pkg-config --libs glesv2)
DRM_CFLAGS = $(shell pkg-config --cflags libdrm)
DRM_LIBS   = $(shell pkg-config --libs libdrm)
# The ESC/P 2 printer (guest/port/prt_escp.c) renders its fonts with FreeType and
# writes each job as a Flate-compressed PDF (guest/port/prt_pdf.c).
FT_CFLAGS  = $(shell pkg-config --cflags freetype2)
PRT_LIBS   = $(shell pkg-config --libs freetype2 zlib) -ldl
# Video capture (tools/vidcap.c · docs/host/DESIGN-VIDEO-CAPTURE.md §6.1) — H.264 by libx264 (GPL-2.0+).
# §avlib (2026-11-24): NOT linked — tools/avlib.c dlopens them when a recording starts, so the
# appliance initramfs (read off the boot disk by every boot, the Manager's too) does not carry
# ~120 MB of their dependency closure.  They ride the install folder's boot/FFMPEG instead
# (tools/stage-ffmpeg.sh).  Only -ldl is linked (glibc: in libc already).
VIDCAP_LIBS = -ldl

# Vendored Zydis (Execution State disassembler) — flat objects, own cflags.
ZYDIS_DIR    = third_party/zydis
ZYDIS_CFLAGS = -I$(ZYDIS_DIR)/include -I$(ZYDIS_DIR)/src \
               -I$(ZYDIS_DIR)/dependencies/zycore/include -DZYAN_NO_LIBC \
               -Wno-unused-parameter -Wno-unused-variable -Wno-unused-but-set-variable
ZYDIS_OBJS   = $(patsubst $(ZYDIS_DIR)/src/%.c,$(OBJDIR)/zy_%.o,$(wildcard $(ZYDIS_DIR)/src/*.c)) \
               $(patsubst $(ZYDIS_DIR)/dependencies/zycore/src/%.c,$(OBJDIR)/zyc_%.o,\
                          $(wildcard $(ZYDIS_DIR)/dependencies/zycore/src/*.c))
$(OBJDIR)/zy_%.o: $(ZYDIS_DIR)/src/%.c
	$(CC) $(CFLAGS) $(DEPFLAGS) $(ZYDIS_CFLAGS) -c -o $@ $<
$(OBJDIR)/zyc_%.o: $(ZYDIS_DIR)/dependencies/zycore/src/%.c
	$(CC) $(CFLAGS) $(DEPFLAGS) $(ZYDIS_CFLAGS) -c -o $@ $<

# Vendored LodePNG (Screenshot) — flat objects, own NO_COMPILE knobs.
LODEPNG_DIR    = third_party/lodepng
LODEPNG_SHIM   = third_party/lodepng_shim
LODEPNG_CFLAGS = -I$(LODEPNG_DIR) -I$(LODEPNG_SHIM)/include \
                 -DLODEPNG_NO_COMPILE_DISK -DLODEPNG_NO_COMPILE_CPP \
                 -DLODEPNG_NO_COMPILE_ALLOCATORS -DLODEPNG_NO_COMPILE_ERROR_TEXT \
                 -Wno-unused-parameter -Wno-unused-variable -Wno-unused-but-set-variable
LODEPNG_OBJS   = $(OBJDIR)/lodepng.o $(OBJDIR)/lodepng_shim.o
$(OBJDIR)/lodepng.o: $(LODEPNG_DIR)/lodepng.c
	$(CC) $(CFLAGS) $(DEPFLAGS) $(LODEPNG_CFLAGS) -c -o $@ $<
$(OBJDIR)/lodepng_shim.o: $(LODEPNG_SHIM)/lodepng_shim.c
	$(CC) $(CFLAGS) $(DEPFLAGS) $(LODEPNG_CFLAGS) -c -o $@ $<

# Vendored Lua 5.4 (Tools ▶ Input & Output Macro · docs/host/DESIGN-MACRO.md §mac-lua) — flat objects, own flags
# (plain libc C99, none of the project's includes).
LUA_DIR    = third_party/lua
LUA_CFLAGS = -std=gnu99 -O2 -g -Wall -I$(LUA_DIR)
LUA_OBJS   = $(patsubst $(LUA_DIR)/%.c,$(OBJDIR)/lua_%.o,$(wildcard $(LUA_DIR)/*.c))
$(OBJDIR)/lua_%.o: $(LUA_DIR)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(LUA_CFLAGS) $(DEPFLAGS) -c -o $@ $<

# Per-object header dependencies.  gcc -MMD (see DEPFLAGS) writes a .d next to
# each object naming exactly the headers that TU included — deep subdir headers
# (src/guest/vga/, cpu/, pci/, ...) and generated headers ($(BUILDDIR)/*.h)
# alike — and -include pulls them so any header edit rebuilds precisely the
# affected objects.  Empty on a clean tree (the first build compiles everything
# regardless).  This REPLACES the old `HDRS = $(wildcard src/guest/*.h ...)`
# prereq, whose one-level globs silently missed every header under a subdir;
# editing e.g. vga_state.h then left stale objects with a mismatched struct
# layout (ODR) — the source of a long run of phantom render/crash bugs.
DEPS := $(shell find $(OBJDIR) -name '*.d' 2>/dev/null)
-include $(DEPS)

# ---- compile rules ---------------------------------------------------------
# -fno-stack-protector everywhere (hosted glibc has __stack_chk_fail, but the
# low-level register-shuffling TUs were always built without the canary; applying
# it globally is harmless and keeps one rule).  $(EXTRA) carries per-object
# vendored-lib include paths (set below).
$(OBJDIR)/%.o: $(SRCDIR)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(DEPFLAGS) -fno-stack-protector $(EXTRA) $(INCS) -c -o $@ $<
# Generated font tables (Makefile UNIFONT_C) — data only, -O0 compiles them fastest.
$(OBJDIR)/ui/unifont_gen.o: $(BUILDDIR)/unifont_gen.c
	@mkdir -p $(dir $@)
	$(CC) -O0 $(INCS) -c -o $@ $<
$(OBJDIR)/render/terminus_gen.o: $(BUILDDIR)/terminus_gen.c
	@mkdir -p $(dir $@)
	$(CC) -O0 $(INCS) -c -o $@ $<
# Dev-box harnesses (tools/kvm-harness) — separate binaries, not part of the VMM.
$(OBJDIR)/harness/%.o: $(HARNESSDIR)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(DEPFLAGS) -fno-stack-protector $(INCS) -c -o $@ $<

# Per-object extra cflags (vendored include paths).
$(OBJDIR)/tools/disasm.o $(OBJDIR)/guest/cpu/x86/jit/run.o $(OBJDIR)/guest/cpu/x86/jit/fpu.o $(OBJDIR)/guest/cpu/x86/jit/decode.o $(OBJDIR)/guest/cpu/x86/jit/mmu.o $(OBJDIR)/guest/cpu/x86/jit/handlers.o $(OBJDIR)/guest/cpu/x86/jit/jit.o $(OBJDIR)/guest/cpu/x86/markverify.o $(OBJDIR)/host/zydis_att_stub.o:        EXTRA = $(ZYDIS_CFLAGS)
$(OBJDIR)/tools/png.o:                                    EXTRA = -I$(LODEPNG_DIR) -I$(LODEPNG_SHIM)/include
$(OBJDIR)/tools/macro.o:                                  EXTRA = -I$(LUA_DIR)
$(OBJDIR)/host/sdl_fb.o $(OBJDIR)/host/sdl_input.o: EXTRA = $(SDL_CFLAGS)
$(OBJDIR)/host/drm.o:                                EXTRA = $(DRM_CFLAGS) $(GBM_CFLAGS) $(GLES_CFLAGS)
$(OBJDIR)/host/drm_gl.o:                             EXTRA = $(DRM_CFLAGS) $(GBM_CFLAGS) $(GLES_CFLAGS)
# §v3 — virglrenderer's header is vendored (MIT); the library is dlopen()ed at run time
$(OBJDIR)/host/virgl.o:                              EXTRA = -Ithird_party/virglrenderer/include
$(OBJDIR)/host/drm_spare.o:                          EXTRA = $(DRM_CFLAGS)
$(OBJDIR)/host/drm_follow.o:                         EXTRA = $(DRM_CFLAGS)
$(OBJDIR)/host/net_slirp.o:                          EXTRA = $(SLIRP_CFLAGS)
$(OBJDIR)/guest/port/prt_escp.o:                     EXTRA = $(FT_CFLAGS) -Wno-implicit-fallthrough
# §vidcap — the per-pixel convert/scale loops want the vectorizer (O2 leaves most of them scalar).
$(OBJDIR)/tools/vidcap.o:                             EXTRA = -O3

# ---- the secondary video card (§dual-head, src/guest/vga/vga_card.h) --------
# The card sources compiled a second time with -DVGA_CARD_IDX=1, joined into one
# relocatable object, and every symbol they define renamed c1_<name> — so card 1
# owns its own copy of every global and static.  vga_fonts.c (shared tables) and
# voodoo.c (the 3D add-on) are not card sources.
VGA_CARD_SRCS = vga_device vga_regs vga_raster vga_trace vga_mem ddc vbe vbe_render \
                vga_render_gfx render svga_core cirrus_gd54xx s3_accel s3d_3d svga_render banshee
# Both copies get the shim (src/guest/vga/vga_card_shim.h): their port and MMIO
# registrations go through vga_route.c, which passes them straight through when
# the machine has one card.  render_ctx.c rides in card 1's copy only — that is
# card 1's own surface and publish pool (guest_surface → c1_guest_surface).
VGA_CARD_SHIM = -include src/guest/vga/vga_card_shim.h
$(patsubst %,$(OBJDIR)/guest/vga/%.o,$(VGA_CARD_SRCS)): EXTRA = $(VGA_CARD_SHIM)
VGA1_PARTS = $(patsubst %,$(OBJDIR)/vga1/%.o,$(VGA_CARD_SRCS)) $(OBJDIR)/vga1/render_ctx.o
$(OBJDIR)/vga1/%.o: $(SRCDIR)/guest/vga/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(DEPFLAGS) -fno-stack-protector -DVGA_CARD_IDX=1 $(VGA_CARD_SHIM) $(INCS) -c -o $@ $<
$(OBJDIR)/vga1/render_ctx.o: $(SRCDIR)/render/render_ctx.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(DEPFLAGS) -fno-stack-protector -DVGA_CARD_IDX=1 $(VGA_CARD_SHIM) $(INCS) -c -o $@ $<
$(OBJDIR)/vga1.o: $(VGA1_PARTS)
	ld -r -o $@.tmp $^
	nm --defined-only -g $@.tmp | awk 'NF == 3 { print $$3 " c1_" $$3 }' > $@.syms
	objcopy --redefine-syms=$@.syms $@.tmp $@
	rm -f $@.tmp

# Special flat object: distinct object name (init.c -> bios_init.o).
$(OBJDIR)/bios_init.o: $(SRCDIR)/guest/bios/init.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(DEPFLAGS) -fno-stack-protector $(INCS) -c -o $@ $<

# ---- object lists (auto-derived: src -> obj tree, local/vendored flat) ------
OBJS = $(OBJDIR)/kvm.o $(OBJDIR)/harness/harness.o
PIO_OBJS = $(OBJDIR)/kvm.o $(OBJDIR)/guest/ioport.o $(OBJDIR)/harness/pio_harness.o
MMIO_OBJS = $(OBJDIR)/kvm.o $(OBJDIR)/guest/mmio.o $(OBJDIR)/harness/mmio_harness.o
VCPU_OBJS = $(OBJDIR)/kvm.o $(OBJDIR)/guest/ioport.o $(OBJDIR)/guest/mmio.o $(OBJDIR)/guest/cpu/x86/vm/vcpu.o $(OBJDIR)/guest/dev_lock.o $(OBJDIR)/harness/vcpu_harness.o
VCPU_HLT_OBJS = $(OBJDIR)/kvm.o $(OBJDIR)/guest/ioport.o $(OBJDIR)/guest/mmio.o $(OBJDIR)/guest/cpu/x86/vm/vcpu.o $(OBJDIR)/guest/dev_lock.o $(OBJDIR)/harness/vcpu_hlt_harness.o
VCPU_TIMER_OBJS = $(OBJDIR)/kvm.o $(OBJDIR)/guest/ioport.o $(OBJDIR)/guest/mmio.o $(OBJDIR)/guest/cpu/x86/vm/vcpu.o $(OBJDIR)/guest/dev_lock.o $(OBJDIR)/host/kvm_wait.o $(OBJDIR)/guest/pic/pic.o $(OBJDIR)/guest/command.o $(OBJDIR)/harness/vcpu_timer_harness.o
HOSTDISK_OBJS = $(OBJDIR)/host/disk_blockdev.o $(OBJDIR)/tools/host_disk.o $(OBJDIR)/harness/disk_harness.o
TIMER_OBJS = $(OBJDIR)/tools/timer.o $(OBJDIR)/host/timer_timerfd.o $(OBJDIR)/tools/tsc.o $(OBJDIR)/host/kvm_wait.o $(OBJDIR)/harness/timer_harness.o
# P2 gate (docs/device/DESIGN-GUEST-TIMER.md §2.1): the REAL pic.c driven by raiser
# threads that are not the vCPU.  Only pic.o — everything it calls out to is
# stubbed in the harness, so nothing else can absorb a lost edge.
PIC_RACE_OBJS = $(OBJDIR)/guest/pic/pic.o $(OBJDIR)/harness/pic_race_harness.o
# ui_gfx without a VMM: renders a vesamenu-style screen to PNG (tools/kvm-harness/ui_gfx_demo.c).
UI_GFX_DEMO_OBJS = $(OBJDIR)/ui/ui_gfx.o $(OBJDIR)/ui/ui_draw.o $(OBJDIR)/ui/unifont_gen.o $(OBJDIR)/guest/vga/vga_fonts.o $(OBJDIR)/tools/png.o $(LODEPNG_OBJS) $(OBJDIR)/harness/ui_gfx_demo.o

# Vendored Munt (MT-32 / CM-32L) — C++, flat rule, own flags.  libstdc++ goes in statically so
# the appliance's library closure does not grow.
MUNT_DIR  = third_party/munt
MUNT_SRCS = $(wildcard $(MUNT_DIR)/*.cpp) $(MUNT_DIR)/c_interface/c_interface.cpp $(MUNT_DIR)/sha1/sha1.cpp \
            $(MUNT_DIR)/srchelper/InternalResampler.cpp $(wildcard $(MUNT_DIR)/srchelper/srctools/src/*.cpp)
MUNT_OBJS = $(patsubst $(MUNT_DIR)/%.cpp,$(OBJDIR)/munt/%.o,$(MUNT_SRCS))
MUNT_LIBS = -Wl,-Bstatic -lstdc++ -Wl,-Bdynamic

# Vendored Nuked SC-55 (LLE of the module's MCU and PCM chip) — hot and independent of the guest,
# so its own -O3.
SC55_DIR  = third_party/nuked-sc55
SC55_OBJS = $(patsubst $(SC55_DIR)/%.cpp,$(OBJDIR)/sc55/%.o,$(wildcard $(SC55_DIR)/*.cpp))

# 86Box's Voodoo 1/2 core, verbatim but for its option table and the snapshot's packet marks; host services in voodoo_host.c.
VOODOO_DIR  = src/guest/vga/voodoo
VOODOO_OBJS = $(patsubst $(VOODOO_DIR)/%.c,$(OBJDIR)/voodoo/%.o,$(wildcard $(VOODOO_DIR)/*.c))

# X2 G3 — qemu-3dfx's Glide pass-through host files (GPL · src/guest/glidept/q3dfx/README.md) + our device.
Q3DFX_DIR  = src/guest/glidept/q3dfx
GLIDEPT_OBJS = $(patsubst $(Q3DFX_DIR)/%.c,$(OBJDIR)/q3dfx/%.o,$(wildcard $(Q3DFX_DIR)/*.c)) \
               $(OBJDIR)/guest/glidept/glidept.o $(OBJDIR)/guest/glidept/glidept_exec.o $(OBJDIR)/guest/glidept/glidept_wnd.o \
               $(MESAPT_OBJS)
# X2 Mesa GL PT — qemu-3dfx's Mesa pass-through host files (GPL · src/guest/glidept/qmesa/README.md) + executor · EGL backend
QMESA_DIR  = src/guest/glidept/qmesa
MESAPT_OBJS = $(patsubst $(QMESA_DIR)/%.c,$(OBJDIR)/qmesa/%.o,$(wildcard $(QMESA_DIR)/*.c)) \
              $(OBJDIR)/guest/glidept/mesapt_exec.o $(OBJDIR)/guest/glidept/mesapt_cntx.o
EGL_LIBS    = $(shell pkg-config --libs egl)

VMM_OBJS = $(GLIDEPT_OBJS) $(VOODOO_OBJS) $(OBJDIR)/guest/vga/voodoo.o $(SC55_OBJS) $(OBJDIR)/guest/sound/emu8k.o $(OBJDIR)/guest/sound/emu8k_core.o $(OBJDIR)/guest/sound/midi_sc55.o $(MUNT_OBJS) $(OBJDIR)/guest/sound/midi_mt32.o $(OBJDIR)/guest/sound/gus.o $(OBJDIR)/host/disk_optical.o $(OBJDIR)/host/optical_dev_linux.o $(OBJDIR)/host/optical_sim.o $(OBJDIR)/kvm.o $(OBJDIR)/host/ring0.o $(OBJDIR)/guest/ioport.o $(OBJDIR)/guest/mmio.o $(OBJDIR)/guest/cpu/x86/vm/vcpu.o $(OBJDIR)/guest/dev_lock.o $(OBJDIR)/guest/command.o $(OBJDIR)/guest/pic/pic.o $(OBJDIR)/guest/irq/gsi.o $(OBJDIR)/guest/irq/ioapic.o $(OBJDIR)/guest/irq/apic_bus.o $(OBJDIR)/guest/irq/kirq.o $(OBJDIR)/guest/irq/lapic.o $(OBJDIR)/guest/irq/vapic.o $(OBJDIR)/guest/irq/intc.o $(OBJDIR)/host/kvm_wait.o $(OBJDIR)/guest/cpu/x86/jit/run.o $(OBJDIR)/guest/cpu/x86/markverify.o $(OBJDIR)/guest/cpu/x86/jit/fpu.o $(OBJDIR)/guest/cpu/x86/jit/decode.o $(OBJDIR)/guest/cpu/x86/jit/mmu.o $(OBJDIR)/guest/cpu/x86/jit/handlers.o $(OBJDIR)/guest/cpu/x86/jit/jit.o $(OBJDIR)/guest/cpuid/cpuid.o $(OBJDIR)/guest/cpu/x86/msr_emu.o $(OBJDIR)/guest/cpu/x86/simd_mmio.o $(OBJDIR)/guest/cpu/x86/cpu_clock.o $(OBJDIR)/guest/cpu/x86/timing/cpu_timing.o $(OBJDIR)/guest/cpu/x86/timing/timing_p6.o $(OBJDIR)/guest/cpu/x86/timing/timing_486.o $(OBJDIR)/guest/cpu/x86/timing/timing_deps.o $(OBJDIR)/guest/cpu/x86/cpux_snap.o $(OBJDIR)/guest/a20.o $(OBJDIR)/guest/quiesce.o $(OBJDIR)/host/kvm_mem.o $(OBJDIR)/host/vcpu_soft.o $(OBJDIR)/vmm_main.o $(OBJDIR)/guest/machine.o $(OBJDIR)/guest/vm_reset.o $(OBJDIR)/guest/pm/s3.o $(OBJDIR)/guest/debug/guest_debug_port.o $(OBJDIR)/guest/debug/unittester.o $(OBJDIR)/guest/debug/devlog.o $(OBJDIR)/guest/debug/irqev.o $(OBJDIR)/guest/debug/jitrr.o $(OBJDIR)/guest/debug/blkring.o $(OBJDIR)/guest/debug/wwatch.o $(OBJDIR)/guest/debug/freeze.o $(OBJDIR)/guest/debug/trap.o $(OBJDIR)/guest/kbd/i8042.o $(OBJDIR)/guest/dma/dma.o $(OBJDIR)/guest/pit/pit.o $(OBJDIR)/guest/extfpuirq.o $(OBJDIR)/guest/port/com.o $(OBJDIR)/guest/port/com_pass.o $(OBJDIR)/guest/port/lpt.o $(OBJDIR)/guest/port/superio.o $(OBJDIR)/guest/port/prt_escp.o $(OBJDIR)/guest/port/prt_cpmap.o $(OBJDIR)/guest/port/prt_pdf.o $(OBJDIR)/guest/port/prt_host.o $(OBJDIR)/guest/port/prt_usb.o $(OBJDIR)/guest/port/prt_doc.o $(OBJDIR)/guest/pci/pci_emu.o $(OBJDIR)/guest/pci/pci_irq.o $(OBJDIR)/guest/pci/piix3.o $(OBJDIR)/guest/pci/piix3_ide.o $(OBJDIR)/guest/pci/piix3_usb.o $(OBJDIR)/guest/usb/uhci.o $(OBJDIR)/guest/usb/ehci.o $(OBJDIR)/guest/pci/usb2_card.o $(OBJDIR)/guest/pci/msix.o $(OBJDIR)/guest/virtio/virtio_pci.o $(OBJDIR)/guest/virtio/virtio_rng.o $(OBJDIR)/guest/virtio/virtio_blk.o $(OBJDIR)/guest/virtio/virtio_net.o $(OBJDIR)/guest/virtio/virtio_scsi.o $(OBJDIR)/guest/virtio/virtio_gpu.o $(OBJDIR)/guest/virtio/virtio_vhost.o $(OBJDIR)/guest/ivshmem/ivshmem.o $(OBJDIR)/host/shmem.o $(OBJDIR)/host/vhost_user.o $(OBJDIR)/host/virgl.o $(OBJDIR)/guest/usb/usb_core.o $(OBJDIR)/guest/usb/usb_hid.o $(OBJDIR)/guest/usb/usb_msc.o $(OBJDIR)/guest/usb/usb_ports.o $(OBJDIR)/guest/usb/usb_auto.o $(OBJDIR)/guest/usb/usb_host.o $(OBJDIR)/guest/pci/piix4_acpi.o $(OBJDIR)/guest/pci/i440fx.o $(OBJDIR)/guest/pci/i845.o $(OBJDIR)/guest/chipset/shadow.o $(OBJDIR)/guest/chipset/sis471.o $(OBJDIR)/guest/sound/pcspk.o $(OBJDIR)/guest/sound/audio.o $(OBJDIR)/guest/sound/audio_out.o $(OBJDIR)/guest/sound/cdda.o $(OBJDIR)/guest/smm.o $(OBJDIR)/guest/fw_cfg/fw_cfg.o $(OBJDIR)/guest/acpi/acpi_build.o $(OBJDIR)/guest/cmos/cmos.o $(OBJDIR)/guest/disk/disk.o $(OBJDIR)/guest/disk/disk_pool.o $(OBJDIR)/guest/disk/ata.o $(OBJDIR)/guest/disk/host_disk_backend.o $(OBJDIR)/config/topology.o $(OBJDIR)/guest/disk/fdc.o $(OBJDIR)/guest/disk/image_disk.o $(OBJDIR)/guest/disk/cd_backend.o $(OBJDIR)/guest/disk/mmc.o $(OBJDIR)/guest/disk/cd_pass.o $(OBJDIR)/guest/sound/sb16.o $(OBJDIR)/guest/sound/ac97_codec.o $(OBJDIR)/guest/sound/ct5880.o $(OBJDIR)/guest/sound/mpu401.o $(OBJDIR)/guest/sound/midi_state.o $(OBJDIR)/guest/sound/midi_fluid.o $(OBJDIR)/guest/sound/opl3.o $(OBJDIR)/guest/sound/nuked_opl3.o $(OBJDIR)/guest/net/ne2k.o $(OBJDIR)/guest/vga/vga_device.o $(OBJDIR)/guest/vga/vga_regs.o $(OBJDIR)/guest/vga/vga_raster.o $(OBJDIR)/guest/vga/vga_trace.o $(OBJDIR)/guest/vga/vga_mem.o $(OBJDIR)/guest/vga/ddc.o $(OBJDIR)/guest/vga/vbe.o $(OBJDIR)/guest/vga/vbe_render.o $(OBJDIR)/guest/vga/vga_render_gfx.o $(OBJDIR)/guest/vga/render.o $(OBJDIR)/guest/vga/vga_fonts.o $(OBJDIR)/guest/vga/svga_core.o $(OBJDIR)/guest/vga/cirrus_gd54xx.o $(OBJDIR)/guest/vga/s3_accel.o $(OBJDIR)/guest/vga/s3d_3d.o $(OBJDIR)/guest/vga/svga_render.o $(OBJDIR)/guest/vga/banshee.o $(OBJDIR)/guest/vga/vmsvga.o $(OBJDIR)/vga1.o $(OBJDIR)/guest/vga/vga_route.o $(OBJDIR)/render/render_ctx.o $(OBJDIR)/render/guest_view.o $(OBJDIR)/render/surface.o $(OBJDIR)/render/present.o $(OBJDIR)/render/disp_t.o $(OBJDIR)/render/compositor.o $(OBJDIR)/render/postfx.o $(OBJDIR)/render/logcon.o $(OBJDIR)/render/logscreen.o $(OBJDIR)/render/terminus_gen.o $(OBJDIR)/render/scale_geom.o $(OBJDIR)/render/gl_postfx.o $(OBJDIR)/render/ext_scanout.o $(OBJDIR)/host/gl_dmabuf.o $(OBJDIR)/ui/ui_boot.o $(OBJDIR)/ui/ui_draw.o $(OBJDIR)/ui/ui_gfx.o $(OBJDIR)/ui/ui_vmenu.o $(OBJDIR)/ui/ui_manager.o $(OBJDIR)/ui/manager_create.o $(OBJDIR)/ui/mgr_install.o $(OBJDIR)/ui/mgr_files.o $(OBJDIR)/ui/media_place.o $(OBJDIR)/ui/ui_term.o $(OBJDIR)/ui/freedos_disk.o $(OBJDIR)/ui/unifont_gen.o $(OBJDIR)/ui/ui.o $(OBJDIR)/ui/ui_modal.o $(OBJDIR)/ui/ui_toast.o $(OBJDIR)/ui/ui_setup.o $(OBJDIR)/ui/ui_memview.o $(OBJDIR)/ui/ui_exec.o $(OBJDIR)/ui/ui_hostlog.o $(OBJDIR)/ui/ui_picker.o $(OBJDIR)/ui/ui_snapshot.o $(OBJDIR)/ui/ui_screenshot.o $(OBJDIR)/ui/ui_usbdisks.o $(OBJDIR)/ui/ui_console.o $(OBJDIR)/ui/layer3_chrome.o $(OBJDIR)/fs/meta.o $(OBJDIR)/config/setup_cfg.o $(OBJDIR)/config/host_cfg.o $(OBJDIR)/config/pref_cfg.o $(OBJDIR)/config/host_clock.o $(OBJDIR)/config/devcfg.o $(OBJDIR)/config/monitor_model.o $(OBJDIR)/host/display_pref.o $(OBJDIR)/host/host_edid.o $(OBJDIR)/config/ini.o $(OBJDIR)/fs/bmp.o $(OBJDIR)/config/boot_cfg.o $(OBJDIR)/fs/volume.o $(OBJDIR)/fs/volume_ref.o $(OBJDIR)/fs/meta_volume.o $(OBJDIR)/tools/host_disk.o $(OBJDIR)/host/disk_blockdev.o $(OBJDIR)/host/disk_enum.o $(OBJDIR)/host/disk_hotplug.o $(OBJDIR)/host/fs_disk_stubs.o $(OBJDIR)/tools/timer.o $(OBJDIR)/host/timer_timerfd.o $(OBJDIR)/tools/tsc.o $(OBJDIR)/tools/perf_counter.o $(OBJDIR)/tools/hyb_meter.o $(OBJDIR)/tools/hist.o $(OBJDIR)/host/render_stubs.o $(OBJDIR)/host/sdl_fb.o $(OBJDIR)/host/ui_screen_stubs.o $(OBJDIR)/driver/kbd_dev.o $(OBJDIR)/driver/mouse_dev.o $(OBJDIR)/host/mouse_cpi.o $(OBJDIR)/driver/input_router.o $(OBJDIR)/host/sdl_input.o $(OBJDIR)/host/com_host.o $(OBJDIR)/host/usbdev.o $(OBJDIR)/host/alsa.o $(OBJDIR)/host/audio_mix.o $(OBJDIR)/host/pcspkr.o $(OBJDIR)/host/input_enum.o $(OBJDIR)/host/reset.o $(OBJDIR)/host/seat.o $(OBJDIR)/ui/ui_switcher.o $(OBJDIR)/host/runreg.o $(OBJDIR)/host/shortcut.o $(OBJDIR)/host/ro_volume.o $(OBJDIR)/host/cpu_pin.o $(OBJDIR)/host/cpu_share.o $(OBJDIR)/host/hugepage.o $(OBJDIR)/host/selfupdate.o $(OBJDIR)/driver/hotkey.o $(OBJDIR)/ui/sysconfig.o $(OBJDIR)/ui/sysconfig_screen.o $(OBJDIR)/bios_init.o $(OBJDIR)/guest/bios/sysflash.o $(OBJDIR)/host/machine_stubs.o $(OBJDIR)/host/vmm_test.o $(OBJDIR)/tools/disasm.o $(OBJDIR)/host/zydis_att_stub.o $(ZYDIS_OBJS) $(OBJDIR)/tools/serial.o $(OBJDIR)/tools/debug/debug_printf.o $(OBJDIR)/tools/crc32.o $(OBJDIR)/fs/posix.o $(OBJDIR)/fs/posix_host.o $(OBJDIR)/tools/snapshot.o $(OBJDIR)/tools/screenshot.o $(OBJDIR)/tools/vidcap.o $(OBJDIR)/tools/mkv.o $(OBJDIR)/tools/mp4.o $(OBJDIR)/tools/avlib.o $(OBJDIR)/tools/png.o $(LODEPNG_OBJS) $(OBJDIR)/tools/macro.o $(OBJDIR)/tools/macro_screen.o $(OBJDIR)/tools/evpoint.o $(OBJDIR)/tools/macro_rec.o $(OBJDIR)/ui/ui_mscreen.o $(OBJDIR)/ui/ui_macroapp.o $(OBJDIR)/ui/ui_macroins.o $(OBJDIR)/ui/ui_macroimg.o $(LUA_OBJS) $(OBJDIR)/host/net_slirp.o $(OBJDIR)/host/net_demux.o $(OBJDIR)/host/net_tunnel.o $(OBJDIR)/host/net_bridge.o

# DRM/evdev final-tier display swaps out the SDL backends.
VMM_OBJS_DRM = $(filter-out $(OBJDIR)/host/sdl_fb.o $(OBJDIR)/host/sdl_input.o,$(VMM_OBJS)) $(OBJDIR)/host/drm.o $(OBJDIR)/host/drm_gl.o $(OBJDIR)/host/evdev.o \
               $(OBJDIR)/host/drm_spare.o $(OBJDIR)/host/drm_follow.o $(OBJDIR)/host/kmsg.o

$(OBJDIR)/voodoo/%.o: $(VOODOO_DIR)/%.c
	@mkdir -p $(dir $@)
	gcc -O3 -g -w -fno-stack-protector -D_GNU_SOURCE -I$(VOODOO_DIR)/shim -I$(SHIMDIR) -Isrc -I$(BUILDDIR) -MMD -MP -c $< -o $@

$(OBJDIR)/q3dfx/%.o: $(Q3DFX_DIR)/%.c
	@mkdir -p $(dir $@)
	gcc -O2 -g -w -fno-stack-protector -D_GNU_SOURCE -I$(Q3DFX_DIR) -MMD -MP -c $< -o $@
# the executor is qemu-3dfx code too (its own warnings) — our flags, without -Wextra's noise
$(OBJDIR)/guest/glidept/glidept_exec.o: EXTRA = -w
$(OBJDIR)/qmesa/%.o: $(QMESA_DIR)/%.c
	@mkdir -p $(dir $@)
	gcc -O2 -g -w -fno-stack-protector -D_GNU_SOURCE -DCONFIG_LINUX -I$(QMESA_DIR) -Isrc -MMD -MP -c $< -o $@
$(OBJDIR)/guest/glidept/mesapt_exec.o: EXTRA = -w -DCONFIG_LINUX
$(OBJDIR)/guest/glidept/mesapt_cntx.o: EXTRA = -DCONFIG_LINUX -Wno-sign-compare

$(OBJDIR)/sc55/%.o: $(SC55_DIR)/%.cpp
	@mkdir -p $(dir $@)
	g++ -O3 -g -std=c++11 -w -fno-stack-protector -I$(SC55_DIR) -MMD -MP -c $< -o $@

$(OBJDIR)/munt/%.o: $(MUNT_DIR)/%.cpp
	@mkdir -p $(dir $@)
	g++ -O2 -g -std=c++11 -w -fno-stack-protector -I$(MUNT_DIR) -MMD -MP -c $< -o $@

# ---- targets ---------------------------------------------------------------
$(BUILDDIR)/kvm-dev: $(OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -o $@ $(OBJS)
$(BUILDDIR)/kvm-pio: $(PIO_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -o $@ $(PIO_OBJS)
$(BUILDDIR)/kvm-mmio: $(MMIO_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -o $@ $(MMIO_OBJS)
$(BUILDDIR)/kvm-vcpu: $(VCPU_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -o $@ $(VCPU_OBJS)
$(BUILDDIR)/kvm-vcpu-hlt: $(VCPU_HLT_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -o $@ $(VCPU_HLT_OBJS)
$(BUILDDIR)/kvm-vcpu-timer: $(VCPU_TIMER_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -o $@ $(VCPU_TIMER_OBJS)
$(BUILDDIR)/kvm-hostdisk: $(HOSTDISK_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -o $@ $(HOSTDISK_OBJS)
$(BUILDDIR)/kvm-timer: $(TIMER_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -o $@ $(TIMER_OBJS) -pthread
$(BUILDDIR)/kvm-pic-race: $(PIC_RACE_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -o $@ $(PIC_RACE_OBJS) -pthread
$(BUILDDIR)/ui-gfx-demo: $(UI_GFX_DEMO_OBJS)
	$(CC) $(CFLAGS) -o $@ $(UI_GFX_DEMO_OBJS)

# ★docs/cpu/dsl/DESIGN-CHAIN.md §8 — **non-PIE**: JIT 이 낸 코드가 전역(`g_interp_exit` 초인종 · `g_selfmod_hit` ·
#   `g_dc_gen`)과 정적 표를 `[abs32]` 로 짚는다 — .data/.bss 가 2 GB 아래여야 한다.  `jit_abs32_check` 가 부팅에 확인한다.
$(BUILDDIR)/kvm-vmm: $(VMM_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -no-pie -o $@ $(VMM_OBJS) -pthread $(SDL_LIBS) $(EGL_LIBS) $(GLES_LIBS) $(ALSA_LIBS) $(SLIRP_LIBS) $(MUNT_LIBS) $(PRT_LIBS) $(VIDCAP_LIBS) -lblkid
$(BUILDDIR)/kvm-vmm-drm: $(VMM_OBJS_DRM)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -no-pie -o $@ $(VMM_OBJS_DRM) -pthread $(ALSA_LIBS) $(DRM_LIBS) $(GBM_LIBS) $(GLES_LIBS) $(SLIRP_LIBS) $(MUNT_LIBS) $(PRT_LIBS) $(VIDCAP_LIBS) -lblkid

.PHONY: run run-pio run-mmio run-vcpu run-vcpu-hlt run-vcpu-timer run-hostdisk run-timer run-pic-race run-vmm run-vmm-drm
run: $(BUILDDIR)/kvm-dev
	$(BUILDDIR)/kvm-dev
run-pio: $(BUILDDIR)/kvm-pio
	$(BUILDDIR)/kvm-pio
run-mmio: $(BUILDDIR)/kvm-mmio
	$(BUILDDIR)/kvm-mmio
run-vcpu: $(BUILDDIR)/kvm-vcpu
	$(BUILDDIR)/kvm-vcpu
run-vcpu-hlt: $(BUILDDIR)/kvm-vcpu-hlt
	$(BUILDDIR)/kvm-vcpu-hlt
run-vcpu-timer: $(BUILDDIR)/kvm-vcpu-timer
	$(BUILDDIR)/kvm-vcpu-timer
run-hostdisk: $(BUILDDIR)/kvm-hostdisk
	$(BUILDDIR)/kvm-hostdisk $(DISK)
run-timer: $(BUILDDIR)/kvm-timer
	$(BUILDDIR)/kvm-timer
# MS = per-test duration in milliseconds (default 2000).
run-pic-race: $(BUILDDIR)/kvm-pic-race
	$(BUILDDIR)/kvm-pic-race $(MS)
# run-vmm-drm MUST be a VT (not under X) + root for DRM master + evdev.
run-vmm: $(BUILDDIR)/kvm-vmm
	$(BUILDDIR)/kvm-vmm
run-vmm-drm: $(BUILDDIR)/kvm-vmm-drm
	$(BUILDDIR)/kvm-vmm-drm

# No clean: target here — every artifact now lands under $(BUILDDIR), so the root
# Makefile's `clean` (rm -rf $(BUILDDIR)) already covers this build.

# §installer 1 단계 — the installer core's command line (src/install · DESIGN-INSTALL-LAYOUT.md).
# Plain C, no VMM objects: the same core goes under the Windows helper (mingw) later.
# The self-update (osi_update.c) checks releases with the update key's PUBLIC half (keys/, built in)
# and TweetNaCl (src/third_party — compiled as it is, its warnings off).
# Linked with -s: this very file goes into the packages, and debug info would carry the build folder's path (the account name).
OSA_INSTALL_SRCS := src/install/osa_install.c src/install/osi_core.c src/install/osi_linux.c src/install/osi_place.c src/install/osi_import.c src/install/osi_bare.c src/install/osi_pkg.c src/install/osi_update.c src/install/osi_disks.c
OSA_UPDATE_PUBKEY := $(shell head -c 64 keys/update-ed25519.pub)
$(BUILDDIR)/tweetnacl.o: src/third_party/tweetnacl/tweetnacl.c src/third_party/tweetnacl/tweetnacl.h
	@mkdir -p $(dir $@)
	$(CC) -O2 -g -w -c -o $@ $<
# The project Secure Boot certificate is built in (src/install/project_sb_cert.h — tools/gen-sb-cert-h.sh): refused if stale.
$(BUILDDIR)/osa-install: $(OSA_INSTALL_SRCS) src/install/osi.h src/install/osi_import_int.h src/install/osi_linux_int.h src/install/project_sb_cert.h src/ui/version.h keys/update-ed25519.pub \
                         keys/project-sb.der keys/project-sb.pem $(BUILDDIR)/tweetnacl.o vmm.mk
	@mkdir -p $(dir $@)
	@tools/gen-sb-cert-h.sh --check || { echo "src/install/project_sb_cert.h does not match keys/ — run tools/gen-sb-cert-h.sh"; exit 1; }
	$(CC) -O2 -s -Wall -Wextra -Isrc -DOSA_UPDATE_PUBKEY='"$(OSA_UPDATE_PUBKEY)"' -o $@ $(OSA_INSTALL_SRCS) $(BUILDDIR)/tweetnacl.o
