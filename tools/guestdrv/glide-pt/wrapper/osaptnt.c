/*
 * osaptnt.c — the wrapper's side of osapt.sys (X2 G6 · SPEC-GLIDE-PT §6) on the NT family (2000 · XP · 2003).
 * Same DRVFUNC shape as osapt9x.c; osapt9x.c's osaDrvInit / osaptFind hand over here on NT.
 * The driver maps into the calling process only (no shared arena on NT): the handle may close after mapping,
 * the views stay until UnmapLinear or the process's exit.
 */
#include <windows.h>
#include <winioctl.h>
#include <stdint.h>
#include "fxlib.h"

#define IOCTL_OSAPT_FIND  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_OSAPT_MAP   CTL_CODE(FILE_DEVICE_UNKNOWN, 0x802, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_OSAPT_UNMAP CTL_CODE(FILE_DEVICE_UNKNOWN, 0x803, METHOD_BUFFERED, FILE_ANY_ACCESS)

static HANDLE hOsapt = INVALID_HANDLE_VALUE;

static FxBool ntInit(void)
{
    hOsapt = CreateFile("\\\\.\\OSAPT", GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    return hOsapt != INVALID_HANDLE_VALUE;
}

static FxBool ntFini(void)
{
    if (hOsapt == INVALID_HANDLE_VALUE) return FXFALSE;
    CloseHandle(hOsapt);
    hOsapt = INVALID_HANDLE_VALUE;
    return FXTRUE;
}

static FxBool ntMapLinear(FxU32 bus, FxU32 phys, FxU32 *lin, FxU32 *len)
{
    DWORD in[2] = { phys, *len }, out[1] = { 0 }, n = 0;
    (void)bus;
    if (!DeviceIoControl(hOsapt, IOCTL_OSAPT_MAP, in, sizeof in, out, sizeof out, &n, NULL) || !out[0])
        return FXFALSE;
    *lin = out[0];
    return FXTRUE;
}

static FxBool ntUnmapLinear(FxU32 lin, FxU32 len)
{
    DWORD in[1] = { lin }, n = 0;
    (void)len;
    return DeviceIoControl(hOsapt, IOCTL_OSAPT_UNMAP, in, sizeof in, NULL, 0, &n, NULL) ? FXTRUE : FXFALSE;
}

static FxBool ntMSR(MSRInfo *in, MSRInfo *out) { (void)in; (void)out; return FXFALSE; }
static FxBool ntPerm(const FxU32 a, const FxU32 l, const FxBool w) { (void)a; (void)l; (void)w; return FXTRUE; }

/* bar[0] BAR0 · bar[1] BAR2 · bar[2] BAR2 bytes · bar[3] bus/dev/fn · on failure bar[4] = the Win32 error */
int osaptFindNT(uint32_t *bar)
{
    DWORD n = 0;
    if (DeviceIoControl(hOsapt, IOCTL_OSAPT_FIND, NULL, 0, bar, 16, &n, NULL) && n == 16) return 1;
    bar[4] = GetLastError();
    return 0;
}

void osaDrvInitNT(PDRVFUNC drv)
{
    drv->Init = &ntInit;
    drv->Fini = &ntFini;
    drv->MapLinear = &ntMapLinear;
    drv->UnmapLinear = &ntUnmapLinear;
    drv->GetMSR = &ntMSR;
    drv->SetMSR = &ntMSR;
    drv->SetPermission = &ntPerm;
}
