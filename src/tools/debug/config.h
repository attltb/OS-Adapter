#ifndef TOOLS_DEBUG_CONFIG_H
#define TOOLS_DEBUG_CONFIG_H

/*
 * OS Adapter debug mode selector -- referenced by the checkpoint system
 * (checkpoint.h CHECKPOINT macro).  See DEBUG-INFRA.md for the full
 * contract.
 *
 *   DEBUG_MODE == 0 — release / fidelity build
 *                     CHECKPOINT() expands to nothing.
 *                     No snapshot load, no extra trace.
 *   DEBUG_MODE == 1 — normal debug build (the everyday mode)
 *                     CHECKPOINT() emits "[CHK] name" on COM1.
 *                     vcpu_session() entered with optional snapshot.
 */
#define DEBUG_MODE  1

/*
 * Force all timer callbacks onto BSP, ignoring per-entry bsp_only flag.
 * Useful for debugging AP-related issues (race conditions, VMEXIT
 * interference, etc.) by eliminating AP execution entirely.
 *
 *   0 — normal: AP-eligible callbacks dispatch to AP
 *   1 — force BSP: all callbacks run on BSP
 */
#define DEBUG_TIMER_BSP_ONLY  0

/*
 * Enter checkpoint_break() once, unconditionally, right before the first
 * VMRUN of the guest.  Gives the host a chance to set up breakpoints / HBP
 * enables / initial snapshots before any guest instruction executes — so
 * even the very first POST fetch can be observed.
 *
 *   0 — normal: vcpu_session() starts VMRUN immediately
 *   1 — block once on COM2 before the first VMRUN (no-op if COM2 absent,
 *       i.e. qrun.sh --bp not used)
 *
 * Only meaningful when DEBUG_MODE >= 1.  In DEBUG_MODE == 0 the pre-run
 * break is compiled out regardless.
 */
#define DEBUG_BREAK_BEFORE_FIRST_RUN  0

/*
 * Bare-metal boot-progress markers (boot_marker() in render/fb.c).  Paints a
 * row of colored blocks in the bottom-right corner of the HARDWARE framebuffer
 * directly, at candidate hang sites along snapshot-load → screen-transition →
 * guest-entry.  The block COUNT = the last stage reached, so a hang on real
 * hardware (where serial may be unreachable) is localized by reading the corner.
 *   1 — markers on (debug-bring-up)
 *   0 — no-op (release / once a bare-metal hang is fixed)
 */
#define DEBUG_BOOT_MARKERS  0

/*
 * DEBUG_HALT_FORENSICS — draw the host-disk/USB attach state UNCONDITIONALLY
 * (not gated by the boot-timeout dwell) right after meta_mount, then PROCEED.
 * meta_is_mounted() is the decisive "did the disk actually attach" answer,
 * independent of the NULL-deref-garbage timeout path.  Left on the left edge: a
 * guest that renders (e.g. NeoPaint snapshot) overwrites them = success; a
 * pre-render freeze leaves them readable = inspect the disk/USB state.
 */
#define DEBUG_HALT_FORENSICS 0

/*
 * DEBUG_META_LOG — log each VMEXIT (raw exit code + guest RIP) and flush the full
 * serial log ring to /HOSTLOG.TXT on the meta FAT every exit.  Throwaway scaffold
 * for debugging a bare-metal HV freeze where input was dead: pull the disk into a
 * host OS, mount the meta FAT, read /HOSTLOG.TXT.  NOT a planned feature — per-exit
 * full-ring re-flush to disk was never the design (the real log backends are COM1
 * + the in-memory ring + Host Log's manual Export).  Default OFF; flip to 1 only
 * for a specific freeze post-mortem.  (On the Linux/KVM pivot the per-exit disk
 * pwrite would also cripple throughput.)
 */
#define DEBUG_META_LOG       0

