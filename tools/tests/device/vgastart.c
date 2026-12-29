/*
 * tools/tests/device/vgastart.c — 표시 시작주소가 «그 모든 입력» 을 통해 화면을 옮기는가.
 *
 * ★왜 이 축이 생겼나 (2026-08-25).  §scroll-push(4916fff4)가 시작주소를 «프레임마다
 * 레지스터에서 읽던 것» 에서 «쓰기 시점에 채우는 캐시» 로 바꿨는데, 그 캐시를 채우는
 * 훅이 CR0C/CR0D 두 개에만 걸려 있었다.  시작주소의 실제 입력은 그 둘이 아니다:
 *
 *     CR0C · CR0D · CR1B(비트16~18) · CR1D(비트19) · CR08(바이트 패닝)
 *     · S3 ma_ext(CR69/CR51)                          [cirrus_start_latch()]
 *
 * 그래서 Duke3D VESA 800x600 이 통째로 감겼다.  그런데 **기존 검증기 어느 축도 이걸
 * 못 잡았다** — 모드셋 축은 「모드에 어떻게 들어가는가」를 담고, 녹음된 dk800 스트림은
 * 시작주소를 0 으로 세팅하고 끝난다(CR1B=0x22 는 확장 비트 0·2·3 을 하나도 안 켠다).
 * 시작주소가 «움직이는» 것은 그 뒤 앱이 페이지를 넘길 때인데, 그 국면이 어느 축에도
 * 없었다.  이 파일이 그 자리를 메운다.
 *
 * ★골든이 필요 없다.  판정이 두 불변식이고 둘 다 게스트 안에서 닫힌다:
 *
 *   §order — 같은 레지스터 «상태» 면 쓰기 «순서» 와 무관하게 같은 화면이어야 한다.
 *            조합마다 두 번 쓴다: (하위16 → 확장) 과 (확장 → 하위16).  최종 상태가
 *            같으므로 CRC 가 같아야 한다.  ★캐시가 CR0C/0D 쓰기에만 갱신되면 전자는
 *            낡은 값으로 그리고 후자는 제대로 그려서 둘이 갈린다 — 그 결함을 정면으로
 *            겨눈 것이 이 불변식이다.
 *   §distinct — 서로 다른 시작주소는 서로 다른 화면이어야 한다.  하나라도 무시되면
 *            그 비트만 다른 조합들이 같은 CRC 로 뭉친다.
 *
 * 패턴은 vga_pat.h 의 해시 필드다 — 변위에 대한 자기유사도가 측정상 0.52%(바닥
 * 1/256=0.39%)라, 화면이 밀렸는데 CRC 가 우연히 같아지는 일이 없다.  옛 램프 패턴은
 * 그 값이 89.7% 였다(그 주석 참조).
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_pat.h"

#ifndef TAG
#define TAG "[VGASTART] "
#endif

extern unsigned int vbe_set_mode(unsigned int mode);
#pragma aux vbe_set_mode = "mov ax, 4F02h" "int 10h" parm [bx] value [ax] modify [];
extern unsigned int vbe_set_bank(unsigned int win, unsigned int bank);
#pragma aux vbe_set_bank = \
    "mov ax, 4F05h" "xor bh, bh" "int 10h" parm [bl] [dx] value [ax] modify [];
extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = "mov ah, 00h" "int 10h" parm [al] modify [ax];
extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];
static void dos_say(const char *t) { while (*t) dos_putch(*t++); }
static void dos_dec(unsigned int v)
{
    char b[6]; int n = 0;
    if (!v) { dos_putch('0'); return; }
    while (v) { b[n++] = (char)('0' + v % 10u); v /= 10u; }
    while (n--) dos_putch(b[n]);
}
extern unsigned int vbe_mode_info(unsigned int mode, void far *buf);
#pragma aux vbe_mode_info = \
    "mov ax, 4F01h" "int 10h" parm [cx] [es di] value [ax] modify [];

static void crtc_w(unsigned char idx, unsigned char val)
{ out_byte(0x3D4, idx); out_byte(0x3D5, val); }
static unsigned char crtc_r(unsigned char idx)
{ out_byte(0x3D4, idx); return in_byte(0x3D5); }

/* 카드마다 다른 것은 «확장 잠금 해제» 와 «확장 비트가 어느 레지스터에 있는가» 뿐이다.
 * 몸통은 공유하고 래퍼 TU 가 카드를 고른다 — vgamset.c / vgamsetv.c 와 같은 규약. */
