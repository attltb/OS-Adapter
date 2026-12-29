/*
 * guest_debug_port.c — guest-initiated LOG + BREAK over I/O ports.
 *
 * See guest_debug_port.h for wire protocol.  Port numbers and
 * semantics match Bochs's iodebug/e9-hack so the same guest probe
 * runs on both emulators without translation.
 */

#include "tools/debug/config.h"

#if DEBUG_MODE >= 1

#include "guest/debug/guest_debug_port.h"
#include "tools/debug/checkpoint.h"
#include <string.h>
#include "tools/tsc.h"
#include "tools/timer.h"   /* 지연 스파크 — 휠의 엣지 (§spark) */
#include "tools/debug/test_snapshot.h"
#include "guest/ioport.h"
#include "guest/cpu/x86/jit/jit_engine.h"   /* jit_verify_marker — sweep region markers */
#include "guest/pic/pic.h"  /* pic_spark_irq — virtual-IRQ spark port */
#include "guest/disk/disk.h"
#include "guest/sound/audio_capture.h"
#include "guest/disk/topology.h"
#include "tools/serial.h"

/* The universal "break the jit flow" request (VM_EXIT analog).  A matured
 * spark raises a PIC line; setting this makes a JIT chain break at its next edge
 * to reason-dispatch and deliver — without it a fully-translated loop would not
 * notice the raise (the guest can't touch the PIC mid-chain). */
extern volatile int g_jit_exit;

/* ================================================================== */
/* Port 0xE9 — LOG_CHAR                                                */
/*                                                                     */
/* Mirrors Bochs "e9 hack" (iodev/unmapped.cc): write emits ch to the  */
/* host log; read returns 0xE9 as a liveness signature so a probe can  */
/* detect that the channel is connected.                               */
/* ================================================================== */

static UINT8 e9_read(UINT16 port)
{
    (void)port;
    return 0xE9;
}

static void e9_write(UINT16 port, UINT8 val)
{
    (void)port;
    if (val == 0x01u) {   /* §host-mark — 시험 .COM 이 «호스트» 시각을 찍는다 (게스트 RDTSC 는 페이서 시간이라 호스트 비용을 못 잰다) */
        serial_printf("[host-mark] %d ns\n", (INT64)(tsc_per_us ? tsc_rdtsc() * 1000ull / tsc_per_us : 0));
        return;
    }
    serial_putc_src(LOG_SRC_E9, (char)val);
    {   /* §bmark-t — BMARK 줄 (tools/tests/bmark.c) 이 끝나는 «그 순간» 의 시계 셋: 호스트 벽시계 · G (tsc_now — 멈춤 뺀 벽시계) ·
         *   게스트 TSC · IRQ0 엣지 (올림 · 끝내 잃음).  bench-app 의 «도착 벽시계» 는 로그를 0.5 s 마다 훑어 판이 짧으면 못 믿는다. */
        static char pre[8]; static UINT32 n;
        if (val == '\n') {
            if (n >= 7 && !memcmp(pre, "[BMARK]", 7)) {
                extern UINT64 gtsc_read(void);
                extern void pic_irq0_fidelity(UINT64 *raised, UINT64 *lost);
                UINT64 r = 0, l = 0; pic_irq0_fidelity(&r, &l);
                serial_printf("[bmark-t] host %lu us · G %lu us · 게스트 TSC %lu · IRQ0 올림 %lu 잃음 %lu\n",
                              tsc_per_us ? tsc_rdtsc() / tsc_per_us : 0, tsc_per_us ? tsc_now() / tsc_per_us : 0, gtsc_read(), r, l);
            }
            n = 0;
        } else if (n < 7) pre[n++] = (char)val; else n++;
    }
}

/* ================================================================== */
/* Port 0x8A00 — BREAK                                                 */
/*                                                                     */
/* Mirrors Bochs iodebug BREAK (iodev/iodebug.cc): a 16-bit write of   */
/* 0x8AE0 halts the guest and hands to the external debugger.  On us,  */
/* that "external debugger" is the COM2 checkpoint protocol handled    */
/* by checkpoint_break(); on Bochs it is the built-in REPL.            */
/*                                                                     */
/* Other iodebug sub-commands (0x8A01/0x8A02/0x8A80 address-range      */
/* dance, 0x8AE2-5 trace toggles) are intentionally NOT implemented —  */
/* v1 primitive set is LOG + BREAK only.  Unknown commands are logged  */
/* so that probe bugs surface immediately.                             */
/* ================================================================== */

