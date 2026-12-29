/*
 * ui/pass_warn.h — is a physical disk a risk to pass through to this machine class? (§pass-warn)
 *
 * The OSes of a class may know only MBR disks (DOS · Win9x) and address only so much
 * (28-bit LBA: 128 GiB — Win9x damages data beyond it).  So the warning is about the DISK,
 * not the era: an old small MBR disk is what passthrough is for on those machines (an IDE
 * drive in a USB adapter), a modern GPT / big one is not (2026-11-24 user).  One rule for
 * Setup (a confirm before the disk is set) and the Manager's New Machine (the list says
 * why; Enter twice to use it anyway).
 * The size limit is the guest's IDE driver's: on a USB port the disk is addressed with 32 bits, and Windows 98 (with a
 * storage driver) and XP write past 128 GB where they should (measured 2026-12-27), so there only GPT is a risk.
 */
#ifndef UI_PASS_WARN_H
#define UI_PASS_WARN_H

#include <stdio.h>
#include "tools/host_disk.h"
#include "devspec_gen.h"

/* §bm-install — a machine on the boot USB with a physical disk of one computer: allowed, said first (2026-12-18 user) */
#define PASS_USB_WARN "This disk belongs to this computer: the machine will not work when the USB drive starts another one."

/* NULL = fine.  Else `why` (a sentence for a modal / note) and `brief` (a row's info). */
static inline const char *pass_warn(const devspec_mclass_t *c, const host_disk_t *hd, BOOLEAN on_usb_port,
                                    char *why, size_t whycap, char *brief, size_t briefcap)
{
    if (!c || !hd) return NULL;
    const UINT64 mb = (hd->total_sectors * 512) >> 20;
    const BOOLEAN gpt = hd->is_gpt && !c->disk_gpt;
    const BOOLEAN big = !on_usb_port && c->disk_max_mb && mb > c->disk_max_mb;
    if (!gpt && !big) return NULL;
    if (gpt && big)
        snprintf(why, whycap, "This disk uses GPT partitioning and is larger than %u GB.  The operating "
                 "systems of the %s know only MBR disks of up to %u GB: their FDISK may offer to wipe it, "
                 "and they can damage data beyond %u GB.",
                 (unsigned)(c->disk_max_mb >> 10), c->label, (unsigned)(c->disk_max_mb >> 10), (unsigned)(c->disk_max_mb >> 10));
    else if (gpt)
        snprintf(why, whycap, "This disk uses GPT partitioning.  The operating systems of the %s know only "
                 "MBR disks: to them it looks unpartitioned, and their FDISK may offer to wipe it.", c->label);
    else
        snprintf(why, whycap, "This disk is larger than %u GB.  The operating systems of the %s address "
                 "%u GB at most and can damage data beyond that.",
                 (unsigned)(c->disk_max_mb >> 10), c->label, (unsigned)(c->disk_max_mb >> 10));
    char over[24];
    snprintf(over, sizeof over, "over %u GB", (unsigned)(c->disk_max_mb >> 10));
    snprintf(brief, briefcap, "%s%s%s - not advised", gpt ? "GPT" : "", gpt && big ? ", " : "", big ? over : "");
    return why;
}

/* The same limit for a NEW image (IDE unless it goes on a USB port): a typed size may pass it (2026-12-27 user).
 * TRUE = say `why` first. */
static inline BOOLEAN image_size_warn(const devspec_mclass_t *c, UINT64 mb, BOOLEAN on_usb_port, char *why, size_t whycap)
{
    if (!c || on_usb_port || !c->disk_max_mb || mb <= c->disk_max_mb) return FALSE;
    const unsigned gb = (unsigned)(c->disk_max_mb >> 10);
    snprintf(why, whycap, "This size is over %u GB.  The operating systems of the %s address "
             "%u GB at most and can damage data beyond that.", gb, c->label, gb);
    return TRUE;
}

#endif
