/*
 * host/win/cpu_pin_win.c — §vcpu-pin on Windows (host/cpu_pin.c's peer): the vCPU thread gets a core of its own.
 *
 * Same rule as Linux: VCPU_PIN unset/auto = pin when the process may use 3+ cores (vCPU = the last one) · 0 = off ·
 * <n> = core n.  The other threads go to the remaining cores; threads the libraries create later (SDL · WASAPI · x264 …)
 * get the process mask, so a keeper thread sweeps the process's threads once a second (Toolhelp snapshot).
 *
 * Measured (11-26, Ryzen 3 2200G · 4 cores · ring-0 VM on WHPX · DOOM2 demo3): not pinned 614–618 realtics, the vCPU
 * wandering over all four cores ~30 % each · pinned by hand (PowerShell) 568–585 — the vCPU thread is code-supply bound
 * (L2 per core), and each move lands it on a cold L2.
 */
#include <windows.h>
#include <tlhelp32.h>
#include <stdlib.h>
#include <string.h>
void serial_printf(const char *fmt, ...);   /* tools/serial.h — not included: efi.h types clash with <windows.h> */
#include "host/cpu_pin.h"

static DWORD     g_pin_vtid;              /* 0 = off */
static DWORD_PTR g_pin_orig, g_pin_others;
static int       g_pin_core = -1;
/* §wheel-core (12-19) — the timer wheel gets a core of its own too, and no other thread of ours keeps it as its IDEAL core.
 *   DOS Cirrus Doom2 HYBRID: sound AND picture stopped together for 50–700 ms, a few times a run, depending on what else the PC
 *   was doing.  WPR (CPU scheduling): the audio worker (priority 13) was woken on time, but sat READY for 80–180 ms.  Its ideal
 *   core was the one the TIME_CRITICAL wheel was spinning on (§win-timer-spin · 15 > 13, never preempted), and the other cores ran
 *   Defender etc. at priority 8–9 without ever going idle — Windows queues a woken thread at its ideal core and does not take
 *   another core's lower thread for it; other cores only take it when they run out of work.  The present tick stalled the same
 *   way.  Wheel pinned + every other thread's ideal core moved off it → a woken worker preempts the lower thread at its own ideal.
 *   WIN_WHEEL_CORE=0 = as before. */
static volatile DWORD g_pin_wtid;         /* the wheel thread (host_wheel_thread_register) */
static int       g_pin_wcore = -1;        /* -1 = §wheel-core off */
static DWORD_PTR g_pin_rest;              /* g_pin_others minus the wheel core: ideal cores for the rest */
void host_wheel_thread_register(void) { g_pin_wtid = GetCurrentThreadId(); }

