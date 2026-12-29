/*
 * install/osa_disks_gtk.c — «OS Adapter Disks», the image mount bundle for Linux (GTK4).
 * DESIGN-INSTALL-LAYOUT.md §이미지 마운트 (2026-11-25 user).
 *
 * A guest OS should feel like a multi-boot neighbour: from the OS that holds the install folder, its
 * disk is a few clicks away.  Pick a machine, mount its hard disks (several at once) INTO THIS OS —
 * they appear in the file manager like a USB stick (udisks: a loop device and its partitions, as the
 * user; the install folder is theirs — §owner).  A native window, as the installer wizard (user).
 * The machine side is the installer core's (osi_disks.c); English + Korean (gtk_tr.inc, «os-adapter»).
 *
 *   osa-disks [<install folder>]      (default: this computer's — /etc/default/os-adapter — else the
 *                                       first install found on a mounted volume, a boot USB included)
 * Test hooks: OSA_DISKS_SHOTS=DIR — shots of the first machine; with OSA_DISKS_AUTO=mount it also
 * mounts its first disk (shot), unmounts it (shot) and quits.
 */
#include <gtk/gtk.h>
#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "install/osi.h"

#ifndef OSA_LOCALEDIR
#define OSA_LOCALEDIR "/usr/share/locale"
#endif
static const char *tr(const char *s);
#define _(s) tr(s)
#include "install/gtk_tr.inc"

#define MAX_INST 16
#define MAX_MACH 256
#define MAX_DISK 8

static struct {
    GtkWidget *win, *inst_dd, *mach_list, *title, *disk_box, *status, *all_btn;
    char       inst[MAX_INST][OSI_PATH_CAP]; int ninst, icur;
    char       mach[MAX_MACH][256];          int nmach, mcur;
    osi_mdisk_t disk[MAX_DISK];              int ndisk;
    gboolean   busy;
    char       state_sig[4096];              /* what the disk rows show — rebuilt when it changes */
    const char *shots; int shot_n, script;
} D;

/* ---- the operation thread (udisks may ask for a password: never on the UI thread) ---- */

typedef struct { char img[OSI_PATH_CAP]; int mount; char err[512]; int rc; } job_t;

static void refresh_disks(gboolean force);

static void job_run(GTask *t, gpointer src, gpointer data, GCancellable *c)
{
    (void)src; (void)c;
    job_t *j = data;
    j->rc = j->mount ? osi_disk_mount(j->img, j->err, sizeof j->err) : osi_disk_unmount(j->img, j->err, sizeof j->err);
    g_task_return_boolean(t, TRUE);
}

static void job_done(GObject *src, GAsyncResult *res, gpointer data)
{
    (void)src; (void)res;
    job_t *j = data;
    D.busy = FALSE;
    if (j->rc != 0)    gtk_label_set_text(GTK_LABEL(D.status), j->err);
    else if (j->err[0]) gtk_label_set_text(GTK_LABEL(D.status), j->err);
    else               gtk_label_set_text(GTK_LABEL(D.status), j->mount ? _("Mounted - it is in your file manager.") : _("Unmounted."));
    g_free(j);
    refresh_disks(TRUE);
}

static void start_job(const char *img, int mount)
{
    if (D.busy) return;
    D.busy = TRUE;
    gtk_label_set_text(GTK_LABEL(D.status), mount ? _("Mounting...") : _("Unmounting..."));
    job_t *j = g_new0(job_t, 1);
    snprintf(j->img, sizeof j->img, "%s", img);
    j->mount = mount;
    GTask *t = g_task_new(NULL, NULL, job_done, j);
    g_task_set_task_data(t, j, NULL);
    g_task_run_in_thread(t, job_run);
    g_object_unref(t);
    refresh_disks(TRUE);                          /* buttons off while it works */
}

static void on_mount(GtkButton *b, gpointer d)   { (void)b; start_job(D.disk[GPOINTER_TO_INT(d)].path, 1); }
static void on_unmount(GtkButton *b, gpointer d) { (void)b; start_job(D.disk[GPOINTER_TO_INT(d)].path, 0); }

static void on_open(GtkButton *b, gpointer d)
{
    (void)b;
    GFile *f = g_file_new_for_path((const char *)d);
    GtkFileLauncher *l = gtk_file_launcher_new(f);
    gtk_file_launcher_launch(l, GTK_WINDOW(D.win), NULL, NULL, NULL);
    g_object_unref(l);
    g_object_unref(f);
}

