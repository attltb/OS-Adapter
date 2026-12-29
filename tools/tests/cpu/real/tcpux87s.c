/*
 * tools/tests/cpu/real/tcpux87s.c — 페이지 경계에 «걸친» x87 저장 (KNOWN-ANSWER 자기검사)
 *
 * 무엇을 무는가: x87 mem 폼의 저장이 4 KB 페이지 경계를 걸치면 호스트 주소를 줄 수 없어 해결자(`jit_x87_ptr`)가
 * staging 버퍼를 주고 «되쓰기 예약» 을 남긴다.  실리콘이 버퍼에 쓴 뒤, op 뒤의 코드 구멍(레시피 12 `x87_wb`)이 예약을
 * 보고 공용 스텁을 불러 두 페이지로 흘린다 (§x87m-res).  이 경로는 드물어서 다른 클래스가 안 밟는다 — 여기서 밟는다.
 *
 * 정답: 같은 명령을 «걸치지 않는» 기준 자리에 한 번 실행한 바이트 (빠른 길 — 호스트 주소로 직접).  걸친 자리의 결과가
 *   그것과 같고, 앞뒤 가드 바이트가 그대로여야 한다.  두 결과 모두 실리콘이 계산하므로 값 규칙이 아니라 «전달» 을 본다.
 * 폼: FST m32 · FSTP m32/m64/m80 · FISTP m16/m32/m64 · FBSTP m80.  걸침 k = 1 … len−1 (경계 앞에 k 바이트).
 * 출력: 폼마다 `[testcpu] <tag> pass|FAIL …` · `[testcpu] selfcheck P=.. F=..` · `[testcpu] end`.
 */
#include "testcpu_common.h"

typedef struct { const char *tag; unsigned char op, modrm, len; } sform_t;
/* ModRM: mod=00 · reg=/n · rm=111 ([bx]) */
static const sform_t g_forms[] = {
    { "fst_m32",    0xD9, (2u << 3) | 7u, 4 },
    { "fstp_m32",   0xD9, (3u << 3) | 7u, 4 },
    { "fstp_m64",   0xDD, (3u << 3) | 7u, 8 },
    { "fstp_m80",   0xDB, (7u << 3) | 7u, 10 },
    { "fistp_m16",  0xDF, (3u << 3) | 7u, 2 },
    { "fistp_m32",  0xDB, (3u << 3) | 7u, 4 },
    { "fistp_m64",  0xDF, (7u << 3) | 7u, 8 },
    { "fbstp_m80",  0xDF, (6u << 3) | 7u, 10 },
};
#define NFORMS (int)(sizeof(g_forms) / sizeof(g_forms[0]))

/* 1234.75 (double) — 정확히 표현되고, 정수 저장은 반올림(1235)을 지난다 */
static const unsigned char g_src[8] = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x4B, 0x93, 0x40 };
static unsigned char g_buf[8192 + 256];
static unsigned char g_code[32];
static unsigned char g_ref[16];
static unsigned short g_fails[NFORMS], g_cases[NFORMS], g_bad_k[NFORMS];

/* fninit · fld qword [g_src] · <저장> [bx] · ret  (BX = 목적지 오프셋) */
static void run_store(const sform_t *f, unsigned short dst)
{
    int n = 0;
    g_code[n++] = 0xBB; g_code[n++] = (unsigned char)dst; g_code[n++] = (unsigned char)(dst >> 8);   /* mov bx, dst */
    g_code[n++] = 0xDB; g_code[n++] = 0xE3;                                                          /* fninit */
    g_code[n++] = 0xDD; g_code[n++] = 0x06;                                                          /* fld qword [src] */
    g_code[n++] = (unsigned char)(unsigned)(void *)g_src; g_code[n++] = (unsigned char)((unsigned)(void *)g_src >> 8);
    g_code[n++] = f->op; g_code[n++] = f->modrm;                                                     /* 저장 [bx] */
    g_code[n++] = 0xDB; g_code[n++] = 0xE3;                                                          /* fninit (fst 의 스택 정리) */
    g_code[n++] = 0xC3;
    ((void (*)(void))(void *)g_code)();
}

void main(void)
{
    int i, k, j, P = 0, F = 0;
    unsigned long linbase, lin0, bnd;
    unsigned short off_b, off_ref;
    out_word(DBG_IODEBUG, DBG_BREAK_CMD);
    (void)in_word(DBG_IODEBUG);                  /* 실행 모드 — 이 시험은 모드가 하나다 */

    /* 버퍼 안의 4 KB 경계 하나 (선형 = DS<<4 + 오프셋).  기준 자리는 같은 버퍼의 경계에서 먼 곳. */
    linbase = (unsigned long)read_ds() << 4;     /* tiny 모델: CS == DS */
    lin0 = linbase + (unsigned)(void *)g_buf + 64u;
    bnd  = (lin0 + 0xFFFul) & ~0xFFFul;
    off_b = (unsigned short)(bnd - linbase);
    off_ref = (unsigned short)(off_b + 2048u);   /* 같은 페이지 한가운데 — 안 걸친다 */

    e9s("[testcpu] begin n="); e9hex(NFORMS, 2); e9s(" x87-straddle-store known-answer\n");
    out_word(DBG_IODEBUG, DBG_TSC_PAUSE_CMD);
    for (i = 0; i < NFORMS; i++) {
        const sform_t *f = &g_forms[i];
        unsigned char *ref = (unsigned char *)off_ref;
        for (j = 0; j < 16; j++) ref[j] = 0xCC;
        run_store(f, off_ref);
        for (j = 0; j < f->len; j++) g_ref[j] = ref[j];
        g_cases[i] = 0; g_fails[i] = 0; g_bad_k[i] = 0;
        for (k = 1; k < f->len; k++) {
            unsigned short dst = (unsigned short)(off_b - (unsigned)k);   /* 경계 앞 k 바이트 · 뒤 len−k 바이트 */
            unsigned char *p = (unsigned char *)dst;
            int bad = 0;
            for (j = -4; j < f->len + 4; j++) p[j] = 0xCC;
            run_store(f, dst);
            for (j = 0; j < f->len; j++) if (p[j] != g_ref[j]) bad = 1;
            for (j = -4; j < 0; j++) if (p[j] != 0xCC) bad = 1;
            for (j = f->len; j < f->len + 4; j++) if (p[j] != 0xCC) bad = 1;
            g_cases[i]++;
            if (bad) { g_fails[i]++; if (!g_bad_k[i]) g_bad_k[i] = (unsigned short)k; }
        }
    }
    out_word(DBG_IODEBUG, DBG_TSC_RESUME_CMD);

    for (i = 0; i < NFORMS; i++) {
        if (!g_fails[i]) { P++; e9s("[testcpu] "); e9s(g_forms[i].tag); e9s(" pass\n"); }
        else {
            F++;
            e9s("[testcpu] "); e9s(g_forms[i].tag); e9s(" FAIL fails="); e9hex(g_fails[i], 2);
            e9s("/"); e9hex(g_cases[i], 2); e9s(" first_k="); e9hex(g_bad_k[i], 2); e9c('\n');
        }
    }
    e9s("[testcpu] selfcheck P="); e9hex(P, 2); e9s(" F="); e9hex(F, 2); e9c('\n');
    e9s("[testcpu] end\n");
}