/* Host-configured test run mode, returned by reading the iodebug port (0x8A00).  The
 * port is a control channel: the guest WRITES command words (BREAK, …) and READS this
 * config word, set by `chk-cmd testcpu-cfg`.  Encoding: bit15 = sweep(1)/checksum(0),
 * bits14..0 = per-form case count (0 = engine default).  Replaces the old read value
 * (a Bochs-compat liveness echo of 0x8A00 that nothing here consumed). */
static UINT16 g_testcpu_cfg = 0;
void dbg_set_testcpu_cfg(UINT16 v) { g_testcpu_cfg = v; }

/* ★폼 필터 — 게스트가 「이 태그를 «품은» 폼만 돌려라」로 읽어 간다 (8 바이트).
 * 표의 인덱스가 아니라 **태그**인 이유: 인덱스는 표가 자라면 조용히 다른 폼을
 * 가리킨다.  태그는 표와 같이 움직인다. */
static char   g_testcpu_only[8];
void dbg_set_testcpu_only(const char *tag)
{
    for (int i = 0; i < 8; i++) g_testcpu_only[i] = 0;
    if (!tag) return;
    for (int i = 0; i < 8 && tag[i]; i++) g_testcpu_only[i] = tag[i];
}
/* 다음 읽기가 돌려줄 워드 (0 = 실행 구성 · 1~4 = 필터).  기본 0 = 종전과 동일. */
static UINT16 g_iodebug_sel = 0;

static UINT16 iodebug_read16(UINT16 port)
{
    (void)port;
    if (g_iodebug_sel >= 1 && g_iodebug_sel <= DBG_IODEBUG_SEL_MAX) {
        int b = (g_iodebug_sel - 1) * 2;
        return (UINT16)((UINT8)g_testcpu_only[b] |
                        ((UINT16)(UINT8)g_testcpu_only[b + 1] << 8));
    }
    return g_testcpu_cfg;
}

static void iodebug_write16(UINT16 port, UINT16 val)
{
    (void)port;
    if (val >= DBG_IODEBUG_CMD_SEL_BASE &&
        val <= DBG_IODEBUG_CMD_SEL_BASE + DBG_IODEBUG_SEL_MAX) {
        g_iodebug_sel = (UINT16)(val - DBG_IODEBUG_CMD_SEL_BASE);
        return;                                  /* 읽기 선택자 — 로그도 안 남긴다 */
    }
    if (val == DBG_IODEBUG_CMD_BREAK) {
        serial_print("[DBGPORT] guest BREAK\n");
        checkpoint_break();
        return;
    }
    if (val == DBG_IODEBUG_CMD_SNAPSHOT) {
        test_snapshot_dump();
        return;
    }
    if (val == DBG_IODEBUG_CMD_CD_EJECT_SLOT0) {
        serial_print("[DBGPORT] CD eject slot 0\n");
        disk_media_eject_cd_live(0);
        return;
    }
    if (val == DBG_IODEBUG_CMD_AUDIO_DUMP) {
        serial_print("[DBGPORT] audio capture dump\n");
        audio_capture_dump_wav();
        return;
    }
    if (val == DBG_IODEBUG_CMD_TSC_PAUSE) {
        tsc_pause_begin();   /* freeze virtual time — no guest-clock timer fires */
        return;
    }
    if (val == DBG_IODEBUG_CMD_TSC_RESUME) {
        tsc_pause_end();
        return;
    }
    if (val == DBG_IODEBUG_CMD_VERIFY_START) {
        jit_verify_marker(TRUE);     /* sweep region start (snapshot point) */
        return;
    }
    if (val == DBG_IODEBUG_CMD_VERIFY_END) {
        jit_verify_marker(FALSE);    /* sweep region end (compare point) */
        return;
    }
    if (val == DBG_IODEBUG_CMD_PERF_PHASE) {
        extern void jit_stats_phase(void);
        jit_stats_phase();
        return;
    }
    if (val == DBG_IODEBUG_CMD_CD_INSERT_SLOT0) {
        const topology_t *t = topology_get();
        if (!t || !t->cd[0].image[0]) {
            serial_print("[DBGPORT] CD insert slot 0: topology empty\n");
            return;
        }
        /* topology cd[0].image is the canonical media ref preserved
         * across eject — feed it back to the insert helper. */
        char ref[TOPO_PATH_MAX];
        for (UINTN i = 0; i < TOPO_PATH_MAX; i++) ref[i] = t->cd[0].image[i];
        EFI_STATUS s = disk_media_insert_cd_live(0, ref);
        serial_print("[DBGPORT] CD insert slot 0 status=0x");
        serial_print_hex(s);
        serial_print("\n");
        return;
    }
    serial_print("[DBGPORT] unknown iodebug cmd 0x");
    serial_print_hex16(val);
    serial_print("\n");
}