/* «Mount All» / «Unmount All»: one after another on the same thread (one password prompt at most). */
typedef struct { char img[MAX_DISK][OSI_PATH_CAP]; int n, mount; char err[512]; } all_t;
static void all_run(GTask *t, gpointer src, gpointer data, GCancellable *c)
{
    (void)src; (void)c;
    all_t *a = data;
    for (int i = 0; i < a->n; i++) {
        char e[512];
        int rc = a->mount ? osi_disk_mount(a->img[i], e, sizeof e) : osi_disk_unmount(a->img[i], e, sizeof e);
        if (rc != 0 || e[0]) snprintf(a->err, sizeof a->err, "%s", e);
    }
    g_task_return_boolean(t, TRUE);
}
static void all_done(GObject *src, GAsyncResult *res, gpointer data)
{
    (void)src; (void)res;
    all_t *a = data;
    D.busy = FALSE;
    gtk_label_set_text(GTK_LABEL(D.status), a->err[0] ? a->err
                       : a->mount ? _("Mounted - it is in your file manager.") : _("Unmounted."));
    g_free(a);
    refresh_disks(TRUE);
}
static void on_all(GtkButton *b, gpointer d)
{
    (void)b; (void)d;
    if (D.busy) return;
    all_t *a = g_new0(all_t, 1);
    int any_mounted = 0;
    for (int i = 0; i < D.ndisk; i++) {
        if (!D.disk[i].path[0]) continue;
        osi_mpart_t mp[16]; int att = 0;
        osi_disk_state(D.disk[i].path, mp, 16, &att);
        if (att) any_mounted = 1;
    }
    a->mount = !any_mounted;
    for (int i = 0; i < D.ndisk; i++) if (D.disk[i].path[0]) snprintf(a->img[a->n++], OSI_PATH_CAP, "%s", D.disk[i].path);
    if (!a->n) { g_free(a); return; }
    D.busy = TRUE;
    gtk_label_set_text(GTK_LABEL(D.status), a->mount ? _("Mounting...") : _("Unmounting..."));
    GTask *t = g_task_new(NULL, NULL, all_done, a);
    g_task_set_task_data(t, a, NULL);
    g_task_run_in_thread(t, all_run);
    g_object_unref(t);
    refresh_disks(TRUE);
}

/* ---- the disk rows ------------------------------------------------------------- */

static GtkWidget *label(const char *t, gboolean dim, gboolean bold)
{
    GtkWidget *l = gtk_label_new(NULL);
    char *m = g_markup_printf_escaped(bold ? "<b>%s</b>" : dim ? "<span alpha='60%%'>%s</span>" : "%s", t);
    gtk_label_set_markup(GTK_LABEL(l), m);
    g_free(m);
    gtk_label_set_xalign(GTK_LABEL(l), 0);
    gtk_label_set_wrap(GTK_LABEL(l), TRUE);
    return l;
}

