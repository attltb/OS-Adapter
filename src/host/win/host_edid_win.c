/*
 * host/win/host_edid_win.c — §host-mon on Windows (host/host_edid.c's outputs · DESIGN-WINDOWS-PORT «윈도우에서 할 일» 4).
 *
 * The desktop's active monitors in SDL2's display order (the primary first, then the others as EnumDisplayDevices
 * lists them — SDL's WIN_InitModes), so host_edid.c's (auto) picks land where sdl_fb.c puts the windows: Monitor-1's
 * window centred on display 0, Monitor-2's on the first other display.  A monitor's EDID is the one Windows read over
 * DDC and keeps in the registry: its device interface name \\?\DISPLAY#<hwid>#<instance>#{guid} names
 * HKLM\SYSTEM\CurrentControlSet\Enum\DISPLAY\<hwid>\<instance>\Device Parameters, value EDID.  The connector name is
 * the adapter output's GDI name (DISPLAY1 …).  A monitor without an EDID there is no candidate (as Linux).
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>

#define EDD_GET_DEVICE_INTERFACE_NAME_ 0x00000001

/* the registry EDID of the monitor whose interface name is `iface` · its length (0 = none) */
static DWORD reg_edid(const char *iface, unsigned char *out, DWORD cap)
{
    char id[256], key[400];
    const char *s = iface;
    if (!strncmp(s, "\\\\?\\", 4)) s += 4;
    snprintf(id, sizeof id, "%s", s);
    char *part[4] = { id, NULL, NULL, NULL };
    for (int k = 1; k < 4; k++) {                                  /* DISPLAY # hwid # instance # {guid} */
        char *h = strchr(part[k - 1], '#');
        if (!h) return 0;
        *h = 0; part[k] = h + 1;
    }
    snprintf(key, sizeof key, "SYSTEM\\CurrentControlSet\\Enum\\%s\\%s\\%s\\Device Parameters", part[0], part[1], part[2]);
    DWORD len = cap;
    if (RegGetValueA(HKEY_LOCAL_MACHINE, key, "EDID", RRF_RT_REG_BINARY, NULL, out, &len) != ERROR_SUCCESS) return 0;
    return len;
}

/* The i-th active monitor (SDL order) that has an EDID: conn = DISPLAYn · edid/len.  0 = no more. */
int host_win_monitor_edid(int i, char *conn, size_t conn_cap, unsigned char edid[256], size_t *len)
{
    int seen = 0;
    for (int pass = 0; pass < 2; pass++) {                          /* SDL: the primary first, then the rest */
        DISPLAY_DEVICEA ad; ad.cb = sizeof ad;
        for (DWORD a = 0; EnumDisplayDevicesA(NULL, a, &ad, 0); a++, ad.cb = sizeof ad) {
            if (!(ad.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP)) continue;
            if (!!(ad.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) != (pass == 0)) continue;
            DISPLAY_DEVICEA md; md.cb = sizeof md;
            for (DWORD m = 0; EnumDisplayDevicesA(ad.DeviceName, m, &md, EDD_GET_DEVICE_INTERFACE_NAME_); m++, md.cb = sizeof md) {
                if (!(md.StateFlags & DISPLAY_DEVICE_ACTIVE)) continue;
                unsigned char buf[256];
                DWORD n = reg_edid(md.DeviceID, buf, sizeof buf);
                if (n < 128) continue;
                if (seen++ != i) break;                             /* one monitor per output (no clone sets) */
                const char *g = ad.DeviceName;                      /* \\.\DISPLAY1 → DISPLAY1 */
                if (!strncmp(g, "\\\\.\\", 4)) g += 4;
                snprintf(conn, conn_cap, "%s", g);
                memcpy(edid, buf, n);
                *len = n;
                return 1;
            }
        }
    }
    return 0;
}
