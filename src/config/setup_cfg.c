/*
 * setup_cfg.c — /SETUP.INI loader.  See setup_cfg.h.
 */

#include <stddef.h>   /* offsetof */
#include <stdio.h>    /* snprintf — vcap_cfg_ini */
#include <string.h>   /* memset */
#include "setup_cfg.h"
#include "ini.h"
#include "driver/input_sink.h"   /* §in-sink — setup_input_sink */
#include "config/host_cfg.h"   /* the computer layer (§4.1) */
#include "config/pref_cfg.h"   /* the user layer — what (auto) hotkeys / video capture mean (§4.2) */
#include "fs/meta.h"
#include "render/compositor.h"
#include "guest/disk/topology.h"   /* §stor-ctl — setup_storage_pos_live (IDE · VirtIO positions) */
#include "render/postfx.h"
#include "guest/machine.h"   /* machine_lookup/machine_id_name — the name table */
#include "tools/serial.h"
#include "tools/crc32.h"   /* §post-pic */
#include "config/devcfg.h"   /* devspec_cpus — the cpu_model spellings */

/* ================================================================== */
/* Defaults                                                            */
/* ================================================================== */

static BOOLEAN prefix_ci(const char *s, const char *p)   /* §v5 — ASCII case-blind prefix */
{
    for (; *p; s++, p++) {
        char a = *s, b = *p;
        if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
        if (a != b) return FALSE;
    }
    return TRUE;
}
/* Copy `s` (NUL-terminated) into a fixed-size dst, always NUL-terminating
 * even on truncation.  Same semantics as topology.c::str_copy. */
static void str_set(char *dst, UINTN cap, const char *s)
{
    if (cap == 0) return;
    UINTN i = 0;
    while (s[i] && i + 1 < cap) { dst[i] = s[i]; i++; }
    dst[i] = 0;
}

/* devcfg_video_card() speaks video_card_t without seeing this header. */
_Static_assert(VIDEO_CARD_CIRRUS_GD5446 == 0 && VIDEO_CARD_S3_VIRGE_DX == 1 &&
               VIDEO_CARD_S3_TRIO64 == 2 && VIDEO_CARD_STD == 3 &&
               VIDEO_CARD_VOODOO3 == 4, "devcfg_video_card mapping");

void setup_cfg_set_defaults(setup_cfg_t *c)
{
    UINT8 *z = (UINT8 *)c;
    for (UINTN i = 0; i < sizeof(*c); i++) z[i] = 0;

    /* 90s high-end PC default; on the popup ladder [8/16/32/64/128/256/512/1024]. */
    c->ram_mb               = 128;

    /* All policies on by default — matches pre-config baseline behaviour. */
    c->usb_auto_mount       = TRUE;
    c->ide_channels         = 2;      /* §stor-ctl — SETUP_IDE_BOTH */
    c->virtio_blk_n         = 4;
    c->virtio_scsi_n        = 4;
    c->ivshmem_mb           = 16;     /* §v4 */
    c->ivshmem_vectors      = 1;
    strcpy(c->ivshmem_name, SETUP_IVSHMEM_NAME_DEFAULT);
    strcpy(c->ivshmem_server, SETUP_IVSHMEM_SERVER_DEFAULT);
    c->usb_auto_floppy      = TRUE;
    c->usb_auto_cd          = TRUE;
    /* ON — a late-90s PC always had these.  See setup_cfg.h. */
    c->serial_enabled       = TRUE;
    c->parallel_enabled     = TRUE;
    c->usb_printer          = TRUE;
    c->monitor_refresh      = 60;     /* §refresh — setup_cfg.h */
    c->mouse_rate           = SETUP_MOUSE_RATE_AUTO;   /* §mouse-auto — setup_cfg.h */
    c->pcspk_enabled        = TRUE;
    c->onboard_audio        = TRUE;
    str_set(c->onboard_mic_in,  sizeof c->onboard_mic_in,  "auto");
    str_set(c->onboard_line_in, sizeof c->onboard_line_in, "none");
    c->pcspk_backend        = 2;     /* (auto) — Audio Mixer unless pcspk_prefer_host finds a speaker */
    c->pcspk_prefer_host    = FALSE;
    c->usb_kbd_ps2          = TRUE;
    c->usb_mouse_ps2        = TRUE;
    for (UINT32 i = 0; i < SETUP_USB_PORTS; i++) c->usb_port[i] = SETUP_USB_DEVICE;      /* Host USB Device / (auto) (2026-12-27 user) */
    c->mouse_speed          = 0;
    c->pointer_speed        = 0;
    c->mouse_accel          = 0;
    c->exec_engine          = 0;     /* Auto */
    c->cpu_speed            = 0;     /* Auto */
    c->ff_rate              = 4;
    c->hv_apic              = 0;     /* Auto (= On) */
    for (UINT32 i = 0; i < HOTKEY_ACTION_COUNT; i++)
        c->hotkeys[i] = hotkey_auto();          /* §4.2 — the user's own (Manager ▶ Settings) */
    c->machine              = MACHINE_90S;   /* product machine — see setup_cfg.h */
    /* Slots at the machine's defaults (tools/devspec.py): std video · SB16 in sound1 ·
     * FluidSynth on MIDI out · NE2000 — the product machine as it always was. */
    devcfg_defaults(&c->devs, machine_id_name(c->machine));
    c->cpu_model            = 0;          /* this machine's own CPU identity */
    c->cpu_mhz              = 0;          /* the part's top bin */
    c->overscan_enabled     = FALSE;   /* see setup_cfg.h */
    str_set(c->post_logo, sizeof c->post_logo, POST_LOGO_AUTO);
    c->post_mark[0] = 0;               /* (none) — no mark of ours; the user may pick one (2026-12-20 user) */
    c->post_dwell_sec       = 1;
    for (UINT32 m = 0; m < GUEST_MONITORS; m++) {
        guest_monitor_cfg_t *g = &c->mon[m];
        /* (auto): Monitor-1 on the first connected host monitor, Monitor-2 on the next one (12-31 user: with (none), a second
         * video card was found by the guest and its picture was nowhere). */
        str_set(g->host, sizeof g->host, "");
        g->stretch_mode = STRETCH_MODE_FIT;   /* §fit-default (2026-12-20 user) — 1024x768 at a whole scale left most of a 1920x1080 screen black */
        g->scale_cap    = SCALE_CAP_AUTO;
        g->aa_enabled   = TRUE;
        g->crt_enabled  = FALSE;
        g->crt_scanline = CRT_STRENGTH_MEDIUM;
        g->crt_mask     = CRT_STRENGTH_MEDIUM;
    }
    c->video_monitor        = 0;
    memset(&c->vcap, VCAP_AUTO, sizeof c->vcap);   /* §4.2 — the user's own (Manager ▶ Settings) */
    c->vcap.source          = VCAP_SRC_AUTO;       /* … but Source Monitor is the machine's */

    /* Debug output — current behaviour: both ports on, output mirrored
     * to COM1 hardware and the Host Log viewer ring. */
    c->dbgport_e9_enabled   = TRUE;
    c->macro_enabled        = TRUE;
    c->dbgport_402_enabled  = TRUE;
    c->debug_output         = DEBUG_OUTPUT_BOTH;
    c->unittester_enabled   = FALSE;   /* opt-in — see setup_cfg.h */

    /* R4 System Configurations — host passthrough where a host source
     * exists, honest "None" everywhere else.  See docs/platform/DESIGN-PRE-VM-SETUP.md
     * R4 §해소된 결정. */
    str_set(c->sysconfig.cpu_type,        SYSCONFIG_VAL_LEN, "auto");
    str_set(c->sysconfig.cpu_clock_mhz,   SYSCONFIG_VAL_LEN, "auto");
    str_set(c->sysconfig.cache_memory,    SYSCONFIG_VAL_LEN, "auto");
    str_set(c->sysconfig.edo_dram_rows,   SYSCONFIG_VAL_LEN, "auto");
    /* Ports come from the emulated COM/LPT (sysconfig.c) — "None" was the
     * default only while the chassis had no serial/parallel device. */
    str_set(c->sysconfig.serial_ports,    SYSCONFIG_VAL_LEN, "auto");
    str_set(c->sysconfig.parallel_ports,  SYSCONFIG_VAL_LEN, "auto");
}

/* ================================================================== */
/* Parse helper                                                        */
/* ================================================================== */

/* Allowed Extended Memory sizes = the machines' lists in tools/devspec.py.
 * Off-list values in /SETUP.INI are rejected as parse errors so a
 * hand-edited file can't slip a too-small or unrepresentable size past
 * SeaBIOS / our DRB calc.  Setup itself only offers list values. */
BOOLEAN setup_cfg_ram_mb_is_valid(UINT32 mb)
{
    return devcfg_ram_valid_any(mb);
}

static BOOLEAN parse_u32(const char *v, UINT32 *out)
{
    if (!v || !*v) return FALSE;
    UINT32 acc = 0;
    for (const char *p = v; *p; p++) {
        if (*p < '0' || *p > '9') return FALSE;
        UINT32 d = (UINT32)(*p - '0');
        if (acc > (0xFFFFFFFFu - d) / 10u) return FALSE;     /* overflow */
        acc = acc * 10u + d;
    }
    *out = acc;
    return TRUE;
}

/* §mouse-host — pointer_speed in quarters (-4 .. 4) ↔ the libinput speed it stands for. */
static const char *const k_pointer_speed_names[9] = { "-1.0", "-0.75", "-0.5", "-0.25", "0", "+0.25", "+0.5", "+0.75", "+1.0" };
const char *setup_pointer_speed_name(INT32 q)
{
    return k_pointer_speed_names[(q < -4 ? -4 : q > 4 ? 4 : q) + 4];
}
INT32 setup_pointer_speed_parse(const char *v)
{
    if (ini_streq_ci(v, "auto")) return 0;
    for (INT32 i = 0; i < 9; i++) {
        const char *nm = k_pointer_speed_names[i];
        if (ini_streq_ci(v, nm) || (nm[0] == '+' && ini_streq_ci(v, nm + 1))) return i - 4;
    }
    return -99;
}

static BOOLEAN parse_bool(const char *v, BOOLEAN *out)
{
    if (ini_streq_ci(v, "on")  || ini_streq_ci(v, "true")  ||
        ini_streq_ci(v, "yes") || ini_streq_ci(v, "1")     ||
        ini_streq_ci(v, "enabled")) {
        *out = TRUE;
        return TRUE;
    }
    if (ini_streq_ci(v, "off")  || ini_streq_ci(v, "false") ||
        ini_streq_ci(v, "no")   || ini_streq_ci(v, "0")     ||
        ini_streq_ci(v, "disabled")) {
        *out = FALSE;
        return TRUE;
    }
    return FALSE;
}

static BOOLEAN parse_stretch_mode(const char *v, stretch_mode_t *out)
{
    if (ini_streq_ci(v, "integer")) { *out = STRETCH_MODE_INTEGER; return TRUE; }
    if (ini_streq_ci(v, "stretch")) { *out = STRETCH_MODE_STRETCH; return TRUE; }
    if (ini_streq_ci(v, "fit"))     { *out = STRETCH_MODE_FIT;     return TRUE; }
    /* Legacy alias: 1to1 was visually identical to Integer + cap=1X in
     * normal-sized cases.  Map to Integer; user's saved scale_cap stays
     * (default = Auto, so behavior may shift to "max integer scale" — a
     * one-time visible change for users who explicitly chose 1to1). */
    if (ini_streq_ci(v, "1to1"))    { *out = STRETCH_MODE_INTEGER; return TRUE; }
    return FALSE;
}

static const char *stretch_mode_str(stretch_mode_t m)
{
    switch (m) {
    case STRETCH_MODE_STRETCH: return "stretch";
    case STRETCH_MODE_FIT:     return "fit";
    case STRETCH_MODE_INTEGER:
    default:                   return "integer";
    }
}

static BOOLEAN parse_scale_cap(const char *v, scale_cap_t *out)
{
    if (ini_streq_ci(v, "auto")) { *out = SCALE_CAP_AUTO; return TRUE; }
    if (ini_streq_ci(v, "1x"))   { *out = SCALE_CAP_1X;   return TRUE; }
    if (ini_streq_ci(v, "2x"))   { *out = SCALE_CAP_2X;   return TRUE; }
    if (ini_streq_ci(v, "3x"))   { *out = SCALE_CAP_3X;   return TRUE; }
    if (ini_streq_ci(v, "4x"))   { *out = SCALE_CAP_4X;   return TRUE; }
    return FALSE;
}

static const char *scale_cap_str(scale_cap_t c)
{
    switch (c) {
    case SCALE_CAP_1X: return "1x";
    case SCALE_CAP_2X: return "2x";
    case SCALE_CAP_3X: return "3x";
    case SCALE_CAP_4X: return "4x";
    case SCALE_CAP_AUTO:
    default:           return "auto";
    }
}

static BOOLEAN parse_crt_strength(const char *v, crt_strength_t *out)
{
    if (ini_streq_ci(v, "off"))    { *out = CRT_STRENGTH_OFF;    return TRUE; }
    if (ini_streq_ci(v, "light"))  { *out = CRT_STRENGTH_LIGHT;  return TRUE; }
    if (ini_streq_ci(v, "medium")) { *out = CRT_STRENGTH_MEDIUM; return TRUE; }
    if (ini_streq_ci(v, "strong")) { *out = CRT_STRENGTH_STRONG; return TRUE; }
    return FALSE;
}

