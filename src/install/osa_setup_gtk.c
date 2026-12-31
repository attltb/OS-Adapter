/*
 * install/osa_setup_gtk.c — «OS Adapter Setup», the Linux installer wizard (GTK4).
 * DESIGN-INSTALL-LAYOUT.md §설치 마법사 화면 · §마법사 흐름 · §리눅스 배포 (2026-11-24).
 *
 * A native GTK4 window (user: native UI per OS).  It runs as the user; the lists come from the
 * installer core linked in (lsblk — no root needed); everything that changes the system is ONE
 * privileged call, «pkexec osa-install install|usb …» (polkit action org.os-adapter.install —
 * one password).  English + Korean (gettext, domain «os-adapter»).
 *
 * Flow:  Language → Notice → Purpose ─┬─ ① Volume → Folder → Boot menu → (Secure Boot) → Summary → Install → Done
 *                                     └─ ② USB → Erase warning → Summary → Write → Done
 * (Secure Boot = page_checks: only when a certificate is to be enrolled · §mok.)
 *                                     ├─ ③ Find → Summary → Record → Done   (management programs only: the package has them
 *                                     │     already; which install folder they open is what is chosen · 2026-12-26)
 *
 * Test hooks (no effect otherwise):
 *   OSA_PAYLOAD=DIR        the payload instead of /usr/share/os-adapter/payload
 *   OSA_SETUP_SHOTS=DIR    walk every page (① path, then ②) and save each as DIR/NN-name.png, then quit
 *   OSA_SETUP_AUTO=install go through ① with the defaults and install for real, save DIR shots, quit
 *   OSA_SETUP_AUTO=bundle  go through ③ for real: open the closed volumes, take the first install found
 *   OSA_SETUP_AUTO=move    move the install that is there to the first other volume, then delete the old folder
 *   OSA_SETUP_SB=1         act as if Secure Boot were on (the §mok password page) · =unsigned: and this build not signed
 */
#include <gtk/gtk.h>
#include <locale.h>
#include <stdio.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "install/osi.h"
#include "install/osi_linux_int.h"          /* osi_vol_says · osi_linux_folder_name */

/* Translation: our own .mo reader, not gettext().  gettext follows the process locale — it ignores
 * LANGUAGE under «C» and an English desktop has no Korean locale generated — and the language here
 * is the one chosen on the first page.  The catalog is the usual gettext file (po/ko.po → msgfmt). */
static const char *tr(const char *s);
#define _(s) tr(s)
#define N_(s) (s)
#ifndef OSA_LOCALEDIR
#define OSA_LOCALEDIR "/usr/share/locale"
#endif

enum { P_LANG, P_NOTICE, P_PURPOSE, P_THERE, P_VOLUME, P_FOLDER, P_BOOT, P_CHECKS, P_SUMMARY, P_RUN, P_DONE,
       P_USB, P_USBWARN, P_FIND, P_COUNT };
static const char *const page_id[P_COUNT] = { "lang", "notice", "purpose", "there", "volume", "folder", "boot", "checks",
                                              "summary", "run", "done", "usb", "usbwarn", "find" };

static struct {
    GtkWidget *win, *stack, *title, *back, *next, *status;
    GtkWidget *page[P_COUNT];
    int        cur;
    int        hist[P_COUNT * 2], nhist;
    /* choices */
    int        menu;                       /* §own-grub: also in this Linux's GRUB menu */
    int        korean, purpose;            /* purpose 1 = this computer · 2 = boot USB · 3 = management programs only */
    osi_volume_t vols[64]; int nvol, vol;  /* vol = index into vols */
    osi_disk_t   disks[32]; int ndisk, disk;
    char       folder[OSI_PATH_CAP];
    int        move, old_vol, forgot;      /* §ins-move: the install of W.from goes to W.folder · 1 = its old folder is deleted */
    char       from[OSI_PATH_CAP], why[600];      /* why: the tool's last «osa-install: …» line */
    uint64_t   used;                       /* what it takes */
    GSubprocess *sp;                       /* moving: its stdin closed = Cancel */
    int        remove;                     /* §rm-any: the install of W.folder leaves the boot menu, the folder stays */
    char       pick[OSI_PATH_CAP];         /* the install chosen on P_FIND («Install on this computer») */
    GtkWidget *there_move, *there_remove, *bar, *forget, *forget_l; int forget_armed;
    int        change, sure;               /* §ins-change: the install that is there is changed · it is this Linux's own (its conf names it) */
    /* ③ */
    char       found[32][OSI_PATH_CAP]; int nfound;
    osi_volume_t shut[32]; int nshut, at_shut, opening;        /* volumes this Linux has not opened: not searched yet */
    char       shut_why[32][300], tried[32][64]; int ntried;   /* …and why one could not be opened */
    /* widgets that pages read back */
    GtkWidget *purpose_tools, *find_list, *find_open;
    GtkWidget *lang_ko, *purpose_usb, *vol_list, *folder_entry, *usb_list, *usb_ack, *log, *mok1, *mok2, *menu_box, *there_other;
    char       mokpw[128];
    char       warn[4096];                 /* §luks-tpm — the run's «[osa-install] warning:» lines, for the last page */
    GtkTextBuffer *logbuf;
    gboolean   running, ok;
    gboolean   erasing;                    /* ② the tool got as far as «Partitioning» */
    const char *payload;
    const char *shots;
    int        shot_n;
} W;

#include "install/gtk_tr.inc"

/* ---- small helpers ------------------------------------------------------------- */

static gboolean hangul(gunichar c)
{
    return (c >= 0xAC00 && c <= 0xD7A3) || (c >= 0x1100 && c <= 0x11FF) || (c >= 0x3130 && c <= 0x318F);
}

/* Korean wraps between words, not inside them (CSS «keep-all»): Pango may break a line between any two
 * Hangul syllables, so a WORD JOINER goes between the letters of a word that has Hangul in it. */
static char *keep_words(const char *s)
{
    GString *o = g_string_new(NULL);
    gunichar prev = 0;
    for (const char *p = s; *p; p = g_utf8_next_char(p)) {
        const gunichar c = g_utf8_get_char(p);
        if (prev && !g_unichar_isspace(prev) && !g_unichar_isspace(c) && (hangul(prev) || hangul(c)))
            g_string_append_unichar(o, 0x2060);
        if (!strncmp(p, "OS Adapter", 10)) {      /* the name stays on one line */
            g_string_append(o, "OS\u00a0Adapter");
            p += 9; prev = 'r'; continue;
        }
        g_string_append_unichar(o, c);
        prev = c;
    }
    return g_string_free(o, FALSE);
}

static void set_text(GtkWidget *l, const char *s)
{
    char *k = keep_words(s);
    gtk_label_set_text(GTK_LABEL(l), k);
    g_free(k);
}

static void status(const char *s) { set_text(W.status, s); }

static GtkWidget *para(const char *text, gboolean dim)
{
    GtkWidget *l = gtk_label_new(NULL);
    set_text(l, text);
    gtk_label_set_wrap(GTK_LABEL(l), TRUE);
    gtk_label_set_wrap_mode(GTK_LABEL(l), PANGO_WRAP_WORD_CHAR);
    gtk_label_set_xalign(GTK_LABEL(l), 0);
    gtk_label_set_max_width_chars(GTK_LABEL(l), 70);
    if (dim) gtk_widget_add_css_class(l, "dim-label");
    return l;
}

/* A choice (radio or check box): a bold title and a dim description under it — both inside the button,
 * so a click on the description picks it too */
static GtkWidget *choice(const char *title, const char *desc)
{
    GtkWidget *b = gtk_check_button_new();
    GtkWidget *v = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    GtkWidget *t = para(title, FALSE);
    gtk_widget_add_css_class(t, "heading");
    gtk_box_append(GTK_BOX(v), t);
    if (desc && *desc) gtk_box_append(GTK_BOX(v), para(desc, TRUE));
    gtk_widget_set_margin_start(v, 4);
    gtk_check_button_set_child(GTK_CHECK_BUTTON(b), v);
    return b;
}

static gboolean uefi(void) { return access("/sys/firmware/efi", F_OK) == 0; }

static GtkWidget *vbox(void)
{
    GtkWidget *b = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_widget_set_margin_start(b, 24); gtk_widget_set_margin_end(b, 24);
    gtk_widget_set_margin_top(b, 12);   gtk_widget_set_margin_bottom(b, 12);
    return b;
}

static void human(uint64_t b, char *out, size_t cap)
{
    const char *u[] = { "B", "KB", "MB", "GB", "TB" };
    double x = (double)b; int k = 0;
    while (x >= 1024 && k < 4) { x /= 1024; k++; }
    snprintf(out, cap, k ? "%.1f %s" : "%.0f %s", x, u[k]);
}

static const char *vol_state_text(osi_vol_state_t s)
{
    switch (s) {
    case OSI_VOL_OK:             return "";
    case OSI_VOL_FAT32:          return _("FAT32: disk images can be at most 4 GB.");
    case OSI_VOL_NOT_MOUNTED:    return _("Cannot be used: not mounted.");
    case OSI_VOL_READ_ONLY:      return _("Cannot be used: read-only.");
    case OSI_VOL_ENCRYPTED:      return _("Cannot be used: it is encrypted and cannot be read when the computer starts.");
    case OSI_VOL_FS_UNSUPPORTED: return _("Cannot be used: this file system is not supported.");
    case OSI_VOL_REMOVABLE:      return _("Cannot be used: a removable drive. Choose «Install on a removable drive» instead.");
    }
    return "";
}

/* §mok: the project certificate trusted already (mokutil --test-key · OSA_SETUP_SB=enrolled in tests)? */
static gboolean sb_enrolled(void)
{
    const char *t = getenv("OSA_SETUP_SB");
    if (t) return !strcmp(t, "enrolled");
    return osi_linux_sb_state() == OSI_SB_ENROLLED;
}

