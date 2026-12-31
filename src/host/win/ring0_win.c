/*
 * host/win/ring0_win.c — §ring0 on Windows: the JIT's ring-0 runtime VM on WHPX (host/ring0.c's peer · DESIGN-JIT-RING0 ·
 * DESIGN-WINDOWS-PORT §링 0 런타임 VM).  Grew out of the spike (JIT_RING0=selftest — kept below as the self test).
 *
 * What differs from Linux, and why:
 *   - mirror: GPA = HVA + 2^46.  The page tables map the 47-bit user half with global 1 GB pages onto that alias; the GPA
 *     space holds only memory the process has, mapped region by region (VirtualQuery) at the first «unmapped GPA» exit.
 *     WHPX follows the host's later changes to a mapped region (free · re-alloc · decommit — measured, spike ⑤), like KVM's
 *     mmu notifiers.  Linux packs HVA into 1 TB GPA slots instead (its host has 43 physical bits).
 *   - §r0-share (11-27): WHPX lets ONE partition per process map memory, so when the guest has a WHPX partition, this VM
 *     is its VP 1 (host/win/whpx.c whpx_r0_partition) — the offset keeps our alias clear of the guest's low GPAs (the same
 *     host memory, guest RAM included, is mapped twice in one partition: measured to work, build/win/perf/twopart c2/c3).
 *     The guest partition's settings are partition-wide: CPUID exits here (answered with the host's) · its exception bitmap.
 *   - system calls: the VM's `syscall` (LSTAR stub · OUT 0xF0) is replayed by this thread as the same NT call, with RSP on
 *     the VM's stack (stack arguments are the VM's) — then RIP = RCX, RFLAGS = R11.
 *   - segments: GS base = this thread's TEB (C code inside reads gs:[…]); the window is FS (§win-fs · jit_engine.h).
 *   - the in-VM #PF / #MF / #XM entries call their C handlers with the Microsoft ABI (rcx · 32-byte shadow space).
 *   - FPU: the entry stub FXRSTORs the host thread's image and the return stub FXSAVEs it back (SSE / x87 — the build does
 *     not use AVX).
 *   - time: clock_gettime runs on the TSC (§win-clock) — QPC does not work in here; the VP's TSC is set to the host's.
 *
 * On by default (as Linux) — JIT_RING0=0 turns it off.  Without the Windows Hypervisor Platform the VM cannot stand up and the
 * JIT runs outside (no windows) — the same path as JIT_RING0=0.
 */
#include <windows.h>
#include <winhvplatform.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <time.h>

void serial_printf(const char *fmt, ...);

#define WHV_FNS(X) X(WHvGetCapability) X(WHvCreatePartition) X(WHvSetupPartition) X(WHvSetPartitionProperty) \
    X(WHvMapGpaRange) X(WHvCreateVirtualProcessor) X(WHvRunVirtualProcessor) X(WHvGetVirtualProcessorRegisters) \
    X(WHvSetVirtualProcessorRegisters) X(WHvCancelRunVirtualProcessor) X(WHvUnmapGpaRange) X(WHvTranslateGva)
#define DECL(n) static __typeof__(n) *q_##n;
WHV_FNS(DECL)
#undef DECL
static int r0_load(void)
{
    HMODULE h = LoadLibraryExW(L"WinHvPlatform.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!h) return 0;
#define GET(n) if (!(q_##n = (__typeof__(q_##n))(void *)GetProcAddress(h, #n))) return 0;
    WHV_FNS(GET)
#undef GET
    return 1;
}

/* log: straight to the log file descriptor, unbuffered (as ring0.c's r0_log) */
static void r0_log(const char *fmt, ...)
{
    char b[600]; va_list ap; va_start(ap, fmt); int n = vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
    if (n > (int)sizeof b - 1) n = (int)sizeof b - 1;
    if (n > 0) { fwrite(b, 1, (size_t)n, stdout); fflush(stdout); }
}
/* §r0-memx-log — diagnosis lines from the exit loop: WriteFile, no CRT lock (the inside code may hold stdio's · see below) */
static int g_r0_diag;   /* R0_WD=1 — the §r0-memx-log lines and the watchdog (diagnosis) */
static void r0_rawlog(const char *fmt, ...)
{
    if (!g_r0_diag) return;
    char b[400]; va_list ap; va_start(ap, fmt); int n = vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
    if (n > (int)sizeof b - 1) n = (int)sizeof b - 1;
    DWORD w; if (n > 0) WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), b, (DWORD)n, &w, NULL);
}
/* §r0-stats — JIT_STATS=ring0[:<s>]: per-period exits · NT system calls by number (count · cycles outside) · entries ·
 * share of time inside WHvRunVirtualProcessor (ring0.c r0_report's peer).  The loop below is outside the VM but on the
 * thread whose inside code may hold the stdio / heap locks mid-call → only accumulate text here; the JIT boundary prints
 * it (ring0_report_flush, as Linux). */
static char g_r0_rep[2048];
static volatile unsigned g_r0_rep_len;
static void r0_rlog(const char *fmt, ...)
{
    va_list ap; va_start(ap, fmt);
    const unsigned o = g_r0_rep_len;
    if (o < sizeof g_r0_rep - 1u) {
        const int n = vsnprintf(g_r0_rep + o, sizeof g_r0_rep - o, fmt, ap);
        if (n > 0) g_r0_rep_len = (o + (unsigned)n < sizeof g_r0_rep) ? o + (unsigned)n : (unsigned)sizeof g_r0_rep - 1u;
    }
    va_end(ap);
}
void ring0_report_flush(void)
{
    if (!g_r0_rep_len) return;
    serial_printf("%s", g_r0_rep);
    g_r0_rep_len = 0; g_r0_rep[0] = 0;
}

#define R0_PORT_SYSCALL 0xF0
#define R0_PORT_RETURN  0xF1
#define R0_PORT_EXC     0xF2
#define R0_PORT_HOSTCALL 0xF3   /* §r0-hostcall — a host function called from inside, run outside */
#define R0_STACK        (8u << 20)
#define R0_CHUNK_SHIFT  40u

static WHV_PARTITION_HANDLE g_p;
static UINT32   g_vp;                                    /* our VP: 0 in a partition of our own · 1 in the guest's (§r0-share) */
static BOOLEAN  g_shared;                                /* §r0-share — g_p is host/win/whpx.c's guest partition */
#define R0_GPA_OFF (1ull << 46)                          /* GPA = HVA + 2^46 — clear of a guest's low GPAs (§r0-share) */
static uint8_t *g_code, *g_stack, *g_ptpool, *g_fx;
static uint64_t *g_pml4;
static uint64_t g_entry, g_lstar, g_idt_stub0, g_gdt, g_idt, g_tss;
static uint8_t  g_r0_ok;
static uint64_t g_nmaps, g_mapped_bytes, g_nsys, g_nexits, g_ncall;
static uint64_t g_ncancel, g_nmemx, g_nmwaitx, g_nhostcall, g_last_nr, g_last_res, g_last_rip;  /* g_nmwaitx = MONITORX · MWAITX stepped over (§r0-mwaitx) */                      /* exits: WHvCancelRunVirtualProcessor · unmapped GPA (mirror) */
static uint64_t g_cyc_in, g_cyc_call;                    /* TSC inside WHvRunVirtualProcessor · whole ring0_call */
static uint64_t g_sys_hist[1024], g_sys_cyc[1024];       /* NT number → count · cycles of the replayed call */
static uint64_t g_rep_s, g_rep_cyc, g_rep_tsc;           /* JIT_STATS=ring0[:<s>] period (0 = off) */
extern uint64_t jit_stats_ring0_period_s(void);
static inline uint64_t r0_tsc(void) { return __builtin_ia32_rdtsc(); }
static void r0_report(void)
{
    static uint64_t ph[1024], pc[1024], p_exit, p_sys, p_call, p_can, p_mem, p_in, p_cl, p_t;
    unsigned top[8] = { 0 }; uint64_t tv[8] = { 0 };
    for (unsigned n = 0; n < 1024u; n++) {
        const uint64_t d = g_sys_hist[n] - ph[n];
        if (!d) continue;
        for (int k = 0; k < 8; k++) if (d > tv[k]) { for (int m = 7; m > k; m--) { tv[m] = tv[m - 1]; top[m] = top[m - 1]; } tv[k] = d; top[k] = n; break; }
    }
    char b[400]; int o = 0;
    for (int k = 0; k < 8 && tv[k]; k++)
        o += snprintf(b + o, sizeof b - (size_t)o, " %x:%llu(%llu cyc)", top[k], (unsigned long long)tv[k],
                      (unsigned long long)((g_sys_cyc[top[k]] - pc[top[k]]) / tv[k]));
    const uint64_t now = r0_tsc(), dt = p_t ? now - p_t : 0, din = g_cyc_in - p_in, dcl = g_cyc_call - p_cl, dc = g_ncall - p_call;
    r0_rlog("[ring0] d%llus exit %llu (cancel %llu · mirror %llu) · syscall %llu · entries %llu (%llu cyc each, run %llu) · "
            "in WHvRun %llu %% · in ring0_call %llu %% · nr:count(avg cyc)%s\n",
            (unsigned long long)g_rep_s, (unsigned long long)(g_nexits - p_exit), (unsigned long long)(g_ncancel - p_can),
            (unsigned long long)(g_nmemx - p_mem), (unsigned long long)(g_nsys - p_sys), (unsigned long long)dc,
            (unsigned long long)(dc ? dcl / dc : 0), (unsigned long long)(dc ? din / dc : 0),
            (unsigned long long)(dt ? din * 100u / dt : 0), (unsigned long long)(dt ? dcl * 100u / dt : 0), o ? b : " -");
    memcpy(ph, g_sys_hist, sizeof ph); memcpy(pc, g_sys_cyc, sizeof pc);
    p_exit = g_nexits; p_sys = g_nsys; p_call = g_ncall; p_can = g_ncancel; p_mem = g_nmemx; p_in = g_cyc_in; p_cl = g_cyc_call; p_t = now;
    /* the hypervisor's own view (WHvGetVirtualProcessorCounters · optional): time in the hypervisor · intercepts · guest events
     * — what our exit count cannot see (host interrupts · NPT fills handled without coming out to us) */
    {   typedef HRESULT (WINAPI *ctr_fn)(WHV_PARTITION_HANDLE, UINT32, WHV_PROCESSOR_COUNTER_SET, VOID *, UINT32, UINT32 *);
        static ctr_fn f; static int tried;
        static WHV_PROCESSOR_RUNTIME_COUNTERS pr; static struct WHV_PROCESSOR_INTERCEPT_COUNTERS pi; static WHV_PROCESSOR_GUEST_EVENT_COUNTERS pe;
        if (!tried) { tried = 1; HMODULE h = GetModuleHandleW(L"WinHvPlatform.dll");
                      if (h) f = (ctr_fn)(void *)GetProcAddress(h, "WHvGetVirtualProcessorCounters"); }
        WHV_PROCESSOR_RUNTIME_COUNTERS rr; struct WHV_PROCESSOR_INTERCEPT_COUNTERS ri; WHV_PROCESSOR_GUEST_EVENT_COUNTERS re; UINT32 w;
        if (f && SUCCEEDED(f(g_p, g_vp, WHvProcessorCounterSetRuntime, &rr, sizeof rr, &w)) &&
                 SUCCEEDED(f(g_p, g_vp, WHvProcessorCounterSetIntercepts, &ri, sizeof ri, &w)) &&
                 SUCCEEDED(f(g_p, g_vp, WHvProcessorCounterSetEvents, &re, sizeof re, &w))) {
            const WHV_PROCESSOR_INTERCEPT_COUNTER *a = &ri.PageInvalidations, *q = &pi.PageInvalidations;
            static const char *nm[] = { "invlpg", "cr", "io", "hlt", "cpuid", "msr", "other", "pendint", "emul", "dr", "pf" };
            char c[400]; int k = 0;
            for (int i = 0; i < 11; i++) {
                const uint64_t n = a[i].Count - q[i].Count, t = a[i].Time100ns - q[i].Time100ns;
                if (n) k += snprintf(c + k, sizeof c - (size_t)k, " %s:%llu(%llu us)", nm[i], (unsigned long long)n, (unsigned long long)(t / 10u));
            }
            const uint64_t dtot = rr.TotalRuntime100ns - pr.TotalRuntime100ns, dhv = rr.HypervisorRuntime100ns - pr.HypervisorRuntime100ns;
            r0_rlog("[ring0]   hv: runtime %llu ms · in hypervisor %llu ms (%llu.%llu %%) · guest #PF %llu · exc %llu · interrupts %llu · intercepts%s\n",
                    (unsigned long long)(dtot / 10000u), (unsigned long long)(dhv / 10000u),
                    (unsigned long long)(dtot ? dhv * 100u / dtot : 0), (unsigned long long)(dtot ? dhv * 1000u / dtot % 10u : 0),
                    (unsigned long long)(re.PageFaultCount - pe.PageFaultCount), (unsigned long long)(re.ExceptionCount - pe.ExceptionCount),
                    (unsigned long long)(re.InterruptCount - pe.InterruptCount), k ? c : " -");
            pr = rr; pi = ri; pe = re;
        }
    }
}
static inline void r0_report_tick(void)
{
    if (!g_rep_cyc) return;
    const uint64_t t = r0_tsc();
    if (t - g_rep_tsc > g_rep_cyc) { if (g_rep_tsc) r0_report(); g_rep_tsc = t; }
}
volatile int g_r0_in;                                    /* the JIT is inside (ring 0) — mmu.c / jit_engine.h read it */

