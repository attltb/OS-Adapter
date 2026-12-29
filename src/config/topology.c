/*
 * Guest disk topology loader — see topology.h.
 */

#include <string.h>
#include "config/setup_cfg.h"
#include "guest/disk/topology.h"
#include "ini.h"
#include "fs/meta.h"
#include "tools/serial.h"

/* Singleton lives near the top so topology_save (further below) can
 * sync into it without forward declarations. */
static topology_t  g_topo;
static BOOLEAN     g_topo_inited;

/* ================================================================== */
/* Small utilities                                                     */
/* ================================================================== */

/* Copy up to dst_sz-1 chars from src into dst, always NUL-terminating.
 * Returns TRUE if src fit, FALSE if truncated. */
static BOOLEAN str_copy(char *dst, UINTN dst_sz, const char *src)
{
    if (dst_sz == 0) return FALSE;
    UINTN i = 0;
    while (src[i] && i + 1 < dst_sz) { dst[i] = src[i]; i++; }
    dst[i] = '\0';
    return src[i] == '\0';
}

static BOOLEAN eq_ci(const char *a, const char *b)
{
    return ini_streq_ci(a, b);
}

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

static BOOLEAN parse_hex_byte(const char *p, UINT8 *out)
{
    int hi = hex_val(p[0]);
    int lo = hex_val(p[1]);
    if (hi < 0 || lo < 0) return FALSE;
    *out = (UINT8)((hi << 4) | lo);
    return TRUE;
}

static BOOLEAN parse_hex32_exact(const char *s, UINT32 *out)
{
    UINT32 v = 0;
    UINTN  n = 0;
    for (; s[n]; n++) {
        int d = hex_val(s[n]);
        if (d < 0) return FALSE;
        v = (v << 4) | (UINT32)d;
    }
    if (n == 0 || n > 8) return FALSE;
    *out = v;
    return TRUE;
}

/* Parse a GPT GUID "XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX" into on-disk
 * mixed-endian form (fields 1-3 LE, fields 4-5 BE). */
static BOOLEAN parse_guid_text(const char *p, UINT8 out[16])
{
    static const int group_bytes[5] = { 4, 2, 2, 2, 6 };
    static const BOOLEAN le[5]      = { TRUE, TRUE, TRUE, FALSE, FALSE };
    UINT8 buf[16];
    UINTN pos = 0;

    for (int g = 0; g < 5; g++) {
        if (g > 0) {
            if (*p != '-') return FALSE;
            p++;
        }
        UINT8 tmp[8];
        for (int i = 0; i < group_bytes[g]; i++) {
            if (!parse_hex_byte(p, &tmp[i])) return FALSE;
            p += 2;
        }
        if (le[g])
            for (int i = group_bytes[g] - 1; i >= 0; i--) buf[pos++] = tmp[i];
        else
            for (int i = 0; i < group_bytes[g]; i++) buf[pos++] = tmp[i];
    }
    if (*p != '\0') return FALSE;

    for (int i = 0; i < 16; i++) out[i] = buf[i];
    return TRUE;
}

/* ================================================================== */
/* Enum ↔ string maps                                                  */
/* ================================================================== */

static const struct { const char *name; fdd_type_t v; } fdd_type_tbl[] = {
    { "none",  FDD_TYPE_NONE  },
    { "360K",  FDD_TYPE_360K  },
    { "1.2M",  FDD_TYPE_1_2M  },
    { "720K",  FDD_TYPE_720K  },
    { "1.44M", FDD_TYPE_1_44M },
    { "2.88M", FDD_TYPE_2_88M },
};

static BOOLEAN parse_fdd_type(const char *s, fdd_type_t *out)
{
    for (UINTN i = 0; i < sizeof(fdd_type_tbl)/sizeof(fdd_type_tbl[0]); i++) {
        if (eq_ci(s, fdd_type_tbl[i].name)) {
            *out = fdd_type_tbl[i].v;
            return TRUE;
        }
    }
    return FALSE;
}

static const char *fdd_type_name(fdd_type_t t)
{
    for (UINTN i = 0; i < sizeof(fdd_type_tbl)/sizeof(fdd_type_tbl[0]); i++)
        if (fdd_type_tbl[i].v == t) return fdd_type_tbl[i].name;
    return "none";
}