static unsigned pin_sweep(void)
{
    const DWORD me = GetCurrentProcessId();
    HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    unsigned moved = 0;
    if (s == INVALID_HANDLE_VALUE) return 0;
    THREADENTRY32 te; te.dwSize = sizeof te;
    for (BOOL ok = Thread32First(s, &te); ok; ok = Thread32Next(s, &te)) {
        if (te.th32OwnerProcessID != me || te.th32ThreadID == g_pin_vtid) continue;
        HANDLE h = OpenThread(THREAD_SET_INFORMATION | THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
        if (!h) continue;
        if (g_pin_wcore >= 0 && te.th32ThreadID == g_pin_wtid) {          /* §wheel-core */
            const DWORD_PTR wm = (DWORD_PTR)1 << g_pin_wcore, old = SetThreadAffinityMask(h, wm);
            if (old && old != wm) moved++;
            CloseHandle(h);
            continue;
        }
        const DWORD_PTR old = SetThreadAffinityMask(h, g_pin_others);
        if (old && old != g_pin_others) moved++;
        if (g_pin_wcore >= 0) {                                              /* §wheel-core — ideal off the wheel's core */
            PROCESSOR_NUMBER ip;
            if (GetThreadIdealProcessorEx(h, &ip) && (ip.Number == (BYTE)g_pin_wcore || ip.Number == (BYTE)g_pin_core)) {
                static unsigned rr;
                int pick = -1;
                for (int k = 0, n = 8 * (int)sizeof(DWORD_PTR); k < n && pick < 0; k++) {
                    const int c = (int)((rr + (unsigned)k) % (unsigned)n);
                    if ((g_pin_rest >> c) & 1) pick = c;
                }
                rr = (unsigned)pick + 1;
                if (pick >= 0) SetThreadIdealProcessor(h, (DWORD)pick);
            }
        }
        CloseHandle(h);
    }
    CloseHandle(s);
    return moved;
}

static DWORD WINAPI pin_keeper(LPVOID arg)
{
    (void)arg;
    for (;;) { pin_sweep(); Sleep(1000); }
    return 0;
}

void host_vcpu_pin_start(void)
{
    const char *v = getenv("VCPU_PIN");
    DWORD_PTR sys = 0;
    if (!GetProcessAffinityMask(GetCurrentProcess(), &g_pin_orig, &sys) || !g_pin_orig) return;
    int n = 0, last = -1;
    for (int i = 0; i < (int)(8 * sizeof(DWORD_PTR)); i++) if (g_pin_orig & ((DWORD_PTR)1 << i)) { n++; last = i; }
    if (v && strcmp(v, "0") == 0) { serial_printf("[pin] VCPU_PIN=0 — 코어 고정 끔\n"); return; }
    if (v && *v && strcmp(v, "auto") != 0) {
        const int c = atoi(v);
        if (c < 0 || c >= (int)(8 * sizeof(DWORD_PTR)) || !(g_pin_orig & ((DWORD_PTR)1 << c)) || n < 2) {
            serial_printf("[pin] VCPU_PIN=%a — 쓸 수 있는 코어가 아니다 (쓸 수 있는 %u 개) — 끔\n", v, (unsigned long long)n);
            return;
        }
        g_pin_core = c;
    } else {
        if (n < 3) { serial_printf("[pin] 쓸 수 있는 코어 %u 개 — 3 개 미만이라 고정 안 함\n", (unsigned long long)n); return; }
        g_pin_core = last;
    }
    g_pin_others = g_pin_orig & ~((DWORD_PTR)1 << g_pin_core);
    /* ★§pin-order (12-07) — 나머지 스레드를 «먼저» 그 코어에서 뺀다 (리눅스 cpu_pin.c 와 같은 순서).  거꾸로였을 때 XP 판에서
     *   게스트 시작 전 2–5 s 멈춤 (검은 화면 — 사용자가 봄 · HYBRID 판 9 개 중 5 개 · 이 함수 안에서 · `[boot-t] pre-guest: vcpu pinned`
     *   로 잼) → 순서를 바꾼 뒤 6 판 모두 ~80 ms.  추정 기전: 그 코어에 TIME_CRITICAL 로 도는 스레드 (타이머 휠 §win-timer-spin) 가
     *   있으면 보통 우선순위인 이 스레드는 그 코어를 얻을 때까지 못 돈다 (어느 스레드였는지는 안 잼). */
    g_pin_vtid = GetCurrentThreadId();
    {   /* §wheel-core — the highest remaining core, when at least one more is left for the rest */
        const char *w = getenv("WIN_WHEEL_CORE");
        int wc = -1, m = 0;
        for (int i = 0; i < (int)(8 * sizeof(DWORD_PTR)); i++) if (g_pin_others & ((DWORD_PTR)1 << i)) { m++; wc = i; }
        if (w && strcmp(w, "0") == 0) serial_printf("[pin] WIN_WHEEL_CORE=0 — 타이머 휠 코어 따로 안 줌\n");
        else if (m >= 2) { g_pin_wcore = wc; g_pin_rest = g_pin_others & ~((DWORD_PTR)1 << wc); }
    }
    pin_sweep();
    if (!SetThreadAffinityMask(GetCurrentThread(), (DWORD_PTR)1 << g_pin_core)) {
        serial_printf("[pin] vCPU 스레드 고정 실패 — 끔\n");
        g_pin_vtid = 0;
        SetThreadAffinityMask(GetCurrentThread(), g_pin_orig);
        return;
    }
    /* ★§pin-prio (12-15) — a pinned thread cannot move away from a core another PROGRAM is using: at equal priority it waits
     *   out that thread's quantum (2 × 15.6 ms).  Win98 JIT_ONLY with one busy process on the PC: 5–19 % of the HLT parks woke
     *   ≥ 16.7 ms late → past the pacer's debt cap (forgiven) → PIT edges merged → the guest clock ran 10–17 % slow
     *   (VCPU_PIN=0 0.996).  One step above normal preempts it: 1.008.  VCPU_PRIO=<n> (SetThreadPriority value) · 0 = as before. */
    {   const char *pr = getenv("VCPU_PRIO");
        const int q = pr && *pr ? atoi(pr) : THREAD_PRIORITY_ABOVE_NORMAL;
        if (q && !SetThreadPriority(GetCurrentThread(), q)) serial_printf("[pin] vCPU 우선순위 %d 거부됨\n", (long long)q); }
    HANDLE th = CreateThread(NULL, 64u << 10, pin_keeper, NULL, 0, NULL);
    if (th) { SetThreadAffinityMask(th, g_pin_others); CloseHandle(th); }
    serial_printf("[pin] vCPU 스레드 %u → 코어 %u · 나머지 스레드 → 코어 %u 개 (1 초마다 다시 적용)\n",
                  (unsigned long long)g_pin_vtid, (unsigned long long)g_pin_core, (unsigned long long)(n - 1));
    if (g_pin_wcore >= 0)
        serial_printf("[pin] §wheel-core: 타이머 휠 스레드 %u → 코어 %d · 나머지 스레드의 선호 코어는 그 코어 밖\n",
                      (unsigned long long)g_pin_wtid, (long long)g_pin_wcore);
    pin_sweep();
}

void host_vcpu_pin_release(void)
{
    if (!g_pin_vtid) return;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);   /* §pin-prio */
    SetThreadAffinityMask(GetCurrentThread(), g_pin_orig);
}

/* the calling thread (tid 0) or a thread id → the non-vCPU cores (vidcap: x264's threads inherit its affinity) */
void host_pin_to_others(int tid)
{
    if (!g_pin_vtid) return;
    if (tid == 0) { SetThreadAffinityMask(GetCurrentThread(), g_pin_others); return; }
    HANDLE h = OpenThread(THREAD_SET_INFORMATION | THREAD_QUERY_INFORMATION, FALSE, (DWORD)tid);
    if (h) { SetThreadAffinityMask(h, g_pin_others); CloseHandle(h); }
}