static const char *crt_strength_str(crt_strength_t s)
{
    switch (s) {
    case CRT_STRENGTH_LIGHT:  return "light";
    case CRT_STRENGTH_MEDIUM: return "medium";
    case CRT_STRENGTH_STRONG: return "strong";
    case CRT_STRENGTH_OFF:
    default:                  return "off";
    }
}

static BOOLEAN parse_debug_output(const char *v, debug_output_t *out)
{
    if (ini_streq_ci(v, "both")) { *out = DEBUG_OUTPUT_BOTH; return TRUE; }
    if (ini_streq_ci(v, "log"))  { *out = DEBUG_OUTPUT_LOG;  return TRUE; }
    if (ini_streq_ci(v, "com1")) { *out = DEBUG_OUTPUT_COM1; return TRUE; }
    return FALSE;
}

static const char *debug_output_str(debug_output_t v)
{
    switch (v) {
    case DEBUG_OUTPUT_LOG:  return "log";
    case DEBUG_OUTPUT_COM1: return "com1";
    case DEBUG_OUTPUT_BOTH:
    default:                return "both";
    }
}

/* §vidcap [video_capture] — key · its choices in INI form (index = the field's value). */
static const struct { const char *key; const char *const *vals; UINT8 n; size_t off; } VCAP_KEYS[] = {
#define VK(k, f, ...) { k, (const char *const[]){ __VA_ARGS__ }, sizeof((const char *const[]){ __VA_ARGS__ }) / sizeof(char *), offsetof(vcap_cfg_t, f) }
    VK("frame_size",     frame_size, "fixed", "follow_new_file", "follow_one_file"),
    VK("canvas",         canvas,     "1440x1080", "960x720", "1920x1440", "2880x2160"),
    VK("aspect",         aspect,     "4:3", "square"),
    VK("scaling",        scaling,    "sharp", "nearest", "bilinear"),
    VK("frame_rate",     frame_rate, "guest", "60", "30"),
    VK("quality",        quality,    "high", "standard", "lossless"),
    VK("source_monitor", source,     "auto", "1", "2"),
    VK("file_format",    file_format, "mkv", "mp4"),
    VK("display_effects", effects,   "off", "same_as_display"),
#undef VK
};

#define VO(f) (UINT8)offsetof(vcap_cfg_t, f)
const vcap_row_t vcap_rows[10] = {
    { "Frame Size",     VCAP_HELP_FRAME,   VO(frame_size), 3, { "Fixed Canvas", "Follow, New Files", "Follow, One File" },
                           { VCAP_FRAME_FIXED, VCAP_FRAME_FOLLOW_NEW, VCAP_FRAME_FOLLOW_ONE } },
    { "Canvas Size",    VCAP_HELP_CANVAS,  VO(canvas), 4, { "960x720", "1440x1080", "1920x1440", "2880x2160" },
                           { VCAP_CANVAS_960, VCAP_CANVAS_1440, VCAP_CANVAS_1920, VCAP_CANVAS_2880 } },
    { "Aspect",         VCAP_HELP_ASPECT,  VO(aspect), 2, { "4:3 (CRT)", "Square Pixels" }, { VCAP_ASPECT_43, VCAP_ASPECT_SQUARE } },
    { "Scaling",        VCAP_HELP_SCALING, VO(scaling), 3, { "Sharp", "Nearest", "Bilinear" },
                           { VCAP_SCALE_SHARP, VCAP_SCALE_NEAREST, VCAP_SCALE_BILINEAR } },
    { "Frame Rate",     VCAP_HELP_RATE,    VO(frame_rate), 3, { "Guest Refresh", "60", "30" }, { VCAP_RATE_GUEST, VCAP_RATE_60, VCAP_RATE_30 } },
    { "Video Quality",  VCAP_HELP_QUALITY, VO(quality), 3, { "Lossless", "High", "Standard" }, { VCAP_Q_LOSSLESS, VCAP_Q_HIGH, VCAP_Q_STANDARD } },
    { "Source Monitor", VCAP_HELP_SOURCE,  VO(source), 3, { "(auto)", "Monitor-1", "Monitor-2" }, { VCAP_SRC_AUTO, VCAP_SRC_MON1, VCAP_SRC_MON2 } },
    { "Show REC Indicator", VCAP_HELP_REC, VO(rec_indicator), 2, { "On", "Off" }, { 1, 0 } },
    { "File Format",    VCAP_HELP_FORMAT,  VO(file_format), 2, { "MKV (H.264 + FLAC)", "MP4 (H.264 + AAC)" }, { VCAP_FMT_MKV, VCAP_FMT_MP4 } },
    { "Display Effects", VCAP_HELP_EFFECTS, VO(effects), 2, { "Off", "Same as Display" }, { VCAP_FX_OFF, VCAP_FX_SAME } },
};
#undef VO

void vcap_cfg_defaults(vcap_cfg_t *v)
{
    *v = (vcap_cfg_t){ 0 };               /* index 0 of each list = the default */
    v->rec_indicator = TRUE;
}

BOOLEAN vcap_cfg_parse(const char *key, const char *val, vcap_cfg_t *v, BOOLEAN allow_auto)
{
    BOOLEAN aut = allow_auto && (ini_streq_ci(val, "auto") || ini_streq_ci(val, "(auto)"));
    if (ini_streq_ci(key, "rec_indicator")) {
        if (aut) { v->rec_indicator = VCAP_AUTO; return TRUE; }
        return parse_bool(val, &v->rec_indicator);
    }
    for (UINTN i = 0; i < sizeof VCAP_KEYS / sizeof VCAP_KEYS[0]; i++) {
        if (!ini_streq_ci(key, VCAP_KEYS[i].key)) continue;
        UINT8 *f = &((UINT8 *)v)[VCAP_KEYS[i].off];
        /* source_monitor's own "auto" is a value (Source Monitor = (auto)), never the layer's */
        if (aut && VCAP_KEYS[i].off != offsetof(vcap_cfg_t, source)) { *f = VCAP_AUTO; return TRUE; }
        for (UINT8 k = 0; k < VCAP_KEYS[i].n; k++)
            if (ini_streq_ci(val, VCAP_KEYS[i].vals[k])) { *f = k; return TRUE; }
        return FALSE;
    }
    return FALSE;
}

UINTN vcap_cfg_ini(const vcap_cfg_t *v, BOOLEAN with_source, char *out, UINTN cap)
{
    UINTN n = 0;
    for (UINTN i = 0; i <= sizeof VCAP_KEYS / sizeof VCAP_KEYS[0]; i++) {
        BOOLEAN last = i == sizeof VCAP_KEYS / sizeof VCAP_KEYS[0];
        if (!last && !with_source && VCAP_KEYS[i].off == offsetof(vcap_cfg_t, source)) continue;
        UINT8 f = last ? (UINT8)v->rec_indicator : ((const UINT8 *)v)[VCAP_KEYS[i].off];
        const char *k = last ? "rec_indicator" : VCAP_KEYS[i].key;
        const char *val = f == VCAP_AUTO ? "auto"
                        : last ? (f ? "on" : "off")
                        : VCAP_KEYS[i].vals[f < VCAP_KEYS[i].n ? f : 0];
        int w = snprintf(out + n, n < cap ? cap - n : 0, "%s = %s\n", k, val);
        if (w > 0) n += (UINTN)w;
    }
    if (n >= cap && cap) { n = cap - 1; out[n] = 0; }
    return n;
}

/* ================================================================== */
/* Parser callback                                                     */
/* ================================================================== */

/* §4.2 — a file written before the user layer has every hotkey / video-capture key as
 * a value (no `layered` line): a value that is the code's own default was never the
 * machine's choice, so it becomes (auto); one the user changed stays the machine's. */
static BOOLEAN g_logo_said;      /* §post-pic — the file had post_logo_image */
static BOOLEAN g_hk_layered, g_vc_layered;

static void migrate_to_layers(setup_cfg_t *c)
{
    UINTN nh = 0, nv = 0;
    if (!g_hk_layered)
        for (UINT32 i = 0; i < HOTKEY_ACTION_COUNT; i++) {
            hotkey_binding_t d = hotkey_default_binding((hotkey_action_t)i);
            if (!hotkey_is_auto(&c->hotkeys[i]) && hotkey_same(&c->hotkeys[i], &d)) { c->hotkeys[i] = hotkey_auto(); nh++; }
        }
    if (!g_vc_layered) {
        vcap_cfg_t d;
        vcap_cfg_defaults(&d);
        UINT8 *f = (UINT8 *)&c->vcap;
        const UINT8 *df = (const UINT8 *)&d;
        for (UINTN i = 0; i < sizeof d; i++) {
            if (i == offsetof(vcap_cfg_t, source)) continue;
            if (f[i] != VCAP_AUTO && f[i] == df[i]) { f[i] = VCAP_AUTO; nv++; }
        }
    }
    if (nh || nv) serial_printf("setup_cfg: §4.2 older file — %u hotkeys, %u video-capture values at the default -> (auto)\n",
                                (unsigned)nh, (unsigned)nv);
}

hotkey_binding_t setup_cfg_hotkey(const setup_cfg_t *c, hotkey_action_t a)
{
    hotkey_binding_t none = { 0, 0 };
    if (!c || a >= HOTKEY_ACTION_COUNT) return none;
    const hotkey_binding_t sw = pref_cfg_get()->hotkeys[HOTKEY_ACTION_SWITCHER];
    if (hotkey_app_wide(a)) return sw.key ? sw : hotkey_default_binding(a);
    hotkey_binding_t b = !hotkey_is_auto(&c->hotkeys[a]) ? c->hotkeys[a] : setup_cfg_hotkey_inherited(c, a);
    if (b.key && hotkey_same(&b, &sw) && hotkey_available(HOTKEY_ACTION_SWITCHER))      /* taken: a machine's own pick from before */
        b = a == HOTKEY_ACTION_OPEN_MENU ? pref_cfg_get()->hotkeys[a] : none;
    if (a == HOTKEY_ACTION_OPEN_MENU && !b.key) return hotkey_default_binding(a);   /* §11.14 — never none (an old file) */
    return b;
}

hotkey_binding_t setup_cfg_hotkey_inherited(const setup_cfg_t *c, hotkey_action_t a)
{
    hotkey_binding_t none = { 0, 0 };
    if (!c || a >= HOTKEY_ACTION_COUNT) return none;
    hotkey_binding_t b = pref_cfg_get()->hotkeys[a];
    if (!b.key) return none;
    for (UINT32 j = 0; j < HOTKEY_ACTION_COUNT; j++)       /* the machine gave this chord to another action */
        if (j != a && !hotkey_is_auto(&c->hotkeys[j]) && c->hotkeys[j].key == b.key && c->hotkeys[j].mods == b.mods)
            return none;
    return b;
}

void setup_cfg_vcap(const setup_cfg_t *c, vcap_cfg_t *out)
{
    const vcap_cfg_t *u = &pref_cfg_get()->vcap;
    *out = c->vcap;
    UINT8 *f = (UINT8 *)out;
    const UINT8 *uf = (const UINT8 *)u;
    for (UINTN i = 0; i < sizeof *out; i++)
        if (f[i] == VCAP_AUTO && i != offsetof(vcap_cfg_t, source)) f[i] = uf[i];
}

static UINT8 g_no_usb_role;      /* the file being read says usb_keyboard_usb (1) / usb_mouse_usb (2) = off */

/* [ports] usb_port<N> / usb_port<N>_device (N = 1 … SETUP_USB_PORTS) → N-1, else -1. */
static int usb_port_key(const char *key)
{
    char head[9];
    int k = 0;
    for (; k < 8 && key[k]; k++) head[k] = key[k];
    head[k] = 0;
    if (k < 8 || !ini_streq_ci(head, "usb_port")) return -1;
    if (key[8] < '1' || key[8] >= '1' + SETUP_USB_PORTS) return -1;
    if (key[9] && !ini_streq_ci(key + 9, "_device")) return -1;
    return key[8] - '1';
}

