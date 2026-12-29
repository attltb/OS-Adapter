/*
 * host/win/com_host_win.c — serial ports of this computer on Windows (host/com_host.h · box runner).
 * docs/device/DESIGN-SERIAL-LPT.md §9.
 */
#include <windows.h>
#include <setupapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#undef VOID                  /* winnt.h has it as a macro, efi.h as a type */
#include "host/com_host.h"

void serial_printf(const char *fmt, ...);   /* tools/serial.h — not included: efi.h types clash with <windows.h> */

struct hcom_s {
    HANDLE  h, ev;
    OVERLAPPED ro, wo;
    BOOLEAN rd_on, wr_on;
    UINT8   rbuf[256], wbuf[256];
    DWORD   wn;
    UINT8   err;            /* LSR bits seen since the last read */
    BOOLEAN brk;
    UINT8   lcr;
    DCB     saved; COMMTIMEOUTS saved_to;
};

/* ---- listing ---- */

/* {4d36e978-e325-11ce-bfc1-08002be10318} — device class «Ports (COM & LPT)» */
static const GUID ports_class = { 0x4d36e978, 0xe325, 0x11ce, { 0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18 } };

/* USB\VID_2341&PID_0043&MI_00\<serial> · FTDIBUS\VID_0403+PID_6001+A50285BIA\0000 */
static BOOLEAN usb_id(const char *inst, char *id, size_t cap)
{
    const char *v = strstr(inst, "VID_"), *p = strstr(inst, "PID_"), *m = strstr(inst, "MI_");
    if (!v || !p) return FALSE;
    char ser[48] = "";
    unsigned ifn = m ? (unsigned)strtoul(m + 3, NULL, 16) : 0;
    if (!strncmp(inst, "FTDIBUS", 7)) {
        const char *s = p + 8;                                  /* PID_xxxx */
        if (*s == '+') {
            snprintf(ser, sizeof ser, "%.*s", (int)strcspn(s + 1, "\\"), s + 1);
            size_t n = strlen(ser);
            if (n && ser[n - 1] >= 'A' && ser[n - 1] <= 'D') { ifn = (unsigned)(ser[n - 1] - 'A'); ser[n - 1] = 0; }
        }
    } else {
        const char *s = strrchr(inst, '\\');
        if (s) snprintf(ser, sizeof ser, "%s", s + 1);
    }
    if (strchr(ser, '&')) ser[0] = 0;                           /* made up by Windows: the device has none */
    char vs[5], ps[5];
    snprintf(vs, sizeof vs, "%.4s", v + 4); snprintf(ps, sizeof ps, "%.4s", p + 4);
    for (char *c = vs; *c; c++) if (*c >= 'A' && *c <= 'F') *c += 32;
    for (char *c = ps; *c; c++) if (*c >= 'A' && *c <= 'F') *c += 32;
    snprintf(id, cap, "usb:%s:%s:%s:%x", vs, ps, ser, ifn);
    return TRUE;
}

static int by_num(const void *a, const void *b) { return atoi(((const hcom_info_t *)a)->node + 3) - atoi(((const hcom_info_t *)b)->node + 3); }

int hcom_list(hcom_info_t *out, int max)
{
    int n = 0;
    HKEY k;
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "HARDWARE\\DEVICEMAP\\SERIALCOMM", 0, KEY_READ, &k) == ERROR_SUCCESS) {
        for (DWORD i = 0; n < max; i++) {
            char name[256]; BYTE val[64]; DWORD nn = sizeof name, vn = sizeof val - 1, ty;
            if (RegEnumValueA(k, i, name, &nn, NULL, &ty, val, &vn) != ERROR_SUCCESS) break;
            val[vn] = 0;
            if (ty != REG_SZ || strncmp((char *)val, "COM", 3)) continue;
            hcom_info_t *o = &out[n++];
            memset(o, 0, sizeof *o);
            snprintf(o->node, sizeof o->node, "%s", (char *)val);
            snprintf(o->id, sizeof o->id, "com:%d", atoi((char *)val + 3));
            snprintf(o->label, sizeof o->label, "%s", (char *)val);
        }
        RegCloseKey(k);
    }
    HDEVINFO di = SetupDiGetClassDevsA(&ports_class, NULL, NULL, DIGCF_PRESENT);
    SP_DEVINFO_DATA dd = { .cbSize = sizeof dd };
    for (DWORD i = 0; di != INVALID_HANDLE_VALUE && SetupDiEnumDeviceInfo(di, i, &dd); i++) {
        char port[32] = "", inst[256] = "", fr[128] = "";
        DWORD pn = sizeof port - 1;
        HKEY dk = SetupDiOpenDevRegKey(di, &dd, DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_READ);
        if (dk == INVALID_HANDLE_VALUE) continue;
        RegQueryValueExA(dk, "PortName", NULL, NULL, (BYTE *)port, &pn);
        RegCloseKey(dk);
        SetupDiGetDeviceInstanceIdA(di, &dd, inst, sizeof inst, NULL);
        SetupDiGetDeviceRegistryPropertyA(di, &dd, SPDRP_FRIENDLYNAME, NULL, (BYTE *)fr, sizeof fr - 1, NULL);
        for (int j = 0; j < n; j++) {
            if (strcmp(out[j].node, port)) continue;
            usb_id(inst, out[j].id, sizeof out[j].id);
            if (fr[0]) snprintf(out[j].label, sizeof out[j].label, "%.63s", fr);     /* «USB Serial Port (COM3)» */
        }
    }
    if (di != INVALID_HANDLE_VALUE) SetupDiDestroyDeviceInfoList(di);
    qsort(out, (size_t)n, sizeof *out, by_num);
    for (int i = 1; i < n; i++) {
        int same = 1; size_t len = strlen(out[i].id);
        for (int j = 0; j < i; j++)
            if (!strncmp(out[j].id, out[i].id, len) && (!out[j].id[len] || out[j].id[len] == '#')) same++;
        if (same > 1) snprintf(out[i].id + len, sizeof out[i].id - len, "#%d", same);
    }
    return n;
}

