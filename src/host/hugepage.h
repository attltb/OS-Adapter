/* hugepage.h — §huge-text: VMM 자신의 코드와 .bss 를 2 MB 페이지에 (정본 `hugepage.c` 머리말). */
#ifndef HOST_HUGEPAGE_H
#define HOST_HUGEPAGE_H
void host_huge_self(void);   /* main 첫머리 — 링 0 VM 을 세우기 전 */
#endif