static EFI_STATUS cb(const char *section, const char *key,
                     const char *value, void *ctx)
{
    setup_cfg_t *c = (setup_cfg_t *)ctx;

    if (ini_streq_ci(section, "system")) {
        if (ini_streq_ci(key, "ram_mb")) {
            UINT32 mb;
            if (!parse_u32(value, &mb) || !setup_cfg_ram_mb_is_valid(mb)) {
                serial_printf("setup_cfg: system.ram_mb: bad value '%s'\n", value);
                return EFI_INVALID_PARAMETER;
            }
            c->ram_mb = mb;
        } else if (ini_streq_ci(key, "machine")) {
            UINT8 id;
            if (!machine_lookup(value, &id)) {
                serial_printf("setup_cfg: system.machine: bad '%s' "
                              "(90s|p65up5)\n", value);
                return EFI_INVALID_PARAMETER;
            }
            c->machine = id;
        } else if (ini_streq_ci(key, "bios")) {
            /* Legacy spelling of the same choice, kept so the ini corpus that
             * predates the machine model still loads.  It never was a firmware
             * knob — `real` also stood the CMOS seeder down — so it maps to a
             * machine rather than to a ROM.  Setup writes `machine`. */
            if      (ini_streq_ci(value, "seabios") ||
                     ini_streq_ci(value, "open"))   c->machine = MACHINE_90S;
            else if (ini_streq_ci(value, "real") ||
                     ini_streq_ci(value, "rom"))    c->machine = MACHINE_P65UP5;
            else {
                serial_printf("setup_cfg: system.bios: bad '%s' (seabios|real)\n",
                              value);
                return EFI_INVALID_PARAMETER;
            }
        } else if (ini_streq_ci(key, "cpu_model")) {
            /* Named after the PART, not after an axis ("86box"): the ini
             * describes the machine and each axis translates it, which is the
             * whole shape of the four-oracle setup.  Absent = pentium2 on both
             * axes (tools/86run.sh maps it the same way). */
            /* The spellings are tools/devspec.py CPUS (model = index); two old aliases. */
            UINTN k;
            for (k = 0; k < DEVSPEC_CPU_COUNT; k++)
                if (ini_streq_ci(value, devspec_cpus[k].name)) break;
            if      (k < DEVSPEC_CPU_COUNT)             c->cpu_model = (UINT8)k;
            else if (ini_streq_ci(value, "default"))    c->cpu_model = 0;
            else if (ini_streq_ci(value, "ppro"))       c->cpu_model = 1;
            else {
                serial_printf("setup_cfg: system.cpu_model: bad '%s' "
                              "(see tools/devspec.py CPUS)\n", value);
                return EFI_INVALID_PARAMETER;
            }
        } else if (ini_streq_ci(key, "cpu_mhz")) {
            /* Whether the part shipped at that speed is cpu_clock_select's call —
             * it needs cpu_model, which may come later in the section. */
            UINT32 mhz;
            if (!parse_u32(value, &mhz) || mhz > 0xFFFFu) {
                serial_printf("setup_cfg: system.cpu_mhz: bad value '%s'\n", value);
                return EFI_INVALID_PARAMETER;
            }
            c->cpu_mhz = (UINT16)mhz;
        } else {
            serial_printf("setup_cfg: [system]: unknown key '%s'\n", key);
        }
        return EFI_SUCCESS;
    }

    if (ini_streq_ci(section, "storage")) {
        if (ini_streq_ci(key, "snapshot_dir")) { str_set(c->snapshot_dir, sizeof c->snapshot_dir, value); return EFI_SUCCESS; }
        if (ini_streq_ci(key, "capture_dir"))  { str_set(c->capture_dir,  sizeof c->capture_dir,  value); return EFI_SUCCESS; }
        if (ini_streq_ci(key, "cd_model")) {
            if      (ini_streq_ci(value, "cd"))     c->cd_model_old = CD_TYPE_CD;
            else if (ini_streq_ci(value, "dvd"))    c->cd_model_old = CD_TYPE_DVD;
            else if (ini_streq_ci(value, "writer")) c->cd_model_old = CD_TYPE_WRITER;
            else {
                serial_printf("setup_cfg: storage.cd_model: bad '%s'\n", value);
                return EFI_INVALID_PARAMETER;
            }
            return EFI_SUCCESS;
        }
        BOOLEAN v;
        if (!parse_bool(value, &v)) {
            serial_printf("setup_cfg: storage.%s: bad bool '%s'\n", key, value);
            return EFI_INVALID_PARAMETER;
        }
        if      (ini_streq_ci(key, "usb_auto_mount"))  c->usb_auto_mount  = v;
        else if (ini_streq_ci(key, "usb_auto_floppy")) c->usb_auto_floppy = v;
        else if (ini_streq_ci(key, "usb_auto_cd"))     c->usb_auto_cd     = v;
        else serial_printf("setup_cfg: [storage]: unknown key '%s'\n", key);
        return EFI_SUCCESS;
    }

    if (ini_streq_ci(section, "ports")) {
        if (ini_streq_ci(key, "mouse_rate")) {
            UINT32 r = 0;
            if (ini_streq_ci(value, "auto"))       r = SETUP_MOUSE_RATE_AUTO;
            else if (ini_streq_ci(value, "guest")) r = SETUP_MOUSE_RATE_GUEST;
            else if (!parse_u32(value, &r) ||
                     (r != 10 && r != 20 && r != 40 && r != 60 && r != 80 && r != 100 && r != 200)) {
                serial_printf("setup_cfg: ports.mouse_rate: bad value '%s' (auto|guest|10|20|40|60|80|100|200)\n", value);
                return EFI_INVALID_PARAMETER;
            }
            c->mouse_rate = (UINT16)r;
            return EFI_SUCCESS;
        }
        /* §usb-hid · §in-sink — usb_port<N> / usb_port<N>_device, N = 1 … SETUP_USB_PORTS (P3b) */
        int p = usb_port_key(key);
        if (p >= 0) {
            if (key[9]) {
                str_set(c->usb_port_dev[p], sizeof c->usb_port_dev[0], value);
                return EFI_SUCCESS;
            }
            UINT8 d;
            if      (ini_streq_ci(value, "none"))     d = SETUP_USB_NONE;
            else if (ini_streq_ci(value, "keyboard")) d = SETUP_USB_KEYBOARD;
            else if (ini_streq_ci(value, "mouse"))    d = SETUP_USB_MOUSE;
            else if (ini_streq_ci(value, "storage"))  d = SETUP_USB_STORAGE;
            else if (ini_streq_ci(value, "device") || ini_streq_ci(value, "storage_auto")) d = SETUP_USB_DEVICE;    /* storage_auto: before 2026-12-27 */
            else {
                serial_printf("setup_cfg: ports.%s: bad value '%s' (none|keyboard|mouse|storage|device)\n", key, value);
                return EFI_INVALID_PARAMETER;
            }
            c->usb_port[p] = d;
            return EFI_SUCCESS;
        }
        if (ini_streq_ci(key, "onboard_ide")) {           /* §stor-ctl */
            if      (ini_streq_ci(value, "both"))    c->ide_channels = SETUP_IDE_BOTH;
            else if (ini_streq_ci(value, "primary")) c->ide_channels = SETUP_IDE_PRIMARY;
            else if (ini_streq_ci(value, "off"))     c->ide_channels = SETUP_IDE_OFF;
            else {
                serial_printf("setup_cfg: ports.onboard_ide: bad value '%s' (both|primary|off)\n", value);
                return EFI_INVALID_PARAMETER;
            }
            return EFI_SUCCESS;
        }
        if (prefix_ci(key, "vhost_user") && key[10] >= '1' && key[10] < '1' + SETUP_VHOST_USER_N) {   /* §v5 — vhost_userN · _socket · _tag */
            int i = key[10] - '1';
            const char *rest = key + 11;
            char *dst; UINTN cap;
            if      (!*rest)                          { dst = c->vhost_user[i];        cap = sizeof c->vhost_user[i]; }
            else if (ini_streq_ci(rest, "_socket"))   { dst = c->vhost_user_socket[i]; cap = sizeof c->vhost_user_socket[i]; }
            else if (ini_streq_ci(rest, "_tag"))      { dst = c->vhost_user_tag[i];    cap = sizeof c->vhost_user_tag[i]; }
            else { serial_printf("setup_cfg: ports.%s: unknown key\n", key); return EFI_INVALID_PARAMETER; }
            if (strlen(value) >= cap) { serial_printf("setup_cfg: ports.%s: too long\n", key); return EFI_INVALID_PARAMETER; }
            strcpy(dst, value);
            if (!*rest && ini_streq_ci(value, "off")) dst[0] = 0;
            return EFI_SUCCESS;
        }
        if (ini_streq_ci(key, "ivshmem")) {                /* §v4 — Machine ▶ Board & BIOS ▶ IVSHMEM */
            if      (ini_streq_ci(value, "off")) c->ivshmem = FALSE;
            else if (ini_streq_ci(value, "on"))  c->ivshmem = TRUE;
            else {
                serial_printf("setup_cfg: ports.ivshmem: bad value '%s' (on|off)\n", value);
                return EFI_INVALID_PARAMETER;
            }
            return EFI_SUCCESS;
        }
        if (ini_streq_ci(key, "ivshmem_mode")) {           /* §v4 — Devices ▶ Host Connection ▶ Mode */
            if      (ini_streq_ci(value, "plain"))    c->ivshmem_mode = SETUP_IVSHMEM_PLAIN;
            else if (ini_streq_ci(value, "doorbell")) c->ivshmem_mode = SETUP_IVSHMEM_DOORBELL;
            else {
                serial_printf("setup_cfg: ports.ivshmem_mode: bad value '%s' (plain|doorbell)\n", value);
                return EFI_INVALID_PARAMETER;
            }
            return EFI_SUCCESS;
        }
        if (ini_streq_ci(key, "ivshmem_size") || ini_streq_ci(key, "ivshmem_vectors")) {
            UINT32 v = 0; const char *q = value;
            while (*q >= '0' && *q <= '9' && v < 100000) v = v * 10 + (UINT32)(*q++ - '0');
            BOOLEAN sz = ini_streq_ci(key, "ivshmem_size");
            if (*q || (sz ? (v < 1 || v > 1024 || (v & (v - 1))) : (v < 1 || v > 64))) {
                serial_printf("setup_cfg: ports.%s: bad value '%s' (%s)\n", key, value, sz ? "MB, a power of two 1-1024" : "1-64");
                return EFI_INVALID_PARAMETER;
            }
            if (sz) c->ivshmem_mb = (UINT16)v; else c->ivshmem_vectors = (UINT8)v;
            return EFI_SUCCESS;
        }
        if (ini_streq_ci(key, "ivshmem_name") || ini_streq_ci(key, "ivshmem_server")) {
            BOOLEAN nm = ini_streq_ci(key, "ivshmem_name");
            char *dst = nm ? c->ivshmem_name : c->ivshmem_server;
            UINTN cap = nm ? sizeof c->ivshmem_name : sizeof c->ivshmem_server, k = 0;
            while (value[k] && k + 1 < cap) { dst[k] = value[k]; k++; }
            dst[k] = 0;
            return EFI_SUCCESS;
        }
        if (ini_streq_ci(key, "virtio_blk") || ini_streq_ci(key, "virtio_scsi")) {   /* §stor-ctl */
            if (!(value[0] >= '0' && value[0] <= '4' && !value[1])) {
                serial_printf("setup_cfg: ports.%s: bad count '%s' (0-4)\n", key, value);
                return EFI_INVALID_PARAMETER;
            }
            if (ini_streq_ci(key, "virtio_blk")) c->virtio_blk_n = (UINT8)(value[0] - '0');
            else                                 c->virtio_scsi_n = (UINT8)(value[0] - '0');
            return EFI_SUCCESS;
        }
        BOOLEAN v;
        if (!parse_bool(value, &v)) {
            serial_printf("setup_cfg: ports.%s: bad bool '%s'\n", key, value);
            return EFI_INVALID_PARAMETER;
        }
        if      (ini_streq_ci(key, "serial_enabled"))   c->serial_enabled   = v;
        else if (ini_streq_ci(key, "parallel_enabled")) c->parallel_enabled = v;
        else if (ini_streq_ci(key, "usb_printer"))      c->usb_printer      = v;
        else if (ini_streq_ci(key, "usb_controller"))   c->usb_controller   = v;
        else if (ini_streq_ci(key, "usb2_card"))        c->usb2_card        = v;
        else if (ini_streq_ci(key, "virtio_rng"))       c->virtio_rng       = v;
        else if (ini_streq_ci(key, "virtio"))           c->virtio           = v;
        else serial_printf("setup_cfg: [ports]: unknown key '%s'\n", key);
        return EFI_SUCCESS;
    }

    if (ini_streq_ci(section, "execution")) {
        static const char *const eng[] = { "auto", "jit", "hv", "hybrid" }, *const spd[] = { "auto", "realtime", "max", "1/2", "1/4", "1/8", "1/16", "1/32", "1/64" };
        const char *const *tab = ini_streq_ci(key, "engine") ? eng : ini_streq_ci(key, "cpu_speed") ? spd : NULL;
        if (tab) {
            for (UINT8 i = 0; i < (tab == eng ? 4 : CPU_SPEED_LAST + 1); i++)
                if (ini_streq_ci(value, tab[i])) {
                    if (tab == eng) c->exec_engine = i; else c->cpu_speed = i;
                    return EFI_SUCCESS;
                }
            serial_printf("setup_cfg: execution.%s: bad '%s'\n", key, value);
            return EFI_INVALID_PARAMETER;
        }
        if (ini_streq_ci(key, "hv_apic")) {
            if      (ini_streq_ci(value, "auto")) c->hv_apic = 0;
            else if (ini_streq_ci(value, "on"))   c->hv_apic = 1;
            else if (ini_streq_ci(value, "off"))  c->hv_apic = 2;
            else {
                serial_printf("setup_cfg: execution.hv_apic: bad '%s' (auto | on | off)\n", value);
                return EFI_INVALID_PARAMETER;
            }
            return EFI_SUCCESS;
        }
        if (ini_streq_ci(key, "ff_rate")) {
            if      (ini_streq_ci(value, "2")) c->ff_rate = 2;
            else if (ini_streq_ci(value, "4")) c->ff_rate = 4;
            else if (ini_streq_ci(value, "8")) c->ff_rate = 8;
            else {
                serial_printf("setup_cfg: execution.ff_rate: bad '%s' (2 | 4 | 8)\n", value);
                return EFI_INVALID_PARAMETER;
            }
            return EFI_SUCCESS;
        }
        serial_printf("setup_cfg: [execution]: unknown key '%s'\n", key);
        return EFI_SUCCESS;
    }

    if (ini_streq_ci(section, "roms")) {
        if (ini_streq_ci(key, "system_bios")) { str_set(c->sysrom_ref, sizeof c->sysrom_ref, value); return EFI_SUCCESS; }
        for (UINT8 d = 1; d < DEV_COUNT; d++)
            if (ini_streq_ci(key, devspec_devs[d].name)) { setup_cfg_rom_set(c, d, value); return EFI_SUCCESS; }
        serial_printf("setup_cfg: [roms]: unknown device '%s'\n", key);
        return EFI_SUCCESS;
    }

    if (ini_streq_ci(section, "input")) {
        if      (ini_streq_ci(key, "keyboard")) str_set(c->ps2_kbd_dev,   sizeof c->ps2_kbd_dev,   value);
        else if (ini_streq_ci(key, "mouse"))    str_set(c->ps2_mouse_dev, sizeof c->ps2_mouse_dev, value);
        else if (ini_streq_ci(key, "mouse_speed")) {
            if      (ini_streq_ci(value, "auto"))    c->mouse_speed = 0;
            else if (ini_streq_ci(value, "quarter")) c->mouse_speed = 1;
            else if (ini_streq_ci(value, "same"))    c->mouse_speed = 2;
            else if (ini_streq_ci(value, "period"))  c->mouse_speed = 3;
            else if (ini_streq_ci(value, "half"))    c->mouse_speed = 4;
            else if (ini_streq_ci(value, "host"))    c->mouse_speed = 0;   /* = auto (§mouse-host) */
            else serial_printf("setup_cfg: input.mouse_speed: bad '%s'\n", value);
        } else if (ini_streq_ci(key, "pointer_speed")) {
            INT32 k = setup_pointer_speed_parse(value);
            if (k < -4) serial_printf("setup_cfg: input.pointer_speed: bad '%s'\n", value);
            else c->pointer_speed = (INT8)k;
        } else if (ini_streq_ci(key, "mouse_accel")) {
            BOOLEAN v;
            if (ini_streq_ci(value, "auto")) c->mouse_accel = 0;
            else if (parse_bool(value, &v))  c->mouse_accel = v ? 1 : 0;
            else serial_printf("setup_cfg: input.mouse_accel: bad '%s'\n", value);
        } else if (ini_streq_ci(key, "usb_keyboard_ps2") || ini_streq_ci(key, "usb_mouse_ps2") ||
                   ini_streq_ci(key, "usb_keyboard_usb") || ini_streq_ci(key, "usb_mouse_usb")) {
            BOOLEAN v;
            if (!parse_bool(value, &v)) {
                serial_printf("setup_cfg: input.%s: bad bool '%s'\n", key, value);
                return EFI_INVALID_PARAMETER;
            }
            if      (ini_streq_ci(key, "usb_keyboard_ps2")) c->usb_kbd_ps2   = v;
            else if (ini_streq_ci(key, "usb_mouse_ps2"))    c->usb_mouse_ps2 = v;
            else if (!v) g_no_usb_role |= ini_streq_ci(key, "usb_keyboard_usb") ? 1 : 2;     /* the switch is gone (2026-12-27): load_path */
        } else serial_printf("setup_cfg: [input]: unknown key '%s'\n", key);
        return EFI_SUCCESS;
    }

    if (ini_streq_ci(section, "audio")) {
        /* The cards live in [devices] now; what is left here is the board's own
         * speaker and the host path it plays through. */
        if (ini_streq_ci(key, "pcspk_backend")) {
            if      (ini_streq_ci(value, "host_pit"))    c->pcspk_backend = 0;
            else if (ini_streq_ci(value, "audio_mixer")) c->pcspk_backend = 1;
            else if (ini_streq_ci(value, "auto"))        c->pcspk_backend = 2;
            else {
                serial_printf("setup_cfg: audio.pcspk_backend: bad '%s'\n", value);
                return EFI_INVALID_PARAMETER;
            }
            return EFI_SUCCESS;
        }
        if (ini_streq_ci(key, "output")) { str_set(c->audio_out, sizeof c->audio_out, value); return EFI_SUCCESS; }
        if (ini_streq_ci(key, "input"))  { str_set(c->audio_in,  sizeof c->audio_in,  value); return EFI_SUCCESS; }
        if (ini_streq_ci(key, "onboard_mic_in"))  { str_set(c->onboard_mic_in,  sizeof c->onboard_mic_in,  value); return EFI_SUCCESS; }
        if (ini_streq_ci(key, "onboard_line_in")) { str_set(c->onboard_line_in, sizeof c->onboard_line_in, value); return EFI_SUCCESS; }
        BOOLEAN v;
        if (!parse_bool(value, &v)) {
            serial_printf("setup_cfg: audio.%s: bad bool '%s'\n", key, value);
            return EFI_INVALID_PARAMETER;
        }
        if (ini_streq_ci(key, "pcspk_enabled")) c->pcspk_enabled = v;
        else if (ini_streq_ci(key, "pcspk_prefer_host")) c->pcspk_prefer_host = v;
        else if (ini_streq_ci(key, "onboard_audio")) c->onboard_audio = v;
        else serial_printf("setup_cfg: [audio]: unknown key '%s'\n", key);
        return EFI_SUCCESS;
    }

    /* Slots and their devices (tools/devspec.py).  Staged: resolved after the
     * whole file, once the machine — and so the slot list — is known. */
    if (ini_streq_ci(section, "devices"))
        return devcfg_stage(key, value);

    if (ini_streq_ci(section, "video")) {
        if (ini_streq_ci(key, "monitor_edid")) {
            str_set(c->monitor_edid, sizeof c->monitor_edid, value);
            return EFI_SUCCESS;
        }
        if (ini_streq_ci(key, "monitor2_edid")) {
            str_set(c->monitor2_edid, sizeof c->monitor2_edid, value);
            return EFI_SUCCESS;
        }
        if (ini_streq_ci(key, "monitor_refresh")) {
            UINT32 r = 0;
            if (!ini_streq_ci(value, "bios") &&
                (!parse_u32(value, &r) || (r != 60 && r != 70 && r != 75))) {
                serial_printf("setup_cfg: video.monitor_refresh: bad '%s' (60|70|75|bios)\n", value);
                return EFI_INVALID_PARAMETER;
            }
            c->monitor_refresh = (UINT8)r;
            return EFI_SUCCESS;
        }
        if (ini_streq_ci(key, "overscan")) {
            BOOLEAN v;
            if (!parse_bool(value, &v)) {
                serial_printf("setup_cfg: video.overscan: bad bool '%s'\n", value);
                return EFI_INVALID_PARAMETER;
            }
            c->overscan_enabled = v;
        } else {
            serial_printf("setup_cfg: [video]: unknown key '%s'\n", key);
        }
        return EFI_SUCCESS;
    }

    if (ini_streq_ci(section, "boot")) {
        if (0) {
        } else if (ini_streq_ci(key, "post_style")) {
            c->post_style = 0;                       /* award — the only style */
        } else if (ini_streq_ci(key, "post_resolution")) {
            c->post_res = ini_streq_ci(value, "720x400") ? 1 : 0;
        } else if (ini_streq_ci(key, "post_with_period_bios")) {   /* hide (default) | show */
            c->post_with_period_bios = ini_streq_ci(value, "show");
        } else if (ini_streq_ci(key, "post_logo_image")) {   /* "" = (none) */
            str_set(c->post_logo, sizeof c->post_logo, value);
            g_logo_said = TRUE;
        } else if (ini_streq_ci(key, "post_mark_image")) {
            str_set(c->post_mark, sizeof c->post_mark, value);
        } else if (ini_streq_ci(key, "post_dwell_sec")) {
            UINT32 v;
            if (!parse_u32(value, &v) || v > 255) {
                serial_printf("setup_cfg: boot.%s: bad value '%s'\n", key, value);
                return EFI_INVALID_PARAMETER;
            }
            c->post_dwell_sec = (UINT8)v;
        } else {
            serial_printf("setup_cfg: [boot]: unknown key '%s'\n", key);
        }
        return EFI_SUCCESS;
    }

    if (ini_streq_ci(section, "sysconfig")) {
        /* All [sysconfig] values are display strings: "auto" or
         * verbatim ASCII (vintage label).  No type validation here —
         * the resolver just copies the value out at table-paint time. */
        char *dst = NULL;
        if      (ini_streq_ci(key, "cpu_type"))       dst = c->sysconfig.cpu_type;
        else if (ini_streq_ci(key, "cpu_id") || ini_streq_ci(key, "microcode_rev"))
            return EFI_SUCCESS;   /* retired 11-20 (the table shows Co-Processor) — old SETUP.INI */
        else if (ini_streq_ci(key, "cpu_clock_mhz"))  dst = c->sysconfig.cpu_clock_mhz;
        else if (ini_streq_ci(key, "cache_memory"))   dst = c->sysconfig.cache_memory;
        else if (ini_streq_ci(key, "edo_dram_rows"))  dst = c->sysconfig.edo_dram_rows;
        else if (ini_streq_ci(key, "l2_cache") || ini_streq_ci(key, "sdram_rows"))
            return EFI_SUCCESS;   /* retired 11-20 (Award 4.51PG table) — old SETUP.INI */
        else if (ini_streq_ci(key, "serial_ports"))   dst = c->sysconfig.serial_ports;
        else if (ini_streq_ci(key, "parallel_ports")) dst = c->sysconfig.parallel_ports;
        /* Every SETUP.INI saved before these had an auto source carries
         * "None" for them (ports, EDO rows) — the old default, not a choice
         * (there was nothing else to pick).  Read it as auto; to show no port,
         * turn the port off ([ports]) and the table says None for real. */
        if (dst && (dst == c->sysconfig.serial_ports || dst == c->sysconfig.parallel_ports
                    || dst == c->sysconfig.edo_dram_rows)
            && ini_streq_ci(value, "None"))
            value = "auto";
        if (dst) str_set(dst, SYSCONFIG_VAL_LEN, value);
        else serial_printf("setup_cfg: [sysconfig]: unknown key '%s'\n", key);
        return EFI_SUCCESS;
    }

    /* [monitor1] / [monitor2] — one guest monitor each (setup_cfg.h). */
    if (ini_streq_ci(section, "monitor1") || ini_streq_ci(section, "monitor2")) {
        guest_monitor_cfg_t *g = &c->mon[ini_streq_ci(section, "monitor2") ? 1 : 0];
        if (ini_streq_ci(key, "host")) {
            str_set(g->host, sizeof g->host, value);
        } else if (ini_streq_ci(key, "stretch_mode")) {
            stretch_mode_t m;
            if (!parse_stretch_mode(value, &m)) {
                serial_printf("setup_cfg: monitor.%s: bad value '%s'\n", key, value);
                return EFI_INVALID_PARAMETER;
            }
            g->stretch_mode = m;
        } else if (ini_streq_ci(key, "scale_cap")) {
            scale_cap_t cap;
            if (!parse_scale_cap(value, &cap)) {
                serial_printf("setup_cfg: monitor.%s: bad value '%s'\n", key, value);
                return EFI_INVALID_PARAMETER;
            }
            g->scale_cap = cap;
        } else if (ini_streq_ci(key, "anti_aliasing")) {
            BOOLEAN v;
            if (!parse_bool(value, &v)) {
                serial_printf("setup_cfg: monitor.%s: bad bool '%s'\n", key, value);
                return EFI_INVALID_PARAMETER;
            }
            g->aa_enabled = v;
        } else if (ini_streq_ci(key, "crt_effect")) {
            BOOLEAN v;
            if (!parse_bool(value, &v)) {
                serial_printf("setup_cfg: monitor.%s: bad bool '%s'\n", key, value);
                return EFI_INVALID_PARAMETER;
            }
            g->crt_enabled = v;
        } else if (ini_streq_ci(key, "crt_scanline")) {
            crt_strength_t s;
            if (!parse_crt_strength(value, &s)) {
                serial_printf("setup_cfg: monitor.%s: bad value '%s'\n", key, value);
                return EFI_INVALID_PARAMETER;
            }
            g->crt_scanline = s;
        } else if (ini_streq_ci(key, "crt_mask")) {
            crt_strength_t s;
            if (!parse_crt_strength(value, &s)) {
                serial_printf("setup_cfg: monitor.%s: bad value '%s'\n", key, value);
                return EFI_INVALID_PARAMETER;
            }
            g->crt_mask = s;
        } else {
            serial_printf("setup_cfg: [%a]: unknown key '%s'\n", section, key);
        }
        return EFI_SUCCESS;
    }

    if (ini_streq_ci(section, "display")) {
        if (0) {
        } else if (ini_streq_ci(key, "video_monitor")) {
            c->video_monitor = (value[0] == '2') ? 1 : 0;      /* 1 | 2 */
        } else if (ini_streq_ci(key, "pause_dim") || ini_streq_ci(key, "log_spare_monitors")
                   || ini_streq_ci(key, "prefer_hdmi") || ini_streq_ci(key, "gpu_postfx")) {
            /* The computer's now (config/host_cfg.h; prefer_hdmi: gone) — an older SETUP.INI still has them. */
        } else {
            serial_printf("setup_cfg: [display]: unknown key '%s'\n", key);
        }
        return EFI_SUCCESS;
    }

    if (ini_streq_ci(section, "hotkeys")) {
        if (ini_streq_ci(key, "layered")) { g_hk_layered = TRUE; return EFI_SUCCESS; }   /* §4.2 marker */
        /* Resolve key → action index via the same string table the
         * Setup item labels reference (driver/hotkey.h).  Unknown keys
         * are logged and skipped (don't fail the whole INI). */
        BOOLEAN legacy;
        int ai = hotkey_action_from_ini(key, &legacy);
        if (ai < 0) {
            serial_printf("setup_cfg: [hotkeys]: unknown key '%s'\n", key);
            return EFI_SUCCESS;
        }
        hotkey_action_t act = (hotkey_action_t)ai;
        if (hotkey_app_wide(act)) return EFI_SUCCESS;        /* (a file from the first day: Manager ▶ Settings has it) */
        hotkey_binding_t b;
        if (!hotkey_parse(value, &b)) {
            serial_printf("setup_cfg: hotkeys.%s: bad value '%s'\n", key, value);
            return EFI_INVALID_PARAMETER;
        }
        if (legacy && !b.key) return EFI_SUCCESS;            /* an old name's «none» / (auto): not a choice — the default stands */
        c->hotkeys[act] = b;
        return EFI_SUCCESS;
    }

    if (ini_streq_ci(section, "video_capture")) {
        if (ini_streq_ci(key, "layered")) { g_vc_layered = TRUE; return EFI_SUCCESS; }   /* §4.2 marker */
        if (!vcap_cfg_parse(key, value, &c->vcap, TRUE))
            serial_printf("setup_cfg: video_capture.%s: bad key or value '%s'\n", key, value);
        return EFI_SUCCESS;
    }

    if (ini_streq_ci(section, "debug")) {
        if (ini_streq_ci(key, "output")) {
            debug_output_t o;
            if (!parse_debug_output(value, &o)) {
                serial_printf("setup_cfg: debug.%s: bad value '%s'\n", key, value);
                return EFI_INVALID_PARAMETER;
            }
            c->debug_output = o;
            return EFI_SUCCESS;
        }
        BOOLEAN v;
        if (!parse_bool(value, &v)) {
            serial_printf("setup_cfg: debug.%s: bad bool '%s'\n", key, value);
            return EFI_INVALID_PARAMETER;
        }
        if      (ini_streq_ci(key, "port_e9"))   c->dbgport_e9_enabled  = v;
        else if (ini_streq_ci(key, "port_402"))  c->dbgport_402_enabled = v;
        else if (ini_streq_ci(key, "unittester")) c->unittester_enabled = v;
        else serial_printf("setup_cfg: [debug]: unknown key '%s'\n", key);
        return EFI_SUCCESS;
    }

    if (ini_streq_ci(section, "macro")) {
        BOOLEAN v;
        if (ini_streq_ci(key, "enabled") && parse_bool(value, &v)) c->macro_enabled = v;
        else serial_printf("setup_cfg: [macro]: bad or unknown '%s = %s'\n", key, value);
        return EFI_SUCCESS;
    }

    serial_printf("setup_cfg: ignoring section '[%s]'\n", section);
    return EFI_SUCCESS;  /* forward-compat */
}