static const struct { const char *name; ide_position_t v; } ide_tbl[] = {
    { "primary_master",   IDE_PRIMARY_MASTER   },
    { "primary_slave",    IDE_PRIMARY_SLAVE    },
    { "secondary_master", IDE_SECONDARY_MASTER },
    { "secondary_slave",  IDE_SECONDARY_SLAVE  },
    { "usb_port1",        TOPO_POS_USB_PORT1   },   /* §usb-msc — HDD slots only */
    { "usb_port2",        TOPO_POS_USB_PORT2   },
    { "usb_port3",        TOPO_POS_USB_PORT3   },
    { "usb_port4",        TOPO_POS_USB_PORT4   },
    { "usb_port5",        TOPO_POS_USB_PORT5   },   /* §7A E1 — the USB 2.0 card */
    { "usb_port6",        TOPO_POS_USB_PORT6   },
    { "usb_port7",        TOPO_POS_USB_PORT7   },
    { "usb_port8",        TOPO_POS_USB_PORT8   },
    { "virtio_blk1",      TOPO_POS_VIRTIO_BLK1 },   /* §virtio-blk — HDD slots only (a PCI device, not an IDE position) */
    { "virtio_blk2",      TOPO_POS_VIRTIO_BLK2 },
    { "virtio_blk3",      TOPO_POS_VIRTIO_BLK3 },
    { "virtio_blk4",      TOPO_POS_VIRTIO_BLK4 },
    { "virtio_scsi1",     TOPO_POS_VSCSI1      },   /* §virtio-scsi — HDD or CD slots */
    { "virtio_scsi2",     TOPO_POS_VSCSI2      },
    { "virtio_scsi3",     TOPO_POS_VSCSI3      },
    { "virtio_scsi4",     TOPO_POS_VSCSI4      },
};

static BOOLEAN parse_ide_pos(const char *s, ide_position_t *out)
{
    for (UINTN i = 0; i < sizeof(ide_tbl)/sizeof(ide_tbl[0]); i++) {
        if (eq_ci(s, ide_tbl[i].name)) {
            *out = ide_tbl[i].v;
            return TRUE;
        }
    }
    return FALSE;
}

static const char *ide_pos_name(ide_position_t p)
{
    for (UINTN i = 0; i < sizeof(ide_tbl)/sizeof(ide_tbl[0]); i++)
        if (ide_tbl[i].v == p) return ide_tbl[i].name;
    return "primary_master";
}

/* ================================================================== */
/* Defaults                                                            */
/* ================================================================== */

void topology_set_defaults(topology_t *t)
{
    /* Zero everything first */
    UINT8 *z = (UINT8 *)t;
    for (UINTN i = 0; i < sizeof(*t); i++) z[i] = 0;

    /* FDD: A = 1.44M, B = none */
    t->fdd[0].type = FDD_TYPE_1_44M;
    t->fdd[1].type = FDD_TYPE_NONE;

    /* CD: one slot at secondary master */
    t->cd[0].present = TRUE;
    t->cd[0].ide     = IDE_SECONDARY_MASTER;
    t->cd[0].type    = CD_TYPE_CD;

    /* HDD: none.  A hard disk slot without a disk is not a thing (§hdd-needs-disk,
     * 2026-11-18 user) — Setup (or the experiment ini · the Manager) adds one at
     * Primary Master together with its image file or passthrough disk
     * (docs/platform/DESIGN-GUEST-DISK.md).  Was «an empty HDD slot at primary
     * master», which F9 (Load Defaults) showed as HDD + (empty). */
}

/* ================================================================== */
/* Parser callback                                                     */
/* ================================================================== */

/* Match "<prefix>.<tail>" where prefix is a literal string and tail is
 * a single character returned via *tail_out.  Returns TRUE on match. */
static BOOLEAN section_indexed(const char *section, const char *prefix,
                               const char **tail_out)
{
    UINTN i = 0;
    while (prefix[i]) {
        char a = section[i], b = prefix[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b) return FALSE;
        i++;
    }
    if (section[i] != '.') return FALSE;
    *tail_out = section + i + 1;
    return TRUE;
}

static BOOLEAN section_index_num(const char *tail, UINTN max, UINTN *idx_out)
{
    if (tail[0] < '0' || tail[0] > '9' || tail[1] != '\0') return FALSE;
    UINTN v = (UINTN)(tail[0] - '0');
    if (v >= max) return FALSE;
    *idx_out = v;
    return TRUE;
}