/*
 * DEBUG_IRQEV — the comprehensive IRQ/PIC/ISR event ring (guest/debug/irqev.*).
 * Records every PIC transition (raise/inject/eoi/mask) plus every IRQ delivery /
 * IRET with from->to CS:IP into one timeline, and dumps the whole ring to
 * /IRQEV.BIN when the BSP detects a wedge (decode with tools/decode-irqev.py).
 * The hardest, most recurring bugs are IRQ-side, so this is the standing
 * instrument for them.  Also gates two smaller sibling diagnostic rings in the
 * same domain (folded here rather than adding their own flags): the PIC
 * lifecycle quick-look ring (pic.c pic_irq_ring_dump) and the IRQ-delivery
 * causal ring (run.c irqdbg — one-shot dump on a #GP-during-delivery).  But the
 * ring is a fixed ~2.2 MB buffer, so it is OFF by default and compiled out
 * ENTIRELY (buffers included; call sites become no-ops) unless armed here.
 * DEBUG_MODE alone does NOT enable it — DEBUG_MODE is on for nearly every build
 * (perf checks included), where the buffer has no place.
 *   1 — record + wedge-dump (IRQ debugging / repro capture)
 *   0 — compiled out, no buffer, zero cost (default; release & perf)
 * Only meaningful when DEBUG_MODE >= 1.
 */
#define DEBUG_IRQEV          0

/*
 * DEBUG_DEVLOG — unified TSC-stamped device-event ring (guest/debug/devlog.*):
 * a 16-byte-per-record timeline of PIC/DMA/SB16/i8042 events behind the
 * Ctrl+Alt+A audio diag (the dynamic picture a point-in-time dump misses).
 * Sibling of DEBUG_IRQEV — same deal: a fixed ~128 KB ring, compiled out
 * entirely (call sites become no-op inlines) unless armed here; DEBUG_MODE
 * alone does NOT enable it.
 *   1 — record (audio-pipeline / device-timeline debugging)
 *   0 — compiled out, no buffer, zero cost (default; release & perf)
 * Only meaningful when DEBUG_MODE >= 1.
 */
#define DEBUG_DEVLOG         0

/*
 * DEBUG_AUDIODBG — the Ctrl+Alt+A audio-diag capture (audio.c audio_diag_capture):
 * dumps a point-in-time /AUDIODBG.BIN (audio.c pacing + host ALSA + PIC/DMA/SB16
 * state, TLV) + /AUDIORING.BIN (devlog timeline) + /AUDIO.WAV (the post-clip mixed
 * output ring).  decode-audiodbg.py reads AUDIODBG.BIN.  Carries ~1.5 MB of fixed
 * capture/scratch buffers, so OFF by default and compiled out entirely (the
 * aggregator + its helpers pic_copy_ring / sb16_copy_state / dma_copy_state /
 * host_audio_get_diag) unless armed.  Consumes the IRQEV + DEVLOG rings (each
 * armed independently).  Only meaningful when DEBUG_MODE >= 1.
 *   1 — capture (audio-pipeline debugging)
 *   0 — compiled out, no buffers, zero cost (default)
 */
#define DEBUG_AUDIODBG       0

/* (DEBUG_BLKRING 은 갔다 — 2026-09-21.  블록 트레이스 링은 런타임 노브 JIT_BLKRING=1 이고 기본 OFF,
 *  기록은 블록 머리의 스텁 호출이다: guest/debug/blkring.h · jit.c §blkring-stub.) */

/*
 * DEBUG_VGA_VR — 0x3DA vertical-retrace waveform probe (guest/vga/vga_regs.c +
 * vga_device.c).  Answers "does the guest's vsync poll ever LAND in the retrace
 * window, and how evenly does the frame anchor advance" — the pair of questions
 * that expose guest-timer firing jitter (DESIGN-GUEST-TIMER §0.1 A1).
 * Runtime-armed on top of this with DBG_CLASSES=VR.
 *
 * ★COMPILE-TIME gated, unlike the other timing probes, because
 * 0x3DA is read ~7 MILLION times a second by a spinning guest: even an
 * always-false runtime branch is 7 M branches/s on the hottest guest path we
 * have.  The others (PIC grant ~190/s, PIT control word ~35/s, MPU port ~120/s,
 * vga_render ~70/s) are nowhere near that and stay env-only.
 *   1 — compile the probe in (arm with DBG_CLASSES=VR)
 *   0 — compiled out, zero cost (default)
 */
