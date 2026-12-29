/* ── 번역 코드가 «자기 바이트로» 굽는 절대 주소 — `JSYM_ADDR(이름, 심볼)` ──────────
 *   (jit_fast · dslc proc · 링커).  첫째 = 자리 이름(읽는 사람용), 둘째 = 앱의 심볼. */
#define JSYM_ADDR(n, sym)   ((UINT64)(UINTN)&(sym))