static EFI_STATUS cb(const char *section, const char *key,
                     const char *value, void *ctx)
{
    topology_t *t = (topology_t *)ctx;
    const char *tail;

    /* [fdd.a] / [fdd.b] */
    if (section_indexed(section, "fdd", &tail)) {
        UINTN idx;
        if (tail[0] >= 'a' && tail[0] <= 'z' && tail[1] == '\0')
            idx = (UINTN)(tail[0] - 'a');
        else if (tail[0] >= 'A' && tail[0] <= 'Z' && tail[1] == '\0')
            idx = (UINTN)(tail[0] - 'A');
        else {
            serial_printf("topology: bad fdd section '%s'\n", section);
            return EFI_INVALID_PARAMETER;
        }
        if (idx >= TOPO_MAX_FDD) {
            serial_printf("topology: fdd.%s exceeds TOPO_MAX_FDD\n", tail);
            return EFI_INVALID_PARAMETER;
        }
        fdd_slot_t *s = &t->fdd[idx];
        if (eq_ci(key, "type")) {
            if (!parse_fdd_type(value, &s->type)) {
                serial_printf("topology: fdd.%s: bad type '%s'\n", tail, value);
                return EFI_INVALID_PARAMETER;
            }
        } else if (eq_ci(key, "image")) {
            if (!str_copy(s->image, sizeof(s->image), value))
                return EFI_INVALID_PARAMETER;
        } else if (eq_ci(key, "last")) {
            if (!str_copy(s->last, sizeof(s->last), value))
                return EFI_INVALID_PARAMETER;
        } else {
            serial_printf("topology: fdd.%s: unknown key '%s'\n", tail, key);
        }
        return EFI_SUCCESS;
    }

    /* [cd.N] */
    if (section_indexed(section, "cd", &tail)) {
        UINTN idx;
        if (!section_index_num(tail, TOPO_MAX_CD, &idx)) {
            serial_printf("topology: bad cd section '%s'\n", section);
            return EFI_INVALID_PARAMETER;
        }
        cd_slot_t *s = &t->cd[idx];
        s->present = TRUE;    /* section presence ⇒ slot present */
        if (eq_ci(key, "present")) {
            /* `present = no` — a slot the defaults declare that the user
             * removed; without it the merge-on-load would bring it back. */
            if (eq_ci(value, "no") || eq_ci(value, "off") || eq_ci(value, "0"))
                for (UINTN k = 0; k < sizeof *s; k++) ((UINT8 *)s)[k] = 0;
        } else if (eq_ci(key, "ide")) {
            if (!parse_ide_pos(value, &s->ide)) {
                serial_printf("topology: cd.%d: bad ide '%s'\n",
                              (INT64)idx, value);
                return EFI_INVALID_PARAMETER;
            }
        } else if (eq_ci(key, "type")) {
            if      (eq_ci(value, "cd"))     s->type = CD_TYPE_CD;
            else if (eq_ci(value, "dvd"))    s->type = CD_TYPE_DVD;
            else if (eq_ci(value, "writer")) s->type = CD_TYPE_WRITER;
            else {
                serial_printf("topology: cd.%d: bad type '%s' (cd|dvd|writer)\n", (INT64)idx, value);
                return EFI_INVALID_PARAMETER;
            }
        } else if (eq_ci(key, "media")) {
            s->none = eq_ci(value, "none");
        } else if (eq_ci(key, "image")) {
            if (!str_copy(s->image, sizeof(s->image), value))
                return EFI_INVALID_PARAMETER;
        } else if (eq_ci(key, "last")) {
            if (!str_copy(s->last, sizeof(s->last), value))
                return EFI_INVALID_PARAMETER;
        } else {
            serial_printf("topology: cd.%d: unknown key '%s'\n",
                          (INT64)idx, key);
        }
        return EFI_SUCCESS;
    }

    /* [hdd.N] */
    if (section_indexed(section, "hdd", &tail)) {
        UINTN idx;
        if (!section_index_num(tail, TOPO_MAX_HDD, &idx)) {
            serial_printf("topology: bad hdd section '%s'\n", section);
            return EFI_INVALID_PARAMETER;
        }
        hdd_slot_t *s = &t->hdd[idx];
        s->present = TRUE;
        if (eq_ci(key, "present")) {
            if (eq_ci(value, "no") || eq_ci(value, "off") || eq_ci(value, "0"))
                for (UINTN k = 0; k < sizeof *s; k++) ((UINT8 *)s)[k] = 0;
        } else if (eq_ci(key, "ide")) {
            if (!parse_ide_pos(value, &s->ide)) {
                serial_printf("topology: hdd.%d: bad ide '%s'\n",
                              (INT64)idx, value);
                return EFI_INVALID_PARAMETER;
            }
        } else if (eq_ci(key, "image")) {
            /* A whole image file, a pool name ($OSA_POOL) or a volume ref (DESIGN-INSTALL-LAYOUT.md). */
            UINTN n = 0;
            while (value[n] && n + 1 < sizeof s->image) {
                s->image[n] = value[n]; n++;
            }
            s->image[n] = '\0';
            if (value[n] || n == 0) {
                serial_printf("topology: hdd.%d: bad image path '%s'\n",
                              (INT64)idx, value);
                s->image[0] = '\0';
                return EFI_INVALID_PARAMETER;
            }
            s->id_type = HDD_IDENTITY_IMAGE;
        } else if (eq_ci(key, "disk") || eq_ci(key, "identity_gpt")) {
            /* The retired «region of our boot disk» references (/DISKMAP.INI
             * id · OS Adapter instance GUID).  Say so instead of «unknown key»:
             * the slot would otherwise come up empty with no reason given. */
            serial_printf("topology: hdd.%d: '%s' is retired — a guest disk is an"
                          " image file (`image =`) or a passthrough disk"
                          " (DESIGN-GUEST-DISK.md); slot left empty\n",
                          (INT64)idx, key);
        } else if (eq_ci(key, "identity_gpt_disk")) {
            if (!parse_guid_text(value, s->gpt_disk_guid)) {
                serial_printf("topology: hdd.%d: bad GPT disk GUID\n", (INT64)idx);
                return EFI_INVALID_PARAMETER;
            }
            s->id_type = HDD_IDENTITY_GPT_DISK;
        } else if (eq_ci(key, "identity_mbr")) {
            if (!parse_hex32_exact(value, &s->mbr_disk_signature)) {
                serial_printf("topology: hdd.%d: bad MBR signature\n",
                              (INT64)idx);
                return EFI_INVALID_PARAMETER;
            }
            if (s->id_type == HDD_IDENTITY_NONE) s->id_type = HDD_IDENTITY_MBR;
        } else if (eq_ci(key, "identity_volser")) {
            if (!parse_hex32_exact(value, &s->mbr_volser)) {
                serial_printf("topology: hdd.%d: bad volume serial\n",
                              (INT64)idx);
                return EFI_INVALID_PARAMETER;
            }
            if (s->id_type == HDD_IDENTITY_NONE) s->id_type = HDD_IDENTITY_MBR;
        } else {
            serial_printf("topology: hdd.%d: unknown key '%s'\n",
                          (INT64)idx, key);
        }
        return EFI_SUCCESS;
    }

    serial_printf("topology: unknown section '[%s]'\n", section);
    return EFI_SUCCESS;  /* forward-compatibility: skip unknown sections */
}

