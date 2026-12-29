/* jitrr — 비결정 입력 기록/재생.  설계와 입구 목록은 jitrr.h.
 *
 * 파일 형식 (리틀엔디언, 가변정수 = LEB128):
 *   머리   "OSAIRR01" + u32 판(1) + u32 예약 + u64 확정 길이 (레코드가 끝날 때마다 갱신)
 *   A 사건 (gcount 는 앞 A 사건과의 차)
 *     0x01 IRQ   varint dgc · u8 vec · u32 lin(배달 직전 CS:IP 선형)
 *     0x02 DMA   varint dgc · u32 phys · varint len · len 바이트
 *   B 값 (순서대로 소비 — 위치가 곧 좌표다)
 *     0x10|s IN  u16 port · 값 (s = 0/1/2 → 1/2/4 바이트)
 *     0x13 MMIO  u8 size · u32 gpa · 값 size 바이트
 *     0x14 TSC   u64
 *     0x15 MSR   u32 id · u64
 *     0x16 BLOB  u8 kind · u32 len · u32 FNV-1a
 *     0x20 REP   varint n — 바로 앞 B 값이 n 번 더 (0x3DA 폴링 같은 스핀이 여기로 접힌다)
 *   0x7F 끝     varint 마지막 gcount
 * A 사건 앞의 B 개수(펼친 수)가 그 사건의 «B 위치» 다 — 재생이 IRQ 를 배달할 때
 * 지금까지 소비한 B 수와 대조한다.
 * ★쓰기는 파일의 공유 mmap 이다 — 레코드가 끝날 때마다 머리의 «확정 길이» 를 올리므로
 *   프로세스가 _exit(prun 의 SIGALRM 감시견)·크래시·SIGKILL 로 죽어도 거기까지는 페이지
 *   캐시에 남는다.  버그 재현 판은 대개 그렇게 죽는다.  재생은 확정 길이까지만 읽는다. */
#include "guest/debug/jitrr.h"
#include "guest/command.h"          /* mem_write8 */
#include "guest/pic/pic.h"          /* pic_mark_irq_dirty */
#include "tools/serial.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <execinfo.h>       /* backtrace — DESYNC 자리 */

extern UINT64 jit_gcount(void);

volatile UINT8   g_jrr_mode;
__thread BOOLEAN t_jrr_vcpu;

static const char g_magic[8] = { 'O','S','A','I','R','R','0','1' };
/* 형식 판: 2 = R_IRQ 에 배달 직전 게스트 상태 해시 (4 B) — 갈림을 «다음 장치 읽기» 가 아니라 «다음 IRQ» 에서 잡는다 */
#define JRR_VERSION 2u

enum {
    R_IRQ = 0x01, R_DMA = 0x02,
    R_IN = 0x10,  /* 0x10..0x12 */
    R_MMIO = 0x13, R_TSC = 0x14, R_MSR = 0x15, R_BLOB = 0x16,
    R_REP = 0x20, R_END = 0x7F,
};

static const char *g_path;
static UINT64 g_n_irq, g_n_dma, g_n_b;          /* 기록·재생 공통 계수 */

/* ══ 기록 ════════════════════════════════════════════════════════════════ */

#define HDR_LEN     24u
#define W_RESERVE   (1ull << 36)                /* 가상 예약 64 GB — 파일은 W_GROW 씩 늘린다 */
#define W_GROW      (64ull << 20)
#define JRR_MAP_HINT (0x100000000000ull)          /* 16 TB — mmap 기본 자리(0x7f…)·JIT 영역과 멀다 */
static int             g_wfd = -1;
static UINT8          *g_wmap;                  /* 파일 공유 매핑 (W_RESERVE) */
static UINT64          g_wpos, g_wcap;          /* 쓴 끝 · 파일 크기 */
static pthread_mutex_t g_wlock = PTHREAD_MUTEX_INITIALIZER;
static UINT8   g_blast[24];                     /* 마지막 B 값 (REP 접기) */
static UINT32  g_blast_len;
static UINT64  g_brep;                          /* 접혀 있는 반복 수 */
static UINT64  g_last_a_gc;                     /* A 사건 gcount 차의 기준 */
static UINT64  g_n_unrep;
static BOOLEAN g_wfull;