extern char r0_pf_entry[], r0_mf_entry[], r0_xm_entry[];
extern uint64_t g_win_gs_cur;                            /* mmu.c — the window of the current mode (FS base here, §win-fs) */

/* ── the mirror ── */
/* ★§r0-qpc (12-30) — the page ntdll's QueryPerformanceCounter reads when Windows itself runs on Hyper-V (the reference TSC
 *   page — always, with WHPX on) is the hypervisor's own: mapping it into the VM succeeds, but the first read from inside never
 *   ends — the hypervisor takes the fault again and again, VP 1 never exits, and ending the program then took the whole PC down
 *   (bugcheck 133h).  Who read it: winpthreads' timed waits (Voodoo command queue full → pthread_cond_clockwait · Win98
 *   Test Drive 6); our own clock is on the TSC (§win-clock).  Inside, a page of zeroes stands there: sequence 0 = «not valid»
 *   → ntdll asks NtQueryPerformanceCounter, and that system call goes out like any other. */
static uint64_t hv_clock_page(void)
{
    static uint64_t pg = ~0ull;
    if (pg == ~0ull) {
        typedef LONG (WINAPI *qsi_fn)(ULONG, void *, ULONG, ULONG *);
        qsi_fn f = (qsi_fn)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation");
        void *va = NULL; ULONG n = 0;
        const LONG st = f ? f(0xC5 /* SystemHypervisorSharedPageInformation */, &va, sizeof va, &n) : -1;
        pg = st >= 0 ? (uint64_t)(uintptr_t)va & ~0xFFFull : 0;
        r0_log("[ring0] §r0-qpc: Hyper-V's clock page at %llx (status %lx)\n", (unsigned long long)pg, (unsigned long)st);
    }
    return pg;
}
static int mirror(uint64_t va)
{
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery((void *)(uintptr_t)va, &mbi, sizeof mbi)) return 0;
    if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS))) return 0;
    const uint64_t ck = hv_clock_page();
    if (ck && (va & ~0xFFFull) == ck) {                                /* §r0-qpc */
        static void *zero;
        if (!zero && !(zero = VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE))) return 0;
        return SUCCEEDED(q_WHvMapGpaRange(g_p, zero, ck + R0_GPA_OFF, 4096, WHvMapGpaRangeFlagRead));
    }
    UINT32 fl = WHvMapGpaRangeFlagRead | WHvMapGpaRangeFlagExecute;     /* ring-0 code runs from data pages too (JIT arena) */
    DWORD pr = mbi.Protect & 0xFF;
    if (pr == PAGE_READWRITE || pr == PAGE_EXECUTE_READWRITE || pr == PAGE_WRITECOPY || pr == PAGE_EXECUTE_WRITECOPY)
        fl |= WHvMapGpaRangeFlagWrite;
    if (pr == PAGE_WRITECOPY || pr == PAGE_EXECUTE_WRITECOPY)            /* copy-on-write image pages: make ours private first */
        for (uint64_t a = (uint64_t)(uintptr_t)mbi.BaseAddress; a < (uint64_t)(uintptr_t)mbi.BaseAddress + mbi.RegionSize; a += 4096) {
            DWORD old; VirtualProtect((void *)(uintptr_t)a, 4096, pr == PAGE_WRITECOPY ? PAGE_READWRITE : PAGE_EXECUTE_READWRITE, &old);
        }
    HRESULT hr = q_WHvMapGpaRange(g_p, mbi.BaseAddress, (uint64_t)(uintptr_t)mbi.BaseAddress + R0_GPA_OFF, mbi.RegionSize, (WHV_MAP_GPA_RANGE_FLAGS)fl);
    if (FAILED(hr)) { r0_log("[ring0] mirror %p +%llx prot %lx: hr=0x%08lx\n", mbi.BaseAddress, (unsigned long long)mbi.RegionSize, mbi.Protect, hr); return 0; }
    g_nmaps++; g_mapped_bytes += mbi.RegionSize;
    return 1;
}
/* ★§mirror-reprot (2026-11-27) — a page mirrored while read-only and made writable by the host since: ntdll makes its
 *   protected data (.mrdata) writable for a moment (process creation · loader work), and a write to it from inside — the
 *   «power off → back to the Manager» re-exec (CreateProcess on the vCPU thread, in the VM) — hit our read-only mapping
 *   («not mirrorable», the VM died).  WHPX does not follow PROTECTION changes (it does follow free · re-alloc).  That
 *   page is mapped again with the host's current rights. */
static int mirror_reprot(uint64_t va)
{
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery((void *)(uintptr_t)va, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) return 0;
    DWORD pr = mbi.Protect & 0xFF;
    if (!(pr == PAGE_READWRITE || pr == PAGE_EXECUTE_READWRITE || pr == PAGE_WRITECOPY || pr == PAGE_EXECUTE_WRITECOPY)) return 0;
    const uint64_t pg = va & ~0xFFFull;
    if (pr == PAGE_WRITECOPY || pr == PAGE_EXECUTE_WRITECOPY) {
        DWORD old; VirtualProtect((void *)(uintptr_t)pg, 4096, pr == PAGE_WRITECOPY ? PAGE_READWRITE : PAGE_EXECUTE_READWRITE, &old);
    }
    q_WHvUnmapGpaRange(g_p, pg + R0_GPA_OFF, 4096);
    HRESULT hr = q_WHvMapGpaRange(g_p, (void *)(uintptr_t)pg, pg + R0_GPA_OFF, 4096,
                                  (WHV_MAP_GPA_RANGE_FLAGS)(WHvMapGpaRangeFlagRead | WHvMapGpaRangeFlagWrite | WHvMapGpaRangeFlagExecute));
    if (FAILED(hr)) { r0_log("[ring0] re-protect %llx: hr=0x%08lx\n", (unsigned long long)pg, hr); return 0; }
    static unsigned said;
    if (said++ < 8) r0_log("[ring0] page %llx mirrored read-only, writable on the host now — mapped again (§mirror-reprot)\n", (unsigned long long)pg);
    return 1;
}
static int mirror_range(const void *p, size_t n)
{
    for (uint64_t a = (uint64_t)(uintptr_t)p; a < (uint64_t)(uintptr_t)p + n; ) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery((void *)(uintptr_t)a, &mbi, sizeof mbi) || !mirror(a)) return 0;
        a = (uint64_t)(uintptr_t)mbi.BaseAddress + mbi.RegionSize;
    }
    return 1;
}
static inline uint64_t r0_hva2gpa(uint64_t h) { return h + R0_GPA_OFF; }   /* GPA = HVA + 2^46 (§r0-share) */

/* ★§r0-hostcall (12-21) — Windows 11 26H2's WinHvPlatform.dll makes some calls as a hypercall straight from user mode
 *   (an execute-only page the hypervisor gives the root partition — at 0x10461000 on the 7745 PC: int3 bytes to anyone
 *   else).  JIT code inside the ring-0 VM that calls a WHv function (whpx.c — dirty bitmap · map · unmap · …) jumped
 *   there and VP 1 never came back (measured: the watchdog found it at that page, called from WinHvPlatform.dll).  Such a
 *   call goes out instead: r0_hostcall(fn, up to 6 integer arguments) leaves the VM by a port, the exit loop calls fn
 *   here on the host (same thread) and puts the result in RAX.  r0_win_inside() = this thread runs inside the VM now
 *   (CS = our ring-0 selector 08h · the host's user CS is 33h). */
int r0_win_inside(void) { uint16_t cs; __asm__ volatile("mov %%cs, %0" : "=r"(cs)); return cs == 0x08; }
uint64_t r0_hostcall(uint64_t fn, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6);
__asm__(
    ".globl r0_hostcall\n"
    "r0_hostcall:\n"
    "  mov %rcx, %rax\n"
    "  out %al, $0xF3\n"
    "  ret\n");
