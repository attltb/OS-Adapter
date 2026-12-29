#ifndef CONFIG_DEVCFG_H
#define CONFIG_DEVCFG_H

#include <efi.h>
#include "devspec_gen.h"     /* build/ — tools/gen-devspec.py from tools/devspec.py */

/*
 * devcfg — what is plugged into the machine's slots, and each device's options
 * (docs/host/DESIGN-SETUP-LAYOUT.md §2).
 *
 * The catalog (slots per machine, devices, options, choices, defaults) is
 * declared ONCE in tools/devspec.py; this module only stores choices against it,
 * reads/writes the /SETUP.INI [devices] section, and hands the device models
 * their views.  ini spelling: `<slot> = <device>` · `<slot>_<option> = <value>`.
 */

typedef struct {
    UINT8 dev;                                       /* devspec_dev_id_t, DEV_NONE = empty */
    UINT8 ch[DEVSPEC_OPT_MAX];                       /* choice index, by position in the device's option list */
    char  text[DEVSPEC_TEXT_MAX][DEVSPEC_TEXT_LEN];  /* k-th free-text option of the device */
} dev_slot_t;

typedef struct {
    UINT8      machine;                              /* index into devspec_machines[] */
    dev_slot_t slot[DEVSPEC_SLOT_MAX];
} dev_slots_t;

/* The machine's slot list with each slot at its default device and every option
 * at its default.  `machine_name` = machine_def_t.name; unknown → the first one. */
void devcfg_defaults(dev_slots_t *d, const char *machine_name);

/* Put `dev` into slot `si` with all of its options at their defaults. */
void devcfg_set_dev(dev_slots_t *d, UINTN si, UINT8 dev);

/* Parsing is staged, because `sound1_irq` may come before `sound1 = sb16` and the
 * machine (which decides the slot list) is in another section.
 *   devcfg_stage_reset()          — before the file
 *   devcfg_stage(key, value)      — each [devices] line (copied)
 *   devcfg_stage_apply(d, mach)   — after the file: defaults for `mach`, then the
 *                                   staged slots, then their options.
 * An unknown slot / device / option, a device in the wrong slot class, a second
 * device of the same group, or a value not among the choices → EFI_INVALID_PARAMETER
 * with a log line (same strictness as the rest of /SETUP.INI). */
void       devcfg_stage_reset(void);
EFI_STATUS devcfg_stage(const char *key, const char *value);
EFI_STATUS devcfg_stage_apply(dev_slots_t *d, const char *machine_name);

/* Append the [devices] section (every slot, every option) to buf at n; returns
 * the new length (stops short of cap like the other writers). */
UINTN devcfg_write_ini(const dev_slots_t *d, char *buf, UINTN cap, UINTN n);

/* Move the slots onto another machine's slot list: a slot of the same name and
 * class keeps its device and options, everything else starts at that machine's
 * default.  A device that would make a group appear twice is dropped. */
void devcfg_rebind(dev_slots_t *d, const char *machine_name);

/* ---- queries --------------------------------------------------------- */
const devspec_machine_t *devcfg_machine(const dev_slots_t *d);
/* By name (machine_def_t.name); NULL if the catalog has no such machine. */
const devspec_machine_t *devcfg_machine_by_name(const char *name);

/* The machine class (devspec_mclasses index) a board belongs to — by its bus and CPU,
 * so the instrument boards share their product board's class. */
INT32 devcfg_class_of_machine(const devspec_machine_t *b);
/* Is `mb` an Extended Memory size some machine offers? (parse-time check — the
 * machine may not be known yet when ram_mb is read) */
BOOLEAN devcfg_ram_valid_any(UINT32 mb);
/* Slot holding a device of `group` (devspec_group_t), or -1. */
INT32  devcfg_slot_of_group(const dev_slots_t *d, UINT8 group);
/* The n-th slot of class `cls` (0-based), or -1. */
INT32  devcfg_slot_of_class(const dev_slots_t *d, UINT8 cls, UINTN nth);
/* Device in slot `si` (DEV_NONE if si < 0). */
UINT8  devcfg_dev(const dev_slots_t *d, INT32 si);
/* Option value of the device in slot `si` — the choice's value, or the option's
 * default value when si < 0 or the device has no such option. */
