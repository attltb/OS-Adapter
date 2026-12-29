#ifndef VM_H
#define VM_H

#include <efi.h>

/*
 * VM Abstraction Layer
 *
 * Provides a vendor-neutral interface for Intel VMX and AMD SVM.
 * Modeled after Linux KVM's kvm_x86_ops pattern: a function pointer
 * vtable initialized once at boot based on CPU vendor.
 *
 * Consumers (BIOS handlers, snapshot, debug) use vcpu_t and the
 * convenience accessors below.  Backend-specific code (run loop,
 * page table setup) remains in svm.c / vmx.c.
 */

/* ================================================================== */
/* Backend identity                                                    */
/* ================================================================== */

#define VM_BACKEND_SVM 1   /* AMD SVM */
#define VM_BACKEND_VMX 2   /* Intel VMX */
#define VM_BACKEND_KVM 3   /* Linux /dev/kvm (userspace VMM) */

/* 4 is never one of OUR backends — it is the oracle's.  86Box writes our
 * SNP2 container (tools/86box/src/src/osa_snap.c, OSA_SNAP_BACKEND_86BOX)
 * so a snapshot header can carry it, and the loader uses it to tell "this
 * file was authored by the other axis" from "this file is mine".  Declared
 * here so both the engine and snap_inspect.py read one list.               */
#define VM_BACKEND_86BOX 4 /* 86Box oracle (docs/platform/DESIGN-86BOX-SNAPSHOT.md) */

/* ================================================================== */
/* Exception bitmap (shared between SVM and VMX)                       */
/* ================================================================== */

/* Intercept: #DE(0), #BP(3), #UD(6), #GP(13), #PF(14)
 * #DB(1) is only intercepted in debug mode (for DR breakpoints).
 *
 * All intercepted exceptions are re-injected into the guest via
 * vcpu_inject_event() so the IVT handler runs — matching real
 * hardware behavior.  Guest software can freely replace IVT entries.
 * #DB is checked against our breakpoint infrastructure first. */
#if DEBUG_MODE >= 1
#define VM_EXCEPTION_BITMAP \
    ((1U << 0) | (1U << 1) | (1U << 3) | (1U << 6) | (1U << 13) | (1U << 14))
#else
#define VM_EXCEPTION_BITMAP \
    ((1U << 0) | (1U << 3) | (1U << 6) | (1U << 13) | (1U << 14))
#endif

/* ================================================================== */
/* Segment register indices                                            */
/* ================================================================== */

#define VM_SEG_ES    0
#define VM_SEG_CS    1
#define VM_SEG_SS    2
#define VM_SEG_DS    3
#define VM_SEG_FS    4
#define VM_SEG_GS    5
#define VM_SEG_GDTR  6
#define VM_SEG_LDTR  7
#define VM_SEG_IDTR  8
#define VM_SEG_TR    9

/* ================================================================== */
/* save_hw_state exchange-format layout (HWST_*)                       */
/*                                                                     */
/* The blob every save_hw_state/load_hw_state implementation produces/ */
/* consumes = the AMD VMCB save area REBASED to offset 0, followed by  */
/* the guest fxsave image.  One layout, many producers: svm.c raw-     */
/* copies its VMCB save area; the JIT marshals its register    */
/* file directly (jit.c iops_save_hw_state); the diff oracles and   */
/* the snapshot engine read it.  svm.c carries _Static_asserts pinning */
/* VMCB_* - 0x400 == HWST_* so the two definitions cannot drift.       */
/*                                                                     */
/* Segment blocks: 16 bytes each (hwst_seg_t), at index*0x10 in the    */
/* VM_SEG_* order (ES,CS,SS,DS,FS,GS,GDTR,LDTR,IDTR,TR — identical to  */
/* the VMCB ordering, so HWST_SEG(VM_SEG_x) is a plain multiply).      */
/* ================================================================== */
typedef struct __attribute__((packed)) {
    UINT16 selector;
    UINT16 attrib;        /* VMCB-compressed attribute encoding */
    UINT32 limit;
    UINT64 base;
} hwst_seg_t;

#define HWST_SEG(i)   ((UINT32)(i) * 0x10u)   /* VM_SEG_ES..VM_SEG_TR */
#define HWST_CPL      0x0CB   /* BYTE  */
#define HWST_EFER     0x0D0   /* QWORD */
#define HWST_CR2      0x140   /* QWORD */
#define HWST_CR4      0x148   /* QWORD */
#define HWST_CR3      0x150   /* QWORD */
#define HWST_CR0      0x158   /* QWORD */
#define HWST_DR7      0x160   /* QWORD */
#define HWST_DR6      0x168   /* QWORD */
#define HWST_RFLAGS   0x170   /* QWORD */
#define HWST_RIP      0x178   /* QWORD */
#define HWST_RSP      0x1D8   /* QWORD */
#define HWST_RAX      0x1F8   /* QWORD */
#define HWST_FPU      0x200   /* 512-byte fxsave image */

/* ================================================================== */
/* Segment descriptor (backend-neutral)                                */
/* ================================================================== */

typedef struct {
    UINT16 selector;
    UINT16 attrib;
    UINT32 limit;
    UINT64 base;
} vm_seg_t;

/* ================================================================== */
/* Unified exit reasons                                                */
/* ================================================================== */

typedef enum {
    VM_EXIT_HLT,        /* Guest executed HLT (guest idle) */
    VM_EXIT_IOIO,       /* I/O port access (IN/OUT) */
    VM_EXIT_INTR,       /* External interrupt (host INTR) */
    VM_EXIT_EXCEPTION,  /* Guest exception (#DB, #GP, etc.) */
    VM_EXIT_NPF,        /* Nested page fault / EPT violation */
    VM_EXIT_RSM,        /* Guest executed RSM instruction */
    VM_EXIT_VMMCALL,    /* Guest executed VMMCALL/VMCALL (BIOS stub trap) */
    VM_EXIT_IRQ_WINDOW, /* Guest became interruptible (VINTR / interrupt window) */
    VM_EXIT_CPUID,      /* Guest executed CPUID (we intercept to mask features) */
    VM_EXIT_MSR,        /* Guest RDMSR/WRMSR deflected to our model (see
                         * vm_msr_info_t) — kernel-decoded backends only. */
    VM_EXIT_SHUTDOWN,   /* Triple fault: SVM SHUTDOWN / VMX TRIPLE_FAULT.
                         * Dispatcher translates this into a hard reset
                         * request; the run loop observes vm_reset_pending
                         * and tears the inner loop down. */
    VM_EXIT_UNKNOWN,    /* Anything else */
} vm_exit_t;

/* ================================================================== */
/* Reset requests                                                      */
/* ================================================================== */

/*
 * Guest-initiated SOFT reset path (CPU INIT only — 0x92 fast reset,
 * 0xCF9 RCPU=0, 8042 KBC P2 pulse).  Producers call vm_request_reset();
 * the run loop drains it between VMEXITs and applies the reset in
 * vc_do_reset() (CPU registers back to POR; device + memory state
 * preserved — AT-era warm-boot semantics).
 *
 * Chipset RESET# semantics (0xCF9 RCPU=1, triple fault, user-deliberate
 * Setup Save & Reset, host front-panel RESET) is *not* queued through
 * here — those callers invoke host_reset_warm() / host_reset_cold()
 * directly via UEFI Runtime Services so the platform re-launches our
 * EFI app instead of taking a UEFI-bypass shortcut that would skip
 * our boot screen.
 */
typedef enum {
    VM_RESET_NONE = 0,
    VM_RESET_SOFT,
    VM_RESET_S3_WAKE,   /* §s3-wake — S3 에서 깸: CPU 는 리셋 상태 (RAM · 장치 그대로) → 실모드로 FACS 깨움 벡터 (`pm/s3.c`) */
} vm_reset_kind_t;

void            vm_request_reset(vm_reset_kind_t kind);
vm_reset_kind_t vm_reset_pending(void);   /* Peek — does not clear. */
vm_reset_kind_t vm_consume_reset(void);   /* Peek + clear in one critical section. */