#define DEBUG_VGA_VR         1

/*
 * DEBUG_FREEZE — device-wedge / host-hang auto-capture (guest/debug/freeze.*).
 * On a detected freeze it writes the full post-mortem bundle to META (IRQEV +
 * AUDIODBG + AUDIORING + AUDIO.WAV + a guest snapshot + /FREEZE.TXT reason) — the
 * only capture path left when the host is wedged and hotkeys are dead.  Three
 * off-BSP detectors (1 s tick): heartbeat-stall, stranded-ISR (fires even while
 * the guest still runs), and lock-deadlock (trylock-probes each device mutex and
 * NAMES the stuck one), plus a per-loop wedge self-check on the BSP.  Adds a
 * worker watchdog thread + a tiny mutex-probe hook per device, so OFF by default
 * and compiled out entirely unless armed.  Builds on the independently-armed
 * IRQEV/DEVLOG/AUDIODBG dumps.  Only meaningful when DEBUG_MODE >= 1.
 *   1 — auto-capture freezes      0 — compiled out, zero cost (default)
 */
#define DEBUG_FREEZE         1

/*
 * ★기본 CPU 모델 — vcpu_cpu_select (vcpu.c) 의 «기본값» 일 뿐이다.  실행 노브 `CPU=HV_ONLY|JIT_ONLY` 가 재빌드 없이
 *   바꾸고, `TEST_ENGINE` 레그가 요구하는 모델이 그 위에 선다.  아래 옛 서술은 두 모델의 뜻으로 읽어라.
 * Default guest CPU execution mode.
 * Selects how vcpu_run executes the guest from the first VM entry:
 *
 *   DEBUG_EXEC_HYPERVISOR — the guest runs VM-native on the hardware VM (KVM).
 *                           vcpu_run enters the VM every iteration.
 *   DEBUG_EXEC_JIT        — the guest runs on the NON-VM software executor (the
 *                           shape-keyed JIT) from boot: vcpu_run prefers the JIT
 *                           every iteration, dropping to a single VM step per
 *                           coverage-gap fallback (which also delivers guest
 *                           IRQs).  NOTE: this is historically called the
 *                           "jit" path — the run entry (`jit_run`) and gap
 *                           log (`[jit-gap]`) keep the legacy name, but
 *                           "jit" here means "the non-VM executor = the JIT",
 *                           NOT the retired tree-walking JIT (removed
 *                           6ea1ac0).  A quiet [jit-gap] log means the hot
 *                           path runs fully under the JIT.
 *
 * Only meaningful when DEBUG_MODE >= 1.  Pure-JIT TEST mode (run only through
 * jit_run, NO HV fallback — on a coverage gap report "[test-gap]" and HALT
 * via checkpoint_break — the trustworthy TESTCPU-oracle path) is a RUNTIME
 * arming only: `TEST_ENGINE=cksum,engine=JIT` at the COM's entry BREAK.
 */
#define DEBUG_EXEC_HYPERVISOR  0
#define DEBUG_EXEC_JIT      1
#define DEBUG_EXEC_MODE        DEBUG_EXEC_JIT 

/* cpbp self-test: arm a code-patch BP at this guest linear addr at first VMRUN
 * (0 = off).  Set nonzero + DEBUG_EXEC_HYPERVISOR to prove HV stops via
 * OUT 0xE9,AL without DR/TF (verified 2026-06-09 @ 0x11089e on snap-sr-divanchor). */
#define CPBP_SELFTEST_LIN      0

