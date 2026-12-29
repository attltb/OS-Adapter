/*
 * osapt.c — OSAPT.VXD: the Win9x half of the OS Adapter Glide pass-through (X2 G2 · docs/device/SPEC-GLIDE-PT.md §6).
 *
 * A dynamic VxD the guest wrapper (GLIDE2X.DLL) opens with CreateFile("\\\\.\\OSAPT.VXD").  It does two things a
 * ring-3 DLL cannot:
 *   OSAPT_IOCTL_FIND  find the IVSHMEM function (1AF4:1110) whose BAR2 starts with the "OSAGLIDE" magic — PCI
 *                     configuration mechanism #1 (CF8h/CFCh) over every bus — and return its BAR0 · BAR2 · BAR2 size;
 *   OSAPT_IOCTL_MAP   map a physical range into the shared arena (every process sees it at the same address),
 *                     user-accessible and writeable.  The same range asked again returns the same address (the
 *                     wrapper's "already open in another process" check relies on it).
 * Nothing is unmapped: the window stays for the session (64 MB of shared-arena address, the BAR is RAM-like).
 *
 * Ours (decision DESIGN-PARAVIRT-DEVICES §8.7.3 의 2): 3Dfx's FXMEMMAP.VXD is not redistributable.
 * Build: tools/guestdrv/glide-pt/build.sh (Open Watcom 2.0 · `system win_vxd dynamic` · vmdisp9x fixlink).
 * vmm.h is vmdisp9x's (MIT · LICENSE.vmdisp9x).
 */
#include <windows.h>
#include "vmm.h"

#define OSAPT_IOCTL_FIND   0x4F01
#define OSAPT_IOCTL_MAP    0x4F02
#define OSAPT_IOCTL_UNMAP  0x4F03
#define OSAPT_IOCTL_VER    0x4F00
#define OSAPT_VERSION      1

/* _PageReserve / _PageCommitPhys flags: vmm.h (PR_SHARED · PC_INCR · PC_USER · PC_WRITEABLE) */

void VXD_control(void);

DDB VXD_DDB = {
    0, DDK_VERSION, UNDEFINED_DEVICE_ID, 1, 0, 0,
    { 'O', 'S', 'A', 'P', 'T', ' ', ' ', ' ' },
    Undefined_Init_Order,
    (DWORD)VXD_control, 0, 0, 0, 0, 0, 0, 0, 0,
    'Prev', sizeof(DDB), 'Rsv1', 'Rsv2', 'Rsv3',
};

static DWORD __declspec(naked) __cdecl PageReserve(ULONG page, ULONG npages, ULONG flags)
{
    VMMJmp(_PageReserve);
}
static DWORD __declspec(naked) __cdecl PageCommitPhys(ULONG page, ULONG npages, ULONG physpg, ULONG flags)
{
    VMMJmp(_PageCommitPhys);
}

static DWORD inpd(WORD port);
#pragma aux inpd = "in eax,dx" parm [dx] value [eax];
static void outpd(WORD port, DWORD val);
#pragma aux outpd = "out dx,eax" parm [dx] [eax];

static DWORD cfg_rd(DWORD bus, DWORD dev, DWORD fn, DWORD reg)
{
    outpd(0xCF8, 0x80000000UL | (bus << 16) | (dev << 11) | (fn << 8) | (reg & 0xFC));
    return inpd(0xCFC);
}
static void cfg_wr(DWORD bus, DWORD dev, DWORD fn, DWORD reg, DWORD v)
{
    outpd(0xCF8, 0x80000000UL | (bus << 16) | (dev << 11) | (fn << 8) | (reg & 0xFC));
    outpd(0xCFC, v);
}

#define NMAP 8
static struct { DWORD phys, len, lin; } maps[NMAP];

static DWORD map_phys(DWORD phys, DWORD len)
{
    DWORD i, pages, lin;
    if (!len || (phys & 0xFFF)) return 0;
    for (i = 0; i < NMAP; i++)
        if (maps[i].lin && maps[i].phys == phys && maps[i].len >= len) return maps[i].lin;
    pages = (len + 0xFFF) >> 12;
    lin = PageReserve(PR_SHARED, pages, 0);
    if (lin == 0 || lin == 0xFFFFFFFFUL) return 0;
    if (!PageCommitPhys(lin >> 12, pages, phys >> 12, PC_INCR | PC_USER | PC_WRITEABLE)) return 0;
    for (i = 0; i < NMAP; i++)
        if (!maps[i].lin) { maps[i].phys = phys; maps[i].len = pages << 12; maps[i].lin = lin; break; }
    return lin;
}