static gboolean secure_boot_on(void)
{
    if (getenv("OSA_SETUP_SB")) return TRUE;           /* test: the §mok pages without Secure Boot */
    /* efivarfs: 4 attribute bytes, then the value */
    FILE *f = fopen("/sys/firmware/efi/efivars/SecureBoot-8be4df61-93ca-11d2-aa0d-00e098032b8c", "rb");
    if (!f) return FALSE;
    unsigned char b[5] = {0};
    size_t n = fread(b, 1, sizeof b, f);
    fclose(f);
    return n == 5 && b[4] == 1;
}

/* Secure Boot is on and this build's kernel is not signed: it would not start here (the same refusal: osi_linux_sb_enroll) */
static gboolean sb_unsigned(void)
{
    const char *t = getenv("OSA_SETUP_SB");
    char k[OSI_PATH_CAP];
    if (t) return !strcmp(t, "unsigned");
    snprintf(k, sizeof k, "%s/bzImage", W.payload);
    return secure_boot_on() && osi_pe_signed(k) == 0;
}
static const char *unsigned_text(void)
{
    return _("This computer has Secure Boot on, and this test build of OS Adapter is not signed for it. Turn Secure Boot off in the "
        "computer's firmware settings to install it here.");
}
/* a choice that puts OS Adapter on this computer — with sb_unsigned it cannot be chosen (the page says why, once, above the choices) */
static GtkWidget *choice_install(const char *title, const char *desc)
{
    GtkWidget *b = choice(title, desc);
    gtk_widget_set_sensitive(b, !sb_unsigned());
    return b;
}

/* ---- pages -------------------------------------------------------------------- */

static void show(int p, gboolean push);

static GtkWidget *page_lang(void)
{
    GtkWidget *b = vbox();
    gtk_box_append(GTK_BOX(b), para("Choose the language of this setup.\n이 설치 프로그램의 언어를 고르세요.", FALSE));
    GtkWidget *en = gtk_check_button_new_with_label("English");
    W.lang_ko = gtk_check_button_new_with_label("한국어");
    gtk_check_button_set_group(GTK_CHECK_BUTTON(W.lang_ko), GTK_CHECK_BUTTON(en));
    gtk_check_button_set_active(GTK_CHECK_BUTTON(W.korean ? W.lang_ko : en), TRUE);
    gtk_box_append(GTK_BOX(b), en);
    gtk_box_append(GTK_BOX(b), W.lang_ko);
    return b;
}

static GtkWidget *page_notice(void)
{
    GtkWidget *b = vbox();
    gtk_box_append(GTK_BOX(b), para(_("OS Adapter runs operating systems that do not support UEFI, such as DOS, "
        "Windows 95, 98 and XP, on this computer. When you choose OS Adapter in the boot menu as the computer starts, "
        "it emulates the PC those systems expect."), FALSE));
    gtk_box_append(GTK_BOX(b), para(_("OS Adapter includes free software under the GNU GPL (the Linux kernel, GRUB, "
        "SeaBIOS and FreeDOS). Its source code is available from the OS Adapter project."), TRUE));
    gtk_box_append(GTK_BOX(b), para(_("It does not include any manufacturer's system BIOS or video BIOS."), TRUE));
    return b;
}

static gboolean find_there(void);
static GtkWidget *page_purpose(void)
{
    GtkWidget *b = vbox();
    gtk_box_append(GTK_BOX(b), para(_("Choose how to install OS Adapter."), FALSE));
    /* one that is there already is still reached (to remove it): the next page then says it */
    const gboolean no = sb_unsigned() && (W.vol = -1, W.pick[0] = 0, !find_there()) && !osi_fw_entry_there();
    if (no) gtk_box_append(GTK_BOX(b), para(unsigned_text(), FALSE));
    GtkWidget *a = (no ? choice_install : choice)(_("Install on this computer"), _("You can choose OS Adapter in the boot menu when the computer "
        "starts.\nThe operating systems on this computer start as they do now."));
    W.purpose_usb = choice(_("Install on a removable drive"), _("Starts OS Adapter on any computer from a USB stick, an external SSD or "
        "another removable drive.\nThis computer is not changed. Everything on the drive is erased."));
    GtkWidget *c = choice(_("Install the management programs only"), _("Manage, from this Linux, an OS Adapter installed from "
        "another operating system or on a removable drive."));
    W.purpose_tools = c;
    gtk_check_button_set_group(GTK_CHECK_BUTTON(W.purpose_usb), GTK_CHECK_BUTTON(a));
    gtk_check_button_set_group(GTK_CHECK_BUTTON(c), GTK_CHECK_BUTTON(a));
    if (!no || W.purpose > 1) gtk_check_button_set_active(GTK_CHECK_BUTTON(W.purpose == 2 ? W.purpose_usb : W.purpose == 3 ? c : a), TRUE);
    gtk_box_append(GTK_BOX(b), a);
    gtk_box_append(GTK_BOX(b), W.purpose_usb);
    gtk_box_append(GTK_BOX(b), c);
    return b;
}

static GtkWidget *list_row(const char *main, const char *sub, gboolean ok)
{
    GtkWidget *r = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_widget_set_margin_top(r, 6); gtk_widget_set_margin_bottom(r, 6);
    gtk_widget_set_margin_start(r, 6);
    GtkWidget *m = para(main, FALSE);
    gtk_widget_add_css_class(m, "heading");
    gtk_box_append(GTK_BOX(r), m);
    gtk_box_append(GTK_BOX(r), para(sub, TRUE));
    GtkWidget *row = gtk_list_box_row_new();
    gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), r);
    gtk_widget_set_sensitive(row, ok);
    return row;
}

/* The install folder to propose on volume `i`: the install that is there (1) · else where one goes (0) */
static int folder_for(int i, char *out, size_t cap)
{
    static char in[32][OSI_PATH_CAP];
    const osi_volume_t *v = &W.vols[i];
    const char *m = v->mount;
    out[0] = 0;
    if (!m[0]) return 0;
    const int n = osi_find_installs(in, 32);
    for (int k = 0; k < n; k++) {
        osi_volume_t at; char rel[OSI_PATH_CAP];
        if (osi_volume_of(in[k], &at, rel, sizeof rel) == 0 && !strcmp(at.dev, v->dev)) { snprintf(out, cap, "%s", in[k]); return 1; }
    }
    /* the system's volume: Linux keeps such data in /var/lib (DESIGN §마법사 흐름) */
    if (!strcmp(m, "/")) snprintf(out, cap, "/var/lib/os-adapter");
    else                 snprintf(out, cap, "%s/%s", m, osi_linux_folder_name(v->fstype));
    return 0;
}

/* What the user knows the volume by: the system · its label · its disk's model · its device */
static void volume_name(const osi_volume_t *v, char *out, size_t cap)
{
    char tag[64], at[OSI_PATH_CAP];
    if (!strcmp(v->mount, "/")) {
        char *os = g_get_os_info("PRETTY_NAME");
        snprintf(out, cap, _("%s (system disk)"), os ? os : "Linux");
        g_free(os);
    } else if (v->label[0]) snprintf(out, cap, "%s", v->label);
    else if (v->uuid[0] && osi_vol_says(v->uuid, tag, sizeof tag, at, sizeof at) == 0 && tag[0]) snprintf(out, cap, "%s", tag);
    else snprintf(out, cap, "%s", v->dev);
}

/* §ins-change (2026-12-18 user): an install is there already → W.vol · W.folder · W.sure.  This Linux's own first; else the only
 * one on its disks (made from a boot USB, or left by a package that was removed) */
static gboolean find_there(void)
{
    char own[OSI_PATH_CAP], err[200], f[OSI_PATH_CAP];
    int at = -1, n = 0;
    W.nvol = osi_volumes(W.vols, 64, err, sizeof err);
    W.sure = 0;
    if (W.pick[0]) {
        osi_volume_t v; char rel[OSI_PATH_CAP];
        for (int i = 0; osi_marker_read(W.pick, NULL, 0, NULL, 0) == 0 && osi_volume_of(W.pick, &v, rel, sizeof rel) == 0 && i < W.nvol; i++)
            if (!strcmp(v.dev, W.vols[i].dev)) { W.vol = i; snprintf(W.folder, sizeof W.folder, "%s", W.pick); return TRUE; }
    }
    osi_linux_conf_get("OSA_INSTALL_DIR", own, sizeof own);
    if (own[0] && !osi_linux_tools_only() && osi_marker_read(own, NULL, 0, NULL, 0) == 0) {
        osi_volume_t v; char rel[OSI_PATH_CAP];
        for (int i = 0; osi_volume_of(own, &v, rel, sizeof rel) == 0 && i < W.nvol; i++)
            if (!strcmp(v.dev, W.vols[i].dev) && (W.vols[i].state == OSI_VOL_OK || W.vols[i].state == OSI_VOL_FAT32)) {
                W.vol = i; W.sure = 1;
                snprintf(W.folder, sizeof W.folder, "%s", own);
                return TRUE;
            }
    }
    for (int i = 0; i < W.nvol; i++)
        if ((W.vols[i].state == OSI_VOL_OK || W.vols[i].state == OSI_VOL_FAT32) && folder_for(i, f, sizeof f)) { at = i; n++; }
    if (n != 1) return FALSE;
    W.vol = at;
    folder_for(at, W.folder, sizeof W.folder);
    return TRUE;
}