/* NT system call on this thread, with RSP on the VM's stack */
uint64_t r0w_nt_syscall(uint64_t nr, uint64_t a1_r10, uint64_t a2_rdx, uint64_t a3_r8, uint64_t a4_r9, uint64_t vm_rsp);
__asm__(
    ".globl r0w_nt_syscall\n"
    "r0w_nt_syscall:\n"
    "  push %rbx\n push %rbp\n push %rsi\n push %rdi\n push %r12\n push %r13\n push %r14\n push %r15\n"
    "  mov %rcx, %rax\n mov %rdx, %r10\n mov %r8, %rdx\n mov %r9, %r8\n"
    "  mov 0x68(%rsp), %r9\n"
    "  mov 0x70(%rsp), %r11\n"
    "  mov %rsp, %rbx\n mov %r11, %rsp\n"
    "  syscall\n"
    "  mov %rbx, %rsp\n"
    "  pop %r15\n pop %r14\n pop %r13\n pop %r12\n pop %rdi\n pop %rsi\n pop %rbp\n pop %rbx\n"
    "  ret\n");

/* ══ the window (host/ring0.c §ring0 창 — the same page-table work; GPA = HVA here) ══ */
static uint64_t g_r0w_base;
static uint64_t g_r0w_chunk = ~0ull;
#define R0W_BASE   g_r0w_base
#define R0W_STRIDE (32ull << 30)
#define R0W_NWIN   10u
#define R0W_PK_N   512u
#define R0W_POOL   (R0W_NWIN * (4u + 2048u) + R0W_PK_N + 8u)
static uint64_t *g_r0w_pdpt;
static uint64_t *g_r0w_pd[R0W_NWIN][4];
static uint64_t *g_r0w_pt[R0W_NWIN][2048];
static uint16_t  g_r0w_ptn[R0W_NWIN][2048];
static uint8_t   g_r0w_mir[R0W_NWIN];
static uint16_t  g_r0w_mlp[R0W_NWIN];
static uint64_t *g_r0w_zpt[R0W_NWIN];
static inline void r0w_zsync(unsigned k)
{
    uint64_t *z = g_r0w_zpt[k], *src = g_r0w_pt[k][0];
    for (unsigned i = g_r0w_mlp[k]; i < 512u; i++) z[i] = src ? src[i] : 0u;
}
static inline void r0w_pd_put(unsigned k, unsigned h, uint64_t v)
{
    g_r0w_pd[k][h >> 9][h & 511u] = v;
    if (g_r0w_mir[k]) { if (h) g_r0w_pd[g_r0w_mir[k]][h >> 9][h & 511u] = v; else r0w_zsync(k); }
}
static inline void r0w_zput(unsigned k, uint32_t lpg, uint64_t pte)
{
    if (g_r0w_mir[k] && lpg < 512u && lpg >= g_r0w_mlp[k]) g_r0w_zpt[k][lpg] = pte;
}
static uint8_t  *g_r0w_pool; static unsigned g_r0w_pool_used;
static uint64_t *g_r0w_free;
static volatile int g_r0_tlb_stale;
uint64_t g_r0w_maps, g_r0w_unmaps, g_r0w_flushes;
uint64_t r0_win_base(unsigned k) { return R0W_BASE + (uint64_t)k * R0W_STRIDE; }
static uint64_t *r0w_alloc(void)
{
    if (g_r0w_free) { uint64_t *p = g_r0w_free; g_r0w_free = (uint64_t *)(uintptr_t)p[0]; p[0] = 0; return p; }
    if (g_r0w_pool_used >= R0W_POOL) return NULL;
    return (uint64_t *)(g_r0w_pool + (size_t)(g_r0w_pool_used++) * 4096u);
}
/* an empty 1 TB chunk, reserved so the process never allocates there: its lower half = gate-failure space (not present),
 * its upper half = the windows.  Top-down from chunk 100, as ring0.c. */
static int r0w_reserve(void)
{
    for (uint64_t c = 100u; c >= 2u; c--) {
        void *p = VirtualAlloc((void *)(uintptr_t)(c << R0_CHUNK_SHIFT), 1ull << R0_CHUNK_SHIFT, MEM_RESERVE, PAGE_NOACCESS);
        if (!p) continue;
        if ((uint64_t)(uintptr_t)p != (c << R0_CHUNK_SHIFT)) { VirtualFree(p, 0, MEM_RELEASE); continue; }
        g_r0w_chunk = c;
        g_r0w_base = (c << R0_CHUNK_SHIFT) + (1ull << 39);
        return 0;
    }
    return -1;
}
static int r0w_setup(void)
{
    if (r0w_reserve()) { r0_log("[ring0] no empty 1 TB chunk for the windows\n"); return -1; }
    g_r0w_pool = (uint8_t *)VirtualAlloc(NULL, (size_t)R0W_POOL * 4096u, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!g_r0w_pool || !mirror_range(g_r0w_pool, (size_t)R0W_POOL * 4096u)) return -1;   /* the page walker reads these by GPA */
    g_r0w_pdpt = r0w_alloc();
    for (unsigned k = 0; k < R0W_NWIN; k++)
        for (unsigned g = 0; g < 4u; g++) {
            g_r0w_pd[k][g] = r0w_alloc();
            const uint64_t va = r0_win_base(k) + ((uint64_t)g << 30);
            g_r0w_pdpt[(va >> 30) & 511u] = r0_hva2gpa((uint64_t)(uintptr_t)g_r0w_pd[k][g]) | 0x03u;
        }
    g_pml4[(g_r0w_chunk << 1) & 511u] = 0;                                             /* lower half: faults (gate failures) */
    g_pml4[(R0W_BASE >> 39) & 511u] = r0_hva2gpa((uint64_t)(uintptr_t)g_r0w_pdpt) | 0x03u;
    return 0;
}
static inline void r0w_invlpg(uint64_t va)
{
    if (g_r0_in) __asm__ volatile("invlpg (%0)" : : "r"(va) : "memory"); else g_r0_tlb_stale = 1;
}
static inline void r0w_invlpg_k(unsigned k, uint32_t lpg)
{
    r0w_invlpg(r0_win_base(k) + ((uint64_t)lpg << 12));
    if (g_r0w_mir[k] && (lpg >= 512u || lpg >= g_r0w_mlp[k])) r0w_invlpg(r0_win_base(g_r0w_mir[k]) + ((uint64_t)lpg << 12));
}
int r0_win_map(unsigned k, uint32_t lpg, const void *hostpg, int writable)
{
    const uint64_t gpa = r0_hva2gpa((uint64_t)(uintptr_t)hostpg);
    const unsigned pi = lpg & 511u;
    if (k >= R0W_NWIN) return -1;
    uint64_t *pt = g_r0w_pt[k][lpg >> 9];
    if (!pt) {
        pt = r0w_alloc();
        if (!pt) return -1;
        g_r0w_pt[k][lpg >> 9] = pt;
        r0w_pd_put(k, lpg >> 9, r0_hva2gpa((uint64_t)(uintptr_t)pt) | 0x03u);
    }
    const uint64_t old = pt[pi], pte = (gpa & ~0xFFFull) | 0x01u | (writable ? 0x02u : 0u);
    pt[pi] = pte;
    r0w_zput(k, lpg, pte);
    if (!old) g_r0w_ptn[k][lpg >> 9]++;
    if (old) r0w_invlpg_k(k, lpg);
    g_r0w_maps++;
    return 0;
}
void r0_win_unmap(unsigned k, uint32_t lpg)
{
    uint64_t *pt = k < R0W_NWIN ? g_r0w_pt[k][lpg >> 9] : NULL;
    if (!pt || !pt[lpg & 511u]) return;
    pt[lpg & 511u] = 0;
    r0w_zput(k, lpg, 0);
    g_r0w_ptn[k][lpg >> 9]--;
    r0w_invlpg_k(k, lpg);
    g_r0w_unmaps++;
}
void *r0_win_pt_detach(unsigned k, unsigned h, unsigned *n)
{
    uint64_t *pt = k < R0W_NWIN && h < 2048u ? g_r0w_pt[k][h] : NULL;
    *n = 0;
    if (!pt) return NULL;
    *n = g_r0w_ptn[k][h];
    g_r0w_pt[k][h] = NULL; g_r0w_ptn[k][h] = 0;
    r0w_pd_put(k, h, 0);
    return pt;
}
int r0_win_pt_attach(unsigned k, unsigned h, void *ptv, unsigned n)
{
    uint64_t *pt = (uint64_t *)ptv;
    if (k >= R0W_NWIN || h >= 2048u || g_r0w_pt[k][h] || !pt) return -1;
    g_r0w_pt[k][h] = pt; g_r0w_ptn[k][h] = (uint16_t)n;
    r0w_pd_put(k, h, r0_hva2gpa((uint64_t)(uintptr_t)pt) | 0x03u);
    return 0;
}
void r0_win_tlbflush(void)
{
    g_r0w_flushes++;
    if (g_r0_in) { uint64_t c3; __asm__ volatile("mov %%cr3, %0\n\tmov %0, %%cr3" : "=r"(c3) : : "memory"); }
    else g_r0_tlb_stale = 1;
}
int r0_win_mirror(unsigned src, unsigned dst, unsigned mlp)
{
    if (src >= R0W_NWIN || dst >= R0W_NWIN || src == dst || dst == 0u || mlp > 512u || g_r0w_mir[src]) return -1;
    for (unsigned h = 0; h < 2048u; h++) if (g_r0w_pt[dst][h]) return -1;
    if (!(g_r0w_zpt[src] = r0w_alloc())) return -1;
    g_r0w_mir[src] = (uint8_t)dst; g_r0w_mlp[src] = (uint16_t)mlp;
    for (unsigned h = 1; h < 2048u; h++) g_r0w_pd[dst][h >> 9][h & 511u] = g_r0w_pd[src][h >> 9][h & 511u];
    r0w_zsync(src);
    g_r0w_pd[dst][0][0] = r0_hva2gpa((uint64_t)(uintptr_t)g_r0w_zpt[src]) | 0x03u;
    r0_win_tlbflush();
    return 0;
}
unsigned r0_win_ptn(unsigned k, unsigned h) { return (k < R0W_NWIN && h < 2048u && g_r0w_pt[k][h]) ? g_r0w_ptn[k][h] : 0u; }
int r0_pt_put(void *ptv, unsigned idx, const void *hostpg, int writable)
{
    uint64_t *pt = (uint64_t *)ptv;
    if (idx >= 512u) return -1;
    pt[idx] = (r0_hva2gpa((uint64_t)(uintptr_t)hostpg) & ~0xFFFull) | 0x01u | (writable ? 0x02u : 0u);
    return 0;
}
void r0_pt_zero(void *pt, unsigned idx) { if (idx < 512u) ((uint64_t *)pt)[idx] = 0; }
void r0_win_pt_free(void *ptv)
{
    uint64_t *pt = (uint64_t *)ptv;
    if (!pt) return;
    memset(pt, 0, 4096u);
    pt[0] = (uint64_t)(uintptr_t)g_r0w_free; g_r0w_free = pt;
}
void r0_win_clear(unsigned k)
{
    unsigned n = 0;
    for (unsigned i = 0; i < 2048u; i++)
        if (g_r0w_ptn[k][i]) { memset(g_r0w_pt[k][i], 0, 4096u); g_r0w_ptn[k][i] = 0; n++; }
    if (g_r0w_mir[k]) r0w_zsync(k);
    if (n) r0_win_tlbflush();
}

