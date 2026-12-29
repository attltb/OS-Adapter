#ifndef TOOLS_EVPOINT_H
#define TOOLS_EVPOINT_H

#include <efi.h>

/*
 * evpoint.h — named event points (DESIGN-MACRO.md §5.3 · §mac-events): things that happen in the VMM, by name and
 * fields, for the macro engine's event("disk.write") triggers and wait_event("disk.write", t) waits.
 *
 * A point costs one load and a not-taken branch while nobody watches it: the macro engine raises g_evp_on[p] only
 * while a rule that is on has the point as a trigger or an action waits for it.  evp_fire hands the fields to the
 * engine's queue (no wake: the engine looks every few ms) — any thread, the vCPU's included.  A full queue drops the
 * event and counts it.
 *
 * Names have a dot ("disk.read"); event names a script emits do not, so the two never meet.  Add a point here, in
 * evpoint.c's table, and at its source — one at a time, the useful ones first (§9 phase 3).
 */

typedef enum {
    EVP_VIDEO_MODE,     /* video.mode    {width, height}        — the guest picture's size changed (render_ctx publish) */
    EVP_DISK_READ,      /* disk.read     {drive, lba, count}    — drive = BIOS number (0x00 A: · 0x80 first hard disk) */
    EVP_DISK_WRITE,     /* disk.write    {drive, lba, count} */
    EVP_COM_LINE,       /* com.line      {port, text}           — a line the guest sent out of COM<port> (not loopback) */
    EVP_SPEAKER_ON,     /* speaker.on    {hz}                   — the PC speaker starts a tone */
    EVP_IO_OUT,         /* io.out        {port, value, size}    — the guest wrote an I/O port (only the ports watched) */
    EVP_IO_IN,          /* io.in         {port, value, size}    — the guest read one (the value it got) */
    EVP_N
} evp_t;

#define EVP_MAX_FIELDS 3
typedef struct {
    const char *name;
    const char *field[EVP_MAX_FIELDS];      /* the numbers, in order (NULL = fewer) */
    const char *text;                       /* the name of its text field (NULL = none) */
    const char *what;                       /* one line for people */
} evp_desc_t;

extern volatile UINT8 g_evp_on[EVP_N];
static inline BOOLEAN evp_on(evp_t p) { return __builtin_expect(__atomic_load_n(&g_evp_on[p], __ATOMIC_RELAXED), 0); }

/* io.out · io.in: only the ports a rule or an action names (the engine sets the bits) — the rest pass by */
extern volatile UINT8 g_evp_io_port[65536 / 8];
static inline BOOLEAN evp_io_watched(UINT16 port) { return (g_evp_io_port[port >> 3] >> (port & 7)) & 1; }

const evp_desc_t *evp_desc(int p);      /* NULL past the end */
int  evp_find(const char *name);        /* -1 = no such point */

/* The point happened: its numbers (as many as it has) and its text (or NULL).  Only when evp_on(p). */
void evp_fire(evp_t p, INT64 a, INT64 b, INT64 c, const char *text);

#endif /* TOOLS_EVPOINT_H */