/* I/O exit info (returned by get_io_info) */
typedef struct {
    UINT16  port;
    BOOLEAN is_in;      /* TRUE = IN, FALSE = OUT */
    UINT8   size;       /* Access size in bytes: 1, 2, or 4 */
    BOOLEAN is_rep;     /* REP prefix present */
    BOOLEAN is_str;     /* String I/O (INS/OUTS) */
    UINT8   addr_size;  /* Address-register width in bytes: 2 (DI/SI),
                         * 4 (EDI/ESI), or 8 (RDI/RSI).  Derived from the
                         * code segment's default addressing mode plus any
                         * 0x67 override the guest used on the INS/OUTS.
                         * Only meaningful when is_str = TRUE. */
    UINT8   seg;        /* Segment register index used as the memory
                         * operand's effective segment.  Encoding matches
                         * VM_SEG_ES/CS/SS/DS/FS/GS (0..5).  For INS the
                         * architecturally fixed destination is always ES,
                         * so this only matters on OUTS where the guest
                         * may emit a 0x26/2E/36/3E/64/65 segment-override
                         * prefix.  Only meaningful when is_str = TRUE. */
    UINT64  next_rip;   /* RIP after the I/O instruction */
    UINT32  count;      /* Number of items the access transfers.  1 for a
                         * normal IN/OUT.  For a KVM-coalesced string/REP
                         * IN/OUT (INS/OUTS), this is the iteration count the
                         * kernel batched into the data buffer (see io_str_buf)
                         * and is_str stays FALSE.  SVM/VMX keep their string
                         * path via is_str + str_fn and leave this 1. */
} vm_io_info_t;

/* NPF / EPT violation info (returned by get_npf_info) */
typedef struct {
    UINT64  gpa;        /* Guest physical address of the faulting access */
    BOOLEAN is_write;   /* TRUE = write, FALSE = read */
    BOOLEAN is_exec;    /* TRUE = instruction fetch */
    UINT64  next_rip;   /* RIP after the faulting instruction */
} vm_npf_info_t;

/* MMIO exit info (returned by get_mmio_info — kernel-decoded backends only).
 *
 * Meaningful ONLY when the backend supplies get_mmio_info (KVM does; SVM/VMX
 * leave it NULL).  A non-NULL get_mmio_info signals that the backend / kernel
 * has ALREADY decoded the faulting access and hands its width and (for writes)
 * the value directly — no instruction decode needed.  SVM/VMX get only the GPA
 * from their NPF exit, so they recover width and value by decoding the trapped
 * instruction themselves (guest/mmio.c mmio_dispatch); they do not implement
 * this channel.  See DESIGN-LINUX-KVM-PIVOT.md §5. */
typedef struct {
    UINT64  gpa;        /* Guest physical address of the faulting access */
    BOOLEAN is_write;   /* TRUE = write, FALSE = read */
    UINT8   size;       /* Access width in bytes: 1, 2, 4 (8 for 64-bit MMIO) */
    UINT64  value;      /* Writes: the data being written, little-endian.
                         * Reads: undefined on entry — the run loop fills the
                         * read result and returns it via complete_mmio_read. */
} vm_mmio_info_t;

/* MSR exit info (returned by get_msr_info — kernel-decoded backends only).
 *
 * Same shape and same reason as vm_mmio_info_t above: a register our model
 * owns must be answered by OUR model on every execution path, not just the
 * one the JIT takes.  Without this channel KVM services guest
 * RDMSR/WRMSR in-kernel with HOST semantics — it refuses the P6 registers it
 * does not know (the kernel logs `Unhandled WRMSR(0x11e)`, the guest takes
 * #GP) and answers the architectural ones from the host CPU, which is exactly
 * how the guest once read the HOST's microcode patch level.  See
 * guest/cpu/x86/msr_emu.h. */
typedef struct {
    UINT32  index;      /* MSR index (ECX at the faulting instruction) */
    BOOLEAN is_write;   /* TRUE = WRMSR, FALSE = RDMSR */
    UINT64  value;      /* WRMSR: the value being written.
                         * RDMSR: undefined on entry — the run loop fills it
                         * and returns it via complete_msr. */
} vm_msr_info_t;

/* Pending-event / virtual-IRQ representation — backend-neutral.
 *
 * Backends translate between this struct and their native registers
 * (SVM VMCB.EVENTINJ/VINTR vs. VMX VMCS entry-interruption-info +
 * interrupt-window-exiting).  The numeric `kind` values are chosen to
 * coincide with both SVM EVENTINJ.TYPE and VMX entry-info.TYPE so the
 * translation is identity-on-the-wire for the 4 cases we use.
 *
 * Snapshot consumes this struct, which lets a save on one backend
 * load on the other without losing semantics. */
typedef enum {
    VM_EVENT_KIND_EXTINT = 0,   /* external interrupt (hw IRQ via PIC/LAPIC) */
    VM_EVENT_KIND_NMI    = 2,
    VM_EVENT_KIND_HWEXC  = 3,   /* hardware exception (#GP, #PF, …) */
    VM_EVENT_KIND_SWINT  = 4,   /* software interrupt (INT n) */
} vm_event_kind_t;

typedef struct {
    BOOLEAN valid;
    UINT8   vector;
    UINT8   kind;                /* vm_event_kind_t */
    BOOLEAN error_code_valid;
    UINT32  error_code;
} vm_event_t;

/* Virtual-IRQ "auto-inject when guest is interruptible" state.
 *
 * SVM has a dedicated register (VMCB.VINTR.V_IRQ + V_INTR_VECTOR);
 * VMX's analogue is interrupt-window exiting plus a hypervisor-side
 * pending vector.  The snapshot only needs the abstract "pending +
 * vector" pair; backends reconstruct the actual control bits on load. */
typedef struct {
    BOOLEAN pending;             /* TRUE = a virtual IRQ is queued */
    UINT8   vector;              /* meaningful only when pending */
} vm_vintr_t;

/* ================================================================== */
/* vCPU and backend operations                                         */
/* ================================================================== */

typedef struct vcpu vcpu_t;

/*
 * vm_ops_t — backend vtable.
 *
 * Each backend (SVM, VMX) fills this once at init time.
 * All functions take vcpu_t* as first argument for backend data access.
 */
