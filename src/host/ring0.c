/* ★★§ring0 — 링 0 런타임 VM (docs/cpu/DESIGN-JIT-RING0.md 단계 B1).
 *
 * vCPU 스레드가 `KVM_RUN` 으로 «우리가 꾸민» 64 비트 ring 0 VM 에 들어가 그 안에서 우리 프로세스의 C 함수를 그대로 돈다.
 * 게스트 VM(HV 축, kvm.c)과 다른 VM 이다 — 여기서 도는 것은 게스트 x86 가 아니라 우리 코드다.
 *
 * 주소 공간 — GVA = HVA (포인터가 그대로 통한다).  GPA 는 압축한다: 호스트 물리 폭이 43 비트(Ryzen 2200G)라 47 비트 HVA 를
 *   그대로 GPA 로 못 쓰고, mmap 무작위화가 커서 매핑이 아래(실행 파일·힙) · mmap 영역(0x79… 등) · 스택(0x7ff…)에 흩어진다.
 *   그래서 HVA 를 1 TB 덩이로 나눠 «쓰이는 덩이만» GPA 1 TB 칸(8 칸)에 붙인다 — 덩이마다 memslot 하나 + PML4 두 칸(1 GB 페이지).
 *   진입 전 `/proc/self/maps` 의 덩이를 붙이고, 그 뒤 빈 덩이를 짚으면 VM 안 #PF → 붙이고 그 명령을 다시 (게으른 거울).
 *   memslot 은 호스트 매핑 변화(mmap/munmap)를 KVM mmu notifier 가 따라가므로 덩이 안의 변화는 할 일이 없다.
 * 시스템콜 — 안의 `syscall` 은 LSTAR 스텁(`out 0xF0`) → exit → 밖(같은 스레드)이 같은 레지스터로 진짜 시스템콜 → rax = 결과,
 *   rip = rcx, rflags = r11 로 재진입.  스텁은 스택을 안 쓴다 (호출자의 red zone).  스레드를 만드는 것(clone · fork)과
 *   rt_sigreturn 은 안에서 못 한다 — 크게 알리고 멈춘다.  arch_prctl(SET_FS) 는 «안의» FS 만 바꾼다 (밖 스레드의 TLS 는 그대로).
 * 예외 — IDT 는 벡터마다 `mov eax, 벡터 ; out 0xF2, al` → 밖이 프레임을 찍고 멈춘다 (B1.0; #MF·#PF 처리는 다음 단계).
 * FPU — 진입 때 밖의 XSAVE 상태를 VM 에 싣고, 끝날 때 되가져온다.  TSC — 진입 때 MSR 0x10 = 밖의 rdtsc (오프셋 ≈ 0).
 *
 * 노브 `JIT_RING0=selftest` — 기동 직후 자체 시험을 돌리고 끝낸다 (B1.0). */
#define _GNU_SOURCE
#include <linux/kvm.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <asm/prctl.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdint.h>
#include <math.h>
#include <time.h>
#include <stdarg.h>
#include <pthread.h>   /* §r0-prof */
#include <signal.h>
#include "tools/serial.h"

/* 로그 — libc 서식으로 만들어 stderr 에 버퍼 없이 (serial_printf 는 서식이 제한적이고 abort 앞에서 버퍼째 사라진다). */
static void r0_log(const char *fmt, ...)
{
    char b[512]; va_list ap; va_start(ap, fmt); int n = vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
    if (n > (int)sizeof b - 1) n = (int)sizeof b - 1;
    if (n > 0) { ssize_t w = write(2, b, (size_t)n); (void)w; }   /* 버퍼 없이 — abort 앞에서도 남는다 */
}

void serial_printf(const char *fmt, ...);
static void r0_kvm_stats_init(void);
/* 주기 보고 — 밖 고리(시스템콜을 넘겨받은 자리)는 VM 안 코드가 serial.c 의 줄 버퍼를 «쓰는 도중» 일 수 있다 →
 *   거기서 찍으면 재진입해 줄이 겹친다 (`[[[testcpu]`).  밖은 글만 쌓고, VM 안의 JIT 경계가 `ring0_report_flush` 로 찍는다. */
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

#define R0_CHUNK_SHIFT 40u                              /* 1 TB 덩이 */
#define R0_NCHUNK      128u                             /* 47 비트 유저 공간 */
#define R0_NSLOT       8u                               /* GPA 43 비트 = 1 TB × 8 */
#define R0_STACK     (8u << 20)

#define R0_PORT_SYSCALL 0xF0u
#define R0_PORT_RETURN  0xF1u
#define R0_PORT_EXC     0xF2u

extern char r0_pf_entry[];                              /* VM 안 #PF 진입점 (아래 top-level asm) */
extern char r0_mf_entry[], r0_xm_entry[];               /* VM 안 #MF · #XM 진입점 (IST2) */
extern uint64_t g_win_gs_cur;                           /* mmu.c — 지금 모드의 창 (GS base) */
static int      g_r0_kvm = -1, g_r0_vm = -1, g_r0_vcpu = -1;
static struct kvm_run *g_r0_run;
static uint8_t *g_r0_code;                              /* 트램펄린 · 시스템콜 스텁 · IDT 스텁 */
static uint64_t g_r0_entry, g_r0_lstar, g_r0_idt_stub0;
static uint8_t *g_r0_stack;
static uint64_t g_r0_cr3_gpa;
static uint8_t  g_r0_chunk_slot[R0_NCHUNK];             /* 덩이 → GPA 칸 + 1 (0 = 안 붙음) */
static unsigned g_r0_nslot;
static uint64_t *g_r0_pml4, *g_r0_pdpt;                 /* PDPT = 칸마다 두 쪽 (512 GB × 2) */
static uint8_t *g_r0_ist;                               /* 예외 스택 (IST1 — 사용자 코드의 red zone 을 안 덮게) */
static uint8_t *g_r0_ist2;                              /* #MF·#XM 스택 (IST2) — 그 처리기 안에서 #PF(게으른 거울)가 나도 IST1 이 이 프레임을 안 덮는다 */
static uint8_t  g_r0_ok;
static uint64_t g_r0_nsys, g_r0_nexit, g_r0_nlazy, g_r0_ncall;
static uint64_t g_r0_sys_hist[512], g_r0_sys_cyc[512];   /* 전달한 시스템콜 — 번호별 수 · 밖에서 쓴 사이클 */
static uint64_t g_r0_rep_tsc;
static uint64_t g_r0_rep_s, g_r0_rep_cyc;  /* 보고 주기 (초 · 사이클) — 0 이면 안 찍는다.  JIT_STATS=ring0[:<초>] (r0_kvm_stats_init 자리에서 정한다) */
extern uint64_t jit_stats_ring0_period_s(void);          /* jit.c §jit-stats */
static uint64_t g_r0_nintr, g_r0_cyc_in;   /* EINTR(시그널) 수 · KVM_RUN 안에 있던 사이클 */

static uint64_t r0_hva2gpa(uint64_t h)
{
    const uint64_t c = h >> R0_CHUNK_SHIFT;
    if (c >= R0_NCHUNK || !g_r0_chunk_slot[c]) return ~0ull;
    return ((uint64_t)(g_r0_chunk_slot[c] - 1u) << R0_CHUNK_SHIFT) | (h & ((1ull << R0_CHUNK_SHIFT) - 1u));
}
static void *r0_page(size_t n)
{
    void *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}

/* 덩이 c 를 다음 GPA 칸에 붙인다 — memslot + PML4 두 칸 (1 GB 페이지).  실패 = 칸이 찼다. */
static uint64_t g_r0w_chunk;
static int r0_add_chunk(uint64_t c)
{
    if (c >= R0_NCHUNK || c == g_r0w_chunk) return -1;          /* 창 덩이는 거울이 아니다 (§win-frag) */
    if (g_r0_chunk_slot[c]) return 0;
    if (g_r0_nslot >= R0_NSLOT) return -1;
    const unsigned slot = g_r0_nslot++;
    const uint64_t gpa = (uint64_t)slot << R0_CHUNK_SHIFT, hva = c << R0_CHUNK_SHIFT;
    struct kvm_userspace_memory_region m;
    memset(&m, 0, sizeof m);
    m.slot = slot; m.guest_phys_addr = gpa; m.userspace_addr = hva;
    m.memory_size = (1ull << R0_CHUNK_SHIFT) - (c == R0_NCHUNK - 1u ? 4096u : 0u);   /* 유저 주소의 끝은 2^47 − 4 KB */
    if (ioctl(g_r0_vm, KVM_SET_USER_MEMORY_REGION, &m) < 0) { g_r0_nslot--; return -1; }
    g_r0_chunk_slot[c] = (uint8_t)(slot + 1u);
    for (unsigned h = 0; h < 2u; h++) {                        /* PML4 하나 = 512 GB */
        uint64_t *pd = g_r0_pdpt + (slot * 2u + h) * 512u;
        for (unsigned j = 0; j < 512u; j++) pd[j] = (gpa + ((uint64_t)h << 39) + ((uint64_t)j << 30)) | 0x183u;  /* P · RW · PS · G (창 TLB 비우기에 안 걸린다) */
        __atomic_store_n(&g_r0_pml4[c * 2u + h], r0_hva2gpa((uint64_t)(uintptr_t)pd) | 0x03u, __ATOMIC_RELEASE);
    }
    return 0;
}
/* 지금 쓰이는 덩이 전부 (`/proc/self/maps`) */
static int r0_add_mapped_chunks(void)
{
    FILE *f = fopen("/proc/self/maps", "r");
    char line[512]; int bad = 0;
    if (!f) return -1;
    while (fgets(line, sizeof line, f)) {
        unsigned long lo, hi;
        if (sscanf(line, "%lx-%lx", &lo, &hi) != 2 || lo >= (1ull << 47)) continue;
        for (uint64_t c = lo >> R0_CHUNK_SHIFT; c <= ((hi - 1) >> R0_CHUNK_SHIFT); c++)
            if (c != g_r0w_chunk && r0_add_chunk(c)) bad = 1;
    }
    fclose(f);
    return bad ? -1 : 0;
}
static int r0_build_pt(void)
{
    g_r0_pml4 = (uint64_t *)r0_page(4096);
    g_r0_pdpt = (uint64_t *)r0_page(R0_NSLOT * 2u * 4096u);
    if (!g_r0_pml4 || !g_r0_pdpt) return -1;
    /* ★페이지 표가 사는 덩이부터 — PML4 항목은 PDPT 의 GPA 를 쓰므로, 그 덩이가 안 붙어 있으면 «주소 없음» 이 들어간다 */
    if (r0_add_chunk((uint64_t)(uintptr_t)g_r0_pdpt >> R0_CHUNK_SHIFT) ||
        r0_add_chunk(((uint64_t)(uintptr_t)g_r0_pdpt + R0_NSLOT * 2u * 4096u - 1u) >> R0_CHUNK_SHIFT)) return -1;
    if (r0_add_mapped_chunks()) { r0_log("[ring0] 쓰이는 1 TB 덩이가 %u 칸보다 많다\n", R0_NSLOT); return -1; }
    g_r0_cr3_gpa = r0_hva2gpa((uint64_t)(uintptr_t)g_r0_pml4);
    return g_r0_cr3_gpa == ~0ull ? -1 : 0;
}

