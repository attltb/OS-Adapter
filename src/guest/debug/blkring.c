/*
 * blkring.c — JIT block-start trace ring (see blkring.h).
 *
 * Lock-free single-writer: the JIT executor runs only in vcpu_run on the BSP,
 * so a plain counter hands out slots.  DEBUG_MODE only.
 */
#include "guest/debug/blkring.h"
#include "guest/debug/trap.h"      /* §1.1 — WEDGE/PROT 감지 시 TRAP 행동 */
#include "guest/vga/vga_state.h"   /* §blk-state — 이상현상 순간의 S3 창 상태 */
#include "ui/ui.h"                 /* ui_is_guest_paused — 정지 중엔 정지를 재지 않는다 */
#include "guest/cpu/x86/cpu_mode.h"     /* cpu_mode_current / cpu_mode_binding — VM 레그 판별 */
#include "guest/cpu/x86/cpu_backend.h"  /* g_jit_backend */

#include <stdlib.h>
#include "tools/serial.h"
#include "tools/debug/debug_printf.h"   /* debug_class_is_on — §blkring-consumers */
#include "fs/meta.h"

/* 65536 records x 8 B = 512 KB.  A ring of recent block starts; the dump file
 * is 512 KB max (fits the META partition alongside the other debug rings). */
/* ★2^20.  2^16 은 이 워크로드에 모자랐다 — VBIOS 의 에러 비프는 톤이 2초 넘고,
 * 그동안 도는 폴링 블록이 65,536 칸을 통째로 덮어 «호출자» 가 링에서 밀려났다.
 * 8 MB 는 이 앱의 메모리 예산에서 무시할 수 있다. */
#define BLKRING_SZ   (1u << 20)
#define BLKRING_MASK (BLKRING_SZ - 1u)

/* ★v2 (2026-08-21): the address alone could not answer "what is this loop
 * waiting on".  A wait loop's SUBJECT lives in a register — the counter it
 * decrements, the pointer it walks, the value it tests — and re-deriving that
 * from a disassembly + a guess is where two hours went.  Three GPRs turn the
 * ring from "where" into "where, with what".
 *
 * Which three: EAX/ECX/EDX are the scratch trio every compiler-emitted wait
 * loop parks its subject in, and they are the ones a VMM service call returns
 * through (EAX = linear, EDX = physical for Win95's _PageAllocate).  EBX/ESI/EDI
 * are callee-saved and change too rarely per block to pay their bytes.
 *
 * Cost: 20 B/record x 2^20 = 20 MB ring (+ the same again for the dump buffer).
 * Up from 8 MB.  Still negligible against this app's budget, and the dump still
 * fits the META partition next to the other rings. */
typedef struct __attribute__((packed)) {
    UINT32 lin;        /* block-start guest linear address (CS.base + IP) */
    UINT16 cs;         /* block-start CS selector (segment/mode context) */
    UINT16 sp;         /* block-start SP (low 16) — SP-drift localization      */
    UINT32 eax;        /* block-start EAX/ECX/EDX — the loop's subject, see above */
    UINT32 ecx;
    UINT32 edx;
} blkrec_t;   /* 20 bytes */

static blkrec_t        g_blk[BLKRING_SZ];
volatile UINT64        g_blk_n;       /* lifetime count; newest index = (n-1)&MASK — 스텁이 lea 로 올린다 */
UINT8                 *g_blk_ptr;     /* 스텁의 «다음 자리» (= &g_blk[n & MASK]) */
UINT64                 g_blk_left;    /* 스텁의 «되감기까지 남은 칸» (SZ 에서 0 으로; 0 이면 base·SZ 로) */
BOOLEAN                g_blkring_on;
UINT8  *blkring_base(void)  { return (UINT8 *)g_blk; }
UINT64  blkring_slots(void) { return BLKRING_SZ; }
/* §blkring-consumers — 링은 **소비자가 하나라도 무장돼 있으면** 켠다 (gcount 브릿지와 같은
 * 모델: 노브가 아니라 소비자가 켠다).  스텁은 번역 시점에 구워지므로 부팅 때(jit_ensure)
 * 알 수 있는 소비자만 여기서 센다:
 *   TRAP 의 ring·dump 액션 (fault:<eip>/ring 이 옛 PF0 링이다) · 부팅 때 켠 DBG_CLASSES=IRQ0 (BLKMASK).
 * 부팅 때 알 수 없는 소비자(수동 Ctrl+Alt+A · 콘솔 blkdump · 결함 freeze)를 위해서는
 * `JIT_BLKRING=1` 로 미리 켠다 — 꺼진 채 불리면 덤프가 «꺼져 있다» 고 말한다. */