typedef struct {
    /* --- Guest scalar registers --- */
    UINT64 (*get_rax)(vcpu_t *);
    void   (*set_rax)(vcpu_t *, UINT64);
    UINT64 (*get_rsp)(vcpu_t *);
    void   (*set_rsp)(vcpu_t *, UINT64);
    UINT64 (*get_rip)(vcpu_t *);
    void   (*set_rip)(vcpu_t *, UINT64);
    UINT64 (*get_rflags)(vcpu_t *);
    void   (*set_rflags)(vcpu_t *, UINT64);

    /* --- Software-saved GPRs (RBX/RCX/RDX/RSI/RDI/RBP) by VM_GPR_* index ---
     * Routed through the vtable (instead of vcpu->gprs direct) so external
     * consumers see the active backend's live register file (§2.7 (B)). */
    UINT64 (*get_gpr)(vcpu_t *, int idx);
    void   (*set_gpr)(vcpu_t *, int idx, UINT64 val);

    /* --- Control registers --- */
    UINT64 (*get_cr0)(vcpu_t *);
    void   (*set_cr0)(vcpu_t *, UINT64);
    UINT64 (*get_cr3)(vcpu_t *);
    void   (*set_cr3)(vcpu_t *, UINT64);
    UINT64 (*get_cr4)(vcpu_t *);
    void   (*set_cr4)(vcpu_t *, UINT64);
    UINT64 (*get_cr2)(vcpu_t *);
    void   (*set_cr2)(vcpu_t *, UINT64);  /* set guest CR2 before re-injecting #PF */
    UINT64 (*get_fault_addr)(vcpu_t *);  /* #PF faulting linear addr (SVM EXITINFO2 / VMX exit-qual) */

    /* --- Segment registers --- */
    vm_seg_t (*get_seg)(vcpu_t *, int which);
    void     (*set_seg)(vcpu_t *, int which, vm_seg_t seg);

    /* --- CPL (current privilege level) ---
     * SVM keeps CPL in a dedicated VMCB byte (0x4CB) that hardware does NOT
     * re-derive from CS on VMRUN, so a software interrupt-delivery / mode
     * change that lowers the ring must write it explicitly.  VMX has no CPL
     * field — it is implicit in CS.RPL/SS.DPL — so its setter is a no-op and
     * the getter derives it.  Keeps jit's privilege transitions consistent
     * with the VM path (Bochs load_cs sets CPL = CS.DPL on inner-privilege
     * interrupt entry). */
    UINT8 (*get_cpl)(vcpu_t *);
    void  (*set_cpl)(vcpu_t *, UINT8 cpl);

    /* --- Debug registers --- */
    UINT64 (*get_dr6)(vcpu_t *);
    void   (*set_dr6)(vcpu_t *, UINT64);
    UINT64 (*get_dr7)(vcpu_t *);
    void   (*set_dr7)(vcpu_t *, UINT64);
    /* §sync-regs — `vcpu_t.dr[]` 그림자를 백엔드에서 새로 맞춘다 (KVM 은 exit 마다 안 가져온다).  다른 엔진·스냅샷이 그림자를
     * 읽기 «전» 에 부른다.  NULL 이면 그림자가 늘 맞다. */
    void   (*sync_dr)(vcpu_t *);

    /* --- Interrupt / event injection ---
     * type: 0 = external interrupt, 3 = hardware exception
     * err_code valid iff has_err — required for #DF/#TS/#NP/#SS/#GP/#PF/#AC
     * because the CPU pushes the error code on the exception frame, and the
     * guest IDT handler reads it from there.  Skipping the error code on
     * re-injection leaves the handler's stack misaligned by 4 bytes — JEMMEX
     * V86 monitor #GP handler is the canonical victim. */
    void (*inject_event)(vcpu_t *, UINT8 vector, UINT8 type,
                         UINT32 err_code, BOOLEAN has_err);

    /* raise_smi: assert SMI# at the CPU.  Returns TRUE if the backend entered
     * SMM natively (the run loop / chipset must NOT also drive the software SMM
     * path).  KVM handles SMM in-kernel (KVM_SMI: save state, jump to SMBASE,
     * and RSM) and has no userspace RSM exit — so the software smm.c entry/exit
     * cannot run there.  SVM/VMX leave this NULL: smm.c emulates SMM in software
     * (manual state + VM_EXIT_RSM intercept). */
    BOOLEAN (*raise_smi)(vcpu_t *);

    /* read_msr: read an MSR by index, mirroring a guest RDMSR.  On the
     * hardware-VM backends the guest executes RDMSR directly (pass-through MSR
     * bitmap, no exit); the software JIT runs in its own context and
     * cannot issue the CPL0 RDMSR itself.  It keeps its own copy of the handoff
     * set (msrs_get/msrs_set below, §msr-handoff) and comes here only for an
     * index outside it.
     * Returns FALSE if the backend rejects the index (the guest would #GP),
     * in which case the caller reflects #GP(0).  KVM services it via
     * KVM_GET_MSRS against the vCPU's modeled MSR state — the same value the
     * guest would observe natively.  SVM/VMX leave this NULL (a future
     * bare-metal backend would wire it to a direct RDMSR). */
    BOOLEAN (*read_msr)(vcpu_t *, UINT32 index, UINT64 *value);

    /* write_msr: write an MSR by index, mirroring a guest WRMSR (the RDMSR
     * counterpart — SeaBIOS's coroutine path reads and writes the same MSR a few
     * instructions apart).  Returns FALSE on a rejected index (guest #GP → #GP(0)).
     * KVM services it via KVM_SET_MSRS against the vCPU's modeled MSR state. */
    BOOLEAN (*write_msr)(vcpu_t *, UINT32 index, UINT64 value);

    /* Exception error code for the most recent VM_EXIT_EXCEPTION.  Valid
     * only when the vector is one of #DF/#TS/#NP/#SS/#GP/#PF/#AC and the
     * backend's per-exit error-code-valid bit was set; otherwise returns 0
     * and the caller must not flag has_err on re-injection. */
    UINT32 (*get_exit_excp_err_code)(vcpu_t *);

    /* --- VM execution ---
     * vmrun: execute one guest entry/exit cycle.
     * Must save/restore host GPRs, load guest GPRs from vcpu->gprs,
     * execute the vendor-specific VM entry (VMRUN / VMLAUNCH+VMRESUME),
     * and save guest GPRs back to vcpu->gprs on exit. */
    void (*vmrun)(vcpu_t *);

    /* --- Exit info ---
     * get_exit_reason: translate vendor-specific exit code → vm_exit_t.
     * get_exit_excp_vec: for VM_EXIT_EXCEPTION, return the exception vector.
     * get_io_info: for VM_EXIT_IOIO, return port/direction/next_rip.
     * get_raw_exit: return the raw vendor-specific exit code (for logging). */
    vm_exit_t     (*get_exit_reason)(vcpu_t *);
    UINT8         (*get_exit_excp_vec)(vcpu_t *);
    vm_io_info_t  (*get_io_info)(vcpu_t *);
    vm_npf_info_t (*get_npf_info)(vcpu_t *);
    UINT64        (*get_raw_exit)(vcpu_t *);

    /* --- MMIO data channel (kernel-decoded backends only; NULL on SVM/VMX) ---
     * get_mmio_info != NULL means the backend already decoded the trapped MMIO
     * access: it returns the width and (for writes) the value, so the run loop
     * services it through the device callback without decoding the instruction.
     * After servicing a READ, the run loop passes the device's read result back
     * via complete_mmio_read so the backend completes the load on re-entry.
     * SVM/VMX leave both NULL and decode the trapped instruction instead. */
    vm_mmio_info_t (*get_mmio_info)(vcpu_t *);
    void           (*complete_mmio_read)(vcpu_t *, UINT64 value);

    /* --- MSR data channel (kernel-decoded backends only; NULL on SVM/VMX) ---
     * get_msr_info returns the index/direction/value of a guest RDMSR/WRMSR the
     * backend deflected to us.  complete_msr hands back the outcome: ok=FALSE
     * makes the backend raise #GP(0) in the guest, which is what an MSR nobody
     * models must do.  SVM/VMX leave both NULL — their MSR permission bitmap
     * feeds the ordinary intercept path instead. */
    vm_msr_info_t (*get_msr_info)(vcpu_t *);
    void          (*complete_msr)(vcpu_t *, BOOLEAN ok, UINT64 value);

    /* complete_io_read: after the run loop services a PIO IN (the result is now
     * in RAX via set_rax), push the low `size` bytes of RAX into the kernel's
     * PIO data buffer so KVM loads it into the guest register on re-entry — KVM
     * takes IN data from run->io.data_offset, not the userspace-set RAX.  SVM/VMX
     * leave this NULL: their set_rax already updates the guest register directly. */
    void           (*complete_io_read)(vcpu_t *, UINT8 size);

    /* prime_io_write: BEFORE the run loop services a single PIO OUT, load the
     * value the kernel captured at run->io.data_offset into the cached RAX, so
     * the per-port write handler (which reads GET_RAX) sees the correct operand.
     * For `OUT DX, AX` the value is in AX anyway, but for a string `OUTS` that
     * KVM reports as a single access (count == 1, not a coalesced REP), the value
     * is the DS:SI memory operand — present only at data_offset, NOT in AX — so
     * without this the handler reads a stale AX (e.g. an ATAPI command packet
     * written via per-word OUTSW collapses to one repeated word).  Cache-only (no
     * regs_dirty): the guest's real AX is untouched.  SVM/VMX leave this NULL —
     * their str_fn path reads the operand from guest memory directly. */
    void           (*prime_io_write)(vcpu_t *, UINT8 size);

    /* io_str_buf: pointer to the backend's batched string/REP PIO data buffer
     * (vm_io_info_t.count > 1, is_str == FALSE).  The kernel batched `count`
     * items there and did the guest-memory access itself; the run loop walks the
     * buffer and feeds each item through the per-port single-access handler — the
     * device dispatch is the guest run loop's job, not the facility's.  Returns
     * the raw buffer (mechanism: only the backend knows where the kernel put it).
     * NULL on backends that keep the native INS/OUTS path (is_str + str_fn). */
    UINT8 *        (*io_str_buf)(vcpu_t *);

    /* ★io_is_string: 「이 PIO 종료가 INS/OUTS(문자열 폼) 인가」 (2026-09-12, striosem 이 잡음).
     * KVM 은 count==1 인 INSB/OUTSB 와 IN/OUT 을 같은 모양(run->io)으로 보고하고, 우리 단일
     * 접근 경로는 결과/값을 **캐시된 RAX 에 싣는다** (set_rax · prime_io_write) — 문자열 폼에선
     * 그 RAX 가 게스트에 되밀려 AL 이 «새는» 결함이었다 (실리콘/JIT: INS/OUTS 는 누산기를 안
     * 바꾼다).  백엔드가 CS:RIP 의 바이트를 디코드해 답한다 (KVM_TRANSLATE 로 페이징 아래도).
     * NULL = 모른다 (옛 동작). */
    BOOLEAN        (*io_is_string)(vcpu_t *);

    /* ★§io-keep-rax (12-10): TRUE = 이 백엔드는 IN 의 결과를 «PIO 버퍼» 에서 다음 진입 머리에 싣고 (KVM complete_userspace_io —
     * 8 · 16 비트는 «그때의 RAX» 위에 합친다), OUT 의 값도 버퍼에 있다.  그러면 단일 접근 경로가 캐시된 RAX 를 쓴 뒤 «늘» 되돌려도
     * 결과가 같다 — IN 은 커널이 버퍼 값을 얹고, INS/OUTS 는 누산기를 안 바꾸니.  그래서 io_is_string (명령 바이트 디코드 ·
     * 페이지 표 걷기 — 사용자 공간 exit 처리의 ~10 %) 을 부를 필요가 없다.  `HV_IO_KEEP_RAX=0` = 예전 길. */
    BOOLEAN        io_keep_rax;

    /* §pit-fuse (12-11): 단일 IN/OUT exit 를 서비스한 «뒤» (결과가 캐시된 RAX 에 있을 때 · 되돌리기 전) — 그 명령과 뒤따르는 단순한
     *   명령들 (jmp $+2 · nop · 같은 장치 포트 IN/OUT · mov ah,al · xchg ah,al) 을 백엔드가 이어 실행하고 RIP · RAX 를 그 뒤로 둔다.
     *   돌려주는 값 = 이어 실행한 명령 수 (0 = 아무것도 안 했다 · 캐시 그대로).  >0 이면 호출자는 RAX 를 되돌리지 않는다.
     *   NULL = 없음. */
    int            (*io_fuse)(vcpu_t *, UINT16 port, BOOLEAN is_in);

    /* flush_pending_io: complete + CLEAR KVM's deferred PIO/MMIO completion — the
     * step KVM otherwise runs at the NEXT KVM_RUN (advancing rip past the I/O
     * insn) — WITHOUT entering the guest (via run->immediate_exit).  KVM reports
     * KVM_EXIT_IO with rip left AT the insn; the normal run loop relies on the
     * next KVM_RUN to complete it.  But a path that leaves a KVM_EXIT_IO WITHOUT a
     * following completing KVM_RUN (the markverify replay breaks at its END-marker
     * OUT) strands that completion: the NEXT KVM_RUN then runs it against a fresh
     * KVM_SET_REGS baseline, advancing THAT rip past the old insn's length — the +2
     * IP-shift the sweep hit.  Call this at such a break so rip lands past the OUT
     * and no stale completion survives.  SVM/VMX/EFI leave it NULL: they advance
     * rip at exit, so there is no deferred completion to flush. */
    void           (*flush_pending_io)(vcpu_t *);
    /* §leaf-complete — run_pending_completion: 밀린 완료를 «게스트 진입 없이» 돌리되,
     * 그 완료가 «새 IO/MMIO exit» 로 이어지면(rep 문자열 명령의 다음 반복 — 커널
     * 에뮬레이터가 한 KVM_RUN 안에서 이어 낸다) TRUE 를 돌려준다: 호출자는 그 exit 를
     * 평소처럼 서비스하고 다시 부른다.  FALSE = 명령이 완전히 은퇴했다(레지스터·RIP
     * 최종).  flush_pending_io 는 반환값 0 의 새 exit 를 INTR 로 덮어 버리므로 rep 에는
     * 못 쓴다.  KVM 전용 — SVM/VMX/EFI 는 NULL. */
    BOOLEAN        (*run_pending_completion)(vcpu_t *);

    /* --- Host interrupt handling ---
     * enable_host_intr: briefly open an interrupt window so pending
     *   host ISRs can fire, then close it.  Called only from the
     *   VMEXIT_INTR handler.  Host code runs with interrupts disabled
     *   after VMEXIT (SVM: GIF=0 auto, VMX: IF=0 auto).
     *   SVM: STGI; STI; NOP; CLI; CLGI
     *   VMX: STI; NOP; CLI
     * get_intr_vector: return the interrupt vector that caused the
     *   VM exit (from VMCB EXITINFO1 or VMCS EXIT_INTERRUPTION_INFO).
     *   Only valid when exit reason is VM_EXIT_INTR. */
    void (*enable_host_intr)(vcpu_t *);
    /* disable_host_intr: mask host interrupt delivery (SVM: CLGI, VMX: CLI) —
     * the manual counterpart of the automatic mask a VMEXIT performs.  Used to
     * bracket an JIT device-handler call (ioport_dispatch /
     * mmio_try_access) so it runs as atomically as the hypervisor's VMEXIT
     * handler: the sustained JIT runs with host interrupts ENABLED (so
     * the host timer ticks → guest IRQ), but a handler call corresponds to a
     * VMEXIT handler, which the hardware runs with host interrupts masked.
     * Paired with enable_host_intr to restore. */
    void (*disable_host_intr)(vcpu_t *);
    UINT8 (*get_intr_vector)(vcpu_t *);

    /* --- Snapshot: hardware state serialization ---
     * save_hw_state: serialize the guest's architectural CPU state to buf.
     * load_hw_state: deserialize from buf back into backend structures.
     * The buf layout is the EXCHANGE FORMAT shared by every producer/
     * consumer (SVM raw-copy, the JIT's direct marshaller, the
     * diff oracles, snapshot files): the AMD VMCB save area rebased to
     * offset 0 (HWST_* constants in this header) + the 512-byte fxsave
     * image at HWST_FPU.  Producers that are not a VMCB must marshal
     * INTO this layout. */
    void (*save_hw_state)(vcpu_t *, void *buf);
    void (*load_hw_state)(vcpu_t *, const void *buf);

    /* --- Guest FPU/SSE state (fxsave image) ---
     * Returns the backend's 512-byte, 16-aligned guest fxsave area — the
     * canonical guest x87/MMX/SSE state between VMRUNs (the VMRUN path
     * fxrstors it before entry and fxsaves it after exit).  The JIT's
     * x87 engine swaps it onto the live FPU around each delegated x87
     * instruction and patches the FIP/FDP/FOP fields to guest-semantic
     * values afterwards. */
    UINT8 *(*fpu_area)(vcpu_t *);

    /* --- FPU/SSE state migration at the jit<->backend handoff ---
     * Peer-backend model (like get_gpr/set_gpr): the FPU's canonical home is
     * whichever backend is currently running.  fpu_load syncs the backend's
     * live FPU register file INTO the fpu_area buffer (so the JIT sees
     * the current FPU when it takes over); fpu_store syncs the buffer back to
     * the backend's FPU regs (so a later VMRUN / save_hw_state sees the
     * JIT's result).  Called from jit_load_cpu / jit_store_cpu,
     * exactly where the GPRs migrate — NOT per instruction.
     *
     * NULL on backends where fpu_area already IS the live FPU image (SVM/VMX
     * context-switch guest_fxsave at VMRUN, so no migration is needed); the KVM
     * backend keeps its FPU in the kernel (kvm_fpu) and marshals here. */
    void (*fpu_load)(vcpu_t *);
    void (*fpu_store)(vcpu_t *);

    /* --- MSR migration at the jit<->backend handoff (§msr-handoff) ---
     * Same peer-backend model as the FPU above: each engine holds its own copy of
     * the MSRs the backend models, and they move only at the handoff
     * (jit_load_cpu / jit_store_cpu), batched — one call for the whole set.
     * Returns how many leading entries were transferred (KVM stops at the first
     * index it refuses).  NULL = the backend keeps no MSRs of its own. */
    UINT32 (*msrs_get)(vcpu_t *, const UINT32 *index, UINT64 *value, UINT32 n);
    UINT32 (*msrs_set)(vcpu_t *, const UINT32 *index, const UINT64 *value, UINT32 n);

    /* --- Backend identity ---
     * Stamped into snapshot file headers so a save taken on SVM cannot
     * be loaded on VMX (and vice versa).  Constants from VM_BACKEND_*. */
    UINT8 backend_id;

    /* --- 2nd-level address translation (EPT / NPT) ---
     * set_page_perm: change read/write/exec permissions for a guest
     *   physical page (4KB aligned GPA).  Used by 82441FX shadow RAM.
     * remap_page: change both the backing host page and permissions.
     *   Used for SMRAM overlay. */
    void (*set_page_perm)(vcpu_t *, UINT64 gpa,
                          BOOLEAN read, BOOLEAN write, BOOLEAN exec);
    void (*remap_page)(vcpu_t *, UINT64 gpa, UINT64 hpa,
                       BOOLEAN read, BOOLEAN write, BOOLEAN exec);

    /* map_region: map a large contiguous host-backed region at `gpa` as ONE
     *   relocatable slot (VBE LFB / large PCI BAR windows), or remove it
     *   (enable=FALSE).  Distinct from remap_page's sparse per-page path: an
     *   8MB VRAM aperture would overflow the KVM backend's fixed sparse
     *   high-map, so it gets a dedicated KVM memslot instead.  `hva` is the
     *   host backing pointer; `size` must be page-aligned.  `idx` names the
     *   region (0 .. VM_MAP_REGIONS-1) — one per video card (§dual-head: card n
     *   = region n) · VM_REGION_IVSHMEM (§v4) · VM_REGION_VGPU_HOSTMEM (§v3c); re-calling an index with a new gpa relocates it.
     *   May be NULL on backends without a dedicated-region path. */
    void (*map_region)(vcpu_t *, UINT32 idx, UINT64 gpa, UINT64 hva,
                       UINT64 size, BOOLEAN enable);

    /* --- IRQ window ---
     * request_irq_window: ask for a VMEXIT when guest becomes interruptible.
     *   SVM: set V_IRQ in VMCB_VINTR; VMX: set interrupt-window exiting.
     * clear_irq_window: cancel the request.
     *   Called after successful dispatch or when no longer needed. */
    void (*request_irq_window)(vcpu_t *);
    void (*clear_irq_window)(vcpu_t *);

    /* irq_injectable: TRUE iff the guest can ACTUALLY take an external interrupt
     * at the next entry.  On KVM this is run->ready_for_interrupt_injection,
     * which (unlike RFLAGS.IF alone) also accounts for the STI/MOV-SS interrupt
     * shadow and an already-in-flight pending interrupt.  The PIC must be ACKed
     * (IRR->ISR via pic_get_pending_vector) ONLY when this is TRUE — QEMU
     * kvm_arch_pre_run parity.  ACKing on IF alone strands an IRQ in-service
     * that KVM never delivers (the guest never EOIs it → the line wedges). */
    BOOLEAN (*irq_injectable)(vcpu_t *);

    /* TRUE if hardware-IRQ delivery is ASYNCHRONOUS (the backend queues the
     * vector and the guest CPU takes it at a later entry — KVM userspace
     * irqchip).  Such backends must NOT ACK the PIC (IRR→ISR) at queue time:
     * irq_dispatch peeks the vector, and the PIC ACK is deferred until the
     * backend confirms delivery (irq_delivered_vector), so a phantom ISR bit
     * cannot strand a line.
     * FALSE/0 = synchronous EVENTINJ (VMX/SVM): ACK atomically at inject. */
    BOOLEAN defers_irq_ack;

    /* irq_delivered_vector: for a deferred-ACK backend, the vector whose
     * delivery the last vmrun CONFIRMED (and clears it), or -1 if none.  The run
     * loop drains this right after vmrun and performs the PIC ACK (IRR→ISR) — the
     * PIC is guest-side, the facility only reports the delivery.  NULL / always
     * -1 on synchronous backends (they ACK at inject time). */
    int            (*irq_delivered_vector)(vcpu_t *);

    /* --- Pending event / virtual-IRQ state ---
     * Backend-neutral encoding used by both runtime checks and the
     * snapshot serializer.  Each backend translates between this
     * struct and its native register format (SVM EVENTINJ/VINTR vs.
     * VMX VM-entry interruption info + interrupt-window-exiting).
     * Lets a snapshot taken on SVM load on VMX (and vice versa). */
    void (*get_event)(vcpu_t *, vm_event_t *out);
    void (*set_event)(vcpu_t *, const vm_event_t *evt);
    void (*get_pending_vintr)(vcpu_t *, vm_vintr_t *out);
    void (*set_pending_vintr)(vcpu_t *, const vm_vintr_t *vi);

    /* --- Reset-time interruptibility shadow ---
     * Clear STI/MOV-SS/SMI/NMI shadows on chip RESET#.  Real hardware
     * loses these latches; if our reset_cpu does not clear them, a
     * post-reset VMRUN may inherit "MOV SS shadow" and skip the first
     * IRQ injection unexpectedly.  SVM has no separate field exposed —
     * implement as no-op. */
    void   (*clear_intr_state)(vcpu_t *);

    /* --- Interrupt shadow (STI / MOV-SS one-instruction block) ---
     * Read/write the guest interruptibility shadow so the software JIT
     * can carry it across a mode switch (§2.1): if a burst ends right after an
     * STI/MOV-SS, the next instruction must still execute before any IRQ.  VMX:
     * VMCS_GUEST_INTERRUPTIBILITY (STI/MOV-SS bits); SVM: VMCB interrupt-shadow
     * byte (0x68 bit0).  get returns TRUE if a shadow is active. */
    BOOLEAN (*get_int_shadow)(vcpu_t *);
    void    (*set_int_shadow)(vcpu_t *, BOOLEAN on);

    /* --- Segment attribute encoding (backend-neutral D/B extraction) ---
     * vm_seg_t.attrib carries the backend's RAW packed attribute word
     * (whatever get_seg produced), so the D/B (default operand/address
     * size) bit lives at a backend-specific position.  Rather than branch
     * on backend_id in the hot decode path, each backend publishes the bit
     * index here:  SVM VMCB packed attrib = bit 10, VMX access rights =
     * bit 14.  A backend chooses how it packs attrib in get_seg and reports
     * the matching bit.  Read via vm_seg_is_32bit(). */
    UINT8 seg_db_bit;

    /* TRUE iff this backend's native vm_seg_t.attrib is ALREADY in the
     * HWST exchange-format (= AMD VMCB) encoding, so the JIT's
     * direct snapshot marshaller can copy seg attribs verbatim into the
     * blob.  SVM: TRUE.  VMX (and any backend whose seg attrib differs from
     * VMCB packing): FALSE → the marshaller falls back to sync+copy, which
     * routes attribs through the backend's own save_hw_state converter. */
    BOOLEAN seg_attrib_is_hwst;

    /* --- Diagnostic: raw control area (oracle use only) ---
     * Return a pointer to the backend's flat control-area bytes and set
     * *len, or NULL if the backend has no flat control area to expose.
     * SVM: the VMCB control area (offset 0, 0x400 bytes).  VMX: NULL (the
     * VMCS is opaque, accessed via vmread/vmwrite).  Used solely by the
     * interrupt-delivery differential oracle to byte-compare control state
     * that save_hw_state (state-save area only) does not cover; consumers
     * must degrade gracefully (skip the compare) when this is NULL. */
    const UINT8 *(*ctrl_area)(vcpu_t *, UINTN *len);
} vm_ops_t;