static GtkWidget *page_there(void)
{
    GtkWidget *b = vbox();
    char s[OSI_PATH_CAP + 500], nm[300];
    volume_name(&W.vols[W.vol], nm, sizeof nm);
    gtk_box_append(GTK_BOX(b), para(_("OS Adapter is installed on this computer. Choose what to do."), FALSE));
    snprintf(s, sizeof s, _("Volume:  %s\nFolder:  %s"), nm, W.folder);
    gtk_box_append(GTK_BOX(b), para(s, FALSE));
    W.there_other = W.there_remove = NULL;
    if (sb_unsigned()) gtk_box_append(GTK_BOX(b), para(unsigned_text(), FALSE));
    GtkWidget *a = choice_install(_("Change"), _("Updates it to this version. You can also choose again how it starts.\n"
        "Its machines, disks and settings are kept."));
    W.there_move = choice_install(_("Move to another disk"), _("Moves everything to another disk, machines and disks included.\n"
        "The old folder is kept until you delete it."));
    gtk_check_button_set_group(GTK_CHECK_BUTTON(W.there_move), GTK_CHECK_BUTTON(a));
    if (!sb_unsigned()) gtk_check_button_set_active(GTK_CHECK_BUTTON(W.move ? W.there_move : a), TRUE);
    gtk_box_append(GTK_BOX(b), a);
    gtk_box_append(GTK_BOX(b), W.there_move);
    snprintf(s, sizeof s, "%s/manager/BOOTESP.INI", W.folder);
    if (W.sure || osi_plat_exists(s)) {        /* (a folder that is in no boot menu has nothing to remove) */
        W.there_remove = choice(_("Remove"), _("Takes OS Adapter out of the boot menu.\n"
            "The install folder with the machines and disks is kept."));
        gtk_check_button_set_group(GTK_CHECK_BUTTON(W.there_remove), GTK_CHECK_BUTTON(a));
        gtk_check_button_set_active(GTK_CHECK_BUTTON(W.there_remove), W.remove);
        gtk_box_append(GTK_BOX(b), W.there_remove);
    }
    if (!W.sure) {
        W.there_other = choice_install(_("Install again in another place"), _("Leaves this installation as it is.\n"
            "Not possible while this installation is in the computer's boot menu."));
        gtk_check_button_set_group(GTK_CHECK_BUTTON(W.there_other), GTK_CHECK_BUTTON(a));
        gtk_box_append(GTK_BOX(b), W.there_other);
    }
    return b;
}

/* ---- ③ the management programs only: which install folder ---------------------- */

static void find_again(void) { W.ntried = 0; show(P_FIND, FALSE); }

/* the closed volumes one after another, the way the file manager opens them */
static void find_open_next(void);
static void find_opened(GObject *src, GAsyncResult *res, gpointer d)
{
    (void)d;
    char *out = NULL;
    const int i = W.at_shut++;
    if (!g_subprocess_communicate_utf8_finish(G_SUBPROCESS(src), res, &out, NULL, NULL) || !g_subprocess_get_successful(G_SUBPROCESS(src))) {
        snprintf(W.tried[W.ntried], sizeof W.tried[0], "%s", W.shut[i].dev);
        snprintf(W.shut_why[W.ntried++], sizeof W.shut_why[0], "%s", out ? g_strstrip(out) : "");
    }
    g_free(out);
    find_open_next();
}
static void find_open_next(void)
{
    if (W.at_shut >= W.nshut) { W.opening = 0; show(P_FIND, FALSE); return; }
    GSubprocess *sp = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_MERGE, NULL,
                                       "udisksctl", "mount", "-b", W.shut[W.at_shut].dev, NULL);
    if (!sp) { W.at_shut = W.nshut; W.opening = 0; status(_("The volumes could not be opened: udisks is not installed.")); return; }
    g_subprocess_communicate_utf8_async(sp, NULL, NULL, find_opened, NULL);
    g_object_unref(sp);
}
static void on_find_open(GtkButton *b, gpointer d)
{
    (void)d;
    W.at_shut = W.ntried = 0; W.opening = 1;
    gtk_widget_set_sensitive(GTK_WIDGET(b), FALSE);
    gtk_widget_set_sensitive(W.back, FALSE); gtk_widget_set_sensitive(W.next, FALSE);
    gtk_button_set_label(b, _("Searching..."));
    find_open_next();
}

/* of W.vols → W.shut */
static int closed_volumes(void)
{
    W.nshut = 0;
    for (int i = 0; i < W.nvol && W.nshut < 32; i++) {         /* (the small ones hold no install: recovery partitions) */
        const osi_volume_t *v = &W.vols[i];
        if (!v->mount[0] && (v->state == OSI_VOL_NOT_MOUNTED || v->state == OSI_VOL_REMOVABLE) && v->size >= (1ull << 30)) W.shut[W.nshut++] = *v;
    }
    return W.nshut;
}

static GtkWidget *page_find(void)
{
    GtkWidget *b = vbox(), *in = vbox();
    char s[OSI_PATH_CAP + 900], nm[300], ver[64], err[200], own[OSI_PATH_CAP];
    W.find_list = W.find_open = NULL;
    W.nfound = osi_find_installs(W.found, 32);
    W.nvol = osi_volumes(W.vols, 64, err, sizeof err);
    closed_volumes();
    gtk_widget_set_margin_start(in, 0); gtk_widget_set_margin_end(in, 0);
    osi_linux_own_dir(own, sizeof own, 0, err, sizeof err);
    if (W.nfound) {
        gtk_box_append(GTK_BOX(b), para(W.purpose == 1 ? _("OS Adapter is in this computer's boot menu already. Choose its install folder.")
            : _("Choose the OS Adapter to manage from this Linux. Nothing in its folder and nothing "
            "in the boot menu is changed."), FALSE));
        W.find_list = gtk_list_box_new();
        gtk_widget_add_css_class(W.find_list, "boxed-list");
        int at = -1;
        for (int i = 0; i < W.nfound; i++) {
            osi_volume_t v; char rel[OSI_PATH_CAP]; struct stat st;
            const char *why = "";
            ver[0] = 0;
            osi_marker_read(W.found[i], NULL, 0, ver, sizeof ver);
            nm[0] = 0;
            if (osi_volume_of(W.found[i], &v, rel, sizeof rel) == 0) volume_name(&v, nm, sizeof nm);
            if (access(W.found[i], W_OK) != 0) {
                if (errno == EROFS) why = _("Cannot be managed: its volume is read-only.");
                else if (stat(W.found[i], &st) == 0 && st.st_uid != 0) why = _("Cannot be managed: the folder belongs to another user.");
            }
            snprintf(s, sizeof s, "OS Adapter %s, %s%s%s", ver, nm, why[0] ? "\n" : "", why);
            gtk_list_box_append(GTK_LIST_BOX(W.find_list), list_row(W.found[i], s, !why[0]));
            if (!why[0] && (at < 0 || !strcmp(W.found[i], own))) at = i;
        }
        if (at >= 0) gtk_list_box_select_row(GTK_LIST_BOX(W.find_list), gtk_list_box_get_row_at_index(GTK_LIST_BOX(W.find_list), at));
        gtk_box_append(GTK_BOX(in), W.find_list);
    } else {
        if (W.purpose == 1)
            gtk_box_append(GTK_BOX(b), para(_("OS Adapter is in this computer's boot menu already, but its install folder is not on a volume "
                "that is open now. Open the volumes below to find it. To install OS Adapter anew instead, press Next."), FALSE));
        else gtk_box_append(GTK_BOX(b), para(W.nshut ? _("No OS Adapter was found on the volumes that are open now.")
                                                : _("No OS Adapter install folder was found on this computer."), FALSE));
        if (W.purpose != 1) {
        GtkWidget *h = para(_("If it is installed"), FALSE);
        gtk_widget_add_css_class(h, "heading");
        gtk_box_append(GTK_BOX(in), h);
        gtk_box_append(GTK_BOX(in), para(W.nshut ? _("On a removable drive: connect the drive and press Search Again.\n"
            "On another drive: open the volumes below and search them too.")
            : _("On a removable drive: connect the drive and press Search Again.\n"
            "On another drive: make sure this Linux can open that drive."), FALSE));
        }
    }
    if (W.nshut) {
        gtk_box_append(GTK_BOX(in), para(_("Not open yet, so not searched:"), FALSE));
        gboolean ntfs = FALSE;
        for (int i = 0; i < W.nshut; i++) {
            char sz[24]; int k = 0;
            human(W.shut[i].size, sz, sizeof sz);
            volume_name(&W.shut[i], nm, sizeof nm);
            while (k < W.ntried && strcmp(W.tried[k], W.shut[i].dev)) k++;
            snprintf(s, sizeof s, "%s, %s, %s (%s)%s", nm, W.shut[i].fstype, sz, W.shut[i].dev, k < W.ntried ? _("  — could not be opened") : "");
            GtkWidget *l = para(s, TRUE);
            if (k < W.ntried) { gtk_widget_set_tooltip_text(l, W.shut_why[k]); if (!strncmp(W.shut[i].fstype, "ntfs", 4)) ntfs = TRUE; }
            gtk_widget_set_margin_start(l, 12);
            gtk_box_append(GTK_BOX(in), l);
        }
        if (ntfs)                                      /* §ro-run's words (2026-12-26 user): a command, not the Control Panel */
            gtk_box_append(GTK_BOX(in), para(_("Windows may have left its drive in use. Start Windows, open Terminal (Admin) and run "
                "«powercfg /h off», then shut down as usual (this also turns off Hibernate). If the drive still does not open, run "
                "«chkdsk C: /f» there, answer Y and restart Windows once."), FALSE));
    }
    GtkWidget *sc = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sc), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(sc), in);
    gtk_widget_set_vexpand(sc, TRUE);
    gtk_box_append(GTK_BOX(b), sc);
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8), *again = gtk_button_new_with_label(_("Search Again"));
    if (W.nshut) {
        W.find_open = gtk_button_new_with_label(_("Open and Search Them"));
        g_signal_connect(W.find_open, "clicked", G_CALLBACK(on_find_open), NULL);
        gtk_box_append(GTK_BOX(row), W.find_open);
    }
    g_signal_connect_swapped(again, "clicked", G_CALLBACK(find_again), NULL);
    gtk_box_append(GTK_BOX(row), again);
    gtk_box_append(GTK_BOX(b), row);
    return b;
}

