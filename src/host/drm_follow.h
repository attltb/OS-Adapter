/* drm_follow.h — §mon-follow: the picture follows the monitors that are plugged in (drm_follow.c). */
#ifndef HOST_DRM_FOLLOW_H
#define HOST_DRM_FOLLOW_H

#include <stdint.h>
#include "host/display_pref.h"

/* Start watching `fd`'s outputs (the GPU device, its picture up).  Once. */
void drm_follow_start(int fd);

enum { DRM_FOLLOW_NONE = 0, DRM_FOLLOW_MOVE, DRM_FOLLOW_SPARES };
/* Present thread: what is asked for now — MOVE: light *conn (it may be the output in use, plugged in again);
 * SPARES: the other outputs changed.  Taken once. */
int drm_follow_take(uint32_t *conn);

/* drm.c — the connector in use, and which of these connected outputs the picture belongs on (index; -1 = none). */
uint32_t host_drm_conn_now(void);
int      host_drm_home(const display_cand_t *cand, const uint32_t *id, int n);

#endif