/*
 * Sub-mode of DEBUG_EXEC_JIT (ignored under DEBUG_EXEC_HYPERVISOR — perm-HV
 * only has effect while a sustained JIT window runs).  Selects how a
 * coverage gap (an instruction/gate the JIT does not yet implement) is
 * handled:
 *
 *   0 — sustained: per fallback, take ONE VM step (which also delivers any
 *       pending guest IRQ) then resume on the JIT.  The hot path stays
 *       on the JIT while gaps flow through the VM.  This is the steady-state
 *       target — once JIT coverage is complete no fallback fires and the
 *       run is pure-JIT.
 *   1 — permanent-HV-on-fallback: the FIRST jit-window exit (gap fallback,
 *       HALT yield, or IRQ-deliver-fail) hands the whole rest of the run to the
 *       hypervisor.  Paired with the allowlist (mask every mnemonic, unmask one
 *       at a time — edit jit_allow_defaults() + rebuild) this is the reliable
 *       stepwise harness for (a) early JIT development, where few instructions
 *       are implemented yet every run still completes via the VM, so the first
 *       unmask that breaks the result pinpoints a mis-implemented handler, and
 *       (b) bringing a long/complex run (e.g. boot) up under full JIT coverage
 *       incrementally.
 *
 * The two converge once the JIT handles everything (no fallback ever
 * fires, so 1-step-then-resume and permanent-handoff are indistinguishable).
 */
#define DEBUG_EXEC_JIT_PERMHV  0

/* No-undefined oracle alignment 은 빌드 상수가 아니라 실행 노브다 — `JIT_NO_UNDEFINED` (run.c §no-undef). */

/*
 * JIT per-iteration TSC probe (new measurement plan).  A single
 * tsc_rdtsc() at the very top of the jit_run for-body, guarded by #ifdef so it
 * is TRULY zero when undefined — no runtime g_p100_on branch, no dead code.
 * Undefined by default; uncomment to enable.  (Part 2 — what the timestamp feeds:
 * top-to-top per-iteration delta accumulate + report — TBD.)
 */
// #define JIT_TSC_PROBE

/*
 * Decode-cache miss-cause stat (verification, no TSC).  When defined, classify
 * every lookup miss as cold / conflict / stamp (from the slot's old contents at
 * miss time) and print a windowed [jit-miss] breakdown every 256K misses.
 * Cheap (a few compares + an increment per miss + a hit counter); no rdtsc.  Use
 * to confirm the per-128B-line stamp dropped the real-mode false-SMC (stamp%).
 * Undefined by default; uncomment to enable.
 */
// #define JIT_MISSSTAT

/*
 * Truncation profiler (jit phase-cost attribution — new measurement plan).
 * When defined, jit_run grows a SELF-CONTAINED measurement loop (armed via
 * jit_meas_arm(); see jit.c jit_meas_run) that times jit_step_one
 * one PHASE at a time.  Method: a single tsc_rdtsc() at the harness loop top
 * (the kept policy — never mid-body, so no per-instruction probe cost and no
 * compiler-reorder hazard); the step is cut short at a selected phase boundary
 * by a side-effect-free early return (STEP_MEAS_CUT), so the top-to-top delta
 * measures exactly "loop top -> cut".  rdtsc/loop/restore overhead is constant
 * across cuts, so PHASE COST = (delta at later cut) - (delta at earlier cut).
 * A volatile sink consumes each cut-phase's live values so the measured segment
 * is not dead-code-eliminated.
 *
 * The guest is frozen (restored each iteration), so the dcache entry stays
 * L1-resident: this measures per-phase COMPUTE cost only and is BLIND to the
 * fat-entry cache-footprint/thrash cost BY CONSTRUCTION.  Footprint needs the
 * complementary working-set sweep (mode 2) or a fat-vs-slim full-workload A/B.
 *
 * Undefined by default (production byte-identical, like JIT_MISSSTAT);
 * uncomment to compile the harness in.
 *
 * Two ways to drive it:
 *   JIT_MEAS        — compile the harness in.  The FROZEN sweep (one parked
 *                        instruction, per-phase compute cost) is then driven by
 *                        jit_meas_arm(); the STREAM profiler by
 *                        jit_meas_stream_set() — both from a break/chk-cmd.
 *   JIT_MEAS_STREAM — implies JIT_MEAS *and* auto-starts the STREAM
 *                        profiler at jit_run entry (no chk-cmd needed): it
 *                        prints per-phase averages over the live instruction
 *                        stream every ~1 s on COM1, including the realistic
 *                        dcache-entry footprint penalty (lookup1-lookup2).
 *                        Uncomment this ONE line to just see the numbers.
 */
// #define JIT_MEAS
// #define JIT_MEAS_STREAM
#ifdef JIT_MEAS_STREAM
#define JIT_MEAS
#endif