#ifdef _WIN32
/* §win-jrr — Windows: a file mapping is only as long as the file (osa_mmap · CreateFileMapping at the file's size), so
 * the 64 GB shared view above cannot exist.  The tail is kept in memory instead and appended with write() at record
 * commits (every 64 KB or 0.5 s), the header's «확정 길이» right after — what was written survives a TerminateProcess
 * (wbox stop) in the OS cache, as the mapping's pages do on Linux.  g_wmap = the tail buffer; g_wpos = logical length. */
#include <io.h>
#include <windows.h>
static UINT64 g_wflushed;                       /* bytes already in the file */
static UINT64 g_wtick;
static void w_flush_file(void)
{
    const UINT64 n = g_wpos - g_wflushed;
    if (!n || g_wfull) return;
    if (_lseeki64(g_wfd, (INT64)g_wflushed, SEEK_SET) < 0 || _write(g_wfd, g_wmap, (unsigned)n) != (int)n) {
        g_wfull = TRUE; serial_printf("[jit-rr] 기록 파일 쓰기 실패 (errno=%d) — 여기서 기록이 끊긴다\n", (INT64)errno); return;
    }
    g_wflushed = g_wpos;
    UINT8 h[8]; for (int i = 0; i < 8; i++) h[i] = (UINT8)(g_wpos >> (8 * i));
    if (_lseeki64(g_wfd, 16, SEEK_SET) >= 0) (void)_write(g_wfd, h, 8);
    g_wtick = GetTickCount64();
}
static void w_bytes(const void *p, size_t n)
{
    if (g_wfull) return;
    const UINT64 used = g_wpos - g_wflushed;
    if (used + n > g_wcap) {                    /* grow the tail (a DMA record can be large) */
        UINT64 ncap = g_wcap; while (used + n > ncap) ncap *= 2;
        UINT8 *nb = (UINT8 *)realloc(g_wmap, (size_t)ncap);
        if (!nb) { g_wfull = TRUE; serial_printf("[jit-rr] 기록 버퍼를 못 늘린다 — 여기서 기록이 끊긴다\n"); return; }
        g_wmap = nb; g_wcap = ncap;
    }
    memcpy(g_wmap + used, p, n);
    g_wpos += n;
}
static inline void w_commit(void)
{
    if (g_wfull) return;
    if (g_wpos - g_wflushed >= (64u << 10) || GetTickCount64() - g_wtick >= 500) w_flush_file();
}
#else
static void w_bytes(const void *p, size_t n)
{
    if (g_wfull) return;
    if (g_wpos + n > g_wcap) {
        UINT64 ncap = g_wcap + W_GROW;
        if (ncap > W_RESERVE || ftruncate(g_wfd, (off_t)ncap) != 0) {
            g_wfull = TRUE;
            serial_printf("[jit-rr] 기록 파일을 더 못 늘린다 (errno=%d) — 여기서 기록이 끊긴다\n", (INT64)errno);
            return;
        }
        g_wcap = ncap;
    }
    memcpy(g_wmap + g_wpos, p, n);
    g_wpos += n;
}
/* 레코드 하나가 끝났다 — 확정 길이를 올린다 (머리 16..23). */
static inline void w_commit(void)
{
    if (!g_wfull) __atomic_store_n((UINT64 *)(void *)(g_wmap + 16), g_wpos, __ATOMIC_RELEASE);
}
#endif
static void w_varint(UINT64 v)
{
    UINT8 b[10]; int n = 0;
    do { b[n] = (UINT8)(v & 0x7Fu); v >>= 7; if (v) b[n] |= 0x80u; n++; } while (v);
    w_bytes(b, (size_t)n);
}
static void w_flush_rep(void)
{
    if (!g_brep) return;
    UINT8 t = R_REP; w_bytes(&t, 1); w_varint(g_brep);
    g_brep = 0;
    w_commit();
}
/* B 값 하나 (락 안) — 직전과 같으면 접는다. */
static void w_b(const UINT8 *rec, UINT32 len)
{
    g_n_b++;
    if (len == g_blast_len && !memcmp(rec, g_blast, len)) { g_brep++; return; }
    w_flush_rep();
    w_bytes(rec, len);
    w_commit();
    memcpy(g_blast, rec, len); g_blast_len = len;
}
static void put_u16(UINT8 *p, UINT16 v) { p[0] = (UINT8)v; p[1] = (UINT8)(v >> 8); }
static void put_u32(UINT8 *p, UINT32 v) { for (int i = 0; i < 4; i++) p[i] = (UINT8)(v >> (8 * i)); }
static void put_u64(UINT8 *p, UINT64 v) { for (int i = 0; i < 8; i++) p[i] = (UINT8)(v >> (8 * i)); }