/* The protocol is word-wide; byte accesses are neither required nor
 * forbidden.  Match Bochs behavior: byte read returns low byte of
 * 0x8A00 (= 0x00), byte write is ignored.  Keeps probe failure modes
 * consistent across runners.  */
static UINT8 iodebug_read8(UINT16 port)
{
    (void)port;
    return 0x00;
}

static void iodebug_write8(UINT16 port, UINT8 val)
{
    (void)port;
    (void)val;
}

/* Sweep verify-undef payload: the form's undefined-flag mask, written just before
 * VERIFY_START so the marker-bounded differential masks those RFLAGS bits. */
static void verify_undef_write16(UINT16 port, UINT16 val)
{
    (void)port;
    jit_verify_set_undef(val);
}

/* ================================================================== */
/* Port 0x8A03 — virtual-IRQ spark (see guest_debug_port.h)            */
/*                                                                     */
/* The guest-controllable interrupt source for the IRQ-delivery        */
/* oracle.  Only the PIC line is raised; eligibility/vectoring/EOI go  */
/* through whichever delivery stack is executing.  Delay base = RAW    */
/* host TSC (tsc_rdtsc, not tsc_now): the requesting COM holds         */
/* DBG_TSC_PAUSE, which freezes guest-virtual time only — the delayed  */
/* spark must still arrive.                                            */
/* ================================================================== */

#define SPARK_SLOTS 8
static UINT64 g_spark_deadline[SPARK_SLOTS];   /* 0 = slot free (raw host TSC) */
static UINT8  g_spark_irq[SPARK_SLOTS];
static volatile UINT32 g_spark_narmed;         /* 무장된 슬롯 수 — 두 스레드가 만진다 (원자) */
static int    g_spark_timer = -1;              /* 휠 엔트리 (무장 중일 때만 산다) */

/* ★§spark — 스파크 만기는 **타이머 휠의 엣지**다, 체인 홉의 폴링이 아니다.
 *
 * 체인 인라이닝(DESIGN-CHAIN §4-a) 뒤에는 홉이 C 로 안 돌아오므로 홉·명령마다 «기한이 지났나»
 * 를 물을 자리가 없다 — 그렇게 물으면 스파크가 굶고 tcpuirq 가 굶는다.  ∴ 만기를 프리엠프트 축에 싣는다:
 *   무장 → 휠에 100 µs 주기 HOST-도메인 bsp 엔트리 + 엣지 콜백.  엣지(타이머 스레드, 락 밖)가
 *   기한 지난 슬롯의 PIC 선을 세운다 — `pic_spark_irq` 는 «PIC 만» (timer_set_edge 의 계약)이고
 *   스스로 `__pic_irq_dirty` + `bsp_kick`(→ `g_jit_exit`) 을 낸다.  bsp 몫(vCPU)은 슬롯이
 *   비면 엔트리를 내리는 것뿐.  ★HOST 도메인인 이유: 요청한 COM 이 DBG_TSC_PAUSE
 *   로 게스트 시각을 얼려도 지연 스파크는 와야 한다.
 * ★슬롯 배열은 두 스레드가 만진다 — 포트 쓰기(vCPU)는 «빈 슬롯(0)» 만 채우고, 엣지(타이머)는
 *   «찬 슬롯» 만 비운다.  같은 슬롯을 동시에 쓰는 일이 없고 계수는 원자다. */
static void spark_edge(void *arg)
{
    (void)arg;
    if (!__atomic_load_n(&g_spark_narmed, __ATOMIC_RELAXED)) return;
    UINT64 now = tsc_rdtsc();
    for (int i = 0; i < SPARK_SLOTS; i++) {
        UINT64 dl = __atomic_load_n(&g_spark_deadline[i], __ATOMIC_ACQUIRE);
        if (dl && now >= dl) {
            UINT8 irq = g_spark_irq[i];
            __atomic_store_n(&g_spark_deadline[i], 0, __ATOMIC_RELEASE);
            __atomic_fetch_sub(&g_spark_narmed, 1u, __ATOMIC_RELAXED);
            pic_spark_irq(irq);                    /* PIC 만 — 스스로 vCPU 를 깨운다 (초인종) */
        }
    }
}
static void spark_bsp(void *arg, UINT64 sched)
{
    (void)arg; (void)sched;
    if (__atomic_load_n(&g_spark_narmed, __ATOMIC_RELAXED)) return;
    if (g_spark_timer >= 0) { timer_unregister(g_spark_timer); g_spark_timer = -1; }
}