#ifdef VGASTART_S3
#define CARD_NAME "s3"
static void card_unlock(void)
{
    crtc_w(0x38, 0x48);          /* CR38 — CRTC 레지스터 잠금 해제 (S3) */
    crtc_w(0x39, 0xA5);          /* CR39 — 시스템 확장 잠금 해제        */
}
/* S3 의 시작주소 확장은 CR69[4:0] (+ CR51[1:0] 이 비트 3:2 위에 겹친다). */
static void card_ext(unsigned char bits)     /* bits = 시작주소 비트 16~19 */
{ crtc_w(0x69, (unsigned char)(bits & 0x0F)); }
static unsigned char card_ext_r(void) { return (unsigned char)(crtc_r(0x69) & 0x0F); }
#else
#define CARD_NAME "cirrus"
static void card_unlock(void)
{ out_byte(0x3C4, 0x06); out_byte(0x3C5, 0x12); }   /* SR06 — Cirrus 확장 해제 */
/* Cirrus: 비트16=CR1B[0] · 비트17=CR1B[2] · 비트18=CR1B[3] · 비트19=CR1D[7].
 * ★CR1B 의 나머지 비트(1·4·5 = 인터레이스·피치 확장 등)는 건드리지 않는다 — 읽고
 *   그 자리를 보존한다.  모드가 세팅해 둔 값을 지우면 기하가 통째로 바뀌어, 이 축이
 *   재려는 것(시작주소)이 아니라 다른 것을 재게 된다. */
static void card_ext(unsigned char bits)
{
    unsigned char b = (unsigned char)(crtc_r(0x1B) & ~0x0D);
    if (bits & 0x01) b |= 0x01;                    /* 비트16 */
    if (bits & 0x02) b |= 0x04;                    /* 비트17 */
    if (bits & 0x04) b |= 0x08;                    /* 비트18 */
    crtc_w(0x1B, b);
    crtc_w(0x1D, (unsigned char)((crtc_r(0x1D) & 0x7F) | ((bits & 0x08) ? 0x80 : 0)));
}
static unsigned char card_ext_r(void)
{
    unsigned char b = crtc_r(0x1B), r = 0;
    if (b & 0x01) r |= 0x01;
    if (b & 0x04) r |= 0x02;
    if (b & 0x08) r |= 0x04;
    if (crtc_r(0x1D) & 0x80) r |= 0x08;
    return r;
}
#endif

static void set_low16(unsigned int v)
{ crtc_w(0x0C, (unsigned char)(v >> 8)); crtc_w(0x0D, (unsigned char)(v & 0xFF)); }
static void set_pan(unsigned char p)     /* CR08 비트 6:5 — 바이트 패닝 */
{ crtc_w(0x08, (unsigned char)((crtc_r(0x08) & ~0x60) | ((p & 3) << 5))); }

#define MODE      0x103u        /* 800x600x8 — Duke3D 가 쓰는 그 모드 */
#define SCR_W      800u
#define SCR_H      600u
/* 카드마다 «오라클로 잰» §distinct 기대값.  지어낸 값이 아니다 — 86Box 를 같은
 * .COM 으로 돌려 읽었다(Cirrus GD5446 4MB: 29). */
#ifndef EXPECT_DUP
#define EXPECT_DUP  29u
#endif

#define FILL_BYTES  0x200000UL  /* 2 MB — 확장 비트가 가리키는 곳까지 패턴으로 덮는다 */

/* ★뱅크 크기를 «가정하지 않는다».  VBE 창 granularity 는 모드가 정하는 값이고,
 * 64 KB 라고 넘겨짚으면 채우기가 실제로는 그 몇분의 일만 덮는다 — 그러면 확장
 * 비트가 가리키는 자리는 0 인 채로 남고, 화면은 «검게» 나온다.  그걸 「시작주소가
 * 안 먹는다」로 읽을 뻔했다(2026-08-25, 우리 축과 86Box 축이 «둘 다» 검게 나와서야
 * 내 테스트 쪽 결함인 것이 갈렸다).  그래서 4F01 로 읽어서 쓴다. */
static unsigned char far mi[256];
static unsigned int  gran_kb, winsize_kb, bpsl;

static unsigned long crcs[160];
static unsigned int  ncrc;

/* 한 조합을 «두 순서» 로 쓰고 각각의 화면 CRC 를 낸다. */
/* ★ut_crc 는 «마지막 capture» 를 해싱한다 — ut_capture() 를 먼저 부르지 않으면 낡은
 * 캡처를 계속 해싱한다.  실측 2026-08-25: 화면 내용이 완전히 다른 두 런에서 CRC 가
 * 똑같이 78b01187 로 나왔고, 그걸 「시작주소가 안 먹는다」로 읽을 뻔했다.
 * settle 은 vgamset 과 같은 12 프레임 — 3 은 렌더가 게시하기 전에 찍는다. */