/* Lightweight whole-instruction speed probe (no per-instruction rdtsc, no
 * re-runs).  One TSC at the start of a 10000-instruction continuous window, one
 * at the end → real cycles/instruction with the rdtsc-pair noise amortized away.
 * The window is discarded on any discontinuity (HLT wait, jit_run re-entry
 * after a VM-step gap), so it only reports clean continuous-execution speed.
 * Prints "[jit-speed] N cyc/insn" to COM1.  Undefined by default. */
// #define JIT_SPEEDTEST

/* (DEBUG_DECODE_CUSTOM_PRIMARY removed 2026-06-21: custom_decode() is retired —
 * its claim set was merged into jit_xlate_fused()'s DECODE arm, the unified
 * front-end now used unconditionally on the miss path via jit_decode(), with Zydis
 * as the fallback for unclaimed shapes.) */

/*
 * Basic-block JIT — the sole software executor.
 *
 * There is no compile-time on/off gate any more (the old DEBUG_JIT macro and the
 * pure-JIT A/B are gone): the JIT is always built into jit_run and is
 * what DEBUG_EXEC_JIT runs.  jit_run translates the basic block at the
 * current RIP into native x86-64 (jit_emit.h), caches it (keyed on the decode
 * cache's gpa + SMC stamp), and runs it directly; an untranslatable instruction
 * ends the block and the per-op handler steps it.  Correctness is anchored by the
 * TESTCPU / markverify / sweep HV oracle running on the JIT path.
 *
 * Runtime debug/bisection knobs are deliberately NOT compile-time constants here:
 * a value you binary-search must change without a rebuild, so they live in KVM_*
 * environment variables (read at startup / the COM's entry BREAK).  Indexed here
 * for discoverability, the ones paired with DEBUG_EXEC_JIT:
 *
 *   JIT_BUDGET=N      run N guest instructions on the JIT, then switch
 *                         PERMANENTLY to the hypervisor (run.c jit_set_budget; make new / new-qemu: JIT_BUDGET=N).
 *                         Binary-search N to localize a corrupting instruction the
 *                         marker/resync oracle structurally cannot catch.
 *   TESTCPU=<mode>[,…] — arm the TESTCPU oracle run mode (sweep / checksum,
 *                        golden vs pure-JIT) at the entry BREAK —
 *                        see vmm_test.c testcpu_parse / checkpoint_break().
 */

/*
 * Text-mode render invariant check.  Diagnoses bugs in the
 * VRAM → surface → composite pipeline by running shadow renders /
 * memcmp 검증 in parallel with the live path.  Two stages:
 *
 *   stage-1 (vga_device.c) — on race-detected frames, re-render
 *           vram_text_copy into shadow_guest_surface; compare to
 *           guest_surface.  Mismatch ⇒ dirty diff bug.
 *   stage-2 (compositor.c) — right after the guest→composite blit
 *           and BEFORE the rendering lock is released, memcmp
 *           composite vs guest in the used region.  Mismatch ⇒
 *           blit_rect bug.
 *
 *   0 — off (zero runtime cost, shadow_guest_surface not allocated)
 *   1 — on (cheap classifier ~150 ns/frame; full shadow render only
 *           on race-detected frames; mismatches logged to COM1)
 *
 * Kept off by default in committed source; flip to 1 locally to
 * diagnose suspected text-render correctness bugs.
 */
#define DEBUG_VGA_TEXT_INVARIANT  0

/*
 * Compositor torn-blit trace (compositor.c).
 *
 * The compositor reads guest_surface lock-free.  When it cannot fence
 * vga_render (try_lock fails, i.e. vga_render is mid-write) for
 * COMPOSITOR_MAX_SKIP passes in a row, it blits the surface TORN — part old
 * frame, part new.  Since vga_render redraws the whole framebuffer every tick
 * and draws the hardware cursor LAST, a torn blit almost always catches
 * "framebuffer redrawn, cursor not yet drawn" and presents one frame with no
 * cursor — the suspected source of the ~1 Hz cursor blink on the S3 desktop.
 *
 * This logs each torn blit with a microsecond timestamp and the running
 * fenced/torn tallies, so the torn RATE can be compared against the observed
 * blink rate.  Pure diagnostic — no behaviour change.  If the rates match,
 * the double-buffer fix (atomic front-buffer publish) is warranted.
 *
 *   0 — off
 *   1 — on ([TORN] lines to COM1)
 */
