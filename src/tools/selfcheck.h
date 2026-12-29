#ifndef TOOLS_SELFCHECK_H
#define TOOLS_SELFCHECK_H

#include <efi.h>
#ifndef EFI_BUILD_NO_POSIX
#include <stdlib.h>          /* getenv */
#endif

/*
 * selfcheck.h — 「상시 자가검사」 계열의 공통 게이트.
 *
 * 이 계열은 «타이머/디스크/SB16 이 자기 약속을 지켰는가» 를 재는 값싼 검사들이고
 * (DESIGN-GUEST-TIMER §0.2(3)), 설계상으로는 항상 켜져 있는 것이 원칙이었다.
 * ★그러나 실사용에서 두 가지가 걸린다 (사용자 결정, 2026-08-17):
 *   - **로그량**: `[sb16-selfcheck]` 는 블록 IRQ 512 회마다 → 재생 중 초당 2 줄.
 *   - **부하**: 사건마다 `rdtsc` 를 치는 검사가 있다(블록 IRQ·디스크 명령).
 * 그래서 **기본 OFF**, `SELFCHECK=1` 로 켠다.
 *
 * ★게이트는 «재고 찍는 것» 에만 건다.  검사가 지키던 **동작** (정숙 ack, 게스트
 * TSC 동결, 큐 catch-up 등)은 게이트와 무관하게 항상 돈다 — 그것들은 계측이 아니라
 * 제품이다.  이 구분을 흐리면 「계측을 껐더니 동작이 바뀌었다」가 된다.
 *
 * ★그리고 「안 나온다」를 「그 일이 없다」로 읽지 마라: 이 게이트가 꺼져 있으면
 * 침묵은 **아무 것도 뜻하지 않는다**.  판정에 쓰려면 먼저 켜라.
 */
static inline BOOLEAN selfcheck_on(void)
{
#ifndef EFI_BUILD_NO_POSIX
    static int on = -1;
    if (on < 0) { const char *k = getenv("SELFCHECK"); on = (k && k[0] != '0') ? 1 : 0; }
    return on ? TRUE : FALSE;
#else
    return FALSE;
#endif
}

#endif /* TOOLS_SELFCHECK_H */