/* ================================================================== */
/* Load                                                                */
/* ================================================================== */

#define SETUP_INI_MAX  8192

static char g_ini_buf[SETUP_INI_MAX];

static EFI_STATUS load_path(setup_cfg_t *c, const char *path)
{
    g_logo_said = FALSE;
    if (!c) return EFI_INVALID_PARAMETER;

    setup_cfg_set_defaults(c);

    UINTN n = 0;
    EFI_STATUS st = meta_read_file(path, g_ini_buf,
                                   sizeof(g_ini_buf) - 1, &n);
    if (st == EFI_NOT_FOUND) {
        serial_printf("setup_cfg: %s not present - using defaults\n", path);
        return EFI_SUCCESS;
    }
    if (EFI_ERROR(st)) {
        serial_printf("setup_cfg: meta_read_file %s failed: %d\n",
                      path, (INT64)st);
        return st;
    }
    if (n >= sizeof(g_ini_buf)) {
        serial_printf("setup_cfg: %s exceeds buffer\n", path);
        return EFI_BUFFER_TOO_SMALL;
    }
    g_ini_buf[n] = '\0';

    devcfg_stage_reset();
    memset(c->usb_port, SETUP_USB_NONE, sizeof c->usb_port);     /* a file that does not say: nothing on the port, as it was written */
    g_no_usb_role = 0;
    g_hk_layered = g_vc_layered = FALSE;
    st = ini_parse(g_ini_buf, n, cb, c);
    if (EFI_ERROR(st)) return st;
    for (int p = 0; p < SETUP_USB_PORTS; p++)
        if ((c->usb_port[p] == SETUP_USB_KEYBOARD && (g_no_usb_role & 1)) || (c->usb_port[p] == SETUP_USB_MOUSE && (g_no_usb_role & 2)))
            { c->usb_port[p] = SETUP_USB_NONE; c->usb_port_dev[p][0] = 0; }
    migrate_to_layers(c);
    return devcfg_stage_apply(&c->devs, machine_id_name(c->machine));
}