#define DEBUG_COMPOSITOR_TEAR  0

/*
 * S3 extended-CRTC read/unlock trace (vga_regs.c).
 *
 * Our S3 extended CRTC (0x19-0x6F) is a raw store/readback bank, so every
 * chip-identity register (CR2D/2E/2F extended+new chip ID, CR30 chip ID,
 * CR36 memory config, CR37/53/59/6C) reads back 0 — real hardware and 86Box
 * return fixed values there.  That is the suspected reason the S3 ViRGE
 * Windows 3.1 driver refuses with "The selected display driver does not
 * support current graphics chip."  This trace records which extended index
 * the guest actually reads, in order, with the value we return and the
 * CR38/CR39 unlock state at the time (86Box gates CR30 on
 * (CR38 & 0xCC) == 0x48), plus every CR38/CR39 write.
 *
 * Capped at 4 logged reads per index so steady-state polling of
 * CR31/CR35/CR51 cannot flood COM1 while still showing the init sequence.
 *
 *   0 — off
 *   1 — on ([S3RD] / [S3LOCK] lines to COM1)
 *
 * Diagnostic only — remove (or flip back to 0) once the identity registers
 * are implemented.  Bed: experiments/win31kr-s3-auto.ini.
 */
#define DEBUG_S3_TRACE      0

/*
 * BSP-invariant assert for try_irq_dispatch_bsp().  That fast path skips
 * the apic_is_bsp() guard because its only caller (the vcpu_run loop) is
 * structurally BSP-only (vmm_main → vcpu_session → vcpu_run;
 * APs are parked in ap_idle_loop and never enter the guest run loop; the
 * VMCB is BSP-bound).  If that invariant is ever broken — e.g. a future
 * guest-SMP design that VMRUNs on APs — this catches it.
 *
 *   0 — off.  No apic_is_bsp() call on the hot path (the whole point of
 *       the fast path), so DEBUG builds keep clean per-VMEXIT timings.
 *   1 — on.  try_irq_dispatch_bsp() asserts it is running on the BSP.
 *       Re-introduces a host-LAPIC read on every VMEXIT — DO NOT leave
 *       on while measuring performance.
 *
 * Only meaningful when DEBUG_MODE >= 1.  Off by default precisely so the
 * everyday debug build (used for bug-hunting + perf attribution) is not
 * slowed by a host-LAPIC read per exit.
 */
#define DEBUG_ASSERT_BSP_DISPATCH  0

/* Headless TESTCPU sweep.  The marker-bounded jit-vs-HV differential is normally
 * driven interactively (chk-cmd testcpu-cfg sweep + jit-markverify on at the COM's
 * entry break over COM2).  With no COM2 — a `--no-bg` one-shot, the only flow some
 * harnesses can sustain — there is nothing to drive it.  Nonzero here = per-form case
 * count: at the COM's entry break (no-COM2 path) pre-arm sweep mode + markverify so the
 * differential runs autonomously to host.log.  0 = off (interactive --bp unaffected). */
#define DEBUG_TESTCPU_AUTOSWEEP  0

/* Headless TESTCPU checksum verify (sibling of AUTOSWEEP, same no-COM2 autorun).
 * The checksum oracle = HV-golden cksum vs pure-jit cksum, byte-identical.  At the
 * COM's entry break pre-arm checksum mode (cfg count = ..._COUNT) and:
 *   1 — HV golden  (run under the hypervisor, no jit)
 *   2 — pure-jit (jit test-mode)
 * Run once each, diff the [testcpu] cksum= lines.  0 = off. */
#define DEBUG_TESTCPU_AUTOCKSUM        0
#define DEBUG_TESTCPU_AUTOCKSUM_COUNT  2   /* random cases/form (NSPECIAL still runs) */

#endif /* TOOLS_DEBUG_CONFIG_H */
