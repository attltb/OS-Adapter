/*
 * devcfg.c — slot/device/option store against the tools/devspec.py catalog.
 * See devcfg.h and docs/host/DESIGN-SETUP-LAYOUT.md §2.
 */
#include "config/devcfg.h"
#include "config/ini.h"
#include "tools/serial.h"

#include "devspec_gen.inc"   /* the tables — this TU only */

/* ------------------------------------------------------------------ util */

static UINTN s_len(const char *s) { UINTN n = 0; while (s && s[n]) n++; return n; }

static void s_set(char *dst, UINTN cap, const char *src)
{
    UINTN i = 0;
    if (!cap) return;
    while (src && src[i] && i + 1 < cap) { dst[i] = src[i]; i++; }
    dst[i] = 0;
}

static UINTN s_app(char *dst, UINTN cap, UINTN n, const char *s)
{
    while (s && *s && n + 1 < cap) dst[n++] = *s++;
    return n;
}

/* `slot_opt` → (slot, opt) when `key` starts with "<slot>_" */
static BOOLEAN prefix_ci(const char *key, const char *pre, const char **rest)
{
    UINTN i = 0;
    for (; pre[i]; i++) {
        char a = key[i], b = pre[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
        if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
        if (a != b) return FALSE;
    }
    if (key[i] != '_') return FALSE;
    *rest = key + i + 1;
    return TRUE;
}

static const devspec_machine_t *machine_by_name(const char *name, UINT8 *idx)
{
    for (UINT8 i = 0; i < DEVSPEC_MACHINE_COUNT; i++)
        if (name && ini_streq_ci(name, devspec_machines[i].name)) { if (idx) *idx = i; return &devspec_machines[i]; }
    if (idx) *idx = 0;
    return &devspec_machines[0];
}

static UINT8 dev_by_name(const char *name)
{
    for (UINT8 i = 0; i < DEV_COUNT; i++)
        if (ini_streq_ci(name, devspec_devs[i].name)) return i;
    return 0xFF;
}

/* text index of option position p on device dev (k-th free-text option) */
static UINTN text_index(UINT8 dev, UINTN p)
{
    UINTN k = 0;
    for (UINTN i = 0; i < p; i++)
        if (!devspec_opts[devspec_devs[dev].opts[i]].choices) k++;
    return k;
}

/* ------------------------------------------------------------- defaults */

void devcfg_set_dev(dev_slots_t *d, UINTN si, UINT8 dev)
{
    dev_slot_t *s = &d->slot[si];
    UINT8 *z = (UINT8 *)s;
    for (UINTN i = 0; i < sizeof(*s); i++) z[i] = 0;
    s->dev = dev;
    const devspec_dev_t *dd = &devspec_devs[dev];
    for (UINTN p = 0; p < dd->nopts; p++) {
        const devspec_opt_t *o = &devspec_opts[dd->opts[p]];
        if (o->choices) s->ch[p] = o->def;
        else            s_set(s->text[text_index(dev, p)], DEVSPEC_TEXT_LEN, o->text_def);
    }
}

void devcfg_defaults(dev_slots_t *d, const char *machine_name)
{
    UINT8 *z = (UINT8 *)d;
    for (UINTN i = 0; i < sizeof(*d); i++) z[i] = 0;
    const devspec_machine_t *m = machine_by_name(machine_name, &d->machine);
    for (UINTN i = 0; i < m->nslots; i++)
        devcfg_set_dev(d, i, m->slots[i].def_dev);
}

/* --------------------------------------------------------------- staging */

#define STAGE_MAX 96
static struct { char key[48]; char val[DEVSPEC_TEXT_LEN]; } g_stage[STAGE_MAX];
static UINTN g_nstage;

void devcfg_stage_reset(void) { g_nstage = 0; }

EFI_STATUS devcfg_stage(const char *key, const char *value)
{
    if (g_nstage >= STAGE_MAX || s_len(key) >= sizeof g_stage[0].key ||
        s_len(value) >= sizeof g_stage[0].val) {
        serial_printf("devcfg: [devices] %s: too many / too long\n", key);
        return EFI_INVALID_PARAMETER;
    }
    s_set(g_stage[g_nstage].key, sizeof g_stage[0].key, key);
    s_set(g_stage[g_nstage].val, sizeof g_stage[0].val, value);
    g_nstage++;
    return EFI_SUCCESS;
}

static INT32 slot_by_name(const devspec_machine_t *m, const char *name)
{
    for (UINTN i = 0; i < m->nslots; i++)
        if (ini_streq_ci(name, m->slots[i].name)) return (INT32)i;
    return -1;
}

EFI_STATUS devcfg_stage_apply(dev_slots_t *d, const char *machine_name)
{
    devcfg_defaults(d, machine_name);
    const devspec_machine_t *m = &devspec_machines[d->machine];

    /* pass 1 — which device is in which slot */
    for (UINTN i = 0; i < g_nstage; i++) {
        INT32 si = slot_by_name(m, g_stage[i].key);
        if (si < 0) continue;
        UINT8 dev = dev_by_name(g_stage[i].val);
        if (dev == 0xFF || (dev != DEV_NONE && devspec_devs[dev].cls != m->slots[si].cls)) {
            serial_printf("devcfg: %s = %s: not a %s on machine %s\n", g_stage[i].key,
                          g_stage[i].val, devspec_class_labels[m->slots[si].cls], m->name);
            return EFI_INVALID_PARAMETER;
        }
        if (dev != DEV_NONE && !DEVSPEC_DEV_FITS(m, dev)) {
            serial_printf("devcfg: %s = %s: a card for another bus than machine %s's\n",
                          g_stage[i].key, g_stage[i].val, m->name);
            return EFI_INVALID_PARAMETER;
        }
        if (!DEVSPEC_SLOT_TAKES(m, si, dev)) {
            serial_printf("devcfg: %s = %s: not one of the cards slot %s takes\n",
                          g_stage[i].key, g_stage[i].val, m->slots[si].name);
            return EFI_INVALID_PARAMETER;
        }
        devcfg_set_dev(d, (UINTN)si, dev);
    }
    /* one per group */
    for (UINTN a = 0; a < m->nslots; a++) {
        UINT8 ga = devspec_devs[d->slot[a].dev].group;
        if (ga == DEVGRP_NONE) continue;
        for (UINTN b = a + 1; b < m->nslots; b++)
            if (devspec_devs[d->slot[b].dev].group == ga) {
                serial_printf("devcfg: %s and %s: only one of these can be fitted (%s / %s)\n",
                              m->slots[a].name, m->slots[b].name,
                              devspec_devs[d->slot[a].dev].name, devspec_devs[d->slot[b].dev].name);
                return EFI_INVALID_PARAMETER;
            }
    }
    /* pass 2 — options */
    for (UINTN i = 0; i < g_nstage; i++) {
        const char *key = g_stage[i].key, *val = g_stage[i].val;
        if (slot_by_name(m, key) >= 0) continue;
        INT32 si = -1; const char *oname = NULL;
        for (UINTN k = 0; k < m->nslots && si < 0; k++)
            if (prefix_ci(key, m->slots[k].name, &oname)) si = (INT32)k;
        if (si < 0) {
            serial_printf("devcfg: [devices] unknown key '%s'\n", key);
            return EFI_INVALID_PARAMETER;
        }
        UINT8 dev = d->slot[si].dev;
        const devspec_dev_t *dd = &devspec_devs[dev];
        INT32 pos = -1;
        for (UINTN p = 0; p < dd->nopts; p++)
            if (ini_streq_ci(oname, devspec_opts[dd->opts[p]].name)) pos = (INT32)p;
        if (pos < 0) {
            serial_printf("devcfg: %s: %s (in %s) has no option '%s'\n", key, dd->name,
                          m->slots[si].name, oname);
            return EFI_INVALID_PARAMETER;
        }
        const devspec_opt_t *o = &devspec_opts[dd->opts[pos]];
        if (!o->choices) {
            if (s_len(val) >= o->text_len) {
                serial_printf("devcfg: %s: value too long\n", key);
                return EFI_INVALID_PARAMETER;
            }
            s_set(d->slot[si].text[text_index(dev, (UINTN)pos)], DEVSPEC_TEXT_LEN, val);
            continue;
        }
        INT32 c = -1;
        for (UINTN k = 0; k < o->nchoices; k++)
            if (ini_streq_ci(val, o->choices[k].ini)) c = (INT32)k;
        if (c < 0) {
            serial_printf("devcfg: %s = %s: not one of the choices\n", key, val);
            return EFI_INVALID_PARAMETER;
        }
        d->slot[si].ch[pos] = (UINT8)c;
    }
    return EFI_SUCCESS;
}

/* ----------------------------------------------------------------- write */

UINTN devcfg_write_ini(const dev_slots_t *d, char *buf, UINTN cap, UINTN n)
{
    const devspec_machine_t *m = &devspec_machines[d->machine];
    n = s_app(buf, cap, n, "\n[devices]\n");
    for (UINTN i = 0; i < m->nslots; i++) {
        const dev_slot_t *s = &d->slot[i];
        const devspec_dev_t *dd = &devspec_devs[s->dev];
        n = s_app(buf, cap, n, m->slots[i].name);
        n = s_app(buf, cap, n, " = ");
        n = s_app(buf, cap, n, dd->name);
        n = s_app(buf, cap, n, "\n");
        for (UINTN p = 0; p < dd->nopts; p++) {
            const devspec_opt_t *o = &devspec_opts[dd->opts[p]];
            n = s_app(buf, cap, n, m->slots[i].name);
            n = s_app(buf, cap, n, "_");
            n = s_app(buf, cap, n, o->name);
            n = s_app(buf, cap, n, " = ");
            n = s_app(buf, cap, n, o->choices ? o->choices[s->ch[p]].ini
                                              : s->text[text_index(s->dev, p)]);
            n = s_app(buf, cap, n, "\n");
        }
    }
    return n;
}

void devcfg_rebind(dev_slots_t *d, const char *machine_name)
{
    static dev_slots_t old;
    old = *d;
    const devspec_machine_t *om = &devspec_machines[old.machine < DEVSPEC_MACHINE_COUNT ? old.machine : 0];
    devcfg_defaults(d, machine_name);
    const devspec_machine_t *m = &devspec_machines[d->machine];
    for (UINTN i = 0; i < m->nslots; i++)
        for (UINTN k = 0; k < om->nslots; k++)
            if (ini_streq_ci(m->slots[i].name, om->slots[k].name) && m->slots[i].cls == om->slots[k].cls
                && DEVSPEC_SLOT_TAKES(m, i, old.slot[k].dev))   /* a card for the other bus stays behind */
                d->slot[i] = old.slot[k];
    for (UINTN a = 0; a < m->nslots; a++) {
        UINT8 g = devspec_devs[d->slot[a].dev].group;
        if (g == DEVGRP_NONE) continue;
        for (UINTN b = a + 1; b < m->nslots; b++)
            if (devspec_devs[d->slot[b].dev].group == g) devcfg_set_dev(d, b, DEV_NONE);
    }
}

/* --------------------------------------------------------------- queries */

INT32 devcfg_class_of_machine(const devspec_machine_t *b)
{
    for (UINTN k = 0; k < DEVSPEC_CLASS_COUNT; k++) {
        const devspec_mclass_t *c = &devspec_mclasses[k];
        if (c->board < 0) continue;
        const devspec_machine_t *cb = &devspec_machines[c->board];
        if (cb->bus == b->bus && cb->ncpus && b->ncpus && cb->cpus[0] == b->cpus[0]) return (INT32)k;
    }
    return DEVSPEC_CLASS_DEFAULT;
}

const devspec_machine_t *devcfg_machine_by_name(const char *name)
{
    for (UINTN i = 0; i < DEVSPEC_MACHINE_COUNT; i++)
        if (name && ini_streq_ci(name, devspec_machines[i].name)) return &devspec_machines[i];
    return NULL;
}

BOOLEAN devcfg_ram_valid_any(UINT32 mb)
{
    for (UINTN i = 0; i < DEVSPEC_MACHINE_COUNT; i++)
        for (UINTN k = 0; k < devspec_machines[i].nram; k++)
            if (devspec_machines[i].ram_mb[k] == mb) return TRUE;
    return FALSE;
}

const devspec_machine_t *devcfg_machine(const dev_slots_t *d)
{
    return &devspec_machines[d->machine < DEVSPEC_MACHINE_COUNT ? d->machine : 0];
}

INT32 devcfg_slot_of_group(const dev_slots_t *d, UINT8 group)
{
    const devspec_machine_t *m = devcfg_machine(d);
    for (UINTN i = 0; i < m->nslots; i++)
        if (d->slot[i].dev != DEV_NONE && devspec_devs[d->slot[i].dev].group == group)
            return (INT32)i;
    return -1;
}

INT32 devcfg_slot_of_class(const dev_slots_t *d, UINT8 cls, UINTN nth)
{
    const devspec_machine_t *m = devcfg_machine(d);
    for (UINTN i = 0; i < m->nslots; i++)
        if (m->slots[i].cls == cls && nth-- == 0) return (INT32)i;
    return -1;
}

UINT8 devcfg_dev(const dev_slots_t *d, INT32 si)
{
    return si < 0 ? DEV_NONE : d->slot[si].dev;
}

INT32 devcfg_opt_pos(UINT8 dev, UINT8 opt)
{
    const devspec_dev_t *dd = &devspec_devs[dev];
    for (UINTN p = 0; p < dd->nopts; p++)
        if (dd->opts[p] == opt) return (INT32)p;
    return -1;
}

UINT32 devcfg_opt(const dev_slots_t *d, INT32 si, UINT8 opt)
{
    const devspec_opt_t *o = &devspec_opts[opt];
    INT32 p = si < 0 ? -1 : devcfg_opt_pos(d->slot[si].dev, opt);
    UINT8 c = p < 0 ? o->def : d->slot[si].ch[p];
    return o->choices ? o->choices[c].value : 0;
}

const char *devcfg_text(const dev_slots_t *d, INT32 si, UINT8 opt)
{
    INT32 p = si < 0 ? -1 : devcfg_opt_pos(d->slot[si].dev, opt);
    if (p < 0) return devspec_opts[opt].text_def ? devspec_opts[opt].text_def : "";
    return d->slot[si].text[text_index(d->slot[si].dev, (UINTN)p)];
}

/* ----------------------------------------------------------------- views */

void devcfg_sb_view(const dev_slots_t *d, devcfg_sb_view_t *v)
{
    INT32 si = devcfg_slot_of_group(d, DEVGRP_SB);
    UINT8 dev = devcfg_dev(d, si);
    UINT8 *z = (UINT8 *)v;
    for (UINTN i = 0; i < sizeof(*v); i++) z[i] = 0;

    v->present = (dev != DEV_NONE && dev != DEV_ADLIB);
    if (!v->present) si = -1;     /* options of a non-Blaster read as defaults */
    v->model = dev == DEV_SBPROV2 ? 1 : dev == DEV_SBAWE32 ? 2 : dev == DEV_SBAWE64 ? 3 : 0;
    v->base        = (UINT16)devcfg_opt(d, si, DEVOPT_SB_BASE);
    v->irq         = (UINT8) devcfg_opt(d, si, DEVOPT_SB_IRQ);
    v->dma8        = (UINT8) devcfg_opt(d, si, DEVOPT_SB_DMA);
    v->dma16       = (UINT8) devcfg_opt(d, si, DEVOPT_SB_DMA16);
    v->dsp_minor   = (UINT8) devcfg_opt(d, si, DEVOPT_SB_DSPVER);
    v->opl         = devcfg_opt(d, si, DEVOPT_SB_OPL) != 0;
    /* AdLib ports: the Blaster's option, or the stand-alone card being there. */
    v->adlib       = v->present ? devcfg_opt(d, si, DEVOPT_SB_ADLIB) != 0 : dev == DEV_ADLIB;
    UINT32 b401    = devcfg_opt(d, si, DEVOPT_SB_BASE401);
    /* The Pro has no MPU-401; sb16.c ignores the field for it.  TRUE keeps the
     * "MIDI socket is there" reading machine.c's midi gate makes for the Pro. */
    v->mpu401      = v->model == 1 ? TRUE : b401 != 0;
    v->mpu401_base = (UINT16)(b401 ? b401 : 0x330);
    v->emu_base    = (UINT16)devcfg_opt(d, si, DEVOPT_AWE_EMU);
    v->emu_ram_kb  = (UINT16)devcfg_opt(d, si, DEVOPT_AWE_RAM);
    v->mic_in      = devcfg_text(d, si, DEVOPT_SB_MICIN);
    v->line_in     = devcfg_text(d, si, DEVOPT_SB_LINEIN);
}

void devcfg_gus_view(const dev_slots_t *d, devcfg_gus_view_t *v)
{
    INT32 si = devcfg_slot_of_group(d, DEVGRP_GUS);
    UINT8 dev = devcfg_dev(d, si);
    v->present = dev != DEV_NONE;
    v->model   = dev == DEV_GUSV37 ? 1 : 0;
    v->base    = (UINT16)devcfg_opt(d, si, DEVOPT_GUS_BASE);
    v->irq     = (UINT8) devcfg_opt(d, si, DEVOPT_GUS_IRQ);
    v->dma     = (UINT8) devcfg_opt(d, si, DEVOPT_GUS_DMA);
    v->ram_kb  = (UINT16)devcfg_opt(d, si, DEVOPT_GUS_RAM);
}

void devcfg_voodoo_view(const dev_slots_t *d, devcfg_voodoo_view_t *v)
{
    INT32 si = devcfg_slot_of_class(d, DEVCLS_ADDON3D, 0);
    UINT8 dev = devcfg_dev(d, si);
    v->type    = dev == DEV_VOODOO1 ? 1 : dev == DEV_VOODOO2 ? 2 : 0;
    v->glide_pt = dev == DEV_GLIDE_PT;                       /* X2 */
    v->fb_mb   = (UINT8)devcfg_opt(d, si, DEVOPT_V3D_FB);
    v->tex_mb  = (UINT8)devcfg_opt(d, si, DEVOPT_V3D_TEX);
    v->threads = (UINT8)devcfg_opt(d, si, DEVOPT_V3D_THR);
    v->sli     = devcfg_opt(d, si, DEVOPT_V3D_SLI) != 0;
}

/* = setup_cfg.h video_card_t (asserted there).  n = which video slot (0 `video`,
 * 1 `video2` — §dual-head); an empty slot answers std, as before. */
UINT8 devcfg_video_card_n(const dev_slots_t *d, UINT32 n)
{
    switch (devcfg_dev(d, devcfg_slot_of_class(d, DEVCLS_VIDEO, n))) {
    case DEV_CIRRUS_GD5446: return 0;
    case DEV_S3_VIRGE_DX:   return 1;
    case DEV_S3_TRIO64:     return 2;
    case DEV_S3_TRIO64_VLB: return 2;   /* the same chip on the local bus — vga_device_isa_init */
    case DEV_CIRRUS_GD5428_VLB: return 0;   /* a Cirrus — the GD5428 on the local bus (vga_device_isa_init) */
    case DEV_VOODOO3_2K_PCI: return 4;   /* VIDEO_CARD_VOODOO3 */
    case DEV_BOCHS_DISPLAY: return 5;    /* §v2 VIDEO_CARD_BOCHS_DISPLAY */
    case DEV_VIRTIO_VGA:    return 6;    /* §v2 VIDEO_CARD_VIRTIO_VGA */
    case DEV_VMWARE_SVGA:   return 7;    /* §x3 VIDEO_CARD_VMWARE_SVGA */
    default:                return 3;   /* std — also what an empty video slot falls back to */
    }
}

UINT8 devcfg_video_card(const dev_slots_t *d) { return devcfg_video_card_n(d, 0); }

/* The second video card is fitted (`video2` holds a device). */
BOOLEAN devcfg_video2_present(const dev_slots_t *d)
{
    INT32 si = devcfg_slot_of_class(d, DEVCLS_VIDEO, 1);
    return si >= 0 && devcfg_dev(d, si) != DEV_NONE;
}

BOOLEAN devcfg_video_bios_real(const dev_slots_t *d) { return devcfg_video_bios_real_n(d, 0); }
BOOLEAN devcfg_video_bios_real_n(const dev_slots_t *d, UINT32 n)
{
    INT32 si = devcfg_slot_of_class(d, DEVCLS_VIDEO, n);
    return devcfg_opt_pos(devcfg_dev(d, si), DEVOPT_VIDEO_BIOS) >= 0 &&
           devcfg_opt(d, si, DEVOPT_VIDEO_BIOS) != 0;
}

/* §v3 — the first card's virtio-gpu 3D mode (0 = off · 1 = virgl); 0 for a card without the option. */
UINT32 devcfg_video_3d(const dev_slots_t *d)
{
    INT32 si = devcfg_slot_of_class(d, DEVCLS_VIDEO, 0);
    return devcfg_opt_pos(devcfg_dev(d, si), DEVOPT_VGPU_3D) >= 0 ? devcfg_opt(d, si, DEVOPT_VGPU_3D) : 0;
}

INT32 devcfg_midi_model(const dev_slots_t *d)
{
    return devspec_midi_model(devcfg_dev(d, devcfg_slot_of_class(d, DEVCLS_MIDI_OUT, 0)));
}

static INT32 nic_slot(const dev_slots_t *d) { return devcfg_slot_of_class(d, DEVCLS_NIC, 0); }

BOOLEAN     devcfg_nic_present(const dev_slots_t *d) { return devcfg_dev(d, nic_slot(d)) != DEV_NONE; }
BOOLEAN     devcfg_nic_virtio(const dev_slots_t *d)  { return devcfg_dev(d, nic_slot(d)) == DEV_VIRTIO_NET; }   /* §virtio-net */
const char *devcfg_nic_backend(const dev_slots_t *d) { return devcfg_text(d, nic_slot(d), DEVOPT_NIC_BACKEND); }
const char *devcfg_nic_ipx(const dev_slots_t *d)     { return devcfg_text(d, nic_slot(d), DEVOPT_NIC_IPX); }
const char *devcfg_nic_mac(const dev_slots_t *d)     { return devcfg_text(d, nic_slot(d), DEVOPT_NIC_MAC); }
BOOLEAN devcfg_nic_isa(const dev_slots_t *d, UINT16 *base, UINT8 *irq)
{
    INT32 si = nic_slot(d);
    if (devcfg_dev(d, si) != DEV_NE2K) return FALSE;
    *base = (UINT16)devcfg_opt(d, si, DEVOPT_NE2K_BASE);
    *irq  = (UINT8) devcfg_opt(d, si, DEVOPT_NE2K_IRQ);
    return TRUE;
}
