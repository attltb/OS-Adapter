/*
 * q3dfx_osdep.h — what qemu-3dfx's host files took from QEMU's "qemu/osdep.h" (X2 G3 · docs/device/SPEC-GLIDE-PT.md).
 * The files in this folder are kjliew/qemu-3dfx 4776869 qemu-0/hw/3dfx (GPL-2.0-or-later), changed only where marked «OSA».
 */
#ifndef Q3DFX_OSDEP_H
#define Q3DFX_OSDEP_H
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <fcntl.h>
#include <unistd.h>
#define CONFIG_LINUX 1
#if defined(__x86_64__)
#define HOST_X86_64 1
#elif defined(__aarch64__)
#define HOST_AARCH64 1
#endif
#define g_malloc malloc
#define g_free   free
#define g_new(t, n) ((t *)calloc((n), sizeof(t)))
#ifndef O_BINARY
#define O_BINARY 0
#endif
#endif