/* ---- open / close ---- */

hcom_t *hcom_new(void)
{
    hcom_t *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    c->h = INVALID_HANDLE_VALUE;
    c->ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    c->ro.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
    c->wo.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
    return c;
}
void hcom_free(hcom_t *c)
{
    hcom_close(c);
    CloseHandle(c->ev); CloseHandle(c->ro.hEvent); CloseHandle(c->wo.hEvent);
    free(c);
}

/* One read is always out: it ends with the first bytes there are, or empty after 1 s. */
static BOOLEAN rd_start(hcom_t *c)
{
    if (c->rd_on) return TRUE;
    ResetEvent(c->ro.hEvent);
    if (!ReadFile(c->h, c->rbuf, sizeof c->rbuf, NULL, &c->ro) && GetLastError() != ERROR_IO_PENDING) return FALSE;
    c->rd_on = TRUE;
    return TRUE;
}

BOOLEAN hcom_open(hcom_t *c, const hcom_info_t *info, char *why, size_t cap)
{
    char path[80];
    snprintf(path, sizeof path, "\\\\.\\%s", info->node);
    HANDLE h = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        if (e == ERROR_ACCESS_DENIED) snprintf(why, cap, "%s is in use by another program", info->node);
        else                          snprintf(why, cap, "%s: error %lu", info->node, (unsigned long)e);
        return FALSE;
    }
    c->saved.DCBlength = sizeof c->saved;
    if (!GetCommState(h, &c->saved)) { snprintf(why, cap, "%s is not a serial port", info->node); CloseHandle(h); return FALSE; }
    GetCommTimeouts(h, &c->saved_to);
    COMMTIMEOUTS to = { .ReadIntervalTimeout = MAXDWORD, .ReadTotalTimeoutMultiplier = MAXDWORD, .ReadTotalTimeoutConstant = 1000 };
    SetCommTimeouts(h, &to);
    PurgeComm(h, PURGE_RXCLEAR | PURGE_TXCLEAR);
    c->h = h;
    c->rd_on = c->wr_on = c->brk = FALSE;
    c->err = 0;
    hcom_set_line(c, 0x03, 9600);
    return TRUE;
}

void hcom_close(hcom_t *c)
{
    DWORD n;
    if (c->h == INVALID_HANDLE_VALUE) return;
    if (c->brk) ClearCommBreak(c->h);
    CancelIo(c->h);
    if (c->rd_on) GetOverlappedResult(c->h, &c->ro, &n, TRUE);
    if (c->wr_on) GetOverlappedResult(c->h, &c->wo, &n, TRUE);
    c->rd_on = c->wr_on = FALSE;
    SetCommState(c->h, &c->saved);
    SetCommTimeouts(c->h, &c->saved_to);
    CloseHandle(c->h);
    c->h = INVALID_HANDLE_VALUE;
}

/* ---- data ---- */

static void see_errors(hcom_t *c, DWORD e)
{
    if (e & CE_RXPARITY) c->err |= 0x04;
    if (e & CE_FRAME)    c->err |= 0x08;
    if (e & CE_BREAK)    c->err |= 0x10;
}

int hcom_read(hcom_t *c, UINT16 *out, int max)
{
    DWORD n = 0;
    if (!rd_start(c)) return -1;
    if (WaitForSingleObject(c->ro.hEvent, 0) != WAIT_OBJECT_0) return 0;
    c->rd_on = FALSE;
    if (!GetOverlappedResult(c->h, &c->ro, &n, FALSE)) return -1;
    if (n > (DWORD)max) n = (DWORD)max;                 /* max >= sizeof rbuf at the one caller */
    for (DWORD i = 0; i < n; i++) out[i] = c->rbuf[i];
    if (n && c->err) { out[0] |= (UINT16)(c->err << 8); c->err = 0; }     /* Windows tells no position */
    return rd_start(c) ? (int)n : -1;
}