static void rec_close(void)
{
    if (g_wfd < 0) return;
    pthread_mutex_lock(&g_wlock);
    w_flush_rep();
    UINT8 t = R_END; w_bytes(&t, 1); w_varint(jit_gcount());
    w_commit();
#ifdef _WIN32
    w_flush_file();
    free(g_wmap); g_wmap = NULL;
#else
    if (ftruncate(g_wfd, (off_t)g_wpos) != 0) { /* 확정 길이가 정본이다 — 꼬리는 무해 */ }
    munmap(g_wmap, (size_t)W_RESERVE); g_wmap = NULL;
#endif
    close(g_wfd); g_wfd = -1;
    pthread_mutex_unlock(&g_wlock);
    serial_printf("[jit-rr] record 닫음 %a: IRQ %lu · DMA %lu · 읽기값 %lu · %lu 바이트 · 마지막 gcount=%lu%a\n",
                  g_path, g_n_irq, g_n_dma, g_n_b, g_wpos, jit_gcount(),
                  g_n_unrep ? " — ★재생 불가 사건 있음 (위 WARN)" : "");
}

void jrr_rec_irq(UINT64 gc, UINT8 vec, UINT32 lin, UINT32 st)
{
    if (g_jrr_mode != JRR_RECORD) return;
    pthread_mutex_lock(&g_wlock);
    w_flush_rep();
    if (gc < g_last_a_gc) gc = g_last_a_gc;
    UINT8 t = R_IRQ; w_bytes(&t, 1); w_varint(gc - g_last_a_gc);
    UINT8 b[9]; b[0] = vec; put_u32(b + 1, lin); put_u32(b + 5, st); w_bytes(b, 9);
    w_commit();
    g_last_a_gc = gc;
    g_n_irq++;
    pthread_mutex_unlock(&g_wlock);
}

void jrr_note_unreplayable(const char *what)
{
    if (g_jrr_mode != JRR_RECORD) return;
    if (g_n_unrep++ < 8)
        serial_printf("[jit-rr] WARN 기록 중 재생이 따라갈 수 없는 사건: %a (gcount=%lu)\n",
                      what, jit_gcount());
}

/* ══ 재생 ════════════════════════════════════════════════════════════════ */

typedef struct {
    UINT64 gc, bidx;
    UINT64 off;                 /* DMA: 데이터 오프셋 */
    UINT32 lin, len, phys, st;
    UINT8  kind, vec;
} a_ev_t;

static const UINT8 *g_map;
static UINT64       g_map_len;
static a_ev_t      *g_a;
static UINT64       g_an, g_ai;
static UINT64       g_bpos;                     /* B 커서 (파일 오프셋) */
static UINT8        g_bcur[24];
static UINT32       g_bcur_len;
static UINT64       g_brep_left;
static UINT64       g_bidx;                     /* 소비한 B 수 (펼친 수) */
static BOOLEAN      g_b_done;
static BOOLEAN      g_truncated;

static BOOLEAN r_varint(UINT64 *pos, UINT64 *out)
{
    UINT64 v = 0; int sh = 0;
    while (*pos < g_map_len && sh < 64) {
        UINT8 b = g_map[(*pos)++];
        v |= (UINT64)(b & 0x7Fu) << sh;
        if (!(b & 0x80u)) { *out = v; return TRUE; }
        sh += 7;
    }
    return FALSE;
}
static UINT32 get_u32(const UINT8 *p) { return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) | ((UINT32)p[3] << 24); }
static UINT64 get_u64(const UINT8 *p) { return (UINT64)get_u32(p) | ((UINT64)get_u32(p + 4) << 32); }

