/*
 * ddc.c — see ddc.h.
 *
 * The bus machine is a port of 86Box device/i2c_gpio.c + mem/i2c_eeprom.c, so agreeing with
 * 86Box on the protocol is not independent evidence.  It computes the (N)ACK at the 8th
 * rising edge, as that code does.  tools/tests/device/ddctest.c prints what a master reads;
 * the EDID fields are judged on the host (the axes have different built-in monitors, so
 * they are compared with one seeded file).
 *
 * Bus state is host-side and not in the snapshot: a load mid-transaction is ended by
 * the master's next START, the only cost being one failed read it would retry.  The EDID
 * is (§host-mon): 'DDC0' / 'DDC1' per card — a save older than that keeps the ini's.
 *
 * 86Box i2c_gpio.c · i2c_eeprom.c: Copyright 2020 RichardG (GPL-2.0-or-later).
 */

#include "guest/vga/ddc.h"
#include "fs/meta.h"
#include "fs/volume.h"
#include <stdio.h>
#include <string.h>
#include "tools/serial.h"
#include "tools/snapshot.h"
#include "host/host_edid.h"

#define DDC_ADDR 0x50u
#define EDID_MAX 256u

#include "config/monitor_model.h"     /* §mon-model — also tools/osa-edid.c (86run gives it to 86Box) */

static UINT8  g_edid[EDID_MAX];
static UINT32 g_mask = 127;     /* the EEPROM rolls over at its size */
static BOOLEAN g_monitor = TRUE; /* FALSE: `none` — nothing on the pins, the address is not ACKed */

static struct {
    BOOLEAN prev_scl, prev_sda, slave_sda, started;
    UINT8   byte, pos;
    UINT8   addr;               /* 0xFF = no slave selected */
    UINT8   mode;               /* 0 write · 1 read · 2 address · |0x80 = in the address ACK */
    UINT8   reg;                /* EEPROM address register */
    BOOLEAN reg_pending;        /* the next written byte is the address */
} b;

static void edid_fix_block(UINT32 off)
{
    UINT8 sum = 0;
    for (UINT32 i = 0; i < 127; i++)
        sum = (UINT8)(sum + g_edid[off + i]);
    g_edid[off + 127] = (UINT8)(0u - sum);
}

/* ---- snapshot: the monitor (§host-mon) ---- */
typedef struct { UINT8 monitor, mask, pad[2]; UINT8 edid[EDID_MAX]; } dsnap_t;
static UINT32 snap_size(void) { return (UINT32)sizeof(dsnap_t); }
static void snap_save(void *buf)
{
    dsnap_t s;
    memset(&s, 0, sizeof s);
    s.monitor = g_monitor ? 1 : 0; s.mask = (UINT8)g_mask;
    memcpy(s.edid, g_edid, EDID_MAX);
    memcpy(buf, &s, sizeof s);
}
static EFI_STATUS snap_load(const void *buf, UINT32 size)
{
    dsnap_t s;
    if (size != sizeof s) return EFI_COMPROMISED_DATA;
    memcpy(&s, buf, sizeof s);
    if (s.mask != 127 && s.mask != 255) return EFI_COMPROMISED_DATA;
    g_monitor = s.monitor != 0; g_mask = s.mask;
    memcpy(g_edid, s.edid, EDID_MAX);
    {
        char nm[14] = "";
        for (UINT32 p = 54; p < 126; p += 18)
            if (!g_edid[p] && !g_edid[p + 1] && g_edid[p + 3] == 0xFC) {
                UINT32 k = 0;
                for (; k < 13 && g_edid[p + 5 + k] != 0x0A; k++) nm[k] = (char)g_edid[p + 5 + k];
                nm[k] = 0;
            }
        serial_printf("[DDC] monitor from the snapshot: %a\n", g_monitor ? nm : "(none - no DDC)");
    }
    return EFI_SUCCESS;
}
#ifndef VGA_CARD_IDX
#define VGA_CARD_IDX 0
#endif
static snapshot_device_ops_t k_snap = {
    .name = VGA_CARD_IDX ? "ddc1" : "ddc0",
    .magic = VGA_CARD_IDX ? 0x31434444u : 0x30434444u,      /* 'DDC1' · 'DDC0' */
    .version = 1, .size = snap_size, .save = snap_save, .load = snap_load,
};

