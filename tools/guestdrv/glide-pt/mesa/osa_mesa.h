/*
 * osa_mesa.h — X2 Mesa GL PT: the device side of our OPENGL32.DLL (docs/device/SPEC-GLIDE-PT.md §8).
 * Included by wrapgl32.c (generated · fork.py) in place of qemu-3dfx's fixed-address mapping.
 *
 * The same IVSHMEM function as the Glide pass-through (OSAPT.VXD / osapt.sys find it by the BAR2 magic); OpenGL has
 * its own mailbox (header 0x180 · doorbell vector 1) and its own regions (FIFO 0x4000000 · FBTM 0x8000000), so a
 * Glide game and an OpenGL program never share a register.  qemu-3dfx's MMIO page (MESAPT_MM_BASE) becomes:
 *   `*pt0 = F; r = *pt0`         → pt_wr(F) · pt_rd()           (0xFC0 — run the FIFO, then F, then its value)
 *   `ptm[R] = v; r = ptm[R]`     → pt_reg_wr(R, v) · pt_reg_ret(R)  (the host reads R right after the write)
 *   `r = ptm[0xFB8]`             → pt_reg_rd(0xFB8)
 * GPL-2.0-or-later (as qemu-3dfx).
 */
#ifndef OSA_MESA_H
#define OSA_MESA_H
#include <stdarg.h>

#define OSA_PROTO          1
#define OSA_FLAG_MESA      2u             /* header flags bit 1 — this host runs OpenGL */
#define OSA_FLAG_VBL       4u             /* header flags bit 2 — M_VBL counts retraces */
#define OSA_OFF_MFIFO      0x4000000u
#define OSA_OFF_FBTM       0x8000000u
#define OSA_OFF_MBUFO      0xA000000u     /* never handed out: the host is One-copy (glMapBuffer → FBTM) */
#define OSA_BAR2_MESA      0xA000000u
enum { OSA_OP_WRITE_READ = 1, OSA_OP_READ = 2 };
#define H_MAGIC0   (0x000 >> 2)
#define H_MAGIC1   (0x004 >> 2)
#define H_PROTO    (0x008 >> 2)
#define H_PEER     (0x00C >> 2)
#define H_FLAGS    (0x010 >> 2)
#define M_SEQ      (0x180 >> 2)
#define M_OP       (0x184 >> 2)
#define M_REG      (0x188 >> 2)
#define M_VAL      (0x18C >> 2)
#define M_RET      (0x190 >> 2)
#define M_DONE     (0x194 >> 2)
#define M_SCREEN   (0x198 >> 2)     /* the guest's screen (h << 16 | w) — the host's default framebuffer size */
#define M_CLIENT   (0x19C >> 2)     /* §win — the drawing window's client area (h << 16 | w · 0 = none) */
#define M_WFRAME   (0x1A0 >> 2)     /* §win — the host put a frame of h << 16 | w at OSA_OFF_WFRAME · we draw it, write 0 */
#define OSA_OFF_WFRAME 0xC000000u
#define M_OWNER    (0x1A4 >> 2)     /* the PID of the one process the OpenGL channel is (guest only · 0 = free) */
#define M_VBL      (0x1A8 >> 2)     /* §vbl — the host adds 1 at every retrace of the guest's display */
#define M_REFUSED  (0x1AC >> 2)     /* 1 = this program was turned away, another one has OpenGL: the host tells the user · writes 0 */
#define OSA_VECTOR_MESA 1

static volatile uint32_t *ptm;            /* the BAR2 header — «mapped» marker · qemu-3dfx's MMIO page */
static volatile uint32_t *pt0;            /* qemu-3dfx's call register — assigned, never dereferenced now */
static uint32_t *pt;
static uint32_t *mfifo;
static uint32_t *mdata;
static uint32_t *fbtm;
static void *mbufo;
static volatile uint32_t *osaHdr;        /* = ptm */
static volatile uint32_t *osaReg;        /* BAR0 registers */
static uint32_t osaRet;                  /* the last 0xFC0 call's value */
static uint32_t osaRegRet;               /* the last register write's read-back */
static uint8_t *osaMapR0, *osaMapB2;
const char rev_[8] = "osa-1  ";          /* qemu-3dfx's commit stamp slot — shown in the host log only */