/* 레코드 하나의 길이 (태그 포함).  0 = 잘림/모름.  A 는 out 에 풀어 준다. */
static UINT64 rec_len(UINT64 pos, a_ev_t *a, UINT64 *rep)
{
    if (pos >= g_map_len) return 0;
    UINT8 t = g_map[pos];
    UINT64 p = pos + 1, v;
    switch (t) {
    case R_IRQ:
        if (!r_varint(&p, &v) || p + 9 > g_map_len) return 0;
        if (a) { a->kind = R_IRQ; a->gc = v; a->vec = g_map[p]; a->lin = get_u32(g_map + p + 1); a->st = get_u32(g_map + p + 5); }
        return p + 9 - pos;
    case R_DMA: {
        if (!r_varint(&p, &v) || p + 4 > g_map_len) return 0;
        UINT32 phys = get_u32(g_map + p); p += 4;
        UINT64 len;
        if (!r_varint(&p, &len) || p + len > g_map_len) return 0;
        if (a) { a->kind = R_DMA; a->gc = v; a->phys = phys; a->len = (UINT32)len; a->off = p; }
        return p + len - pos;
    }
    case R_IN + 0: case R_IN + 1: case R_IN + 2:
        v = 1u + 2u + (1u << (t - R_IN));
        return (pos + v <= g_map_len) ? v : 0;
    case R_MMIO:
        if (pos + 2 > g_map_len) return 0;
        v = 1u + 1u + 4u + g_map[pos + 1];
        return (pos + v <= g_map_len) ? v : 0;
    case R_TSC:  return (pos + 9  <= g_map_len) ? 9  : 0;
    case R_MSR:  return (pos + 13 <= g_map_len) ? 13 : 0;
    case R_BLOB: return (pos + 10 <= g_map_len) ? 10 : 0;
    case R_REP:
        if (!r_varint(&p, &v)) return 0;
        if (rep) *rep = v;
        return p - pos;
    case R_END:
        if (!r_varint(&p, &v)) return 0;
        return p - pos;
    default:
        return 0;
    }
}

static BOOLEAN replay_open(const char *path)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) { serial_printf("[jit-rr] 재생 파일을 못 연다: %a\n", path); return FALSE; }
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < (off_t)HDR_LEN) { close(fd); serial_printf("[jit-rr] 재생 파일이 비었다: %a\n", path); return FALSE; }
    g_map_len = (UINT64)st.st_size;
    g_map = (const UINT8 *)mmap(NULL, (size_t)g_map_len, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (g_map == MAP_FAILED) { g_map = NULL; serial_printf("[jit-rr] mmap 실패: %a\n", path); return FALSE; }
    if (memcmp(g_map, g_magic, 8) != 0 || get_u32(g_map + 8) != JRR_VERSION) {
        serial_printf("[jit-rr] 재생 파일 형식이 아니다: %a\n", path); return FALSE;
    }
    { UINT64 committed = get_u64(g_map + 16);   /* 기록 판이 확정한 길이 — 그 뒤는 쓰다 만 꼬리 */
      if (committed >= HDR_LEN && committed < g_map_len) g_map_len = committed; }
    /* 선행 훑기: A 사건 표 + 각 사건의 B 위치. */
    UINT64 cap = 0, pos = HDR_LEN, bcount = 0, gc = 0;
    BOOLEAN ended = FALSE;
    while (pos < g_map_len) {
        a_ev_t a; UINT64 rep = 0;
        UINT8 t = g_map[pos];
        UINT64 n = rec_len(pos, &a, &rep);
        if (!n) break;
        if (t == R_END) { ended = TRUE; pos += n; break; }
        if (t == R_IRQ || t == R_DMA) {
            if (g_an == cap) {
                cap = cap ? cap * 2 : 4096;
                g_a = (a_ev_t *)realloc(g_a, (size_t)cap * sizeof *g_a);
                if (!g_a) { serial_printf("[jit-rr] 메모리 부족\n"); return FALSE; }
            }
            gc += a.gc; a.gc = gc; a.bidx = bcount;
            g_a[g_an++] = a;
            if (t == R_IRQ) g_n_irq++; else g_n_dma++;
        } else if (t == R_REP) {
            bcount += rep;
        } else {
            bcount++;
        }
        pos += n;
    }
    g_truncated = !ended;
    g_n_b = bcount;
    g_bpos = HDR_LEN;
    serial_printf("[jit-rr] replay %a: IRQ %lu · DMA %lu · 읽기값 %lu%a\n",
                  path, g_n_irq, g_n_dma, g_n_b,
                  g_truncated ? " (꼬리 잘림 — 기록 판이 닫히기 전에 죽었다, 거기까지만 재생)" : "");
    return TRUE;
}

