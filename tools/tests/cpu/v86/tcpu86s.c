/*
 * tools/tests/cpu/v86/tcpu86s.c — **V86 드라이버**(VM=1 · IOPL=3), str (문자열) 카탈로그.
 *
 * ★골격·근거는 `v86_entry.h` 머리말.  엔진 `../real/tcpustr.c` 를 통째로
 *   include 하고 run_suite 를 V86 에서 돌린다 — 그 카탈로그의 V86 축.
 */
#include "testcpu_common.h"

/* str 엔진의 «FS = DS-1»(mov ax,ds; dec ax; mov fs,ax) 은 V86 에서 실모드 산수 그대로 유효하다 —
 * 훅을 안 바꾼다. */
#define TESTCPU_ENGINE_NO_MAIN
#include "../real/tcpustr.c"
#include "v86_entry.h"

void main(void) { v86_main("str"); }