/* ================================================================== */
/* Load                                                                */
/* ================================================================== */

/* Buffer sized for a well-beyond-plausible /TOPOLOGY.INI.  Static
 * because the EFI stack is small and this module is single-instance. */
#define TOPO_INI_MAX  8192

static char g_ini_buf[TOPO_INI_MAX];

const char *cd_type_label(cd_type_t t)
{
    return t == CD_TYPE_WRITER ? "CD/DVD Writer" : t == CD_TYPE_DVD ? "DVD-ROM" : "CD-ROM";
}

static EFI_STATUS read_path(topology_t *t, const char *path);

static EFI_STATUS load_path(topology_t *t, const char *path)
{
    EFI_STATUS st = read_path(t, path);
    if (!t) return st;
    const setup_cfg_t *c = setup_cfg_get();              /* a file from before the types: what the machine's one setting said */
    const cd_type_t old = c && c->cd_model_old != CD_TYPE_UNSET ? (cd_type_t)c->cd_model_old : CD_TYPE_CD;
    for (UINTN i = 0; i < TOPO_MAX_CD; i++)
        if (t->cd[i].present && t->cd[i].type == CD_TYPE_UNSET) t->cd[i].type = old;
    return st;
}

static EFI_STATUS read_path(topology_t *t, const char *path)
{
    if (!t) return EFI_INVALID_PARAMETER;

    topology_set_defaults(t);
    for (UINTN i = 0; i < TOPO_MAX_CD; i++) t->cd[i].type = CD_TYPE_UNSET;

    UINTN n = 0;
    EFI_STATUS st = meta_read_file(path, g_ini_buf,
                                   sizeof(g_ini_buf) - 1, &n);
    if (st == EFI_NOT_FOUND) {
        serial_printf("topology: %s not present — using defaults\n", path);
        return EFI_SUCCESS;
    }
    if (EFI_ERROR(st)) {
        serial_printf("topology: meta_read_file %s failed: %d\n",
                      path, (INT64)st);
        return st;
    }
    if (n >= sizeof(g_ini_buf)) {
        serial_printf("topology: %s exceeds buffer\n", path);
        return EFI_BUFFER_TOO_SMALL;
    }
    g_ini_buf[n] = '\0';

    /* Merge semantics — INI sections add or override individual slots
     * without erasing defaults.  A slot not named in the INI keeps
     * whatever topology_set_defaults() gave it (e.g. the default CD at
     * secondary master survives even when the INI only declares extra
     * HDDs).  Removing a default slot requires rewriting the full
     * TOPOLOGY.INI via topology_save() — the hypervisor settings UI
     * will be that single writer. */
    return ini_parse(g_ini_buf, n, cb, t);
}

