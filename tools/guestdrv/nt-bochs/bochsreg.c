/*
 * bochsreg.c — BOCHSREG.EXE (bochsvbe.inf puts it under Run): when the registry display mode is empty, it sets and saves
 * the INF's DefaultSettings (1024×768×32) as the registry mode — what Display Properties' «Apply» does.
 *
 * Why: the INF's DefaultSettings land in Control\Video\{guid}\0000, which boot uses, but XP answers
 * EnumDisplaySettings(ENUM_REGISTRY_SETTINGS) from the hardware-profile key (Hardware Profiles\Current\…\Video\{guid}\0000),
 * and nobody writes that until someone applies a mode.  With it empty the registry mode reads 0×0, and when a
 * full-screen program that set a temporary mode (CDS_FULLSCREEN — every Direct3D game) exits, XP «restores» that
 * empty mode and the desktop drops to 640×480 (12-06: 3DMark2001 SE · wined3d log).
 *
 * Only when the registry mode is empty: a mode the user has chosen is left alone.
 *
 * When: every logon (the INF puts it under Run).  Right after the install, before the restart, the registry mode reads
 * as saved (1024×768×32); after the restart it reads 0×0×0 — so a check at install time (RunOnce runs at once) finds
 * nothing to do (12-06 · fresh XP SP3 · old INF).  At a logon where the mode is saved, or the screen is not ours, it does
 * nothing.  /v shows what it saw and did.
 *
 * Which mode (§mon-model, 12-06): the monitor's preferred size — the miniport reads the EDID and records it in the
 * base key (OSA.EdidXResolution · YResolution) — at the INF's colour depth, or the deepest below it the card's memory holds.  Without an EDID (a monitor with no DDC):
 * the INF's DefaultSettings from the base key, not the current mode — after the driver is reinstalled over
 * itself (Update Driver) XP boots at 640×480 with the profile key empty (12-06 · x2-xpd3d disk), and saving the current
 * mode would keep that.  The current mode only when the base key has none.
 */
#include <windows.h>
#include <string.h>

/* Is the primary adapter driven by bochsvid?  Its DeviceKey is \Registry\Machine\System\CurrentControlSet\Control\Video\{guid}\0000
 * and {guid}\Video\Service names the miniport.  Another card's driver (the user moved to another card) → nothing to do. */
static char why[512];                                   /* /v: what it saw */
static DEVMODEA reg, cur;
static char base[160];                                  /* Control\Video\{guid}\0000 */

static int ours_on_screen(void)
{
    DISPLAY_DEVICEA dd;
    char key[160], svc[64], *p;
    DWORD i, n, t;
    HKEY k;
    for (i = 0; ; i++) {
        ZeroMemory(&dd, sizeof dd); dd.cb = sizeof dd;
        if (!EnumDisplayDevicesA(NULL, i, &dd, 0)) return 0;
        if (dd.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) break;
    }
    if (_strnicmp(dd.DeviceKey, "\\Registry\\Machine\\", 18)) return 0;
    lstrcpynA(key, dd.DeviceKey + 18, sizeof key - 8);
    lstrcpyA(base, key);
    if (!(p = strrchr(key, '\\'))) return 0;
    lstrcpyA(p + 1, "Video");
    n = sizeof svc; svc[0] = 0;
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, key, 0, KEY_QUERY_VALUE, &k) != ERROR_SUCCESS) return 0;
    if (RegQueryValueExA(k, "Service", NULL, &t, (BYTE *)svc, &n) != ERROR_SUCCESS || t != REG_SZ) svc[0] = 0;
    RegCloseKey(k);
    wsprintfA(why, "primary %s\nkey %s\nservice %s", dd.DeviceName, dd.DeviceKey, svc);
    return !lstrcmpiA(svc, "bochsvid");
}

/* a 4-byte value in the base key: the INF's DefaultSettings.* (DWORD) or the miniport's OSA.* (videoprt writes
 * REG_BINARY) · 0 = none */
static DWORD base_value(const char *v)
{
    DWORD x = 0, n = sizeof x, t;
    HKEY k;
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, base, 0, KEY_QUERY_VALUE, &k) != ERROR_SUCCESS) return 0;
    if (RegQueryValueExA(k, v, NULL, &t, (BYTE *)&x, &n) != ERROR_SUCCESS || (t != REG_DWORD && t != REG_BINARY) || n != 4) x = 0;
    RegCloseKey(k);
    return x;
}