static void refresh_disks(gboolean force)
{
    /* what the rows would show now — rebuilt only when it changed (a 2 s poll: the file manager may eject) */
    char sig[4096] = "";
    osi_mpart_t mp[MAX_DISK][16]; int np[MAX_DISK], att[MAX_DISK];
    for (int i = 0; i < D.ndisk; i++) {
        np[i] = 0; att[i] = 0;
        if (D.disk[i].path[0]) np[i] = osi_disk_state(D.disk[i].path, mp[i], 16, &att[i]);
        size_t o = strlen(sig);
        snprintf(sig + o, sizeof sig - o, "%d:%d;", i, att[i]);
        for (int k = 0; k < np[i]; k++) { o = strlen(sig); snprintf(sig + o, sizeof sig - o, "%s|", mp[i][k].mnt); }
    }
    { size_t o = strlen(sig); snprintf(sig + o, sizeof sig - o, "b%d m%d", D.busy, D.mcur); }
    if (!force && !strcmp(sig, D.state_sig)) return;
    snprintf(D.state_sig, sizeof D.state_sig, "%s", sig);

    GtkWidget *c;
    while ((c = gtk_widget_get_first_child(D.disk_box))) gtk_box_remove(GTK_BOX(D.disk_box), c);
    int reachable = 0, any = 0;
    for (int i = 0; i < D.ndisk; i++) {
        osi_mdisk_t *d = &D.disk[i];
        GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
        gtk_widget_add_css_class(row, "card");
        gtk_widget_set_margin_bottom(row, 8);
        GtkWidget *txt = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
        gtk_widget_set_hexpand(txt, TRUE);
        gtk_widget_set_margin_start(txt, 12); gtk_widget_set_margin_top(txt, 8); gtk_widget_set_margin_bottom(txt, 8);
        char head[400], slot[64];
        snprintf(slot, sizeof slot, _("Hard Disk %d"), atoi(d->slot + 10));   /* d->slot = «Hard Disk N» */
        snprintf(head, sizeof head, "%s  ·  %s", slot, d->name);
        gtk_box_append(GTK_BOX(txt), label(head, FALSE, TRUE));
        GtkWidget *btns = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
        gtk_widget_set_valign(btns, GTK_ALIGN_CENTER);
        gtk_widget_set_margin_end(btns, 12);
        if (!d->path[0]) {
            gtk_box_append(GTK_BOX(txt), label(_(d->why), TRUE, FALSE));
        } else {
            reachable++;
            int mounted = 0;
            for (int k = 0; k < np[i]; k++) {
                if (!mp[i][k].mnt[0]) continue;
                mounted++;
                char m[OSI_PATH_CAP + 64];
                snprintf(m, sizeof m, "%s %s", _("Mounted at"), mp[i][k].mnt);
                gtk_box_append(GTK_BOX(txt), label(m, FALSE, FALSE));
                GtkWidget *o = gtk_button_new_with_label(_("Open"));
                g_signal_connect(o, "clicked", G_CALLBACK(on_open), g_strdup(mp[i][k].mnt));   /* (kept for the row's life) */
                gtk_widget_set_sensitive(o, !D.busy);
                gtk_box_append(GTK_BOX(btns), o);
            }
            if (!mounted) gtk_box_append(GTK_BOX(txt), label(att[i] ? _("Attached, nothing mounted") : _("Not mounted"), TRUE, FALSE));
            if (att[i]) any = 1;
            GtkWidget *b = gtk_button_new_with_label(att[i] ? _("Unmount") : _("Mount"));
            if (!att[i]) gtk_widget_add_css_class(b, "suggested-action");
            g_signal_connect(b, "clicked", G_CALLBACK(att[i] ? on_unmount : on_mount), GINT_TO_POINTER(i));
            gtk_widget_set_sensitive(b, !D.busy);
            gtk_box_append(GTK_BOX(btns), b);
        }
        gtk_box_append(GTK_BOX(row), txt);
        gtk_box_append(GTK_BOX(row), btns);
        gtk_box_append(GTK_BOX(D.disk_box), row);
    }
    if (D.ndisk == 0) gtk_box_append(GTK_BOX(D.disk_box), label(_("This machine has no hard disk."), TRUE, FALSE));
    gtk_button_set_label(GTK_BUTTON(D.all_btn), any ? _("Unmount All") : _("Mount All"));
    gtk_widget_set_visible(D.all_btn, reachable > 1);
    gtk_widget_set_sensitive(D.all_btn, !D.busy);
}

static gboolean poll_tick(gpointer d) { (void)d; if (!D.busy) refresh_disks(FALSE); return G_SOURCE_CONTINUE; }

static void select_machine(int m)
{
    D.mcur = m;
    D.ndisk = m >= 0 && m < D.nmach ? osi_machine_disks(D.inst[D.icur], D.mach[m], D.disk, MAX_DISK) : 0;
    gtk_label_set_text(GTK_LABEL(D.title), m >= 0 && m < D.nmach ? D.mach[m] : "");
    gtk_label_set_text(GTK_LABEL(D.status), "");
    refresh_disks(TRUE);
}

static void on_row(GtkListBox *lb, GtkListBoxRow *r, gpointer d)
{
    (void)lb; (void)d;
    if (r) select_machine(gtk_list_box_row_get_index(r));
}