/* ══ in-VM #PF · #MF · #XM (ring0.c's, Microsoft ABI) — the frame layout is ring0.c's r0_frame_t (mmu.c / jit.c read it) ══ */
typedef struct { uint64_t r15, r14, r13, r12, rbp, rbx, r11, r10, r9, r8, rdi, rsi, rdx, rcx, rax, err, rip, cs, rflags, rsp, ss; } r0_frame_t;
int (*g_r0_pf_hook)(void *f, uint64_t cr2);
int (*g_r0_fpe_hook)(void *f, void *fx);
uint64_t g_r0_pf_n, g_r0_pf_out, g_r0_fpe_n;
int r0_pf_c(r0_frame_t *f);
int r0_pf_c(r0_frame_t *f)
{
    uint64_t cr2; __asm__ volatile("mov %%cr2, %0" : "=r"(cr2));
    g_r0_pf_n++;
    if (g_r0_pf_hook && cr2 >= R0W_BASE - (16ull << 30) && cr2 < R0W_BASE + R0W_NWIN * R0W_STRIDE)
        if (g_r0_pf_hook((void *)f, cr2) == 0) return 0;
    g_r0_pf_out++;
    return 1;
}
#define R0_SAVE15 "push %rax\n\tpush %rcx\n\tpush %rdx\n\tpush %rsi\n\tpush %rdi\n\tpush %r8\n\tpush %r9\n\tpush %r10\n\tpush %r11\n\t" \
                  "push %rbx\n\tpush %rbp\n\tpush %r12\n\tpush %r13\n\tpush %r14\n\tpush %r15\n\t"
#define R0_REST14 "pop %r15\n\tpop %r14\n\tpop %r13\n\tpop %r12\n\tpop %rbp\n\tpop %rbx\n\tpop %r11\n\tpop %r10\n\tpop %r9\n\tpop %r8\n\t" \
                  "pop %rdi\n\tpop %rsi\n\tpop %rdx\n\tpop %rcx\n\t"
__asm__(
    ".text\n\t.globl r0_pf_entry\n"
    "r0_pf_entry:\n\t"
    R0_SAVE15
    "mov %rsp, %rbx\n\t"
    "and $-16, %rsp\n\tsub $32, %rsp\n\t"                   /* Microsoft ABI: aligned + shadow space */
    "mov %rbx, %rcx\n\tcall r0_pf_c\n\t"
    "mov %eax, %r12d\n\t"
    "mov %rbx, %rsp\n\t"
    "test %r12d, %r12d\n\tjnz 1f\n\t"
    R0_REST14 "pop %rax\n\t"
    "add $8, %rsp\n\tiretq\n"
    "1:\n\t"
    R0_REST14                                               /* [rsp] = rax · then the CPU frame — the old stub's shape */
    "mov $14, %eax\n\tout %al, $0xF2\n\thlt\n");
static uint8_t g_r0_mf_xs[4096] __attribute__((aligned(64), used));
int r0_fpe_c(r0_frame_t *f);
int r0_fpe_c(r0_frame_t *f)
{
    g_r0_fpe_n++;
    return (g_r0_fpe_hook && g_r0_fpe_hook((void *)f, (void *)g_r0_mf_xs) == 0) ? 0 : 1;
}
#define R0_FPE_ENTRY(name, vec) \
    ".text\n\t.globl " name "\n" name ":\n\t" \
    "push $0\n\t" R0_SAVE15 \
    "mov %rsp, %rbx\n\t" \
    "and $-16, %rsp\n\tsub $32, %rsp\n\t" \
    "mov $-1, %eax\n\tmov $-1, %edx\n\txsave64 g_r0_mf_xs(%rip)\n\t" \
    "mov %rbx, %rcx\n\tcall r0_fpe_c\n\t" \
    "mov %eax, %r12d\n\t" \
    "mov $-1, %eax\n\tmov $-1, %edx\n\txrstor64 g_r0_mf_xs(%rip)\n\t" \
    "mov %rbx, %rsp\n\t" \
    "test %r12d, %r12d\n\tjnz 1f\n\t" \
    R0_REST14 "pop %rax\n\t" \
    "add $8, %rsp\n\tiretq\n" \
    "1:\n\t" \
    R0_REST14 "pop %rax\n\t" \
    "add $8, %rsp\n\tpush %rax\n\t" \
    "mov $" #vec ", %eax\n\tout %al, $0xF2\n\thlt\n"
__asm__(R0_FPE_ENTRY("r0_mf_entry", 16));
__asm__(R0_FPE_ENTRY("r0_xm_entry", 19));

/* §r0-memx-log — a run that makes no exit for 3 s is cancelled once in a while and where it is is logged (12-21 · 26H2) */
static volatile LONG g_wd_req;
static DWORD WINAPI r0_watchdog(LPVOID u)
{
    (void)u; uint64_t last = 0; unsigned still = 0, n = 0;
    for (;;) {
        Sleep(1000);
        const uint64_t e = g_nexits;
        if (g_r0_in && e == last) { if (++still >= 3 && n < 6) { n++; still = 0; g_wd_req = 1; q_WHvCancelRunVirtualProcessor(g_p, g_vp, 0); } }
        else still = 0;
        last = e;
    }
    return 0;
}
/* ══ building the VM ══ */
static int build(void)
{
    g_code = (uint8_t *)VirtualAlloc(NULL, 8192, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    g_stack = (uint8_t *)VirtualAlloc(NULL, R0_STACK, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    /* PML4 · 256 PDPTs (global 1 GB pages, GPA = VA) · GDT · IDT (2 pages: 256 gates) · TSS · IST1 (16 pages) · IST2 (16) · FXSAVE */
    g_ptpool = (uint8_t *)VirtualAlloc(NULL, (1 + 256 + 1 + 2 + 1 + 16 + 16 + 1) * 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!g_code || !g_stack || !g_ptpool) return 0;
    uint8_t *q = g_code;
    g_entry = (uint64_t)(uintptr_t)q;                         /* rax = fn · rcx = arg · r12 = FXSAVE image (MS ABI keeps r12) */
    *q++ = 0x41; *q++ = 0x0F; *q++ = 0xAE; *q++ = 0x0C; *q++ = 0x24;   /* fxrstor [r12] */
    *q++ = 0x4D; *q++ = 0x85; *q++ = 0xED; *q++ = 0x74; *q++ = 0x06;   /* test r13, r13 · jz +6 — r13 = the windows changed outside */
    *q++ = 0x0F; *q++ = 0x20; *q++ = 0xDA; *q++ = 0x0F; *q++ = 0x22; *q++ = 0xDA;   /* mov rdx, cr3 · mov cr3, rdx (TLB flush) */
    *q++ = 0x48; *q++ = 0x83; *q++ = 0xEC; *q++ = 0x20;       /* sub rsp, 0x20 */
    *q++ = 0xFF; *q++ = 0xD0;                                 /* call rax */
    *q++ = 0x48; *q++ = 0x83; *q++ = 0xC4; *q++ = 0x20;       /* add rsp, 0x20 */
    *q++ = 0x41; *q++ = 0x0F; *q++ = 0xAE; *q++ = 0x04; *q++ = 0x24;   /* fxsave [r12] */
    *q++ = 0xE6; *q++ = R0_PORT_RETURN;                       /* out 0xF1, al */
    *q++ = 0xF4;
    q = g_code + 64;
    g_lstar = (uint64_t)(uintptr_t)q;
    *q++ = 0xE6; *q++ = R0_PORT_SYSCALL; *q++ = 0xF4;
    g_idt_stub0 = (uint64_t)(uintptr_t)(g_code + 128);
    for (unsigned v = 0; v < 256; v++) {
        uint8_t *s = g_code + 128 + v * 16;
        s[0] = 0x50; s[1] = 0xB8; s[2] = (uint8_t)v; s[3] = s[4] = s[5] = 0; s[6] = 0xE6; s[7] = R0_PORT_EXC; s[8] = 0xF4;
    }
    g_pml4 = (uint64_t *)g_ptpool;
    for (unsigned i = 0; i < 256; i++) {
        uint64_t *pdpt = (uint64_t *)(g_ptpool + (1 + i) * 4096);
        for (unsigned j = 0; j < 512; j++) pdpt[j] = r0_hva2gpa(((uint64_t)i << 39) | ((uint64_t)j << 30)) | 0x183;   /* P · RW · PS · G */
        g_pml4[i] = r0_hva2gpa((uint64_t)(uintptr_t)pdpt) | 0x03;
    }
    uint64_t *gdt = (uint64_t *)(g_ptpool + 257 * 4096), *idt = (uint64_t *)(g_ptpool + 258 * 4096);
    uint8_t *tss = g_ptpool + 260 * 4096, *ist1 = g_ptpool + 261 * 4096, *ist2 = g_ptpool + 277 * 4096;
    g_fx = g_ptpool + 293 * 4096;
    gdt[1] = 0x00209A0000000000ull;
    gdt[2] = 0x0000920000000000ull;
    uint64_t tb = (uint64_t)(uintptr_t)tss;
    gdt[3] = 0x67 | ((tb & 0xFFFFFF) << 16) | (0x8Bull << 40) | (((tb >> 24) & 0xFF) << 56);
    gdt[4] = tb >> 32;
    uint64_t i1 = ((uint64_t)(uintptr_t)ist1 + 16 * 4096) & ~15ull, i2 = ((uint64_t)(uintptr_t)ist2 + 16 * 4096) & ~15ull;
    memcpy(tss + 0x24, &i1, 8); memcpy(tss + 0x2C, &i2, 8);
    for (unsigned v = 0; v < 256; v++) {
        const int fp = (v == 16u || v == 19u);
        const uint64_t off = (v == 14u) ? (uint64_t)(uintptr_t)r0_pf_entry
                           : fp ? (uint64_t)(uintptr_t)(v == 16u ? r0_mf_entry : r0_xm_entry) : g_idt_stub0 + v * 16u;
        idt[v * 2] = (off & 0xFFFF) | (0x08ull << 16) | ((fp ? 2ull : 1ull) << 32) | (0x8Eull << 40) | (((off >> 16) & 0xFFFF) << 48);
        idt[v * 2 + 1] = off >> 32;
    }
    g_gdt = (uint64_t)(uintptr_t)gdt; g_idt = (uint64_t)(uintptr_t)idt; g_tss = tb;
    return mirror_range(g_code, 8192) && mirror_range(g_stack, R0_STACK) && mirror_range(g_ptpool, 294 * 4096);
}
static WHV_X64_SEGMENT_REGISTER seg(uint16_t sel, uint64_t base, uint32_t limit, uint16_t attr)
{ WHV_X64_SEGMENT_REGISTER s; memset(&s, 0, sizeof s); s.Selector = sel; s.Base = base; s.Limit = limit; s.Attributes = attr; return s; }

/* the state that never changes (once) · the per-call part (set_call) */
static int set_fixed(void)
{
    WHV_REGISTER_NAME n[24]; WHV_REGISTER_VALUE v[24]; unsigned c = 0;
    memset(v, 0, sizeof v);
#define R(name, field, val) do { n[c] = name; v[c].field = val; c++; } while (0)
    R(WHvX64RegisterCs, Segment, seg(0x08, 0, 0xFFFFFFFF, 0xA09B));
    R(WHvX64RegisterSs, Segment, seg(0x10, 0, 0xFFFFFFFF, 0xC093));
    R(WHvX64RegisterDs, Segment, seg(0x10, 0, 0xFFFFFFFF, 0xC093));
    R(WHvX64RegisterEs, Segment, seg(0x10, 0, 0xFFFFFFFF, 0xC093));
    R(WHvX64RegisterTr, Segment, seg(0x18, g_tss, 0x67, 0x8B));
    R(WHvX64RegisterLdtr, Segment, seg(0, 0, 0, 0x82));
    n[c] = WHvX64RegisterGdtr; v[c].Table.Base = g_gdt; v[c].Table.Limit = 0x27; c++;
    n[c] = WHvX64RegisterIdtr; v[c].Table.Base = g_idt; v[c].Table.Limit = 256 * 16 - 1; c++;
    R(WHvX64RegisterCr3, Reg64, r0_hva2gpa((uint64_t)(uintptr_t)g_pml4));
    R(WHvX64RegisterCr4, Reg64, 0x20 | 0x80 | 0x200 | 0x400 | 0x10000 | 0x40000);   /* PAE · PGE · OSFXSR · OSXMMEXCPT · FSGSBASE · OSXSAVE */
    R(WHvX64RegisterCr0, Reg64, 0x80050033ull);
    R(WHvX64RegisterEfer, Reg64, 0xD01);                                             /* SCE · LME · LMA · NXE */
    R(WHvX64RegisterLstar, Reg64, g_lstar);
    R(WHvX64RegisterStar, Reg64, (0x08ull << 32));
    R(WHvX64RegisterSfmask, Reg64, 0x700);                                           /* TF · IF · DF */
    { uint32_t lo, hi; __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0)); R(WHvX64RegisterXCr0, Reg64, ((uint64_t)hi << 32) | lo); }
#undef R
    HRESULT hr = q_WHvSetVirtualProcessorRegisters(g_p, g_vp, n, c, v);
    if (FAILED(hr)) { r0_log("[ring0] fixed registers: hr=0x%08lx\n", hr); return 0; }
    return 1;
}
static int set_call(uint64_t fn, uint64_t arg)
{
    WHV_REGISTER_NAME n[12]; WHV_REGISTER_VALUE v[12]; unsigned c = 0;
    memset(v, 0, sizeof v);
#define R(name, field, val) do { n[c] = name; v[c].field = val; c++; } while (0)
    R(WHvX64RegisterRip, Reg64, g_entry);
    R(WHvX64RegisterRflags, Reg64, 0x2);
    R(WHvX64RegisterRsp, Reg64, ((uint64_t)(uintptr_t)g_stack + R0_STACK - 64) & ~15ull);
    R(WHvX64RegisterRax, Reg64, fn);
    R(WHvX64RegisterRcx, Reg64, arg);
    R(WHvX64RegisterR12, Reg64, (uint64_t)(uintptr_t)g_fx);
    R(WHvX64RegisterR13, Reg64, (uint64_t)g_r0_tlb_stale);
    R(WHvX64RegisterTsc, Reg64, __builtin_ia32_rdtsc());                             /* the VP's TSC = the host's (§win-clock) */
    R(WHvX64RegisterFs, Segment, seg(0x10, g_win_gs_cur, 0xFFFFFFFF, 0xC093));       /* the window (§win-fs) */
    R(WHvX64RegisterGs, Segment, seg(0x10, (uint64_t)(uintptr_t)NtCurrentTeb(), 0xFFFFFFFF, 0xC093));   /* TEB */
#undef R
    HRESULT hr = q_WHvSetVirtualProcessorRegisters(g_p, g_vp, n, c, v);
    if (FAILED(hr)) { r0_log("[ring0] call registers: hr=0x%08lx\n", hr); return 0; }
    return 1;
}

