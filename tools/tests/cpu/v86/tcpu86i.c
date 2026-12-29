/*
 * tools/tests/cpu/v86/tcpu86i.c — **V86 드라이버**(VM=1 · IOPL=3), int (레지스터·즉치) 카탈로그.
 *
 * ★골격·근거는 `v86_entry.h` 머리말.  엔진 `../real/testcpu.c` 를 통째로
 *   include 하고 run_suite 를 V86 에서 돌린다 — 그 카탈로그의 V86 축.
 */
#include "testcpu_common.h"

#define TESTCPU_ENGINE_NO_MAIN
#include "../real/testcpu.c"
#include "v86_entry.h"

void main(void) { v86_main("int"); }