void jrr_end_replay(const char *why)
{
    if (g_jrr_mode != JRR_REPLAY) return;
    g_jrr_mode = JRR_OFF;
    serial_printf("[jit-rr] replay 끝 (%a) gcount=%lu · IRQ %lu/%lu · 읽기값 %lu/%lu — 라이브 IRQ 복귀\n",
                  why, jit_gcount(), g_ai, g_an, g_bidx, g_n_b);
    pic_mark_irq_dirty();                       /* 재생 동안 쌓인 라이브 요청을 경계가 보게 */
}

void jrr_desync(const char *what, UINT64 a, UINT64 b)
{
    serial_printf("[jit-rr] DESYNC %a — 기록 %lx · 지금 %lx  (gcount=%lu · B#%lu · IRQ %lu/%lu)\n",
                  what, a, b, jit_gcount(), g_bidx, g_ai, g_an);
    serial_printf("[jit-rr] 재생이 기록과 갈렸다 — 시작 상태(스냅샷·디스크 이미지)·빌드 축이 같은지 본다.  종료.\n");
    /* 어느 호스트 경로가 그 읽기를 냈나 — 같은 시작 상태에서도 «한 판에서만 한 번 더 읽는» 경로가 있으면
     *   (명령 재실행 등) 값이 아니라 «순서» 가 갈린다.  주소는 `addr2line -e <vmm> +off` 로 푼다.
     *   끝나는 길이라 할당·락을 쥔 자리여도 상관없다 (backtrace_symbols_fd 는 할당하지 않는다). */
    {   extern void log_ring_drain_sync(void);
        void *bt[32]; int n = backtrace(bt, 32);
        log_ring_drain_sync();
        fprintf(stderr, "[jit-rr] DESYNC backtrace (%d):\n", n); fflush(stderr);
        backtrace_symbols_fd(bt, n, 2); }
    fflush(NULL);
    exit(3);
}

/* 다음 B 값 (펼침).  NULL = 소진. */
static const UINT8 *b_next(void)
{
    if (g_brep_left) { g_brep_left--; g_bidx++; return g_bcur; }
    while (!g_b_done) {
        UINT64 rep = 0;
        UINT8 t = g_map[g_bpos];
        UINT64 n = rec_len(g_bpos, NULL, &rep);
        if (!n || t == R_END) { g_b_done = TRUE; break; }
        UINT64 at = g_bpos;
        g_bpos += n;
        if (t == R_IRQ || t == R_DMA) continue;
        if (t == R_REP) {
            if (!rep || !g_bcur_len) continue;
            g_brep_left = rep - 1u; g_bidx++;
            return g_bcur;
        }
        g_bcur_len = (UINT32)n;
        memcpy(g_bcur, g_map + at, (size_t)n);
        g_bidx++;
        return g_bcur;
    }
    return NULL;
}

/* 재생: B 하나를 받아 종류를 대조.  NULL = 소진(→ 라이브로). */
static const UINT8 *b_take(UINT8 tag)
{
    const UINT8 *r = b_next();
    if (!r) { jrr_end_replay("읽기값 소진"); return NULL; }
    if (r[0] != tag) jrr_desync("읽기값 종류", r[0], tag);
    return r;
}

/* ══ B 입구 ══════════════════════════════════════════════════════════════ */

static UINT8 size_code(UINT8 size) { return size == 1 ? 0 : size == 2 ? 1 : 2; }

void jrr_in(UINT16 port, UINT8 size, UINT32 *val)
{
    if (g_jrr_mode == JRR_RECORD) {
        UINT8 r[7]; r[0] = (UINT8)(R_IN + size_code(size)); put_u16(r + 1, port);
        put_u32(r + 3, *val);
        pthread_mutex_lock(&g_wlock); w_b(r, 3u + size); pthread_mutex_unlock(&g_wlock);
        return;
    }
    const UINT8 *r = b_take((UINT8)(R_IN + size_code(size)));
    if (!r) return;
    UINT16 rp = (UINT16)(r[1] | (r[2] << 8));
    if (rp != port) jrr_desync("IN 포트", rp, port);
    UINT32 v = 0;
    for (UINT32 i = 0; i < size; i++) v |= (UINT32)r[3 + i] << (8 * i);
    *val = v;
}