/* ================================================================== */
/* Guest physical memory                                               */
/*                                                                     */
/* guest_mem_base: host-virtual pointer to guest physical address 0.   */
/* Only the first g_guest_ram_size bytes are mapped via NPT/EPT.      */
/*                                                                     */
/* guest_pages[]: per-page indirection table tracking the current      */
/* host-virtual address backing each guest physical page.  Mirrors     */
/* EPT/NPT: when remap_page() changes the backing HPA for a GPA,      */
/* guest_pages[] is updated so host-side mem_read/mem_write sees       */
/* the same memory as the guest.                                       */
/*                                                                     */
/* guest_mem_base always points to the original contiguous allocation   */
/* — use it for bulk init (memset) and NPT/EPT page table             */
/* construction, NOT for per-byte guest memory access.                 */
/* ================================================================== */

extern UINT8 *guest_mem_base;

/* Guest RAM size — resolved at boot from /SETUP.INI ram_mb (see
 * boot_alloc_guest_memory).  The page shift/size are platform
 * constants and stay as macros; the byte count and the page count
 * vary per boot and live in globals.                               */
#define GUEST_PAGE_SHIFT 12
#define GUEST_PAGE_SIZE  (1U << GUEST_PAGE_SHIFT)

extern UINT32  g_guest_ram_mb;
extern UINT64  g_guest_ram_size;
extern UINTN   g_guest_num_pages;