static void load_install(int i)
{
    D.icur = i;
    D.nmach = D.ninst ? osi_list_machines(D.inst[i], D.mach, MAX_MACH) : 0;
    GtkWidget *c;
    while ((c = gtk_widget_get_first_child(D.mach_list))) gtk_list_box_remove(GTK_LIST_BOX(D.mach_list), c);
    for (int k = 0; k < D.nmach; k++) {
        GtkWidget *l = label(D.mach[k], FALSE, FALSE);
        gtk_widget_set_margin_start(l, 10); gtk_widget_set_margin_end(l, 10);
        gtk_widget_set_margin_top(l, 8); gtk_widget_set_margin_bottom(l, 8);
        gtk_list_box_append(GTK_LIST_BOX(D.mach_list), l);
    }
    if (D.nmach) gtk_list_box_select_row(GTK_LIST_BOX(D.mach_list), gtk_list_box_get_row_at_index(GTK_LIST_BOX(D.mach_list), 0));
    else {
        select_machine(-1);
        gtk_label_set_text(GTK_LABEL(D.status), D.ninst ? _("No machines in this install folder yet.")
                                                        : _("No OS Adapter install folder was found on this computer."));
    }
}

static void on_inst(GObject *o, GParamSpec *ps, gpointer d)
{
    (void)ps; (void)d;
    guint i = gtk_drop_down_get_selected(GTK_DROP_DOWN(o));
    if ((int)i < D.ninst && (int)i != D.icur) load_install((int)i);
}

/* ---- test hooks ------------------------------------------------------------------- */

static void shot(const char *name)
{
    GdkPaintable *p = gtk_widget_paintable_new(D.win);
    int w = gtk_widget_get_width(D.win), h = gtk_widget_get_height(D.win);
    GtkSnapshot *s = gtk_snapshot_new();
    gdk_paintable_snapshot(p, s, w, h);
    GskRenderNode *node = gtk_snapshot_free_to_node(s);
    if (node) {
        GdkTexture *t = gsk_renderer_render_texture(gtk_native_get_renderer(GTK_NATIVE(D.win)), node, NULL);
        char path[OSI_PATH_CAP];
        snprintf(path, sizeof path, "%s/%02d-%s.png", D.shots, D.shot_n++, name);
        gdk_texture_save_to_png(t, path);
        g_object_unref(t);
        gsk_render_node_unref(node);
    }
    g_object_unref(p);
}

static gboolean script_tick(gpointer d)
{
    (void)d;
    const char *a = getenv("OSA_DISKS_AUTO");
    int mount = a && !strcmp(a, "mount");
    if (D.busy) return G_SOURCE_CONTINUE;
    int first = -1;
    for (int i = 0; i < D.ndisk && first < 0; i++) if (D.disk[i].path[0]) first = i;
    switch (D.script++) {
    case 0: shot("machine"); if (!mount || first < 0) { D.script = 3; return G_SOURCE_CONTINUE; } start_job(D.disk[first].path, 1); return G_SOURCE_CONTINUE;
    case 1: shot("mounted"); start_job(D.disk[first].path, 0); return G_SOURCE_CONTINUE;
    case 2: shot("unmounted");
        if (D.nmach < 2) break;
        gtk_list_box_select_row(GTK_LIST_BOX(D.mach_list), gtk_list_box_get_row_at_index(GTK_LIST_BOX(D.mach_list), 1));
        return G_SOURCE_CONTINUE;
    case 3: shot("machine2"); break;
    }
    g_application_quit(g_application_get_default());
    return G_SOURCE_REMOVE;
}

/* ---- the window --------------------------------------------------------------------- */

