/*
 * boot_cfg.c — /BOOT.INI loader.  See boot_cfg.h.
 */

#include "boot_cfg.h"
#include "ini.h"
#include "fs/meta.h"
#include "tools/serial.h"

/* ================================================================== */
/* Defaults                                                            */
/* ================================================================== */

void boot_cfg_set_defaults(boot_cfg_t *c)
{
    UINT8 *z = (UINT8 *)c;
    for (UINTN i = 0; i < sizeof(*c); i++) z[i] = 0xFF;

    for (UINTN i = 0; i < BOOT_CFG_MAX_ENTRIES; i++)
        c->priority[i] = BOOT_CFG_END;

    /* Safe baseline: boot primary master HDD (0x80) only.  Install
     * scenarios override via their experiment ini → make-machine-dir.sh
     * seeds /BOOT.INI with the installer slot prepended. */
    c->priority[0]    = 0x80;
    c->priority_count = 1;
    c->timeout        = 0;
}

/* ================================================================== */
/* Parse helpers                                                       */
/* ================================================================== */

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

/* Parse a single decimal/hex byte.  Accepts "123", "0xAB", "0xab".
 * Returns TRUE on success. */
static BOOLEAN parse_byte(const char *s, UINT8 *out)
{
    if (!s || !*s) return FALSE;
    UINT32 v = 0;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s += 2;
        if (!*s) return FALSE;
        for (; *s; s++) {
            int d = hex_val(*s);
            if (d < 0) return FALSE;
            v = (v << 4) | (UINT32)d;
            if (v > 0xFF) return FALSE;
        }
    } else {
        for (; *s; s++) {
            if (*s < '0' || *s > '9') return FALSE;
            v = v * 10 + (UINT32)(*s - '0');
            if (v > 0xFF) return FALSE;
        }
    }
    *out = (UINT8)v;
    return TRUE;
}

/* Trim leading ASCII whitespace in-place and return the trimmed pointer. */
static char *ltrim(char *s)
{
    while (*s == ' ' || *s == '\t') s++;
    return s;
}

/* Trim trailing ASCII whitespace in-place (writes NUL). */
static void rtrim(char *s)
{
    UINTN n = 0;
    while (s[n]) n++;
    while (n > 0 && (s[n-1] == ' ' || s[n-1] == '\t')) s[--n] = '\0';
}

/* Split "a, b, c" into up to max tokens by splitting on commas and
 * trimming whitespace on each.  Modifies `s` in place (replaces
 * commas with NULs).  Returns the count of tokens produced. */
static UINTN split_csv(char *s, char *tokens[], UINTN max)
{
    UINTN n = 0;
    while (*s && n < max) {
        char *start = ltrim(s);
        char *p = start;
        while (*p && *p != ',') p++;
        BOOLEAN end = (*p == '\0');
        if (!end) *p = '\0';
        rtrim(start);
        if (*start)
            tokens[n++] = start;
        s = end ? p : p + 1;
    }
    return n;
}

/* ================================================================== */
/* Parser callback                                                     */
/* ================================================================== */

static EFI_STATUS cb(const char *section, const char *key,
                     const char *value, void *ctx)
{
    boot_cfg_t *c = (boot_cfg_t *)ctx;

    if (!ini_streq_ci(section, "boot")) {
        serial_printf("boot_cfg: ignoring section '%s'\n", section);
        return EFI_SUCCESS;
    }

    if (ini_streq_ci(key, "priority")) {
        /* Mutable copy — split_csv writes NULs.  The INI parser is
         * destructive but the value pointer is only valid for this
         * callback, so copy into a local before splitting. */
        static char scratch[128];
        UINTN i = 0;
        while (value[i] && i + 1 < sizeof(scratch)) { scratch[i] = value[i]; i++; }
        scratch[i] = '\0';

        char *tokens[BOOT_CFG_MAX_ENTRIES];
        UINTN n = split_csv(scratch, tokens, BOOT_CFG_MAX_ENTRIES);

        for (UINTN t = 0; t < n; t++) {
            UINT8 b;
            if (!parse_byte(tokens[t], &b)) {
                serial_printf("boot_cfg: priority[%d]: bad value '%s'\n",
                              (INT64)t, tokens[t]);
                return EFI_INVALID_PARAMETER;
            }
            c->priority[t] = b;
        }
        for (UINTN t = n; t < BOOT_CFG_MAX_ENTRIES; t++)
            c->priority[t] = BOOT_CFG_END;
        c->priority_count = (UINT8)n;
    } else if (ini_streq_ci(key, "timeout")) {
        if (!parse_byte(value, &c->timeout)) {
            serial_printf("boot_cfg: timeout: bad value '%s'\n", value);
            return EFI_INVALID_PARAMETER;
        }
    } else {
        serial_printf("boot_cfg: [boot]: unknown key '%s'\n", key);
    }

    return EFI_SUCCESS;
}