static uint32_t pt_call(uint32_t op, uint32_t reg, uint32_t val)
{
    uint32_t seq = osaHdr[M_SEQ] + 1, n = 0;
    osaHdr[M_OP] = op; osaHdr[M_REG] = reg; osaHdr[M_VAL] = val;
    __asm__ __volatile__("" ::: "memory");
    osaHdr[M_SEQ] = seq;
    osaReg[3] = (osaHdr[H_PEER] << 16) | OSA_VECTOR_MESA;   /* BAR0 Doorbell */
    while (osaHdr[M_DONE] != seq) {                          /* INLINE hosts are done already */
        if (++n < 2000) __asm__ __volatile__("pause");
        else Sleep(0);
    }
    __asm__ __volatile__("" ::: "memory");
    return osaHdr[M_RET];
}
static void osaLog(const char *fmt, ...)
{
    char buf[256]; va_list ap; FILE *f;
    va_start(ap, fmt); vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
    if ((f = fopen("GLIDEPT.LOG", "a"))) { fprintf(f, "opengl32: %s\n", buf); fclose(f); }
}
static inline void pt_wr(uint32_t FEnum) { osaRet = pt_call(OSA_OP_WRITE_READ, 0xFC0, FEnum); }
static inline uint32_t pt_rd(void) { return osaRet; }
static inline void pt_reg_wr(uint32_t reg, uint32_t val)
{
    osaHdr[M_SCREEN] = ((uint32_t)GetSystemMetrics(SM_CYSCREEN) << 16) | ((uint32_t)GetSystemMetrics(SM_CXSCREEN) & 0xFFFFU);
    osaRegRet = pt_call(OSA_OP_WRITE_READ, reg, val);
}
static inline uint32_t pt_reg_ret(uint32_t reg) { (void)reg; return osaRegRet; }
static inline uint32_t pt_reg_rd(uint32_t reg) { return pt_call(OSA_OP_READ, reg, 0); }

/* §win (SPEC-GLIDE-PT §8) — a program in the desktop's mode draws in its window: the host does not put the picture over
 * the screen, it hands the frame back at the swap (or a front-buffer flush) and we draw it into the window with GDI, so
 * the windows above it · the colour depth · the card's memory layout are the system's own business.
 * osaWinPre before the call: which window (its client area); osaWinPost after: draw what the host handed back. */
/* §win-full — the window in front covers the whole screen: full screen in the desktop's own mode.  The host then shows the
 * picture over the screen, as for a program that changed the mode (no read-back + GDI draw per swap). */
#define M_CLIENT_FULL 0x80000000u
static int osaWinFull(HWND w, const RECT *r)
{
    POINT o = { 0, 0 };
    HWND fg, p;
    if (r->right != GetSystemMetrics(SM_CXSCREEN) || r->bottom != GetSystemMetrics(SM_CYSCREEN)) return 0;
    if (!ClientToScreen(w, &o) || o.x || o.y || !(fg = GetForegroundWindow())) return 0;
    for (p = w; p; p = GetParent(p)) if (p == fg) return 1;
    return 0;
}
/* §win-min — the window (or one it belongs to) is minimized: nothing of it is on the screen, whatever the mode.  Said as
 * width 1, height 0 — 0 alone is «not known» (no window behind the DC); a host that does not know it reads «no area». */