/* Allocate guest_pages[] / guest_pages_perm[] (sized to ram_mb) and
 * publish g_guest_ram_*. Must run after pmm_init and before
 * boot_alloc_guest_memory.  Calling more than once is a no-op. */
void guest_ram_init(UINT32 ram_mb);

/* Per-page indirection table tracking the host-virtual backing of
 * each guest physical page.  Sized to g_guest_num_pages; allocated
 * by guest_ram_init via PMM.  Mirrors EPT/NPT: when remap_page
 * changes the HPA for a GPA, this array is updated so host-side
 * mem_read/mem_write see the same memory as the guest. */
extern UINT8 **guest_pages;

/* Backend-neutral shadow of EPT/NPT permission bits, one byte per page.
 *
 *   bit 0 : read         bit 1 : write         bit 2 : exec
 *
 * Both SVM (NPT) and VMX (EPT) maintain this in their remap_page and
 * set_page_perm ops so the snapshot engine can reproduce the full
 * mapping (HPA via guest_pages[] + perms via guest_pages_perm[]) on
 * load without reading backend-specific page table entries.  Unlike
 * guest_pages[] which only changes on HPA-replacing remap_page, this
 * also captures perm-only flips (vga_mem_ept_update, fdhc DRAM hole)
 * that don't go through remap_page. */
extern UINT8 *guest_pages_perm;

#define GUEST_PERM_R 0x01
#define GUEST_PERM_W 0x02
#define GUEST_PERM_X 0x04
#define GUEST_PERM_RWX (GUEST_PERM_R | GUEST_PERM_W | GUEST_PERM_X)