/* §post-pic — our own logo is the install's (POST_LOGO_AUTO: boot/ASSETS, which an update replaces), not a file of the
 * machine's.  Machines made before 2026-12-20 hold a copy of it, and name that copy: one that is byte for byte ours (an
 * old default or the install's present one) goes and the setting becomes auto; a picture of the user's stays.  Our old
 * default cert mark goes the same way → (none). */
static BOOLEAN pic_is(const UINT8 *b, UINTN n, UINTN size, UINT32 crc) { return n == size && crc32_compute(b, n) == crc; }
static BOOLEAN old_logo(const UINT8 *b, UINTN n)
{
    return pic_is(b, n, 3218, 0x126CF046)                       /* the planet */
        || pic_is(b, n, 3078, 0x908F21BC) || pic_is(b, n, 3738, 0x7755B76D) || pic_is(b, n, 3738, 0x4B6BA9D5)   /* the plug's drafts */
        || pic_is(b, n, 3738, 0x3484D7D9);                      /* the plug at 32x21, before 2026-12-21 */
}
static BOOLEAN is_install_logo(const UINT8 *b, UINTN n)
{
    UINT8 a[25339];
    char src[512];
    const char *root = meta_asset_root();
    snprintf(src, sizeof src, "%s/ASSETS/LOGO.BMP", root ? root : "");
    FILE *f = root ? fopen(src, "rb") : NULL;
    UINTN an = f ? fread(a, 1, sizeof a, f) : 0;
    if (f) fclose(f);
    return an && an == n && n < sizeof a && !memcmp(a, b, n);
}
static void post_pictures(setup_cfg_t *c)
{
    static const char LOGO[] = "/ASSETS/LOGO.BMP", MARK[] = "/ASSETS/MARK.BMP";
    UINT8 b[25339];                                             /* the largest of them + 1: a bigger file never matches */
    UINTN n = 0;
    if (!meta_is_mounted()) return;
    const char *root = meta_asset_root(), *own = meta_mount_path();
    const BOOLEAN lone = !root || !own || !strcmp(root, own);   /* no install around it: its ASSETS/ IS the asset folder */
    BOOLEAN ours = FALSE;
    if (!EFI_ERROR(meta_read_file(LOGO, b, sizeof b, &n)) && (old_logo(b, n) || is_install_logo(b, n))) {
        ours = TRUE;
        if (!lone) {
            BOOLEAN ok = !EFI_ERROR(meta_unlink(LOGO));
            serial_printf("[setup_cfg] §post-pic the machine's copy of our logo removed%a\n", ok ? "" : " ★FAILED");
        }
    }
    if (!g_logo_said && !ours && !lone && meta_file_exists(LOGO))     /* an old file without the key meant that file */
        str_set(c->post_logo, sizeof c->post_logo, "meta:/ASSETS/LOGO.BMP");
    if (!strcmp(c->post_logo, "meta:/ASSETS/LOGO.BMP") && (ours || !meta_file_exists(LOGO)))
        str_set(c->post_logo, sizeof c->post_logo, POST_LOGO_AUTO);
    if (!EFI_ERROR(meta_read_file(MARK, b, sizeof b, &n)) && pic_is(b, n, 25338, 0xC3FD6FF6)) {
        BOOLEAN ok = !EFI_ERROR(meta_unlink(MARK));
        serial_printf("[setup_cfg] §post-pic old default cert mark removed%a\n", ok ? "" : " ★FAILED");
    }
    if (!strcmp(c->post_mark, "meta:/ASSETS/MARK.BMP") && !meta_file_exists(MARK)) c->post_mark[0] = 0;   /* (none) */
}

EFI_STATUS setup_cfg_load(setup_cfg_t *c)
{
    EFI_STATUS st = load_path(c, "/SETUP.INI");
    post_pictures(c);
    /* A machine saved before Monitor-2's default became (auto) has «none» written out although nobody chose it.  Without a
     * second card it says nothing, so it is dropped here and the card added later shows; with a card it stays the user's. */
    if (!devcfg_video2_present(&c->devs)) {
        guest_monitor_cfg_t *g = &c->mon[CARD_MON_IDX(*c, 1)];
        if (ini_streq_ci(g->host, "none")) str_set(g->host, sizeof g->host, "");
    }
    return st;
}

/* ================================================================== */
/* Singleton                                                           */
/* ================================================================== */

static setup_cfg_t  g_cfg;
static BOOLEAN      g_cfg_inited;

const setup_cfg_t *setup_cfg_get(void)
{
    return g_cfg_inited ? &g_cfg : NULL;
}

/* §cfg-log — 「지금 무슨 구성인가」를 로그가 스스로 말하게 한다.
 *
 * 부팅 때만 찍고 있었다.  그래서 사용자가 Setup 에서 옵션을 바꾸면 그 뒤의 모든
 * [present] 줄이 «어느 구성의 숫자인지» 로그만으로는 알 수 없었다 — 2026-08-20
 * 실기 로그가 정확히 그랬다: 한 파일에 integer 구간(초과 0/9,274)과 풀옵션 구간
 * (초과 57.3%)이 섞여 있었는데, 전환 지점을 사용자 기억에 물어서야 갈랐다.
 * 실기 왕복이 비싼 축에서 그건 그대로 비용이다.
 *
 * 부팅 줄과 «같은 형식» 으로 찍는다 — grep 하나로 구간이 잘리게. */
static void cfg_log(const char *why)
{
    serial_printf("[setup_cfg] (%a) usb_auto_mount=%d/%d/%d nic_enabled=%d "
                  "stretch_mode=%a scale_cap=%a "
                  "aa=%d crt=%d/%a/%a\n",
                  why,
                  (INT64)g_cfg.usb_auto_mount,
                  (INT64)g_cfg.usb_auto_floppy,
                  (INT64)g_cfg.usb_auto_cd,
                  (INT64)devcfg_nic_present(&g_cfg.devs),
                  stretch_mode_str(SHOWN_MON(g_cfg).stretch_mode),
                  scale_cap_str(SHOWN_MON(g_cfg).scale_cap),
                  (INT64)SHOWN_MON(g_cfg).aa_enabled,
                  (INT64)SHOWN_MON(g_cfg).crt_enabled,
                  crt_strength_str(SHOWN_MON(g_cfg).crt_scanline),
                  crt_strength_str(SHOWN_MON(g_cfg).crt_mask));
}

/* For the JIT's pacer init (jit.c) — which needs only this one value. */
UINT8 setup_cfg_cpu_speed(void)
{
    const setup_cfg_t *c = setup_cfg_get();
    return c ? c->cpu_speed : 0;
}

UINT8 setup_cfg_hv_apic(void)
{
    const setup_cfg_t *c = setup_cfg_get();
    return c ? c->hv_apic : 0;
}

/* Execution Engine with (auto) resolved for the machine: 1 JIT · 2 HV · 3 Hybrid (DESIGN-HYBRID §4 — P4 = Hybrid · the
 * other classes JIT).  (auto) is the engine that will really run (사용자 12-06): no hypervisor for the guest (§soft —
 * Windows Hypervisor Platform off · no KVM) → JIT, so Setup shows «(auto (JIT …))» and the CPU Speed row. */
__attribute__((weak)) BOOLEAN host_hv_present(void) { return TRUE; }
UINT8 setup_cfg_engine(const setup_cfg_t *c)
{
    if (!c) return 1;
    if (c->exec_engine >= 1 && c->exec_engine <= 3) return c->exec_engine;
    const machine_def_t *m = machine_def(c->machine);
    return m && m->engine_auto_hybrid && host_hv_present() ? 3 : 1;
}