#define M_CLIENT_MIN 1u
static int osaWinMin(HWND w)
{
    for (; w; w = GetParent(w)) if (IsIconic(w)) return 1;
    return 0;
}
static void osaWinPre(HDC hdc)
{
    RECT r;
    HWND w = hdc ? WindowFromDC(hdc) : 0;
    if (!osaHdr) return;
    osaHdr[M_WFRAME] = 0;
    if (osaWinMin(w)) { osaHdr[M_CLIENT] = M_CLIENT_MIN; return; }
    osaHdr[M_CLIENT] = (w && GetClientRect(w, &r) && r.right > r.left && r.bottom > r.top)
        ? ((uint32_t)(r.bottom - r.top) << 16) | ((uint32_t)(r.right - r.left) & 0xFFFFU)
          | (osaWinFull(w, &r) ? M_CLIENT_FULL : 0) : 0;
}
static void osaWinPost(HDC hdc)
{
    BITMAPINFO bi;
    uint32_t v;
    int w, h;
    if (!osaHdr || !hdc || !(v = osaHdr[M_WFRAME])) return;
    w = (int)(v & 0xFFFFU); h = (int)(v >> 16);
    memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = h;                      /* bottom-up — as glReadPixels gives it */
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    SetDIBitsToDevice(hdc, 0, 0, (DWORD)w, (DWORD)h, 0, 0, 0, (UINT)h, osaMapB2 + OSA_OFF_WFRAME, &bi, DIB_RGB_COLORS);
    osaHdr[M_WFRAME] = 0;
}

/* §vbl (SPEC-GLIDE-PT §8) — the swap interval.  qemu-3dfx leaves it to the host's window and limits the guest by
 * GetTickCount, whose ~10-16 ms steps held an empty scene at 56 frames/s.  Ours: a frame goes out once the display has had
 * the one before for <interval> retraces.  Before the swap, not after: a program slower than the display is not held at
 * all (no drop to half the rate), and no frame is replaced before it was shown.
 * A host without the count (OSA_FLAG_VBL) keeps the old limiter. */
static int osaSwapInt;                   /* wglSwapIntervalEXT's value (0 until asked) */
static uint32_t osaVblLast;              /* the count when the last frame went out */
static int osaVblOn(void) { return osaHdr && (osaHdr[H_FLAGS] & OSA_FLAG_VBL); }
static void osaVblWait(void)
{
    uint32_t n = (uint32_t)(osaSwapInt < 0 ? -osaSwapInt : osaSwapInt);
    if (!osaVblOn()) return;
    if (n > 4) n = 4;
    if (n) {
        DWORD t0 = GetTickCount();
        while (osaHdr[M_VBL] - osaVblLast < n && GetTickCount() - t0 < 200)   /* 200 ms: the display is off or between modes */
            Sleep(0);
    }
    osaVblLast = osaHdr[M_VBL];
}

/* One OpenGL program at a time (2026-12-06 user «A»): the mailbox · the FIFO · the host's GL context are single — two
 * processes sharing them raced the mailbox (a caller whose seq another process's calls overtook waited for M_DONE
 * forever · Win98 «not responding»).  The owner is claimed with a lock cmpxchg on the shared header (every process maps
 * the same pages) at attach; a live owner refuses the newcomer's DLL load, a dead one (ended from the task list — no
 * detach) is taken over.  (Several at once = per-process channels and host contexts — not now.) */
static int osaProcAlive(uint32_t pid)
{
    DWORD code = 0;
    HANDLE ph = OpenProcess(PROCESS_QUERY_INFORMATION | SYNCHRONIZE, FALSE, pid);
    int alive;
    if (!ph) return 0;
    alive = GetExitCodeProcess(ph, &code) && code == STILL_ACTIVE;
    CloseHandle(ph);
    return alive;
}
static int osaClaim(void)                      /* 1 = ours · 0 = another live process has it */
{
    uint32_t me = (uint32_t)GetCurrentProcessId();
    for (int tries = 0; tries < 8; tries++) {
        uint32_t cur = __sync_val_compare_and_swap((uint32_t *)&osaHdr[M_OWNER], 0U, me);
        if (cur == 0 || cur == me) return 1;
        if (osaProcAlive(cur)) {
            osaLog("OpenGL is in use by another program (process %lx) — one OpenGL program at a time", (unsigned long)cur);
            osaHdr[M_REFUSED] = 1;
            return 0;
        }
        __sync_val_compare_and_swap((uint32_t *)&osaHdr[M_OWNER], cur, 0U);   /* a dead owner: free it, try again */
    }
    return 0;
}
static void osaRelease(void)
{
    if (osaHdr) __sync_val_compare_and_swap((uint32_t *)&osaHdr[M_OWNER], (uint32_t)GetCurrentProcessId(), 0U);
}