void ddc_init(const char *edid_path, UINT32 guest_mon, UINT16 max_w, UINT16 max_h)
{
    UINTN got = 0;
    snapshot_register(&k_snap);
    for (UINT32 i = 0; i < EDID_MAX; i++)
        g_edid[i] = 0;
    INT32 model = monitor_model_find(edid_path);
    if (model == MONITOR_FIND_HOST) {                   /* §host-mon — the host monitor, fitted to the card */
        static UINT8 h[EDID_MAX];
        static char nm[32];
        UINT16 w = 0, hh = 0;
        if (host_monitor_edid(guest_mon, h, NULL, nm, sizeof nm) && monitor_fit_edid(h, max_w, max_h, g_edid, &w, &hh)) {
            g_mask = 127;
            g_monitor = TRUE;
            serial_printf("[DDC] monitor = host monitor '%a' · preferred %ux%u (card up to %ux%u)\n", nm,
                          (UINT64)w, (UINT64)hh, (UINT64)max_w, (UINT64)max_h);
            goto bus;
        }
        serial_printf("[DDC] monitor_edid = host: %a — the default model\n",
                      nm[0] ? "its EDID has no preferred timing" : "no host monitor with an EDID for this guest monitor");
        for (UINT32 i = 0; i < EDID_MAX; i++) g_edid[i] = 0;
        model = monitor_model_find(MONITOR_MODEL_DEFAULT);
    }
    if (model == MONITOR_FIND_FILE) {
        static UINT8 file[EDID_MAX + 1];
        EFI_STATUS st;
        int is_ref = 0;
        for (const char *q = edid_path; q[0] && q[1]; q++) if (q[0] == ':' && q[1] == '/') { is_ref = 1; break; }
        if (is_ref) {                                   /* §mon-model — Setup's Picker: a volume reference */
            static char hp[1024];
            st = fs_ref_host_path(edid_path, hp, sizeof hp);
            if (!EFI_ERROR(st)) {
                FILE *f = fopen(hp, "rb");
                if (f) { got = fread(file, 1, sizeof file, f); fclose(f); }
                else st = EFI_NOT_FOUND;
            }
        } else
            st = meta_read_file(edid_path, file, sizeof file, &got);   /* an older ini: a path on the machine folder */
        if (EFI_ERROR(st) || got == 0 || got > EDID_MAX) {
            serial_printf("[DDC] monitor_edid '%s': unusable (status %x, %d bytes; 1-256 wanted) — the default model\n",
                          edid_path, (UINT64)st, (UINT64)got);
            got = 0;
        } else {
            for (UINTN i = 0; i < got; i++)
                g_edid[i] = file[i];
        }
    }
    if (got) {
        /* Short files pad to a block and checksums are repaired, as 86Box's Custom EDID does. */
        UINT32 size = got <= 128 ? 128u : 256u;
        edid_fix_block(0);
        if (size == 256) edid_fix_block(128);
        g_mask = size - 1u;
        g_monitor = TRUE;
        serial_printf("[DDC] monitor EDID from '%s', %d bytes\n", edid_path, (UINT64)size);
    } else {
        if (model < 0) model = monitor_model_find(MONITOR_MODEL_DEFAULT);
        g_monitor = monitor_model_edid((UINT32)model, g_edid);    /* FALSE = `none` */
        g_mask = 127;
        if (g_monitor) serial_printf("[DDC] monitor %s\n", monitor_model_at((UINT32)model)->name);
    }
bus:
    b.prev_scl = b.prev_sda = b.slave_sda = TRUE;
    b.started = FALSE;
    b.addr = 0xFF;
    if (!g_monitor)
        serial_print("[DDC] no monitor on the pins (monitor_edid = none)\n");
}

static BOOLEAN slave_write(UINT8 v)
{
    if (b.reg_pending) {
        b.reg = (UINT8)(v & g_mask);
        b.reg_pending = FALSE;
        return TRUE;
    }
    b.reg = (UINT8)((b.reg + 1u) & g_mask);
    return FALSE;                        /* read-only part: data is not ACKed */
}

static UINT8 slave_read(void)
{
    UINT8 v = g_edid[b.reg & g_mask];
    b.reg = (UINT8)((b.reg + 1u) & g_mask);
    return v;
}

void ddc_lines(BOOLEAN scl, BOOLEAN sda)
{
    scl = scl != 0; sda = sda != 0;
    if (b.prev_scl && scl) {
        if (b.prev_sda && !sda) {        /* START */
            b.started = TRUE; b.pos = 0; b.addr = 0xFF; b.mode = 2; b.slave_sda = TRUE;
        } else if (!b.prev_sda && sda) { /* STOP */
            b.started = FALSE; b.addr = 0xFF; b.slave_sda = TRUE; b.reg_pending = FALSE;
        }
    } else if (!b.prev_scl && scl && b.started) {
        if (b.pos++ < 8) {
            if (b.mode == 1) {
                b.slave_sda = (b.byte & 0x80) != 0;
                b.byte = (UINT8)(b.byte << 1);
            } else {
                b.byte = (UINT8)((b.byte << 1) | (sda ? 1 : 0));
            }
        }
        if (b.pos == 8) {
            if (b.mode == 2) {
                b.addr = (UINT8)(b.byte >> 1);
                b.mode = b.byte & 1;
                BOOLEAN ack = g_monitor && b.addr == DDC_ADDR;
                b.slave_sda = !ack;
                if (ack && !b.mode) b.reg_pending = TRUE;
                if (ack && b.mode)  b.byte = slave_read();
                b.mode |= 0x80;
            } else if (b.mode == 0) {
                b.slave_sda = !(b.addr == DDC_ADDR && slave_write(b.byte));
            }
        } else if (b.pos == 9) {
            if (b.mode == 1) {
                if (!sda)                /* master ACKed: it wants another */
                    b.byte = slave_read();
            } else {
                b.mode &= 1;
            }
            b.pos = 0;
        }
    } else if (b.prev_scl && !scl && b.pos != 8) {
        b.slave_sda = TRUE;
    }
    b.prev_scl = scl;
    b.prev_sda = sda;
}

BOOLEAN ddc_scl_in(void) { return b.prev_scl; }
UINT8   ddc_edid_byte(UINT32 i) { return (g_monitor && i <= g_mask) ? g_edid[i] : 0; }
BOOLEAN ddc_sda_in(void) { return b.prev_sda && b.slave_sda; }