static GtkWidget *page_volume(void)
{
    GtkWidget *b = vbox();
    if (W.move) {
        char n[300], u[24];
        human(W.used, u, sizeof u);
        snprintf(n, sizeof n, _("Choose the volume to move OS Adapter to. Its machines and disks need %s."), u);
        gtk_box_append(GTK_BOX(b), para(n, FALSE));
    } else
    gtk_box_append(GTK_BOX(b), para(_("Choose the volume to install OS Adapter on. Machines and their disk images "
        "are stored there, so choose one with plenty of free space."), FALSE));
    W.vol_list = gtk_list_box_new();
    gtk_widget_add_css_class(W.vol_list, "boxed-list");
    char err[200];
    W.nvol = osi_volumes(W.vols, 64, err, sizeof err);
    int first_ok = -1, windows = 0;
    for (int i = 0; i < W.nvol; i++) {
        osi_volume_t *v = &W.vols[i];
        char main[300], sub[OSI_PATH_CAP + 600], to[OSI_PATH_CAP], sz[24], av[24];
        human(v->size, sz, sizeof sz);
        human(v->avail, av, sizeof av);
        volume_name(v, main, sizeof main);
        if (!strncmp(v->fstype, "ntfs", 4)) windows = 1;
        const char *why = vol_state_text(v->state);
        gboolean ok = v->state == OSI_VOL_OK || v->state == OSI_VOL_FAT32;
        if (W.move && ok && i == W.old_vol) { ok = FALSE; why = _("OS Adapter is here now."); }
        else if (W.move && ok && v->avail < W.used + OSI_PROGRAM_ROOM) { ok = FALSE; why = _("Cannot be used: not enough free space."); }
        else if (!W.move && ok && v->mount[0] && v->avail < OSI_PROGRAM_ROOM && !folder_for(i, to, sizeof to)) { ok = FALSE; why = _("Cannot be used: not enough free space."); }
        if (v->mount[0]) snprintf(sub, sizeof sub, _("%s, %s free (%s)"), v->fstype, av, v->dev);
        else             snprintf(sub, sizeof sub, "%s, %s (%s)", v->fstype, sz, v->dev);
        if (ok && v->mount[0]) {
            const int there = folder_for(i, to, sizeof to);
            size_t l = strlen(sub);
            snprintf(sub + l, sizeof sub - l, there ? _("\nInstalled here already:  %s") : _("\nInstall folder:  %s"), to);
        }
        if (why[0]) { size_t l = strlen(sub); snprintf(sub + l, sizeof sub - l, "\n%s", why); }
        gtk_list_box_append(GTK_LIST_BOX(W.vol_list), list_row(main, sub, ok));
        if (ok && first_ok < 0) first_ok = i;
    }
    if (windows)                                       /* §ext4-find: Windows reaches only these */
        gtk_box_append(GTK_BOX(b), para(_("To manage OS Adapter from Windows as well, choose an NTFS or exFAT volume. "
            "Windows cannot open Linux file systems."), TRUE));
    if (W.vol < 0) W.vol = first_ok;
    if (W.vol >= 0)
        gtk_list_box_select_row(GTK_LIST_BOX(W.vol_list), gtk_list_box_get_row_at_index(GTK_LIST_BOX(W.vol_list), W.vol));
    GtkWidget *sc = gtk_scrolled_window_new();
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(sc), W.vol_list);
    gtk_widget_set_vexpand(sc, TRUE);
    gtk_box_append(GTK_BOX(b), sc);
    return b;
}

static void default_folder(void)
{
    if (W.vol < 0) W.folder[0] = 0;
    else folder_for(W.vol, W.folder, sizeof W.folder);
}

static GtkWidget *page_folder(void)
{
    GtkWidget *b = vbox();
    gtk_box_append(GTK_BOX(b), para(W.move ? _("The folder to move OS Adapter to:") : _("The folder to install OS Adapter in:"), FALSE));
    W.folder_entry = gtk_entry_new();
    gtk_editable_set_text(GTK_EDITABLE(W.folder_entry), W.folder);
    gtk_box_append(GTK_BOX(b), W.folder_entry);
    gtk_box_append(GTK_BOX(b), para(_("OS Adapter, its machines and their disk images are stored in this folder. "
        "Other operating systems on this computer that can read this volume can open the folder and copy disk images out."), TRUE));
    return b;
}

static GtkWidget *page_boot(void)
{
    GtkWidget *b = vbox();
    char why[300];
    const int can = osi_linux_menu_can(why, sizeof why);
    W.menu_box = NULL;
    if (!uefi()) {
        gtk_box_append(GTK_BOX(b), para(can ? _("This computer starts without UEFI, so OS Adapter is added to this Linux's "
            "GRUB menu. The other entries in that menu do not change.") : _("This computer starts without UEFI, and this Linux "
            "has no GRUB menu to add OS Adapter to. Install on a removable drive instead."), FALSE));
        gtk_widget_set_sensitive(W.next, can);
        W.menu = 1;
        return b;
    }
    gtk_box_append(GTK_BOX(b), para(_("OS Adapter is added at the end of the computer's boot menu. That is the menu the "
        "firmware shows when you press a key such as F8, F11 or F12 as the computer starts. What the computer starts "
        "by default does not change."), FALSE));
    W.menu_box = choice(_("Also add OS Adapter and its machines to this Linux's GRUB menu"), can
        ? _("The other entries in that menu stay as they are. If the menu is hidden now, it will be shown for a few "
            "seconds when the computer starts.")
        : _("Not available: this Linux has no GRUB, or the computer starts with the GRUB of another operating system, "
            "which only that system may change."));
    gtk_check_button_set_active(GTK_CHECK_BUTTON(W.menu_box), can && W.menu);
    gtk_widget_set_sensitive(W.menu_box, can);
    gtk_box_append(GTK_BOX(b), W.menu_box);
    return b;
}

/* §mok: the Secure Boot page is shown only when there is something to do — a certificate to enroll */
static gboolean mok_needed(void)
{
    return W.purpose == 1 && secure_boot_on() && !sb_enrolled();
}

static GtkWidget *page_checks(void)
{
    GtkWidget *b = vbox();
    /* OS Adapter comes signed with the project key; its certificate is enrolled once at the next start */
    gtk_box_append(GTK_BOX(b), para(_("This computer has Secure Boot on. To start OS Adapter, the computer has to enroll "
        "the OS Adapter certificate once."), FALSE));
    gtk_box_append(GTK_BOX(b), para(_("The next time the computer starts, a blue «MOK management» screen appears. Choose "
        "Enroll MOK, Continue and Yes in turn, then type the password you set here."), FALSE));
    W.mok1 = gtk_password_entry_new();
    W.mok2 = gtk_password_entry_new();
    gtk_box_append(GTK_BOX(b), para(_("Password to type on that screen (used once):"), TRUE));
    gtk_box_append(GTK_BOX(b), W.mok1);
    gtk_box_append(GTK_BOX(b), para(_("Confirm password:"), TRUE));
    gtk_box_append(GTK_BOX(b), W.mok2);
    return b;
}

static GtkWidget *page_summary(void)
{
    GtkWidget *b = vbox();
    char s[1600], nm[300] = "?", vol[400] = "?";
    if (W.vol >= 0) {
        volume_name(&W.vols[W.vol], nm, sizeof nm);
        snprintf(vol, sizeof vol, "%s, %s", nm, W.vols[W.vol].fstype);
    }
    const char *menu = !uefi() ? _("this Linux's GRUB menu")
                     : W.menu ? _("the computer's boot menu and this Linux's GRUB menu") : _("the computer's boot menu");
    if (W.purpose == 2) {
        char sz[24] = "?";
        if (W.disk >= 0) human(W.disks[W.disk].size, sz, sizeof sz);
        gtk_box_append(GTK_BOX(b), para(_("Setup is ready to install on the removable drive. Check the details below, then press Erase and Install."), FALSE));
        snprintf(s, sizeof s, _("Drive to erase:  %s (%s, %s)"), W.disk >= 0 ? W.disks[W.disk].model : "?",
                 sz, W.disk >= 0 ? W.disks[W.disk].dev : "?");
    } else if (W.remove) {
        gtk_box_append(GTK_BOX(b), para(_("Setup is ready to remove OS Adapter from the boot menu. Check the details below, then press Remove."), FALSE));
        snprintf(s, sizeof s, _("Installation:  %s\nVolume:  %s"), W.folder, vol);
    } else if (W.purpose == 3) {
        gtk_box_append(GTK_BOX(b), para(_("The management programs are ready to be installed."), FALSE));
        snprintf(s, sizeof s, _("OS Adapter to manage (not changed):  %s"), W.folder);
    } else if (W.move) {
        gtk_box_append(GTK_BOX(b), para(_("Setup is ready to move OS Adapter. Check the details below, then press Move."), FALSE));
        snprintf(s, sizeof s, _("From:  %s\nTo:  %s\nVolume:  %s"), W.from, W.folder, vol);
    } else if (W.change) {
        gtk_box_append(GTK_BOX(b), para(_("Setup is ready to change OS Adapter. Check the details below, then press Change."), FALSE));
        snprintf(s, sizeof s, _("Installation:  %s\nVolume:  %s\nBoot menu:  %s"), W.folder, vol, menu);
    } else {
        gtk_box_append(GTK_BOX(b), para(_("Setup is ready to install OS Adapter. Check the details below, then press Install."), FALSE));
        snprintf(s, sizeof s, _("Install folder:  %s\nVolume:  %s\nBoot menu:  %s"), W.folder, vol, menu);
    }
    GtkWidget *d = para(s, FALSE);
    gtk_widget_set_margin_start(d, 12);
    gtk_box_append(GTK_BOX(b), d);
    if (W.remove) {
        gtk_box_append(GTK_BOX(b), para(_("The install folder is kept, with the machines and disks in it."), FALSE));
        if (!W.sure) gtk_box_append(GTK_BOX(b), para(_("This OS Adapter was not installed from this Linux. After this, it is no "
            "longer in this computer's boot menu."), FALSE));
    }
    if (W.move) gtk_box_append(GTK_BOX(b), para(_("Machines, disks, snapshots, and the CD and floppy images the machines use "
        "are all copied and checked first. Only then does the boot menu change to the new place; until then the "
        "installation stays where it is."), FALSE));
    if (W.purpose == 1 && W.mokpw[0])                 /* §mok */
        gtk_box_append(GTK_BOX(b), para(_("Secure Boot:  the next time the computer starts, enroll the OS Adapter certificate "
                                          "once on the blue «MOK management» screen."), FALSE));
    if (W.purpose == 2)                               /* §mok: the stick's GRUB is not signed (yet) */
        gtk_box_append(GTK_BOX(b), para(_("The removable drive's boot loader is not signed yet. A computer with Secure Boot on "
            "does not start from it: turn Secure Boot off in that computer's firmware settings."), TRUE));
    gtk_box_append(GTK_BOX(b), para(_("You will be asked for an administrator password once."), TRUE));
    return b;
}