static int done(const char *cl, int rc, const char *what)
{
    char m[700];
    if (cl && strstr(cl, "/v")) { wsprintfA(m, "%s\nregistry %lux%lux%lu\ncurrent %lux%lux%lu\n\n%s (%d)", why, reg.dmPelsWidth,
        reg.dmPelsHeight, reg.dmBitsPerPel, cur.dmPelsWidth, cur.dmPelsHeight, cur.dmBitsPerPel, what, rc); MessageBoxA(NULL, m, "bochsreg", MB_OK); }
    return rc;
}

int WINAPI WinMain(HINSTANCE hi, HINSTANCE hp, LPSTR cl, int show)
{
    LONG r;
    (void)hi; (void)hp; (void)show;
    if (!ours_on_screen()) return done(cl, 0, "the screen is not bochsvid - nothing to do");
    ZeroMemory(&reg, sizeof reg); reg.dmSize = sizeof reg;
    ZeroMemory(&cur, sizeof cur); cur.dmSize = sizeof cur;
    if (EnumDisplaySettingsA(NULL, ENUM_REGISTRY_SETTINGS, &reg) && reg.dmPelsWidth && reg.dmPelsHeight && reg.dmBitsPerPel)
        return done(cl, 0, "registry mode already saved");
    if (!EnumDisplaySettingsA(NULL, ENUM_CURRENT_SETTINGS, &cur) || !cur.dmPelsWidth || !cur.dmPelsHeight)
        return done(cl, 1, "no current mode");
    {
        DWORD w = base_value("DefaultSettings.XResolution"), h = base_value("DefaultSettings.YResolution"),
              b = base_value("DefaultSettings.BitsPerPel");
        DWORD ew = base_value("OSA.EdidXResolution"), eh = base_value("OSA.EdidYResolution");
        if (ew && eh) { w = ew; h = eh; }                  /* §mon-model — the monitor's preferred size */
        if (!b) b = 32;
        wsprintfA(why + lstrlenA(why), "\nINF %lux%lu · EDID %lux%lu", base_value("DefaultSettings.XResolution"),
                  base_value("DefaultSettings.YResolution"), ew, eh);
        if (w && h) { cur.dmPelsWidth = w; cur.dmPelsHeight = h; cur.dmBitsPerPel = b; cur.dmDisplayFrequency = 0; }
    }
    cur.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL | (cur.dmDisplayFrequency ? DM_DISPLAYFREQUENCY : 0);
    /* The deepest colour the card holds at that size (the std card's 4 MB: 1280×1024 at 16 bpp) */
    {
        static const DWORD depth[] = { 32, 16, 8 };
        DWORD want = cur.dmBitsPerPel, i;
        r = ChangeDisplaySettingsA(&cur, CDS_UPDATEREGISTRY | CDS_GLOBAL);
        for (i = 0; r == DISP_CHANGE_BADMODE && i < 3; i++) {
            if (depth[i] >= want) continue;
            cur.dmBitsPerPel = depth[i];
            r = ChangeDisplaySettingsA(&cur, CDS_UPDATEREGISTRY | CDS_GLOBAL);
        }
        /* The monitor's size is past the card (the std card's 1600 × 1200: a 1680 × 1050 LCD) — the INF's
         * size, so the registry mode is not left empty */
        if (r == DISP_CHANGE_BADMODE && base_value("DefaultSettings.XResolution") && base_value("DefaultSettings.YResolution")) {
            cur.dmPelsWidth = base_value("DefaultSettings.XResolution");
            cur.dmPelsHeight = base_value("DefaultSettings.YResolution");
            for (i = 0, r = DISP_CHANGE_BADMODE; r == DISP_CHANGE_BADMODE && i < 3; i++) {
                if (depth[i] > want) continue;
                cur.dmBitsPerPel = depth[i];
                r = ChangeDisplaySettingsA(&cur, CDS_UPDATEREGISTRY | CDS_GLOBAL);
            }
        }
    }
    return done(cl, (int)r, r == DISP_CHANGE_SUCCESSFUL ? "set and saved the mode (shown as current)" : "ChangeDisplaySettings failed");
}
