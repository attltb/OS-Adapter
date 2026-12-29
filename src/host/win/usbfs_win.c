/*
 * host/win/usbfs_win.c — §usb-pass on Windows (docs/device/DESIGN-P4-CLASS.md §3 U9 · docs/platform/DESIGN-WINDOWS-PORT.md).
 *
 * Windows lets nobody but a device's own driver talk to it, so a device is taken over with UsbDk (github.com/daynix/UsbDk ·
 * Apache 2.0 · signed · what QEMU and SPICE use): its filter puts the device under a stub while a program holds the handle, and
 * Windows gets it back when the handle closes.  guest/usb/usb_host.c stays the Linux one: the usbfs calls it makes are carried
 * out here (include/linux/usbdevice_fs.h).
 *
 * ★The keeper (§usb-keep): UsbDk 1.0.22 gives a device back only if the LAST close runs in the process that took it.  When a
 * program dies with transfers under way, that close comes when the last of them ends, in some other process: the device stays
 * with UsbDk, and until Windows is restarted nobody can take it again, plugged in anew or not (error 183).  So a small process
 * per device (this program, «--usb-keep») takes it and lends its handle; when our end of a pipe closes, however we ended, it
 * stops what is under way and then gives the device back.
 *
 * Differences from usbfs: no real port reset (UsbDk resets the pipes) · only the first configuration · changing an interface's
 * setting waits for everything under way, so that is taken back first.
 */
#define OSA_USBFS_IMPL
#undef  _WIN32_WINNT
#undef  NTDDI_VERSION
#define _WIN32_WINNT 0x0A00
#define NTDDI_VERSION 0x0A000000
#define WIN32_LEAN_AND_MEAN                    /* no winsock: its pollfd is not ours */
#include <windows.h>
#include <objbase.h>
#undef  interface
#include <initguid.h>
#include <winioctl.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <devpkey.h>
#include <usbioctl.h>
#include <usbiodef.h>
#include <shellapi.h>
#include <sddl.h>
#include <process.h>
#include "host/win/fdemu.h"
#include <linux/usbdevice_fs.h>
#include <sys/eventfd.h>
#include "host/win/usb_win.h"

DEFINE_GUID(OSA_DISK_IFACE, 0x53f56307, 0xb6bf, 0x11d0, 0x94, 0xf2, 0x00, 0xa0, 0xc9, 0x1e, 0xfb, 0x8b);

/* ---- UsbDkHelper.dll (its UsbDkData.h) ------------------------------------------------------------------------------- */
typedef struct { WCHAR DeviceID[200], InstanceID[200]; } dk_id_t;
typedef struct { dk_id_t ID; ULONG64 FilterID, Port, Speed; USB_DEVICE_DESCRIPTOR Desc; } dk_info_t;
typedef struct { ULONG64 ActualLength, TransferResult; } dk_iso_t;
typedef struct {
    ULONG64 EndpointAddress; void *Buffer; ULONG64 BufferLength, TransferType, IsoCount; void *IsoLengths;
    struct { ULONG64 Bytes, UsbdStatus; void *IsoResults; } Result;
} dk_req_t;
enum { DK_CONTROL, DK_BULK, DK_INTERRUPT, DK_ISO };
static struct {
    BOOL   (*GetDevicesList)(dk_info_t **, ULONG *);
    void   (*ReleaseDevicesList)(dk_info_t *);
    HANDLE (*StartRedirect)(dk_id_t *);
    BOOL   (*StopRedirect)(HANDLE);
    BOOL   (*ResetDevice)(HANDLE);
    HANDLE (*SystemHandle)(HANDLE);
    BOOL   ok;
} dk;
static SRWLOCK g_lock = SRWLOCK_INIT;          /* dk · g_seen */
static SRWLOCK g_one = SRWLOCK_INIT;           /* UsbDk answers one caller at a time, others get «access denied»: we take devices in turn */

