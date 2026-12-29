/* tools/xkey.c — X 디스플레이에 키 조합을 «그대로» 누른다 (XTest · 키 코드 직접).
 *
 *   xkey <DISPLAY> <hold_ms> <keysym>...      예) xkey :233 300 Control_L F5
 *   앞에서부터 차례로 누르고 hold_ms 뒤 거꾸로 뗀다.  레벨·수식키를 스스로 끼워 넣지 않는다.
 *
 * 왜 (12-12 · Ubuntu 26.04 · xkb-data 2.46): F 키의 형이 5 단계 «CTRL+ALT» 라 xdotool 3.20160805 가
 *   F5 를 내려고 Alt 를 끼워 넣는다 (`xdotool key F5` = Alt+F5 · `ctrl+F5` = Ctrl+Alt+F5 = 콘솔 전환 →
 *   F5 누름이 사라짐) — xev 실측.  Xvfb 는 xkbcomp·xmodmap 키맵 교체를 안 받았다.
 *   bench-app.sh 의 DOSBox 캡처 (Ctrl+F5) 와 키 누름 (hold) 이 이걸 쓴다.
 *
 * 빌드: gcc -O2 -o build/xkey tools/xkey.c -lX11 -lXtst  (bench-app.sh 가 없으면 만든다)
 */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <X11/Xlib.h>
#include <X11/keysym.h>
#include <X11/extensions/XTest.h>

int main(int argc, char **argv)
{
    if (argc < 4) { fprintf(stderr, "usage: xkey <DISPLAY> <hold_ms> <keysym>...\n"); return 2; }
    Display *d = XOpenDisplay(argv[1]);
    if (!d) { fprintf(stderr, "xkey: cannot open display %s\n", argv[1]); return 1; }
    int n = argc - 3, ms = atoi(argv[2]);
    KeyCode kc[16];
    if (n > 16) n = 16;
    for (int i = 0; i < n; i++) {
        KeySym ks = XStringToKeysym(argv[3 + i]);
        kc[i] = ks == NoSymbol ? 0 : XKeysymToKeycode(d, ks);
        if (!kc[i]) { fprintf(stderr, "xkey: no keycode for '%s'\n", argv[3 + i]); XCloseDisplay(d); return 1; }
    }
    for (int i = 0; i < n; i++) { XTestFakeKeyEvent(d, kc[i], True, CurrentTime); XFlush(d); usleep(20000); }
    usleep((useconds_t)ms * 1000u);
    for (int i = n - 1; i >= 0; i--) { XTestFakeKeyEvent(d, kc[i], False, CurrentTime); XFlush(d); usleep(20000); }
    XCloseDisplay(d);
    return 0;
}
