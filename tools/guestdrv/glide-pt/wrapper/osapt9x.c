/*
 * osapt9x.c — the wrapper's side of OSAPT.VXD (X2 G2 · SPEC-GLIDE-PT §6) in place of qemu-3dfx's fxlib9x.c
 * (FXMEMMAP.VXD, a 3Dfx binary we do not ship).  Same DRVFUNC table, plus osaptFind.
 * On the NT family both hand over to osaptnt.c (osapt.sys).
 */
#include <windows.h>
#include <stdint.h>
#include "fxlib.h"

#define OSAPT_IOCTL_FIND   0x4F01
#define OSAPT_IOCTL_MAP    0x4F02

static HANDLE hOsapt = INVALID_HANDLE_VALUE;

static FxBool osaInit(void)
{
    /* no FILE_FLAG_DELETE_ON_CLOSE: the VxD (and its map cache — one address per range for every process) stays */
    hOsapt = CreateFile("\\\\.\\OSAPT.VXD", 0, 0, NULL, 0, 0, NULL);
    return hOsapt != INVALID_HANDLE_VALUE;
}

static FxBool osaFini(void)
{
    if (hOsapt == INVALID_HANDLE_VALUE) return FXFALSE;
    CloseHandle(hOsapt);
    hOsapt = INVALID_HANDLE_VALUE;
    return FXTRUE;
}

static FxBool osaMapLinear(FxU32 bus, FxU32 phys, FxU32 *lin, FxU32 *len)
{
    DWORD in[2] = { phys, *len }, out[1] = { 0 }, n = 0;
    (void)bus;
    if (!DeviceIoControl(hOsapt, OSAPT_IOCTL_MAP, in, sizeof in, out, sizeof out, &n, NULL) || !out[0])
        return FXFALSE;
    *lin = out[0];
    return FXTRUE;
}

static FxBool osaUnmapLinear(FxU32 lin, FxU32 len) { (void)lin; (void)len; return FXTRUE; }
static FxBool osaMSR(MSRInfo *in, MSRInfo *out) { (void)in; (void)out; return FXFALSE; }
static FxBool osaPerm(const FxU32 a, const FxU32 l, const FxBool w) { (void)a; (void)l; (void)w; return FXTRUE; }

/* bar[0] BAR0 · bar[1] BAR2 · bar[2] BAR2 bytes · bar[3] bus/dev/fn */
/* bar[0..5]: on failure the VxD's diagnosis (see osapt.c find) — the caller logs it */
int osaptFindNT(uint32_t *bar);
void osaDrvInitNT(PDRVFUNC drv);
int osaIsNT(void) { return !(GetVersion() & 0x80000000UL); }

int osaptFind(uint32_t *bar)
{
    DWORD n = 0;
    if (osaIsNT()) return osaptFindNT(bar);
    return DeviceIoControl(hOsapt, OSAPT_IOCTL_FIND, NULL, 0, bar, 24, &n, NULL) && n == 16;
}

void osaDrvInit(PDRVFUNC drv)
{
    if (osaIsNT()) { osaDrvInitNT(drv); return; }
    drv->Init = &osaInit;
    drv->Fini = &osaFini;
    drv->MapLinear = &osaMapLinear;
    drv->UnmapLinear = &osaUnmapLinear;
    drv->GetMSR = &osaMSR;
    drv->SetMSR = &osaMSR;
    drv->SetPermission = &osaPerm;
}