void jrr_mmio(UINT32 gpa, UINT8 size, UINT32 *val)
{
    if (size > 4) size = 4;
    if (g_jrr_mode == JRR_RECORD) {
        UINT8 r[10]; r[0] = R_MMIO; r[1] = size; put_u32(r + 2, gpa); put_u32(r + 6, *val);
        pthread_mutex_lock(&g_wlock); w_b(r, 6u + size); pthread_mutex_unlock(&g_wlock);
        return;
    }
    const UINT8 *r = b_take(R_MMIO);
    if (!r) return;
    if (r[1] != size || get_u32(r + 2) != gpa)
        jrr_desync("MMIO 주소/폭", ((UINT64)r[1] << 32) | get_u32(r + 2), ((UINT64)size << 32) | gpa);
    UINT32 v = 0;
    for (UINT32 i = 0; i < size; i++) v |= (UINT32)r[6 + i] << (8 * i);
    *val = v;
}

void jrr_u64(UINT8 kind, UINT32 id, UINT64 *val)
{
    UINT8 tag = (kind == JRR_U64_TSC) ? R_TSC : R_MSR;
    if (g_jrr_mode == JRR_RECORD) {
        UINT8 r[13]; UINT32 n;
        r[0] = tag;
        if (tag == R_TSC) { put_u64(r + 1, *val); n = 9; }
        else              { put_u32(r + 1, id); put_u64(r + 5, *val); n = 13; }
        pthread_mutex_lock(&g_wlock); w_b(r, n); pthread_mutex_unlock(&g_wlock);
        return;
    }
    const UINT8 *r = b_take(tag);
    if (!r) return;
    if (tag == R_TSC) { *val = get_u64(r + 1); return; }
    if (get_u32(r + 1) != id) jrr_desync("RDMSR 번호", get_u32(r + 1), id);
    *val = get_u64(r + 5);
}

void jrr_blob(UINT8 kind, const UINT8 *p, UINT32 len)
{
    UINT32 h = 2166136261u;
    for (UINT32 i = 0; i < len; i++) { h ^= p[i]; h *= 16777619u; }
    if (g_jrr_mode == JRR_RECORD) {
        UINT8 r[10]; r[0] = R_BLOB; r[1] = kind; put_u32(r + 2, len); put_u32(r + 6, h);
        pthread_mutex_lock(&g_wlock); w_b(r, 10); pthread_mutex_unlock(&g_wlock);
        return;
    }
    const UINT8 *r = b_take(R_BLOB);
    if (!r) return;
    if (r[1] != kind || get_u32(r + 2) != len) jrr_desync("동기 DMA 종류/길이", get_u32(r + 2), len);
    if (get_u32(r + 6) != h) jrr_desync("동기 DMA 내용 (디스크 이미지가 기록 때와 다르다)", get_u32(r + 6), h);
}

/* ══ A 입구 ══════════════════════════════════════════════════════════════ */

BOOLEAN jrr_dma_write(UINT32 phys, const UINT8 *p, UINT32 len)
{
    UINT8 mode = g_jrr_mode;
    if (mode == JRR_REPLAY) return FALSE;       /* 기록된 바이트가 그 gcount 에 온다 */
    if (mode != JRR_RECORD || !len) return TRUE;
    pthread_mutex_lock(&g_wlock);
    if (g_wmap) {
        /* 워커 스레드에서 읽는 gcount 는 경쟁 읽기다 — 앞 A 사건 뒤로만 둔다 (파일 안 A 는 단조). */
        UINT64 gc = jit_gcount();
        if (gc < g_last_a_gc || gc - g_last_a_gc > (1ull << 40)) gc = g_last_a_gc;
        w_flush_rep();
        UINT8 t = R_DMA; w_bytes(&t, 1); w_varint(gc - g_last_a_gc);
        UINT8 b[4]; put_u32(b, phys); w_bytes(b, 4);
        w_varint(len); w_bytes(p, len);
        w_commit();
        g_last_a_gc = gc;
        g_n_dma++;
    }
    pthread_mutex_unlock(&g_wlock);
    return TRUE;
}

UINT64 jrr_next_gc(void)
{
    if (g_jrr_mode != JRR_REPLAY || g_ai >= g_an) return 0;
    return g_a[g_ai].gc;
}