int ring0_init(void)
{
    if (g_r0_ok) return 0;
    if (!r0_load()) { r0_log("[ring0] WinHvPlatform.dll not loadable (Windows Hypervisor Platform off?)\n"); return -1; }
    WHV_CAPABILITY cap; UINT32 got = 0; memset(&cap, 0, sizeof cap);
    if (FAILED(q_WHvGetCapability(WHvCapabilityCodeHypervisorPresent, &cap, sizeof cap, &got)) || !cap.HypervisorPresent) {
        r0_log("[ring0] no hypervisor\n"); return -1; }
    HRESULT hr;
    {   /* §r0-share — the guest's partition when it is up (one mapped partition per process): our VP is its VP 1 */
        extern BOOLEAN g_vm_soft;
        extern WHV_PARTITION_HANDLE whpx_r0_partition(UINT32 *vp);
        WHV_PARTITION_HANDLE gp = g_vm_soft ? NULL : whpx_r0_partition(&g_vp);
        if (gp) { g_p = gp; g_shared = TRUE; }
    }
    if (!g_shared) {
        g_vp = 0;
        if (FAILED(hr = q_WHvCreatePartition(&g_p))) { r0_log("[ring0] create partition: 0x%08lx\n", hr); return -1; }
        UINT32 one = 1;
        q_WHvSetPartitionProperty(g_p, WHvPartitionPropertyCodeProcessorCount, &one, sizeof one);
        if (FAILED(hr = q_WHvSetupPartition(g_p))) { r0_log("[ring0] setup: 0x%08lx\n", hr); return -1; }
    }
    if (FAILED(hr = q_WHvCreateVirtualProcessor(g_p, g_vp, 0))) { r0_log("[ring0] create vp %u: 0x%08lx\n", g_vp, hr); return -1; }
    if (g_shared) {   /* §whpx-split — with the hypervisor's xAPIC on, a VP other than 0 is born «wait for INIT/SIPI» (StartupSuspend):
                       *   its Run never came back and the JIT hung at the first call (12-15).  Clear it — VP 1 runs from the start. */
        /* ★§r0-sipi-26h2 (12-21) — Windows 11 26H2 (10.0.26300): VP 1 never came back from its first Run with no local APIC
         *   emulation at all (a DOS machine · JIT_STATS showed no exit) — so clear the state whatever the read says, and log
         *   what the read said (it did not log «→ 0» there: the read failed or said 0). */
        WHV_REGISTER_NAME an = WHvRegisterInternalActivityState; WHV_REGISTER_VALUE av; memset(&av, 0, sizeof av);
        const HRESULT hg = q_WHvGetVirtualProcessorRegisters(g_p, g_vp, &an, 1, &av);
        {
            const uint64_t was = av.Reg64; memset(&av, 0, sizeof av);
            hr = q_WHvSetVirtualProcessorRegisters(g_p, g_vp, &an, 1, &av);
            r0_log("[ring0] VP %u activity state %llx (read hr %lx) → 0 (%s)\n", g_vp, (unsigned long long)was, (unsigned long)hg,
                   SUCCEEDED(hr) ? "running" : "★refused");
            /* …and its APIC hardware-disabled: to the hypervisor's xAPIC, VP 1 is a CPU — SeaBIOS's «all but self» INIT·SIPI
             *   (AP wake-up, in an HV stretch of HYBRID) reset it to real mode and the next call #GP'd at its first byte (12-15). */
            WHV_REGISTER_NAME bn = WHvX64RegisterApicBase; WHV_REGISTER_VALUE bv; memset(&bv, 0, sizeof bv);
            bv.Reg64 = 0xFEE00000ull;                           /* EN (bit 11) clear · BSP clear */
            hr = q_WHvSetVirtualProcessorRegisters(g_p, g_vp, &bn, 1, &bv);
            r0_log("[ring0] VP %u APIC hardware-disabled (%s)\n", g_vp, SUCCEEDED(hr) ? "ok" : "★refused");
        }
    }
    if (!build() || r0w_setup() || !set_fixed()) { r0_log("[ring0] building the VM failed\n"); return -1; }
    g_r0_ok = 1;
    if (getenv("R0_WD")) { g_r0_diag = 1; CreateThread(NULL, 0, r0_watchdog, NULL, 0, NULL); }   /* §r0-memx-log diagnosis */
    if ((g_rep_s = jit_stats_ring0_period_s())) {           /* TSC rate by QPC (20 ms) — the period only */
        LARGE_INTEGER f, a, b; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&a);
        const uint64_t t0 = r0_tsc(); do QueryPerformanceCounter(&b); while ((b.QuadPart - a.QuadPart) * 50 < f.QuadPart);
        const uint64_t hz = (r0_tsc() - t0) * (uint64_t)f.QuadPart / (uint64_t)(b.QuadPart - a.QuadPart);
        g_rep_cyc = g_rep_s * hz;
        r0_log("[ring0] JIT_STATS=ring0 every %llu s (TSC %llu MHz)\n", (unsigned long long)g_rep_s, (unsigned long long)(hz / 1000000u));
    }
    r0_log("[ring0] VM up (WHPX · %s) — GPA = HVA + 2^46 mirror · windows at %llx (chunk %llu) · stack %p\n",
           g_shared ? "VP 1 of the guest's partition (§r0-share)" : "a partition of its own",
           (unsigned long long)R0W_BASE, (unsigned long long)g_r0w_chunk, (void *)g_stack);
    return 0;
}

