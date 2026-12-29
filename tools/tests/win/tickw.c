/*
 * tools/tests/win/tickw.c — TICKW.EXE: Win95 위 GetTickCount 의 «오르는 모양» 을 잰다 (Win32 콘솔, wcc386 -bt=nt).
 *
 * WinTach 같은 앱은 GetTickCount 를 바쁘게 불러 기다리고(지연 함수) 그것으로 시간을 잰다.  틱이 언제·얼마씩 오르는지가
 * 실기와 다르면 대기 길이도, 점수도, (같은 시간원을 쓰는) 입력 응답도 달라진다.  그래서 세 축(우리 · 86Box · DOSBox-X)에서
 * 같은 프로그램으로 본다:
 *   ① 5 초 동안 GetTickCount 가 바뀔 때마다 — 증가폭(ms) 과 그 사이에 흐른 QueryPerformanceCounter · RDTSC
 *   ② 바쁜 대기 delay(N) (WinTach 지연 함수와 같은 모양: 틱 경계에 맞춘 뒤 N ms 지날 때까지 GetTickCount) 의 실제 길이 (QPC)
 *   ③ 5 초 동안 RDTSC 만 연달아 읽어 «읽기 사이 간격» 분포 — 게스트 실행이 끊긴 구간(인터럽트 처리·스레드 전환·
 *      VMM 이 게스트를 못 돌린 시간)이 얼마나 길게·자주 있는가.  게스트 TSC 는 벽시계 기울기라 끊김이 그대로 보인다.
 * 결과 = C:\TICKW.TXT.  호스트는 시작·끝을 벽시계로 따로 잰다.
 * `TICKW <초> [문턱 us]` = ③ 만 그 초 동안 (문턱 이상 공백은 전부 시각 기록 · 기본 1000) (드문 긴 공백의 표본을 늘린다 · 클럭은 QPC 0.5 초로 잰다).  인수 없음 = 셋 다 (③ 5 초).
 * `TICKW <초> <문턱 us> <주기 ms>` = 위와 같고 ③ 동안 timeBeginPeriod(주기) — VTD 가 PIT 를 그 주기로 다시 짠다 (1 = 1 kHz 틱).
 *   ③ 은 «1 us 이상 공백» 의 수와 합도 찍는다 — 인터럽트 하나가 게스트 프로그램에서 빼앗은 시간의 평균 (틱 경로 단가).
 * `TICKW <초> <문턱> <주기> spin` = ③ 대신 그 초 동안 ALU 만 돈다 (RDTSC 없음 · 2^20 바퀴마다 GetTickCount) — 호스트 프로파일러가
 *   «인터럽트가 아닌 일» 을 블록 한두 개로 가를 수 있게 (RDTSC 는 JIT 에서 C 로 나간다 — 그 길이 인터럽트 길과 섞인다).
 */
#include <windows.h>
#include <mmsystem.h>
#include <stdio.h>
#include <stdlib.h>

static unsigned __int64 rdtsc(void);
#pragma aux rdtsc = 0x0F 0x31 value [edx eax];

#define MAXD 256
static unsigned long dcnt[MAXD + 1];          /* 증가폭 히스토그램 (ms, 마지막 칸 = 그 이상) */
static double qmin = 1e30, qmax = 0, qsum = 0; static unsigned long qn = 0;
#define MAXBIG 16384
static unsigned __int64 bt[MAXBIG]; static unsigned long bd[MAXBIG];   /* ③ 1 ms 넘는 공백 전부 — 시작 · 길이 */