static gboolean pulse(gpointer d)
{
    (void)d;
    if (!W.running || W.cur != P_RUN || !W.bar) return G_SOURCE_REMOVE;
    gtk_progress_bar_pulse(GTK_PROGRESS_BAR(W.bar));
    return G_SOURCE_CONTINUE;
}

/* The tool's own (English) output: folded away under «Details» */
static GtkWidget *log_view(void)
{
    GtkWidget *v = gtk_text_view_new_with_buffer(W.logbuf);
    gtk_text_view_set_editable(GTK_TEXT_VIEW(v), FALSE);
    gtk_text_view_set_monospace(GTK_TEXT_VIEW(v), TRUE);
    GtkWidget *sc = gtk_scrolled_window_new();
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(sc), v);
    gtk_widget_set_vexpand(sc, TRUE);
    GtkWidget *x = gtk_expander_new(_("Details"));
    gtk_expander_set_child(GTK_EXPANDER(x), sc);
    gtk_expander_set_resize_toplevel(GTK_EXPANDER(x), FALSE);
    gtk_widget_set_vexpand(x, TRUE);
    return x;
}

static GtkWidget *page_run(void)
{
    GtkWidget *b = vbox();
    gtk_box_append(GTK_BOX(b), para(W.remove ? _("Removing OS Adapter from the boot menu.")
        : W.move ? _("Moving OS Adapter. Do not start OS Adapter until this is finished.")
        : W.purpose == 2 ? _("Installing on the removable drive. This may take a few minutes.")
        : W.purpose == 3 ? _("Installing the management programs.")
        : W.change ? _("Changing OS Adapter. This takes about a minute.")
        : _("Installing OS Adapter. This takes about a minute."), FALSE));
    W.bar = gtk_progress_bar_new();
    gtk_progress_bar_set_show_text(GTK_PROGRESS_BAR(W.bar), W.move);
    gtk_progress_bar_set_text(GTK_PROGRESS_BAR(W.bar), "");
    gtk_box_append(GTK_BOX(b), W.bar);
    if (!W.logbuf) W.logbuf = gtk_text_buffer_new(NULL);
    gtk_text_buffer_set_text(W.logbuf, "", 0);
    gtk_box_append(GTK_BOX(b), log_view());
    return b;
}

/* §ins-move — the old folder: deleted only when asked, and asked twice */
static void forget_done(GObject *src, GAsyncResult *res, gpointer d)
{
    (void)d;
    W.forgot = g_subprocess_wait_check_finish(G_SUBPROCESS(src), res, NULL);
    W.running = FALSE;
    if (W.cur != P_DONE) return;
    set_text(W.forget_l, W.forgot ? _("The old folder is deleted.") : _("The old folder could not be deleted."));
    gtk_widget_set_visible(W.forget, !W.forgot);
    gtk_widget_set_sensitive(W.forget, TRUE);
    gtk_widget_set_sensitive(W.next, TRUE);
    gtk_button_set_label(GTK_BUTTON(W.forget), _("Delete the old folder"));
    W.forget_armed = 0;
}
static void on_forget(GtkButton *btn, gpointer d)
{
    (void)d;
    if (!W.forget_armed) { W.forget_armed = 1; gtk_button_set_label(btn, _("Press again to delete everything in the old folder")); return; }
    const char *argv[8]; int n = 0;
    if (geteuid() != 0) argv[n++] = "pkexec";
    argv[n++] = "osa-install"; argv[n++] = "move-forget"; argv[n++] = "--dest"; argv[n++] = W.from; argv[n] = NULL;
    GSubprocess *sp = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_NONE, NULL);
    if (!sp) return;
    W.running = TRUE;
    gtk_widget_set_sensitive(W.forget, FALSE);
    gtk_widget_set_sensitive(W.next, FALSE);
    set_text(W.forget_l, _("Deleting the old folder..."));
    g_subprocess_wait_check_async(sp, NULL, forget_done, NULL);
}

static GtkWidget *page_done(void)
{
    GtkWidget *b = vbox();
    W.forget = NULL;
    if (W.remove && !W.ok) {
        gtk_box_append(GTK_BOX(b), para(_("OS Adapter was not removed from the boot menu."), FALSE));
        if (W.why[0]) gtk_box_append(GTK_BOX(b), para(W.why, TRUE));
        gtk_box_append(GTK_BOX(b), log_view());
    } else if (W.remove) {
        char s[OSI_PATH_CAP + 400];
        gtk_box_append(GTK_BOX(b), para(_("OS Adapter was removed from the boot menu."), FALSE));
        snprintf(s, sizeof s, _("The install folder is still there:\n%s\nIf you no longer need its machines and disks, you can delete it."), W.folder);
        gtk_box_append(GTK_BOX(b), para(s, FALSE));
        gtk_box_append(GTK_BOX(b), para(_("The management programs stay on this Linux. To remove them too, remove the os-adapter package."), FALSE));
    } else if (W.move && !W.ok) {
        gtk_box_append(GTK_BOX(b), para(_("OS Adapter was not moved. The installation is still where it was."), FALSE));
        if (W.why[0]) gtk_box_append(GTK_BOX(b), para(!strcmp(W.why, "cancelled") ? _("The move was cancelled.") : W.why, TRUE));
        if (strcmp(W.why, "cancelled")) gtk_box_append(GTK_BOX(b), log_view());
    } else if (W.move) {
        char s[OSI_PATH_CAP + 400];
        gtk_box_append(GTK_BOX(b), para(_("OS Adapter is moved. It starts the same way as before."), FALSE));
        snprintf(s, sizeof s, _("The old folder is no longer used:\n%s\nYou can delete it now, or keep it until you have "
                                "seen OS Adapter start from the new place."), W.from);
        W.forget_l = para(s, FALSE);
        gtk_box_append(GTK_BOX(b), W.forget_l);
        W.forget_armed = 0;
        W.forget = gtk_button_new_with_label(_("Delete the old folder"));
        gtk_widget_set_halign(W.forget, GTK_ALIGN_START);
        g_signal_connect(W.forget, "clicked", G_CALLBACK(on_forget), NULL);
        gtk_box_append(GTK_BOX(b), W.forget);
    } else if (!W.ok) {
        gtk_box_append(GTK_BOX(b), para(W.purpose == 2 && !W.erasing ? _("OS Adapter was not installed on the removable drive. Nothing on the "
            "drive was changed.") : W.purpose == 2 ? _("OS Adapter was not installed on the removable drive. What was on "
            "the drive may already be erased.") : W.purpose == 3 ? _("The management programs were not set up. Nothing was changed.") : _("Setup did not finish. Unless the details below say otherwise, the boot menu was not "
            "changed."), FALSE));
        if (W.why[0]) gtk_box_append(GTK_BOX(b), para(W.why, TRUE));
        gtk_box_append(GTK_BOX(b), log_view());
    } else if (W.purpose == 2)
        gtk_box_append(GTK_BOX(b), para(_("OS Adapter is installed on the removable drive. To start a computer from it, open that "
            "computer's boot menu as it starts (often with F12, F11 or F8) and choose the drive."), FALSE));
    else if (W.purpose == 3) {
        gtk_box_append(GTK_BOX(b), para(_("The management programs are installed."), FALSE));
        gtk_box_append(GTK_BOX(b), para(_("To manage the machines and disks, open «Machine Manager (OS Adapter)» in the applications menu."), FALSE));
    } else {
        gtk_box_append(GTK_BOX(b), para(W.change ? _("OS Adapter is changed.") : _("OS Adapter is installed."), FALSE));
        gtk_box_append(GTK_BOX(b), para(!uefi() ? _("Restart the computer and choose «OS Adapter Manager» in the GRUB menu.")
            : W.menu ? _("Restart the computer, then choose «OS Adapter Manager» in the GRUB menu, or «OS Adapter» in the "
                         "computer's boot menu (often opened with F8, F11 or F12).")
            : _("Restart the computer, open its boot menu (often with F8, F11 or F12) and choose «OS Adapter»."), FALSE));
    }
    if (W.ok && W.purpose == 1 && W.warn[0]) {          /* §luks-tpm — warned, and the install went on */
        gtk_box_append(GTK_BOX(b), para(_("Note: an encrypted disk on this computer is unlocked by the TPM, and this "
            "installation changes what the TPM checks. The next time the computer starts, the disk's passphrase (or "
            "recovery key) is asked once. After that, enroll the TPM key again with the command below:"), FALSE));
        GtkWidget *l = para(W.warn, TRUE);
        gtk_label_set_selectable(GTK_LABEL(l), TRUE);
        gtk_box_append(GTK_BOX(b), l);
    }
    return b;
}

static void usb_again(void) { show(P_USB, FALSE); }