void blkring_init_env(void)
{
    const char *e = getenv("JIT_BLKRING");
    const char *why = (e && *e && *e != '0')          ? "JIT_BLKRING=1"
                    : trap_wants_blkring()            ? "TRAP ring/dump"
                    : debug_class_is_on(DBG_CLS_IRQ0) ? "DBG_CLASSES=IRQ0 (BLKMASK)"
                    : NULL;
    g_blkring_on = (BOOLEAN)(why != NULL);
    g_blk_ptr  = (UINT8 *)g_blk;
    g_blk_left = BLKRING_SZ;
    if (g_blkring_on) serial_printf("[blkring] 켬 (%a) — 블록 머리마다 스텁이 한 줄 (20 B × %u 칸)\n",
                                    why, (UINT64)BLKRING_SZ);
}

typedef struct __attribute__((packed)) {
    char   magic[4];   /* 'B','L','K','R' */
    UINT32 version;
    UINT32 rec_size;
    UINT32 ring_size;
    UINT64 total;      /* lifetime blocks recorded (>= ring_size means it wrapped) */
} blkring_hdr_t;

static UINT8 g_dumpbuf[sizeof(blkring_hdr_t) + sizeof(g_blk)];

void blkring_dump_file_path(const char *path)
{
    if (!g_blkring_on) {
        serial_printf("[blkring] 꺼져 있다 — %a 안 씀 (부팅 때 소비자가 없었다; 미리 켜려면 JIT_BLKRING=1)\n", path);
        return;
    }
    blkring_hdr_t h;
    h.magic[0]='B'; h.magic[1]='L'; h.magic[2]='K'; h.magic[3]='R';
    h.version   = 2;   /* v2 = 20 B records with EAX/ECX/EDX */
    h.rec_size  = (UINT32)sizeof(blkrec_t);
    h.ring_size = BLKRING_SZ;
    h.total     = g_blk_n;

    UINT32 off = 0;
    for (UINT32 i = 0; i < sizeof h; i++)     g_dumpbuf[off++] = ((UINT8 *)&h)[i];
    for (UINT32 i = 0; i < sizeof g_blk; i++) g_dumpbuf[off++] = ((UINT8 *)g_blk)[i];

    EFI_STATUS st = meta_write_file(path, g_dumpbuf, off);
    serial_printf("[blkring] dumped %lu blocks (%u bytes) -> %a st=%lx\n",
                  (UINT64)h.total, off, path, (UINT64)st);
}
void blkring_dump_file(void) { blkring_dump_file_path("/BLKRING.BIN"); }

/* 지금까지 돈 블록 수.  덤프 헤더의 total 과 같은 값 — 사건 지점의 좌표로 쓴다. */
UINT64 blkring_count(void) { return g_blk_n; }


/* ================================================================== */
/* §anomaly-dump — 이상현상이 난 순간에 링을 뜬다 (blkring.h 에 이유)   */
/* ================================================================== */
/* (빌드 가드는 갔다 — 2026-09-21: 켜고 끄는 것은 런타임 노브 JIT_BLKRING 이다.) */

#include <string.h>
#include <pthread.h>

#define ANOM_MAX 8
static const char *anom_seen[ANOM_MAX];
static UINT32      anom_n;

/* ★blkring_anomaly = «링 캡처 루틴»(= TRAP `ring` 액션 본체).  이 함수는 **vCPU 스레드
 * 위에서** 8 MB 링을 META 에 쓰고 상태를 출력하고 전체 스냅샷을 요청한다.  이제 게이트
 * 없이 «불렸으면 뜬다» — 부를지 여부는 호출부가 정한다: 이상 감지(triple/wedge/prot)는
 * trap_hit → trap_do(ACT_RING) 경유로만(§1.1, 옛 JIT_BLK_ANOM 삭제), 표적 프로브
 * (PF0·wwatch)는 자체 노브가 곧 무장이라 직접 호출한다. */