UINT8 setup_cfg_speed_auto(const setup_cfg_t *c)
{
    const machine_def_t *m = c ? machine_def(c->machine) : NULL;
    return m && m->speed_auto_realtime ? CPU_SPEED_REALTIME : CPU_SPEED_MAX;
}
UINT8 setup_cfg_speed(const setup_cfg_t *c)
{
    return c && c->cpu_speed >= 1 && c->cpu_speed <= CPU_SPEED_LAST ? c->cpu_speed : setup_cfg_speed_auto(c);
}

EFI_STATUS setup_cfg_init(void)
{
    EFI_STATUS st = setup_cfg_load(&g_cfg);
    if (EFI_ERROR(st)) return st;
    g_cfg_inited = TRUE;

    cfg_log("boot");
    {   /* which device is in which slot — one line, grep-able like the one above */
        const devspec_machine_t *m = devcfg_machine(&g_cfg.devs);
        serial_printf("[setup_cfg] (boot) devices:");
        for (UINTN i = 0; i < m->nslots; i++)
            if (g_cfg.devs.slot[i].dev != DEV_NONE)
                serial_printf(" %s=%s", m->slots[i].name, devspec_devs[g_cfg.devs.slot[i].dev].name);
        serial_printf("\n");
    }

    /* Snapshots / captures may live outside the machine folder (a bigger disk) —
     * the meta layer maps their path prefixes there (DESIGN-INSTALL-LAYOUT.md). */
    meta_set_dir_override("/SNAPSHOT",   g_cfg.snapshot_dir);
    meta_set_dir_override("/SCREENSHOT", g_cfg.capture_dir);

    /* postfx / compositor 라이브 정책을 saved 값으로 동기 — 부팅 시점부터
     * 정책 적용, Setup 진입 직후에도 pending == saved 라 일관. */
    postfx_set_display_policy(SHOWN_MON(g_cfg).stretch_mode, SHOWN_MON(g_cfg).scale_cap,
                              SHOWN_MON(g_cfg).aa_enabled,
                              SHOWN_MON(g_cfg).crt_enabled,
                              SHOWN_MON(g_cfg).crt_scanline,
                              SHOWN_MON(g_cfg).crt_mask);
    compositor_set_pause_dim(pref_cfg_get()->pause_dim);   /* the user's (§4.2) */
    return EFI_SUCCESS;
}

/* Factory snapshot — install-time copy at /SETUP.DEFAULTS.INI.
 * Lazy, identical pattern to boot_cfg_factory_get(). */
static setup_cfg_t  g_factory;
static BOOLEAN      g_factory_tried;
static BOOLEAN      g_factory_ok;

const setup_cfg_t *setup_cfg_factory_get(void)
{
    if (!g_factory_tried) {
        g_factory_tried = TRUE;
        g_factory_ok = (load_path(&g_factory, "/SETUP.DEFAULTS.INI") == EFI_SUCCESS);
        if (g_factory_ok) post_pictures(&g_factory);
    }
    return g_factory_ok ? &g_factory : NULL;
}

/* ================================================================== */
/* Save                                                                */
/* ================================================================== */

static UINTN append_str(char *dst, UINTN cap, UINTN n, const char *s)
{
    while (s && *s && n + 1 < cap) dst[n++] = *s++;
    return n;
}

static UINTN append_u32(char *dst, UINTN cap, UINTN n, UINT32 v)
{
    char tmp[12];
    UINTN k = 0;
    if (v == 0) tmp[k++] = '0';
    else { while (v) { tmp[k++] = '0' + (v % 10); v /= 10; } }
    while (k && n + 1 < cap) dst[n++] = tmp[--k];
    return n;
}