/* ================================================================== */
/* Load                                                                */
/* ================================================================== */

/* Generous buffer — BOOT.INI is tiny (<1 KB in practice) but give
 * room for future keys without recompile. */
#define BOOT_INI_MAX  2048

static char g_ini_buf[BOOT_INI_MAX];

/* Bare-metal /BOOT.INI read diagnostics — populated by load_path, displayed
 * on-screen by vc.c's boot dwell (serial is unreachable on real hardware). */
UINT64 g_bootcfg_rd_st   = 0;   /* meta_read_file status (0 = EFI_SUCCESS) */
UINT64 g_bootcfg_rd_n    = 0;   /* bytes read */
UINT64 g_bootcfg_rd_head = 0;   /* first 8 bytes ("; /BOOT." = 0x3B202F424F4F542E) */

static EFI_STATUS load_path(boot_cfg_t *c, const char *path)
{
    if (!c) return EFI_INVALID_PARAMETER;

    boot_cfg_set_defaults(c);

    UINTN n = 0;
    EFI_STATUS st = meta_read_file(path, g_ini_buf,
                                   sizeof(g_ini_buf) - 1, &n);

    /* Bare-metal diagnostic capture (read off-screen via boot_marker_hex in
     * the boot dwell): the appliance (kernel-mounted) meta read path differs from QEMU, and the
     * USB-MSC backend has had flaky reads.  Record exactly what came back. */
    g_bootcfg_rd_st = (UINT64)st;
    g_bootcfg_rd_n  = (UINT64)n;
    g_bootcfg_rd_head = 0;
    if (!EFI_ERROR(st))
        for (int i = 0; i < 8 && (UINTN)i < n; i++)
            g_bootcfg_rd_head = (g_bootcfg_rd_head << 8) | (UINT8)g_ini_buf[i];

    if (st == EFI_NOT_FOUND) {
        serial_printf("boot_cfg: %s not present — using defaults\n", path);
        return EFI_SUCCESS;
    }
    if (EFI_ERROR(st)) {
        serial_printf("boot_cfg: meta_read_file %s failed: %d\n",
                      path, (INT64)st);
        return st;
    }
    if (n >= sizeof(g_ini_buf)) {
        serial_printf("boot_cfg: %s exceeds buffer\n", path);
        return EFI_BUFFER_TOO_SMALL;
    }
    g_ini_buf[n] = '\0';

    return ini_parse(g_ini_buf, n, cb, c);
}

EFI_STATUS boot_cfg_load(boot_cfg_t *c)
{
    return load_path(c, "/BOOT.INI");
}

/* ================================================================== */
/* Singleton                                                           */
/* ================================================================== */

static boot_cfg_t  g_cfg;
static BOOLEAN     g_cfg_inited;

const boot_cfg_t *boot_cfg_get(void)
{
    return g_cfg_inited ? &g_cfg : NULL;
}

EFI_STATUS boot_cfg_set_live(const boot_cfg_t *src)
{
    if (!src || !g_cfg_inited) return EFI_INVALID_PARAMETER;
    /* Whole-struct sync — see setup_cfg_set_live comment.  RTC 컨벤션:
     * live g_cfg 즉시 반영, disk write 는 Save & Exit 의 boot_cfg_save 가
     * 담당. */
    UINT8 *dst = (UINT8 *)&g_cfg;
    const UINT8 *s = (const UINT8 *)src;
    for (UINTN i = 0; i < sizeof(g_cfg); i++) dst[i] = s[i];
    return EFI_SUCCESS;
}

/* Factory snapshot — /BOOT.DEFAULTS.INI 가 install 시점에 같은 내용으로
 * 한 번 기록됨.  Lazy load (Load Setup Defaults 액션에서 처음 요청).
 * 파일이 없으면 hardcoded baseline (boot_cfg_set_defaults) 으로 폴백 —
 * legacy install 이나 dev 빌드에서 안전. */