/* ================================================================== */
/* High mappings — NPT/EPT pages ABOVE guest RAM                       */
/*                                                                     */
/* The guest's physical map legitimately extends past RAM: the SeaBIOS */
/* high alias at 0xFFFC0000 (32-bit POST code is linked up there), the */
/* VBE LFB, PCI option-ROM BARs.  guest_pages[] is sized to RAM, so    */
/* those NPT/EPT entries had no host-side mirror — mem_read* returned  */
/* ZEROS where the guest CPU reads real bytes, and the JIT     */
/* silently fetched/executed zeros out of the SeaBIOS high alias (the  */
/* PM-boot divergence).  This small range table is that mirror: both   */
/* backends' remap_page/track_perm feed it via the guest_mem_* hooks   */
/* below, and the mem_read/mem_write out-of-RAM path resolves          */
/* through it.  Ranges coalesce (registration is a per-page loop over  */
/* a contiguous region); one perm per range — a page flip splits it.  */
/* ================================================================== */

typedef struct {
    UINT64 gpa;     /* page-aligned guest-physical base */
    UINT64 host;    /* host backing base (page-aligned) */
    UINT64 size;    /* bytes */
    UINT8  perm;    /* GUEST_PERM_* */
} guest_himap_t;

#define GUEST_HIMAP_MAX 16
extern guest_himap_t guest_himaps[GUEST_HIMAP_MAX];
extern UINTN         guest_himap_count;

void   guest_himap_note(UINT64 gpa, UINT64 hpa, UINT8 perm);  /* above-RAM gpa; coalesces per-perm */
void   guest_himap_note_perm(UINT64 gpa, BOOLEAN r, BOOLEAN w, BOOLEAN x);
void   guest_himap_replace(UINT64 gpa, UINT64 size, UINT64 hpa, UINT8 perm); /* re-back [gpa, +size) */
UINT64 guest_himap_read(UINT64 gpa, UINT32 w);     /* unmapped → 0 */
void   guest_himap_write(UINT64 gpa, UINT32 w, UINT64 val); /* unmapped/RO → dropped */
UINT8 *guest_himap_host(UINT64 gpa, UINT32 len, UINT8 need); /* §str-himap — 한 범위 안 + 권한 → 호스트 포인터 */

static inline void guest_mem_init(void)
{
    for (UINTN i = 0; i < g_guest_num_pages; i++) {
        guest_pages[i] = guest_mem_base + i * GUEST_PAGE_SIZE;
        guest_pages_perm[i] = GUEST_PERM_RWX;
    }
}

static inline void guest_mem_remap_page(UINT64 gpa, UINT64 hpa)
{
    UINTN idx = (UINTN)(gpa >> GUEST_PAGE_SHIFT);
    if (idx < g_guest_num_pages)
        guest_pages[idx] = (UINT8 *)(hpa & ~0xFFFULL);
    else
        /* Legacy bare-metal helper (no current caller): the paired
         * guest_mem_track_perm sets the real perm right after, so seed RWX. */
        guest_himap_note(gpa, hpa, GUEST_PERM_RWX);
}

static inline void guest_mem_track_perm(UINT64 gpa,
                                        BOOLEAN r, BOOLEAN w, BOOLEAN x)
{
    UINTN idx = (UINTN)(gpa >> GUEST_PAGE_SHIFT);
    if (idx >= g_guest_num_pages) {
        guest_himap_note_perm(gpa, r, w, x);
        return;
    }
    UINT8 p = 0;
    if (r) p |= GUEST_PERM_R;
    if (w) p |= GUEST_PERM_W;
    if (x) p |= GUEST_PERM_X;
    guest_pages_perm[idx] = p;
}

/*
 * Guest GPRs not saved/restored by SVM/VMX hardware (VMRUN/VMEXIT).
 * RAX, RSP, RIP, RFLAGS are in the VMCB/VMCS state save area.
 * These must be saved/restored by software around VMRUN.
 */
typedef struct {
    UINT64 rbx;     /* 0x00 */
    UINT64 rcx;     /* 0x08 */
    UINT64 rdx;     /* 0x10 */
    UINT64 rsi;     /* 0x18 */
    UINT64 rdi;     /* 0x20 */
    UINT64 rbp;     /* 0x28 */
    UINT64 r8;      /* 0x30 */
    UINT64 r9;      /* 0x38 */
    UINT64 r10;     /* 0x40 */
    UINT64 r11;     /* 0x48 */
    UINT64 r12;     /* 0x50 */
    UINT64 r13;     /* 0x58 */
    UINT64 r14;     /* 0x60 */
    UINT64 r15;     /* 0x68 */
} guest_gprs_t;

/*
 * Index for the six software-saved GPRs routed through the get_gpr/set_gpr
 * vtable hooks.  Order matches the
 * first six guest_gprs_t fields so the HW backend can index vcpu->gprs
 * directly; RAX/RSP have dedicated ops because they are VMCB/VMCS-resident,
 * not in vcpu->gprs.  These are accessed through ops (not vcpu->gprs direct)
 * so that GET_BX/CX/… see the live backend's register file regardless of
 * which backend (HW or the JIT) is running.
 */
enum {
    VM_GPR_RBX = 0, VM_GPR_RCX, VM_GPR_RDX,
    VM_GPR_RSI, VM_GPR_RDI, VM_GPR_RBP,
};

/* Shared HW-backend GPR accessors (read/write vcpu->gprs by VM_GPR_* index).
 * Both svm_ops and vmx_ops point at these — the software-saved GPRs live in
 * the backend-neutral vcpu->gprs, so the implementation is identical. */
UINT64 vm_hw_get_gpr(vcpu_t *v, int idx);
void   vm_hw_set_gpr(vcpu_t *v, int idx, UINT64 val);

/*
 * vcpu_t — virtual CPU state visible to all consumers.
 *
 * gprs     : software-saved GPRs (RBX ~ R15), shared across backends.
 * backend  : opaque pointer to backend data (VMCB* for SVM, NULL for VMX
 *            which uses the hardware-managed current VMCS).
 */
struct vcpu {
    const vm_ops_t *ops;
    guest_gprs_t    gprs;
    void           *backend;
    /* Guest DR0-DR3: backend-neutral shadow (neither VMCB nor VMCS holds them;
     * physical DR0-3 are owned by the host breakpoint infra).  DR6/DR7 live in
     * the backend (get_dr6/dr7 ops).  The JIT's MOV DR reads/writes this
     * directly so a value set in jit survives jit<->VM transitions; the VM
     * path leaves it untouched.  Snapshot persistence is a separate concern. */
    UINT64          dr[4];
};

/* ================================================================== */
/* Convenience inline accessors                                        */
/* ================================================================== */

static inline UINT64 vcpu_rax(vcpu_t *v)                    { return v->ops->get_rax(v); }
static inline void   vcpu_set_rax(vcpu_t *v, UINT64 val)    { v->ops->set_rax(v, val); }
static inline UINT64 vcpu_rsp(vcpu_t *v)                    { return v->ops->get_rsp(v); }
static inline void   vcpu_set_rsp(vcpu_t *v, UINT64 val)    { v->ops->set_rsp(v, val); }
static inline UINT64 vcpu_gpr(vcpu_t *v, int idx)           { return v->ops->get_gpr(v, idx); }
static inline void   vcpu_set_gpr(vcpu_t *v, int idx, UINT64 val) { v->ops->set_gpr(v, idx, val); }
static inline UINT64 vcpu_rip(vcpu_t *v)                    { return v->ops->get_rip(v); }
static inline void   vcpu_set_rip(vcpu_t *v, UINT64 val)    { v->ops->set_rip(v, val); }
static inline UINT64 vcpu_rflags(vcpu_t *v)                 { return v->ops->get_rflags(v); }
static inline void   vcpu_set_rflags(vcpu_t *v, UINT64 val) { v->ops->set_rflags(v, val); }

static inline UINT64 vcpu_cr0(vcpu_t *v)                    { return v->ops->get_cr0(v); }
static inline void   vcpu_set_cr0(vcpu_t *v, UINT64 val)    { v->ops->set_cr0(v, val); }
static inline UINT64 vcpu_cr3(vcpu_t *v)                    { return v->ops->get_cr3(v); }
static inline void   vcpu_set_cr3(vcpu_t *v, UINT64 val)    { v->ops->set_cr3(v, val); }
static inline UINT64 vcpu_cr4(vcpu_t *v)                    { return v->ops->get_cr4(v); }
static inline UINT64 vcpu_cr2(vcpu_t *v)                    { return v->ops->get_cr2(v); }
static inline void   vcpu_set_cr2(vcpu_t *v, UINT64 val)   { v->ops->set_cr2(v, val); }
static inline UINT64 vcpu_fault_addr(vcpu_t *v)            { return v->ops->get_fault_addr(v); }
static inline BOOLEAN vcpu_get_int_shadow(vcpu_t *v)       { return v->ops->get_int_shadow(v); }
static inline void   vcpu_set_int_shadow(vcpu_t *v, BOOLEAN on) { v->ops->set_int_shadow(v, on); }
static inline void   vcpu_set_cr4(vcpu_t *v, UINT64 val)    { v->ops->set_cr4(v, val); }