void blkring_anomaly(const char *tag)
{
    if (!tag) return;
    /* ★게스트가 아직 한 블록도 안 돌았으면 이건 게스트가 낸 것이 아니다.
     *
     * 실측 2026-08-18: 비프 국면에서 뜬 스냅샷을 재개하니 로드가 pcspk 상태를
     * 되살리며 port 0x61 을 «데이터 비트가 선» 값으로 재생했고, 탐지기가 거기에
     * 물려 «블록 0» 짜리 빈 링을 떴다.  복원 재생과 게스트 동작을 가르는 기준으로
     * 링 자신이 딱 맞다 — 그리고 이 경우 뜰 내용도 어차피 없다.
     * 태그를 소진하지 않으므로, 뒤에 오는 진짜 발생은 그대로 잡힌다. */
    if (!g_blkring_on)
        serial_printf("[blk-anomaly] ★%a — 링이 꺼져 있다: 이 호출자는 소비자인데 부팅 때 "
                      "링을 켜지 않았다 (§blkring-consumers 누락).  링 없이 나머지만 뜬다\n", tag);
    else if (blkring_count() == 0) {
        serial_printf("[blk-anomaly] %a 무시 — 게스트가 아직 블록을 안 돌았다 "
                      "(복원 재생으로 본다)\n", tag);
        return;
    }
    /* one-shot per tag — 첫 발생이 원인에 가장 가깝다.  반복되는 증상이 그것을
     * 덮으면 남는 건 «마지막에도 여전히 이상하다» 뿐이라 쓸모가 없다. */
    for (UINT32 i = 0; i < anom_n; i++)
        if (anom_seen[i] == tag || !strcmp(anom_seen[i], tag)) return;
    if (anom_n < ANOM_MAX) anom_seen[anom_n++] = tag;

    char path[32];
    UINTN k = 0;
    path[k++] = '/'; path[k++] = 'B'; path[k++] = 'L'; path[k++] = 'K';
    for (const char *p = tag; *p && k < sizeof path - 5; p++) path[k++] = *p;
    path[k++] = '.'; path[k++] = 'B'; path[k++] = 'I'; path[k++] = 'N'; path[k] = 0;

    /* ★그 순간의 S3 창 상태를 통째로 찍는다.  이상현상이 난 «조건» 을 나중에
     * 정적으로 재구성하려 들면 후보만 늘어난다 — 잡은 순간에 그냥 읽는다. */
    {
        extern UINT64 g_vga_window_refused;
        serial_printf("[blk-state] dark=%d refused=%lu | CR31=%02x CR53=%02x "
                      "CR58=%02x CR59=%02x CR5A=%02x CR6A=%02x CR36=%02x "
                      "ADVFUNC=%04x chain4=%d bank=%x memsize=%x\n",
                      (int)s3_banked_window_dark(), g_vga_window_refused,
                      vs.s3.crtc[0x31], vs.s3.crtc[0x53], vs.s3.crtc[0x58],
                      vs.s3.crtc[0x59], vs.s3.crtc[0x5a], vs.s3.crtc[0x6a],
                      vs.s3.crtc[0x36], (UINT32)vs.s3.accel.advfunc_cntl,
                      (int)vs.sequencer.chain_four, (UINT32)vs.s3.bank,
                      (UINT32)vs.memsize);
        /* ★VBIOS 메모리 시험이 노리는 자리를 그대로 보여 준다.  시험은 CR6A=0x3F
         * (뱅크 63)에서 0x80,0x40,…,0x01 을 255 바이트에 쓰고 되읽는다.  여기에
         * 그 패턴이 남아 있으면 쓰기는 갔고 읽기가 틀린 것이고, 없으면 쓰기가 다른
         * 데로 갔다는 뜻이다 — 정적 추론 없이 한 줄로 갈린다. */
        if (vs.memory && vs.memsize >= (63u << 16) + 16) {
            const UINT8 *b63 = vs.memory + (63u << 16);
            const UINT8 *b0  = vs.memory;
            serial_printf("[blk-vram] bank63[0..7]=%02x %02x %02x %02x %02x %02x %02x %02x"
                          "  bank0[0..7]=%02x %02x %02x %02x %02x %02x %02x %02x\n",
                          b63[0],b63[1],b63[2],b63[3],b63[4],b63[5],b63[6],b63[7],
                          b0[0],b0[1],b0[2],b0[3],b0[4],b0[5],b0[6],b0[7]);
        }
    }

    { extern void bankwin_dump(void); bankwin_dump(); }
    serial_printf("[blk-anomaly] %a — 블록 %lu 에서 링을 뜬다 -> %a\n",
                  tag, blkring_count(), path);
    blkring_dump_file_path(path);

    /* ★창을 고르지 않는다 — 전체 스냅샷을 요청한다.
     *
     * 실측 2026-08-18: 비프 링의 주소 분포가 0x20000 43% / 0xC0000 24% /
     * 0xF0000 18% / 0xE0000 14% 였다.  43% 는 PAM 도 ROM 도 아닌 «게스트 RAM» 이라
     * 어떤 ROM 파일로도 못 읽고, 내가 뜬 32 KB 창으로는 24% 만 해독됐다.
     * 어느 창을 뜰지 고르는 행위가 곧 «어느 주소가 중요한가» 라는 추측이다.
     * 전체 스냅샷이면 링이 가리킬 수 있는 주소가 정의상 전부 들어 있다.
     *
     * 여기서 직접 뜨지 않고 요청만 한다 — 포트 쓰기 핸들러 «안» 이라 CPU 상태가
     * 아직 안 써졌다(§deferred-snap).  실제 저장은 디스패처 블록 경계에서
     * 일어난다(run.c snapshot_take_pending) — 몇 명령 뒤라 메모리는 그대로다. */
    {
        void snapshot_request_debug(const char *why);
        snapshot_request_debug(tag);
        serial_printf("[blk-anomaly] %a — 전체 스냅샷 요청 (다음 블록 경계에서 저장)\n",
                      tag);
    }
}

