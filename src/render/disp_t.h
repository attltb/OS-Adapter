/* §disp-t — when the guest's first picture reaches the screen, on every run (12-01 · 사용자: «게스트로 넘어간 뒤 화면이
 * 한참 뒤에야 나온다» — 판마다 달라 눈으로 못 잡는다).  From the guest take-over (BOOT → RUNNING) the frames the guest
 * publishes and the frames the window flushes are each scanned sparsely until each has shown «a picture» (any lit
 * point) and «a big picture» (≥ 30 % lit); every such moment is one [disp-t] line in ms after the take-over, with ★ when
 * the window trails the publish of the same stage by > 0.5 s.  For 2 min after the take-over a black stretch ≥ 1 s that
 * ends in a picture is a line too (its length · guest and window each).  After that, one branch. */
#ifndef DISP_T_H
#define DISP_T_H
#include "render/surface.h"

void disp_t_takeover(void);                       /* ui_leave_boot — the origin */
void disp_t_publish(const surface_t *s);          /* guest_present_publish — the frame the guest finished */
void disp_t_flush(const surface_t *s);            /* present_compose after fb_flush — the frame the window got */

#endif