static GtkWidget *page_usb(void)
{
    GtkWidget *b = vbox();
    gtk_box_append(GTK_BOX(b), para(_("Choose the removable drive to install on: a USB stick, an external SSD or the like. Everything on it is erased."), FALSE));
    W.usb_list = gtk_list_box_new();
    gtk_widget_add_css_class(W.usb_list, "boxed-list");
    char err[200];
    W.ndisk = osi_disks(W.disks, 32, err, sizeof err);
    int first = -1, shown = 0;
    for (int i = 0; i < W.ndisk; i++) {
        osi_disk_t *d = &W.disks[i];
        if (!d->removable || d->system) continue;
        char sz[24], sub[200];
        human(d->size, sz, sizeof sz);
        const gboolean big = d->size >= (1ull << 30);              /* the payload + the ESP need ~0.7 GB */
        snprintf(sub, sizeof sub, "%s (%s)%s%s", sz, d->dev, big ? "" : "\n", big ? "" : _("Too small: at least 1 GB is needed."));
        GtkWidget *row = list_row(d->model[0] ? d->model : d->dev, sub, big);
        g_object_set_data(G_OBJECT(row), "disk", GINT_TO_POINTER(i + 1));
        gtk_list_box_append(GTK_LIST_BOX(W.usb_list), row);
        if (first < 0 && big) first = shown;
        shown++;
    }
    if (!shown) gtk_box_append(GTK_BOX(b), para(_("No removable drive is connected. Connect one and press Search Again."), TRUE));
    if (first >= 0) gtk_list_box_select_row(GTK_LIST_BOX(W.usb_list), gtk_list_box_get_row_at_index(GTK_LIST_BOX(W.usb_list), first));
    gtk_box_append(GTK_BOX(b), W.usb_list);
    GtkWidget *again = gtk_button_new_with_label(_("Search Again"));
    gtk_widget_set_halign(again, GTK_ALIGN_START);
    g_signal_connect_swapped(again, "clicked", G_CALLBACK(usb_again), NULL);
    gtk_box_append(GTK_BOX(b), again);
    return b;
}

static GtkWidget *page_usbwarn(void)
{
    GtkWidget *b = vbox();
    char s[600], sz[24] = "?";
    if (W.disk >= 0) human(W.disks[W.disk].size, sz, sizeof sz);
    snprintf(s, sizeof s, _("Everything on %s (%s, %s) will be erased. The drive is then divided into a small boot "
             "partition and an exFAT volume that holds OS Adapter."),
             W.disk >= 0 ? W.disks[W.disk].model : "?", sz, W.disk >= 0 ? W.disks[W.disk].dev : "?");
    gtk_box_append(GTK_BOX(b), para(s, FALSE));
    W.usb_ack = choice(_("I understand that everything on this drive will be erased"), NULL);
    gtk_box_append(GTK_BOX(b), W.usb_ack);
    return b;
}

static const char *page_title(int p)
{
    switch (p) {
    case P_LANG:    return "Language / 언어";
    case P_NOTICE:  return _("OS Adapter Setup");
    case P_PURPOSE: return _("Setup type");
    case P_THERE:   return _("Already installed");
    case P_VOLUME:  return W.move ? _("Where to move") : _("Where to install");
    case P_FOLDER:  return _("Install folder");
    case P_BOOT:    return _("Boot menu");
    case P_CHECKS:  return _("Secure Boot");
    case P_SUMMARY: return _("Ready");
    case P_RUN:     return W.remove ? _("Removing") : W.move ? _("Moving") : W.change ? _("Changing") : _("Installing");
    case P_DONE:    return W.remove ? (W.ok ? _("Removed") : _("Not removed")) : W.ok ? (W.move ? _("Moved") : W.change ? _("Changed") : _("Installed"))
                                : (W.move ? _("Not moved") : _("Not finished"));
    case P_USB:     return _("Removable drive");
    case P_USBWARN: return _("Erase the drive");
    case P_FIND:    return W.purpose == 1 ? _("Already installed") : _("OS Adapter to manage");
    }
    return "";
}

static GtkWidget *make_page(int p)
{
    switch (p) {
    case P_LANG: return page_lang();       case P_NOTICE: return page_notice();
    case P_PURPOSE: return page_purpose(); case P_VOLUME: return page_volume();
    case P_THERE: return page_there();
    case P_FOLDER: return page_folder();   case P_BOOT: return page_boot();
    case P_CHECKS: return page_checks();   case P_SUMMARY: return page_summary();
    case P_RUN: return page_run();         case P_DONE: return page_done();
    case P_USB: return page_usb();         case P_USBWARN: return page_usbwarn();
    case P_FIND: return page_find();
    }
    return vbox();
}

/* Pages are made when shown (they read the choices made before them). */
static void show(int p, gboolean push)
{
    if (push && W.cur != p) W.hist[W.nhist++] = W.cur;
    if (W.page[p]) gtk_stack_remove(GTK_STACK(W.stack), W.page[p]);
    if (p == P_BOOT) gtk_widget_set_sensitive(W.next, TRUE);       /* (the page turns it off where nothing can be done) */
    W.page[p] = make_page(p);
    gtk_stack_add_named(GTK_STACK(W.stack), W.page[p], page_id[p]);
    gtk_stack_set_visible_child(GTK_STACK(W.stack), W.page[p]);
    W.cur = p;
    set_text(W.title, page_title(p));
    gtk_window_set_title(GTK_WINDOW(W.win), p == P_LANG ? OSI_NAME_SETUP : _("Installer (OS Adapter)"));
    status("");
    gtk_widget_set_sensitive(W.back, W.nhist > 0 && p != P_RUN && p != P_DONE);
    const gboolean stop = p == P_RUN && W.move;             /* §ins-move: it can take long */
    gtk_button_set_label(GTK_BUTTON(W.back), stop ? _("Cancel") : _("Back"));
    if (stop) gtk_widget_set_sensitive(W.back, TRUE);
    const char *nx = p == P_SUMMARY ? (W.purpose == 2 ? _("Erase and Install") : W.remove ? _("Remove") : W.move ? _("Move") : W.change ? _("Change") : _("Install"))
                   : p == P_DONE ? _("Close") : _("Next");
    gtk_button_set_label(GTK_BUTTON(W.next), nx);
    if (p == P_FIND) gtk_widget_set_sensitive(W.next, W.purpose == 1 || (W.find_list && gtk_list_box_get_selected_row(GTK_LIST_BOX(W.find_list))));
    else if (p != P_BOOT) gtk_widget_set_sensitive(W.next, p != P_RUN);
}

/* ---- the privileged run -------------------------------------------------------- */

static void log_append(const char *s)
{
    GtkTextIter end;
    gtk_text_buffer_get_end_iter(W.logbuf, &end);
    gtk_text_buffer_insert(W.logbuf, &end, s, -1);
}

static void on_line(GObject *src, GAsyncResult *res, gpointer data)
{
    (void)data;
    gsize n;
    char *line = g_data_input_stream_read_line_finish(G_DATA_INPUT_STREAM(src), res, &n, NULL);
    if (!line) return;
    unsigned long long dn, tot; int at = 0;
    if (W.move && sscanf(line, "progress\t%llu\t%llu\t%n", &dn, &tot, &at) == 2 && at) {
        if (W.cur == P_RUN && W.bar && tot > 1) {
            char t[400], a[24], z[24];
            const gboolean chk = !strncmp(line + at, "check: ", 7);
            human(dn, a, sizeof a); human(tot, z, sizeof z);
            snprintf(t, sizeof t, chk ? _("Checking %.200s (%s / %s)") : _("Copying %.200s (%s / %s)"), line + at + (chk ? 7 : 0), a, z);
            gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(W.bar), (double)dn / (double)tot);
            gtk_progress_bar_set_text(GTK_PROGRESS_BAR(W.bar), t);
        }
        g_free(line);
        g_data_input_stream_read_line_async(G_DATA_INPUT_STREAM(src), G_PRIORITY_DEFAULT, NULL, on_line, NULL);
        return;
    }
    log_append(line); log_append("\n");
    if (!strncmp(line, "osa-install: ", 13)) snprintf(W.why, sizeof W.why, "%s", line + 13);
    if (strstr(line, "Partitioning")) W.erasing = TRUE;
    if (W.move && strstr(line, "step: changing the boot menu")) gtk_widget_set_sensitive(W.back, FALSE);      /* too late to stop */
    if (strstr(line, "not in this Linux's GRUB menu")) W.menu = 0;        /* found out with the administrator's rights */
    {   static const char tag[] = "[osa-install] warning: ";
        if (!strncmp(line, tag, sizeof tag - 1)) {
            size_t k = strlen(W.warn);
            snprintf(W.warn + k, sizeof W.warn - k, "%s\n", line + sizeof tag - 1);
        } }
    g_free(line);
    g_data_input_stream_read_line_async(G_DATA_INPUT_STREAM(src), G_PRIORITY_DEFAULT, NULL, on_line, NULL);
}

static void on_done(GObject *src, GAsyncResult *res, gpointer data)
{
    (void)data;
    GError *e = NULL;
    W.ok = g_subprocess_wait_check_finish(G_SUBPROCESS(src), res, &e);
    if (e) { log_append(e->message); log_append("\n"); g_error_free(e); }
    W.running = FALSE;
    W.sp = NULL;
    show(P_DONE, TRUE);
}