static inline vm_seg_t vcpu_seg(vcpu_t *v, int which)                    { return v->ops->get_seg(v, which); }
static inline void     vcpu_set_seg(vcpu_t *v, int which, vm_seg_t seg)  { v->ops->set_seg(v, which, seg); }
static inline UINT8    vcpu_cpl(vcpu_t *v)                  { return v->ops->get_cpl(v); }
static inline void     vcpu_set_cpl(vcpu_t *v, UINT8 cpl)   { v->ops->set_cpl(v, cpl); }

/* Shorthand: read just the base or selector of a segment */
static inline UINT64 vcpu_seg_base(vcpu_t *v, int which) { return v->ops->get_seg(v, which).base; }
static inline UINT16 vcpu_seg_sel(vcpu_t *v, int which)  { return v->ops->get_seg(v, which).selector; }

/* D/B bit 추출 — backend 별로 attrib 인코딩이 달라 위치가 다르다.  비트
 * 위치는 backend 가 vm_ops.seg_db_bit 로 게시한다 (SVM=10, VMX=14) — backend_id
 * 분기 없이 data 한 번 읽어 hot decode 경로 비용을 늘리지 않는다.
 * code segment 의 D/B=1 → 32-bit default operand/address size, 0 → 16-bit. */
/* ★★D/B 는 «우리» 인코딩에서 읽는다 — 백엔드에게 되묻지 않는다 (2026-09-06).
 *
 * 전에는 `(seg.attrib & (1U << v->ops->seg_db_bit))` 였다.  그 한 줄 때문에
 * 「지금 스택이 32 비트인가」라는 **엔진의 질문**이 백엔드(SVM/VMX) 핸들을
 * 요구했고, 그래서 `vcpu_t *v` 가 JIT/JIT 핸들러 47 곳으로 번져 있었다.
 * 그건 관할 위반이다 (사용자 판단): 엔진이 자기 게스트 상태를 읽는 데 보조
 * 엔진의 vtable 이 왜 필요한가.
 *
 * ∴ `vm_seg_t.attrib` 의 정본 인코딩을 **VMCB-compressed 12 비트**로 못박는다.
 *   오늘 백엔드(KVM)는 이미 경계(`kseg_to_attrib`)에서 그 인코딩으로 낸다 —
 *   바뀌는 코드가 없다.  다른 인코딩을 쓰는 백엔드가 생기면 **그 경계에서**
 *   변환한다: 인코딩 차이는 경계의 지식이지 핸들러의 지식이 아니다.
 *   (`vm_ops_t.seg_db_bit` 은 그 경계가 자기 원본 위치를 적어 두는 자리로 남는다.) */
#define VM_SEG_ATTR_DB  (1U << 10)   /* VMCB-compressed attrib: D/B */
static inline BOOLEAN vm_seg_is_32bit(vm_seg_t seg)
{
    return (seg.attrib & VM_SEG_ATTR_DB) != 0;
}

static inline UINT64 vcpu_dr6(vcpu_t *v)                 { return v->ops->get_dr6(v); }
static inline void   vcpu_set_dr6(vcpu_t *v, UINT64 val) { v->ops->set_dr6(v, val); }
static inline UINT64 vcpu_dr7(vcpu_t *v)                 { return v->ops->get_dr7(v); }
static inline void   vcpu_set_dr7(vcpu_t *v, UINT64 val) { v->ops->set_dr7(v, val); }

static inline void vcpu_inject_event(vcpu_t *v, UINT8 vec, UINT8 type)
{
    v->ops->inject_event(v, vec, type, 0, FALSE);
}

static inline void vcpu_inject_excp_err(vcpu_t *v, UINT8 vec, UINT32 err)
{
    v->ops->inject_event(v, vec, 3, err, TRUE);
}

/* True for x86 exceptions that push an error code on the stack.
 * Source: Intel SDM Vol.3 6.13 / AMD APM Vol.2 8.6. */
static inline BOOLEAN vm_excp_has_err(UINT8 vec)
{
    return vec == 8  || vec == 10 || vec == 11 || vec == 12 ||
           vec == 13 || vec == 14 || vec == 17;
}

/* 2nd-level address translation */

/* ── ★★§remap-flush — 백업이 바뀌면 그 자리에서 «번역해 둔 것» 은 죽는다 ────────
 *
 * 블록 캐시는 **gpa** 로 키를 잡고(`b->tag == dc_gpa`), 그 gpa 의 바이트가 바뀌었나는
 * **스탬프**로 안다.  그런데 스탬프는 «쓰기» 로만 오른다 (`dc_note_write`).  ∴ PAM 이
 * C0000 을 ROM ↔ DRAM 으로 갈아끼우는 것처럼 **호스트 백업 자체가 바뀌는** 사건은
 * 스탬프에 안 잡히고, 옛 바이트로 번역해 둔 블록이 그대로 hit 한다 = 낡은 코드 실행.
 *
 * ★그래서 «백업 교체» 의 길목인 여기서 무효화한다.  호출처는 15 곳이고(PAM·PCI 옵션
 *   ROM·SMM 오버레이·VGA ROM/LFB), 거기마다 적으면 새 호출처가 조용히 빠진다.
 * ★창 안 페이지(`guest_pages` 칸이 있는 곳)는 **그 페이지만** 무효화한다 —
 *   `jit_note_backing_change` = 코드 페이지 쓰기와 같은 규칙(`dc_note_write` → §smc-guard
 *   장부: 그 페이지에서 번역한 블록만 지금 바이트와 대조해 죽이거나 즉치를 고친다).
 *   Cirrus 패킹 SVGA 의 뱅크 전환이 0xA0000 창 16 장을 이 길로 다시 매핑한다 — 전체
 *   무효화였을 때는 뱅크 전환마다 번역 캐시가 통째로 죽었다 (EW Snake 점선 상자: 뱅크
 *   전환 ~500 번 = 초당 전체 무효화 ~3000 번 · 재번역이 시간의 15–26 %).
 *   창 밖(RAM 위 himap)은 그 칸이 없고 드무니 `dcache_flush()` (O(1) epoch 증가 —
 *   `run.c` §flush) 로 통째로.  소프트웨어 TLB 는 안 건드려도 된다: 지금 호출처의 대상은 전부
 *   **레거시 창(A0000–FFFFF)** 이거나 **RAM 위 himap 페이지**인데, 앞은
 *   `mem_fast_hostptr` 이 «토글된다» 는 이유로 이미 fast 대상에서 빼고 뒷것은 애초에
 *   `guest_pages`/TLB 에 없다.  ∴ 낡은 `hostpg` 가 생길 자리가 없다.
 * ★★**권한 변경(`vm_set_page_perm`)에는 안 건다.**  그쪽은 `guest_pages` 의 바이트를
 *   안 바꾼다.  (트랩된 창을 «코드로» 실행하는 경우는 별개 질문이고, 아직 안 봤다.)
 * ★선례: SMM 복귀(`ih_rsm`)는 이미 `dcache_flush()` + `tlb_flush_all()` 을 부른다 —
 *   같은 부류를 그 경로만 막고 있었다.  스냅샷 로드도 자기 자리에서 부른다
 *   (`snapshot.c` — 거기는 `ops->remap_page` 를 직접 부르므로 이 래퍼를 안 지난다). */
void dcache_flush(void);   /* jit/run.c — 디코드/번역 캐시 epoch 증가 (O(1)) */
void jit_note_backing_change(UINT32 gpa, UINT32 len);   /* jit/run.c — 그 범위에서 번역한 블록만 (장부 없으면 dcache_flush) */
void tlb_flush_all(void);
void tlb_flush_xlate(void);  /* jit/mmu.c §win0 — 변환만 바뀐 비우기 (CR·INVLPG): 게스트 선형 창은 그대로 */  /* jit/mmu.c — ★소프트 EPT(gpa→백킹/perm)가 바뀌면 소프트 TLB 의 fast 포인터도 낡는다 (2026-09-17) */
void tlb_flush_gpa(UINT32 gpa);   /* jit/mmu.c — 그 프레임을 든 항목만 (뱅크 전환이 초당 수천 번이라 전체 flush 는 폭풍) */
void tlb_flush_gpa_range(UINT64 base, UINT64 size);