void blkring_wedge_tick(void *arg, UINT64 sched)
{
    (void)sched;
    (void)arg;
    static UINT64  prev;
    static UINT32  stalled;
    static BOOLEAN fired;

    /* ★게스트가 «일부러» 서 있는 동안은 정지를 재지 마라 — 핫키로 셋업 UI 에 들어가면
     * 게스트는 당연히 블록을 안 돈다.  판정 창이 4×500 ms = 2 초뿐이라 UI 를 잠깐만
     * 열어 둬도 「전진을 멈췄다」가 되고, 8 MB 링 덤프 + 전체 스냅샷 예약까지 딸려
     * 온다(그 예약은 재개하는 순간 실행돼 «핫키를 누르면 스냅샷을 찍는다» 처럼 보인다
     * — 실측 2026-08-19, 사용자 보고).
     *
     * ★이것으로 같은 결함이 세 번째다: freeze.c 의 워치독은 원래부터 이 게이트를
     * 갖고 있었고(§pause-bail), vcpu.c 의 strand tripwire 는 `1db20e73` 에서 붙였고,
     * 여기가 나머지였다.  **호스트 타이머 위에서 «게스트가 안 움직인다» 를 재는 것은
     * 전부 이 게이트가 필요하다** — 다음에 그런 감시를 새로 달거든 먼저 이 줄을 봐라. */
    if (ui_is_guest_paused()) { prev = blkring_count(); stalled = 0; return; }
    /* ★VM 레그(VM_ONLY / 이분 핸드오프 뒤 perm-HV)에선 블록이 안 쌓이는 게 정상이다 — 링의
     *   «전진 없음» 은 JIT 레그의 사실이라 여기선 판정하지 않는다.  실측 2026-09-21: 예산 핸드오프
     *   직후 매번 WEDGE 로 20 MB 링 + 스냅샷을 떴다 (vcpu.c 의 no-progress 가드와 같은 부류). */
    if (cpu_mode_binding(cpu_mode_current()).primary != &g_jit_backend) { prev = blkring_count(); stalled = 0; return; }

    UINT64 now = blkring_count();
    if (now != prev) {          /* 전진 중 — 재무장 */
        prev    = now;
        stalled = 0;
        return;
    }
    if (fired) return;
    /* 아직 한 블록도 안 돈 부팅 초기(count==0)는 정지가 아니다. */
    if (now == 0) return;
    if (++stalled < 4) return;  /* 콜백 간격 x4 = 판정 창 */
    fired = TRUE;

    /* 어느 장치 락에 물렸는지 한 줄이라도 남긴다.  trylock 은 성공하면 즉시
     * 풀어 주므로 남의 상태를 바꾸지 않는다. */
    const char *held = "락 탐침 없음 (DEBUG_FREEZE=0)";
#if DEBUG_FREEZE
    {
        extern pthread_mutex_t *pcspk_watchdog_mutex(void);
        pthread_mutex_t *m = pcspk_watchdog_mutex();
        if (m) {
            if (pthread_mutex_trylock(m) == 0) { pthread_mutex_unlock(m); held = "pcspk: free"; }
            else                                held = "pcspk: HELD";
        }
    }
#endif
    serial_printf("[blk-anomaly] WEDGE — 게스트가 블록 %lu 에서 전진을 멈췄다 (%a)\n",
                  now, held);
    trap_event(TRAP_WEDGE);   /* §1.1 — 링/스냅은 TRAP=wedge/ring 무장 시만 */
}