static boot_cfg_t  g_factory;
static BOOLEAN     g_factory_tried;
static BOOLEAN     g_factory_ok;

const boot_cfg_t *boot_cfg_factory_get(void)
{
    if (!g_factory_tried) {
        g_factory_tried = TRUE;
        g_factory_ok = (load_path(&g_factory, "/BOOT.DEFAULTS.INI") == EFI_SUCCESS);
    }
    return g_factory_ok ? &g_factory : NULL;
}

EFI_STATUS boot_cfg_init(void)
{
    EFI_STATUS st = boot_cfg_load(&g_cfg);
    if (EFI_ERROR(st)) return st;
    g_cfg_inited = TRUE;

    serial_print("[boot_cfg] priority = ");
    for (UINTN i = 0; i < g_cfg.priority_count; i++) {
        if (i) serial_print(", ");
        serial_print_hex(g_cfg.priority[i]);
    }
    serial_printf("  timeout=%d\n", (INT64)g_cfg.timeout);
    return EFI_SUCCESS;
}

/* ================================================================== */
/* Save                                                                */
/* ================================================================== */

static UINTN append_dec(char *dst, UINTN cap, UINTN n, UINT8 v)
{
    char tmp[4]; UINTN k = 0;
    if (v == 0) tmp[k++] = '0';
    else { UINT8 x = v; while (x) { tmp[k++] = (char)('0' + (x % 10)); x /= 10; } }
    while (k > 0 && n + 1 < cap) dst[n++] = tmp[--k];
    return n;
}

static UINTN append_hex(char *dst, UINTN cap, UINTN n, UINT8 v)
{
    static const char H[] = "0123456789ABCDEF";
    if (n + 4 + 1 < cap) {
        dst[n++] = '0';
        dst[n++] = 'x';
        dst[n++] = H[(v >> 4) & 0xF];
        dst[n++] = H[v & 0xF];
    }
    return n;
}

static UINTN append_str(char *dst, UINTN cap, UINTN n, const char *s)
{
    while (s && *s && n + 1 < cap) dst[n++] = *s++;
    return n;
}

EFI_STATUS boot_cfg_save(const boot_cfg_t *c)
{
    if (!c) return EFI_INVALID_PARAMETER;

    UINTN n = 0;
    UINTN cap = sizeof(g_ini_buf);
    n = append_str(g_ini_buf, cap, n,
                   "; /BOOT.INI \x2D written by OS Adapter Setup\n"
                   "[boot]\n"
                   "priority = ");
    UINT8 cnt = c->priority_count;
    if (cnt == 0) {
        /* baseline 1 entry */
        n = append_hex(g_ini_buf, cap, n, 0x80);
    } else {
        for (UINT8 i = 0; i < cnt && i < BOOT_CFG_MAX_ENTRIES; i++) {
            if (i) n = append_str(g_ini_buf, cap, n, ", ");
            n = append_hex(g_ini_buf, cap, n, c->priority[i]);
        }
    }
    n = append_str(g_ini_buf, cap, n, "\ntimeout  = ");
    n = append_dec(g_ini_buf, cap, n, c->timeout);
    n = append_str(g_ini_buf, cap, n, "\n");

    if (n + 1 >= cap) return EFI_BUFFER_TOO_SMALL;
    g_ini_buf[n] = 0;

    EFI_STATUS st = meta_write_file("/BOOT.INI", g_ini_buf, n);
    if (EFI_ERROR(st)) {
        serial_printf("boot_cfg: save failed: %d\n", (INT64)st);
        return st;
    }

    /* Same singleton-sync rationale as topology_save: keep g_cfg in
     * step with disk so the settings UI's pending workspace, which is
     * seeded from boot_cfg_get() on each Setup entry, doesn't show
     * stale pre-edit values after a Save & Exit (no-reboot) cycle. */
    if (c != &g_cfg) {
        UINT8 *dst = (UINT8 *)&g_cfg;
        const UINT8 *src = (const UINT8 *)c;
        for (UINTN i = 0; i < sizeof(g_cfg); i++) dst[i] = src[i];
    }
    g_cfg_inited = TRUE;

    return EFI_SUCCESS;
}