UINT32      devcfg_opt(const dev_slots_t *d, INT32 si, UINT8 opt);
const char *devcfg_text(const dev_slots_t *d, INT32 si, UINT8 opt);
/* Choice index of `opt` on the device in si (for editors), or -1. */
INT32  devcfg_opt_pos(UINT8 dev, UINT8 opt);

/* ---- views: what each device model is handed ------------------------- */
/* The sb16.c module — the SB family card, or the stand-alone AdLib (present=FALSE,
 * adlib=TRUE).  Field meanings = sb16.h sb_card_cfg_t. */
typedef struct {
    BOOLEAN present, adlib, opl, mpu401;
    UINT8   model;                  /* 0 SB16 · 1 Pro 2 · 2 AWE32 · 3 AWE64 */
    UINT16  base, mpu401_base;
    UINT8   irq, dma8, dma16, dsp_minor;
    UINT16  emu_base, emu_ram_kb;   /* AWE */
    const char *mic_in, *line_in;   /* §audio-in jacks: "auto" · "none" · host capture device */
} devcfg_sb_view_t;
void devcfg_sb_view(const dev_slots_t *d, devcfg_sb_view_t *v);

typedef struct {
    BOOLEAN present;
    UINT8   model;                  /* 0 classic · 1 rev 3.7 */
    UINT16  base, ram_kb;
    UINT8   irq, dma;
} devcfg_gus_view_t;
void devcfg_gus_view(const dev_slots_t *d, devcfg_gus_view_t *v);

typedef struct {
    UINT8   type;                   /* 0 none · 1 Voodoo Graphics · 2 Voodoo 2 */
    UINT8   fb_mb, tex_mb, threads;
    BOOLEAN sli;
    BOOLEAN glide_pt;               /* X2 — the slot holds the Glide pass-through instead (guest/glidept) */
} devcfg_voodoo_view_t;
void devcfg_voodoo_view(const dev_slots_t *d, devcfg_voodoo_view_t *v);

/* The 2D card as setup_cfg.h video_card_t, and whether it runs the card's ROM. */
UINT8   devcfg_video_card(const dev_slots_t *d);
BOOLEAN devcfg_video_bios_real(const dev_slots_t *d);
/* §dual-head — the nth video slot (0 = `video`, 1 = `video2`). */
UINT8   devcfg_video_card_n(const dev_slots_t *d, UINT32 n);
BOOLEAN devcfg_video_bios_real_n(const dev_slots_t *d, UINT32 n);
UINT32  devcfg_video_3d(const dev_slots_t *d);   /* §v3 virtio-gpu 3D: 0 off · 1 virgl */
BOOLEAN devcfg_video2_present(const dev_slots_t *d);

/* The MIDI out synth: -1 = none, else the model number midi_mt32/sc55 take
 * (0 = GM FluidSynth · 1–4 MT-32 family · 5–10 SC-55 family). */
INT32   devcfg_midi_model(const dev_slots_t *d);

/* The NIC — present, and its host-connection strings (never NULL). */
BOOLEAN     devcfg_nic_present(const dev_slots_t *d);
BOOLEAN     devcfg_nic_virtio(const dev_slots_t *d);    /* §virtio-net — the NIC is virtio-net (the NE2000 stays hidden) */
const char *devcfg_nic_backend(const dev_slots_t *d);
const char *devcfg_nic_ipx(const dev_slots_t *d);
const char *devcfg_nic_mac(const dev_slots_t *d);
/* The ISA NE2000 in the NIC slot: its jumpers (FALSE = no ISA card there). */
BOOLEAN devcfg_nic_isa(const dev_slots_t *d, UINT16 *base, UINT8 *irq);

#endif /* CONFIG_DEVCFG_H */