static int r0_build_code(void)
{
    uint8_t *c = (uint8_t *)mmap(NULL, 8192, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (c == MAP_FAILED) return -1;
    uint8_t *q = c;
    g_r0_entry = (uint64_t)(uintptr_t)q;                     /* rdi = fn · rsi = arg */
    r0_log("[ring0] 코드 지도: 입구 페이지 %p\n", (void *)c);
    *q++ = 0x0F; *q++ = 0x20; *q++ = 0xD8;                  /* mov rax, cr3 */
    *q++ = 0x0F; *q++ = 0x22; *q++ = 0xD8;                  /* mov cr3, rax — 밖에서 만진 창 TLB 를 버린다 (거울은 G) */
    *q++ = 0x48; *q++ = 0x89; *q++ = 0xF8;                  /* mov rax, rdi */
    *q++ = 0x48; *q++ = 0x89; *q++ = 0xF7;                  /* mov rdi, rsi */
    *q++ = 0xFF; *q++ = 0xD0;                               /* call rax */
    *q++ = 0xE6; *q++ = R0_PORT_RETURN;                     /* out 0xF1, al — 돌아왔다 (rax = 결과) */
    *q++ = 0xF4;                                            /* hlt */
    q = c + 64;
    g_r0_lstar = (uint64_t)(uintptr_t)q;                     /* syscall → 밖 */
    *q++ = 0xE6; *q++ = R0_PORT_SYSCALL;                    /* out 0xF0, al */
    *q++ = 0xF4;
    q = c + 128;
    g_r0_idt_stub0 = (uint64_t)(uintptr_t)q;                 /* 벡터마다 16 B: push rax ; mov eax, v ; out 0xF2, al ; hlt (IST 스택) */
    for (unsigned v = 0; v < 256; v++) {
        uint8_t *s = c + 128 + v * 16;
        s[0] = 0x50;
        s[1] = 0xB8; s[2] = (uint8_t)v; s[3] = s[4] = s[5] = 0;
        s[6] = 0xE6; s[7] = R0_PORT_EXC; s[8] = 0xF4;
    }
    g_r0_code = c;
    return 0;
}

static int r0_setup_vcpu(uint64_t *gdt_out, uint64_t *idt_out, uint64_t *tss_out)
{
    uint64_t *gdt = (uint64_t *)r0_page(4096), *idt = (uint64_t *)r0_page(4096);
    uint8_t *tss = (uint8_t *)r0_page(4096);
    g_r0_ist = (uint8_t *)r0_page(64u << 10);
    g_r0_ist2 = (uint8_t *)r0_page(64u << 10);
    if (!gdt || !idt || !tss || !g_r0_ist || !g_r0_ist2) return -1;
    {   const uint64_t ist1 = ((uint64_t)(uintptr_t)g_r0_ist + (64u << 10)) & ~15ull;
        memcpy(tss + 0x24, &ist1, 8); }                            /* TSS.IST1 */
    {   const uint64_t ist2 = ((uint64_t)(uintptr_t)g_r0_ist2 + (64u << 10)) & ~15ull;
        memcpy(tss + 0x2C, &ist2, 8); }                            /* TSS.IST2 */
    gdt[1] = 0x00209A0000000000ull;                         /* 0x08 64 비트 코드 DPL0 */
    gdt[2] = 0x0000920000000000ull;                         /* 0x10 데이터 */
    for (unsigned v = 0; v < 256; v++) {                    /* 64 비트 인터럽트 게이트 — #PF 는 VM 안에서 처리한다 (창 · B2) */
        const int fp_ = (v == 16u || v == 19u);           /* #MF · #XM — 밖의 SIGFPE 처리기와 같은 고리 (jit.c §x87-silicon-trap) */
        const uint64_t off = (v == 14u) ? (uint64_t)(uintptr_t)r0_pf_entry
                           : fp_ ? (uint64_t)(uintptr_t)(v == 16u ? r0_mf_entry : r0_xm_entry) : g_r0_idt_stub0 + v * 16u;
        idt[v * 2]     = (off & 0xFFFFu) | (0x08ull << 16) | ((fp_ ? 2ull : 1ull) << 32) /* IST1 · IST2 */ | (0x8Eull << 40) | ((off >> 16) & 0xFFFFull) << 48;
        idt[v * 2 + 1] = off >> 32;
    }
    *gdt_out = (uint64_t)(uintptr_t)gdt; *idt_out = (uint64_t)(uintptr_t)idt; *tss_out = (uint64_t)(uintptr_t)tss;
    return 0;
}

static uint64_t r0_host_fsbase(void)
{
    unsigned long fs = 0;
    syscall(SYS_arch_prctl, ARCH_GET_FS, &fs);
    return fs;
}

/* 밖에서 쓰는 날 시스템콜 (libc 의 errno 를 거치지 않는다 — 안에 돌려줄 값은 −errno 그대로여야). */
static long r0_raw_syscall(long n, long a1, long a2, long a3, long a4, long a5, long a6)
{
    long ret;
    register long r10 __asm__("r10") = a4, r8 __asm__("r8") = a5, r9 __asm__("r9") = a6;
    __asm__ volatile("syscall" : "=a"(ret) : "a"(n), "D"(a1), "S"(a2), "d"(a3), "r"(r10), "r"(r8), "r"(r9) : "rcx", "r11", "memory");
    return ret;
}

/* ══ §ring0 창 (B2) — VM 안 게스트 선형 창: 2 = PG=0 항등 · 나머지 = CR3 맥락마다 감독자·사용자 한 쌍 (mmu.c §win-ctx:
 *   맥락 0 = 0·1, 맥락 c ≥ 1 = 3+2(c−1)·+1) ══════════════════════════════════════════════════════════════════════════════
 * 창 k = [기준 + k·64 GB, +4 GB) — 일곱 개가 PDPT 하나(512 GB)에 든다.  창 아래는 비워 둔다 — 세그 게이트 실패값(RSI 상위 0xFFFFFFFC…)이
 *   그쪽으로 떨어져 #PF.
 * ★기준은 «아래쪽 절반» 이다 (§win-frag, 2026-10-04): 프로세스 VA 의 빈 1 TB 덩이 하나를 PROT_NONE 으로 잡아(거울에서 뺀다) 그 뒤 512 GB 에
 *   창을, 앞 512 GB 를 게이트 실패 자리로 쓴다.  위쪽 절반(옛 0xFFFF_C000…)이면 «호스트 포인터 − GS base» 가 비정규형이라 창 판 번역 코드가
 *   느린 길의 호스트 포인터를 `gs:[rsi]` 로 못 짚는다 (#GP — 선형 주소가 정규형이어도 유효 주소 RSI 가 비정규형이면 문다, 실측).
 *   둘 다 2⁴⁷ 아래면 그 차이는 언제나 정규형이다.
 * 붙이기·떼기 = PTE 한 줄 + invlpg (VM 안, ring 0).  창 통째 비우기 = 붙인 PTE 지우기 + CR3 다시 싣기 (거울은 G 라 남는다).
 * PD · PT 페이지는 풀에서 필요할 때.  붙일 백킹은 «호스트 포인터» — GPA 는 거울 덩이로 센다 (게스트 RAM · pmm 풀 다 된다). */
static uint64_t g_r0w_base;                              /* 창 0 — 잡은 덩이 + 512 GB (`r0w_reserve`) */
static uint64_t g_r0w_chunk = ~0ull;                     /* 창이 쓰는 1 TB 덩이 (거울에서 뺀다) */
#define R0W_BASE   g_r0w_base
#define R0W_STRIDE (32ull << 30)                          /* ★§zdw — 창 열 개가 PDPT 하나 (512 GB) 에 들게 (옛 64 GB · 창 7 개).  창 아래 16 GB 는
                                                          *   게이트 실패 자리 · 위 4 GB 넘김도 다음 창 앞 (창 + 4 GB ~ +16 GB) 이라 그대로 비어 있다 */
#define R0W_NWIN   10u                                   /* mmu.c PGW_NCTX(3) × 2 + 항등 1 + §zdw ZD 창 3 (맥락마다 — 7 + c) */
#define R0W_PK_N   512u                                  /* §shadow-pt — mmu.c 가 보관하는 PT (붙지 않은 섀도) 의 상한 */
#define R0W_POOL   (R0W_NWIN * (4u + 2048u) + R0W_PK_N + 8u)   /* 창마다 PD 4 + PT 2048 (4 GB 를 다 덮을 때) + 보관 PT */
int      g_r0_win_on;
static uint64_t *g_r0w_pdpt;                              /* PML4[384] 의 PDPT */
static uint64_t *g_r0w_pd[R0W_NWIN][4];
static uint64_t *g_r0w_pt[R0W_NWIN][2048];
static uint16_t  g_r0w_ptn[R0W_NWIN][2048];             /* PT 마다 붙은 줄 수 — 비우기는 0 이 아닌 PT 만 (붙인 수에 비례) */
/* ★§zdw (docs/cpu/DESIGN-SHADOW-PT.md §9) — «거울 창»: 창 k 의 2 MB 칸 h ≥ 1 은 PD 칸을 거울 창 g_r0w_mir[k] 의 같은 칸에도 적는다 —
 *   두 창이 PT 페이지를 «공유» 한다 (PTE 한 줄이 두 창에 같이 보인다).  첫 칸 (h = 0, 선형 0–2 MB) 만 거울 창의 «전용 PT» (g_r0w_zpt)
 *   이고, 그 PT 는 원본 첫 칸 PTE 를 줄 단위로 비추되 아래 g_r0w_mlp[k] 페이지는 늘 비어 있다 — 그 범위의 접근은 거울 창에서 늘 폴트한다
 *   (ZD 창의 «하한 아래»).  거울 창은 그 밖의 자기 PT 가 없다 (g_r0w_pt 는 NULL 그대로 · 붙이기 · 떼기 · 비우기는 원본 창으로만).
 *   PTE 를 바꾸거나 지우면 두 VA 의 TLB 항목을 다 버린다. */
static uint8_t   g_r0w_mir[R0W_NWIN];                     /* 0 = 없음 · 아니면 거울 창 번호 */
static uint16_t  g_r0w_mlp[R0W_NWIN];                     /* 거울 창 첫 칸에서 늘 비우는 아래 페이지 수 */
static uint64_t *g_r0w_zpt[R0W_NWIN];                     /* 거울 창 첫 칸의 전용 PT (원본 창 번호로 짚는다) */
/* 원본 창 k 의 첫 칸 PT (없으면 NULL) → 거울 전용 PT 를 다시 비춘다 (붙이기 · 떼기 · 새 PT · 비우기 뒤) */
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
/* 원본 창 k 의 첫 칸 PTE 한 줄 → 거울 전용 PT (아래 mlp 페이지는 안 비춘다) */
static inline void r0w_zput(unsigned k, uint32_t lpg, uint64_t pte)
{
    if (g_r0w_mir[k] && lpg < 512u && lpg >= g_r0w_mlp[k]) g_r0w_zpt[k][lpg] = pte;
}
static uint8_t  *g_r0w_pool; static unsigned g_r0w_pool_used;
static uint64_t *g_r0w_free;                              /* §shadow-pt — 반납된 PT 페이지 (첫 8 바이트로 잇는다 · 꺼낼 때 0 으로) */
volatile int g_r0_in;                              /* 밖이 KVM_RUN 고리 안에 있다 = 안의 코드가 ring 0 */
static volatile int g_r0_tlb_stale;                       /* 밖에서 창을 만졌다 — 다음 진입에서 CR3 다시 싣기 */
uint64_t g_r0w_maps, g_r0w_unmaps, g_r0w_flushes;
uint64_t r0_win_base(unsigned k) { return R0W_BASE + (uint64_t)k * R0W_STRIDE; }
static uint64_t *r0w_alloc(void)
{
    if (g_r0w_free) { uint64_t *p = g_r0w_free; g_r0w_free = (uint64_t *)(uintptr_t)p[0]; p[0] = 0; return p; }
    if (g_r0w_pool_used >= R0W_POOL) return NULL;
    return (uint64_t *)(g_r0w_pool + (size_t)(g_r0w_pool_used++) * 4096u);   /* NORESERVE — 0 으로 시작 */
}
/* 빈 1 TB 덩이를 PROT_NONE 으로 잡는다 — 프로세스가 그 VA 를 다시 못 쓰게 (거울이 덮지 않는다).  위에서 아래로 (mmap 영역·스택은 맨 위). */
static int r0w_reserve(void)
{
    uint8_t used[R0_NCHUNK]; char line[512];
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return -1;
    memset(used, 0, sizeof used);
    while (fgets(line, sizeof line, f)) {
        unsigned long lo, hi;
        if (sscanf(line, "%lx-%lx", &lo, &hi) != 2 || lo >= (1ull << 47)) continue;
        for (uint64_t c = lo >> R0_CHUNK_SHIFT; c <= ((hi - 1) >> R0_CHUNK_SHIFT) && c < R0_NCHUNK; c++) used[c] = 1u;
    }
    fclose(f);
    for (uint64_t c = 100u; c >= 2u; c--) {
        if (used[c] || g_r0_chunk_slot[c]) continue;
        void *p = mmap((void *)(uintptr_t)(c << R0_CHUNK_SHIFT), 1ull << R0_CHUNK_SHIFT, PROT_NONE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
        if (p == MAP_FAILED) continue;
        if ((uint64_t)(uintptr_t)p != (c << R0_CHUNK_SHIFT)) { munmap(p, 1ull << R0_CHUNK_SHIFT); continue; }
        g_r0w_chunk = c;
        g_r0w_base = (c << R0_CHUNK_SHIFT) + (1ull << 39);
        return 0;
    }
    return -1;
}
static int r0w_setup(void)
{
    if (r0w_reserve()) { r0_log("[ring0] 창 자리(빈 1 TB 덩이)를 못 잡았다\n"); return -1; }
    g_r0w_pool = (uint8_t *)mmap(NULL, (size_t)R0W_POOL * 4096u, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (g_r0w_pool == MAP_FAILED) return -1;
    for (uint64_t a = (uint64_t)(uintptr_t)g_r0w_pool; a < (uint64_t)(uintptr_t)g_r0w_pool + (size_t)R0W_POOL * 4096u; a += 1ull << R0_CHUNK_SHIFT)
        if (r0_add_chunk(a >> R0_CHUNK_SHIFT)) return -1;
    if (r0_add_chunk(((uint64_t)(uintptr_t)g_r0w_pool + (size_t)R0W_POOL * 4096u - 1u) >> R0_CHUNK_SHIFT)) return -1;
    g_r0w_pdpt = r0w_alloc();
    for (unsigned k = 0; k < R0W_NWIN; k++)
        for (unsigned g = 0; g < 4u; g++) {
            g_r0w_pd[k][g] = r0w_alloc();
            const uint64_t va = r0_win_base(k) + ((uint64_t)g << 30);
            g_r0w_pdpt[(va >> 30) & 511u] = r0_hva2gpa((uint64_t)(uintptr_t)g_r0w_pd[k][g]) | 0x03u;
        }
    g_r0_pml4[(R0W_BASE >> 39) & 511u] = r0_hva2gpa((uint64_t)(uintptr_t)g_r0w_pdpt) | 0x03u;
    return 0;
}
static inline void r0w_invlpg(uint64_t va)
{
    if (g_r0_in) __asm__ volatile("invlpg (%0)" : : "r"(va) : "memory"); else g_r0_tlb_stale = 1;
}
/* 창 k 의 선형 페이지 lpg 의 TLB 항목 — 거울 창에 비친 칸이면 거기 것도 (§zdw) */
static inline void r0w_invlpg_k(unsigned k, uint32_t lpg)
{
    r0w_invlpg(r0_win_base(k) + ((uint64_t)lpg << 12));
    if (g_r0w_mir[k] && (lpg >= 512u || lpg >= g_r0w_mlp[k])) r0w_invlpg(r0_win_base(g_r0w_mir[k]) + ((uint64_t)lpg << 12));
}
/* 붙이기 — 이미 있으면 덮어쓴다 (권한·프레임 바꾸기).  0 = 됐다 */
int r0_win_map(unsigned k, uint32_t lpg, const void *hostpg, int writable)
{
    const uint64_t gpa = r0_hva2gpa((uint64_t)(uintptr_t)hostpg);
    const unsigned pi = lpg & 511u;
    if (gpa == ~0ull || k >= R0W_NWIN) return -1;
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
    if (old) r0w_invlpg_k(k, lpg);                                 /* 있던 변환을 바꿨다 — 낡은 TLB 항목을 버린다 (거울 창 것도) */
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
/* ★§shadow-pt (docs/cpu/DESIGN-SHADOW-PT.md) — 창 k 의 2 MB 칸 h 에 붙은 PT 를 «통째로» 떼어 돌려준다 (내용은 그대로 · PD 칸 0).
 *   부른 쪽이 창 TLB 를 비운다 (`r0_win_tlbflush` — 여러 칸을 뗀 뒤 한 번).  붙은 PT 가 없으면 NULL. */
void *r0_win_pt_detach(unsigned k, unsigned h, unsigned *n)
{
    uint64_t *pt = k < R0W_NWIN && h < 2048u ? g_r0w_pt[k][h] : NULL;
    *n = 0;
    if (!pt) return NULL;
    *n = g_r0w_ptn[k][h];
    g_r0w_pt[k][h] = NULL; g_r0w_ptn[k][h] = 0;
    r0w_pd_put(k, h, 0);                                    /* §zdw — 포인터를 지운 «뒤» (첫 칸이면 거울 전용 PT 를 비운다) */
    return pt;
}
/* 떼어 둔 PT 를 빈 칸 h 에 붙인다 (칸이 비어 있어야 한다 — 비어 있던 PD 칸이라 낡은 TLB 항목이 없다).  0 = 됐다 */
int r0_win_pt_attach(unsigned k, unsigned h, void *ptv, unsigned n)
{
    uint64_t *pt = (uint64_t *)ptv;
    if (k >= R0W_NWIN || h >= 2048u || g_r0w_pt[k][h] || !pt) return -1;
    g_r0w_pt[k][h] = pt; g_r0w_ptn[k][h] = (uint16_t)n;
    r0w_pd_put(k, h, r0_hva2gpa((uint64_t)(uintptr_t)pt) | 0x03u);
    return 0;
}
void r0_win_tlbflush(void);
/* §zdw — 창 dst 를 창 src 의 거울로 (칸 h ≥ 1 공유 · 첫 칸은 전용 PT, 아래 mlp 페이지 비움).  dst 는 자기 PT 가 없어야 한다.  0 = 됐다 */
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
/* 붙지 않은 PT 의 칸 하나 — 바꾸기 (백킹 · 쓰기) · 지우기.  TLB 에 없으므로 invlpg 가 없다. */
int r0_pt_put(void *ptv, unsigned idx, const void *hostpg, int writable)
{
    uint64_t *pt = (uint64_t *)ptv;
    const uint64_t gpa = r0_hva2gpa((uint64_t)(uintptr_t)hostpg);
    if (gpa == ~0ull || idx >= 512u) return -1;
    pt[idx] = (gpa & ~0xFFFull) | 0x01u | (writable ? 0x02u : 0u);
    return 0;
}
void r0_pt_zero(void *pt, unsigned idx) { if (idx < 512u) ((uint64_t *)pt)[idx] = 0; }
/* 떼어 둔 PT 를 풀로 돌려준다 (0 으로 지워서) */
void r0_win_pt_free(void *ptv)
{
    uint64_t *pt = (uint64_t *)ptv;
    if (!pt) return;
    memset(pt, 0, 4096u);
    pt[0] = (uint64_t)(uintptr_t)g_r0w_free; g_r0w_free = pt;
}
/* 창 TLB 통째로 (붙인 PTE 를 다 지운 뒤 부른다) — 거울은 G 라 남는다 */
void r0_win_tlbflush(void)
{
    g_r0w_flushes++;
    if (g_r0_in) { uint64_t c3; __asm__ volatile("mov %%cr3, %0\n\tmov %0, %%cr3" : "=r"(c3) : : "memory"); }
    else g_r0_tlb_stale = 1;
}
/* 창 하나를 «통째로 비운다» — 줄이 남은 PT 만 0 으로 (PT 페이지가 곧 장부 · 줄 수가 거른다).  하나도 없으면 TLB 도 안 비운다 */
void r0_win_clear(unsigned k)
{
    unsigned n = 0;
    for (unsigned i = 0; i < 2048u; i++)
        if (g_r0w_ptn[k][i]) { memset(g_r0w_pt[k][i], 0, 4096u); g_r0w_ptn[k][i] = 0; n++; }
    if (g_r0w_mir[k]) r0w_zsync(k);                        /* §zdw — 거울 첫 칸 (전용 PT) 도 비운다 */
    if (n) r0_win_tlbflush();
}

/* ── VM 안 #PF — IDT 14 의 진입점 (IST1).  범용 15 개를 지키고 C 를 부른다.  C 가 0 이면 iretq, 아니면 밖으로 (옛 모양) ──
 *   ★FPU·SSE 상태는 안 지킨다 (XSAVE 없음): 창 폴트는 JIT 블록의 gs 자리에서만 나고(C 코드에서 나면 «자리 밖» 으로 센다), 블록은
 *   C 가 함수로 부르므로 그 시점에 산 XMM/YMM 이 없다 (SysV — 전부 호출자 보관).  게스트 x87 상주 상태는 호스트 x87 레지스터에
 *   있는데, 처리기 C 는 x87 명령을 안 쓴다 (long double · 부동소수 출력 없음).  창 아닌 #PF 는 C 가 범용 레지스터로 판정만 하고
 *   밖으로 나간다.  처리기에 x87/SSE 를 쓰는 코드를 넣으면 이 전제가 깨진다. */
typedef struct { uint64_t r15, r14, r13, r12, rbp, rbx, r11, r10, r9, r8, rdi, rsi, rdx, rcx, rax, err, rip, cs, rflags, rsp, ss; } r0_frame_t;
int (*g_r0_pf_hook)(void *f, uint64_t cr2);              /* mmu.c 창 처리기 (등록 — 프레임은 r0_frame_t) */
uint64_t g_r0_pf_n, g_r0_pf_out;
int r0_pf_c(r0_frame_t *f);
extern void jit_xmm_guard_active(uint64_t site);
int r0_pf_c(r0_frame_t *f)
{
    /* ★§xmm-res — 이 처리기는 FPU·SSE 를 안 지킨다 (위 머리말).  JIT 블록이 게스트 XMM 을 얹은 채 폴트했으면 C 가 깨기 «전» 에 내린다
     *   (블록으로 iretq 해 돌아가도 다음 SSE 명령이 다시 싣는다).  앞의 asm 은 gcc 가 가드 앞에서 XMM 을 못 쓰게 한다. */
    __asm__ volatile("" ::: "memory", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7",
                     "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15");
    jit_xmm_guard_active(3u);
    uint64_t cr2; __asm__ volatile("mov %%cr2, %0" : "=r"(cr2));
    g_r0_pf_n++;
    if (g_r0_pf_hook && cr2 >= R0W_BASE - (16ull << 30) && cr2 < R0W_BASE + R0W_NWIN * R0W_STRIDE)
        if (g_r0_pf_hook((void *)f, cr2) == 0) return 0;
    g_r0_pf_out++;
    return 1;
}
__asm__(
    ".text\n\t.globl r0_pf_entry\n\t.type r0_pf_entry,@function\n"
    "r0_pf_entry:\n\t"
    "push %rax\n\tpush %rcx\n\tpush %rdx\n\tpush %rsi\n\tpush %rdi\n\tpush %r8\n\tpush %r9\n\tpush %r10\n\tpush %r11\n\t"
    "push %rbx\n\tpush %rbp\n\tpush %r12\n\tpush %r13\n\tpush %r14\n\tpush %r15\n\t"
    "mov %rsp, %rbx\n\t"
    "sub $8, %rsp\n\t"                                   /* CPU 프레임(오류 코드 포함) 48 + 120 → ≡ 8: 맞춘다 */
    "mov %rbx, %rdi\n\tcall r0_pf_c\n\t"
    "mov %eax, %r12d\n\t"
    "mov %rbx, %rsp\n\t"
    "test %r12d, %r12d\n\tjnz 1f\n\t"
    "pop %r15\n\tpop %r14\n\tpop %r13\n\tpop %r12\n\tpop %rbp\n\tpop %rbx\n\tpop %r11\n\tpop %r10\n\tpop %r9\n\tpop %r8\n\t"
    "pop %rdi\n\tpop %rsi\n\tpop %rdx\n\tpop %rcx\n\tpop %rax\n\t"
    "add $8, %rsp\n\tiretq\n"
    "1:\n\t"
    "pop %r15\n\tpop %r14\n\tpop %r13\n\tpop %r12\n\tpop %rbp\n\tpop %rbx\n\tpop %r11\n\tpop %r10\n\tpop %r9\n\tpop %r8\n\t"
    "pop %rdi\n\tpop %rsi\n\tpop %rdx\n\tpop %rcx\n\t"   /* [rsp] = rax · 그 위 CPU 프레임 — 옛 스텁과 같은 모양으로 밖에 */
    "mov $14, %eax\n\tout %al, $0xF2\n\thlt\n\t"
    ".size r0_pf_entry, .-r0_pf_entry\n"
);
/* ── VM 안 #MF·#XM — x87/SSE 언마스크 예외 (밖에서는 리얼 SIGFPE).  오류 코드가 없어 0 을 쌓아 #PF 와 같은 프레임 모양을
 *   만들고, XSAVE 영역(앞 512 B = FXSAVE 배치 — FCW @0 · FSW @2)을 고리에 넘긴다 — 고리가 고친 CW/SW 를 xrstor 가 되돌린다.
 *   고리가 0 이면 iretq (RIP·레지스터는 프레임에서 고쳐 쓴다), 아니면 옛 스텁 모양으로 밖에 (치명). ── */
int (*g_r0_fpe_hook)(void *f, void *fx);                 /* jit.c (등록 — 프레임은 r0_frame_t) */
static uint8_t g_r0_mf_xs[4096] __attribute__((aligned(64), used));
uint64_t g_r0_fpe_n;
int r0_fpe_c(r0_frame_t *f);
int r0_fpe_c(r0_frame_t *f)
{
    g_r0_fpe_n++;
    return (g_r0_fpe_hook && g_r0_fpe_hook((void *)f, (void *)g_r0_mf_xs) == 0) ? 0 : 1;
}
#define R0_FPE_ENTRY(name, vec) \
    ".text\n\t.globl " name "\n\t.type " name ",@function\n" \
    name ":\n\t" \
    "push $0\n\t" \
    "push %rax\n\tpush %rcx\n\tpush %rdx\n\tpush %rsi\n\tpush %rdi\n\tpush %r8\n\tpush %r9\n\tpush %r10\n\tpush %r11\n\t" \
    "push %rbx\n\tpush %rbp\n\tpush %r12\n\tpush %r13\n\tpush %r14\n\tpush %r15\n\t" \
    "mov %rsp, %rbx\n\t" \
    "sub $8, %rsp\n\t" \
    "mov $-1, %eax\n\tmov $-1, %edx\n\txsave64 g_r0_mf_xs(%rip)\n\t" \
    "mov %rbx, %rdi\n\tcall r0_fpe_c\n\t" \
    "mov %eax, %r12d\n\t" \
    "mov $-1, %eax\n\tmov $-1, %edx\n\txrstor64 g_r0_mf_xs(%rip)\n\t" \
    "mov %rbx, %rsp\n\t" \
    "test %r12d, %r12d\n\tjnz 1f\n\t" \
    "pop %r15\n\tpop %r14\n\tpop %r13\n\tpop %r12\n\tpop %rbp\n\tpop %rbx\n\tpop %r11\n\tpop %r10\n\tpop %r9\n\tpop %r8\n\t" \
    "pop %rdi\n\tpop %rsi\n\tpop %rdx\n\tpop %rcx\n\tpop %rax\n\t" \
    "add $8, %rsp\n\tiretq\n" \
    "1:\n\t" \
    "pop %r15\n\tpop %r14\n\tpop %r13\n\tpop %r12\n\tpop %rbp\n\tpop %rbx\n\tpop %r11\n\tpop %r10\n\tpop %r9\n\tpop %r8\n\t" \
    "pop %rdi\n\tpop %rsi\n\tpop %rdx\n\tpop %rcx\n\tpop %rax\n\t" \
    "add $8, %rsp\n\tpush %rax\n\t" \
    "mov $" #vec ", %eax\n\tout %al, $0xF2\n\thlt\n\t" \
    ".size " name ", .-" name "\n"
__asm__(R0_FPE_ENTRY("r0_mf_entry", 16));
__asm__(R0_FPE_ENTRY("r0_xm_entry", 19));
int ring0_init(void)
{
    if (g_r0_ok) return 0;
    g_r0_kvm = open("/dev/kvm", O_RDWR | O_CLOEXEC);
    if (g_r0_kvm < 0) { r0_log("[ring0] /dev/kvm 을 못 연다 (%s)\n", strerror(errno)); return -1; }
    g_r0_vm = ioctl(g_r0_kvm, KVM_CREATE_VM, 0);
    if (g_r0_vm < 0) { r0_log("[ring0] KVM_CREATE_VM 실패 (%s)\n", strerror(errno)); return -1; }
    g_r0_vcpu = ioctl(g_r0_vm, KVM_CREATE_VCPU, 0);
    if (g_r0_vcpu < 0) { r0_log("[ring0] KVM_CREATE_VCPU 실패 (%s)\n", strerror(errno)); return -1; }
    {   int sz = ioctl(g_r0_kvm, KVM_GET_VCPU_MMAP_SIZE, 0);
        g_r0_run = (struct kvm_run *)mmap(NULL, (size_t)sz, PROT_READ | PROT_WRITE, MAP_SHARED, g_r0_vcpu, 0);
        if (g_r0_run == MAP_FAILED) return -1; }
    {   /* CPUID = 호스트가 지원하는 값 그대로 (glibc ifunc 는 밖에서 이미 골랐다) */
        int n = 256; struct kvm_cpuid2 *cp = (struct kvm_cpuid2 *)calloc(1, sizeof *cp + n * sizeof(struct kvm_cpuid_entry2));
        cp->nent = (uint32_t)n;
        if (ioctl(g_r0_kvm, KVM_GET_SUPPORTED_CPUID, cp) < 0 || ioctl(g_r0_vcpu, KVM_SET_CPUID2, cp) < 0) {
            r0_log("[ring0] CPUID 설정 실패 (%s)\n", strerror(errno)); free(cp); return -1; }
        free(cp); }
    if (r0_build_pt() || r0_build_code()) { r0_log("[ring0] 페이지 표 · 코드 페이지 실패\n"); return -1; }
    g_r0_stack = (uint8_t *)mmap(NULL, R0_STACK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK | MAP_NORESERVE, -1, 0);
    if (g_r0_stack == MAP_FAILED) return -1;
    {   uint64_t gdt, idt, tss;
        struct kvm_sregs sr;
        if (r0_setup_vcpu(&gdt, &idt, &tss) || ioctl(g_r0_vcpu, KVM_GET_SREGS, &sr) < 0) return -1;
        struct kvm_segment cs = { .base = 0, .limit = 0xFFFFFFFFu, .selector = 0x08, .type = 11, .present = 1, .dpl = 0,
                                  .db = 0, .s = 1, .l = 1, .g = 1 };
        struct kvm_segment ds = { .base = 0, .limit = 0xFFFFFFFFu, .selector = 0x10, .type = 3, .present = 1, .dpl = 0,
                                  .db = 1, .s = 1, .l = 0, .g = 1 };
        sr.cs = cs; sr.ds = sr.es = sr.ss = sr.gs = sr.fs = ds;
        sr.fs.selector = 0; sr.gs.selector = 0;
        sr.fs.base = r0_host_fsbase(); sr.gs.base = 0;
        sr.tr = (struct kvm_segment){ .base = tss, .limit = 0x67, .selector = 0x18, .type = 11, .present = 1, .s = 0 };
        sr.ldt = (struct kvm_segment){ .unusable = 1 };
        sr.gdt.base = gdt; sr.gdt.limit = 4095; sr.idt.base = idt; sr.idt.limit = 4095;
        sr.cr0 = 0x80050033ull;                                  /* PG · AM · WP · NE · ET · MP · PE */
        sr.cr3 = g_r0_cr3_gpa;
        sr.cr4 = (1u << 5) | (1u << 7) | (1u << 9) | (1u << 10) | (1u << 16) | (1u << 18);   /* PAE · PGE · OSFXSR · OSXMMEXCPT · FSGSBASE · OSXSAVE */
        sr.efer = (1u << 0) | (1u << 8) | (1u << 10);            /* SCE · LME · LMA */
        if (ioctl(g_r0_vcpu, KVM_SET_SREGS, &sr) < 0) { r0_log("[ring0] SREGS 실패 (%s)\n", strerror(errno)); return -1; }
    }
    {   uint32_t lo, hi; __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
        struct kvm_xcrs x; memset(&x, 0, sizeof x); x.nr_xcrs = 1; x.xcrs[0].xcr = 0; x.xcrs[0].value = ((uint64_t)hi << 32) | lo;
        if (ioctl(g_r0_vcpu, KVM_SET_XCRS, &x) < 0) { r0_log("[ring0] XCR0 실패 (%s)\n", strerror(errno)); return -1; } }
    {   struct { struct kvm_msrs h; struct kvm_msr_entry e[5]; } m;
        memset(&m, 0, sizeof m); m.h.nmsrs = 5;
        m.e[0].index = 0xC0000081u; m.e[0].data = 0x08ull << 32;          /* STAR — syscall CS = 0x08 */
        m.e[1].index = 0xC0000082u; m.e[1].data = g_r0_lstar;             /* LSTAR */
        m.e[2].index = 0xC0000084u; m.e[2].data = 0x700u;                 /* FMASK — TF · IF · DF */
        m.e[3].index = 0xC0000101u; m.e[3].data = 0;                      /* GS_BASE */
        m.e[4].index = 0xC0000102u; m.e[4].data = 0;                      /* KERNEL_GS_BASE */
        if (ioctl(g_r0_vcpu, KVM_SET_MSRS, &m) != 5) { r0_log("[ring0] MSR 실패\n"); return -1; } }
    if (r0w_setup()) { r0_log("[ring0] 창 페이지 표 풀 실패\n"); return -1; }
    g_r0_rep_s   = jit_stats_ring0_period_s();
    g_r0_rep_cyc = g_r0_rep_s * 3000000000ull;
    if (g_r0_rep_s) r0_kvm_stats_init();    /* 보고가 할 준비는 여기서 — 보고 자리는 할당 금지 (r0_report) */
    if (r0_add_mapped_chunks()) { r0_log("[ring0] 쓰이는 1 TB 덩이가 %u 칸보다 많다\n", R0_NSLOT); return -1; }   /* 위에서 새로 잡은 페이지들 */
    g_r0_ok = 1;
    r0_log("[ring0] VM 섰다 — 1 TB 덩이 %u 칸 붙임 (최대 %u) · CR3 GPA %lx · 스택 %p\n",
                  g_r0_nslot, R0_NSLOT, (unsigned long)g_r0_cr3_gpa, (void *)g_r0_stack);
    return 0;
}

static void r0_dump_and_die(const char *why)
{
    struct kvm_regs r; struct kvm_sregs s;
    ioctl(g_r0_vcpu, KVM_GET_REGS, &r); ioctl(g_r0_vcpu, KVM_GET_SREGS, &s);
    r0_log("[ring0] ★★%s — rip=%llx rsp=%llx rax=%llx rdi=%llx rsi=%llx cr2=%llx exit=%u\n", why,
                  r.rip, r.rsp, r.rax, r.rdi, r.rsi, s.cr2, g_r0_run->exit_reason);
    if (r.rsp >= 8 && r0_hva2gpa(r.rsp) != ~0ull) {
        const uint64_t *f = (const uint64_t *)(uintptr_t)r.rsp;
        r0_log("[ring0]   스택 [rsp] %llx %llx %llx %llx %llx\n", (unsigned long long)f[0], (unsigned long long)f[1],
                      (unsigned long long)f[2], (unsigned long long)f[3], (unsigned long long)f[4]);
    }
    abort();
}

static inline uint64_t r0_rdtsc(void) { uint32_t lo, hi; __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi)); return ((uint64_t)hi << 32) | lo; }
/* KVM vCPU 통계 (KVM_GET_STATS_FD) — 커널 안에서 끝나는 exit(NPT 폴트 · PAUSE · CPUID …)는 우리 계수에 안 잡힌다.  보고 주기 델타.
 * ★준비(fd · 할당)는 VM 을 세울 때 한다 (r0_kvm_stats_init) — 보고 자리에서는 하지 않는다 (r0_report 머리말). */
static int g_r0_stfd = -1;
static struct kvm_stats_header g_r0_sth;
static uint8_t *g_r0_stdesc;
static uint64_t *g_r0_stval, *g_r0_stprev;
static size_t g_r0_stn;
static void r0_kvm_stats_init(void)
{
    {
        g_r0_stfd = ioctl(g_r0_vcpu, KVM_GET_STATS_FD, NULL);
        if (g_r0_stfd < 0) return;
        if (pread(g_r0_stfd, &g_r0_sth, sizeof g_r0_sth, 0) != (ssize_t)sizeof g_r0_sth) { g_r0_stfd = -1; return; }
        const size_t dsz = sizeof(struct kvm_stats_desc) + g_r0_sth.name_size;
        g_r0_stdesc = (uint8_t *)malloc(dsz * g_r0_sth.num_desc);
        if (pread(g_r0_stfd, g_r0_stdesc, dsz * g_r0_sth.num_desc, g_r0_sth.desc_offset) < 0) { g_r0_stfd = -1; return; }
        size_t tot = 0;
        for (uint32_t i = 0; i < g_r0_sth.num_desc; i++) { const struct kvm_stats_desc *d = (const struct kvm_stats_desc *)(g_r0_stdesc + i * dsz); tot += d->size; }
        g_r0_stn = tot; g_r0_stval = (uint64_t *)calloc(tot, 8); g_r0_stprev = (uint64_t *)calloc(tot, 8);
        if (!g_r0_stval || !g_r0_stprev) g_r0_stfd = -1;
    }
}
static void r0_kvm_stats(void)
{
    if (g_r0_stfd < 0) return;
    if (pread(g_r0_stfd, g_r0_stval, g_r0_stn * 8, g_r0_sth.data_offset) < 0) return;
    const size_t dsz = sizeof(struct kvm_stats_desc) + g_r0_sth.name_size;
    char b[480]; int o = 0;
    for (uint32_t i = 0; i < g_r0_sth.num_desc; i++) {
        const struct kvm_stats_desc *d = (const struct kvm_stats_desc *)(g_r0_stdesc + i * dsz);
        if ((d->flags & KVM_STATS_TYPE_MASK) != KVM_STATS_TYPE_CUMULATIVE || d->size != 1) continue;
        const uint64_t dv = g_r0_stval[d->offset / 8] - g_r0_stprev[d->offset / 8];
        if (dv && o < (int)sizeof b - 40) o += snprintf(b + o, sizeof b - (size_t)o, " %s=%llu", d->name, (unsigned long long)dv);
    }
    memcpy(g_r0_stprev, g_r0_stval, g_r0_stn * 8);
    r0_rlog("[ring0] Δ%llus KVM:%s\n", (unsigned long long)g_r0_rep_s, o ? b : " -");
}
/* 시스템콜 계수 보고 — JIT_STATS=ring0[:<초>] 일 때 그 주기마다 (밖, 시스템콜 자리에서) · 창 델타.  설계 §2.3 의 «무엇이 exit 가 되나» 의 실측.
 * ★★이것은 «아무» 안쪽 시스템콜 자리에서 돈다 — 안쪽 코드는 같은 스레드이고, 그 순간 malloc arena 락이나 stdio 락을
 *   쥔 채일 수 있다 (예: calloc 안의 mmap).  그래서 여기서는 할당도 stdio 도 락도 안 된다 — 쌓기(r0_rlog: vsnprintf 로
 *   정적 버퍼)와 시스템콜뿐.  실측 (2026-10-06): 첫 보고가 r0_kvm_stats 의 지연 calloc 을 했고, 그 자리가 안쪽 calloc
 *   (§ptw 첫 켜기)의 mmap 이면 같은 스레드가 자기 arena 락을 기다리며 멈췄다 — JIT 경계의 1 ms poll 이 있는 동안은 보고가
 *   거의 늘 락 없는 poll 자리에 떨어져 가려져 있었다. */

/* ── ★§r0-prof — R0_PROF=1: 링 0 VM 안의 표본기 (DESIGN-JIT-RING0 §5 완화 ③ · 2026-11-29).  perf 는 안을 KVM_RUN 하나로 보고 cycles:G 도
 *   게스트 RIP 를 못 준다.  1 ms 마다 밖의 스레드가 vCPU 스레드에 시그널 (SIGRTMIN+5 · SA_RESTART 없음) → KVM_RUN 이 EINTR → 그 자리의
 *   RIP (안의 주소 = 호스트 주소) 를 해시 표에 센다.  JIT_STATS=ring0:<초> 보고마다 상위 20 (`[r0prof] <rip> <수> (<천분율>)`) —
 *   `addr2line -f -e build/kvm-vmm <rip>` 로 읽는다 (낸 코드·스텁 페이지 주소는 안 풀린다).  첫 손님: TinyCore 느린 구간의 36 % 가
 *   r0_pf_entry (창 폴트 폭주 — §pse-split). ── */
static int g_r0p_on = -1;
static pthread_t g_r0p_vcpu;
#define R0P_N 16384u
static uint64_t g_r0p_key[R0P_N], g_r0p_cnt[R0P_N], g_r0p_tot;
static void r0p_sig(int s) { (void)s; }
static void *r0p_thread(void *a) { (void)a; struct timespec ts = { 0, 1000000 }; for (;;) { nanosleep(&ts, NULL); pthread_kill(g_r0p_vcpu, SIGRTMIN + 5); } return NULL; }
static void r0p_start(void)
{
    if (g_r0p_on >= 0) return;
    const char *e = getenv("R0_PROF"); g_r0p_on = (e && *e == '1');
    if (!g_r0p_on) return;
    struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_handler = r0p_sig; sigaction(SIGRTMIN + 5, &sa, NULL);   /* SA_RESTART 없음 → KVM_RUN 이 EINTR */
    g_r0p_vcpu = pthread_self();
    pthread_t th; pthread_create(&th, NULL, r0p_thread, NULL); pthread_detach(th);
}
static void r0p_note(uint64_t rip)
{
    uint64_t h = (rip * 0x9E3779B97F4A7C15ull) >> 50;   /* 14 비트 */
    for (unsigned i = 0; i < 64u; i++) {
        unsigned k = (unsigned)((h + i) & (R0P_N - 1u));
        if (g_r0p_key[k] == rip) { g_r0p_cnt[k]++; g_r0p_tot++; return; }
        if (!g_r0p_key[k]) { g_r0p_key[k] = rip; g_r0p_cnt[k] = 1; g_r0p_tot++; return; }
    }
}
static void r0p_report(void)
{
    if (!g_r0p_on || !g_r0p_tot) return;
    for (int t = 0; t < 20; t++) {
        unsigned best = R0P_N; uint64_t bc = 0;
        for (unsigned k = 0; k < R0P_N; k++) if (g_r0p_cnt[k] > bc) { bc = g_r0p_cnt[k]; best = k; }
        if (best == R0P_N) break;
        r0_rlog("[r0prof] %llx %llu (%llu/1000)\n", (unsigned long long)g_r0p_key[best], (unsigned long long)bc, (unsigned long long)(bc * 1000u / g_r0p_tot));
        g_r0p_cnt[best] = 0;
    }
    memset(g_r0p_key, 0, sizeof g_r0p_key); memset(g_r0p_cnt, 0, sizeof g_r0p_cnt); g_r0p_tot = 0;
}
static void r0_report(void)
{
    static uint64_t ph[512], pc[512], p_exit, p_sys, p_call, p_intr, p_in, p_t;
    unsigned top[8] = { 0 }; uint64_t tv[8] = { 0 };
    for (unsigned n = 0; n < 512u; n++) {
        const uint64_t d = g_r0_sys_hist[n] - ph[n];
        if (!d) continue;
        for (int k = 0; k < 8; k++) if (d > tv[k]) { for (int m = 7; m > k; m--) { tv[m] = tv[m - 1]; top[m] = top[m - 1]; } tv[k] = d; top[k] = n; break; }
    }
    char b[400]; int o = 0;
    for (int k = 0; k < 8 && tv[k]; k++)
        o += snprintf(b + o, sizeof b - (size_t)o, " %u:%llu(%llu사이클)", top[k], (unsigned long long)tv[k],
                      (unsigned long long)((g_r0_sys_cyc[top[k]] - pc[top[k]]) / tv[k]));
    const uint64_t now = r0_rdtsc(), dt = p_t ? now - p_t : 0, din = g_r0_cyc_in - p_in;
    r0_rlog("[ring0] Δ%llus exit %llu · 시그널(EINTR) %llu · 시스템콜 %llu · 진입 %llu · VM 안 %llu %% · 번호:수(밖 평균)%s\n",
           (unsigned long long)g_r0_rep_s, (unsigned long long)(g_r0_nexit - p_exit), (unsigned long long)(g_r0_nintr - p_intr),
           (unsigned long long)(g_r0_nsys - p_sys), (unsigned long long)(g_r0_ncall - p_call),
           (unsigned long long)(dt ? din * 100u / dt : 0), o ? b : " -");
    p_intr = g_r0_nintr; p_in = g_r0_cyc_in; p_t = now;
    r0_kvm_stats();
    memcpy(ph, g_r0_sys_hist, sizeof ph); memcpy(pc, g_r0_sys_cyc, sizeof pc);
    p_exit = g_r0_nexit; p_sys = g_r0_nsys; p_call = g_r0_ncall;
    r0p_report();   /* §r0-prof */
}
/* ★정본 (2026-10-03) — JIT 는 링 0 VM 안에서 돈다 (run.c `jit_step`).  JIT_RING0=0 이면 밖 (대조축).  첫 질문에 VM 을 세운다.
 *   못 세우면(/dev/kvm 없음 · 중첩 KVM 없음 등) 크게 알리고 밖에서 — 창도 따라 꺼진다 (mmu.c `win_init`). */
int ring0_enabled(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("JIT_RING0");
        on = (e && e[0] == '0') ? 0 : 1;
        {   extern BOOLEAN g_vm_soft;                /* §soft — no hypervisor for the runtime VM either */
            if (g_vm_soft) on = 0; }
        if (on && ring0_init()) { r0_log("[ring0] ★★VM 을 못 세웠다 — JIT 는 밖에서 돈다 (창도 끈다)\n"); on = 0; }
        if (on) r0_log("[ring0] JIT 를 링 0 VM 안에서 돈다 (정본 · JIT_RING0=0 이면 밖)\n");
    }
    return on;
}

/* 안에서 fn(arg) 를 부르고 돌아온다.  돌아올 때까지 시스템콜은 밖이 대신한다. */
uint64_t ring0_call(uint64_t (*fn)(uint64_t), uint64_t arg)
{
    struct kvm_regs r;
    static uint8_t xs[4096] __attribute__((aligned(64)));
    if (!g_r0_ok) abort();
    g_r0_ncall++;
    {   uint32_t lo, hi; __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
        memset(xs, 0, sizeof xs);
        __asm__ volatile("xsave %0" : "+m"(xs) : "a"(lo), "d"(hi) : "memory");
        struct kvm_xsave kx; memcpy(kx.region, xs, sizeof kx.region);
        if (ioctl(g_r0_vcpu, KVM_SET_XSAVE, &kx) < 0) r0_dump_and_die("XSAVE 싣기 실패"); }
    {   struct { struct kvm_msrs h; struct kvm_msr_entry e[3]; } m;
        uint32_t lo, hi; __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
        memset(&m, 0, sizeof m); m.h.nmsrs = 3;
        m.e[0].index = 0x10u; m.e[0].data = ((uint64_t)hi << 32) | lo;   /* TSC — 오프셋 ≈ 0 */
        m.e[1].index = 0xC0000100u; m.e[1].data = r0_host_fsbase();      /* FS_BASE = 이 스레드 TLS */
        m.e[2].index = 0xC0000101u; m.e[2].data = g_win_gs_cur;          /* GS_BASE = 지금 모드의 창 (§ring0 B2, mmu.c) */
        ioctl(g_r0_vcpu, KVM_SET_MSRS, &m); }
    memset(&r, 0, sizeof r);
    r.rip = g_r0_entry; r.rdi = (uint64_t)(uintptr_t)fn; r.rsi = arg;
    r.rsp = ((uint64_t)(uintptr_t)g_r0_stack + R0_STACK) & ~15ull;
    r.rflags = 0x2;
    if (ioctl(g_r0_vcpu, KVM_SET_REGS, &r) < 0) r0_dump_and_die("REGS 실패");
    g_r0_in = 1; g_r0_tlb_stale = 0;
    r0p_start();   /* §r0-prof */
    for (;;) {
        const uint64_t tr0 = r0_rdtsc();
        const int rr = ioctl(g_r0_vcpu, KVM_RUN, 0);
        g_r0_cyc_in += r0_rdtsc() - tr0;
        if (rr < 0) {
            if (errno == EINTR || errno == EAGAIN) {
                g_r0_nintr++;
                if (g_r0p_on > 0) { struct kvm_regs pr_; if (ioctl(g_r0_vcpu, KVM_GET_REGS, &pr_) == 0) r0p_note(pr_.rip); }   /* §r0-prof */
                continue; }
            r0_log("[ring0] KVM_RUN 실패 errno=%d (%s) exit_reason=%u\n", errno, strerror(errno), g_r0_run->exit_reason);
#ifdef KVM_EXIT_MEMORY_FAULT
            if (g_r0_run->exit_reason == KVM_EXIT_MEMORY_FAULT)
                r0_log("[ring0]   메모리 폴트 gpa=%llx size=%llx\n", (unsigned long long)g_r0_run->memory_fault.gpa,
                              (unsigned long long)g_r0_run->memory_fault.size);
#endif
            r0_dump_and_die("KVM_RUN");
        }
        g_r0_nexit++;
        if (g_r0_run->exit_reason == KVM_EXIT_IO && g_r0_run->io.direction == KVM_EXIT_IO_OUT) {
            const unsigned port = g_r0_run->io.port;
            if (port == R0_PORT_SYSCALL) {
                ioctl(g_r0_vcpu, KVM_GET_REGS, &r);
                const long nr = (long)r.rax;
                long ret;
                g_r0_nsys++;
                if (nr == SYS_clone || nr == SYS_clone3 || nr == SYS_fork || nr == SYS_vfork || nr == SYS_rt_sigreturn) {
                    r0_log("[ring0] ★★안에서 못 하는 시스템콜 %ld (스레드·시그널 복귀) — 멈춘다\n", nr);
                    r0_dump_and_die("시스템콜");
                }
                if (nr == SYS_arch_prctl && (r.rdi == ARCH_SET_FS || r.rdi == ARCH_GET_FS)) {
                    struct kvm_sregs s; ioctl(g_r0_vcpu, KVM_GET_SREGS, &s);
                    if (r.rdi == ARCH_SET_FS) { s.fs.base = r.rsi; ioctl(g_r0_vcpu, KVM_SET_SREGS, &s); }
                    else *(unsigned long *)(uintptr_t)r.rsi = s.fs.base;
                    ret = 0;
                } else {
                    const uint64_t t0 = r0_rdtsc();
                    ret = r0_raw_syscall(nr, (long)r.rdi, (long)r.rsi, (long)r.rdx, (long)r.r10, (long)r.r8, (long)r.r9);
                    const uint64_t t1 = r0_rdtsc();
                    if (nr >= 0 && nr < 512) { g_r0_sys_hist[nr]++; g_r0_sys_cyc[nr] += t1 - t0; }
                    if (g_r0_rep_cyc && t1 - g_r0_rep_tsc > g_r0_rep_cyc) { if (g_r0_rep_tsc) r0_report(); g_r0_rep_tsc = t1; }
                }
                r.rax = (uint64_t)ret; r.rip = r.rcx; r.rflags = r.r11;
                ioctl(g_r0_vcpu, KVM_SET_REGS, &r);
                continue;
            }
            if (port == R0_PORT_RETURN) {
                ioctl(g_r0_vcpu, KVM_GET_REGS, &r);
                struct kvm_xsave kx;
                if (ioctl(g_r0_vcpu, KVM_GET_XSAVE, &kx) == 0) {        /* FPU 상태를 밖으로 */
                    uint32_t lo, hi; __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
                    memcpy(xs, kx.region, sizeof xs);
                    __asm__ volatile("xrstor %0" : : "m"(xs), "a"(lo), "d"(hi) : "memory");
                }
                g_r0_in = 0;
                return r.rax;
            }
            if (port == R0_PORT_EXC) {
                ioctl(g_r0_vcpu, KVM_GET_REGS, &r);
                const unsigned vec = (unsigned)(r.rax & 0xFFu);
                const uint64_t *st = (const uint64_t *)(uintptr_t)r.rsp;     /* [0] = 원래 rax · 그 위 = CPU 프레임 */
                const int has_err = (vec == 8 || (vec >= 10 && vec <= 14) || vec == 17 || vec == 21 || vec == 29 || vec == 30);
                const uint64_t *fr = st + 1 + (has_err ? 1 : 0);            /* rip · cs · rflags · rsp · ss */
                if (vec == 14) {                                              /* 게으른 거울 — 빈 덩이면 붙이고 그 명령을 다시 */
                    struct kvm_sregs sx; ioctl(g_r0_vcpu, KVM_GET_SREGS, &sx);
                    const uint64_t c = sx.cr2 >> R0_CHUNK_SHIFT;
                    if (c < R0_NCHUNK && !g_r0_chunk_slot[c] && r0_add_chunk(c) == 0) {
                        g_r0_nlazy++;
                        r.rax = st[0]; r.rip = fr[0]; r.rflags = fr[2]; r.rsp = fr[3];
                        ioctl(g_r0_vcpu, KVM_SET_REGS, &r);
                        continue;
                    }
                    {   struct kvm_translation tr; memset(&tr, 0, sizeof tr); tr.linear_address = sx.cr2;
                        ioctl(g_r0_vcpu, KVM_TRANSLATE, &tr);
                        const uint64_t pe = g_r0_pml4[(sx.cr2 >> 39) & 511u];
                        r0_log("[ring0]   진단: 덩이칸=%u pml4e=%llx · KVM_TRANSLATE valid=%u gpa=%llx · cr3=%llx cr4=%llx efer=%llx\n",
                               (unsigned)g_r0_chunk_slot[c], (unsigned long long)pe, (unsigned)tr.valid, (unsigned long long)tr.physical_address,
                               (unsigned long long)sx.cr3, (unsigned long long)sx.cr4, (unsigned long long)sx.efer);
                        if (pe & 1u) { const uint64_t *pd = g_r0_pdpt + ((g_r0_chunk_slot[c] - 1u) * 2u + ((sx.cr2 >> 39) & 1u)) * 512u;
                            r0_log("[ring0]   pdpte=%llx\n", (unsigned long long)pd[(sx.cr2 >> 30) & 511u]); } }
                    {   struct { struct kvm_cpuid2 h; struct kvm_cpuid_entry2 e[256]; } cp; memset(&cp, 0, sizeof cp); cp.h.nent = 256;
                        if (ioctl(g_r0_vcpu, KVM_GET_CPUID2, &cp) == 0)
                            for (unsigned i = 0; i < cp.h.nent; i++) {
                                if (cp.e[i].function == 0x80000008u) r0_log("[ring0]   guest CPUID 80000008 eax=%x (물리 %u 비트)\n", cp.e[i].eax, cp.e[i].eax & 0xFF);
                                if (cp.e[i].function == 0x80000001u) r0_log("[ring0]   guest CPUID 80000001 edx=%x (1GB 페이지 %u)\n", cp.e[i].edx, (cp.e[i].edx >> 26) & 1u);
                            } }
                    r0_log("[ring0] ★★안에서 #PF cr2=%llx err=%llx rip=%llx (덩이 %llu · 칸 %u/%u)\n", (unsigned long long)sx.cr2,
                           (unsigned long long)st[1], (unsigned long long)fr[0], (unsigned long long)c, g_r0_nslot, R0_NSLOT);
                    {   extern void jit_crash_dump(const void *rip);   /* 폴트 자리가 블록·proc 이면 그 전체 바이트 */
                        struct kvm_regs rr_;
                        if (ioctl(g_r0_vcpu, KVM_GET_REGS, &rr_) == 0)
                            r0_log("[ring0]   rax=%llx rbx=%llx rcx=%llx rdx=%llx rsi=%llx rdi=%llx rbp=%llx r8=%llx r9=%llx r10=%llx r11=%llx r12=%llx r13=%llx r14=%llx r15=%llx\n",
                                   rr_.rax, rr_.rbx, rr_.rcx, rr_.rdx, rr_.rsi, rr_.rdi, rr_.rbp, rr_.r8, rr_.r9, rr_.r10, rr_.r11, rr_.r12, rr_.r13, rr_.r14, rr_.r15);
                        jit_crash_dump((const void *)(uintptr_t)fr[0]);
                        {   /* 끊긴 자리의 스택 위 여섯 칸 — 스텁·proc 이면 [rsp] 가 부른 자리의 반환 주소다 · 그 자리도 덤프 */
                            const uint64_t *sp_ = (const uint64_t *)(uintptr_t)fr[3];
                            r0_log("[ring0]   [rsp=%llx] %llx %llx %llx %llx %llx %llx\n", (unsigned long long)fr[3],
                                   (unsigned long long)sp_[0], (unsigned long long)sp_[1], (unsigned long long)sp_[2],
                                   (unsigned long long)sp_[3], (unsigned long long)sp_[4], (unsigned long long)sp_[5]);
                            r0_log("[ring0]   [rsp] 의 자리:\n");
                            jit_crash_dump((const void *)(uintptr_t)sp_[0]); }
                        { extern void jit_crash_dump_blkring(void); jit_crash_dump_blkring(); } }
                    r0_dump_and_die("#PF");
                }
                r0_log("[ring0] ★★안에서 예외 벡터 %u — rip=%llx rflags=%llx rsp=%llx%s\n", vec, (unsigned long long)fr[0],
                       (unsigned long long)fr[2], (unsigned long long)fr[3], has_err ? " (오류 코드 있음)" : "");
                {   struct kvm_sregs sg_; if (ioctl(g_r0_vcpu, KVM_GET_SREGS, &sg_) == 0)
                        r0_log("[ring0]   GS base=%llx FS base=%llx\n", (unsigned long long)sg_.gs.base, (unsigned long long)sg_.fs.base); }
                {   const uint8_t *p_ = (const uint8_t *)(uintptr_t)fr[0];   /* 폴트 자리 바이트 (VM 은 프로세스 주소를 그대로 비춘다) */
                    r0_log("[ring0]   바이트@rip-16: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x | "
                           "%02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
                           p_[-16], p_[-15], p_[-14], p_[-13], p_[-12], p_[-11], p_[-10], p_[-9], p_[-8], p_[-7], p_[-6], p_[-5], p_[-4], p_[-3], p_[-2], p_[-1],
                           p_[0], p_[1], p_[2], p_[3], p_[4], p_[5], p_[6], p_[7], p_[8], p_[9], p_[10], p_[11], p_[12], p_[13], p_[14], p_[15]); }
                r0_dump_and_die("예외");
            }
        }
        if (g_r0_run->exit_reason == KVM_EXIT_HLT) r0_dump_and_die("HLT (스텁 뒤 hlt — 예기치 않은 흐름)");
        if (g_r0_run->exit_reason == KVM_EXIT_SHUTDOWN) r0_dump_and_die("SHUTDOWN (삼중 폴트)");
        if (g_r0_run->exit_reason == KVM_EXIT_FAIL_ENTRY)
            { r0_log("[ring0] 진입 실패 사유 %llx\n", (unsigned long long)g_r0_run->fail_entry.hardware_entry_failure_reason); r0_dump_and_die("FAIL_ENTRY"); }
        r0_log("[ring0] 모르는 exit %u\n", g_r0_run->exit_reason);
        r0_dump_and_die("exit");
    }
}

/* ── B1.0 자체 시험 ───────────────────────────────────────────────────────────────────────────── */
static uint64_t r0_test_fn(uint64_t arg)
{
    char *p = (char *)malloc(256);
    double x = sqrt(2.0) * (double)arg;                                  /* SSE */
    int n = snprintf(p, 256, "arg=%lu sqrt=%.6f", (unsigned long)arg, x);
    char buf[64] = { 0 };
    int fd = open("/proc/self/stat", O_RDONLY);
    ssize_t rd = fd >= 0 ? read(fd, buf, sizeof buf - 1) : -1;
    if (fd >= 0) close(fd);
    uint64_t h = 1469598103934665603ull;
    for (int i = 0; i < n; i++) h = (h ^ (uint8_t)p[i]) * 1099511628211ull;
    r0_log("[ring0] 안에서: «%s» · /proc/self/stat %ld B · pid %d\n", p, (long)rd, (int)getpid());
    free(p);
    return h ^ (uint64_t)(rd > 0);
}
static uint64_t r0_bench_fn(uint64_t iters)
{
    uint32_t lo, hi; __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    const uint64_t t0 = ((uint64_t)hi << 32) | lo;
    for (uint64_t i = 0; i < iters; i++) (void)syscall(SYS_getppid);
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return (((uint64_t)hi << 32) | lo) - t0;
}
static uint64_t r0_clock_fn(uint64_t arg)
{
    struct timespec ts; (void)arg;
    clock_gettime(CLOCK_MONOTONIC, &ts);                                 /* vDSO (vvar 페이지) */
    return (uint64_t)ts.tv_sec;
}
static uint64_t r0_compute_fn(uint64_t n)                               /* ④ 순수 연산 (레지스터만) */
{
    uint64_t t0 = r0_rdtsc(), x = 88172645463325252ull, acc = 0;
    for (uint64_t i = 0; i < n; i++) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; acc += x & 0xFF; }
    __asm__ volatile("" : : "r"(acc));
    return r0_rdtsc() - t0;
}
static uint8_t *g_r0_big;
static uint64_t r0_tlbmiss_fn(uint64_t n)                               /* ⑤ 256 MB 무작위 접근 (4 KB 페이지) */
{
    uint64_t t0 = r0_rdtsc(), x = 2463534242ull, acc = 0;
    for (uint64_t i = 0; i < n; i++) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; acc += g_r0_big[(x & ((256ull << 20) - 1)) & ~63ull]; }
    __asm__ volatile("" : : "r"(acc));
    return r0_rdtsc() - t0;
}
/* ⑥ 의존 로드 지연 — L1 안 4 KB 사슬 (값 = 다음 자리).  [rsi] · [rsi + 변위] · gs:[rsi] (DESIGN-JIT-RING0 §6 창 기준).
 *   세 루프를 기계어로 굽는다 (변위 = 실행 시점의 버퍼 주소): rcx = 횟수 · rsi = 시작 → L: mov rsi,<자리> ; dec rcx ; jnz L ; ret */