int main(int argc, char **argv)
{
    FILE *f = fopen("C:\\TICKW.TXT", "w");
    LARGE_INTEGER qf, q0, q1, qa, qb;
    DWORD t, t0, tprev; unsigned __int64 r0, rprev, r;
    int i, n;
    const unsigned secs = argc > 1 ? (unsigned)atoi(argv[1]) : 0u;
    const unsigned bigus = argc > 2 ? (unsigned)atoi(argv[2]) : 1000u;   /* 시각을 남길 공백 문턱 */
    const unsigned period = argc > 3 ? (unsigned)atoi(argv[3]) : 0u;     /* timeBeginPeriod (ms) · 0 = 안 건드린다 */
    double mhz;
    if (!f) return 1;
    QueryPerformanceFrequency(&qf);
    fprintf(f, "QPC freq %lu\n", (unsigned long)qf.LowPart);
    if (secs && argc > 4 && argv[4][0] == 's') {  /* spin — ALU 만 */
        DWORD s0 = GetTickCount(); unsigned long x = 1, k = 0;
        if (period) timeBeginPeriod(period);
        for (;;) { x = x * 1103515245u + 12345u; if ((++k & 0xFFFFFu) == 0 && GetTickCount() - s0 >= secs * 1000u) break; }
        if (period) timeEndPeriod(period);
        fprintf(f, "spin %u s period %u ms: %lu M 바퀴 (x=%lu)\n", secs, period, k >> 20, x);
        fprintf(f, "END\n"); fclose(f); return 0;
    }
    if (secs) {                                   /* ③ 만 — 클럭 보정 0.5 초 */
        QueryPerformanceCounter(&q0); r0 = rdtsc();
        do QueryPerformanceCounter(&q1); while ((q1.QuadPart - q0.QuadPart) * 2 < qf.QuadPart);
        r = rdtsc();
        mhz = (double)(r - r0) / ((double)(q1.QuadPart - q0.QuadPart) * 1e6 / (double)qf.QuadPart);
        goto gaps;
    }
    /* ① 틱 변화 5 초 */
    tprev = GetTickCount(); while ((t = GetTickCount()) == tprev) ;
    t0 = tprev = t; QueryPerformanceCounter(&q0); qa = q0; r0 = rprev = rdtsc();
    fprintf(f, "first edges (tick delta ms | qpc us since prev edge | rdtsc since prev edge)\n");
    n = 0;
    while (t - t0 < 5000u) {
        DWORD u = GetTickCount();
        if (u != t) {
            double us;
            QueryPerformanceCounter(&qb); r = rdtsc();
            us = (double)(qb.QuadPart - qa.QuadPart) * 1e6 / (double)qf.QuadPart;
            { DWORD d = u - t; dcnt[d > MAXD ? MAXD : d]++; }
            if (us < qmin) qmin = us; if (us > qmax) qmax = us; qsum += us; qn++;
            if (n < 40) fprintf(f, "%lu | %.0f | %lu\n", (unsigned long)(u - t), us, (unsigned long)(r - rprev));
            n++; t = u; qa = qb; rprev = r;
        }
    }
    QueryPerformanceCounter(&q1); r = rdtsc();
    fprintf(f, "edges %lu in tick 5000 ms: qpc %.1f ms · rdtsc %lu M\n", qn,
            (double)(q1.QuadPart - q0.QuadPart) * 1e3 / (double)qf.QuadPart, (unsigned long)((r - r0) / 1000000u));
    fprintf(f, "edge interval qpc us: min %.0f avg %.0f max %.0f\n", qmin, qn ? qsum / qn : 0, qmax);
    fprintf(f, "delta histogram (ms:count):");
    for (i = 0; i <= MAXD; i++) if (dcnt[i]) fprintf(f, " %d:%lu", i, dcnt[i]);
    fprintf(f, "\n");
    /* ② 바쁜 대기 delay(N) */
    {   static const int ns[] = { 1, 5, 10, 20, 50, 100, 1000 };
        for (i = 0; i < (int)(sizeof ns / sizeof ns[0]); i++) {
            DWORD a, s; int k; double us_sum = 0, us_min = 1e30, us_max = 0;
            for (k = 0; k < 10; k++) {
                a = GetTickCount(); while ((s = GetTickCount()) == a) ;       /* 틱 경계에 맞춘다 */
                QueryPerformanceCounter(&qa);
                while (GetTickCount() - s < (DWORD)ns[i]) ;
                QueryPerformanceCounter(&qb);
                {   double us = (double)(qb.QuadPart - qa.QuadPart) * 1e6 / (double)qf.QuadPart;
                    us_sum += us; if (us < us_min) us_min = us; if (us > us_max) us_max = us; }
                if (ns[i] >= 1000 && k >= 2) break;
            }
            fprintf(f, "delay(%d): qpc us min %.0f avg %.0f max %.0f\n", ns[i], us_min, us_sum / (ns[i] >= 1000 ? 3 : 10), us_max);
        }
    }
    mhz = (double)(r - r0) / ((double)(q1.QuadPart - q0.QuadPart) * 1e6 / (double)qf.QuadPart);
    /* ③ RDTSC 간격 — 클럭은 ① 의 RDTSC÷QPC 로 잰다 (인수 판은 위의 보정) */
gaps:
    {   static const unsigned lim[] = { 20, 50, 100, 200, 500, 1000, 2000, 5000 };   /* us */
        unsigned long cnt[9] = { 0 }, big = 0; unsigned __int64 a, b, end, cpu, mx = 0, d;
        unsigned long bigat[16]; int nb = 0, j; unsigned __int64 t5[64], a0; unsigned long d5[64]; int n5 = 0;
        unsigned __int64 lc[8], lbig, lsm, ssum = 0; unsigned long sn = 0; int nbig = 0;
        cpu = (unsigned __int64)mhz; if (!cpu) cpu = 1;
        lsm = cpu;                                 /* 1 us — 루프 한 바퀴보다 충분히 길다 (86Box 의 1 ms 틱이 3 us 아래였다) */
        if (period) timeBeginPeriod(period);
        for (j = 0; j < 8; j++) lc[j] = cpu * lim[j];
        lbig = cpu * (bigus ? bigus : 1000u);      /* 루프 안에 나눗셈을 두지 않는다 — 루프가 작아야 밖에서 끊김이 보인다 */
        a = rdtsc(); a0 = a; end = a + cpu * 1000000u * (secs ? secs : 5u); b = a;
        while (b < end) {
            b = rdtsc(); d = b - a; a = b;
            if (d < lsm) { cnt[0]++; continue; }
            sn++; ssum += d;
            if (d >= lbig && nbig < MAXBIG) { bt[nbig] = b - d - a0; bd[nbig++] = (unsigned long)(d / cpu); }
            if (d < lc[0]) { cnt[0]++; continue; }
            if (d > mx) mx = d;
            for (j = 1; j < 8 && d >= lc[j]; j++) ;
            cnt[j]++;
            if (j >= 6 && nb < 16) bigat[nb++] = (unsigned long)(d / cpu);
            if (j >= 5 && n5 < 64) { t5[n5] = b - d - a0; d5[n5++] = (unsigned long)(d / cpu); }   /* >=500us 공백의 시작 시각 — 주기를 본다 */
        }
        if (period) timeEndPeriod(period);
        fprintf(f, "rdtsc gaps %u s @ %.1f MHz: max %lu us\n", secs ? secs : 5u, mhz, (unsigned long)(mx / cpu));
        fprintf(f, "period %u ms · gaps >=1us: n %lu sum %.1f ms avg %.1f us\n", period, sn,
                (double)ssum / (double)cpu / 1000.0, sn ? (double)ssum / (double)cpu / (double)sn : 0.0);
        fprintf(f, "gap hist(us): <20:%lu 20-50:%lu 50-100:%lu 100-200:%lu 200-500:%lu 500-1000:%lu 1-2ms:%lu 2-5ms:%lu >=5ms:%lu\n",
                cnt[0], cnt[1], cnt[2], cnt[3], cnt[4], cnt[5], cnt[6], cnt[7], cnt[8]);
        fprintf(f, "first gaps >=1ms (us):");
        for (j = 0; j < nb; j++) fprintf(f, " %lu", bigat[j]);
        fprintf(f, "\n"); (void)big;
        fprintf(f, "gaps >=500us: start ms (+since prev gap ms) dur us\n");
        for (j = 0; j < n5; j++)
            fprintf(f, "%.2f (+%.2f) %lu\n", (double)t5[j] / (double)cpu / 1000.0,
                    j ? (double)(t5[j] - t5[j - 1]) / (double)cpu / 1000.0 : 0.0, d5[j]);
        /* 1 ms 넘는 공백 전부 — 주기·VMM 로그와 맞추기용.  rdtsc0 = ③ 시작의 게스트 TSC 절대값 */
        fprintf(f, "rdtsc0 %lu %lu · big gaps (>=%uus) %d: start ms · dur us\n", (unsigned long)(a0 >> 32), (unsigned long)a0, bigus, nbig);
        for (j = 0; j < nbig; j++)
            fprintf(f, "B %.3f %lu\n", (double)bt[j] / (double)cpu / 1000.0, bd[j]);
    }
    fprintf(f, "END\n");
    fclose(f);
    return 0;
}
