/*
 * hugepage.c — §huge-text: VMM 자신의 코드와 .bss 를 2 MB 페이지에 둔다.
 *
 * 링 0 런타임 VM 은 호스트 주소 공간을 그대로 쓰고, EPT 는 호스트 페이지 크기를 따라간다.  실행 파일의 코드(파일 매핑)와
 * .bss(익명)는 4 KB 페이지라 EPT 도 4 KB 이고, 번역기·C 헬퍼가 짚는 수백 페이지마다 게스트 실행이 밀어낸 TLB 칸을 다시
 * 채운다 (게스트 표 + EPT 걷기).  번역 한 블록에서 데워진 캐시와 실 부팅의 차이가 블록당 ≈ 4 500 사이클이었다 (2026-10-17).
 *
 *   코드 — 쓰기 없는 PT_LOAD 들의 연속 구간 안쪽 2 MB 정렬 덩이를 THP 익명 사본으로 갈아 끼운다 (`mremap` — 같은 바이트라
 *          실행 중인 코드도 그대로 이어진다).  보호는 덩이 전체 R+X (머리·rodata 앞부분이 함께 든다).
 *   .bss — 안쪽 2 MB 정렬 구간에 MADV_HUGEPAGE (처음 짚을 때 큰 페이지로 채워진다).
 *
 * 링 0 VM 을 세우기 «전» (main 첫머리) 에 부른다.  커널이 THP 를 못 주면 4 KB 그대로 — 예전 동작.  노브 `OSA_HUGE=0` = 안 한다.
 */
#define _GNU_SOURCE
#include <link.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "host/hugepage.h"

extern char __bss_start[], _end[];

#define HUGE_SZ ((uintptr_t)2 << 20)

static uintptr_t g_ro_lo, g_ro_hi;   /* 실행 파일의 쓰기 없는 PT_LOAD 연속 구간 */

static int ro_span(struct dl_phdr_info *info, size_t sz, void *u)
{
    (void)sz; (void)u;
    if (info->dlpi_name && info->dlpi_name[0]) return 0;            /* 실행 파일만 (첫 항목) */
    for (int i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) *p = &info->dlpi_phdr[i];
        if (p->p_type != PT_LOAD || (p->p_flags & PF_W)) continue;
        const uintptr_t a = (info->dlpi_addr + p->p_vaddr) & ~(uintptr_t)0xFFF;
        const uintptr_t b = (info->dlpi_addr + p->p_vaddr + p->p_memsz + 0xFFF) & ~(uintptr_t)0xFFF;
        if (!g_ro_hi) { g_ro_lo = a; g_ro_hi = b; }
        else if (a <= g_ro_hi && b > g_ro_hi) g_ro_hi = b;
    }
    return 1;
}

/* 구간 [lo, hi) 의 AnonHugePages 합 (KB) — 실제로 큰 페이지가 됐나를 로그에 남긴다 */
static unsigned long anon_huge_kb(uintptr_t lo, uintptr_t hi)
{
    FILE *f = fopen("/proc/self/smaps", "r");
    char ln[256];
    unsigned long kb = 0, v;
    int in = 0;
    if (!f) return 0;
    while (fgets(ln, sizeof ln, f)) {
        unsigned long a, b;
        char c;
        if (sscanf(ln, "%lx-%lx %c", &a, &b, &c) == 3) { in = (a < hi && b > lo); continue; }
        if (in && sscanf(ln, "AnonHugePages: %lu kB", &v) == 1) kb += v;
    }
    fclose(f);
    return kb;
}

static void huge_text(void)
{
    dl_iterate_phdr(ro_span, NULL);
    const uintptr_t s = (g_ro_lo + HUGE_SZ - 1) & ~(HUGE_SZ - 1), e = g_ro_hi & ~(HUGE_SZ - 1);
    if (e <= s) { fprintf(stderr, "[huge] 코드: 2 MB 정렬 덩이가 없다 (%lx-%lx)\n", (unsigned long)g_ro_lo, (unsigned long)g_ro_hi); return; }
    const size_t len = e - s;
    uint8_t *raw = mmap(NULL, len + HUGE_SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (raw == MAP_FAILED) { fprintf(stderr, "[huge] 코드: 사본 자리를 못 얻었다\n"); return; }
    uint8_t *t = (uint8_t *)(((uintptr_t)raw + HUGE_SZ - 1) & ~(HUGE_SZ - 1));
    if (t > raw) munmap(raw, (size_t)(t - raw));
    if (t + len < raw + len + HUGE_SZ) munmap(t + len, (size_t)((raw + len + HUGE_SZ) - (t + len)));
    madvise(t, len, MADV_HUGEPAGE);
    memcpy(t, (const void *)s, len);
    if (mprotect(t, len, PROT_READ | PROT_EXEC) != 0
        || mremap(t, len, len, MREMAP_MAYMOVE | MREMAP_FIXED, (void *)s) != (void *)s) {
        munmap(t, len);
        fprintf(stderr, "[huge] 코드: 갈아 끼우기 실패 — 4 KB 그대로\n");
        return;
    }
    fprintf(stderr, "[huge] 코드 %lx-%lx (%lu KB) · AnonHugePages %lu KB\n",
            (unsigned long)s, (unsigned long)e, (unsigned long)(len >> 10), anon_huge_kb(s, e));
}

static void huge_bss(void)
{
    const uintptr_t a = ((uintptr_t)__bss_start + HUGE_SZ - 1) & ~(HUGE_SZ - 1), b = (uintptr_t)_end & ~(HUGE_SZ - 1);
    if (b <= a) return;
    const int r = madvise((void *)a, b - a, MADV_HUGEPAGE);
    fprintf(stderr, "[huge] .bss %lx-%lx (%lu MB) MADV_HUGEPAGE %s\n",
            (unsigned long)a, (unsigned long)b, (unsigned long)((b - a) >> 20), r ? "실패" : "됨");
}

void host_huge_self(void)
{
    const char *o = getenv("OSA_HUGE");
    if (o && o[0] == '0') return;
    huge_text();
    huge_bss();
}