/* §prot-watch — 「Windows 보호 오류」가 화면에 나타나는 순간을 잡는다.
 *
 * 이 실패는 결정적이지 않다(같은 조건 8회에 3회).  탐지기가 없으면 스냅샷을 뜰
 * 시점이 없어 «화면 사진» 이상을 못 얻는다.  화면의 EUC-KR 바이트열을 서명으로
 * 쓰면 게스트가 어떤 경로로 그걸 찍었든 걸린다.
 *
 * 렌더러는 전용 스레드에서 돈다(§P3).  거기서 바로 링을 뜨면 vCPU 와 경합하므로
 * 플래그만 세우고, 실제 채집은 블록 경계(아래 mark_check)에서 vCPU 가 한다. */
static volatile int g_prot_pending;

void blkring_screen_check(const UINT8 *vram, UINT32 len)
{
    /* "오류입니다" = BF C0 B7 F9 C0 D4 B4 CF B4 D9 — 텍스트 모드라 속성 바이트와
     * 번갈아 놓이므로 한 칸씩 건너뛰며 본다.
     *
     * ★공백을 서명에 넣지 않는다.  화면의 빈 칸이 0x20 인지 0x00 인지는 글리프가
     * 같아 사진으로 구별되지 않는다 — 실제로 0x20 을 가정한 첫 판이 실패 화면을
     * 눈앞에 두고도 안 물었다(2026-08-18, src4 시행 5). */
    static const UINT8 SIG[10] = { 0xBF,0xC0,0xB7,0xF9,0xC0,0xD4,0xB4,0xCF,0xB4,0xD9 };
    if (!vram || len < 2 * sizeof(SIG) || g_prot_pending) return;
    {   /* §silent-instrument — 「안 물었다」와 「안 돌았다」를 구별한다. */
        static UINT32 scans;
        if ((++scans % 64u) == 1)
            serial_printf("[prot-watch] 스캔 %u 회 (vram %u KB)\n", scans, len >> 10);
    }
    UINT32 end = len - 2 * (UINT32)sizeof(SIG);
    for (UINT32 i = 0; i <= end; i++) {
        if (vram[i] != SIG[0]) continue;
        UINTN k = 1;
        while (k < sizeof(SIG) && vram[i + 2 * k] == SIG[k]) k++;
        if (k == sizeof(SIG)) { g_prot_pending = 1; return; }
    }
}

void blkring_prot_poll(void)
{
    if (g_prot_pending) {            /* §prot-watch — 렌더 스레드가 본 것을 여기서 채집 */
        g_prot_pending = 0;
        serial_printf("[blk-anomaly] PROT — 렌더 스레드가 보호이상을 봤다 (블록 %lu)\n",
                      blkring_count());
        trap_event(TRAP_PROT);       /* §1.1 — 링/스냅은 TRAP=prot/ring 무장 시만 */
    }
}