static uint64_t *g_r0_off, *g_r0_abs;                                   /* 오프셋 사슬 (MAP_32BIT) · 절대 포인터 사슬 */
static uint8_t  *g_r0_lat_code;
typedef uint64_t (*r0_lat_t)(uint64_t start, uint64_t n);
static r0_lat_t g_r0_lat[3];
static void r0_lat_build(void)
{
    g_r0_off = (uint64_t *)mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
    g_r0_abs = (uint64_t *)r0_page(4096);
    g_r0_lat_code = (uint8_t *)mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    unsigned perm[512]; uint64_t x = 88172645463325252ull;
    for (unsigned k = 0; k < 512u; k++) perm[k] = k;
    for (unsigned k = 511u; k > 0; k--) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; unsigned j = (unsigned)(x % (k + 1u)); unsigned t = perm[k]; perm[k] = perm[j]; perm[j] = t; }
    for (unsigned k = 0; k < 512u; k++) {                                /* 한 바퀴 순환 */
        const unsigned a = perm[k], b = perm[(k + 1u) & 511u];
        g_r0_off[a] = (uint64_t)b * 8u;
        g_r0_abs[a] = (uint64_t)(uintptr_t)&g_r0_abs[b];
    }
    const uint32_t disp = (uint32_t)(uintptr_t)g_r0_off;
    for (unsigned v = 0; v < 3u; v++) {
        uint8_t *q = g_r0_lat_code + v * 64u, *L;
        *q++ = 0x48; *q++ = 0x89; *q++ = 0xF1;                          /* mov rcx, rsi */
        *q++ = 0x48; *q++ = 0x89; *q++ = 0xFE;                          /* mov rsi, rdi */
        L = q;
        if (v == 0) { *q++ = 0x48; *q++ = 0x8B; *q++ = 0x36; }          /* mov rsi, [rsi] */
        if (v == 1) { *q++ = 0x48; *q++ = 0x8B; *q++ = 0xB6; memcpy(q, &disp, 4); q += 4; }   /* mov rsi, [rsi + disp32] */
        if (v == 2) { *q++ = 0x65; *q++ = 0x48; *q++ = 0x8B; *q++ = 0x36; }                    /* mov rsi, gs:[rsi] */
        *q++ = 0x48; *q++ = 0xFF; *q++ = 0xC9;                          /* dec rcx */
        *q++ = 0x75; *q = (uint8_t)(L - (q + 1)); q++;                  /* jnz L */
        *q++ = 0x48; *q++ = 0x89; *q++ = 0xF0;                          /* mov rax, rsi */
        *q++ = 0xC3;
        g_r0_lat[v] = (r0_lat_t)(void *)(g_r0_lat_code + v * 64u);
    }
}
#define R0_LAT_N 100000000ull
static uint64_t r0_lat_in(uint64_t v)                                   /* 안: GS base = 오프셋 사슬 (wrgsbase) */
{
    __asm__ volatile("wrgsbase %0" : : "r"((uint64_t)(uintptr_t)g_r0_off));
    const uint64_t start = (v == 0) ? (uint64_t)(uintptr_t)&g_r0_abs[0] : 0;
    const uint64_t t0 = r0_rdtsc();
    (void)g_r0_lat[v](start, R0_LAT_N);
    const uint64_t t1 = r0_rdtsc();
    __asm__ volatile("wrgsbase %0" : : "r"(0ull));
    return t1 - t0;
}
static uint64_t r0_lat_out(uint64_t v)                                  /* 밖: GS base = arch_prctl */
{
    syscall(SYS_arch_prctl, ARCH_SET_GS, (unsigned long)(uintptr_t)g_r0_off);
    const uint64_t start = (v == 0) ? (uint64_t)(uintptr_t)&g_r0_abs[0] : 0;
    const uint64_t t0 = r0_rdtsc();
    (void)g_r0_lat[v](start, R0_LAT_N);
    const uint64_t t1 = r0_rdtsc();
    syscall(SYS_arch_prctl, ARCH_SET_GS, 0ul);
    return t1 - t0;
}
/* ⑦ VM 안 창 폴트 — 빈 창 페이지를 읽으면 #PF → 시험 처리기가 버퍼를 붙이고 다시 → 값 · 떼고 다시 읽기로 폴트 왕복 비용 */
static uint8_t *g_r0_tbuf;
static uint64_t g_r0_tfaults;
static int r0_test_hook(r0_frame_t *f, uint64_t cr2)
{
    (void)f;
    if (cr2 < r0_win_base(0) || cr2 >= r0_win_base(0) + (4ull << 30)) return 1;
    const uint32_t lpg = (uint32_t)((cr2 - r0_win_base(0)) >> 12);
    g_r0_tfaults++;
    return r0_win_map(0, lpg, g_r0_tbuf + (lpg & 15u) * 4096u, 1);
}
static uint64_t r0_win_test_fn(uint64_t n)
{
    volatile uint64_t *w = (volatile uint64_t *)(uintptr_t)r0_win_base(0);
    uint64_t sum = 0;
    for (unsigned i = 0; i < 16u; i++) sum += w[(i * 4096u + 8u) / 8u];        /* 첫 접근 16 번 = 폴트 16 번 */
    const uint64_t t0 = r0_rdtsc();
    for (uint64_t i = 0; i < n; i++) { r0_win_unmap(0, 3); sum += w[(3u * 4096u + 8u) / 8u]; }   /* 떼고 다시 = 폴트 왕복 */
    const uint64_t t1 = r0_rdtsc();
    return (sum << 32) | ((t1 - t0) / (n ? n : 1));
}
void ring0_selftest(void)
{
    if (ring0_init()) { r0_log("[ring0] 자체 시험: VM 을 못 세웠다\n"); return; }
    const uint64_t out_native = r0_test_fn(12345);
    const uint64_t s0 = g_r0_nsys;
    const uint64_t out_vm = ring0_call(r0_test_fn, 12345);
    r0_log("[ring0] 자체 시험 ① 결과 %s (밖 %lx · 안 %lx) · 안의 시스템콜 %lu\n",
                  out_native == out_vm ? "같다" : "★다르다", (unsigned long)out_native, (unsigned long)out_vm, (unsigned long)(g_r0_nsys - s0));
    {   const uint64_t N = 20000;
        const uint64_t c_out = r0_bench_fn(N), c_in = ring0_call(r0_bench_fn, N);
        r0_log("[ring0] 자체 시험 ② getppid %lu 번: 밖 %lu 사이클/번 · 안(전달) %lu 사이클/번\n",
                      (unsigned long)N, (unsigned long)(c_out / N), (unsigned long)(c_in / N)); }
    {   const uint64_t a = r0_clock_fn(0), b = ring0_call(r0_clock_fn, 0);
        r0_log("[ring0] 자체 시험 ③ vDSO clock_gettime: 밖 %lu s · 안 %lu s\n", (unsigned long)a, (unsigned long)b); }
    {   const uint64_t N = 200000000ull;
        const uint64_t a = r0_compute_fn(N), b = ring0_call(r0_compute_fn, N), a2 = r0_compute_fn(N), b2 = ring0_call(r0_compute_fn, N);
        r0_log("[ring0] 자체 시험 ④ 순수 연산 2 억 번: 밖 %llu · %llu M사이클 · 안 %llu · %llu M사이클\n",
               (unsigned long long)(a >> 20), (unsigned long long)(a2 >> 20), (unsigned long long)(b >> 20), (unsigned long long)(b2 >> 20)); }
    {   g_r0_big = (uint8_t *)mmap(NULL, 256ull << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        memset(g_r0_big, 1, 256ull << 20);
        const uint64_t N = 20000000ull;
        const uint64_t a = r0_tlbmiss_fn(N), b = ring0_call(r0_tlbmiss_fn, N), a2 = r0_tlbmiss_fn(N), b2 = ring0_call(r0_tlbmiss_fn, N);
        r0_log("[ring0] 자체 시험 ⑤ 256 MB 무작위 2 천만 번: 밖 %llu · %llu 사이클/번 · 안 %llu · %llu 사이클/번\n",
               (unsigned long long)(a / N), (unsigned long long)(a2 / N), (unsigned long long)(b / N), (unsigned long long)(b2 / N)); }
    {   static const char *nm[3] = { "[rsi]", "[rsi+변위]", "gs:[rsi]" };
        r0_lat_build();
        for (unsigned v = 0; v < 3u; v++) {
            uint64_t o1 = r0_lat_out(v), i1 = ring0_call(r0_lat_in, v), o2 = r0_lat_out(v), i2 = ring0_call(r0_lat_in, v);
            r0_log("[ring0] 자체 시험 ⑥ 의존 로드 %-12s 밖 %.3f · %.3f · 안 %.3f · %.3f 사이클/로드\n", nm[v],
                   (double)o1 / R0_LAT_N, (double)o2 / R0_LAT_N, (double)i1 / R0_LAT_N, (double)i2 / R0_LAT_N);
        } }
    {   g_r0_tbuf = (uint8_t *)r0_page(16u * 4096u);
        for (unsigned i = 0; i < 16u; i++) ((uint64_t *)(g_r0_tbuf + i * 4096u))[1] = 1000u + i;
        r0_add_mapped_chunks();
        g_r0_pf_hook = (int (*)(void *, uint64_t))r0_test_hook;
        const uint64_t N = 100000u, r = ring0_call(r0_win_test_fn, N);
        g_r0_pf_hook = NULL;
        const uint64_t want = (1000u * 16u + 120u) + N * 1003u;           /* 첫 16 번 합 + 다시 읽기 N 번 */
        r0_log("[ring0] 자체 시험 ⑦ VM 안 창 폴트: 값 %s (합 하위 32 = %llx, 기대 %llx) · 폴트 %llu 번 · 떼고 다시 읽기 %llu 사이클/번 (안 #PF → C → iretq)\n",
               ((r >> 32) & 0xFFFFFFFFull) == (want & 0xFFFFFFFFull) ? "맞다" : "★틀리다", (unsigned long long)(r >> 32),
               (unsigned long long)(want & 0xFFFFFFFFull), (unsigned long long)g_r0_tfaults, (unsigned long long)(r & 0xFFFFFFFFull)); }
    r0_log("[ring0] 자체 시험 끝 — exit %lu · 시스템콜 전달 %lu · 게으른 거울 %lu · 덩이 %u 칸\n", (unsigned long)g_r0_nexit,
           (unsigned long)g_r0_nsys, (unsigned long)g_r0_nlazy, g_r0_nslot);
}