static int shot_crc(unsigned long *out)
{
    unsigned int dims[6];
    ut_settle(12);
    if (!ut_capture(0x01, dims)) return 0;
    return ut_crc(dims[0], dims[1], 0, 0, out);
}

static int one(unsigned int low, unsigned char ext, unsigned char pan,
               unsigned long *ca, unsigned long *cb)
{
    /* 순서 A — 하위16 먼저, 확장 나중.  ★캐시가 CR0C/0D 에만 걸려 있으면 여기서
     * 확장 비트가 캐시에 안 들어간다(= 옛 주소로 그린다). */
    set_pan(0); set_low16(0); card_ext(0);
    set_low16(low); card_ext(ext); set_pan(pan);
    if (!shot_crc(ca)) return 0;

    /* 순서 B — 확장 먼저, 하위16 나중.  최종 레지스터 상태는 A 와 같다. */
    set_pan(0); set_low16(0); card_ext(0);
    set_pan(pan); card_ext(ext); set_low16(low);
    if (!shot_crc(cb)) return 0;
    return 1;
}

int main(void)
{
    static const unsigned int LOW[2] = { 0x0000u, 0x1234u };
    static const unsigned char PAN[2] = { 0u, 2u };
    unsigned int bank, x, y, i, li, pi, order_bad = 0, dup = 0, ok = 0;
    unsigned char ext;
    unsigned long ca, cb;

    log_str(TAG); log_str("card=" CARD_NAME " mode="); log_hex16(MODE); log_nl();
    if (!ut_arm()) { log_str(TAG); log_str("FAIL unit tester 없음"); log_nl(); return 1; }
    if (vbe_set_mode(MODE) != 0x004Fu) {
        log_str(TAG); log_str("FAIL vbe_set_mode"); log_nl(); return 1;
    }
    card_unlock();

    if (vbe_mode_info(MODE, (void far *)mi) != 0x004Fu) {
        log_str(TAG); log_str("FAIL vbe_mode_info"); log_nl(); return 1;
    }
    gran_kb    = *(unsigned int far *)(mi + 4);
    winsize_kb = *(unsigned int far *)(mi + 6);
    bpsl       = *(unsigned int far *)(mi + 16);
    log_str(TAG); log_str("gran="); log_dec(gran_kb);
    log_str("KB win="); log_dec(winsize_kb);
    log_str("KB pitch="); log_dec(bpsl); log_nl();
    if (!gran_kb) { log_str(TAG); log_str("FAIL gran=0"); log_nl(); return 1; }

    /* VRAM 을 통째로 패턴으로 채운다.  ★확장 비트가 가리키는 자리가 0 이면 «다른
     * 주소인데 같은(검은) 화면» 이 나와 §distinct 가 거짓 실패한다. */
    pat_setup(1024u, 1024u, 0u);   /* 패턴을 1024x1024 가상면으로 — VRAM 을 그 위의 선형 오프셋으로 훑는다 */
    {
        unsigned long gran = (unsigned long)gran_kb << 10;      /* 뱅크 하나가 옮기는 바이트 */
        unsigned long wsz  = (unsigned long)winsize_kb << 10;   /* 창에 보이는 바이트   */
        unsigned long base;
        unsigned int  n, k;
        if (wsz > 0x10000UL) wsz = 0x10000UL;                   /* 64 KB 세그먼트 한 개 */
        for (bank = 0, base = 0; base < FILL_BYTES; bank++, base += gran) {
            unsigned char far *w = (unsigned char far *)MK_FP(0xA000, 0);
            if (vbe_set_bank(0, bank) != 0x004Fu) break;
            /* 창에서 «이번 뱅크가 새로 여는» 만큼만 쓴다 — 창이 granularity 보다
             * 크면 다음 뱅크와 겹치므로, 겹치는 부분을 또 쓰면 낭비다. */
            n = (unsigned int)((gran < wsz) ? gran : wsz);
            for (k = 0; k < n; k++) {
                unsigned long off = base + k;
                w[k] = pat_pixel((unsigned int)(off & 1023u),
                                 (unsigned int)((off >> 10) & 1023u), 255u);
            }
            if (n == 0) break;
        }
    }
    vbe_set_bank(0, 0);
    log_str(TAG); log_str("fill banks="); log_dec(bank); log_nl();

    for (li = 0; li < 2; li++)
    for (ext = 0; ext < 16; ext++)
    for (pi = 0; pi < 2; pi++) {
        if (!one(LOW[li], ext, PAN[pi], &ca, &cb)) {
            log_str(TAG); log_str("FAIL ut_crc"); log_nl(); return 1;
        }
        ok++;
        log_str(TAG); log_str("low="); log_hex16(LOW[li]);
        log_str(" ext="); log_hex8(ext);
        log_str(" pan="); log_hex8(PAN[pi]);
        log_str(" extRB="); log_hex8(card_ext_r());
        log_str(" crcA="); log_hex32(ca);
        log_str(" crcB="); log_hex32(cb);
        if (ca != cb) { log_str(" ★ORDER"); order_bad++; }
        for (i = 0; i < ncrc; i++)
            if (crcs[i] == ca) { log_str(" ★DUP"); dup++; break; }
        if (ncrc < (sizeof crcs / sizeof crcs[0])) crcs[ncrc++] = ca;
        log_nl();
    }

    /* ★판정은 §order «만» 하드 게이트다.
     *
     * §distinct 는 처음에 「0 이어야 한다」로 걸었는데, 86Box 와 대조하니 오라클도
     * 정확히 같은 수(Cirrus 4MB: 29/64)를 낸다 — 실제 카드에서도 어떤 조합들은 같은
     * 화면을 낸다(주소가 표시 마스크에서 되감기는 경우 등).  그러니 0 은 우리 결함이
     * 아니라 «내 기대» 가 틀린 것이었다.  그래서 숫자는 계속 보고하되 게이트는 카드마다
     * 오라클로 «잰» 값과 같은지로 본다.  지어낸 기준을 게이트로 쓰면 영구 빨강이 되고,
     * 영구 빨강은 다음 진짜 회귀를 가린다.
     *
     * ★§order 가 이 축의 값어치다.  같은 레지스터 상태면 쓰기 순서와 무관해야 한다는
     * 것은 카드가 아니라 «논리» 라 오라클을 안 물어도 된다.  실측:
     *     수정 전(12d0f3f8)  order 31 / distinct 62
     *     수정 후(bced1410)  order  0 / distinct 29   ← 86Box 와 동일 */
    log_str(TAG); log_str("조합 "); log_dec(ok);
    log_str(" · §order 위반 "); log_dec(order_bad);
    log_str(" · §distinct 위반 "); log_dec(dup);
    log_str(" (기준 distinct="); log_dec(EXPECT_DUP); log_str(")");
    log_str(" — "); log_pass(order_bad == 0 && dup == EXPECT_DUP); log_nl();
    /* ★판정을 «화면에» 찍고 멈춘다.  86Box 에는 포트 0xE9 콘솔이 없어 위 보고 줄이
     * 오라클 축에는 안 남는다 — 두 축의 판정을 나란히 놓는 유일한 채널이 화면이다.
     * 텍스트 모드로 돌아가 요약을 찍고 무한 대기하면, 두 축에서 아무 때나 스크린샷을
     * 찍어 «같은 질문에 두 기계가 뭐라 답했는지» 를 바로 읽을 수 있다. */
    int10_set_mode(3);
    dos_say("VGASTART " CARD_NAME "  combos="); dos_dec(ok);
    dos_say("  order-viol="); dos_dec(order_bad);
    dos_say("  distinct-viol="); dos_dec(dup);
    dos_say((order_bad == 0 && dup == EXPECT_DUP) ? "  PASS\r\n" : "  FAIL\r\n");
    dos_say("gran="); dos_dec(gran_kb); dos_say("KB win="); dos_dec(winsize_kb);
    dos_say("KB pitch="); dos_dec(bpsl); dos_say("\r\n");
    for (;;) { }

    /* (아래는 남겨 둔다 — 픽셀 대조가 필요할 때 위 두 줄을 지우면 그래픽 화면으로 선다.)
     * ★끝나고 «고정 조합» 으로 멈춰 선다.  86Box 에는 포트 0xE9 콘솔이 없어 위 보고
     * 줄이 오라클 축에는 안 남는다 — 두 축을 나란히 놓는 유일한 채널이 화면이다.
     * 테스트가 그냥 끝나면 화면이 텍스트로 돌아가 버려 찍을 것이 없다.  그래서 한
     * 조합(하위16=0x1234 · 확장=비트18 · 패닝 0)으로 세워 두고 무한 대기한다:
     * 두 축에서 아무 때나 찍어도 같은 순간이다. */
    set_pan(0); set_low16(0); card_ext(0);
    set_low16(0x1234u); card_ext(0x00u); set_pan(0);   /* ★확장 비트 없이 «하위16만» — 채운 영역 «안» 인 것이 확실한 조합부터 양축을 맞춘다 */
    log_str(TAG); log_str("held low=1234 ext=00 pan=00 — 양축 스크린샷 지점"); log_nl();
    log_str(TAG); log_str("end"); log_nl();
    for (;;) { }
}