int hcom_write(hcom_t *c, const UINT8 *b, int n)
{
    DWORD w;
    if (c->wr_on) {
        if (WaitForSingleObject(c->wo.hEvent, 0) != WAIT_OBJECT_0) return 0;
        c->wr_on = FALSE;
        if (!GetOverlappedResult(c->h, &c->wo, &w, FALSE)) return -1;
    }
    if (n > (int)sizeof c->wbuf) n = (int)sizeof c->wbuf;
    memcpy(c->wbuf, b, (size_t)n);
    ResetEvent(c->wo.hEvent);
    if (!WriteFile(c->h, c->wbuf, (DWORD)n, NULL, &c->wo) && GetLastError() != ERROR_IO_PENDING) return -1;
    c->wr_on = TRUE;
    c->wn = (DWORD)n;
    return n;
}

int hcom_outq(hcom_t *c)
{
    COMSTAT st = { 0 };
    DWORD e = 0;
    if (!ClearCommError(c->h, &e, &st)) return 0;
    see_errors(c, e);
    if (st.cbOutQue) return (int)st.cbOutQue;
    return c->wr_on && WaitForSingleObject(c->wo.hEvent, 0) != WAIT_OBJECT_0 ? 1 : 0;
}

/* ---- line ---- */

void hcom_set_line(hcom_t *c, UINT8 lcr, UINT32 baud)
{
    static const BYTE par[8] = { 0, ODDPARITY, 0, EVENPARITY, 0, MARKPARITY, 0, SPACEPARITY };
    BOOLEAN brk = !!(lcr & 0x40);
    DCB d = { .DCBlength = sizeof d };
    if (baud && GetCommState(c->h, &d)) {
        BYTE keep_dtr = d.fDtrControl, keep_rts = d.fRtsControl;
        memset(&d, 0, sizeof d);
        d.DCBlength = sizeof d;
        d.fBinary = TRUE;
        d.BaudRate = baud;
        d.ByteSize = (BYTE)(5 + (lcr & 3));
        d.Parity = par[(lcr >> 3) & 7];
        d.fParity = d.Parity != NOPARITY;
        d.StopBits = (lcr & 4) ? ((lcr & 3) ? TWOSTOPBITS : ONE5STOPBITS) : ONESTOPBIT;
        d.fDtrControl = keep_dtr == DTR_CONTROL_ENABLE ? DTR_CONTROL_ENABLE : DTR_CONTROL_DISABLE;
        d.fRtsControl = keep_rts == RTS_CONTROL_ENABLE ? RTS_CONTROL_ENABLE : RTS_CONTROL_DISABLE;
        if (!SetCommState(c->h, &d))
            serial_printf("[com-host] ★%u baud, LCR %x: Windows error %u\n", (UINT64)baud, (UINT64)lcr, (UINT64)GetLastError());
        c->lcr = lcr;
    }
    if (brk != c->brk) { if (brk) SetCommBreak(c->h); else ClearCommBreak(c->h); c->brk = brk; }
}

/* Through the DCB, not EscapeCommFunction: SetCommState puts back what the DCB says. */
void hcom_set_mctrl(hcom_t *c, BOOLEAN dtr, BOOLEAN rts)
{
    DCB d = { .DCBlength = sizeof d };
    if (GetCommState(c->h, &d)) {
        d.fDtrControl = dtr ? DTR_CONTROL_ENABLE : DTR_CONTROL_DISABLE;
        d.fRtsControl = rts ? RTS_CONTROL_ENABLE : RTS_CONTROL_DISABLE;
        SetCommState(c->h, &d);
    }
    EscapeCommFunction(c->h, dtr ? SETDTR : CLRDTR);
    EscapeCommFunction(c->h, rts ? SETRTS : CLRRTS);
}

int hcom_get_msr(hcom_t *c)
{
    DWORD m;
    if (!GetCommModemStatus(c->h, &m)) return -1;
    return ((m & MS_CTS_ON) ? 0x10 : 0) | ((m & MS_DSR_ON) ? 0x20 : 0) | ((m & MS_RING_ON) ? 0x40 : 0) | ((m & MS_RLSD_ON) ? 0x80 : 0);
}

/* ---- waiting ---- */

void hcom_wait(hcom_t *c, UINT32 us, BOOLEAN want_rx)
{
    HANDLE w[2] = { c->ev, c->ro.hEvent };
    WaitForMultipleObjects(want_rx && c->rd_on ? 2 : 1, w, FALSE, (us + 999) / 1000);
}
void hcom_wake(hcom_t *c) { SetEvent(c->ev); }