EFI_STATUS topology_load(topology_t *t)
{
    return load_path(t, "/TOPOLOGY.INI");
}

/* ================================================================== */
/* Save                                                                */
/* ================================================================== */

/* Tiny stream writer into g_ini_buf.  Returns FALSE on overflow. */
typedef struct { UINTN off; } buf_w_t;

static BOOLEAN w_puts(buf_w_t *w, const char *s)
{
    while (*s) {
        if (w->off + 1 >= sizeof(g_ini_buf)) return FALSE;
        g_ini_buf[w->off++] = *s++;
    }
    return TRUE;
}

static BOOLEAN w_hex32(buf_w_t *w, UINT32 v)
{
    static const char hex[] = "0123456789ABCDEF";
    char buf[9];
    for (int i = 7; i >= 0; i--) { buf[i] = hex[v & 0xF]; v >>= 4; }
    buf[8] = '\0';
    return w_puts(w, buf);
}

static BOOLEAN w_guid_text(buf_w_t *w, const UINT8 g[16])
{
    /* Emit canonical text form from on-disk mixed-endian bytes:
     *   fields 1-3 are little-endian (reverse), fields 4-5 big-endian. */
    static const char hex[] = "0123456789ABCDEF";
    char out[37];
    int o = 0;
    /* Field 1: bytes 0..3 LE → reverse */
    for (int i = 3; i >= 0; i--) { out[o++] = hex[g[i] >> 4]; out[o++] = hex[g[i] & 0xF]; }
    out[o++] = '-';
    for (int i = 5; i >= 4; i--) { out[o++] = hex[g[i] >> 4]; out[o++] = hex[g[i] & 0xF]; }
    out[o++] = '-';
    for (int i = 7; i >= 6; i--) { out[o++] = hex[g[i] >> 4]; out[o++] = hex[g[i] & 0xF]; }
    out[o++] = '-';
    for (int i = 8; i <= 9; i++)  { out[o++] = hex[g[i] >> 4]; out[o++] = hex[g[i] & 0xF]; }
    out[o++] = '-';
    for (int i = 10; i <= 15; i++) { out[o++] = hex[g[i] >> 4]; out[o++] = hex[g[i] & 0xF]; }
    out[o]   = '\0';
    return w_puts(w, out);
}