static void spark_write16(UINT16 port, UINT16 val)
{
    (void)port;
    UINT8 irq   = (UINT8)(val & 0x0Fu);
    UINT8 dcode = (UINT8)(val >> 8);
    if (dcode == 0) {                          /* spark NOW */
        pic_spark_irq(irq);
        g_jit_exit = 1;                     /* break any JIT chain → deliver (a tight JIT
                                                * poll-loop never returns to the per-insn IRQ
                                                * boundary, so the doorbell is required) */
        return;
    }
    for (int i = 0; i < SPARK_SLOTS; i++) {
        if (!__atomic_load_n(&g_spark_deadline[i], __ATOMIC_ACQUIRE)) {
            g_spark_irq[i] = irq;
            __atomic_fetch_add(&g_spark_narmed, 1u, __ATOMIC_RELAXED);
            __atomic_store_n(&g_spark_deadline[i],
                             tsc_rdtsc() + (UINT64)dcode * 100ull * tsc_per_us, __ATOMIC_RELEASE);
            if (g_spark_timer < 0) {
                g_spark_timer = timer_register_host_bsp(spark_bsp, NULL, 100u);   /* 100 µs = dcode 의 눈금 */
                if (g_spark_timer >= 0) timer_set_edge(g_spark_timer, spark_edge);
                else serial_print("[DBGPORT] spark: timer wheel full — delayed spark will not mature\n");
            }
            return;
        }
    }
    serial_print("[DBGPORT] spark queue full (8 armed)\n");
}

/* ================================================================== */
/* Port 0x402 — QEMU debugcon                                          */
/*                                                                     */
/* SeaBIOS (CONFIG_DEBUG_IO=y) emits its trace via outb(0x402, ch).    */
/* It first probes with inb(0x402): if the readback is QEMU's          */
/* signature 0xE9 the channel is considered alive, otherwise SeaBIOS   */
/* permanently disables debug output.  Wire it to serial_putc so the   */
/* SeaBIOS log lands in the same COM1 stream as our own [VMM] traces.  */
/* ================================================================== */

static UINT8 debugcon_read(UINT16 port)
{
    (void)port;
    return DBG_DEBUGCON_READBACK;
}

static void debugcon_write(UINT16 port, UINT8 val)
{
    (void)port;
    serial_putc_src(LOG_SRC_402, (char)val);
}

/* ================================================================== */
/* Registration                                                        */
/* ================================================================== */

void guest_debug_port_init(void)
{
    /* Bochs e9-hack: byte rw. */
    ioport_set_read8 (DBG_PORT_E9, e9_read);
    ioport_set_write8(DBG_PORT_E9, e9_write);

    /* Bochs iodebug at 0x8A00: word-native, byte stubs for probe
     * consistency. */
    ioport_set_read8  (DBG_PORT_IODEBUG, iodebug_read8);
    ioport_set_write8 (DBG_PORT_IODEBUG, iodebug_write8);
    ioport_set_read16 (DBG_PORT_IODEBUG, iodebug_read16);
    ioport_set_write16(DBG_PORT_IODEBUG, iodebug_write16);

    /* Sweep verify-undef data port at 0x8A02: the lite COM writes the form's
     * undefined-flag mask here just before VERIFY_START so the marker-bounded
     * differential can mask architecturally-undefined RFLAGS bits. */
    ioport_set_write16(DBG_PORT_VERIFY_UNDEF, verify_undef_write16);

    /* Virtual-IRQ spark port at 0x8A03 (IRQ-delivery oracle source). */
    ioport_set_write16(DBG_PORT_SPARK, spark_write16);

    /* QEMU debugcon at 0x402: byte rw (read returns 0xE9 probe). */
    ioport_set_read8 (DBG_PORT_DEBUGCON, debugcon_read);
    ioport_set_write8(DBG_PORT_DEBUGCON, debugcon_write);
}

#endif /* DEBUG_MODE >= 1 */
