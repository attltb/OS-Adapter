/*
 * freeze.c — BSP-serviced "capture everything" debug bundle (see freeze.h).
 *
 * The single place that ties the diagnostic files and the guest snapshot into
 * ONE analyzable post-mortem.  audio_diag_capture() is the only diag-file dump
 * and it is invoked ONLY from here, so it never runs concurrently on two
 * threads (it uses static staging buffers).
 */
#include "guest/debug/freeze.h"

#if DEBUG_MODE >= 1 && DEBUG_FREEZE
#include "tools/serial.h"
#include "tools/tsc.h"
#include "tools/timer.h"
#include "tools/snapshot.h"
#include "guest/command.h"      /* bsp_kick — pull the vCPU out of KVM_RUN */
#include "guest/pic/pic.h"      /* pic_debug_state — stranded-ISR watchdog */
#include "guest/debug/irqev.h"
#include "guest/debug/blkring.h" /* blkring_set_frozen/_dump_file — JIT block trail into the freeze */
#include "ui/ui.h"              /* ui_is_guest_paused — watchdog must not fire on a legit pause */
#include "fs/meta.h"            /* meta_write_file — /FREEZE.TXT self-identifying reason */

#include <stdlib.h>
#include <pthread.h>                     /* layer-3 lock-deadlock trylock probe */

/* audio.c — diag-file bundle: /IRQEV.BIN (first) + /AUDIODBG.BIN +
 * /AUDIORING.BIN + /AUDIO.WAV + the [irqdbg] V86 IRET ring to serial. */
void audio_diag_capture(void);
/* JIT (run.c) pushes the jit's LIVE regs to canonical state so the snapshot
 * reflects a 0:13-style jit wedge, not the stale last-VM handoff.  Weak no-op
 * fallback so freeze builds where the (uncommitted) JIT dump-support isn't linked
 * — the snapshot is then last-handoff-accurate. */
__attribute__((weak)) void jit_sync_live_for_dump(void) { }
UINT64 jit_gcount(void);             /* run.c — guest instruction count (true liveness) */

/* Per-device mutex probes (each device exposes &its_mtx) — layer-3 watchdog. */
pthread_mutex_t *pic_watchdog_mutex(void);
pthread_mutex_t *dma_watchdog_mutex(void);
pthread_mutex_t *sb16_watchdog_mutex(void);
pthread_mutex_t *i8042_watchdog_mutex(void);
pthread_mutex_t *pcspk_watchdog_mutex(void);
UINT64 pic_watchdog_acq(void);      /* §lock-cycles — 획득 횟수 (아래 3층) */
UINT64 dma_watchdog_acq(void);
UINT64 sb16_watchdog_acq(void);
UINT64 i8042_watchdog_acq(void);
UINT64 pcspk_watchdog_acq(void);

static volatile int g_req;          /* 1 = a bundle is requested */
static volatile int g_req_freeze;   /* the requested freeze flag */
static char         g_reason[64];

void debug_freeze_request(const char *reason, BOOLEAN freeze)
{
    int i = 0;
    if (reason)
        for (; reason[i] && i < (int)sizeof(g_reason) - 1; i++) g_reason[i] = reason[i];
    g_reason[i] = 0;
    g_req_freeze = freeze ? 1 : 0;
    __atomic_store_n(&g_req, 1, __ATOMIC_RELEASE);   /* publish last */

    /* Pull the BSP out of KVM_RUN NOW so it reaches the run-loop top and services
     * this — otherwise a guest stuck in a native no-exit loop (which raises no
     * IRQ, so nothing else kicks it) would never come around, and the request
     * would sit unserviced (the "1 minute of silence" symptom).  Safe from any
     * thread; a self-kick just -EINTRs the next KVM_RUN entry. */
    bsp_kick();

    /* ALSO break a long jit window: bsp_kick only -EINTRs KVM_RUN, but the
     * jit can run BILLIONS of guest instructions in ONE vcpu_run iteration
     * (a runaway garbage sled, an idle poll) WITHOUT returning to the run-loop
     * top where the request is serviced — so a garbage-exec freeze would log
     * but never dump (the request sat unserviced while the jit ran on).
     * jit_request_exit() (async-safe) trips the jit's universal "break
     * flow" flag so it drops to the loop top at the next instruction boundary. */
    void jit_request_exit(int);
    jit_request_exit(0);
}

BOOLEAN debug_freeze_take(char *reason_out, int cap, BOOLEAN *freeze_out)
{
    if (!__atomic_exchange_n(&g_req, 0, __ATOMIC_ACQUIRE)) return FALSE;
    if (freeze_out) *freeze_out = g_req_freeze ? TRUE : FALSE;
    if (reason_out && cap > 0) {
        int i = 0;
        for (; g_reason[i] && i < cap - 1; i++) reason_out[i] = g_reason[i];
        reason_out[i] = 0;
    }
    return TRUE;
}

/* Per-session dump sequence — each bundle gets a fresh NN so successive freezes
 * in ONE run (dump-and-continue re-fires) do not overwrite each other.  META is
 * 256 MB, so many full bundles fit.  Files: /FZnn.TXT,
 * /FZnn_IRQ.BIN, /FZnn_BLK.BIN, /SNAPSHOT/FZnn.BIN. */