/* Serialise `t` to /TOPOLOGY.INI — the file only; the live singleton is untouched. */
static EFI_STATUS write_ini(const topology_t *t)
{
    if (!t) return EFI_INVALID_PARAMETER;

    buf_w_t w = { 0 };
    BOOLEAN ok = TRUE;

    ok &= w_puts(&w,
        "; OS Adapter guest disk topology — edited by the settings UI or,\n"
        "; as a fallback, by hand.  Topology changes take effect on reboot;\n"
        "; media-only (image load/unload, USB insert) applies immediately.\n\n");

    /* FDD */
    for (UINTN i = 0; i < TOPO_MAX_FDD && ok; i++) {
        const fdd_slot_t *s = &t->fdd[i];
        ok &= w_puts(&w, "[fdd.");
        { char c = (char)('a' + i); char buf[2] = { c, '\0' }; ok &= w_puts(&w, buf); }
        ok &= w_puts(&w, "]\ntype  = ");
        ok &= w_puts(&w, fdd_type_name(s->type));
        ok &= w_puts(&w, "\nimage = ");
        ok &= w_puts(&w, s->image);
        if (s->last[0]) {
            ok &= w_puts(&w, "\nlast  = ");
            ok &= w_puts(&w, s->last);
        }
        ok &= w_puts(&w, "\n\n");
    }

    /* A slot topology_set_defaults declares but this topology does not have
     * is written as `present = no`: load merges over the defaults, so silence
     * would bring it back (Setup → Storage → «(none)» on Secondary Master). */
    topology_t dflt;
    topology_set_defaults(&dflt);

    /* CD */
    for (UINTN i = 0; i < TOPO_MAX_CD && ok; i++) {
        const cd_slot_t *s = &t->cd[i];
        if (!s->present && dflt.cd[i].present) {
            ok &= w_puts(&w, "[cd.");
            { char c = (char)('0' + i); char buf[2] = { c, '\0' }; ok &= w_puts(&w, buf); }
            ok &= w_puts(&w, "]\npresent = no\n\n");
        }
        if (!s->present) continue;
        ok &= w_puts(&w, "[cd.");
        { char c = (char)('0' + i); char buf[2] = { c, '\0' }; ok &= w_puts(&w, buf); }
        ok &= w_puts(&w, "]\nide   = ");
        ok &= w_puts(&w, ide_pos_name(s->ide));
        ok &= w_puts(&w, s->type == CD_TYPE_WRITER ? "\ntype  = writer" : s->type == CD_TYPE_DVD ? "\ntype  = dvd" : "\ntype  = cd");
        if (s->none && !s->image[0]) ok &= w_puts(&w, "\nmedia = none");
        ok &= w_puts(&w, "\nimage = ");
        ok &= w_puts(&w, s->image);
        if (s->last[0]) {
            ok &= w_puts(&w, "\nlast  = ");
            ok &= w_puts(&w, s->last);
        }
        ok &= w_puts(&w, "\n\n");
    }

    /* HDD */
    for (UINTN i = 0; i < TOPO_MAX_HDD && ok; i++) {
        const hdd_slot_t *s = &t->hdd[i];
        if (!s->present && dflt.hdd[i].present) {
            ok &= w_puts(&w, "[hdd.");
            { char c = (char)('0' + i); char buf[2] = { c, '\0' }; ok &= w_puts(&w, buf); }
            ok &= w_puts(&w, "]\npresent = no\n\n");
        }
        if (!s->present) continue;
        ok &= w_puts(&w, "[hdd.");
        { char c = (char)('0' + i); char buf[2] = { c, '\0' }; ok &= w_puts(&w, buf); }
        ok &= w_puts(&w, "]\nide   = ");
        ok &= w_puts(&w, ide_pos_name(s->ide));
        if (s->id_type == HDD_IDENTITY_IMAGE) {
            ok &= w_puts(&w, "\nimage = ");
            ok &= w_puts(&w, s->image);
        } else if (s->id_type == HDD_IDENTITY_GPT_DISK) {
            ok &= w_puts(&w, "\nidentity_gpt_disk = ");
            ok &= w_guid_text(&w, s->gpt_disk_guid);
        } else if (s->id_type == HDD_IDENTITY_MBR) {
            ok &= w_puts(&w, "\nidentity_mbr    = ");
            ok &= w_hex32(&w, s->mbr_disk_signature);
            ok &= w_puts(&w, "\nidentity_volser = ");
            ok &= w_hex32(&w, s->mbr_volser);
        }
        ok &= w_puts(&w, "\n\n");
    }

    if (!ok) {
        serial_print("topology: save buffer overflow\n");
        return EFI_BUFFER_TOO_SMALL;
    }

    return meta_write_file("/TOPOLOGY.INI", g_ini_buf, w.off);
}