BOOLEAN jrr_take_due(UINT64 now, UINT32 lin, UINT32 st, UINT8 *vec)
{
    while (g_jrr_mode == JRR_REPLAY && g_ai < g_an && g_a[g_ai].gc <= now) {
        a_ev_t *a = &g_a[g_ai];
        if (a->kind == R_DMA) {
            for (UINT32 i = 0; i < a->len; i++) mem_write8(a->phys + i, g_map[a->off + i]);
            g_ai++;
            continue;
        }
        if (a->gc != now)     jrr_desync("IRQ gcount 를 지나쳤다", a->gc, now);
        if (a->lin != lin)    jrr_desync("IRQ 배달 자리 CS:IP(선형)", a->lin, lin);
        if (a->bidx != g_bidx) jrr_desync("IRQ 앞 읽기값 수", a->bidx, g_bidx);
        if (a->st != st)       jrr_desync("IRQ 배달 직전 게스트 상태(레지스터 해시)", a->st, st);
        *vec = a->vec;
        g_ai++;
        return TRUE;
    }
    return FALSE;
}

BOOLEAN jrr_irq_due_at(UINT64 now)
{
    for (UINT64 i = g_ai; g_jrr_mode == JRR_REPLAY && i < g_an && g_a[i].gc <= now; i++)
        if (g_a[i].kind == R_IRQ) return g_a[i].gc == now;
    return FALSE;
}

/* ══ 설정 ════════════════════════════════════════════════════════════════ */

BOOLEAN jrr_init_from_env(void)
{
    const char *rec = getenv("JIT_RECORD");
    const char *rep = getenv("JIT_REPLAY");
    t_jrr_vcpu = TRUE;
    if (rec && *rec && rep && *rep) {
        serial_printf("[jit-rr] JIT_RECORD 와 JIT_REPLAY 는 같이 못 켠다\n");
        exit(1);
    }
    if (rec && *rec) {
#ifdef _WIN32
        g_wfd = open(rec, O_RDWR | O_CREAT | O_TRUNC | O_BINARY, 0644);
        g_wcap = 1u << 20; g_wmap = (UINT8 *)malloc((size_t)g_wcap);
        if (g_wfd < 0 || !g_wmap) { serial_printf("[jit-rr] 기록 파일을 못 만든다: %a\n", rec); exit(1); }
        g_wtick = GetTickCount64();
#else
        g_wfd = open(rec, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (g_wfd < 0 || ftruncate(g_wfd, (off_t)W_GROW) != 0) {
            serial_printf("[jit-rr] 기록 파일을 못 만든다: %a\n", rec); exit(1);
        }
        g_wcap = W_GROW;
        /* ★예약은 JIT 영역에서 멀리 (주소 힌트 · MAP_FIXED 아님).  힌트 없이 두면 커널이 64 GB 를 JIT 의 proc 영역과 그 뒤에 잡는
         *   코드 링 «사이» 에 놓을 수 있다 — 블록의 proc `call rel32` 가 ±2 GB 를 넘어 §opcall strict 로 얼고 잘린 rel32 로 뛰어
         *   SIGBUS (2026-10-25: JIT_RING0=0 기록 판 다섯 중 넷, 거리 69 GB = 예약 64 GB).  힌트 자리가 차 있으면 커널이 다른 자리를
         *   고른다 — 그래도 JIT 영역보다 먼저 잡히는 일은 없다 (기록 무장은 JIT 굽기 «앞» 이지만 이 주소는 그 영역들과 멀다). */
        g_wmap = (UINT8 *)mmap((void *)(UINTN)JRR_MAP_HINT, (size_t)W_RESERVE, PROT_READ | PROT_WRITE, MAP_SHARED, g_wfd, 0);
        if (g_wmap == MAP_FAILED) { serial_printf("[jit-rr] 기록 파일 mmap 실패: %a\n", rec); exit(1); }
#endif
        UINT8 h[HDR_LEN]; memcpy(h, g_magic, 8); put_u32(h + 8, JRR_VERSION); put_u32(h + 12, 0u); put_u64(h + 16, 0u);
        w_bytes(h, HDR_LEN);
        w_commit();
        g_path = rec;
        g_jrr_mode = JRR_RECORD;
        atexit(rec_close);
        serial_printf("[jit-rr] record → %a (IRQ·DMA·읽기값 — 정확 계수 브릿지 무장)\n", rec);
        return TRUE;
    }
    if (rep && *rep) {
        if (!replay_open(rep)) exit(1);
        g_path = rep;
        g_jrr_mode = JRR_REPLAY;
        return TRUE;
    }
    return FALSE;
}
