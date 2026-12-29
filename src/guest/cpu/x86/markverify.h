#ifndef GUEST_CPU_X86_MARKVERIFY_H
#define GUEST_CPU_X86_MARKVERIFY_H

#include "vm.h"   /* vcpu_t */

/* markverify — 엔진 대 엔진 영역 대조 (markverify.c).  vcpu 층의 도구다: 엔진 창이 영역 마커에서 끝나면
 * (JIT_EXIT_MARKER) vcpu_run 이 이것을 부른다.  START 면 기준을 뜨고, END 면 두 레그를 각자의 엔진으로 다시 돌려
 * 대조한 뒤 TARGET 결과를 HW 백엔드에 남긴다 — 다음 창이 거기서 재개한다. */
void markverify_marker(vcpu_t *v);

#endif /* GUEST_CPU_X86_MARKVERIFY_H */