EFI_STATUS topology_write_disk(const topology_t *t)
{
    return write_ini(t);
}

/* Media is a live item (DESIGN-SETUP-LAYOUT.md §5): copy what is in each drive
 * from src into dst — only where the two agree on the drive itself.  A slot whose
 * drive differs (FDD type changed, CD slot moved — reboot-only edits not yet
 * saved) keeps dst's media: that insert was deferred to the next boot together
 * with the drive change, so it is saved with it, not ahead of it. */
void topology_copy_media(topology_t *dst, const topology_t *src)
{
    if (!dst || !src) return;
    for (UINTN i = 0; i < TOPO_MAX_FDD; i++) {
        if (dst->fdd[i].type != src->fdd[i].type) continue;
        for (UINTN k = 0; k < TOPO_PATH_MAX; k++) dst->fdd[i].image[k] = src->fdd[i].image[k];
        for (UINTN k = 0; k < TOPO_PATH_MAX; k++) dst->fdd[i].last[k]  = src->fdd[i].last[k];
    }
    for (UINTN i = 0; i < TOPO_MAX_CD; i++) {
        if (!dst->cd[i].present || !src->cd[i].present || dst->cd[i].ide != src->cd[i].ide)
            continue;
        dst->cd[i].none = src->cd[i].none;
        for (UINTN k = 0; k < TOPO_PATH_MAX; k++) dst->cd[i].image[k] = src->cd[i].image[k];
        for (UINTN k = 0; k < TOPO_PATH_MAX; k++) dst->cd[i].last[k]  = src->cd[i].last[k];
    }
}

void topology_copy_usb(topology_t *dst, const topology_t *src)
{
    if (!dst || !src || dst == src) return;
    for (UINTN i = 0; i < TOPO_MAX_HDD; i++)
        if (dst->hdd[i].present && TOPO_POS_IS_USB(dst->hdd[i].ide)) memset(&dst->hdd[i], 0, sizeof dst->hdd[i]);
    for (int pass = 0; pass < 2; pass++)             /* the ones that keep their index first */
        for (UINTN i = 0; i < TOPO_MAX_HDD; i++) {
            const hdd_slot_t *s = &src->hdd[i];
            if (!s->present || !TOPO_POS_IS_USB(s->ide)) continue;
            BOOLEAN done = FALSE;
            for (UINTN k = 0; k < TOPO_MAX_HDD; k++) if (dst->hdd[k].present && dst->hdd[k].ide == s->ide) done = TRUE;
            if (done) continue;
            if (pass == 0) { if (!dst->hdd[i].present) dst->hdd[i] = *s; continue; }
            for (UINTN k = 0; k < TOPO_MAX_HDD; k++) if (!dst->hdd[k].present) { dst->hdd[k] = *s; break; }
        }
}

EFI_STATUS topology_save(const topology_t *t)
{
    EFI_STATUS st = write_ini(t);
    if (EFI_ERROR(st)) return st;

    /* Save commits BOTH to disk AND to the in-memory singleton.  The
     * settings UI re-copies the singleton into its pending workspace on
     * each entry — without this, a save-without-reboot leaves g_topo
     * holding the pre-edit state, so reopening Setup shows stale values
     * even though the new TOPOLOGY.INI is on disk and would apply on
     * the next reboot.  Self-copy guard: caller may pass &g_topo. */
    if (t != &g_topo) {
        UINT8 *dst = (UINT8 *)&g_topo;
        const UINT8 *src = (const UINT8 *)t;
        for (UINTN i = 0; i < sizeof(g_topo); i++) dst[i] = src[i];
    }
    g_topo_inited = TRUE;

    return EFI_SUCCESS;
}

/* ================================================================== */
/* Singleton                                                           */
/* ================================================================== */

/* g_topo / g_topo_inited declared at the top of the file so
 * topology_save above can sync into them. */

const topology_t *topology_get(void)
{
    return g_topo_inited ? &g_topo : NULL;
}

