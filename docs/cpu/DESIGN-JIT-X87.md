# Native x87 (FPU) in the JIT

Implemented — `src/guest/cpu/x86/jit/fpu.c` (state bracket, delegation, SIGFPE) and `jit.c`
(native emit, `x87_reg_class`, §x87-chain-entry, §x87-silicon-trap, §x87-ptr).

## Model
x87 ops are emitted **natively inside blocks** and run on the **host x87 register file**.  That is
correct only while the guest FP state is resident in the host FPU, so residency and native emit are
one design:

- **Always resident in the JIT window** (§x87-always): on the vCPU thread the host x87 unit *is* the guest x87 for the whole JIT window
  (`jit_run`: `jit_load_cpu` … `jit_store_cpu`).  There is no lifted/lowered state to test.  The FXSAVE image
  (`fpu_area`) is a copy materialised where it is needed:
  - `jit_x87_import` (image → silicon): window start (`jit_load_cpu` — HV, snapshot load, reset changed the image) and
    the end of an image helper (`x87_img_end`).
  - `jit_x87_export` (silicon → image, + the FIP/FDP-shadow and real/V86 CW-patch fix-ups): window end
    (`jit_store_cpu` → `fpu_store`), snapshot save (`iops_save_hw_state`), the head of an image helper (`x87_img_begin`).
    The silicon is left as it is.
  - Holds because **no C on the vCPU thread uses the host x87** — surveyed 2026-11-29: the only functions in the binary
    with x87 instructions are the JIT's own x87 sites, the ring-0 entry stubs and `ring0_call` (which carries the whole
    FPU into and out of the ring-0 VM with XSAVE); MT-32 synthesis runs on the audio thread; the libstdc++ long-double
    locale code is never called; the 14 libm functions the binary imports contain no x87.  Under HV, KVM swaps its own
    guest FPU in and restores the host's on return.  A new x87 user on the vCPU thread breaks this contract.
  - Before: every C excursion (fault delivery, IRET helper, …) paid two XSAVE/XRSTOR pairs — 21 % of the page-fault
    loop in `pfcost`; after: fault round trip 4.17 → 3.50 µs, delivery + IRET 1.79 → 1.25 µs.
- The four helpers whose rules sit on the FXSAVE image and the delegation trampoline (FNCLEX ·
  FNINIT · env forms · FXSAVE/FXRSTOR) export the image, do their work, and import it again
  (`x87_img_begin/end`) — emitted code never has to "ask for" a lowered image.
- x87 is guest-visible state like the arithmetic flags in host RFLAGS (DESIGN-FLAGS-RESIDENT.md);
  the FP swap is the same idea with a 512-byte state instead of a flags word.

## State swap — x87 component only (M2)
The move uses **XSAVE/XRSTOR with RFBM = 1 (component 0, x87 only)** through `g_x87_gxs` (guest working XSAVE
area, 64-byte aligned).

- SSE (bit 1: XMM + MXCSR) is outside the mask, so a mid-block C helper that clobbers host XMM (SysV:
  XMM is caller-saved scratch) cannot corrupt guest XMM — the leave XSAVE never writes XMM back.  A
  plain FXSAVE bracket would be unsafe here; that is why M2 spans can hold helper CALLs.
- Only the x87 region of the canonical 512-byte `fp_area` (control bytes [0,24) + ST0..7 [32,160)) is
  memcpy'd to/from the XSAVE area (same layout as the FXSAVE legacy region — no conversion).  MXCSR and
  XMM in `fp_area` stay owned by the delegation path and the backend.
- XSAVE/OSXSAVE is always available: the shipped host is our own thin Linux + KVM.

## Native emit
- **Reg form (mod==3) ≈ opcode passthrough** — guest ST is host ST, so `D8 C2` (FADD ST,ST(2)) is
  re-emitted verbatim.  `x87_reg_class` tells the emitter how the op meets host EFLAGS:
  - `X87RC_PLAIN` — ST file / SW only: D8/DC/DE arith + FCOM, D9 FLD/FXCH/FNOP and all D9 E0-FF
    unary/transcendental, DD FFREE/FST/FSTP/FUCOM.  Transcendentals stay bit-exact 80-bit.
  - `X87RC_FCMOV` — FCMOVcc (DA/DB C0-DF) reads host ZF/PF/CF (guest flags are resident).
  - `X87RC_FCOMI` — FCOMI/FUCOMI(P) (DB/DF E8-F7) write ZF/PF/CF and clear OF/SF/AF (the 0x8D5 set).
  - `X87RC_NONE` — stays on `ih_x87` delegation: DA E9 FUCOMPP + reserved, DB E0-E4 control
    (FNINIT/FNCLEX/FSETPM), DF E0 FNSTSW AX, DD F0-FF.  Reserved reg-form encodings: §x87-reg-ud.
- **Mem forms** (FLD/FST/FADD/FILD/FIST [mem], int-convert, m80, FLDCW …) are emitted inline: the fast
  path is the guest op on `gs:` (window) or after the soft-TLB check, with a cold landing outside the
  block (DESIGN-FLAGS-RESIDENT.md §메모리 꼬리 «x87 mem 폼»; DESIGN-JIT-EMIT-C.md §3.1).  Staging of a
  write that straddles is flushed by `stage_commit` only when `g_x87_wb_len != 0`.  The mem forms stay
  inline rather than becoming procs (procs measured slower on x87-heavy code).
- **CR0.EM / CR0.TS** (§x87-chain-entry): the block cache key has no EM/TS, so the first FP op in a
  block is preceded by a guard that reads a table cell via ECX + `jrcxz` (host EFLAGS untouched) and
  takes a rare #NM arm (`jit_fpu_block_nm`).
- **FOP/FCS/FIP + FDP/FDS shadow** (§x87-ptr): the native emitter writes the pointer shadow
  (`g_x87_ptrs`) together with the x87 op, as the delegation path does.  The 64-bit host never records
  legacy-mode pointers, so the shadow is the source for env/state images.

## Exceptions — guest CW as-is (§x87-silicon-trap)
The resident image keeps the **guest's control word unchanged**, unmasked bits included.  Silicon then
does what the architecture defines: an op that raises an unmasked exception does not write its result;
the pending state lives in FSW (ES/B) and round-trips through non-waiting XSAVE/XRSTOR across block
boundaries for free; the next waiting op traps → our process gets **SIGFPE** → `jit_fpu_sigfpe` acts as
"VM exit + #MF injection" using the fp-site table (`g_fps`, collected per block).  Masked guests (most
DOS games) never trap and their bytes are unaffected.  The delegation trampoline (`x87_exec`) still
forces masks + software judgement, so signals stay confined to JIT blocks.

## Delegation path (`ih_x87`)
One instruction on the host FPU through a trampoline: FXSAVE host → FXRSTOR guest → op → FXSAVE guest
→ FXRSTOR host.  Gates that fall back to the VM (which raises the architectural fault in-guest): MMIO
operands and env/state formats not implemented (FLDENV/FNSTENV/FRSTOR + PM-format FNSAVE).

## Verification
`tools/testcpu-pivot-campaign.sh {fpu,fpx,mmx,sse}` — CKSUM gap=0 + SWEEP-PASS.  The fpu class checksum
masks FIP/FCS/FDP/FDS/FOP and the C1/busy/exception bits (`tools/tests/cpu/real/tcpufpu.c`).  testcpu
does not exercise residency across chains or SIGFPE under IRQ/#PF — use an x87-heavy title as the
second axis.

## Not done
- SSE/AVX native (separate bulk).  (Guest XMM · MXCSR stay resident across blocks — §xmm-res in fpu.c.)