static void run_privileged(void)
{
    const char *argv[20];
    W.why[0] = 0;
    W.erasing = FALSE;
    int n = 0;
    if (geteuid() != 0) argv[n++] = "pkexec";
    argv[n++] = "osa-install";
    if (W.purpose == 2) {
        argv[n++] = "usb"; argv[n++] = "--device"; argv[n++] = W.disks[W.disk].dev;
        argv[n++] = "--payload"; argv[n++] = W.payload; argv[n++] = "--yes";
    } else if (W.purpose == 3) {
        argv[n++] = "bundle"; argv[n++] = "--dest"; argv[n++] = W.folder;
    } else if (W.remove) {
        argv[n++] = "uninstall"; argv[n++] = "--dest"; argv[n++] = W.folder;
    } else if (W.move) {
        argv[n++] = "move"; argv[n++] = "--payload"; argv[n++] = W.payload; argv[n++] = "--from"; argv[n++] = W.from;
        argv[n++] = "--dest"; argv[n++] = W.folder; argv[n++] = "--mok-password-stdin"; argv[n++] = "--cancel-on-stdin";
        if (!W.sure) { argv[n++] = "--grub-menu"; argv[n++] = W.menu ? "yes" : "no"; }
    } else {
        argv[n++] = "install"; argv[n++] = "--payload"; argv[n++] = W.payload; argv[n++] = "--dest"; argv[n++] = W.folder;
        argv[n++] = "--mok-password-stdin";               /* §mok — empty line when Secure Boot is off */
        if (!W.menu) { argv[n++] = "--grub-menu"; argv[n++] = "no"; }
    }
    argv[n] = NULL;
    GError *e = NULL;
    GSubprocess *sp = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_STDIN_PIPE | G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                                        G_SUBPROCESS_FLAGS_STDERR_MERGE, &e);
    if (!sp) { log_append(e->message); g_error_free(e); W.ok = FALSE; show(P_DONE, TRUE); return; }
    {   /* the MOK password on stdin, never on a command line */
        GOutputStream *in = g_subprocess_get_stdin_pipe(sp);
        char line[160];
        snprintf(line, sizeof line, "%s\n", W.mokpw);
        g_output_stream_write_all(in, line, strlen(line), NULL, NULL, NULL);
        if (!W.move) g_output_stream_close(in, NULL, NULL); else { g_output_stream_flush(in, NULL, NULL); W.sp = sp; }
        memset(line, 0, sizeof line);
    }
    W.running = TRUE;
    if (!W.move) g_timeout_add(120, pulse, NULL);
    GDataInputStream *in = g_data_input_stream_new(g_subprocess_get_stdout_pipe(sp));
    g_data_input_stream_read_line_async(in, G_PRIORITY_DEFAULT, NULL, on_line, NULL);
    g_subprocess_wait_check_async(sp, NULL, on_done, NULL);
}

/* ---- navigation ---------------------------------------------------------------- */

static void set_language(gboolean ko)
{
    W.korean = ko;
    tr_load(ko ? "ko" : NULL);
}

static int selected(GtkWidget *list)
{
    GtkListBoxRow *r = gtk_list_box_get_selected_row(GTK_LIST_BOX(list));
    return r ? gtk_list_box_row_get_index(r) : -1;
}

/* §mok: the Secure Boot page only when a certificate is to be enrolled */
static void after_boot(void)
{
    W.mokpw[0] = 0;
    W.mok1 = W.mok2 = NULL;
    show(mok_needed() ? P_CHECKS : P_SUMMARY, TRUE);
}

/* §usb-busy: said here, before the administrator's password and before anything is erased */
static gboolean usb_busy(void)
{
    static const char *const fm[] = { "nautilus", "nemo", "thunar", "Thunar", "dolphin", "caja", "pcmanfm", "pcmanfm-qt" };
    char who[80], m[400];
    if (!osi_drive_in_use(W.disks[W.disk].dev, who, sizeof who)) return FALSE;
    for (size_t i = 0; i < G_N_ELEMENTS(fm); i++) if (!strcmp(who, fm[i])) {
        status(_("A file manager window is showing this drive. Close that window, then try again."));
        return TRUE;
    }
    snprintf(m, sizeof m, _("%s is using this drive. Close it, then try again."), who);
    status(m);
    return TRUE;
}

static void on_next(GtkButton *b, gpointer d)
{
    (void)b; (void)d;
    switch (W.cur) {
    case P_LANG:
        set_language(gtk_check_button_get_active(GTK_CHECK_BUTTON(W.lang_ko)));
        show(P_NOTICE, TRUE); break;
    case P_NOTICE: show(P_PURPOSE, TRUE); break;
    case P_PURPOSE:
        W.purpose = gtk_check_button_get_active(GTK_CHECK_BUTTON(W.purpose_usb)) ? 2 : gtk_check_button_get_active(GTK_CHECK_BUTTON(W.purpose_tools)) ? 3 : 1;
        W.change = W.move = W.remove = 0; W.pick[0] = 0;
        if (W.purpose == 3) {
            if (find_there() && W.sure) { status(_("OS Adapter is installed from this Linux, which can manage it already.")); break; }
            W.ntried = 0;
            show(P_FIND, TRUE); break;
        }
        if (W.purpose == 2) { show(P_USB, TRUE); break; }
        W.vol = -1;
        if (find_there()) { show(P_THERE, TRUE); break; }
        if (osi_fw_entry_there() && closed_volumes()) { W.ntried = 0; show(P_FIND, TRUE); break; }     /* §rm-any: on a volume not open yet */
        if (sb_unsigned()) { status(unsigned_text()); break; }
        show(P_VOLUME, TRUE); break;
    case P_THERE:
        W.move = gtk_check_button_get_active(GTK_CHECK_BUTTON(W.there_move));
        W.remove = W.there_remove && gtk_check_button_get_active(GTK_CHECK_BUTTON(W.there_remove));
        if (W.remove) {
            find_there();                              /* (as below) */
            W.change = 0; W.mokpw[0] = 0;
            show(P_SUMMARY, TRUE); break;
        }
        if (sb_unsigned()) { status(unsigned_text()); break; }
        if (W.move) {                                  /* §ins-move */
            char who[256], m[500];
            find_there();                              /* (W.vol · W.folder: the one that is there, also after Back) */
            if (osi_folder_in_use(W.folder, who, sizeof who)) {
                snprintf(m, sizeof m, _("%s is using OS Adapter. Close it, then try again."), _(who));     /* the Manager's own name has a translation */
                status(m); break;
            }
            snprintf(W.from, sizeof W.from, "%s", W.folder);
            W.old_vol = W.vol; W.vol = -1; W.change = 0;
            W.used = osi_used_by(W.from, 1);
            show(P_VOLUME, TRUE); break;
        }
        W.change = !(W.there_other && gtk_check_button_get_active(GTK_CHECK_BUTTON(W.there_other)));
        if (!W.change) { W.vol = -1; show(P_VOLUME, TRUE); break; }
        if (W.sure) {                                  /* as it was chosen for it */
            char m[16];
            osi_linux_conf_get("OSA_GRUB_MENU", m, sizeof m);
            W.menu = strcmp(m, "no") != 0;
        }
        show(P_BOOT, TRUE); break;
    case P_FIND: {
        const int i = W.find_list ? selected(W.find_list) : -1;
        if (W.opening) break;
        if (W.purpose == 1) {
            snprintf(W.pick, sizeof W.pick, "%s", i < 0 ? "" : W.found[i]);
            W.vol = -1;
            const gboolean there = i >= 0 && find_there();
            if (!there && sb_unsigned()) { status(unsigned_text()); break; }
            show(there ? P_THERE : P_VOLUME, TRUE); break;
        }
        if (i < 0) break;
        snprintf(W.folder, sizeof W.folder, "%s", W.found[i]);
        W.mokpw[0] = 0;
        show(P_SUMMARY, TRUE); break;
    }
    case P_VOLUME:
        W.vol = selected(W.vol_list);
        if (W.vol < 0) { status(_("Choose a volume.")); break; }
        default_folder();
        show(P_FOLDER, TRUE); break;
    case P_FOLDER:
        snprintf(W.folder, sizeof W.folder, "%s", gtk_editable_get_text(GTK_EDITABLE(W.folder_entry)));
        if (W.folder[0] != '/') { status(_("The folder must be a full path (starting with /).")); break; }
        if (W.move && W.sure) { after_boot(); break; }                  /* (moved: started as it was) */
        show(P_BOOT, TRUE); break;
    case P_BOOT:
        if (W.menu_box) W.menu = gtk_check_button_get_active(GTK_CHECK_BUTTON(W.menu_box));
        after_boot(); break;
    case P_CHECKS: {
        const char *a = gtk_editable_get_text(GTK_EDITABLE(W.mok1)), *c = gtk_editable_get_text(GTK_EDITABLE(W.mok2));
        gboolean ascii = TRUE;
        for (const char *q = a; *q; q++) if ((unsigned char)*q < 0x20 || (unsigned char)*q > 0x7e) ascii = FALSE;
        if (strlen(a) < 4) { status(_("The password must be at least 4 characters.")); break; }
        if (!ascii) { status(_("Use only English letters, digits and symbols: that screen takes only an English keyboard.")); break; }
        if (strcmp(a, c)) { status(_("The two passwords do not match.")); break; }
        snprintf(W.mokpw, sizeof W.mokpw, "%s", a);
        show(P_SUMMARY, TRUE); break;
    }
    case P_SUMMARY:
        if (W.purpose == 2 && usb_busy()) break;
        show(P_RUN, TRUE); run_privileged(); break;
    case P_USB: {
        GtkListBoxRow *r = gtk_list_box_get_selected_row(GTK_LIST_BOX(W.usb_list));
        if (!r) { status(_("Choose a drive.")); break; }
        W.disk = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(r), "disk")) - 1;
        show(P_USBWARN, TRUE); break;
    }
    case P_USBWARN:
        if (!gtk_check_button_get_active(GTK_CHECK_BUTTON(W.usb_ack))) {
            status(_("Tick the box to go on.")); break;
        }
        show(P_SUMMARY, TRUE); break;
    case P_DONE: gtk_window_destroy(GTK_WINDOW(W.win)); break;
    }
}

static void on_back(GtkButton *b, gpointer d)
{
    (void)b; (void)d;
    if (W.cur == P_RUN) {                                  /* Cancel: the tool sees its stdin end, and takes back what it copied */
        if (W.sp) g_output_stream_close(g_subprocess_get_stdin_pipe(W.sp), NULL, NULL);
        W.sp = NULL;
        gtk_widget_set_sensitive(W.back, FALSE);
        if (W.bar) gtk_progress_bar_set_text(GTK_PROGRESS_BAR(W.bar), _("Stopping and removing what was copied..."));
        return;
    }
    if (W.nhist > 0) show(W.hist[--W.nhist], FALSE);
}

/* ---- test hooks: page shots · an automatic ① ------------------------------------ */