static unsigned g_fz_seq;
static const char *fz_path(char *buf, const char *pre, const char *suf)
{
    int i = 0; while (pre[i]) { buf[i] = pre[i]; i++; }
    buf[i++] = (char)('0' + (g_fz_seq / 10) % 10);
    buf[i++] = (char)('0' +  g_fz_seq       % 10);
    int j = 0; while (suf[j]) buf[i++] = suf[j++];
    buf[i] = 0; return buf;
}

/* A no-progress detector's verdict (vcpu.c) — a guess: it does not stop the machine (2027-01-01: a wrong one took a healthy guest away
 *   for good).  One bundle a run, and the guest goes on; one that is really stuck stays stuck without our help.  FREEZE_HALT=1 = stop. */
void debug_freeze_suspect(const char *reason)
{
    static UINT32 n;
    const char *h = getenv("FREEZE_HALT");
    if (h && h[0] == '1') { debug_freeze_service(reason, TRUE); return; }
    if (!n++) debug_freeze_service(reason, FALSE);
    else if (n < 10u) serial_printf("[freeze-dump] %a — again (one bundle a run)\n", reason);
}
void debug_freeze_service(const char *reason, BOOLEAN freeze)
{
    if (!reason) reason = "(unknown)";
    char pb[64];   /* numbered-path scratch (reused per dump — each write is synchronous) */
    serial_printf("[freeze-dump] *** [FZ%02u] %a — capturing full bundle ***\n", g_fz_seq, reason);

    /* Self-identifying reason file (numbered). */
    { UINT32 n = 0; while (reason[n] && n < 250u) n++;
      meta_write_file(fz_path(pb, "/FZ", ".TXT"), (const void *)reason, n); }

    /* Hold the virtual TSC still across the capture so the snapshot's clocks and
     * the diag timestamps agree.  The guest itself is already stopped. */
    tsc_pause_begin();

    /* IRQ/PIC timeline FIRST and UNCONDITIONALLY (primary stranded-ISR instrument);
     * freeze it so the onset is not overwritten by the time the dump runs. */
    irqev_set_frozen(TRUE);
    irqev_dump_file_path(fz_path(pb, "/FZ", "_IRQ.BIN"));
#if DEBUG_AUDIODBG
    audio_diag_capture();                   /* AUDIODBG/AUDIORING/WAV + irqdbg */
#endif
    blkring_dump_file_path(fz_path(pb, "/FZ", "_BLK.BIN"));   /* JIT block trail (꺼져 있으면 그렇다고 말한다) */
    { extern BOOLEAN hyb_hist_save(const char *path); (void)hyb_hist_save(fz_path(pb, "/FZ", "_HIST.TXT")); }   /* §hist — engine switches · load */
    jit_sync_live_for_dump();            /* capture the jit's LIVE regs */
    EFI_STATUS ss = snapshot_save_debug_path(fz_path(pb, "/SNAPSHOT/FZ", ".BIN"));

    tsc_pause_end();

    serial_printf("[freeze-dump] bundle FZ%02u on META  reason='%a'  snap st=%lx\n"
                  "  /SNAPSHOT/FZ%02u.BIN  /FZ%02u_IRQ.BIN  /FZ%02u_BLK.BIN  /FZ%02u.TXT\n",
                  g_fz_seq, reason, (UINT64)ss,
                  g_fz_seq, g_fz_seq, g_fz_seq, g_fz_seq);
    g_fz_seq++;                              /* next bundle → next NN */

    if (freeze) {
        irqev_set_frozen(TRUE);             /* keep the onset ring intact */
        UINT64 beat = 0;
        for (;;) {
            serial_printf("[freeze-dump] FROZEN at '%a' (bundle dumped) — heartbeat %lu; reset VM to continue\n",
                          reason, (UINT64)beat++);
            for (volatile UINT64 d = 0; d < 800000000ull; d++) { }
        }
    }
}


/* ★★2026-09-06 — **하트비트 워치독을 지웠다** (사용자 판단).
 *
 * 3 초/6 초 무진행이면 「물렸다」고 «추측» 하던 것인데, 실측 오발률이 압도적이었다:
 * markverify 스윕은 케이스마다 1 MB 스냅샷을 떠서 **90 초 넘게 로그 한 줄 없이**
 * 돌다가 7,300 줄을 한꺼번에 낸다 — 그 조용한 구간마다 물었다.
 *
 * ★그리고 이건 조용한 관찰자가 «아니었다»: 오발이 나면 `bsp_kick` 으로 vCPU 를
 *   KVM_RUN 에서 빼내고 1 MB 스냅샷 + 진단 파일들을 썼다 (실측 mem=84 ms).
 *   **보고 있던 실행의 타이밍을 자기가 흔든다** — 타이밍에 민감한 오라클에서는
 *   그 자체가 오염원이다.
 * ★진짜 정지는 로그로 안다 (진행 지표가 시간에 따라 느는가).  추측하는 기구가
 *   없어도 되고, 없는 편이 낫다.
 *
 * ★남긴 것 — «추측» 이 아닌 것들:
 *   · 수동 캡처 (Ctrl+Alt+A) · 확정 결함 신호(garbage-exec · IVT/BDA IRET)
 *   · `DBG_CLASSES=KWEDGE` 로만 재는 호스트측 입력 막힘 감시 */
void debug_freeze_init(void)
{
}

#endif /* DEBUG_MODE >= 1 */