static BOOL dk_load(void)                      /* locked */
{
    if (dk.ok) return TRUE;
    HMODULE m = LoadLibraryExW(L"UsbDkHelper.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!m) return FALSE;
#define F(f, n) ((*(FARPROC *)&dk.f = GetProcAddress(m, "UsbDk_" n)) != NULL)
    dk.ok = F(GetDevicesList, "GetDevicesList") && F(ReleaseDevicesList, "ReleaseDevicesList") && F(StartRedirect, "StartRedirect")
            && F(StopRedirect, "StopRedirect") && F(ResetDevice, "ResetDevice") && F(SystemHandle, "GetRedirectorSystemHandle");
#undef F
    if (!dk.ok) FreeLibrary(m);
    return dk.ok;
}

/* the driver's own calls on a taken device (its Public.h) */
#define DK_CTL(n, a) CTL_CODE(50000, n, METHOD_BUFFERED, a)
#define DK_SET_ALT    DK_CTL(0x953, FILE_WRITE_ACCESS)
#define DK_RESET_DEV  DK_CTL(0x954, FILE_WRITE_ACCESS)
#define DK_RESET_PIPE DK_CTL(0x955, FILE_WRITE_ACCESS)
#define DK_WRITE_PIPE DK_CTL(0x956, FILE_WRITE_ACCESS)
#define DK_READ_PIPE  DK_CTL(0x957, FILE_READ_ACCESS)
static BOOL dk_call(HANDLE sys, DWORD code, void *in, DWORD n)
{
    OVERLAPPED ov = { .hEvent = CreateEventW(NULL, TRUE, FALSE, NULL) };
    const HANDLE ev = ov.hEvent;
    DWORD got = 0, e;
    if (!ev) return FALSE;
    ov.hEvent = (HANDLE)((ULONG_PTR)ev | 1);                       /* not through the completion port */
    BOOL ok = DeviceIoControl(sys, code, in, n, NULL, 0, NULL, &ov);
    if (!ok && GetLastError() == ERROR_IO_PENDING) ok = GetOverlappedResult(sys, &ov, &got, TRUE);
    e = ok ? 0 : GetLastError();
    CloseHandle(ev);
    SetLastError(e);
    return ok;
}

/* ---- the keeper ------------------------------------------------------------------------------------------------------ */
typedef struct { DWORD err; HANDLE sys; } kept_t;              /* sys: a handle of the asking process */
#define KEEP_ARG L"--usb-keep"
static void __attribute__((constructor)) keeper(void)          /* before main: nothing of the machine is set up */
{
    const WCHAR *a = wcsstr(GetCommandLineW(), L" " KEEP_ARG L" ");
    unsigned long long who = 0;
    if (!a || swscanf(a + 2 + wcslen(KEEP_ARG), L"%llx", &who) != 1) return;
    const HANDLE in = GetStdHandle(STD_INPUT_HANDLE), out = GetStdHandle(STD_OUTPUT_HANDLE), boss = (HANDLE)(ULONG_PTR)who;
    dk_id_t id; DWORD n; kept_t k = { .err = ERROR_MOD_NOT_FOUND };
    /* «End task» ends an app with its children, and the device would stay taken: this one refuses, and is gone a moment
     * after the app by itself */
    PSECURITY_DESCRIPTOR sd = NULL;
    if (ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:(D;;0x1;;;WD)(A;;GA;;;OW)(A;;GA;;;SY)(A;;GA;;;BA)", SDDL_REVISION_1, &sd, NULL)) {
        SetKernelObjectSecurity(GetCurrentProcess(), DACL_SECURITY_INFORMATION, sd);
        LocalFree(sd);
    }
    HANDLE h = INVALID_HANDLE_VALUE;
    if (!ReadFile(in, &id, sizeof id, &n, NULL) || n != sizeof id) ExitProcess(1);
    if (dk_load()) {
        for (int i = 0; ; i++) {                               /* the device comes back under UsbDk: a second or so */
            h = dk.StartRedirect(&id);
            k.err = h == INVALID_HANDLE_VALUE || !h ? GetLastError() : 0;
            if (k.err != ERROR_ACCESS_DENIED || i == 50) break;    /* another program is at it (g_one) */
            Sleep(100);
        }
        if (h == INVALID_HANDLE_VALUE || !h) { h = NULL; if (!k.err) k.err = ERROR_GEN_FAILURE; }
        else if (!DuplicateHandle(GetCurrentProcess(), dk.SystemHandle(h), boss, &k.sys, 0, FALSE, DUPLICATE_SAME_ACCESS)) k.err = GetLastError();
    }
    WriteFile(out, &k, sizeof k, &n, NULL);
    if (!k.err) {
        BYTE b = 0;
        while (ReadFile(in, &b, 1, &n, NULL) && n) { }         /* until the other end closes · «q» first = in good order */
        dk.ResetDevice(h);                                     /* every transfer ends here · the pipes start anew */
        if (b != 'q') { WaitForSingleObject(boss, 3000); Sleep(50); }   /* a dying program: its last references go with it */
    }
    if (h) dk.StopRedirect(h);
    ExitProcess(0);
}
static HANDLE keep(const dk_id_t *id, HANDLE *line, HANDLE *proc)   /* → our handle of the taken device · NULL = GetLastError */
{
    HANDLE inr = NULL, inw = NULL, outr = NULL, outw = NULL, me = NULL;
    STARTUPINFOEXW si = { .StartupInfo = { .cb = sizeof si, .dwFlags = STARTF_USESTDHANDLES } };
    PROCESS_INFORMATION pi = { 0 };
    kept_t k = { 0 };
    WCHAR self[600], cmd[700];
    SIZE_T al = 0; DWORD n, e = 0;
    *line = *proc = NULL;
    GetModuleFileNameW(NULL, self, 600);
    if (!CreatePipe(&inr, &inw, NULL, sizeof *id) || !CreatePipe(&outr, &outw, NULL, 0)
        || !DuplicateHandle(GetCurrentProcess(), GetCurrentProcess(), GetCurrentProcess(), &me, PROCESS_DUP_HANDLE | SYNCHRONIZE, TRUE, 0)) { e = GetLastError(); goto out; }
    SetHandleInformation(inr, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    SetHandleInformation(outw, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    HANDLE list[3] = { inr, outw, me };                         /* nothing else of ours: a disk it held would stay ours after we end */
    InitializeProcThreadAttributeList(NULL, 1, 0, &al);
    si.lpAttributeList = malloc(al);
    if (!si.lpAttributeList || !InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &al)
        || !UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, list, sizeof list, NULL, NULL)) { e = GetLastError(); goto out; }
    si.StartupInfo.hStdInput = inr; si.StartupInfo.hStdOutput = outw;
    _snwprintf(cmd, 700, L"\"%ls\" " KEEP_ARG L" %llx", self, (unsigned long long)(ULONG_PTR)me);
    if (!CreateProcessW(self, cmd, NULL, NULL, TRUE, EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW, NULL, NULL, &si.StartupInfo, &pi)) { e = GetLastError(); goto out; }
    CloseHandle(pi.hThread);
    CloseHandle(outw); outw = NULL;                             /* so a keeper that dies ends the read */
    if (!WriteFile(inw, id, sizeof *id, &n, NULL) || !ReadFile(outr, &k, sizeof k, &n, NULL) || n != sizeof k) k.err = ERROR_BROKEN_PIPE;
    e = k.err;
    if (!e) { *line = inw; inw = NULL; *proc = pi.hProcess; } else CloseHandle(pi.hProcess);
out:
    free(si.lpAttributeList);
    if (inr) CloseHandle(inr);
    if (inw) CloseHandle(inw);
    if (outr) CloseHandle(outr);
    if (outw) CloseHandle(outw);
    if (me) CloseHandle(me);
    SetLastError(e);
    return e ? NULL : k.sys;
}

int osa_usb_driver(void)
{
    static int yes;
    static ULONGLONG asked;
    AcquireSRWLockExclusive(&g_lock);
    if (!yes && (!asked || GetTickCount64() - asked > 1000)) {
        dk_info_t *l = NULL; ULONG n = 0;
        if (dk_load()) {
            if (dk.GetDevicesList(&l, &n)) { yes = 1; dk.ReleaseDevicesList(l); }
            else if (GetLastError() == ERROR_ACCESS_DENIED) yes = 1;    /* there, and busy with another call (g_one) */
        }
        asked = GetTickCount64();
    }
    const int r = yes;
    ReleaseSRWLockExclusive(&g_lock);
    return r;
}

/* ---- what is plugged in ---------------------------------------------------------------------------------------------- */
typedef struct {
    BOOL   used, taken, here;                  /* taken = open here: Windows shows UsbDk's stub in its place */
    WCHAR  inst[MAX_DEVICE_ID_LEN], hub[300];  /* instance id · the hub's interface */
    ULONG  port;
    ULONGLONG tried;
    struct osa_usb_dev d;
} seen_t;
#define SEEN 100
static seen_t *g_seen[SEEN];

static BOOL prop(DEVINST n, const DEVPROPKEY *k, void *out, ULONG cap)
{
    DEVPROPTYPE t; ULONG c = cap;
    memset(out, 0, cap);
    return CM_Get_DevNode_PropertyW(n, k, &t, out, &c, 0) == CR_SUCCESS;
}
static void ascii(const WCHAR *w, char *out, int cap)
{
    int o = 0;
    for (; *w && o < cap - 1; w++) out[o++] = *w >= 0x20 && *w < 0x7F ? (char)*w : ' ';
    out[o] = 0;
}
static HANDLE hub_open(const WCHAR *path) { return CreateFileW(path, GENERIC_WRITE, FILE_SHARE_WRITE | FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL); }

/* the hub driver's own notes — no traffic to the device */
static BOOL port_info(HANDLE hub, ULONG port, USB_NODE_CONNECTION_INFORMATION_EX *out)
{
    union { USB_NODE_CONNECTION_INFORMATION_EX i; char b[sizeof(USB_NODE_CONNECTION_INFORMATION_EX) + 32 * sizeof(USB_PIPE_INFO)]; } u;
    DWORD n;
    memset(&u, 0, sizeof u);
    u.i.ConnectionIndex = port;
    if (!DeviceIoControl(hub, IOCTL_USB_GET_NODE_CONNECTION_INFORMATION_EX, &u, sizeof u, &u, sizeof u, &n, NULL)) return FALSE;
    *out = u.i;
    return TRUE;
}
static int read_desc(HANDLE hub, ULONG port, int type, int ix, void *out, int cap)
{
    char b[sizeof(USB_DESCRIPTOR_REQUEST) + 4096];
    USB_DESCRIPTOR_REQUEST *q = (void *)b;
    DWORD n = 0;
    if (cap > 4096) cap = 4096;
    memset(b, 0, sizeof b);
    q->ConnectionIndex = port;
    q->SetupPacket.wValue = (USHORT)(type << 8 | ix);
    q->SetupPacket.wLength = (USHORT)cap;
    if (!DeviceIoControl(hub, IOCTL_USB_GET_DESCRIPTOR_FROM_NODE_CONNECTION, b, sizeof *q + cap, b, sizeof *q + cap, &n, NULL)
        || n <= sizeof *q) return 0;
    n -= sizeof *q;
    memcpy(out, q->Data, n);
    return (int)n;
}
static void read_all(seen_t *s, HANDLE hub, const USB_DEVICE_DESCRIPTOR *dd)
{
    s->d.ndesc = 0;
    s->tried = GetTickCount64();
    memcpy(s->d.desc, dd, 18);
    int at = 18;
    for (int c = 0; c < dd->bNumConfigurations; c++) {
        BYTE h[9];
        if (read_desc(hub, s->port, 2, c, h, 9) != 9) { if (!c) return; break; }
        const int len = h[2] | h[3] << 8;
        if (at + len > (int)sizeof s->d.desc) { if (!c) return; break; }
        if (read_desc(hub, s->port, 2, c, s->d.desc + at, len) != len) { if (!c) return; break; }
        at += len;
    }
    s->d.ndesc = at;
}

static BOOL has_iface(const struct osa_usb_dev *d, int cls, int sub, int pro)
{
    for (int o = 18; o + 2 <= d->ndesc && d->desc[o] >= 2 && o + d->desc[o] <= d->ndesc; o += d->desc[o])
        if (d->desc[o + 1] == 4 && d->desc[o] >= 9 && d->desc[o + 5] == cls
            && (sub < 0 || (d->desc[o + 6] == sub && d->desc[o + 7] == pro))) return TRUE;
    return FALSE;
}

/* is `n` the device `inst` or below it? */
static BOOL below(DEVINST n, const WCHAR *inst)
{
    WCHAR id[MAX_DEVICE_ID_LEN];
    do if (CM_Get_Device_IDW(n, id, MAX_DEVICE_ID_LEN, 0) == CR_SUCCESS && !_wcsicmp(id, inst)) return TRUE;
    while (CM_Get_Parent(&n, n, 0) == CR_SUCCESS);
    return FALSE;
}
static BOOL iface_node(const WCHAR *path, DEVINST *n, WCHAR *inst)     /* inst: MAX_DEVICE_ID_LEN */
{
    DEVPROPTYPE t; ULONG c = MAX_DEVICE_ID_LEN * sizeof(WCHAR);
    return CM_Get_Device_Interface_PropertyW(path, &DEVPKEY_Device_InstanceId, &t, (BYTE *)inst, &c, 0) == CR_SUCCESS
           && CM_Locate_DevNodeW(n, inst, CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS;
}
static WCHAR *iface_list(const GUID *g, WCHAR *inst)
{
    ULONG n = 0;
    if (CM_Get_Device_Interface_List_SizeW(&n, (GUID *)g, inst, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS || n < 2) return NULL;
    WCHAR *b = calloc(n + 64, sizeof *b);
    if (b && CM_Get_Device_Interface_ListW((GUID *)g, inst, b, n + 63, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) == CR_SUCCESS && b[0]) return b;
    free(b);
    return NULL;
}

static BOOL other_keyboard(const WCHAR *inst)
{
    UINT n = 0;
    RAWINPUTDEVICELIST l[64];
    n = 64;
    const UINT got = GetRawInputDeviceList(l, &n, sizeof l[0]);
    if (got == (UINT)-1) return TRUE;
    for (UINT i = 0; i < got; i++) {
        WCHAR name[400] = L"", id[MAX_DEVICE_ID_LEN];
        RID_DEVICE_INFO ri = { .cbSize = sizeof ri };
        UINT c = 399, rc = sizeof ri;
        DEVINST dn;
        if (l[i].dwType != RIM_TYPEKEYBOARD || GetRawInputDeviceInfoW(l[i].hDevice, RIDI_DEVICENAME, name, &c) == (UINT)-1) continue;
        if (GetRawInputDeviceInfoW(l[i].hDevice, RIDI_DEVICEINFO, &ri, &rc) == (UINT)-1 || ri.keyboard.dwNumberOfKeysTotal < 60) continue;
        if (!iface_node(name, &dn, id) || !_wcsnicmp(id, L"ROOT\\", 5)) continue;         /* Remote Desktop's own */
        if (!below(dn, inst)) return TRUE;
    }
    return FALSE;
}

/* A disk in the device goes away with it: every volume on it must be free — locked for a moment, which also writes back
 * what is still in memory. */
static void disk_check(struct osa_usb_dev *d, const WCHAR *inst)
{
    WCHAR *list = iface_list(&OSA_DISK_IFACE, NULL);
    for (const WCHAR *p = list; p && *p; p += wcslen(p) + 1) {
        DEVINST dn; WCHAR id[MAX_DEVICE_ID_LEN];
        if (!iface_node(p, &dn, id) || !below(dn, inst)) continue;
        HANDLE h = CreateFileW(p, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        STORAGE_DEVICE_NUMBER sn; DWORD n;
        const BOOL ok = h != INVALID_HANDLE_VALUE && DeviceIoControl(h, IOCTL_STORAGE_GET_DEVICE_NUMBER, NULL, 0, &sn, sizeof sn, &n, NULL);
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        if (!ok) { strcpy(d->busy, "its disk cannot be checked"); break; }
        WCHAR vol[80];
        HANDLE f = FindFirstVolumeW(vol, 80);
        BOOL more = f != INVALID_HANDLE_VALUE;
        for (; more && !d->busy[0]; more = FindNextVolumeW(f, vol, 80)) {
            const size_t len = wcslen(vol);
            if (len && vol[len - 1] == L'\\') vol[len - 1] = 0;
            HANDLE v = CreateFileW(vol, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
            if (v == INVALID_HANDLE_VALUE) continue;
            union { VOLUME_DISK_EXTENTS e; char b[sizeof(VOLUME_DISK_EXTENTS) + 15 * sizeof(DISK_EXTENT)]; } x;
            BOOL mine = FALSE;
            if (DeviceIoControl(v, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, NULL, 0, &x, sizeof x, &n, NULL))
                for (DWORD i = 0; i < x.e.NumberOfDiskExtents; i++) mine |= x.e.Extents[i].DiskNumber == sn.DeviceNumber;
            CloseHandle(v);
            if (!mine) continue;
            v = CreateFileW(vol, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
            if (v == INVALID_HANDLE_VALUE) { strcpy(d->busy, "Windows uses its disk - set Storage on the port instead"); break; }
            if (!DeviceIoControl(v, FSCTL_LOCK_VOLUME, NULL, 0, NULL, 0, &n, NULL)) strcpy(d->busy, "a file on its disk is open");
            CloseHandle(v);                                                                 /* unlocks */
        }
        if (f != INVALID_HANDLE_VALUE) FindVolumeClose(f);
    }
    free(list);
}

/* PCIROOT(0)#PCI(1400)#USBROOT(0)#USB(2)#USB(3) → "xxxx-2.3" (xxxx = the controller) */
static void short_path(const WCHAR *lp, const WCHAR *hub, ULONG port, char *out, int cap)
{
    unsigned h = 2166136261u;
    const WCHAR *r = wcsstr(lp, L"USBROOT(");
    const WCHAR *end = r ? wcschr(r, L'#') : NULL;
    if (!end) {                                          /* no location: the hub's own name stands for it */
        for (; *hub; hub++) h = (h ^ (unsigned)towlower(*hub)) * 16777619u;
        snprintf(out, (size_t)cap, "%04x-h%lu", h & 0xFFFF, port);
        return;
    }
    for (const WCHAR *p = lp; p < end; p++) h = (h ^ (unsigned)*p) * 16777619u;
    int o = snprintf(out, (size_t)cap, "%04x", (h ^ h >> 16) & 0xFFFF);
    char sep = '-';
    for (const WCHAR *p = end; p && o < cap - 5; p = wcschr(p + 1, L'#')) {
        int n;
        if (swscanf(p, L"#USB(%d)", &n) != 1) break;     /* a function of a composite device: not ours */
        o += snprintf(out + o, (size_t)(cap - o), "%c%d", sep, n);
        sep = '.';
    }
}

int osa_usb_list(struct osa_usb_dev *v, int max)
{
    int n = 0;
    WCHAR *list = iface_list(&GUID_DEVINTERFACE_USB_DEVICE, NULL);
    AcquireSRWLockExclusive(&g_lock);
    for (int i = 0; i < SEEN; i++) if (g_seen[i]) g_seen[i]->here = FALSE;
    for (const WCHAR *p = list; p && *p; p += wcslen(p) + 1) {
        DEVINST dn, hn;
        WCHAR inst[MAX_DEVICE_ID_LEN], hid[MAX_DEVICE_ID_LEN], loc[512];
        ULONG port = 0;
        if (!iface_node(p, &dn, inst) || CM_Get_Parent(&hn, dn, 0) != CR_SUCCESS || CM_Get_Device_IDW(hn, hid, MAX_DEVICE_ID_LEN, 0) != CR_SUCCESS
            || !prop(dn, &DEVPKEY_Device_Address, &port, sizeof port) || !port) continue;
        WCHAR *hl = iface_list(&GUID_DEVINTERFACE_USB_HUB, hid);
        HANDLE hub = hl ? hub_open(hl) : INVALID_HANDLE_VALUE;
        USB_NODE_CONNECTION_INFORMATION_EX ci;
        if (hub == INVALID_HANDLE_VALUE || !port_info(hub, port, &ci) || ci.ConnectionStatus != DeviceConnected || ci.DeviceIsHub) goto next;
        const BOOL stub = !_wcsnicmp(inst, L"USB\\VID_2B23&PID_CAFE", 21);                  /* a program holds it through UsbDk */
        seen_t *s = NULL;
        int at = -1;
        for (int i = 0; i < SEEN && !s; i++) if (g_seen[i] && g_seen[i]->port == port && !_wcsicmp(g_seen[i]->hub, hl)
                                                 && (stub || g_seen[i]->taken || !_wcsicmp(g_seen[i]->inst, inst))
                                                 && g_seen[i]->d.vid == ci.DeviceDescriptor.idVendor
                                                 && g_seen[i]->d.pid == ci.DeviceDescriptor.idProduct) s = g_seen[i];
        for (int i = 0; i < SEEN && !s && at < 0; i++) if (!g_seen[i]) at = i;
        for (int i = 0; i < SEEN && !s && at < 0; i++) if (!g_seen[i]->taken && !g_seen[i]->here) { free(g_seen[i]); g_seen[i] = NULL; at = i; }
        if (!s) {
            if (at < 0 || !(s = calloc(1, sizeof *s))) goto next;
            g_seen[at] = s;
            s->d.slot = at + 1; s->port = port;
            wcsncpy(s->inst, inst, MAX_DEVICE_ID_LEN - 1);
            wcsncpy(s->hub, hl, 299);
            s->d.vid = ci.DeviceDescriptor.idVendor; s->d.pid = ci.DeviceDescriptor.idProduct;
            WCHAR w[128];
            if (prop(dn, &DEVPKEY_Device_BusReportedDeviceDesc, w, sizeof w - 2)) ascii(w, s->d.product, sizeof s->d.product);
            /* the last part of the id is the serial number, or — with an & — one Windows made up */
            const WCHAR *ser = wcsrchr(inst, L'\\');
            if (ser && !wcschr(ser, L'&') && ci.DeviceDescriptor.iSerialNumber) ascii(ser + 1, s->d.serial, sizeof s->d.serial);
            prop(dn, &DEVPKEY_Device_LocationPaths, loc, sizeof loc - 2);
            short_path(loc, hl, port, s->d.path, sizeof s->d.path);
        }
        s->here = TRUE;
        s->d.cfg = ci.CurrentConfigurationValue;
        s->d.mbit = ci.Speed == 0 ? 1 : ci.Speed == 1 ? 12 : 480;
        USB_NODE_CONNECTION_INFORMATION_EX_V2 v2 = { .ConnectionIndex = port, .Length = sizeof v2 };
        DWORD c;
        v2.SupportedUsbProtocols.Usb300 = 1;
        if (DeviceIoControl(hub, IOCTL_USB_GET_NODE_CONNECTION_INFORMATION_EX_V2, &v2, sizeof v2, &v2, sizeof v2, &c, NULL)
            && v2.Flags.DeviceIsOperatingAtSuperSpeedOrHigher) s->d.mbit = 5000;
        if (!s->d.ndesc && !s->taken && (!s->tried || GetTickCount64() - s->tried > 10000)) read_all(s, hub, &ci.DeviceDescriptor);
        s->d.busy[0] = 0; s->d.only_kbd = 0;
        if (stub && !s->taken) strcpy(s->d.busy, "another program has it");
        else if (!s->taken && !s->d.ndesc) strcpy(s->d.busy, "its descriptors cannot be read");
        else if (!s->taken) {
            if (has_iface(&s->d, 3, 1, 1)) s->d.only_kbd = !other_keyboard(inst);
            if (has_iface(&s->d, 8, -1, 0)) disk_check(&s->d, inst);
        }
        if (n < max) v[n++] = s->d;
    next:
        if (hub != INVALID_HANDLE_VALUE) CloseHandle(hub);
        free(hl);
    }
    ReleaseSRWLockExclusive(&g_lock);
    free(list);
    return n;
}

/* ---- an open device -------------------------------------------------------------------------------------------------- */
typedef struct req {
    OVERLAPPED ov;                             /* MUST be first */
    struct req *next;
    dk_req_t   r;
    struct usbdevfs_urb *u;
    int        done, status, n;
    ULONG64   *len;
    dk_iso_t  *res;
} req_t;
typedef struct {
    BOOL    used, gone;
    seen_t *s;
    HANDLE  sys, line, keeper, port, th;
    int     ev;                                /* eventfd: something is done */
    SRWLOCK lock;
    req_t  *fly, *done, **tail;
    BYTE    alt[32];                           /* by interface number */
    BOOL    sick[32];                          /* the pipe stopped at an error: reset before the next transfer */
} dev_t_;
#define DEVS 16
static dev_t_ g_dev[DEVS];

static dev_t_ *dev_of(int fd) { const int i = fd - OSA_USB_FD; return i >= 0 && i < DEVS && g_dev[i].used ? &g_dev[i] : NULL; }
static void poke(dev_t_ *d) { uint64_t one = 1; osa_fd_write(d->ev, &one, sizeof one); }
static int pipe_ix(int ep) { return (ep & 15) | (ep & 0x80 ? 16 : 0); }

static BOOL still_there(dev_t_ *d)
{
    HANDLE hub = hub_open(d->s->hub);
    USB_NODE_CONNECTION_INFORMATION_EX ci;
    const BOOL ok = hub != INVALID_HANDLE_VALUE && port_info(hub, d->s->port, &ci) && ci.ConnectionStatus == DeviceConnected
                    && ci.DeviceDescriptor.idVendor == d->s->d.vid && ci.DeviceDescriptor.idProduct == d->s->d.pid;
    if (hub != INVALID_HANDLE_VALUE) CloseHandle(hub);
    return ok;
}

static int status_of(DWORD err, ULONG64 usbd)                      /* → -errno, as usbfs */
{
    if (err == ERROR_OPERATION_ABORTED) return -ENOENT;
    if (err == ERROR_DEVICE_NOT_CONNECTED || err == ERROR_NO_SUCH_DEVICE) return -ENODEV;
    switch ((ULONG)usbd) {
    case 0:          return err ? -EPROTO : 0;
    case 0xC0000004: case 0xC0000030: return -EPIPE;               /* stall · endpoint halted */
    case 0xC0000008: case 0xC0000012: return -EOVERFLOW;           /* data overrun · babble */
    case 0xC0010000: return -ENOENT;                               /* cancelled */
    case 0xC0007000: return -ENODEV;                               /* device gone */
    }
    return -EPROTO;
}

static unsigned __stdcall done_thread(void *arg)
{
    dev_t_ *d = arg;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    for (;;) {
        DWORD n; ULONG_PTR key; OVERLAPPED *ov = NULL;
        const BOOL ok = GetQueuedCompletionStatus(d->port, &n, &key, &ov, INFINITE);
        const DWORD err = ok ? 0 : GetLastError();
        if (!ov) return 0;
        AcquireSRWLockExclusive(&d->lock);
        req_t **pp = &d->fly;
        while (*pp && &(*pp)->ov != ov) pp = &(*pp)->next;
        req_t *q = *pp;                                            /* NULL = not a transfer */
        if (q) {
            *pp = q->next; q->next = NULL;
            q->status = status_of(err, q->r.Result.UsbdStatus);
            q->n = err ? 0 : (int)q->r.Result.Bytes;
            *d->tail = q; d->tail = &q->next;
        }
        ReleaseSRWLockExclusive(&d->lock);
        if (q) poke(d);
    }
}

static BOOL drain(dev_t_ *d, DWORD ms)
{
    for (ULONGLONG t = GetTickCount64();; Sleep(1)) {
        AcquireSRWLockShared(&d->lock);
        const BOOL idle = !d->fly;
        ReleaseSRWLockShared(&d->lock);
        if (idle) return TRUE;
        if (GetTickCount64() - t >= ms) return FALSE;
    }
}

int osa_usbfs_open(const char *path)
{
    int slot = 0, fd = -1;
    dk_info_t *l = NULL; ULONG n = 0;
    dk_id_t id; BOOL found = FALSE;
    if (sscanf(path, "/dev/bus/usb/001/%d", &slot) != 1 || slot < 1 || slot > SEEN) { errno = ENOENT; return -1; }
    if (!osa_usb_driver()) { errno = EACCES; return -1; }
    /* the list fails while another program is at it, and misses a device that is just being given back: look again, 1.5 s */
    AcquireSRWLockExclusive(&g_one);
    for (int tries = 0; ; tries++) {
    AcquireSRWLockExclusive(&g_lock);
    fd = -1; l = NULL; n = 0;
    seen_t *s = g_seen[slot - 1];
    if (!s || s->taken) { ReleaseSRWLockExclusive(&g_lock); ReleaseSRWLockExclusive(&g_one); errno = s ? EBUSY : ENOENT; return -1; }
    for (int i = 0; i < DEVS && fd < 0; i++) if (!g_dev[i].used) fd = i;
    if (fd >= 0 && dk.GetDevicesList(&l, &n)) {
        /* UsbDk sees the bus's own half of the instance: "3" of Windows' "5&2A8F0B1&0&3", or the serial number */
        const WCHAR *in = wcsrchr(s->inst, L'\\');
        for (ULONG i = 0; i < n && !found; i++) {
            const WCHAR *a = l[i].ID.InstanceID;
            const size_t il = in ? wcslen(in) : 0, al = wcslen(a), dl = in ? (size_t)(in - s->inst) : 0;
            if (!al || al > il - 1 || wcslen(l[i].ID.DeviceID) != dl || _wcsnicmp(l[i].ID.DeviceID, s->inst, dl) || l[i].Port != s->port) continue;
            found = !_wcsicmp(in + il - al, a) && (al == il - 1 || in[il - al - 1] == L'&');
            if (found) id = l[i].ID;
        }
        dk.ReleaseDevicesList(l);
    }
    if (found) { g_dev[fd] = (dev_t_){ .used = TRUE, .s = s }; s->taken = TRUE; }
    ReleaseSRWLockExclusive(&g_lock);
    if (found) break;
    if (fd < 0 || tries == 15) { ReleaseSRWLockExclusive(&g_one); errno = fd < 0 ? EMFILE : ENOENT; return -1; }
    Sleep(100);
    }

    dev_t_ *d = &g_dev[fd];
    seen_t *const s = d->s;
    InitializeSRWLock(&d->lock);
    d->tail = &d->done;
    d->ev = osa_eventfd(0, EFD_NONBLOCK);
    d->sys = keep(&id, &d->line, &d->keeper);
    const DWORD err = GetLastError();
    ReleaseSRWLockExclusive(&g_one);
    if (d->sys) {
        d->port = CreateIoCompletionPort(d->sys, NULL, 1, 1);
        if (d->port) d->th = (HANDLE)_beginthreadex(NULL, 0, done_thread, d, 0, NULL);
    }
    if (!d->th) {
        printf("[usb-pass] UsbDk did not take %ls: error %lu\n", s->inst, err);
        osa_usbfs_close(OSA_USB_FD + fd);
        errno = err == ERROR_ALREADY_EXISTS ? EBUSY : EIO;
        return -1;
    }
    return OSA_USB_FD + fd;
}

static void req_free(req_t *q) { free(q->len); free(q->res); free(q); }

int osa_usbfs_close(int fd)
{
    dev_t_ *d = dev_of(fd);
    if (!d) return osa_fd_close(fd);
    BOOL clean = TRUE;
    if (d->sys) {
        CancelIoEx(d->sys, NULL);
        clean = drain(d, 2000);
    }
    if (d->th) { PostQueuedCompletionStatus(d->port, 0, 0, NULL); WaitForSingleObject(d->th, INFINITE); CloseHandle(d->th); }
    if (d->port) CloseHandle(d->port);
    if (d->sys) {
        CloseHandle(d->sys);
        DWORD n;
        WriteFile(d->line, "q", 1, &n, NULL);
        CloseHandle(d->line);                                      /* the keeper gives it back to Windows */
        WaitForSingleObject(d->keeper, 8000);
        CloseHandle(d->keeper);
    }
    for (req_t *q = d->done, *nx; q; q = nx) { nx = q->next; req_free(q); }
    if (!clean) printf("[usb-pass] a transfer never came back\n");  /* its memory stays the driver's */
    osa_fd_close(d->ev);
    AcquireSRWLockExclusive(&g_lock);
    d->s->taken = FALSE;
    d->used = FALSE;
    ReleaseSRWLockExclusive(&g_lock);
    return 0;
}

ssize_t osa_usbfs_read(int fd, void *b, size_t n)
{
    dev_t_ *d = dev_of(fd);
    if (!d) return osa_fd_read(fd, b, n);
    if (n > (size_t)d->s->d.ndesc) n = (size_t)d->s->d.ndesc;
    memcpy(b, d->s->d.desc, n);
    return (ssize_t)n;
}

int osa_usbfs_poll(struct pollfd *f, nfds_t n, int ms)
{
    struct pollfd g[4];
    if (n > 4) { errno = EINVAL; return -1; }
    for (nfds_t i = 0; i < n; i++) {
        dev_t_ *d = dev_of(f[i].fd);
        g[i] = d ? (struct pollfd){ .fd = d->ev, .events = POLLIN } : f[i];
    }
    const struct timespec ts = { ms / 1000, ms % 1000 * 1000000L };
    const int r = osa_ppoll(g, n, ms < 0 ? NULL : &ts, NULL);
    for (nfds_t i = 0; i < n; i++) {
        dev_t_ *d = dev_of(f[i].fd);
        f[i].revents = g[i].revents;
        if (!d) continue;
        if (g[i].revents) { uint64_t v; osa_fd_read(d->ev, &v, sizeof v); }
        f[i].revents = d->gone ? POLLERR : g[i].revents ? POLLOUT : 0;
    }
    return r;
}

static int submit(dev_t_ *d, struct usbdevfs_urb *u)
{
    static const BYTE type[] = { [USBDEVFS_URB_TYPE_ISO] = DK_ISO, [USBDEVFS_URB_TYPE_INTERRUPT] = DK_INTERRUPT,
                                 [USBDEVFS_URB_TYPE_CONTROL] = DK_CONTROL, [USBDEVFS_URB_TYPE_BULK] = DK_BULK };
    if (d->gone) { errno = ENODEV; return -1; }
    req_t *q = calloc(1, sizeof *q);
    if (!q) { errno = ENOMEM; return -1; }
    q->u = u;
    q->r.EndpointAddress = u->type == USBDEVFS_URB_TYPE_CONTROL ? 0 : u->endpoint;
    q->r.Buffer = u->buffer; q->r.BufferLength = (ULONG64)u->buffer_length;
    q->r.TransferType = type[u->type & 3];
    if (u->type == USBDEVFS_URB_TYPE_ISO) {
        const int k = u->number_of_packets;
        q->len = calloc((size_t)k, sizeof *q->len); q->res = calloc((size_t)k, sizeof *q->res);
        if (!q->len || !q->res) { req_free(q); errno = ENOMEM; return -1; }
        for (int i = 0; i < k; i++) q->len[i] = u->iso_frame_desc[i].length;
        q->r.IsoCount = (ULONG64)k; q->r.IsoLengths = q->len; q->r.Result.IsoResults = q->res;
    } else if (u->type != USBDEVFS_URB_TYPE_CONTROL && d->sick[pipe_ix(u->endpoint)]) {
        d->sick[pipe_ix(u->endpoint)] = FALSE;
        ULONG64 ep = u->endpoint;
        dk_call(d->sys, DK_RESET_PIPE, &ep, sizeof ep);
    }
    const BOOL in = u->type == USBDEVFS_URB_TYPE_CONTROL ? ((BYTE *)u->buffer)[0] & 0x80 : u->endpoint & 0x80;
    AcquireSRWLockExclusive(&d->lock);
    q->next = d->fly; d->fly = q;
    ReleaseSRWLockExclusive(&d->lock);
    SetLastError(0);
    if (DeviceIoControl(d->sys, in ? DK_READ_PIPE : DK_WRITE_PIPE, &q->r, sizeof q->r, &q->r.Result, sizeof q->r.Result, NULL, &q->ov)
        || GetLastError() == ERROR_IO_PENDING) return 0;           /* done at once also comes through the port */
    const DWORD e = GetLastError();
    AcquireSRWLockExclusive(&d->lock);
    req_t **pp = &d->fly;
    while (*pp && *pp != q) pp = &(*pp)->next;
    if (*pp) *pp = q->next;
    ReleaseSRWLockExclusive(&d->lock);
    req_free(q);
    if (!still_there(d)) { d->gone = TRUE; errno = ENODEV; }
    else { printf("[usb-pass] endpoint %02x: Windows error %lu\n", u->endpoint, e); errno = e == ERROR_NOT_FOUND ? ENOENT : EIO; }
    return -1;
}

static int reap(dev_t_ *d, struct usbdevfs_urb **out)
{
    AcquireSRWLockExclusive(&d->lock);
    req_t *q = d->done;
    if (q && !(d->done = q->next)) d->tail = &d->done;
    ReleaseSRWLockExclusive(&d->lock);
    if (!q) { errno = d->gone ? ENODEV : EAGAIN; return -1; }
    struct usbdevfs_urb *u = q->u;
    u->status = q->status; u->actual_length = q->n;
    if (u->type == USBDEVFS_URB_TYPE_ISO)
        for (int i = 0; i < u->number_of_packets; i++) {
            u->iso_frame_desc[i].actual_length = (unsigned)q->res[i].ActualLength;
            u->iso_frame_desc[i].status = q->status ? 1 : (unsigned)q->res[i].TransferResult;
        }
    else if (u->type != USBDEVFS_URB_TYPE_CONTROL && (q->status == -EPROTO || q->status == -EOVERFLOW)) {
        /* Windows stops the pipe at any error; Linux only at a stall, which the guest clears itself */
        d->sick[pipe_ix(u->endpoint)] = TRUE;
        if (q->status == -EPROTO && !still_there(d)) { d->gone = TRUE; u->status = -ENODEV; }
    }
    req_free(q);
    *out = u;
    return 0;
}

/* UsbDk counts interfaces; the guest names them. */
static int if_ix(dev_t_ *d, int num)
{
    const BYTE *b = d->s->d.desc;
    int ix = 0, cfg = 0; DWORD seen = 0;
    for (int o = 18; o + 2 <= d->s->d.ndesc && b[o] >= 2; o += b[o]) {
        if (b[o + 1] == 2 && ++cfg > 1) break;
        if (b[o + 1] != 4 || b[o + 2] >= 32 || (seen >> b[o + 2] & 1)) continue;
        if (b[o + 2] == num) return ix;
        seen |= 1u << b[o + 2]; ix++;
    }
    return -1;
}
static int set_alt(dev_t_ *d, int num, int alt)
{
    const int ix = num < 32 ? if_ix(d, num) : -1;
    if (ix < 0) { errno = EINVAL; return -1; }
    /* UsbDk holds this call until everything under way has ended — a waiting button of a headset, say, for ever */
    AcquireSRWLockShared(&d->lock);
    for (req_t *q = d->fly; q; q = q->next) if (q->r.TransferType != DK_BULK || (q->r.EndpointAddress & 0x80)) CancelIoEx(d->sys, &q->ov);
    ReleaseSRWLockShared(&d->lock);
    if (!drain(d, 500)) { CancelIoEx(d->sys, NULL); drain(d, 1000); }
    ULONG64 ia[2] = { (ULONG64)ix, (ULONG64)alt };
    if (!dk_call(d->sys, DK_SET_ALT, ia, sizeof ia)) {
        const DWORD e = GetLastError();
        if (!still_there(d)) { d->gone = TRUE; errno = ENODEV; } else { printf("[usb-pass] interface %d setting %d: Windows error %lu\n", num, alt, e); errno = EIO; }
        return -1;
    }
    d->alt[num] = (BYTE)alt;
    return 0;
}

int osa_usbfs_ioctl(int fd, int req, void *arg)
{
    dev_t_ *d = dev_of(fd);
    if (!d) { errno = EBADF; return -1; }
    switch (req) {
    case USBDEVFS_SUBMITURB:      return submit(d, arg);
    case USBDEVFS_REAPURBNDELAY:  return reap(d, arg);
    case USBDEVFS_DISCARDURB: {
        AcquireSRWLockShared(&d->lock);
        for (req_t *q = d->fly; q; q = q->next) if (q->u == arg) { CancelIoEx(d->sys, &q->ov); break; }
        ReleaseSRWLockShared(&d->lock);
        return 0;
    }
    case USBDEVFS_CLEAR_HALT: {
        ULONG64 ep = *(unsigned *)arg;
        if (dk_call(d->sys, DK_RESET_PIPE, &ep, sizeof ep)) { d->sick[pipe_ix((int)ep)] = FALSE; return 0; }
        errno = still_there(d) ? EIO : ENODEV;
        return -1;
    }
    case USBDEVFS_SETINTERFACE: {
        const struct usbdevfs_setinterface *a = arg;
        return set_alt(d, (int)a->interface, (int)a->altsetting);
    }
    case USBDEVFS_SETCONFIGURATION:                                /* UsbDk set the first one */
        if (*(int *)arg == d->s->d.desc[18 + 5]) return 0;
        errno = EINVAL;
        return -1;
    case USBDEVFS_RESET:
        for (int i = 0; i < 32; i++) if (d->alt[i] && set_alt(d, i, 0) < 0 && d->gone) return -1;
        if (!dk_call(d->sys, DK_RESET_DEV, NULL, 0) && !still_there(d)) { d->gone = TRUE; errno = ENODEV; return -1; }
        memset(d->sick, 0, sizeof d->sick);
        return 0;
    }
    return 0;                                                      /* claiming · giving back: the whole device is ours */
}

/* ---- coming and going ------------------------------------------------------------------------------------------------ */
static HANDLE g_changed;
static void (*g_tell)(void);
static DWORD CALLBACK on_change(HCMNOTIFICATION h, PVOID ctx, CM_NOTIFY_ACTION a, PCM_NOTIFY_EVENT_DATA e, DWORD n)
{
    (void)h; (void)ctx; (void)a; (void)e; (void)n;
    SetEvent(g_changed);
    return ERROR_SUCCESS;
}
static unsigned __stdcall watch(void *arg)
{
    (void)arg;
    for (;;) {
        WaitForSingleObject(g_changed, INFINITE);
        while (WaitForSingleObject(g_changed, 300) == WAIT_OBJECT_0) { /* until it is quiet */ }
        for (int i = 0; i < DEVS; i++) {
            AcquireSRWLockShared(&g_lock);
            const BOOL look = g_dev[i].used && g_dev[i].th && !g_dev[i].gone && !still_there(&g_dev[i]);
            if (look) { g_dev[i].gone = TRUE; poke(&g_dev[i]); }
            ReleaseSRWLockShared(&g_lock);
        }
        g_tell();
    }
    return 0;
}
int osa_usb_watch(void (*changed)(void))
{
    CM_NOTIFY_FILTER f = { .cbSize = sizeof f, .FilterType = CM_NOTIFY_FILTER_TYPE_DEVICEINTERFACE };
    static HCMNOTIFICATION h;
    f.u.DeviceInterface.ClassGuid = GUID_DEVINTERFACE_USB_DEVICE;
    g_tell = changed;
    g_changed = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!g_changed || CM_Register_Notification(&f, NULL, on_change, &h) != CR_SUCCESS) return -1;
    return _beginthreadex(NULL, 0, watch, NULL, 0, NULL) ? 0 : -1;
}

/* ---- the driver's installer ------------------------------------------------------------------------------------------- */
#define DK_MSI L"UsbDk_1.0.22_x64.msi"         /* tools/usbdk/VERSION */
static volatile LONG g_inst;                   /* 0 idle · 1 running · 2 over */
static DWORD g_inst_rc;
static WCHAR g_msi[600];
static unsigned __stdcall inst_thread(void *arg)
{
    (void)arg;
    WCHAR par[700];
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    _snwprintf(par, 700, L"/i \"%ls\" /passive /norestart", g_msi);
    SHELLEXECUTEINFOW x = { .cbSize = sizeof x, .fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC, .lpVerb = L"runas", .lpFile = L"msiexec.exe",
                            .lpParameters = par, .nShow = SW_SHOWNORMAL };
    if (!ShellExecuteExW(&x)) g_inst_rc = GetLastError();
    else { WaitForSingleObject(x.hProcess, INFINITE); GetExitCodeProcess(x.hProcess, &g_inst_rc); CloseHandle(x.hProcess); }
    CoUninitialize();
    InterlockedExchange(&g_inst, 2);
    return 0;
}
int osa_usb_driver_install(char *why, unsigned cap)
{
    if (g_inst == 1) { snprintf(why, cap, "it is being installed already"); return 0; }
    GetModuleFileNameW(NULL, g_msi, 560);
    WCHAR *sl = wcsrchr(g_msi, L'\\');
    if (sl) wcscpy(sl + 1, DK_MSI);
    if (GetFileAttributesW(g_msi) == INVALID_FILE_ATTRIBUTES) { snprintf(why, cap, "%ls is missing - reinstall OS Adapter", DK_MSI); return 0; }
    g_inst = 1;
    const uintptr_t t = _beginthreadex(NULL, 0, inst_thread, NULL, 0, NULL);
    if (!t) { g_inst = 0; snprintf(why, cap, "no thread"); return 0; }
    CloseHandle((HANDLE)t);
    return 1;
}
int osa_usb_driver_poll(char *why, unsigned cap)
{
    if (g_inst == 1) return 0;
    g_inst = 0;
    printf("[usb-pass] the UsbDk installer: %lu\n", g_inst_rc);
    if (g_inst_rc == ERROR_CANCELLED || g_inst_rc == ERROR_INSTALL_USEREXIT) snprintf(why, cap, "the installation was cancelled");
    else if (g_inst_rc == ERROR_SUCCESS_REBOOT_REQUIRED) snprintf(why, cap, "Windows has to restart first");
    else if (g_inst_rc) snprintf(why, cap, "Windows Installer error %lu", g_inst_rc);
    else {
        for (int i = 0; i < 6; i++) { if (osa_usb_driver()) return 1; Sleep(500); }
        snprintf(why, cap, "Windows has to restart first");
    }
    return -1;
}