/* on by default (JIT_RING0=0 off).  ★§r0-one-partition (11-27): WHPX lets ONE partition per process map memory (measured:
 * a second partition's WHvMapGpaRange fails 0x8007054f until the first is deleted — Linux KVM has no such limit, so there
 * the runtime VM and the guest VM stand side by side).  §r0-share: with a guest partition up, the runtime VM is its VP 1
 * (host/win/whpx.c reserves it).  Only a guest partition WITHOUT that slot keeps the JIT outside (aac46bf5's rule). */
int ring0_enabled(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("JIT_RING0");
        extern BOOLEAN g_vm_soft;
        extern WHV_PARTITION_HANDLE whpx_r0_partition(UINT32 *vp);
        on = (e && e[0] == '0') ? 0 : 1;
        UINT32 vp_;
        if (on && !g_vm_soft && !whpx_r0_partition(&vp_)) {
            r0_log("[ring0] the guest's WHPX partition has no slot for the runtime VM — one mapped partition per process on "
                   "Windows: the JIT runs outside the ring-0 VM in this run\n");
            on = 0;
        }
        if (on && ring0_init()) { r0_log("[ring0] ★★could not stand the VM up — the JIT runs outside (no windows)\n"); on = 0; }
        if (on) r0_log("[ring0] the JIT runs inside the ring-0 VM (WHPX · JIT_RING0=0 turns it off)\n");
    }
    return on;
}

static void die(const char *why, const WHV_RUN_VP_EXIT_CONTEXT *x)
{
    r0_log("[ring0] ★★%s — exit 0x%x rip %llx\n", why, x ? x->ExitReason : 0, x ? (unsigned long long)x->VpContext.Rip : 0ull);
    abort();
}