static void FiniMesaPTMMBase(PDRVFUNC pDrv)
{
    /* as GLIDE2X.DLL: OSAPT.VXD keeps its windows for the session · osapt.sys's views belong to this process */
    if (!osaIsNT()) return;
    if (osaMapR0) pDrv->UnmapLinear((FxU32)osaMapR0, PAGE_SIZE);
    if (osaMapB2) pDrv->UnmapLinear((FxU32)osaMapB2, 0);
    osaMapR0 = osaMapB2 = 0;
}
static int InitMesaPTMMBase(PDRVFUNC pDrv)
{
#define MAPMEM(x,paddr,len) \
    do { unsigned long vaddr, valen = len; \
        x = pDrv->MapLinear(0, paddr, &vaddr, &valen)? (void *)vaddr:0; } while(0)
    unsigned int bar[6] = { 0, 0, 0, 0, 0, 0 };
    uint8_t *r0 = 0, *b2 = 0;
    if (!osaptFind(bar)) {
        osaLog("OSAPT find failed: seen %u, bar0 0x%x, bar2 0x%x, cmd 0x%x, size 0x%x, word 0x%x (err %lu)",
               bar[0], bar[1], bar[2], bar[3], bar[4], bar[5], GetLastError());
        return 1;
    }
    if (bar[2] < OSA_BAR2_MESA) {
        osaLog("the 3D pass-through device has %u MB — OpenGL needs %u (a Glide-only host)", bar[2] >> 20, OSA_BAR2_MESA >> 20);
        return 1;
    }
    MAPMEM(r0, bar[0] & ~0xFFFU, PAGE_SIZE);
    MAPMEM(b2, bar[1], bar[2]);
    osaMapR0 = r0; osaMapB2 = b2;
    if (!r0 || !b2) {
        osaLog("OSAPT map failed (bar0 0x%x, bar2 0x%x size 0x%x)", bar[0], bar[1], bar[2]);
        return 1;
    }
    osaReg = (volatile uint32_t *)(r0 + (bar[0] & 0xFFFU));
    osaHdr = (volatile uint32_t *)b2;
    if (osaHdr[H_MAGIC0] != 0x4741534FU || osaHdr[H_MAGIC1] != 0x4544494CU || osaHdr[H_PROTO] != OSA_PROTO
        || !(osaHdr[H_FLAGS] & OSA_FLAG_MESA)) {
        osaLog("not a pass-through device with OpenGL (protocol %u · flags 0x%x)", osaHdr[H_PROTO], osaHdr[H_FLAGS]);
        osaHdr = 0;
        return 1;
    }
    ptm   = osaHdr;
    mfifo = (uint32_t *)(b2 + OSA_OFF_MFIFO);
    fbtm  = (uint32_t *)(b2 + OSA_OFF_FBTM);
    mbufo = (void *)(b2 + OSA_OFF_MBUFO);
    mdata = &mfifo[MAX_FIFO];
    pt = &mfifo[1];
    /* another program using it? — one at a time (osaClaim): refuse the load, not share (qemu-3dfx shared, and raced) */
    if (!osaClaim()) {
        FiniMesaPTMMBase(pDrv);
        osaHdr = 0; ptm = 0;                   /* DllMain: attach fails (FALSE) · detach does nothing */
        return 1;
    }
    osaHdr[M_CLIENT] = 0;                      /* not the last program's window (§win-min) */
    uint32_t mark = osaIsNT() ? (0x80000000U | GetCurrentProcessId()) : (uint32_t)(ptm + (0xFC0U >> 2));
    mfifo[0] = FIRST_FIFO;
    mdata[0] = ALIGNED(1) >> 2;
    pt[0] = mark;
    return 0;
}
#endif
