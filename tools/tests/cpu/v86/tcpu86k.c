/*
 * tools/tests/cpu/v86/tcpu86k.c — **V86 드라이버**(VM=1 · IOPL=3), stk (스택) 카탈로그.
 *
 * ★골격·근거는 `v86_entry.h` 머리말.  엔진 `../real/tcpustk.c` 를 통째로
 *   include 하고 run_suite 를 V86 에서 돌린다 — 그 카탈로그의 V86 축.
 */
#include "testcpu_common.h"

#define TESTCPU_ENGINE_NO_MAIN
#include "../real/tcpustk.c"
#include "v86_entry.h"

void main(void) { v86_main("stk"); }