/* fn(arg) inside; the VM's system calls are made by this thread meanwhile.  The FXSAVE image goes in and comes back. */
uint64_t ring0_call(uint64_t (*fn)(uint64_t), uint64_t arg)
{
    if (!g_r0_ok) abort();
    g_ncall++;
    if (g_ncall <= 6 || g_ncall == 1000 || g_ncall == 100000) r0_rawlog("[ring0] §call %llu fn %p arg %llx\n", (unsigned long long)g_ncall, (void *)fn, (unsigned long long)arg);
    const uint64_t tc0 = r0_tsc();
    __asm__ volatile("fxsave64 %0" : "=m"(*(uint8_t (*)[512])g_fx));
    if (!set_call((uint64_t)(uintptr_t)fn, arg)) die("entry", NULL);
    g_r0_in = 1; g_r0_tlb_stale = 0;
    for (;;) {
        WHV_RUN_VP_EXIT_CONTEXT x;
        const uint64_t tr0 = r0_tsc();
        HRESULT hr = q_WHvRunVirtualProcessor(g_p, g_vp, &x, sizeof x);
        g_cyc_in += r0_tsc() - tr0;
        g_nexits++;
        if ((g_nexits & (g_nexits - 1)) == 0 && g_nexits >= 64)   /* §r0-memx-log — 64 · 128 · 256 … */
            r0_rawlog("[ring0] §exits %llu · reason %#x rip %llx · mem %llu sys %llu mwaitx %llu · host calls %llu · last sys nr %llx → %llx from %llx\n", (unsigned long long)g_nexits, (unsigned)x.ExitReason,
                      (unsigned long long)x.VpContext.Rip, (unsigned long long)g_nmemx, (unsigned long long)g_nsys, (unsigned long long)g_nmwaitx, (unsigned long long)g_nhostcall, (unsigned long long)g_last_nr, (unsigned long long)g_last_res, (unsigned long long)g_last_rip);
        if (FAILED(hr)) { r0_log("[ring0] run: hr=0x%08lx\n", hr); die("WHvRunVirtualProcessor", NULL); }
        if (x.ExitReason == WHvRunVpExitReasonMemoryAccess) {
            const uint64_t hva_ = x.MemoryAccess.Gpa - R0_GPA_OFF;        /* GPA = HVA + 2^46 */
            {   /* §r0-memx-log — the first mirror exits, and one that repeats at the same GPA (12-21: VP 1 never came back on 26H2) */
                static unsigned nlog; static uint64_t last_gpa, nsame;
                const uint64_t pg = x.MemoryAccess.Gpa & ~0xFFFull;
                nsame = (pg == last_gpa) ? nsame + 1 : 0; last_gpa = pg;
                if (nlog < 12 || nsame == 1000 || nsame == 1000000) {
                    nlog++;
                    r0_rawlog("[ring0] §memx %u gpa %llx rip %llx · %s · unmapped %u · same ×%llu\n", nlog, (unsigned long long)x.MemoryAccess.Gpa,
                           (unsigned long long)x.VpContext.Rip, x.MemoryAccess.AccessInfo.AccessType == WHvMemoryAccessWrite ? "write"
                           : x.MemoryAccess.AccessInfo.AccessType == WHvMemoryAccessExecute ? "execute" : "read",
                           x.MemoryAccess.AccessInfo.GpaUnmapped, (unsigned long long)nsame);
                }
            }
            if (x.MemoryAccess.AccessInfo.GpaUnmapped && x.MemoryAccess.Gpa >= R0_GPA_OFF && mirror(hva_)) { g_nmemx++; continue; }
            if (!x.MemoryAccess.AccessInfo.GpaUnmapped && x.MemoryAccess.AccessInfo.AccessType == WHvMemoryAccessWrite &&
                x.MemoryAccess.Gpa >= R0_GPA_OFF && mirror_reprot(hva_)) { g_nmemx++; continue; }   /* §mirror-reprot */
            r0_log("[ring0] ★★memory access gpa=%llx (gva %llx · %s · unmapped %u) — not mirrorable\n", (unsigned long long)x.MemoryAccess.Gpa,
                   (unsigned long long)x.MemoryAccess.Gva, x.MemoryAccess.AccessInfo.AccessType == WHvMemoryAccessWrite ? "write"
                   : x.MemoryAccess.AccessInfo.AccessType == WHvMemoryAccessExecute ? "execute" : "read", x.MemoryAccess.AccessInfo.GpaUnmapped);
            {   MEMORY_BASIC_INFORMATION mbi; memset(&mbi, 0, sizeof mbi);
                VirtualQuery((void *)(uintptr_t)hva_, &mbi, sizeof mbi);
                r0_log("[ring0]   host view: base %p alloc %p size %llx state %lx protect %lx type %lx\n", mbi.BaseAddress, mbi.AllocationBase,
                       (unsigned long long)mbi.RegionSize, mbi.State, mbi.Protect, mbi.Type);
                WHV_REGISTER_NAME rn[] = { WHvX64RegisterRax, WHvX64RegisterRbx, WHvX64RegisterRcx, WHvX64RegisterRdx, WHvX64RegisterRsi,
                                           WHvX64RegisterRdi, WHvX64RegisterRbp, WHvX64RegisterRsp, WHvX64RegisterR8, WHvX64RegisterR9,
                                           WHvX64RegisterR10, WHvX64RegisterR11, WHvX64RegisterR12, WHvX64RegisterR13, WHvX64RegisterR14,
                                           WHvX64RegisterR15, WHvX64RegisterFs, WHvX64RegisterGs };
                WHV_REGISTER_VALUE rv[18]; memset(rv, 0, sizeof rv);
                q_WHvGetVirtualProcessorRegisters(g_p, g_vp, rn, 18, rv);
                r0_log("[ring0]   rax=%llx rbx=%llx rcx=%llx rdx=%llx rsi=%llx rdi=%llx rbp=%llx rsp=%llx r8=%llx r9=%llx r10=%llx r11=%llx "
                       "r12=%llx r13=%llx r14=%llx r15=%llx · FS %llx GS %llx\n",
                       rv[0].Reg64, rv[1].Reg64, rv[2].Reg64, rv[3].Reg64, rv[4].Reg64, rv[5].Reg64, rv[6].Reg64, rv[7].Reg64, rv[8].Reg64,
                       rv[9].Reg64, rv[10].Reg64, rv[11].Reg64, rv[12].Reg64, rv[13].Reg64, rv[14].Reg64, rv[15].Reg64,
                       (unsigned long long)rv[16].Segment.Base, (unsigned long long)rv[17].Segment.Base);
                const uint8_t *ip = (const uint8_t *)(uintptr_t)x.VpContext.Rip;
                r0_log("[ring0]   bytes at rip: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x · insn len %u\n", ip[0], ip[1], ip[2], ip[3],
                       ip[4], ip[5], ip[6], ip[7], ip[8], ip[9], ip[10], ip[11], x.VpContext.InstructionLength);
                HMODULE hm = NULL; char mn[MAX_PATH] = "";
                if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)ip, &hm))
                    GetModuleFileNameA(hm, mn, sizeof mn);
                r0_log("[ring0]   rip module: %s +%llx\n", mn[0] ? mn : "(none — JIT code?)", hm ? (unsigned long long)((uintptr_t)ip - (uintptr_t)hm) : 0ull);
                const uint64_t *sp = (const uint64_t *)(uintptr_t)rv[7].Reg64;
                r0_log("[ring0]   [rsp] %llx %llx %llx %llx %llx %llx\n", (unsigned long long)sp[0], (unsigned long long)sp[1],
                       (unsigned long long)sp[2], (unsigned long long)sp[3], (unsigned long long)sp[4], (unsigned long long)sp[5]);
                extern void jit_crash_dump(const void *rip);
                jit_crash_dump(ip); }
            die("memory", &x);
        }
        {   static unsigned nother;   /* §r0-memx-log — the first exits that are not memory · port */
            if (x.ExitReason != WHvRunVpExitReasonX64IoPortAccess && x.ExitReason != WHvRunVpExitReasonMemoryAccess && nother < 12) {
                nother++; r0_rawlog("[ring0] §exit %u reason %#x rip %llx\n", nother, (unsigned)x.ExitReason, (unsigned long long)x.VpContext.Rip); } }
        if (x.ExitReason == WHvRunVpExitReasonCanceled && g_wd_req) {
            g_wd_req = 0;
            const uint8_t *ip = (const uint8_t *)(uintptr_t)x.VpContext.Rip;
            HMODULE hm = NULL; char mn[MAX_PATH] = "";
            if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)ip, &hm))
                GetModuleFileNameA(hm, mn, sizeof mn);
            WHV_REGISTER_NAME wn[] = { WHvX64RegisterRax, WHvX64RegisterRcx, WHvX64RegisterRdx, WHvX64RegisterRbx, WHvX64RegisterRsp, WHvX64RegisterRflags, WHvX64RegisterCr0, WHvX64RegisterCr4 };
            WHV_REGISTER_VALUE wv[8]; memset(wv, 0, sizeof wv); q_WHvGetVirtualProcessorRegisters(g_p, g_vp, wn, 8, wv);
            r0_rawlog("[ring0] §wd stuck at rip %llx (%s +%llx) · bytes %02x %02x %02x %02x %02x %02x %02x %02x · rax %llx rcx %llx rdx %llx rbx %llx rsp %llx fl %llx cr0 %llx cr4 %llx\n",
                      (unsigned long long)x.VpContext.Rip, mn[0] ? mn : "?", hm ? (unsigned long long)((uintptr_t)ip - (uintptr_t)hm) : 0ull,
                      ip[0], ip[1], ip[2], ip[3], ip[4], ip[5], ip[6], ip[7], wv[0].Reg64, wv[1].Reg64, wv[2].Reg64, wv[3].Reg64, wv[4].Reg64, wv[5].Reg64, wv[6].Reg64, wv[7].Reg64);
            {   MEMORY_BASIC_INFORMATION mbi; memset(&mbi, 0, sizeof mbi); VirtualQuery(ip, &mbi, sizeof mbi);
                const uint64_t *sp = (const uint64_t *)(uintptr_t)wv[4].Reg64;
                HMODULE h2 = NULL; char m2[MAX_PATH] = "";
                if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)(uintptr_t)sp[0], &h2))
                    GetModuleFileNameA(h2, m2, sizeof m2);
                WHV_TRANSLATE_GVA_RESULT tr; WHV_GUEST_PHYSICAL_ADDRESS gpa = 0; memset(&tr, 0, sizeof tr);
                HRESULT ht = q_WHvTranslateGva ? q_WHvTranslateGva(g_p, g_vp, x.VpContext.Rip, WHvTranslateGvaFlagValidateExecute, &tr, &gpa) : E_NOTIMPL;
                r0_rawlog("[ring0] §wd   host view base %p alloc %p size %llx state %lx protect %lx type %lx · [rsp] %llx (%s +%llx) %llx %llx · gva→gpa hr %lx code %u gpa %llx\n",
                          mbi.BaseAddress, mbi.AllocationBase, (unsigned long long)mbi.RegionSize, mbi.State, mbi.Protect, mbi.Type,
                          (unsigned long long)sp[0], m2[0] ? m2 : "?", h2 ? (unsigned long long)(sp[0] - (uintptr_t)h2) : 0ull,
                          (unsigned long long)sp[1], (unsigned long long)sp[2], (unsigned long)ht, (unsigned)tr.ResultCode, (unsigned long long)gpa);
            }
            g_ncancel++; continue;
        }
        if (x.ExitReason == WHvRunVpExitReasonCanceled) { g_ncancel++; continue; }
        if (x.ExitReason == WHvRunVpExitReasonX64Cpuid) {
            /* §r0-share — the guest's partition makes CPUID exit (its leaf list is partition-wide): our code gets the host's */
            int r_[4];
            __asm__ volatile("cpuid" : "=a"(r_[0]), "=b"(r_[1]), "=c"(r_[2]), "=d"(r_[3])
                                     : "a"((uint32_t)x.CpuidAccess.Rax), "c"((uint32_t)x.CpuidAccess.Rcx));
            WHV_REGISTER_NAME cn[] = { WHvX64RegisterRax, WHvX64RegisterRbx, WHvX64RegisterRcx, WHvX64RegisterRdx, WHvX64RegisterRip };
            WHV_REGISTER_VALUE cv[5]; memset(cv, 0, sizeof cv);
            for (int i = 0; i < 4; i++) cv[i].Reg64 = (uint32_t)r_[i];
            cv[4].Reg64 = x.VpContext.Rip + x.VpContext.InstructionLength;
            q_WHvSetVirtualProcessorRegisters(g_p, g_vp, cn, 5, cv);
            continue;
        }
        if (x.ExitReason == WHvRunVpExitReasonException) {   /* the guest's exception-exit bitmap is partition-wide too */
            r0_log("[ring0] ★★exception %u exited the VM (the guest partition's exit bitmap) at rip %llx\n",
                   (unsigned)x.VpException.ExceptionType, (unsigned long long)x.VpContext.Rip);
            {   extern void jit_crash_dump(const void *rip);
                jit_crash_dump((const void *)(uintptr_t)x.VpContext.Rip); }
            die("exception exit", &x);
        }
        if (x.ExitReason != WHvRunVpExitReasonX64IoPortAccess) die("unexpected exit", &x);
        UINT16 port = x.IoPortAccess.PortNumber;
        if (port == R0_PORT_RETURN) {
            __asm__ volatile("fxrstor64 %0" : : "m"(*(uint8_t (*)[512])g_fx));
            g_r0_in = 0;
            g_cyc_call += r0_tsc() - tc0;
            r0_report_tick();
            return x.IoPortAccess.Rax;
        }
        WHV_REGISTER_NAME rn[] = { WHvX64RegisterRax, WHvX64RegisterRcx, WHvX64RegisterRdx, WHvX64RegisterR8,
                                   WHvX64RegisterR9, WHvX64RegisterR10, WHvX64RegisterR11, WHvX64RegisterRsp };
        WHV_REGISTER_VALUE rv[8];
        q_WHvGetVirtualProcessorRegisters(g_p, g_vp, rn, 8, rv);
        if (port == R0_PORT_HOSTCALL) {   /* §r0-hostcall — rax = fn · rdx r8 r9 = a1–a3 · [rsp+40 48 56] = a4–a6 */
            const uint64_t *sp = (const uint64_t *)(uintptr_t)rv[7].Reg64;
            uint64_t (*f)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) =
                (uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t))(uintptr_t)rv[0].Reg64;
            const uint64_t res = f(rv[2].Reg64, rv[3].Reg64, rv[4].Reg64, sp[5], sp[6], sp[7]);
            g_nhostcall++;
            WHV_REGISTER_NAME wn[] = { WHvX64RegisterRax, WHvX64RegisterRip };
            WHV_REGISTER_VALUE wv[2]; memset(wv, 0, sizeof wv);
            wv[0].Reg64 = res; wv[1].Reg64 = x.VpContext.Rip + x.VpContext.InstructionLength;
            q_WHvSetVirtualProcessorRegisters(g_p, g_vp, wn, 2, wv);
            continue;
        }
        if (port == R0_PORT_SYSCALL) {
            g_nsys++;
            const uint64_t ts0 = r0_tsc();
            if (g_nsys <= 40) r0_rawlog("[ring0] §sys %llu nr %llx rip %llx →\n", (unsigned long long)g_nsys, (unsigned long long)(rv[0].Reg64 & 0xFFFFFFFF), (unsigned long long)rv[1].Reg64);
            uint64_t res = r0w_nt_syscall(rv[0].Reg64 & 0xFFFFFFFF, rv[5].Reg64, rv[2].Reg64, rv[3].Reg64, rv[4].Reg64, rv[7].Reg64);
            if (g_nsys <= 40) r0_rawlog("[ring0] §sys %llu ← %llx\n", (unsigned long long)g_nsys, (unsigned long long)res);
            g_last_nr = rv[0].Reg64 & 0xFFFFFFFF; g_last_res = res; g_last_rip = rv[1].Reg64;
            {   const unsigned nr = (unsigned)(rv[0].Reg64 & 0x1FF) | ((rv[0].Reg64 & 0x1000) ? 0x200u : 0u);   /* win32k (0x1xxx) → 2xx */
                g_sys_hist[nr]++; g_sys_cyc[nr] += r0_tsc() - ts0; }
            r0_report_tick();
            WHV_REGISTER_NAME wn[] = { WHvX64RegisterRax, WHvX64RegisterRip, WHvX64RegisterRflags };
            WHV_REGISTER_VALUE wv[3]; memset(wv, 0, sizeof wv);
            wv[0].Reg64 = res; wv[1].Reg64 = rv[1].Reg64; wv[2].Reg64 = rv[6].Reg64;
            q_WHvSetVirtualProcessorRegisters(g_p, g_vp, wn, 3, wv);
            continue;
        }
        if (port == R0_PORT_EXC) {
            WHV_REGISTER_NAME en[] = { WHvX64RegisterCr2, WHvX64RegisterFs, WHvX64RegisterGs };
            WHV_REGISTER_VALUE ev[3]; q_WHvGetVirtualProcessorRegisters(g_p, g_vp, en, 3, ev);
            const unsigned vec = (unsigned)(rv[0].Reg64 & 0xFF);
            const uint64_t *st = (const uint64_t *)(uintptr_t)rv[7].Reg64;
            const int has_err = (vec == 8 || (vec >= 10 && vec <= 14) || vec == 17 || vec == 21 || vec == 29 || vec == 30);
            const uint64_t *fr = st + 1 + (has_err ? 1 : 0);
            /* ★§r0-mwaitx (12-21) — Windows 11 26H2's ntdll spins on a lock with MONITORX · MWAITX (0F 01 FA · 0F 01 FB) on
             *   an AMD host that has them (KUSER_SHARED_DATA says so — the host's CPU), but Hyper-V gives them to no partition:
             *   #UD in the VM (measured Ryzen 7 7745 · ntdll+1bc09 · 10.0.26300).  Both are hints — MONITORX arms a monitor ·
             *   MWAITX waits at most until a write or a timeout — so «do nothing» is an allowed outcome: step over it and go on
             *   (the spin loop around them re-checks the lock). */
            if (vec == 6) {
                const uint8_t *ip = (const uint8_t *)(uintptr_t)fr[0];
                if (ip[0] == 0x0F && ip[1] == 0x01 && (ip[2] == 0xFA || ip[2] == 0xFB)) {
                    g_nmwaitx++;
                    if (g_nmwaitx == 1 || g_nmwaitx == 1000 || g_nmwaitx == 1000000) r0_rawlog("[ring0] §r0-mwaitx — %s at %llx (#UD in the VM) stepped over · ×%llu\n", ip[2] == 0xFA ? "MONITORX" : "MWAITX", (unsigned long long)fr[0], (unsigned long long)g_nmwaitx);
                    WHV_REGISTER_NAME un[] = { WHvX64RegisterRax, WHvX64RegisterRip, WHvX64RegisterRflags, WHvX64RegisterRsp };
                    WHV_REGISTER_VALUE uv[4]; memset(uv, 0, sizeof uv);
                    uv[0].Reg64 = st[0]; uv[1].Reg64 = fr[0] + 3; uv[2].Reg64 = fr[2]; uv[3].Reg64 = fr[3];
                    q_WHvSetVirtualProcessorRegisters(g_p, g_vp, un, 4, uv);
                    continue;
                }
            }
            r0_log("[ring0] ★★exception %u in the VM — rip %llx rsp %llx cr2 %llx err %llx · FS base %llx GS base %llx\n", vec,
                   (unsigned long long)fr[0], (unsigned long long)fr[3], (unsigned long long)ev[0].Reg64,
                   has_err ? (unsigned long long)st[1] : 0ull, (unsigned long long)ev[1].Segment.Base, (unsigned long long)ev[2].Segment.Base);
            {   extern void jit_crash_dump(const void *rip);
                jit_crash_dump((const void *)(uintptr_t)fr[0]); }
            die("exception", &x);
        }
        r0_log("[ring0] OUT to port %x?\n", port);
        die("port", &x);
    }
}