/* Serialise `c` to /SETUP.INI — the file only; the live singleton is untouched. */
static EFI_STATUS write_ini(const setup_cfg_t *c)
{
    if (!c) return EFI_INVALID_PARAMETER;

    UINTN n = 0;
    UINTN cap = sizeof(g_ini_buf);
    n = append_str(g_ini_buf, cap, n,
                   "; /SETUP.INI - written by OS Adapter Setup\n\n"
                   "[system]\nram_mb = ");
    n = append_u32(g_ini_buf, cap, n, c->ram_mb);
    /* The newline belongs to the key that FOLLOWS a value — same rule the
     * [video] block documents below, and the same one-byte omission that once
     * silently discarded every setting after it. */
    /* Emitted as `machine`, and ONLY as `machine` — writing the legacy `bios`
     * alias too would put the same fact on disk twice, where a later hand edit
     * could make the two disagree and the parse order decide which wins. */
    n = append_str(g_ini_buf, cap, n, "\nmachine = ");
    n = append_str(g_ini_buf, cap, n, machine_id_name(c->machine));
    n = append_str(g_ini_buf, cap, n, "\ncpu_model = ");
    n = append_str(g_ini_buf, cap, n, c->cpu_model < DEVSPEC_CPU_COUNT
                                      ? devspec_cpus[c->cpu_model].name : "pentium2");
    n = append_str(g_ini_buf, cap, n, "\ncpu_mhz = ");
    n = append_u32(g_ini_buf, cap, n, c->cpu_mhz);
    n = append_str(g_ini_buf, cap, n,
                   "\n\n[storage]\n"
                   "usb_auto_mount  = ");
    n = append_str(g_ini_buf, cap, n, c->usb_auto_mount  ? "on" : "off");
    n = append_str(g_ini_buf, cap, n, "\nusb_auto_floppy = ");
    n = append_str(g_ini_buf, cap, n, c->usb_auto_floppy ? "on" : "off");
    if (c->cd_model_old != CD_TYPE_UNSET) {
        n = append_str(g_ini_buf, cap, n, "\ncd_model = ");
        n = append_str(g_ini_buf, cap, n, c->cd_model_old == CD_TYPE_WRITER ? "writer" : c->cd_model_old == CD_TYPE_DVD ? "dvd" : "cd");
    }
    n = append_str(g_ini_buf, cap, n, "\nusb_auto_cd     = ");
    n = append_str(g_ini_buf, cap, n, c->usb_auto_cd     ? "on" : "off");
    if (c->snapshot_dir[0]) {
        n = append_str(g_ini_buf, cap, n, "\nsnapshot_dir = ");
        n = append_str(g_ini_buf, cap, n, c->snapshot_dir);
    }
    if (c->capture_dir[0]) {
        n = append_str(g_ini_buf, cap, n, "\ncapture_dir  = ");
        n = append_str(g_ini_buf, cap, n, c->capture_dir);
    }
    n = append_str(g_ini_buf, cap, n, "\n\n[ports]\nserial_enabled   = ");
    n = append_str(g_ini_buf, cap, n, c->serial_enabled   ? "on" : "off");
    n = append_str(g_ini_buf, cap, n, "\nparallel_enabled = ");
    n = append_str(g_ini_buf, cap, n, c->parallel_enabled ? "on" : "off");
    n = append_str(g_ini_buf, cap, n, "\nusb_printer      = ");
    n = append_str(g_ini_buf, cap, n, c->usb_printer ? "on" : "off");
    n = append_str(g_ini_buf, cap, n, "\nusb_controller   = ");
    n = append_str(g_ini_buf, cap, n, c->usb_controller ? "on" : "off");
    if (c->usb2_card) n = append_str(g_ini_buf, cap, n, "\nusb2_card        = on");   /* §7A E1 — written only when fitted */
    if (c->virtio)     n = append_str(g_ini_buf, cap, n, "\nvirtio           = on");  /* §virtio-opt — written only when on */
    if (c->virtio_rng) n = append_str(g_ini_buf, cap, n, "\nvirtio_rng       = on");  /* §virtio — written only when fitted */
    if (c->ide_channels != SETUP_IDE_BOTH)   /* §stor-ctl — written only when not the default */
        n = append_str(g_ini_buf, cap, n, c->ide_channels == SETUP_IDE_OFF ? "\nonboard_ide      = off"
                                                                            : "\nonboard_ide      = primary");
    if (c->virtio_blk_n != 4) {
        char b[] = "\nvirtio_blk       = 0"; b[sizeof b - 2] = (char)('0' + c->virtio_blk_n);
        n = append_str(g_ini_buf, cap, n, b);
    }
    if (c->virtio_scsi_n != 4) {
        char b[] = "\nvirtio_scsi      = 0"; b[sizeof b - 2] = (char)('0' + c->virtio_scsi_n);
        n = append_str(g_ini_buf, cap, n, b);
    }
    for (int i = 0; i < SETUP_VHOST_USER_N; i++) {          /* §v5 — written only when set */
        char k[] = "\nvhost_user1       = ", ks[] = "\nvhost_user1_socket = ", kt[] = "\nvhost_user1_tag  = ";
        k[11] = ks[11] = kt[11] = (char)('1' + i);
        if (c->vhost_user[i][0])        { n = append_str(g_ini_buf, cap, n, k);  n = append_str(g_ini_buf, cap, n, c->vhost_user[i]); }
        if (c->vhost_user_socket[i][0]) { n = append_str(g_ini_buf, cap, n, ks); n = append_str(g_ini_buf, cap, n, c->vhost_user_socket[i]); }
        if (c->vhost_user_tag[i][0])    { n = append_str(g_ini_buf, cap, n, kt); n = append_str(g_ini_buf, cap, n, c->vhost_user_tag[i]); }
    }
    if (c->ivshmem)                                         /* §v4 — each written only when not the default */
        n = append_str(g_ini_buf, cap, n, "\nivshmem          = on");
    if (c->ivshmem_mode == SETUP_IVSHMEM_DOORBELL)
        n = append_str(g_ini_buf, cap, n, "\nivshmem_mode     = doorbell");
    if (c->ivshmem_mb != 16) {
        char b[24]; UINT32 v = c->ivshmem_mb; int k = 0; char t[8];
        do { t[k++] = (char)('0' + v % 10); v /= 10; } while (v);
        int j = 0; while (k) b[j++] = t[--k]; b[j] = 0;
        n = append_str(g_ini_buf, cap, n, "\nivshmem_size     = ");
        n = append_str(g_ini_buf, cap, n, b);
    }
    if (c->ivshmem_vectors != 1) {
        char b[4]; UINT32 v = c->ivshmem_vectors; int j = 0;
        if (v >= 10) b[j++] = (char)('0' + v / 10);
        b[j++] = (char)('0' + v % 10); b[j] = 0;
        n = append_str(g_ini_buf, cap, n, "\nivshmem_vectors  = ");
        n = append_str(g_ini_buf, cap, n, b);
    }
    if (strcmp(c->ivshmem_name, SETUP_IVSHMEM_NAME_DEFAULT)) {
        n = append_str(g_ini_buf, cap, n, "\nivshmem_name     = ");
        n = append_str(g_ini_buf, cap, n, c->ivshmem_name);
    }
    if (strcmp(c->ivshmem_server, SETUP_IVSHMEM_SERVER_DEFAULT)) {
        n = append_str(g_ini_buf, cap, n, "\nivshmem_server   = ");
        n = append_str(g_ini_buf, cap, n, c->ivshmem_server);
    }
    {
        static const char *const usbdev[] = { "none", "keyboard", "mouse", "storage", "device" };
        for (int i = 0; i < SETUP_USB_PORTS; i++) {
            char k1[] = "\nusb_port1        = ", k2[] = "\nusb_port1_device = ";
            k1[9] = k2[9] = (char)('1' + i);
            n = append_str(g_ini_buf, cap, n, k1);
            n = append_str(g_ini_buf, cap, n, usbdev[c->usb_port[i] < 5 ? c->usb_port[i] : 0]);
            if ((c->usb_port[i] == SETUP_USB_KEYBOARD || c->usb_port[i] == SETUP_USB_MOUSE || c->usb_port[i] == SETUP_USB_DEVICE) && c->usb_port_dev[i][0]) {
                n = append_str(g_ini_buf, cap, n, k2);
                n = append_str(g_ini_buf, cap, n, c->usb_port_dev[i]);
            }
        }
    }
    n = append_str(g_ini_buf, cap, n, "\nmouse_rate       = ");
    if      (c->mouse_rate == SETUP_MOUSE_RATE_AUTO)  n = append_str(g_ini_buf, cap, n, "auto");
    else if (c->mouse_rate == SETUP_MOUSE_RATE_GUEST) n = append_str(g_ini_buf, cap, n, "guest");
    else                                               n = append_u32(g_ini_buf, cap, n, c->mouse_rate);
    n = append_str(g_ini_buf, cap, n, "\n\n[execution]\nengine    = ");
    n = append_str(g_ini_buf, cap, n, c->exec_engine == 1 ? "jit" : c->exec_engine == 2 ? "hv" : c->exec_engine == 3 ? "hybrid" : "auto");
    n = append_str(g_ini_buf, cap, n, "\ncpu_speed = ");
    n = append_str(g_ini_buf, cap, n, c->cpu_speed == 1 ? "realtime" : c->cpu_speed == 2 ? "max"
                    : c->cpu_speed == 3 ? "1/2"  : c->cpu_speed == 4 ? "1/4"  : c->cpu_speed == 5 ? "1/8"
                    : c->cpu_speed == 6 ? "1/16" : c->cpu_speed == 7 ? "1/32" : c->cpu_speed == 8 ? "1/64" : "auto");
    n = append_str(g_ini_buf, cap, n, "\nff_rate   = ");
    n = append_u32(g_ini_buf, cap, n, c->ff_rate);
    n = append_str(g_ini_buf, cap, n, "\nhv_apic   = ");
    n = append_str(g_ini_buf, cap, n, c->hv_apic == 1 ? "on" : c->hv_apic == 2 ? "off" : "auto");
    n = append_str(g_ini_buf, cap, n, "\n\n[audio]\npcspk_enabled = ");
    n = append_str(g_ini_buf, cap, n, c->pcspk_enabled ? "on" : "off");
    n = append_str(g_ini_buf, cap, n, "\npcspk_backend = ");
    n = append_str(g_ini_buf, cap, n,
                   c->pcspk_backend == 0 ? "host_pit" : c->pcspk_backend == 1 ? "audio_mixer" : "auto");
    n = append_str(g_ini_buf, cap, n, "\npcspk_prefer_host = ");
    n = append_str(g_ini_buf, cap, n, c->pcspk_prefer_host ? "on" : "off");
    n = append_str(g_ini_buf, cap, n, "\noutput        = ");
    n = append_str(g_ini_buf, cap, n, c->audio_out);
    n = append_str(g_ini_buf, cap, n, "\ninput         = ");
    n = append_str(g_ini_buf, cap, n, c->audio_in);
    n = append_str(g_ini_buf, cap, n, "\nonboard_audio = ");
    n = append_str(g_ini_buf, cap, n, c->onboard_audio ? "on" : "off");
    n = append_str(g_ini_buf, cap, n, "\nonboard_mic_in = ");
    n = append_str(g_ini_buf, cap, n, c->onboard_mic_in);
    n = append_str(g_ini_buf, cap, n, "\nonboard_line_in = ");
    n = append_str(g_ini_buf, cap, n, c->onboard_line_in);
    n = append_str(g_ini_buf, cap, n, "\n\n[roms]");
    if (c->sysrom_ref[0]) {
        n = append_str(g_ini_buf, cap, n, "\nsystem_bios = ");
        n = append_str(g_ini_buf, cap, n, c->sysrom_ref);
    }
    for (UINT32 r = 0; r < SETUP_ROMS; r++)
        if (c->roms[r].dev && c->roms[r].ref[0]) {
            n = append_str(g_ini_buf, cap, n, "\n");
            n = append_str(g_ini_buf, cap, n, devspec_devs[c->roms[r].dev].name);
            n = append_str(g_ini_buf, cap, n, " = ");
            n = append_str(g_ini_buf, cap, n, c->roms[r].ref);
        }
    n = append_str(g_ini_buf, cap, n, "\n\n[input]\nusb_keyboard_ps2 = ");
    n = append_str(g_ini_buf, cap, n, c->usb_kbd_ps2 ? "on" : "off");
    n = append_str(g_ini_buf, cap, n, "\nusb_mouse_ps2    = ");
    n = append_str(g_ini_buf, cap, n, c->usb_mouse_ps2 ? "on" : "off");
    n = append_str(g_ini_buf, cap, n, "\nkeyboard         = ");
    n = append_str(g_ini_buf, cap, n, c->ps2_kbd_dev);
    n = append_str(g_ini_buf, cap, n, "\nmouse            = ");
    n = append_str(g_ini_buf, cap, n, c->ps2_mouse_dev);
    n = append_str(g_ini_buf, cap, n, "\nmouse_speed      = ");
    n = append_str(g_ini_buf, cap, n, c->mouse_speed == 1 ? "quarter" : c->mouse_speed == 2 ? "same"
                                    : c->mouse_speed == 3 ? "period" : c->mouse_speed == 4 ? "half" : "auto");
    n = append_str(g_ini_buf, cap, n, "\npointer_speed    = ");
    n = append_str(g_ini_buf, cap, n, c->pointer_speed ? setup_pointer_speed_name(c->pointer_speed) : "auto");
    n = append_str(g_ini_buf, cap, n, "\nmouse_accel      = ");
    n = append_str(g_ini_buf, cap, n, c->mouse_accel ? "on" : "auto");
    n = append_str(g_ini_buf, cap, n, "\n\n[video]");
    /* The newline belongs to the key that FOLLOWS a value, not to the value —
     * every other key here is emitted as "\nkey = ".  Omitting it once produced
     * "card = cirrusoverscan = off" on disk, which the parser then rejected as a
     * bad video.card value.  That rejection is not a warning: parse_kv returns
     * EFI_INVALID_PARAMETER, and [video] sits ahead of [boot]/[display] in the
     * file, so one missing byte silently discarded every setting after it. */
    if (c->monitor_edid[0]) {
        n = append_str(g_ini_buf, cap, n, "\nmonitor_edid = ");
        n = append_str(g_ini_buf, cap, n, c->monitor_edid);
    }
    if (c->monitor2_edid[0]) {
        n = append_str(g_ini_buf, cap, n, "\nmonitor2_edid = ");
        n = append_str(g_ini_buf, cap, n, c->monitor2_edid);
    }
    n = append_str(g_ini_buf, cap, n, "\nmonitor_refresh = ");
    if (c->monitor_refresh) n = append_u32(g_ini_buf, cap, n, c->monitor_refresh);
    else                    n = append_str(g_ini_buf, cap, n, "bios");
    n = append_str(g_ini_buf, cap, n, "\noverscan = ");
    n = append_str(g_ini_buf, cap, n, c->overscan_enabled ? "on" : "off");
    n = append_str(g_ini_buf, cap, n, "\n");
    /* Slots and devices — one writer for every device, from the catalog. */
    n = devcfg_write_ini(&c->devs, g_ini_buf, cap, n);   /* ends with its own newline */
    n = append_str(g_ini_buf, cap, n, "\n[boot]\npost_dwell_sec      = ");
    n = append_u32(g_ini_buf, cap, n, c->post_dwell_sec);
    n = append_str(g_ini_buf, cap, n, "\npost_style          = award\npost_resolution     = ");
    n = append_str(g_ini_buf, cap, n, c->post_res ? "720x400" : "640x350");
    n = append_str(g_ini_buf, cap, n, "\npost_with_period_bios = ");
    n = append_str(g_ini_buf, cap, n, c->post_with_period_bios ? "show" : "hide");
    n = append_str(g_ini_buf, cap, n, "\npost_logo_image     = ");
    n = append_str(g_ini_buf, cap, n, c->post_logo);
    n = append_str(g_ini_buf, cap, n, "\npost_mark_image     = ");
    n = append_str(g_ini_buf, cap, n, c->post_mark);
    n = append_str(g_ini_buf, cap, n, "\n\n[display]\nvideo_monitor      = ");
    n = append_str(g_ini_buf, cap, n, c->video_monitor == 1 ? "2" : "1");
    for (UINT32 m = 0; m < GUEST_MONITORS; m++) {
        const guest_monitor_cfg_t *g = &c->mon[m];
        n = append_str(g_ini_buf, cap, n, m == 0 ? "\n\n[monitor1]\nhost          = " : "\n\n[monitor2]\nhost          = ");
        n = append_str(g_ini_buf, cap, n, g->host);
        n = append_str(g_ini_buf, cap, n, "\nstretch_mode  = ");
        n = append_str(g_ini_buf, cap, n, stretch_mode_str(g->stretch_mode));
        n = append_str(g_ini_buf, cap, n, "\nscale_cap     = ");
        n = append_str(g_ini_buf, cap, n, scale_cap_str(g->scale_cap));
        n = append_str(g_ini_buf, cap, n, "\nanti_aliasing = ");
        n = append_str(g_ini_buf, cap, n, g->aa_enabled ? "on" : "off");
        n = append_str(g_ini_buf, cap, n, "\ncrt_effect    = ");
        n = append_str(g_ini_buf, cap, n, g->crt_enabled ? "on" : "off");
        n = append_str(g_ini_buf, cap, n, "\ncrt_scanline  = ");
        n = append_str(g_ini_buf, cap, n, crt_strength_str(g->crt_scanline));
        n = append_str(g_ini_buf, cap, n, "\ncrt_mask      = ");
        n = append_str(g_ini_buf, cap, n, crt_strength_str(g->crt_mask));
    }
    n = append_str(g_ini_buf, cap, n,
                   "\n\n[sysconfig]\n"
                   "; R4 System Configurations table — \"auto\" = host passthrough.\n"
                   "cpu_type        = ");
    n = append_str(g_ini_buf, cap, n, c->sysconfig.cpu_type);
    n = append_str(g_ini_buf, cap, n, "\ncpu_clock_mhz   = ");
    n = append_str(g_ini_buf, cap, n, c->sysconfig.cpu_clock_mhz);
    n = append_str(g_ini_buf, cap, n, "\ncache_memory    = ");
    n = append_str(g_ini_buf, cap, n, c->sysconfig.cache_memory);
    n = append_str(g_ini_buf, cap, n, "\nedo_dram_rows   = ");
    n = append_str(g_ini_buf, cap, n, c->sysconfig.edo_dram_rows);
    n = append_str(g_ini_buf, cap, n, "\nserial_ports    = ");
    n = append_str(g_ini_buf, cap, n, c->sysconfig.serial_ports);
    n = append_str(g_ini_buf, cap, n, "\nparallel_ports  = ");
    n = append_str(g_ini_buf, cap, n, c->sysconfig.parallel_ports);
    n = append_str(g_ini_buf, cap, n, "\n\n[hotkeys]\n; auto = the user's own (OS Adapter Manager > Settings > Hotkey Bindings)\nlayered = yes\n");
    {
        char tmp[HOTKEY_STR_MAX];
        for (UINT32 i = 0; i < HOTKEY_ACTION_COUNT; i++) {
            const char *k = hotkey_action_ini_key((hotkey_action_t)i);
            if (!k || hotkey_app_wide((int)i)) continue;
            n = append_str(g_ini_buf, cap, n, k);
            n = append_str(g_ini_buf, cap, n, " = ");
            hotkey_format_ini(&c->hotkeys[i], tmp, sizeof(tmp));
            n = append_str(g_ini_buf, cap, n, tmp);
            n = append_str(g_ini_buf, cap, n, "\n");
        }
    }

    n = append_str(g_ini_buf, cap, n, "\n[video_capture]\n; auto = the user's own (OS Adapter Manager > Settings > Video Capture)\nlayered = yes\n");
    {
        char vb[512];
        vcap_cfg_ini(&c->vcap, TRUE, vb, sizeof vb);
        n = append_str(g_ini_buf, cap, n, vb);
    }
    n = append_str(g_ini_buf, cap, n, "\n[debug]\nport_e9  = ");
    n = append_str(g_ini_buf, cap, n, c->dbgport_e9_enabled  ? "on" : "off");
    n = append_str(g_ini_buf, cap, n, "\nport_402 = ");
    n = append_str(g_ini_buf, cap, n, c->dbgport_402_enabled ? "on" : "off");
    n = append_str(g_ini_buf, cap, n, "\noutput   = ");
    n = append_str(g_ini_buf, cap, n, debug_output_str(c->debug_output));
    n = append_str(g_ini_buf, cap, n, "\nunittester = ");
    n = append_str(g_ini_buf, cap, n, c->unittester_enabled ? "on" : "off");
    n = append_str(g_ini_buf, cap, n, "\n");
    n = append_str(g_ini_buf, cap, n, "\n[macro]\nenabled = ");
    n = append_str(g_ini_buf, cap, n, c->macro_enabled ? "on" : "off");
    n = append_str(g_ini_buf, cap, n, "\n");

    if (n + 1 >= cap) return EFI_BUFFER_TOO_SMALL;
    g_ini_buf[n] = 0;

    EFI_STATUS st = meta_write_file("/SETUP.INI", g_ini_buf, n);
    if (EFI_ERROR(st))
        serial_printf("setup_cfg: save failed: %d\n", (INT64)st);
    return st;
}

EFI_STATUS setup_cfg_write_disk(const setup_cfg_t *c)
{
    return write_ini(c);
}

/* Live items (DESIGN-SETUP-LAYOUT.md §5) — the fields whose edit takes effect at
 * once and is therefore recorded at once, independent of Save.  ★Keep this list
 * and ui_setup.c::item_is_live in step: a field listed here but not painted live
 * would be persisted behind the user's back, and the reverse would show a live
 * colour on a value that reverts on reboot. */
