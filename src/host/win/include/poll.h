/* host/win/include — a stand-in for the POSIX header of this name on Windows (host/win/compat.h · compat.c). */
#pragma once
struct pollfd { int fd; short events, revents; };
typedef unsigned long nfds_t;
#define POLLIN 1
#define POLLPRI 2
#define POLLOUT 4
#define POLLERR 8
#define POLLHUP 16
#define POLLNVAL 32
int osa_poll(struct pollfd *f, nfds_t n, int ms);
#define poll(f, n, ms) osa_poll((f), (n), (ms))