/* FALSE = nothing to save: the window has no picture this moment (a page just changed, not laid out yet) */
static gboolean shot(const char *name)
{
    GdkPaintable *p = gtk_widget_paintable_new(W.win);
    int w = gtk_widget_get_width(W.win), h = gtk_widget_get_height(W.win);
    GtkSnapshot *s = gtk_snapshot_new();
    gdk_paintable_snapshot(p, s, w, h);
    GskRenderNode *node = gtk_snapshot_free_to_node(s);
    if (node) {
        GdkTexture *t = gsk_renderer_render_texture(gtk_native_get_renderer(GTK_NATIVE(W.win)), node, NULL);
        char path[OSI_PATH_CAP];
        snprintf(path, sizeof path, "%s/%02d-%s.png", W.shots, W.shot_n++, name);
        gdk_texture_save_to_png(t, path);
        g_object_unref(t);
        gsk_render_node_unref(node);
    } else g_printerr("shot %s: empty\n", name);
    g_object_unref(p);
    return node != NULL;
}

static int script_step;
static gboolean script_tick(gpointer d)
{
    (void)d;
    const char *mode = getenv("OSA_SETUP_AUTO");
    const gboolean tools = mode && !strcmp(mode, "bundle");
    static int opened;
    const gboolean rm = mode && !strcmp(mode, "remove"), move = mode && (!strcmp(mode, "move") || !strcmp(mode, "move-cancel")), install = move || rm || (mode && !strcmp(mode, "install"));
    if (W.running && W.cur == P_RUN && W.move && W.sp && !strcmp(mode, "move-cancel") && gtk_progress_bar_get_fraction(GTK_PROGRESS_BAR(W.bar)) > 0.02) {
        if (shot("run")) on_back(NULL, NULL);          /* no picture yet: the next tick */
    }
    if (W.running || W.opening) return G_SOURCE_CONTINUE;
    if (tools && W.cur == P_PURPOSE) gtk_check_button_set_active(GTK_CHECK_BUTTON(W.purpose_tools), TRUE);
    if (!mode && (W.cur == P_PURPOSE || W.cur == P_THERE) && gtk_label_get_text(GTK_LABEL(W.status))[0]) { shot("unsigned"); g_application_quit(g_application_get_default()); return G_SOURCE_REMOVE; }
    if (tools && W.cur == P_PURPOSE && gtk_label_get_text(GTK_LABEL(W.status))[0]) { shot("purpose-own"); g_application_quit(g_application_get_default()); return G_SOURCE_REMOVE; }
    const gboolean usb = mode && !strcmp(mode, "usb");              /* ② for real, on the first drive offered */
    if (usb && W.cur == P_PURPOSE) gtk_check_button_set_active(GTK_CHECK_BUTTON(W.purpose_usb), TRUE);
    if (usb && W.cur == P_SUMMARY && gtk_label_get_text(GTK_LABEL(W.status))[0]) { shot("summary-busy"); g_application_quit(g_application_get_default()); return G_SOURCE_REMOVE; }
    if (rm && W.cur == P_PURPOSE) gtk_check_button_set_active(GTK_CHECK_BUTTON(W.purpose_tools), FALSE);
    if (rm && W.cur == P_THERE && W.there_remove) gtk_check_button_set_active(GTK_CHECK_BUTTON(W.there_remove), TRUE);
    if (move && W.cur == P_THERE) gtk_check_button_set_active(GTK_CHECK_BUTTON(W.there_move), TRUE);
    if (move && W.cur == P_THERE && gtk_label_get_text(GTK_LABEL(W.status))[0]) { shot("there-busy"); g_application_quit(g_application_get_default()); return G_SOURCE_REMOVE; }
    if (move && W.cur == P_DONE && W.ok && !W.forgot) { shot(W.forget_armed ? "done-armed" : "done-moved"); on_forget(GTK_BUTTON(W.forget), NULL); return G_SOURCE_CONTINUE; }
    shot(page_id[W.cur]);
    if (W.cur == P_FIND && W.find_open && !opened) { opened = 1; on_find_open(GTK_BUTTON(W.find_open), NULL); return G_SOURCE_CONTINUE; }
    if (W.cur == P_FIND && !gtk_widget_get_sensitive(W.next)) { g_application_quit(g_application_get_default()); return G_SOURCE_REMOVE; }
    if (W.cur == P_DONE) {
        if (!install && !tools && !usb && W.purpose == 1) {             /* then the ② pages */
            W.nhist = 0; W.purpose = 2; show(P_PURPOSE, FALSE);
            gtk_check_button_set_active(GTK_CHECK_BUTTON(W.purpose_usb), TRUE);
            return G_SOURCE_CONTINUE;
        }
        g_application_quit(g_application_get_default());
        return G_SOURCE_REMOVE;
    }
    if (W.cur == P_SUMMARY && !install && !tools && !usb) { W.ok = TRUE; show(P_DONE, TRUE); return G_SOURCE_CONTINUE; }
    if (W.cur == P_USB && !W.usb_list) { g_application_quit(g_application_get_default()); return G_SOURCE_REMOVE; }
    if (W.cur == P_USB && !gtk_list_box_get_selected_row(GTK_LIST_BOX(W.usb_list))) {
        g_application_quit(g_application_get_default()); return G_SOURCE_REMOVE;     /* no stick: stop here */
    }
    if (W.cur == P_USBWARN) gtk_check_button_set_active(GTK_CHECK_BUTTON(W.usb_ack), TRUE);
    if (W.cur == P_CHECKS && !*gtk_editable_get_text(GTK_EDITABLE(W.mok1))) {
        /* §mok: type a password; the next tick shoots the filled page, then goes on (a snapshot
         * taken right after set_text, before the relayout, comes back empty) */
        gtk_editable_set_text(GTK_EDITABLE(W.mok1), "test1234");
        gtk_editable_set_text(GTK_EDITABLE(W.mok2), "test1234");
        return G_SOURCE_CONTINUE;
    }
    on_next(NULL, NULL);
    script_step++;
    return G_SOURCE_CONTINUE;
}

/* ---- the window ----------------------------------------------------------------- */

static void activate(GtkApplication *app, gpointer d)
{
    (void)d;
    gtk_window_set_default_icon_name("os-adapter-setup");
    W.win = gtk_application_window_new(app);
    gtk_window_set_title(GTK_WINDOW(W.win), OSI_NAME_SETUP);
    gtk_window_set_default_size(GTK_WINDOW(W.win), 720, 520);
    GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    W.title = gtk_label_new("");
    gtk_widget_add_css_class(W.title, "title-1");
    gtk_label_set_xalign(GTK_LABEL(W.title), 0);
    gtk_widget_set_margin_start(W.title, 24); gtk_widget_set_margin_top(W.title, 18);
    gtk_box_append(GTK_BOX(root), W.title);
    W.stack = gtk_stack_new();
    gtk_stack_set_transition_type(GTK_STACK(W.stack), GTK_STACK_TRANSITION_TYPE_NONE);
    gtk_widget_set_vexpand(W.stack, TRUE);
    gtk_box_append(GTK_BOX(root), W.stack);
    GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_margin_start(bar, 24); gtk_widget_set_margin_end(bar, 24); gtk_widget_set_margin_bottom(bar, 16);
    W.status = gtk_label_new("");
    {   /* its own class: Greybird fills everything of class «error» with a colour, an empty line too */
        GtkCssProvider *css = gtk_css_provider_new();
        gtk_css_provider_load_from_data(css, ".osa-status { color: #d0202c; font-weight: bold; }", -1);
        gtk_style_context_add_provider_for_display(gdk_display_get_default(), GTK_STYLE_PROVIDER(css), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
        g_object_unref(css);
    }
    gtk_widget_add_css_class(W.status, "osa-status");
    gtk_label_set_wrap(GTK_LABEL(W.status), TRUE);
    gtk_widget_set_hexpand(W.status, TRUE);
    gtk_label_set_xalign(GTK_LABEL(W.status), 0);
    W.back = gtk_button_new_with_label("<");
    W.next = gtk_button_new_with_label(">");
    gtk_widget_add_css_class(W.next, "suggested-action");
    g_signal_connect(W.back, "clicked", G_CALLBACK(on_back), NULL);
    g_signal_connect(W.next, "clicked", G_CALLBACK(on_next), NULL);
    gtk_box_append(GTK_BOX(bar), W.status);
    gtk_box_append(GTK_BOX(bar), W.back);
    gtk_box_append(GTK_BOX(bar), W.next);
    gtk_box_append(GTK_BOX(root), bar);
    gtk_window_set_child(GTK_WINDOW(W.win), root);
    show(P_LANG, FALSE);
    gtk_window_present(GTK_WINDOW(W.win));
    if (W.shots) g_timeout_add(700, script_tick, NULL);
}

int main(int argc, char **argv)
{
    setlocale(LC_ALL, "");
    const char *lang = getenv("LANG");
    W.korean = lang && !strncmp(lang, "ko", 2);
    W.vol = W.disk = -1;
    W.purpose = osi_linux_tools_only() ? 3 : 1;
    W.menu = 1;
    /* the package's payload · the tar bundle's (tools/make-tarball.sh installs under /usr/local) */
    W.payload = getenv("OSA_PAYLOAD");
    if (!W.payload) W.payload = access("/usr/share/os-adapter/payload/bzImage", R_OK) == 0
                              ? "/usr/share/os-adapter/payload" : "/usr/local/share/os-adapter/payload";
    W.shots = getenv("OSA_SETUP_SHOTS");
    if (W.shots && getenv("OSA_SETUP_KO")) W.korean = 1;
    GtkApplication *app = gtk_application_new("org.os_adapter.Setup", G_APPLICATION_NON_UNIQUE);
    g_signal_connect(app, "activate", G_CALLBACK(activate), NULL);
    int rc = g_application_run(G_APPLICATION(app), argc, argv);
    g_object_unref(app);
    return rc;
}
