/*
 * tools/tests/device/bioslay.c — BIOS 메모리 배치 탐침 (부팅 직후, 메모리 관리자 없이)
 *
 * 무엇을 재나 — 메모리 관리자(JEMM386 X=TEST · EMM386 HIGHSCAN 류)가 보는 그 배치:
 *   · INT 12h (기본 메모리 KB) · BDA 40:0E (EBDA 세그먼트) · EBDA 첫 바이트 (KB 크기) · INT 15h AH=88h (확장 KB)
 *   · C000–FFFF 4 KB 페이지 지도: 'R' = 옵션 ROM (2 KB 경계의 55AA + 크기) · '.' = 빈 페이지 (마지막 바이트 빼고 전부 00 또는 FF —
 *     JEMM X=TEST 와 같은 기준) · '#' = 그 밖 (BIOS 런타임 · 데이터)
 *   · F 세그먼트(+ E 세그먼트)의 제조사 문자열
 * 출력: 화면(INT 21h AH=02) 과 포트 0xE9 둘 다 — 86Box 는 화면, 우리 앱은 로그로 읽는다.
 *
 * 86Box 기계별로 재기 (tools/86any.sh): FreeDOS 부팅 플로피 사본에 FDCONFIG.SYS = `SHELL=\FREEDOS\BIN\COMMAND.COM
 *   \FREEDOS\BIN /E:1024 /P=\FDAUTO.BAT` · FDAUTO.BAT = `BIOSLAY` 를 넣고 (mtools) `FDD=<img> tools/86any.sh <dir> start
 *   <machine> <gfx> -` → POST 경고를 넘긴 뒤 `shot`.  우리 앱은 FreeDOS 메뉴 5 (드라이버 없음) 로 부팅해 C:\BIOSLAY.COM.
 * 2026-10-22 실측 27 대 (요약): PS/2 포트 없는 보드 640K · PS/2 시대 639K (EBDA 1K, 한 대 638K) · E000–EFFF 를 비운 보드 12 ·
 *   쓰는 보드 15 — «E 세그먼트 비움» 은 실기 공통 배치가 아니다.
 */
#include "test_lib.h"

static void pc(char c)
{
    out_byte(DBG_E9, (unsigned char)c);
    _asm { mov dl, c
           mov ah, 2
           int 21h }
}
static void ps(const char *s) { while (*s) { if (*s == '\n') pc('\r'); pc(*s++); } }
static void ph(unsigned long v, int n) { while (n--) { unsigned d = (unsigned)(v >> (4 * n)) & 15u; pc((char)(d < 10 ? '0' + d : 'A' + d - 10)); } }
static void pd(unsigned v) { char b[6]; int i = 0; do { b[i++] = (char)('0' + v % 10); v /= 10; } while (v); while (i) pc(b[--i]); }

static unsigned char far *fp(unsigned seg, unsigned off) { return (unsigned char far *)(((unsigned long)seg << 16) | off); }

static unsigned int12(void) { unsigned r; _asm { int 12h
                                                   mov r, ax } return r; }
static unsigned int15_88(void) { unsigned r; _asm { mov ah, 88h
                                                      int 15h
                                                      jnc ok
                                                      xor ax, ax
                                                  ok: mov r, ax } return r; }

static char g_map[64];

static int match(unsigned seg, unsigned off, const char *s)
{
    while (*s) { if (*fp(seg, off++) != (unsigned char)*s++) return 0; }
    return 1;
}
static void vendor(void)
{
    static const char *const names[] = { "Award", "AMI", "American Megatrends", "Phoenix", "MR BIOS", "Microid", "IBM",
                                         "COMPAQ", "Quadtel", "SystemSoft", "Insyde", "SeaBIOS", "Acer", "Dell", 0 };
    unsigned seg, off; int k;
    for (seg = 0xF000; seg >= 0xE000; seg -= 0x1000) {
        for (k = 0; names[k]; k++)
            for (off = 0; off < 0xFFF0u; off++)
                if (match(seg, off, names[k])) {
                    unsigned i;
                    ps("vendor="); ps(names[k]); ps(" @"); ph(seg, 4); pc(':'); ph(off, 4); ps(" \"");
                    for (i = 0; i < 48; i++) { unsigned char c = *fp(seg, off + i); if (c < 0x20 || c > 0x7E) break; pc((char)c); }
                    ps("\"\n");
                    return;
                }
    }
    ps("vendor=?\n");
}

int main(void)
{
    unsigned i, p, ebda = *(unsigned far *)fp(0x40, 0x0E);
    ps("[BIOSLAY] int12="); pd(int12()); ps("K bda40e="); ph(ebda, 4);
    if (ebda >= 0x8000 && ebda < 0xA000) { ps(" ebdaKB="); pd(*fp(ebda, 0)); }
    ps(" int15_88="); pd(int15_88()); ps("K\n");

    for (i = 0; i < 64; i++) g_map[i] = 0;
    for (p = 0xC000; p < 0xF000; p += 0x80) {                 /* 옵션 ROM — 2 KB 경계 */
        if (*fp(p, 0) == 0x55 && *fp(p, 1) == 0xAA) {
            unsigned len = (unsigned)*fp(p, 2) * 512u, a;
            for (a = 0; a < len; a += 0x1000) g_map[((p - 0xC000u) >> 8) + (a >> 12)] = 'R';
            if (len & 0xFFF) g_map[((p - 0xC000u) >> 8) + (len >> 12)] = 'R';
        }
    }
    for (i = 0; i < 64; i++) {
        unsigned seg = 0xC000u + i * 0x100u, o; int used = 0;
        if (g_map[i]) continue;
        for (o = 0; o < 0xFFFu; o++) { unsigned char b = *fp(seg, o); if (b != 0 && b != 0xFF) { used = 1; break; } }
        g_map[i] = used ? '#' : '.';
    }
    for (i = 0; i < 64; i += 16) {
        unsigned k;
        ps("[BIOSLAY] "); ph(0xC0 + i, 2); ps("00: ");
        for (k = 0; k < 16; k++) pc(g_map[i + k]);
        ps("\n");
    }
    ps("[BIOSLAY] "); vendor();
    ps("[BIOSLAY] end\n");
    return 0;
}