EFI_STATUS topology_set_live(const topology_t *src)
{
    if (!src || !g_topo_inited) return EFI_INVALID_PARAMETER;
    /* Whole-struct sync — see setup_cfg_set_live comment.  RTC 컨벤션:
     * live g_topo 즉시 반영, disk write 는 Save & Exit 의 topology_save 가
     * 담당.  Picker 의 미디어 insert/eject + Setup 의 FDD form-factor /
     * IDE 슬롯 종류 변경이 이 함수로 흐른다. */
    UINT8 *dst = (UINT8 *)&g_topo;
    const UINT8 *s = (const UINT8 *)src;
    for (UINTN i = 0; i < sizeof(g_topo); i++) dst[i] = s[i];
    return EFI_SUCCESS;
}

EFI_STATUS topology_init(void)
{
    EFI_STATUS st = topology_load(&g_topo);
    if (EFI_ERROR(st)) return st;
    g_topo_inited = TRUE;
    return EFI_SUCCESS;
}

/* Factory snapshot — install-time copy at /TOPOLOGY.DEFAULTS.INI.
 * Lazy, identical pattern to boot_cfg_factory_get(). */
static topology_t  g_factory;
static BOOLEAN     g_factory_tried;
static BOOLEAN     g_factory_ok;

const topology_t *topology_factory_get(void)
{
    if (!g_factory_tried) {
        g_factory_tried = TRUE;
        g_factory_ok = (load_path(&g_factory, "/TOPOLOGY.DEFAULTS.INI") == EFI_SUCCESS);
    }
    return g_factory_ok ? &g_factory : NULL;
}

/* ================================================================== */
/* Topology hash — FNV-1a 32-bit                                       */
/* ================================================================== */

static UINT32 fnv1a_step(UINT32 h, const void *data, UINTN n)
{
    const UINT8 *p = (const UINT8 *)data;
    while (n--) {
        h ^= *p++;
        h *= 0x01000193U;   /* FNV prime */
    }
    return h;
}

static UINT32 hash_topo(BOOLEAN with_usb)
{
    if (!g_topo_inited) return 0;

    UINT32 h = 0x811C9DC5U;  /* FNV-1a offset basis */

    for (UINT32 i = 0; i < TOPO_MAX_FDD; i++) {
        UINT8 t = (UINT8)g_topo.fdd[i].type;
        h = fnv1a_step(h, &t, 1);
    }
    for (UINT32 i = 0; i < TOPO_MAX_CD; i++) {
        UINT8 present = g_topo.cd[i].present ? 1 : 0;
        UINT8 ide     = (UINT8)g_topo.cd[i].ide;
        h = fnv1a_step(h, &present, 1);
        if (present)
            h = fnv1a_step(h, &ide, 1);
    }
    for (UINT32 i = 0; i < TOPO_MAX_HDD; i++) {
        const hdd_slot_t *s = &g_topo.hdd[i];
        UINT8 present = s->present && (with_usb || !TOPO_POS_IS_USB(s->ide)) ? 1 : 0;
        UINT8 ide     = (UINT8)s->ide;
        UINT8 idtype  = (UINT8)s->id_type;
        h = fnv1a_step(h, &present, 1);
        if (!present) continue;
        h = fnv1a_step(h, &ide, 1);
        h = fnv1a_step(h, &idtype, 1);
        switch (s->id_type) {
        case HDD_IDENTITY_GPT_DISK:
            h = fnv1a_step(h, s->gpt_disk_guid, 16);
            break;
        case HDD_IDENTITY_MBR:
            h = fnv1a_step(h, &s->mbr_disk_signature, 4);
            h = fnv1a_step(h, &s->mbr_volser, 4);
            break;
        case HDD_IDENTITY_IMAGE:
            /* ★No path bits: where the file lives is the host's business, not
             * the guest's — and the old C: reference this replaces hashed no
             * extra bits either, so a snapshot taken on it still matches. */
        case HDD_IDENTITY_NONE:
        default:
            break;
        }
    }
    return h;
}

/* §usb-live — a disk on a USB port is not part of the machine a snapshot needs: it is plugged and unplugged while the
 * guest runs, and a load shows the guest the difference (usb_ports_after_load).  The second form is what files saved
 * before that carry. */
UINT32 topology_hash(void)          { return hash_topo(FALSE); }
UINT32 topology_hash_with_usb(void) { return hash_topo(TRUE); }

