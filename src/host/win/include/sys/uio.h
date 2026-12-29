/* host/win/include — a stand-in for the POSIX header of this name on Windows (host/win/compat.h · compat.c).
 * struct iovec lives with the socket stand-ins (sys/socket.h) — host/virgl.c needs only the type (virglrenderer's
 * Windows build lays it out the same: vrend_iov.h { void *iov_base; size_t iov_len; }). */
#pragma once
#include <sys/socket.h>