/* BAR size by the sizing probe (memory BAR · 32-bit) — the device is idle while we do it */
static DWORD bar_size(DWORD b, DWORD d, DWORD f, DWORD reg)
{
    DWORD old = cfg_rd(b, d, f, reg), sz;
    cfg_wr(b, d, f, reg, 0xFFFFFFFFUL);
    sz = cfg_rd(b, d, f, reg) & ~0xFUL;
    cfg_wr(b, d, f, reg, old);
    return sz ? (~sz + 1) : 0;
}

/* out[0] BAR0 phys · out[1] BAR2 phys · out[2] BAR2 bytes · out[3] bus<<8 | dev<<3 | fn.
 * Not found: 0 with diag[0..5] = functions 1AF4:1110 seen · last BAR0 · BAR2 · command · BAR2 size · first word read */
static DWORD diag[6];
static DWORD find(DWORD *out)
{
    DWORD b, d, f, id, bar0, bar2, sz, lin, cmd;
    for (b = 0; b < 6; b++) diag[b] = 0;
    for (b = 0; b < 256; b++)
        for (d = 0; d < 32; d++)
            for (f = 0; f < 8; f++) {
                id = cfg_rd(b, d, f, 0);
                if (id == 0xFFFFFFFFUL || id == 0) { if (f == 0) break; continue; }
                if (id == 0x11101AF4UL) {
                    diag[0]++;
                    bar0 = cfg_rd(b, d, f, 0x10) & ~0xFUL;
                    bar2 = cfg_rd(b, d, f, 0x18) & ~0xFUL;
                    cmd = cfg_rd(b, d, f, 0x04);
                    diag[1] = bar0; diag[2] = bar2; diag[3] = cmd;
                    if (bar0 && bar2 && !(cfg_rd(b, d, f, 0x18) & 1)) {
                        /* Windows leaves a function it has no driver for with memory decode off — turn it on
                         * (the firmware's assignment stands; an INF that claims the function is the proper fix) */
                        if (!(cmd & 2)) cfg_wr(b, d, f, 0x04, (cmd & 0xFFFF) | 2);
                        sz = bar_size(b, d, f, 0x18);
                        diag[4] = sz;
                        lin = map_phys(bar2, 0x1000);
                        diag[5] = lin ? ((DWORD *)lin)[0] : 0xDEAD0000UL;
                        if (lin && ((DWORD *)lin)[0] == 0x4741534FUL && ((DWORD *)lin)[1] == 0x4544494CUL) {
                            out[0] = bar0; out[1] = bar2; out[2] = sz; out[3] = (b << 8) | (d << 3) | f;
                            return 1;
                        }
                    }
                }
                if (f == 0 && !(cfg_rd(b, d, 0, 0x0C) & 0x00800000UL)) break;   /* single-function */
            }
    return 0;
}

DWORD __stdcall Device_IO_Control_proc(DWORD vm, struct DIOCParams *p)
{
    DWORD *in = (DWORD *)p->lpInBuffer, *out = (DWORD *)p->lpOutBuffer;
    DWORD *got = (DWORD *)p->lpcbBytesReturned;
    (void)vm;
    switch (p->dwIoControlCode) {
    case DIOC_OPEN:
    case DIOC_CLOSEHANDLE:
        return 0;
    case OSAPT_IOCTL_VER:
        if (p->cbOutBuffer < 4) return 1;
        out[0] = OSAPT_VERSION; if (got) *got = 4;
        return 0;
    case OSAPT_IOCTL_FIND:
        if (p->cbOutBuffer < 16) return 1;
        if (!find(out)) {
            if (p->cbOutBuffer >= 24) { DWORD i; for (i = 0; i < 6; i++) out[i] = diag[i]; if (got) *got = 24; }
            return 0x4F;                    /* not found: diag in out[0..5] when there is room */
        }
        if (got) *got = 16;
        return 0;
    case OSAPT_IOCTL_MAP:
        if (p->cbInBuffer < 8 || p->cbOutBuffer < 4) return 1;
        out[0] = map_phys(in[0], in[1]);
        if (got) *got = 4;
        return out[0] ? 0 : 2;
    case OSAPT_IOCTL_UNMAP:
        return 0;
    }
    return 1;
}

static void __declspec(naked) Device_IO_Control_entry(void)
{
    _asm {
        push esi
        push ebx
        call Device_IO_Control_proc
        ret                         /* eax = the Win32 error code (0 = success) */
    }
}

/* eax = control message · clear carry = success */
void __declspec(naked) VXD_control(void)
{
    _asm {
        cmp eax, Sys_Dynamic_Device_Init
        jz ok
        cmp eax, Sys_Dynamic_Device_Exit
        jz ok
        cmp eax, W32_DEVICEIOCONTROL
        jz Device_IO_Control_entry
    ok:
        clc
        ret
    }
}