static inline void vm_set_page_perm(vcpu_t *v, UINT64 gpa, BOOLEAN r, BOOLEAN w, BOOLEAN x)
{
    /* §fast — perm 이 fast 비트의 정본이라 바뀌면 그 프레임의 TLB 항목을 비운다.  ★«실제로 바뀐 경우에만»:
     *   `vga_mem_ept_update` 는 트랩 중이면 16 장을 «무조건 재적용» 하고, SR JPLOGO(Mode X)는 Map Mask 가
     *   0x04 경계를 넘을 때마다 그 함수를 불러 프레임당 800 번 → 무조건 비우면 1024 스캔 × 12,800 = 4~6 ms/
     *   프레임 (실측: JPLOGO 버벅, 2026-09-18).  백엔드가 `guest_pages_perm[]` 을 갱신하므로 전후 비교가 정확하다. */
    UINTN   idx_   = (UINTN)(gpa >> GUEST_PAGE_SHIFT);
    BOOLEAN inwin_ = (guest_pages_perm != 0) && (idx_ < g_guest_num_pages);
    UINT8   was_   = inwin_ ? guest_pages_perm[idx_] : 0xFFu;
    v->ops->set_page_perm(v, gpa, r, w, x);
    if (!inwin_ || guest_pages_perm[idx_] != was_) tlb_flush_gpa((UINT32)gpa);
}
static inline void vm_remap_page(vcpu_t *v, UINT64 gpa, UINT64 hpa, BOOLEAN r, BOOLEAN w, BOOLEAN x)
{
    /* §remap-flush — **실제로 백업이 바뀐 경우에만** 비운다.  `vga_update_legacy_window`
     * 는 모드가 바뀔 때마다 B0000–BFFFF 열여섯 장을 «같은 hpa 로» 다시 매핑할 수 있고,
     * 거기서 epoch 를 올리면 아무것도 안 바뀐 자리에서 번역 캐시가 통째로 죽는다.
     * 백엔드가 `guest_pages[]` 에 새 백업을 반영하므로(kvm.c `kvm_remap_page`) 그 칸을
     * 전후로 비교하면 «바뀌었나» 를 정확히 알 수 있다.  창 밖(RAM 위 himap — 옵션 ROM·
     * LFB 등록)은 그 칸이 없고 호출 자체가 드무니 그냥 비운다.
     * ★권한만 달라진 재매핑은 안 비운다 — 바이트가 그대로다 (위 머리말의 같은 이유). */
    UINTN   idx_   = (UINTN)(gpa >> GUEST_PAGE_SHIFT);
    BOOLEAN inwin_ = (guest_pages != 0) && (idx_ < g_guest_num_pages);
    const UINT8 *was_ = inwin_ ? guest_pages[idx_] : 0;
    UINT8   pwas_  = (inwin_ && guest_pages_perm) ? guest_pages_perm[idx_] : 0xFFu;
    v->ops->remap_page(v, gpa, hpa, r, w, x);
    if (!inwin_) dcache_flush();
    else if (guest_pages[idx_] != was_) jit_note_backing_change((UINT32)gpa, GUEST_PAGE_SIZE);
    /* §fast — 백킹이나 perm 이 «실제로» 바뀌었으면 그 프레임의 TLB 항목을 비운다 (2 단 = 소프트 EPT).  같은 hpa·같은
     *   perm 의 재매핑(`vga_update_legacy_window` 의 B0000 16 장)은 안 비운다 — vm_set_page_perm 과 같은 이유. */
    if (!inwin_ || guest_pages[idx_] != was_ || (guest_pages_perm && guest_pages_perm[idx_] != pwas_)) tlb_flush_gpa((UINT32)gpa);
}
#define VM_MAP_REGIONS 6   /* §dual-head — one per video card (0 · 1) · §v4 IVSHMEM's shared memory BAR (2) · §v3c virtio-gpu host-visible memory (3) · X2 Glide PT's IVSHMEM BAR (4) · §x3 VMware SVGA's FIFO BAR (5) */
#define VM_REGION_IVSHMEM 2
#define VM_REGION_VGPU_HOSTMEM 3
#define VM_REGION_GLIDEPT 4
#define VM_REGION_VMSVGA 5
static inline void vm_map_region_n(vcpu_t *v, UINT32 idx, UINT64 gpa, UINT64 hva, UINT64 size, BOOLEAN enable)
{ if (v->ops->map_region) v->ops->map_region(v, idx, gpa, hva, size, enable);
  if (enable) tlb_flush_gpa_range(gpa, size); else tlb_flush_all(); }   /* §fast — 내릴 땐 옛 크기를 모르니 전체 (드물다: 모드 전환) */
/* Region 0.  The video card sources reach theirs through vga_card_shim.h, which
 * turns this into vm_map_region_n(…, VGA_CARD_IDX, …). */
static inline void vm_map_region(vcpu_t *v, UINT64 gpa, UINT64 hva, UINT64 size, BOOLEAN enable)
{ vm_map_region_n(v, 0, gpa, hva, size, enable); }

/* ================================================================== */
/* Unified lifecycle API                                               */
/* ================================================================== */

/* Phase 1: detect CPU + check SVM/VMX support.
 * Fail-fast — caller bails to UEFI shell on EFI_UNSUPPORTED. */
EFI_STATUS vm_check_support(void);

/* Phase 2: allocate guest RAM / VMCB|VMCS /
 * page tables, enable VM, setup, run tests, enter VM execution loop.
 * Does not return on success. */
EFI_STATUS vm_post_init(void);

void vm_shutdown(void);

/* Return CPU_VENDOR_AMD or CPU_VENDOR_INTEL (set by vm_check_support). */
int vm_get_vendor(void);

/* Enable/disable VMEXIT for a single I/O port. */

/* ================================================================== */
/* VMEXIT result (used by guest/cpu.c and bios/call16.c)               */
/* ================================================================== */

/*
 * Result of handling one VMEXIT.
 * vcpu_handle_exit populates this struct and returns it without
 * logging anything itself — callers (vcpu_session, run_until_trap)
 * inspect the fields and emit whatever diagnostic text fits their
 * context.  Keeping the dispatcher silent means every "result
 * reporting" path lives in one place per caller.
 */
typedef struct {
    vm_exit_t reason;
    UINT64    raw_exit;       /* vendor-specific exit code (always populated) */
    BOOLEAN   fatal;          /* TRUE if the exit is unrecoverable */
    BOOLEAN   halted;         /* TRUE on a KVM HLT exit (no in-kernel irqchip;
                               * DESIGN §2.3).  The run loop parks until a guest
                               * IRQ is deliverable.  Bare-metal SVM/VMX never
                               * set this — they do not intercept HLT. */
    BOOLEAN   reset_requested;/* TRUE if vm_reset_pending() was non-NONE at
                               * loop exit.  Paired with fatal=TRUE; the
                               * caller consumes via vm_consume_reset() and
                               * re-enters vcpu_run after vc_do_reset(). */
    UINT64    npf_gpa;        /* NPF guest-phys addr.  Valid when reason == NPF. */
    BOOLEAN   npf_is_write;   /* NPF direction.  Valid when reason == NPF. */
    UINT32    jit_exit;       /* JIT 창의 종료 사유 (jit_exit_t, jit_engine.h) — VM 창은 0 */
} vm_exit_result_t;

/* ---- backup-executor seam ------------------------------------------------
 * Promoted into the backend roster (guest/cpu/x86/cpu_backend.h): the former
 * g_guest_backup_step function-pointer seam is now g_vm_backend.step — one
 * native VM window (vmrun) + the confirmed-delivery PIC ACK + the exit dispatch.
 * The loop-management tail (fatal return, HLT park, need_poll, reset) stays in
 * vcpu_run.  See DESIGN-CPU-BACKEND.md for the {primary, backup} role binding. */

/*
 * Guest CPU execution and virtual computer lifecycle are in:
 *   guest/vcpu.h — VMEXIT handling, IRQ injection, run loop
 *   guest/vc.h   — device init, BIOS setup, VM entry
 */

/* ================================================================== */
/* Global vCPU (single-processor hypervisor)                           */
/* ================================================================== */

extern vcpu_t *vcpu;

/* §attention (vcpu.c) — ring the run loop: it leaves the guest at its next
 * boundary and re-evaluates the loop-top conditions.  vcpu_is_parked() is the
 * ack that it sits in the UI pause gate. */
void    vcpu_request_loop_top(void);
BOOLEAN vcpu_is_parked(void);

#endif /* VM_H */