/* ══ JIT_RING0=selftest — the spike's checks, on the real VM ══ */
#define P(...) r0_log(__VA_ARGS__)
static double qpc_us(LARGE_INTEGER a, LARGE_INTEGER b)
{ LARGE_INTEGER f; QueryPerformanceFrequency(&f); return (double)(b.QuadPart - a.QuadPart) * 1e6 / (double)f.QuadPart; }
static uint64_t t_compute(uint64_t a) { uint64_t s = a; for (int i = 0; i < 1000; i++) s = s * 6364136223846793005ull + 1442695040888963407ull; return s; }
static uint64_t t_nop(uint64_t a) { return a + 1; }
static uint64_t t_spin(uint64_t cyc) { const uint64_t t0 = __builtin_ia32_rdtsc(); uint64_t n = 0; while (__builtin_ia32_rdtsc() - t0 < cyc) n++; return n; }
static uint8_t *g_heapbuf;
static uint64_t t_heap(uint64_t n) { uint64_t s = 0; for (uint64_t i = 0; i < n; i++) { g_heapbuf[i] = (uint8_t)i; s += g_heapbuf[i]; } return s; }
static uint64_t t_yield(uint64_t n) { for (uint64_t i = 0; i < n; i++) SwitchToThread(); return n; }
static uint64_t t_clock(uint64_t a) { (void)a; struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec; }
static uint64_t t_write(uint64_t a)
{
    (void)a;
    static const char msg[] = "[ring0]   (this line was written by WriteFile from inside the ring-0 VM)\n";
    DWORD w = 0;
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), msg, sizeof msg - 1, &w, NULL);
    return w;
}
static uint64_t t_malloc(uint64_t n)
{
    uint64_t s = 0;
    for (uint64_t i = 0; i < n; i++) { uint8_t *p = (uint8_t *)malloc(64 << 10); if (!p) return ~0ull; memset(p, (int)i, 64 << 10); s += p[100]; free(p); }
    return s;
}
static double g_sse_in;
static uint64_t t_sse(uint64_t a) { volatile double x = g_sse_in; for (int i = 0; i < (int)a; i++) x = x * 1.0000001 + 0.5; g_sse_in = x; return (uint64_t)x; }
/* the window: map a host page at window 0's linear page 5, read/write it through FS, unmap → #PF → the hook says «done» */
static uint8_t *g_tpage;
static uint64_t g_tfaults;
static int t_hook(void *f, uint64_t cr2) { (void)cr2; r0_frame_t *fr = (r0_frame_t *)f; g_tfaults++; fr->rax = 0xFA17; fr->rip += 4; return 0; }
static uint64_t t_win(uint64_t base)
{
    uint64_t v = 0;
    r0_win_map(0, 5, g_tpage, 1);
    __asm__ volatile("mov %%fs:(%1), %0" : "=r"(v) : "r"(5ull << 12) : "memory");          /* window 0 page 5 = g_tpage[0] */
    __asm__ volatile("movq %0, %%fs:8(%1)" : : "r"(0x1122334455667788ull), "r"(5ull << 12) : "memory");
    r0_win_unmap(0, 5);
    uint64_t w = 0;
    /* a 4-byte load the hook skips (mov rax, fs:[rbx] = 64 48 8B 03): rax = FA17 */
    __asm__ volatile("mov %1, %%rbx\n\t.byte 0x64, 0x48, 0x8B, 0x03\n\tmov %%rax, %0" : "=r"(w) : "r"(5ull << 12) : "rax", "rbx", "memory");
    (void)base;
    return v + (w == 0xFA17 ? 1 : 0);
}
static uint64_t t_qpc(uint64_t v) { LARGE_INTEGER t; (void)v; QueryPerformanceCounter(&t); return (uint64_t)t.QuadPart; }
void ring0_selftest(void)
{
    P("[ring0] §ring0 on Windows — self test\n");
    if (ring0_init()) return;
    uint64_t r = 0; LARGE_INTEGER a, b;
    QueryPerformanceCounter(&a);
    uint64_t want = t_compute(7);
    r = ring0_call(t_compute, 7);
    QueryPerformanceCounter(&b);
    P("[ring0] ① compute: %s · first call %.0f us · %llu regions mirrored (%llu MB)\n", r == want ? "OK" : "FAIL", qpc_us(a, b),
      (unsigned long long)g_nmaps, (unsigned long long)(g_mapped_bytes >> 20));
    QueryPerformanceCounter(&a);
    for (int i = 0; i < 1000; i++) r = ring0_call(t_nop, (uint64_t)i);
    QueryPerformanceCounter(&b);
    P("[ring0]   round trip: %.2f us\n", qpc_us(a, b) / 1000.0);
    g_heapbuf = (uint8_t *)malloc(1u << 20);
    uint64_t hw = 0; for (uint64_t i = 0; i < (1u << 20); i++) hw += (uint8_t)i;
    r = ring0_call(t_heap, 1u << 20);
    P("[ring0] ② heap 1 MB: %s\n", r == hw ? "OK" : "FAIL");
    uint64_t s0 = g_nsys;
    QueryPerformanceCounter(&a);
    r = ring0_call(t_yield, 1000);
    QueryPerformanceCounter(&b);
    P("[ring0] ③ SwitchToThread x1000: %llu syscalls · %.2f us each\n", (unsigned long long)(g_nsys - s0), qpc_us(a, b) / 1000.0);
    {   struct timespec t0, t1; clock_gettime(CLOCK_MONOTONIC, &t0);
        uint64_t in = ring0_call(t_clock, 0); clock_gettime(CLOCK_MONOTONIC, &t1);
        uint64_t a0 = (uint64_t)t0.tv_sec * 1000000000ull + (uint64_t)t0.tv_nsec, a1 = (uint64_t)t1.tv_sec * 1000000000ull + (uint64_t)t1.tv_nsec;
        P("[ring0]   clock_gettime inside: %s\n", in >= a0 && in <= a1 ? "OK (within the call's span)" : "★OUTSIDE"); }
    r = ring0_call(t_write, 0);
    P("[ring0]   WriteFile: %s\n", r ? "OK" : "FAIL");
    r = ring0_call(t_malloc, 64);
    P("[ring0] ④ malloc/free in the VM: %s\n", r != ~0ull ? "OK" : "FAIL");
    {   g_sse_in = 1.5; double x = 1.5; for (int i = 0; i < 1000; i++) x = x * 1.0000001 + 0.5;
        uint64_t in = ring0_call(t_sse, 1000);
        P("[ring0] ⑤ SSE math inside: %s (MXCSR carried: %s)\n", in == (uint64_t)x && g_sse_in == x ? "OK" : "FAIL", "fxsave/fxrstor"); }
    {   g_tpage = (uint8_t *)VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        memset(g_tpage, 0, 4096); g_tpage[0] = 0x5A;
        g_win_gs_cur = r0_win_base(0);
        int (*old)(void *, uint64_t) = g_r0_pf_hook; g_r0_pf_hook = t_hook; g_tfaults = 0;
        r = ring0_call(t_win, 0);
        g_r0_pf_hook = old;
        uint64_t back = *(uint64_t *)(g_tpage + 8);
        P("[ring0] ⑥ window (FS base = window 0): read %s · write %s · unmapped → in-VM #PF → hook %s (%llu)\n",
          (r & ~1ull) == 0x5A ? "OK" : "FAIL", back == 0x1122334455667788ull ? "OK" : "FAIL", (r & 1) ? "OK" : "FAIL",
          (unsigned long long)g_tfaults); }
    {   QueryPerformanceCounter(&a);                                /* §r0-qpc */
        uint64_t in = ring0_call(t_qpc, 0); QueryPerformanceCounter(&b);
        P("[ring0]   QueryPerformanceCounter inside: %s\n", in >= (uint64_t)a.QuadPart && in <= (uint64_t)b.QuadPart ? "OK (within the call's span)" : "★OUTSIDE"); }
    {   /* ⑦ exit 없이 VM 안에서 1 초 돌기 — VP 실행 시간 / 벽시계 (호스트 인터럽트 등 exit 와 무관한 몫) · 그다음 시스템콜 2,000 회 */
        typedef HRESULT (WINAPI *ctr_fn)(WHV_PARTITION_HANDLE, UINT32, WHV_PROCESSOR_COUNTER_SET, VOID *, UINT32, UINT32 *);
        ctr_fn f = (ctr_fn)(void *)GetProcAddress(GetModuleHandleW(L"WinHvPlatform.dll"), "WHvGetVirtualProcessorCounters");
        WHV_PROCESSOR_RUNTIME_COUNTERS r0, r1; UINT32 w;
        LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
        for (int k = 0; k < 2; k++) {
            if (!f || FAILED(f(g_p, g_vp, WHvProcessorCounterSetRuntime, &r0, sizeof r0, &w))) break;
            QueryPerformanceCounter(&a);
            const uint64_t s0 = g_nsys, e0 = g_nexits;
            if (k == 0) ring0_call(t_spin, 3493000000ull); else ring0_call(t_yield, 2000);
            QueryPerformanceCounter(&b);
            f(g_p, g_vp, WHvProcessorCounterSetRuntime, &r1, sizeof r1, &w);
            const double wall = qpc_us(a, b), run = (double)(r1.TotalRuntime100ns - r0.TotalRuntime100ns) / 10.0,
                         hv = (double)(r1.HypervisorRuntime100ns - r0.HypervisorRuntime100ns) / 10.0;
            P("[ring0] ⑦ %s: wall %.0f us · VP runtime %.0f us (%.2f %%) · in hypervisor %.0f us · exits %llu · syscalls %llu · (wall-run)/exit %.2f us\n",
              k == 0 ? "spin ~1 s, no exits" : "SwitchToThread x2000", wall, run, run * 100.0 / wall, hv,
              (unsigned long long)(g_nexits - e0), (unsigned long long)(g_nsys - s0),
              (g_nexits - e0) ? (wall - run) / (double)(g_nexits - e0) : 0.0);
        }
    }
    P("[ring0] done — %llu calls · %llu exits · %llu syscalls · %llu regions (%llu MB) mirrored\n", (unsigned long long)g_ncall,
      (unsigned long long)g_nexits, (unsigned long long)g_nsys, (unsigned long long)g_nmaps, (unsigned long long)(g_mapped_bytes >> 20));
}