void setup_cfg_copy_live(setup_cfg_t *dst, const setup_cfg_t *src)
{
    if (!dst || !src) return;
    for (UINT32 m = 0; m < GUEST_MONITORS; m++) {   /* scaling · effects — not the host pick (reboot) */
        dst->mon[m].stretch_mode = src->mon[m].stretch_mode;
        dst->mon[m].scale_cap    = src->mon[m].scale_cap;
        dst->mon[m].aa_enabled   = src->mon[m].aa_enabled;
        dst->mon[m].crt_enabled  = src->mon[m].crt_enabled;
        dst->mon[m].crt_scanline = src->mon[m].crt_scanline;
        dst->mon[m].crt_mask     = src->mon[m].crt_mask;
    }
    {   /* Devices ▶ Serial / Parallel — the cable on each port (live, 11-18) */
        const devspec_machine_t *m = devcfg_machine(&src->devs);
        for (UINTN si = 0; si < m->nslots && si < DEVSPEC_SLOT_MAX; si++)
            if (m->slots[si].cls == DEVCLS_COM || m->slots[si].cls == DEVCLS_LPT)
                dst->devs.slot[si] = src->devs.slot[si];
    }
    memcpy(dst->audio_out, src->audio_out, sizeof dst->audio_out);   /* live — §out-live: audio_output_switch */
    memcpy(dst->audio_in,  src->audio_in,  sizeof dst->audio_in);    /* live — read when a guest records */
    dst->usb_printer         = src->usb_printer; /* live — read when a list opens / a job goes out (§8.7) */
    /* live — §usb-live: what is plugged into the guest's USB ports (the disks themselves: topology_copy_usb) */
    memcpy(dst->usb_port,     src->usb_port,     sizeof dst->usb_port);
    memcpy(dst->usb_port_dev, src->usb_port_dev, sizeof dst->usb_port_dev);
    dst->exec_engine         = src->exec_engine; /* live — §engine-live (DESIGN-SETUP-LAYOUT.md §3.6) */
    dst->cpu_speed           = src->cpu_speed;   /* live — DESIGN-SETUP-LAYOUT.md §3.6 */
    dst->mouse_speed         = src->mouse_speed; /* live — §mouse-dpi: mouse_dev re-reads it per report (12-15) */
    dst->pointer_speed       = src->pointer_speed; /* live — §mouse-host (12-15) */
    dst->mouse_accel         = src->mouse_accel;   /* live — §mouse-host (12-15) */
    dst->ff_rate             = src->ff_rate;
    dst->dbgport_e9_enabled  = src->dbgport_e9_enabled;
    dst->dbgport_402_enabled = src->dbgport_402_enabled;
    dst->debug_output        = src->debug_output;
    dst->macro_enabled       = src->macro_enabled;   /* live — Tools ▶ Input & Output Macro */
    for (UINT32 i = 0; i < HOTKEY_ACTION_COUNT; i++)
        dst->hotkeys[i] = src->hotkeys[i];
    dst->vcap                = src->vcap;        /* §vidcap — live: the next recording takes them */
}

EFI_STATUS setup_cfg_save(const setup_cfg_t *c)
{
    EFI_STATUS st = write_ini(c);
    if (EFI_ERROR(st)) return st;

    /* Same singleton-sync rationale as topology_save / boot_cfg_save:
     * Setup's pending workspace is seeded from setup_cfg_get() each
     * entry; without this self-copy a save-without-reboot would leave
     * g_cfg stale. */
    if (c != &g_cfg) {
        UINT8 *dst = (UINT8 *)&g_cfg;
        const UINT8 *src = (const UINT8 *)c;
        for (UINTN i = 0; i < sizeof(g_cfg); i++) dst[i] = src[i];
    }
    g_cfg_inited = TRUE;

    return EFI_SUCCESS;
}

EFI_STATUS setup_cfg_set_live(const setup_cfg_t *src)
{
    if (!src || !g_cfg_inited) return EFI_INVALID_PARAMETER;
    /* Whole-struct sync: Setup 의 모든 편집이 같은 모델 (RTC 컨벤션) — live
     * 즉시 g_cfg 반영하되 disk write 는 Save & Exit 의 setup_cfg_save 가
     * 담당.  Discard & Exit 시 disk 미변경 → 재부팅 후 옛 값 복귀.  Setup
     * 종료/재오픈 사이클엔 g_cfg 가 그대로라 사용자가 만져둔 값이 유지됨. */
    UINT8 *dst = (UINT8 *)&g_cfg;
    const UINT8 *s = (const UINT8 *)src;
    for (UINTN i = 0; i < sizeof(g_cfg); i++) dst[i] = s[i];

    /* §cfg-log — 표시 정책이 «실제로» 바뀌었을 때만 한 줄.  이 함수는 Setup 의 편집
     * 마다 불리므로 무조건 찍으면 소음이 되고, 반대로 저장(Save & Exit) 시점에만
     * 찍으면 저장 없이 바꿔 쓰는 흔한 경우를 놓친다.  프레임 예산 해석에 필요한
     * 넷만 본다. */
    static int      seen;
    static UINT8    p_stretch, p_cap, p_aa, p_crt;
    if (!seen || p_stretch != (UINT8)SHOWN_MON(g_cfg).stretch_mode || p_cap != (UINT8)SHOWN_MON(g_cfg).scale_cap
              || p_aa != (UINT8)SHOWN_MON(g_cfg).aa_enabled       || p_crt != (UINT8)SHOWN_MON(g_cfg).crt_enabled) {
        if (seen) cfg_log("setup");     /* 부팅 직후의 첫 동기는 boot 줄과 중복 */
        seen = 1;
        p_stretch = (UINT8)SHOWN_MON(g_cfg).stretch_mode; p_cap = (UINT8)SHOWN_MON(g_cfg).scale_cap;
        p_aa      = (UINT8)SHOWN_MON(g_cfg).aa_enabled;   p_crt = (UINT8)SHOWN_MON(g_cfg).crt_enabled;
    }
    return EFI_SUCCESS;
}

const char *setup_cfg_rom_ref(const setup_cfg_t *c, UINT8 dev)
{
    for (UINT32 r = 0; c && r < SETUP_ROMS; r++)
        if (c->roms[r].dev == dev && dev) return c->roms[r].ref;
    return "";
}

void setup_cfg_rom_set(setup_cfg_t *c, UINT8 dev, const char *ref)
{
    if (!c || !dev) return;
    UINT32 slot = SETUP_ROMS;
    for (UINT32 r = 0; r < SETUP_ROMS; r++)
        if (c->roms[r].dev == dev) { slot = r; break; }
    if (slot == SETUP_ROMS)
        for (UINT32 r = 0; r < SETUP_ROMS; r++)
            if (!c->roms[r].dev || !c->roms[r].ref[0]) { slot = r; break; }
    if (slot == SETUP_ROMS) return;
    c->roms[slot].dev = (ref && ref[0]) ? dev : 0;
    str_set(c->roms[slot].ref, sizeof c->roms[slot].ref, ref ? ref : "");
}

#include "fs/volume.h"
BOOLEAN setup_rom_host_path(UINT8 dev, char *out, UINTN cap)
{
    const char *ref = setup_cfg_rom_ref(setup_cfg_get(), dev);
    if (!ref[0]) return FALSE;
    if (EFI_ERROR(fs_ref_host_path(ref, out, cap))) {
        serial_printf("[rom] %a: ROM file '%a' is not here\n", devspec_devs[dev].name, ref);
        return FALSE;
    }
    serial_printf("[rom] %a: %a\n", devspec_devs[dev].name, out);
    return TRUE;
}

BOOLEAN setup_sysrom_host_path(char *out, UINTN cap)
{
    const setup_cfg_t *c = setup_cfg_get();
    if (!c || !c->sysrom_ref[0]) return FALSE;
    if (EFI_ERROR(fs_ref_host_path(c->sysrom_ref, out, cap))) {
        serial_printf("[rom] system BIOS file '%a' is not here\n", c->sysrom_ref);
        return FALSE;
    }
    return TRUE;
}

/* ================================================================== */
/* §in-sink — where each host keyboard / mouse goes (DESIGN-P4-CLASS U7) */
/* ================================================================== */
/* A guest USB port carries a host keyboard (mouse) when Onboard USB is on, the
 * port is a keyboard (mouse) port and Main ▶ Host USB lets keyboards (mice) go
 * to USB. */
int setup_usb_ports(const setup_cfg_t *c)
{
    const machine_def_t *md = machine_def(c->machine);
    if (md && md->bus != MACHINE_BUS_PCI) return 0;
    return md && md->chipset == MACHINE_CHIPSET_I845_ICH2 ? 4 : 2;
}

/* §virtio-opt — the VirtIO devices are there: the switch is on and the board has PCI. */
BOOLEAN setup_virtio_on(const setup_cfg_t *c)
{
    const machine_def_t *md = machine_def(c->machine);
    return c->virtio && (!md || md->bus == MACHINE_BUS_PCI);
}

/* §stor-ctl — Machine ▶ Storage Controllers (setup_cfg.h). */
BOOLEAN setup_ide_channel_on(const setup_cfg_t *c, int ch)
{
    return ch == 0 ? c->ide_channels != SETUP_IDE_OFF : c->ide_channels == SETUP_IDE_BOTH;
}
int setup_virtio_blk_count(const setup_cfg_t *c)  { return setup_virtio_on(c) ? c->virtio_blk_n  : 0; }
BOOLEAN setup_ivshmem_on(const setup_cfg_t *c)
{
    const machine_def_t *md = c ? machine_def(c->machine) : NULL;
    return c && c->ivshmem && (!md || md->bus == MACHINE_BUS_PCI);
}
int setup_virtio_scsi_count(const setup_cfg_t *c) { return setup_virtio_on(c) ? c->virtio_scsi_n : 0; }
BOOLEAN setup_storage_pos_live(const setup_cfg_t *c, int pos)
{
    if (pos >= IDE_PRIMARY_MASTER && pos <= IDE_SECONDARY_SLAVE)
        return setup_ide_channel_on(c, pos >= IDE_SECONDARY_MASTER);
    if (TOPO_POS_IS_VIRTIO(pos)) return TOPO_POS_VIRTIO_INDEX(pos) < setup_virtio_blk_count(c);
    if (TOPO_POS_IS_VSCSI(pos))  return TOPO_POS_VSCSI_INDEX(pos)  < setup_virtio_scsi_count(c);
    return TRUE;
}

BOOLEAN setup_usb_port_live(const setup_cfg_t *c, int p)
{
    if (p < 0 || p >= SETUP_USB_PORTS) return FALSE;
    if (p >= 4) return c->usb2_card && setup_usb_ports(c) > 0;   /* the card needs a PCI board */
    return c->usb_controller && p < setup_usb_ports(c);
}

BOOLEAN setup_usb_port_input(const setup_cfg_t *c, int p, int mouse)
{
    if (!setup_usb_port_live(c, p)) return 0;
    return c->usb_port[p] == (mouse ? SETUP_USB_MOUSE : SETUP_USB_KEYBOARD);
}

/* The (auto) owner of a role: the first USB port of that role set to (auto),
 * else PS/2 when its own pick is (auto), else nobody. */
static UINT8 auto_sink(const setup_cfg_t *c, int mouse)
{
    for (int p = 0; p < SETUP_USB_PORTS; p++)
        if (setup_usb_port_input(c, p, mouse) && !c->usb_port_dev[p][0]) return (UINT8)(INPUT_SINK_USB1 + p);
    const char *ps2 = mouse ? c->ps2_mouse_dev : c->ps2_kbd_dev;
    return ps2[0] ? INPUT_SINK_HOST : INPUT_SINK_PS2;
}

/* One thing plugged in by USB is several input devices (a mouse and its macro keys …): the pick is all of them. */
static BOOLEAN same_input(const char *pick, const char *id, BOOLEAN is_usb)
{
    return !strcmp(pick, id) || (is_usb && strlen(pick) > 9 && pick[9] == ':' && strncmp(pick, "0000", 4) && !strncmp(pick, id, 10));
}

/* A device picked by name goes there (a USB port first — Setup keeps one name in
 * one place); any other device goes to the (auto) owner — PS/2 only if it may
 * take it (a USB device needs «USB Keyboard as PS/2»). */
UINT8 setup_input_sink(const setup_cfg_t *c, const char *id, BOOLEAN is_usb, int mouse)
{
    for (int p = 0; p < SETUP_USB_PORTS; p++)
        if (setup_usb_port_input(c, p, mouse) && c->usb_port_dev[p][0] && same_input(c->usb_port_dev[p], id, is_usb))
            return (UINT8)(INPUT_SINK_USB1 + p);
    BOOLEAN usb_ok = mouse ? c->usb_mouse_ps2 : c->usb_kbd_ps2;
    const char *ps2 = mouse ? c->ps2_mouse_dev : c->ps2_kbd_dev;
    if (ps2[0] && same_input(ps2, id, is_usb)) return (is_usb && !usb_ok) ? INPUT_SINK_HOST : INPUT_SINK_PS2;
    /* named elsewhere but not here (another USB port's or PS/2's pick) → only (auto) */
    for (int p = 0; p < SETUP_USB_PORTS; p++)
        if (setup_usb_port_input(c, p, mouse) && c->usb_port_dev[p][0] && same_input(c->usb_port_dev[p], id, is_usb))
            return INPUT_SINK_HOST;
    UINT8 s = auto_sink(c, mouse);
    if (s == INPUT_SINK_PS2 && is_usb && !usb_ok) return INPUT_SINK_HOST;
    return s;
}

/* What a source with no device of its own (the SDL window, the test harness)
 * feeds: the (auto) owner — or, when nothing is (auto), the PS/2 / USB pick. */
UINT8 setup_input_default_sink(const setup_cfg_t *c, int mouse)
{
    UINT8 s = auto_sink(c, mouse);
    if (s != INPUT_SINK_HOST) return s;
    const char *ps2 = mouse ? c->ps2_mouse_dev : c->ps2_kbd_dev;
    if (ps2[0]) return INPUT_SINK_PS2;
    for (int p = 0; p < SETUP_USB_PORTS; p++) if (setup_usb_port_input(c, p, mouse)) return (UINT8)(INPUT_SINK_USB1 + p);
    return INPUT_SINK_PS2;
}