static void activate(GtkApplication *app, gpointer d)
{
    (void)d;
    gtk_window_set_default_icon_name("os-adapter-disks");
    D.win = gtk_application_window_new(app);
    gtk_window_set_title(GTK_WINDOW(D.win), _("Disk Mounter (OS Adapter)"));
    gtk_window_set_default_size(GTK_WINDOW(D.win), 820, 520);

    GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    GtkWidget *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_margin_start(top, 12); gtk_widget_set_margin_end(top, 12);
    gtk_widget_set_margin_top(top, 10); gtk_widget_set_margin_bottom(top, 10);
    GtkWidget *intro = label(_("Mount a machine's hard disks into this computer - they appear in your file manager."),
                             FALSE, FALSE);
    gtk_widget_set_hexpand(intro, TRUE);
    gtk_box_append(GTK_BOX(top), intro);
    const char *items[MAX_INST + 1];
    for (int i = 0; i < D.ninst; i++) items[i] = D.inst[i];
    items[D.ninst] = NULL;
    D.inst_dd = gtk_drop_down_new_from_strings(items);
    gtk_widget_set_visible(D.inst_dd, D.ninst > 1);                /* one install: nothing to choose */
    g_signal_connect(D.inst_dd, "notify::selected", G_CALLBACK(on_inst), NULL);
    gtk_box_append(GTK_BOX(top), D.inst_dd);
    gtk_box_append(GTK_BOX(root), top);

    GtkWidget *pane = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);
    gtk_widget_set_vexpand(pane, TRUE);
    GtkWidget *ls = gtk_scrolled_window_new();
    D.mach_list = gtk_list_box_new();
    gtk_widget_add_css_class(D.mach_list, "navigation-sidebar");
    g_signal_connect(D.mach_list, "row-selected", G_CALLBACK(on_row), NULL);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(ls), D.mach_list);
    gtk_widget_set_size_request(ls, 200, -1);
    gtk_paned_set_start_child(GTK_PANED(pane), ls);
    gtk_paned_set_resize_start_child(GTK_PANED(pane), FALSE);

    GtkWidget *right = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_widget_set_margin_start(right, 16); gtk_widget_set_margin_end(right, 16); gtk_widget_set_margin_top(right, 12);
    D.title = gtk_label_new("");
    gtk_widget_add_css_class(D.title, "title-2");
    gtk_label_set_xalign(GTK_LABEL(D.title), 0);
    gtk_box_append(GTK_BOX(right), D.title);
    GtkWidget *rs = gtk_scrolled_window_new();
    gtk_widget_set_vexpand(rs, TRUE);
    D.disk_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(rs), D.disk_box);
    gtk_box_append(GTK_BOX(right), rs);
    gtk_paned_set_end_child(GTK_PANED(pane), right);
    gtk_box_append(GTK_BOX(root), pane);

    GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_margin_start(bar, 12); gtk_widget_set_margin_end(bar, 12);
    gtk_widget_set_margin_top(bar, 8); gtk_widget_set_margin_bottom(bar, 10);
    D.status = label("", TRUE, FALSE);
    gtk_widget_set_hexpand(D.status, TRUE);
    D.all_btn = gtk_button_new_with_label(_("Mount All"));
    g_signal_connect(D.all_btn, "clicked", G_CALLBACK(on_all), NULL);
    gtk_box_append(GTK_BOX(bar), D.status);
    gtk_box_append(GTK_BOX(bar), D.all_btn);
    gtk_box_append(GTK_BOX(root), bar);

    gtk_window_set_child(GTK_WINDOW(D.win), root);
    load_install(0);
    gtk_window_present(GTK_WINDOW(D.win));
    g_timeout_add(2000, poll_tick, NULL);
    if (D.shots) g_timeout_add(900, script_tick, NULL);
}

int main(int argc, char **argv)
{
    setlocale(LC_ALL, "");
    const char *lang = getenv("LANG");
    if ((lang && !strncmp(lang, "ko", 2)) || getenv("OSA_DISKS_KO")) tr_load("ko");
    D.shots = getenv("OSA_DISKS_SHOTS");
    /* the install folders: the argument · this computer's · any found on a mounted volume */
    if (argc > 1 && argv[1][0] != '-') snprintf(D.inst[D.ninst++], OSI_PATH_CAP, "%s", argv[1]);
    else {
        char e[500];
        if (osi_linux_own_dir(D.inst[D.ninst], OSI_PATH_CAP, 1, e, sizeof e) == 0) D.ninst++;
        else if (strcmp(e, "not set up")) g_printerr("osa-disks: %s\n", e);
        static char found[MAX_INST][OSI_PATH_CAP];
        int nf = osi_find_installs(found, MAX_INST);
        for (int i = 0; i < nf && D.ninst < MAX_INST; i++) {
            int dup = 0;
            for (int k = 0; k < D.ninst; k++) if (!strcmp(D.inst[k], found[i])) dup = 1;
            if (!dup) snprintf(D.inst[D.ninst++], OSI_PATH_CAP, "%s", found[i]);
        }
    }
    GtkApplication *app = gtk_application_new("org.os_adapter.Disks", G_APPLICATION_DEFAULT_FLAGS);
    g_signal_connect(app, "activate", G_CALLBACK(activate), NULL);
    int rc = g_application_run(G_APPLICATION(app), 1, argv);   /* (our own argument, not GApplication's) */
    g_object_unref(app);
    return rc;
}
