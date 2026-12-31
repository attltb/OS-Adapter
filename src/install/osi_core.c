/*
 * install/osi_core.c — the installer core, OS-independent part (osi.h).
 *
 * Install folder · marker · GRUB texts.  The file layout is DESIGN-INSTALL-LAYOUT.md
 * §설치 폴더; the GRUB texts are the ones tools/make-install-dir.sh writes for the
 * test images (loader.cfg · machines.cfg) — keep the two in step until that script
 * becomes a caller of this core.
 */
#include "install/osi.h"

#ifndef _WIN32
#include <dirent.h>
#include <sys/stat.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include "install/osi_posix_win.h"
#include "config/machine_order.h"

static void say(char *err, size_t cap, const char *msg, const char *a)
{
    if (err && cap) snprintf(err, cap, msg, a ? a : "");
}

/* ---- GRUB texts ---------------------------------------------------------------- */

int osi_loader_cfg(const char *uuid, const char *rel, char *out, size_t cap)
{
    int n = snprintf(out, cap,
        "# loader.cfg \xe2\x80\x94 reach the OS Adapter install folder from any GRUB.\n"
        /* only the modules this GRUB has (Fedora's ships no ntfs/exfat — a bare insmod prints an
         * error on the screen); a module built into the image is already loaded.  Secure Boot: a signed
         * GRUB (lockdown=y) refuses every .mod from disk («prohibited by secure boot policy») — only its
         * built-in ones exist, so nothing to load */
        "if [ \"$lockdown\" != y ]; then\n"
        "for osa_m in part_gpt part_msdos ntfs ext2 exfat fat btrfs; do\n"
        "  if [ -e \"$prefix/$grub_cpu-$grub_platform/$osa_m.mod\" ]; then insmod $osa_m; fi\n"
        "done\n"
        "fi\n"
        "search --no-floppy --fs-uuid --set=osa_root %s\n"
        "set osa_vol=%s\n"
        "set osa_dir=\"%s\"\n"
        "export osa_root osa_vol osa_dir\n"
        "source \"($osa_root)$osa_dir/boot/grub/machines.cfg\"\n",
        uuid, uuid, rel ? rel : "");
    return (n > 0 && (size_t)n < cap) ? 0 : -1;
}

/* §own-grub: the same for the GRUB of the Linux OS Adapter is added to — it reads nothing of the install folder (the
 * firmware may have left that disk off): the entries are on the ESP `boot` (its FS UUID; "" = osi_loader_cfg), and one
 * of them only says which machine and starts OUR GRUB. */
int osi_loader_cfg_at(const char *boot, const char *uuid, const char *rel, char *out, size_t cap)
{
    if (!boot || !boot[0]) return osi_loader_cfg(uuid, rel, out, cap);
    int n = snprintf(out, cap,
        "if [ \"$lockdown\" != y ]; then\n"
        "for osa_m in part_gpt part_msdos fat chain loadenv; do\n"
        "  if [ -e \"$prefix/$grub_cpu-$grub_platform/$osa_m.mod\" ]; then insmod $osa_m; fi\n"
        "done\n"
        "fi\n"
        "search --no-floppy --fs-uuid --set=osa_boot %s\n"
        "export osa_boot\n"
        "if [ -f \"($osa_boot)/EFI/OSAdapter/menu.cfg\" ]; then\n"
        "  source \"($osa_boot)/EFI/OSAdapter/menu.cfg\"\n"
        "elif [ -f \"($osa_boot)/EFI/OSAdapter/menu.prev\" ]; then\n"
        "  source \"($osa_boot)/EFI/OSAdapter/menu.prev\"\n"
        "fi\n", boot);
    return (n > 0 && (size_t)n < cap) ? 0 : -1;
}

/* menu.cfg on the ESP: the titles of the folder's machines.cfg, each handing its name to our GRUB (next.env).
 * old = 0: no boot.old — its «previous version» entry is left out. */
int osi_host_menu_text(const char *in, int old, const char *id, char *out, size_t cap)
{
    static const char ME[] = "menuentry \"";
    int n = snprintf(out, cap,
        "# OS Adapter's entries for this Linux's GRUB, made from the install folder's boot/grub/machines.cfg -\n"
        "# changes here are lost.\n"
        "# install %s\n"
        "function osa_start {\n"
        "  set osa_next=\"$1\"\n"
        "  save_env -f \"($osa_boot)" OSI_ESP_DIR "/next.env\" osa_next\n"
        "  if chainloader \"($osa_boot)" OSI_ESP_DIR "/grubx64.efi\"; then\n"
        "    set osa_next=\"\"\n"
        "  else\n"
        "    set osa_next=\"\"\n"
        "    save_env -f \"($osa_boot)" OSI_ESP_DIR "/next.env\" osa_next\n"
        "  fi\n"
        "}\n", id);
    if (n < 0 || (size_t)n >= cap) return -1;
    size_t o = (size_t)n;
    int prev = 0, k = 0;
    for (const char *l = in; *l; ) {
        const char *e = strchr(l, '\n');
        size_t ll = e ? (size_t)(e - l) : strlen(l);
        if (!strncmp(l, OSI_PREV_BEGIN, sizeof OSI_PREV_BEGIN - 1)) prev = 1;
        else if (!strncmp(l, OSI_PREV_END, sizeof OSI_PREV_END - 1)) prev = 0;
        else if (!strncmp(l, ME, sizeof ME - 1) && (!prev || old)) {
            const char *t = l + sizeof ME - 1, *q = memchr(t, '"', ll - (sizeof ME - 1));
            if (!q) return -1;
            int odd = 0;                          /* §boot-names: this text goes into the host's GRUB — a name that is more than a name stays out */
            for (const char *c = t; c < q; c++) odd |= (unsigned char)*c < 0x20 || *c == 0x7f || *c == '\\' || *c == '$' || *c == '`';
            if (odd) { l += ll + (e ? 1 : 0); continue; }
            n = snprintf(out + o, cap - o, "menuentry \"%.*s\" {\n  osa_start \"%.*s\"\n}\n", (int)(q - t), t, (int)(q - t), t);
            if (n < 0 || (size_t)n >= cap - o) return -1;
            o += (size_t)n; k++;
        }
        l += ll + (e ? 1 : 0);
    }
    return k ? 0 : -1;
}

/* OUR GRUB's grub.cfg on the ESP `esp` (§own-grub): the machine the Linux's GRUB named (next.env — read once), the
 * disk the firmware left off, the folder's own menu.  What is not GRUB's own (ahci_start · menuhas · search --quiet) is
 * tools/grub's patches. */
int osi_own_grub_cfg(const char *esp, const char *uuid, const char *rel, const char *id, char *out, size_t cap)
{
    int n = snprintf(out, cap,
        OSI_FW_MARK " (written by OS Adapter Setup).\n"
        "# install %s\n"
        "# volume %s\n"
        "set timeout_style=menu\nset timeout=5\nset default=0\n"
        "search --no-floppy --fs-uuid --set=osa_boot %s\n"
        "# the machine chosen in the Linux's GRUB menu, for this one start\n"
        "set osa_next=\"\"\n"
        "load_env -f \"($osa_boot)" OSI_ESP_DIR "/next.env\" osa_next\n"
        "set osa_go=\"$osa_next\"\n"
        "if [ -n \"$osa_next\" ]; then\n"
        "  set osa_next=\"\"\n"
        "  save_env -f \"($osa_boot)" OSI_ESP_DIR "/next.env\" osa_next\n"
        "fi\n"
        "search --quiet --no-floppy --fs-uuid --set=osa_root %s\n"
        "if [ -z \"$osa_root\" ]; then\n"
        "  ahci_start\n"
        "  search --no-floppy --fs-uuid --set=osa_root %s\n"
        "fi\n"
        "set osa_vol=%s\n"
        "set osa_dir=\"%s\"\n"
        "export osa_root osa_vol osa_dir\n"
        "if [ -f \"($osa_root)$osa_dir/boot/grub/machines.cfg\" ]; then\n"
        "  source \"($osa_root)$osa_dir/boot/grub/machines.cfg\"\n"
        "  if [ -n \"$osa_go\" ]; then\n"
        "    if menuhas \"$osa_go\"; then\n"
        "      set default=\"$osa_go\"\n"
        "      set timeout_style=hidden\n"
        "      set timeout=0\n"
        "    fi\n"
        "  fi\n"
        "else\n"
        "  set timeout=30\n"
        "  menuentry \"OS Adapter's disk was not found - restart\" { reboot }\n"
        "fi\n"
        "menuentry \"Restart\" { reboot }\n"
        "menuentry \"Firmware settings\" { fwsetup }\n",
        id, uuid, esp, uuid, uuid, uuid, rel ? rel : "");
    return (n > 0 && (size_t)n < cap) ? 0 : -1;
}

/* loader.cfg → the volume's UUID and the folder's place on it, as the installer wrote them */
int osi_loader_parse(const char *t, char *uuid, size_t ucap, char *rel, size_t rcap)
{
    const char *v = strstr(t, "\nset osa_vol="), *d = strstr(t, "\nset osa_dir=\""), *e = d ? strchr(d + 14, '"') : NULL;
    if (!v || !e) return -1;
    snprintf(uuid, ucap, "%.*s", (int)strcspn(v + 13, "\r\n"), v + 13);
    snprintf(rel, rcap, "%.*s", (int)(e - d - 14), d + 14);
    return uuid[0] ? 0 : -1;
}

/* manager/BOOTESP.INI: which ESP has the GRUB of this folder */
int osi_bootesp_text(const char *uuid, char *out, size_t cap)
{
    return snprintf(out, cap, "; OS Adapter's GRUB for this folder is on this EFI system partition, in EFI/OSAdapter\n"
                              "; (written by OS Adapter).\n"
                              "[boot]\nvolume = %s\n", uuid) < (int)cap ? 0 : -1;
}

/* (the rest is osi_place.c · osi_win.c — this one the GRUB texts need in every build) */
int osi_place_uuid(const char *install, char *out, size_t cap)
{
    char p[OSI_PATH_CAP + 64], t[1024]; size_t n = 0;
    out[0] = 0;
    snprintf(p, sizeof p, "%s/manager/BOOTESP.INI", install);
    if (osi_plat_read(p, t, sizeof t - 1, &n) != 0) return -1;
    t[n] = 0;
    const char *v = strstr(t, "\nvolume = ");
    if (!v || sscanf(v, "\nvolume = %63[0-9A-Fa-f-]", out) != 1) { out[0] = 0; return -1; }
    return cap ? 0 : -1;
}

/* The kernel line every entry shares (make-install-dir.sh COMMON). */
static void kernel_common(char *out, size_t cap, int bare, const char *extra)
{
    /* §no-linux-screen: no console on the screen — real hardware ttynull, test images the
     * serial port only (make-install-dir.sh COMMON — keep the two in step). */
    snprintf(out, cap, "%s quiet vt.global_cursor_default=0 video=efifb:auto nohz_full=N rcu_nocbs=N tsc=nowatchdog hugepages=32%s%s",
             bare ? "console=ttynull" : "console=ttyS0,115200", extra && *extra ? " " : "", extra ? extra : "");
}

static void ini_get(const char *txt, const char *key, char *out, size_t cap);

static char g_order[32768];                      /* §mach-order — the user's order (config/machine_order.h) */
static int cmp_order(const void *x, const void *y) { return machine_order_cmp(g_order, (const char *)x, (const char *)y); }

/* machines.cfg for the machine folders under `machines_dir` (NULL / none = the Manager entry
 * only): one entry per machine not hidden (MACHINE.INI [manager] boot_menu = hidden), in the
 * Manager's list order (<machines_dir>/../manager/MACHINES.LST, else by name), the Manager LAST (§grub-order).  `deflt`:
 * NULL = no `set default` (the installer — sourced into a host's GRUB it would steal the
 * host's default) · OSI_DEFAULT_MANAGER · a machine name (test images).  The Manager rewrites
 * the file from then on (mgr_write_machines_cfg — its Manager entry is the template). */
int osi_machines_cfg_text(const char *machines_dir, int bare, const char *extra, const char *deflt,
                          char *out, size_t cap)
{
    static char names[256][256];
    int n = machines_dir ? osi_plat_list_dirs(machines_dir, names, 256) : 0, keep = 0;
    for (int i = 0; i < n; i++) {
        char ini[OSI_PATH_CAP + 300], buf[2048], v[32];
        size_t got;
        snprintf(ini, sizeof ini, "%.1000s/%.255s/MACHINE.INI", machines_dir, names[i]);
        if (osi_plat_read(ini, buf, sizeof buf, &got) == 0) {
            ini_get(buf, "boot_menu", v, sizeof v);
            if (!strcasecmp(v, "hidden")) continue;
        }
        if (keep != i) memcpy(names[keep], names[i], sizeof names[0]);
        keep++;
    }
    g_order[0] = 0;
    if (machines_dir) {                          /* <install>/machines → <install>/manager/MACHINES.LST */
        char p[OSI_PATH_CAP + 64];
        size_t got;
        snprintf(p, sizeof p, "%.1000s/../" MACHINE_ORDER_FILE, machines_dir);
        if (osi_plat_read(p, g_order, sizeof g_order, &got) != 0) g_order[0] = 0;
    }
    qsort(names, (size_t)keep, sizeof names[0], cmp_order);

    char common[512];
    kernel_common(common, sizeof common, bare, extra);
    size_t o = 0;
    #define OUT(...) do { int r_ = snprintf(out + o, cap - o, __VA_ARGS__); \
                          if (r_ < 0 || (size_t)r_ >= cap - o) { return -1; } \
                          o += (size_t)r_; } while (0)
    OUT("# machines.cfg — OS Adapter's GRUB menu, one entry per machine folder.\n"
        "# Written by OS Adapter (the installer · tools/make-install-dir.sh; then the Manager) — the\n"
        "# GRUB reads it at boot (loader.cfg), so machines come and go without update-grub.\n"
        "# Needs osa_root · osa_vol · osa_dir (exported by loader.cfg).\n"
        "# Machines in the Manager's list order (hidden ones left out),\n"
        "# OS Adapter Manager (no osa.machine) LAST — a fresh install has only it.  No set default:\n"
        "# our own GRUB (boot USB) boots the first entry.\n");
    if (deflt && !strcmp(deflt, OSI_DEFAULT_MANAGER))
        OUT("\n# test image: boot the Manager, not the first entry (make-install-dir --default-manager)\n"
            "set default=\"OS Adapter Manager\"\n");
    else if (deflt && *deflt)
        OUT("\n# test image: boot this machine, not the first entry (make-install-dir --default)\n"
            "set default=\"%s\"\n", deflt);
    for (int i = 0; i < keep; i++)
        OUT("\nmenuentry \"%s\" {\n"          /* the name the user gave, nothing around it (§grub-name) */
            "    linux  \"($osa_root)$osa_dir/boot/bzImage\" %s osa.vol=$osa_vol \"osa.dir=$osa_dir\" \"osa.machine=%s\"\n"
            "    initrd \"($osa_root)$osa_dir/boot/initramfs.gz\"\n"
            "}\n", names[i], common, names[i]);
    OUT("\nmenuentry \"OS Adapter Manager\" {\n"
        "    linux  \"($osa_root)$osa_dir/boot/bzImage\" %s osa.vol=$osa_vol \"osa.dir=$osa_dir\"\n"
        "    initrd \"($osa_root)$osa_dir/boot/initramfs.gz\"\n"
        "}\n", common);
    #undef OUT
    return 0;
}

/* A refresh keeps machines.cfg (the Manager owns its entries) but not its kernel
 * arguments: they belong to the kernel being installed (§no-linux-screen moved the
 * console off the screen, 2026-11-24 — an update that kept the old line would not).
 * Every `linux` line's tokens between the kernel path and `osa.vol=` become `common`.
 * §grub-name: entries written before 2026-12-17 were titled "OS Adapter - <name>" — now <name>. */
static int machines_cfg_rekernel(const char *in, const char *common, char *out, size_t cap)
{
    static const char oldt[] = "menuentry \"OS Adapter - ", newt[] = "menuentry \"";
    static const char kpath[] = "/boot/bzImage\" ";
    size_t o = 0;
    for (const char *l = in; *l; ) {
        const char *e = strchr(l, '\n');
        size_t ll = e ? (size_t)(e - l + 1) : strlen(l);
        const char *k = strstr(l, kpath), *v = k ? strstr(k, " osa.vol=") : NULL;
        if (k && v && k < l + ll && v < l + ll) {
            size_t head = (size_t)(k + sizeof kpath - 1 - l);
            int n = snprintf(out + o, cap - o, "%.*s%s%.*s", (int)head, l, common, (int)(l + ll - v), v);
            if (n < 0 || (size_t)n >= cap - o) return -1;
            o += (size_t)n;
        } else {
            const char *from = l;
            size_t fl = ll;
            if (!strncmp(l, oldt, sizeof oldt - 1)) {
                if (o + sizeof newt >= cap) return -1;
                memcpy(out + o, newt, sizeof newt - 1); o += sizeof newt - 1;
                from += sizeof oldt - 1; fl -= sizeof oldt - 1;
            }
            if (o + fl >= cap) return -1;
            memcpy(out + o, from, fl); o += fl;
        }
        l += ll;
    }
    out[o] = 0;
    return 0;
}

/* The grub.d script.  /etc/default/os-adapter names the install folder by its VOLUME (OSA_VOL_UUID ·
 * OSA_VOL_REL) and the script prints the same loader as osi_loader_cfg from them.  The package removed
 * (dpkg -r keeps this conffile) = no entry, memtest86+'s way.  An older file (OSA_INSTALL_DIR only) is
 * read the old way, from the folder's loader.cfg. */
const char *osi_grubd_script(void)
{
    static char out[12288];
    if (out[0]) return out;
    /* the loaders with placeholders, escaped for an unquoted here-document: [0] everything in the folder ·
     * [1] §own-grub */
    static const struct { const char *ph, *var; } V[] = { { "@U@", "${OSA_VOL_UUID}" }, { "@R@", "${OSA_VOL_REL}" }, { "@B@", "${OSA_BOOT_UUID}" } };
    static char esc[2][5120];
    for (int w = 0; w < 2; w++) {
        char raw[3072];
        size_t o = 0;
        osi_loader_cfg_at(w ? "@B@" : "", "@U@", "@R@", raw, sizeof raw);
        for (const char *c = raw; *c && o + 24 < sizeof esc[w]; c++) {
            int k = 0;
            while (k < 3 && strncmp(c, V[k].ph, 3)) k++;
            if (k < 3) { o += (size_t)sprintf(esc[w] + o, "%s", V[k].var); c += 2; continue; }
            if (*c == '$' || *c == '`' || *c == '\\') esc[w][o++] = '\\';
            esc[w][o++] = *c;
        }
        esc[w][o] = 0;
    }
    snprintf(out, sizeof out,
        "#!/bin/sh\n"
        "# OS Adapter — puts the OS Adapter menu into this GRUB (installed by OS Adapter Setup).\n"
        "# The machine list itself is read at BOOT from the install folder's machines.cfg\n"
        "# (the loader below sources it), so machines come and go without update-grub.\n"
        "set -e\n"
        "CONF=" OSI_LINUX_CONF "\n"
        "[ -r \"$CONF\" ] || exit 0\n"
        "OSA_INSTALL_DIR= OSA_VOL_UUID= OSA_VOL_REL= OSA_BOOT_UUID= OSA_GRUB_MENU=\n"
        ". \"$CONF\"\n"
        "# «Also in this Linux's GRUB menu» not chosen: OS Adapter is started from the firmware's boot menu\n"
        "[ \"$OSA_GRUB_MENU\" != no ] || exit 0\n"
        "# The package removed (dpkg -r keeps this conffile) = no entry, as memtest86+ does.\n"
        "command -v osa-install >/dev/null 2>&1 || exit 0\n"
        "if [ -n \"$OSA_VOL_UUID\" ]; then\n"
        "  echo \"Found OS Adapter: ${OSA_INSTALL_DIR:-$OSA_VOL_UUID:$OSA_VOL_REL}\" >&2\n"
        "  if [ -n \"$OSA_BOOT_UUID\" ]; then\n"
        "  cat <<EOF\n"
        "%s"
        "EOF\n"
        "  else\n"
        "  cat <<EOF\n"
        "%s"
        "EOF\n"
        "  fi\n"
        "else\n"
        "  [ -n \"$OSA_INSTALL_DIR\" ] && [ -r \"$OSA_INSTALL_DIR/boot/grub/loader.cfg\" ] || exit 0\n"
        "  echo \"Found OS Adapter: $OSA_INSTALL_DIR\" >&2\n"
        "  cat \"$OSA_INSTALL_DIR/boot/grub/loader.cfg\"\n"
        "fi\n"
        "# Like 30_os-prober when it finds another OS: a menu the host keeps hidden\n"
        "# (Ubuntu's single-OS default) has to show, or the entries cannot be chosen.\n"
        "cat <<'EOF'\n"
        "set timeout_style=menu\n"
        "if [ \"${timeout}\" = 0 ]; then\n"
        "  set timeout=10\n"
        "fi\n"
        "EOF\n", esc[1], esc[0]);
    return out;
}

int osi_usb_grub_cfg(const char *uuid, int serial, char *out, size_t cap)
{
    char loader[2048];
    if (osi_loader_cfg(uuid, "", loader, sizeof loader) != 0) return -1;
    int n = snprintf(out, cap,
        "# OS Adapter boot USB — written by OS Adapter Setup.  The menu itself is the\n"
        "# install folder's boot/grub/machines.cfg (the Manager keeps it), read at boot.\n"
        "%s"
        "set timeout_style=menu\n"
        "set timeout=%d\n"
        "%s",
        serial ? "serial --unit=0 --speed=115200\nterminal_input  serial console\nterminal_output serial console\n" : "",
        OSI_USB_TIMEOUT, loader);
    return (n > 0 && (size_t)n < cap) ? 0 : -1;
}

/* ---- marker ------------------------------------------------------------------- */

static void ini_get(const char *txt, const char *key, char *out, size_t cap)
{
    out[0] = 0;
    size_t kl = strlen(key);
    for (const char *l = txt; l && *l; ) {
        while (*l == ' ' || *l == '\t') l++;
        if (!strncasecmp(l, key, kl)) {
            const char *p = l + kl;
            while (*p == ' ' || *p == '\t') p++;
            if (*p == '=') {
                p++;
                while (*p == ' ' || *p == '\t') p++;
                size_t n = strcspn(p, "\r\n");
                while (n && (p[n - 1] == ' ' || p[n - 1] == '\t')) n--;
                snprintf(out, cap, "%.*s", (int)n, p);
                return;
            }
        }
        l = strchr(l, '\n');
        if (l) l++;
    }
}

int osi_marker_parse(const char *buf, char *id, size_t idcap, char *ver, size_t vercap)
{
    char tmp[128];
    ini_get(buf, "id", tmp, sizeof tmp);
    if (!tmp[0]) return -1;
    if (id)  snprintf(id, idcap, "%s", tmp);
    if (ver) ini_get(buf, "version", ver, vercap);
    return 0;
}

int osi_marker_read(const char *dir, char *id, size_t idcap, char *ver, size_t vercap)
{
    char path[OSI_PATH_CAP + 32], buf[4096];
    size_t n;
    snprintf(path, sizeof path, "%s/%s", dir, OSI_MARKER);
    if (osi_plat_read(path, buf, sizeof buf, &n) != 0) return -1;
    return osi_marker_parse(buf, id, idcap, ver, vercap);
}

/* Dotted numbers, number by number; a missing part is 0 (0.7 = 0.7.0 < 0.7.1 < 0.10).
 * Anything after the numbers (a «-dev» tail) is ignored.  <0 · 0 · >0. */
int osi_version_cmp(const char *a, const char *b)
{
    while ((a && *a) || (b && *b)) {
        unsigned long x = 0, y = 0;
        if (a && *a >= '0' && *a <= '9') x = strtoul(a, (char **)&a, 10);
        if (b && *b >= '0' && *b <= '9') y = strtoul(b, (char **)&b, 10);
        if (x != y) return x < y ? -1 : 1;
        if (a && *a == '.') a++; else a = NULL;
        if (b && *b == '.') b++; else b = NULL;
    }
    return 0;
}

/* The version a boot/ tree (a payload · an install folder's boot/) holds: its VERSION file —
 * older trees have none: OSI_VERSION. */
void osi_boot_version(const char *boot_dir, char *out, size_t cap)
{
    char p[OSI_PATH_CAP + 16], b[64] = "";
    size_t n = 0;
    snprintf(p, sizeof p, "%s/VERSION", boot_dir);
    if (osi_plat_read(p, b, sizeof b - 1, &n) == 0) { b[n] = 0; b[strcspn(b, "\r\n \t")] = 0; }
    snprintf(out, cap, "%s", b[0] ? b : OSI_VERSION);
}

static int marker_write(const char *dir, const char *id)
{
    char path[OSI_PATH_CAP + 32], txt[512], when[32];
    time_t t = time(NULL);
    strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S", gmtime(&t));
    snprintf(path, sizeof path, "%s/%s", dir, OSI_MARKER);
    char bootd[OSI_PATH_CAP + 8], ver[64];
    snprintf(bootd, sizeof bootd, "%s/boot", dir);
    osi_boot_version(bootd, ver, sizeof ver);          /* what was installed, not this tool's own */
    int n = snprintf(txt, sizeof txt,
        "; OS Adapter install folder — the installer, its uninstall and the host bundle\n"
        "; find an installation by this file.  Do not delete it.\n"
        "[install]\n"
        "id = %s\n"
        "version = %s\n"
        "updated = %s UTC\n", id, ver, when);
    return osi_plat_write_atomic(path, txt, (size_t)n);
}

int osi_marker_touch(const char *dir)
{
    char id[128];
    if (osi_marker_read(dir, id, sizeof id, NULL, 0) != 0) return -1;
    return marker_write(dir, id);
}

/* ---- install folder ----------------------------------------------------------- */

/* ---- §host-clock — the time zone this OS is set to, into the install folder's user settings ------------------- */

int osi_clock_get(const char *install, char *tz, size_t cap, int *net)
{
    char p[OSI_PATH_CAP + 64], v[32]; static char t[16384]; size_t n = 0;
    tz[0] = 0; if (net) *net = 1;
    snprintf(p, sizeof p, "%s/manager/settings.ini", install);
    if (osi_plat_read(p, t, sizeof t - 1, &n) != 0) return -1;
    t[n] = 0;
    ini_get(t, "timezone", tz, cap);
    ini_get(t, "internet_time", v, sizeof v);
    if (net && (!strcasecmp(v, "off") || !strcasecmp(v, "no") || !strcmp(v, "0"))) *net = 0;
    return 0;
}

/* manager/settings.ini's [clock] timezone, unless one is there already (the user's choice in the Manager stays) */
static void clock_seed(const char *dest)
{
    char tz[64], have[64], p[OSI_PATH_CAP + 64]; static char t[20000]; size_t n = 0;
    if (osi_plat_timezone(tz, sizeof tz) != 0 || !tz[0]) return;
    osi_clock_get(dest, have, sizeof have, NULL);
    if (have[0]) return;
    snprintf(p, sizeof p, "%s/manager", dest);
    if (osi_plat_mkdirs(p) != 0) return;
    snprintf(p, sizeof p, "%s/manager/settings.ini", dest);
    if (osi_plat_read(p, t, 16000, &n) != 0) n = 0;
    t[n] = 0;
    char *old = strstr(t, "\ntimezone =");                 /* the Manager wrote it empty: fill that line */
    if (old) {
        size_t at = (size_t)(old - t) + 11, l = strlen(tz) + 1;
        memmove(t + at + l, t + at + strcspn(t + at, "\r\n"), strlen(t + at + strcspn(t + at, "\r\n")) + 1);
        t[at] = ' '; memcpy(t + at + 1, tz, l - 1);
    } else snprintf(t + n, sizeof t - n, "%s[clock]\ntimezone = %s\n", n ? "\n" : "", tz);
    osi_plat_write_atomic(p, t, strlen(t));
}

/* §menu-drift (2026-12-18 user): the kept menu's machine entries are the machines that are there — a folder put in (or taken
 * out) by hand, not by the Manager, was never listed.  `list` = a fresh text: its machine entries; the rest of `in` stays
 * (the header, the Manager's entry and what follows it). */
static const char *machines_cfg_relist(const char *in, const char *list, char *out, size_t cap)
{
    static const char m[] = "\nmenuentry \"OS Adapter Manager\"", e[] = "\nmenuentry ";
    const char *im = strstr(in, m), *lm = strstr(list, m), *ie = strstr(in, e), *le = strstr(list, e);
    if (!im || !lm || !ie || !le) return in;
    const int k = snprintf(out, cap, "%.*s%.*s%s", (int)(ie - in), in, (int)(lm - le), le, im);
    return k < 0 || (size_t)k >= cap ? in : out;
}

int osi_folder_install(const osi_folder_req_t *r, char *err, size_t errcap)
{
    if (!r || !r->payload || !r->dest || !osi_plat_is_abs(r->dest)) {
        say(err, errcap, "the install folder must be an absolute path%s", NULL);
        return -1;
    }
    char p[OSI_PATH_CAP + 64];
    snprintf(p, sizeof p, "%s/bzImage", r->payload);
    if (!osi_plat_exists(p)) { say(err, errcap, "no OS Adapter files in %s (boot/bzImage missing)", r->payload); return -1; }
    /* The folder updates itself (DESIGN-SELF-UPDATE.md): an older installer must not take it back */
    {
        char have[64], bootd[OSI_PATH_CAP + 8], give[64];
        snprintf(bootd, sizeof bootd, "%s/boot", r->dest);
        snprintf(p, sizeof p, "%s/VERSION", bootd);            /* (an install of before 2026-12-18 has its kernel on the ESP) */
        if (!r->allow_older && osi_plat_exists(p)) {
            osi_boot_version(bootd, have, sizeof have);
            osi_boot_version(r->payload, give, sizeof give);
            if (osi_version_cmp(have, give) > 0) {
                char m[OSI_PATH_CAP + 256];
                snprintf(m, sizeof m, "%s holds OS Adapter %s, newer than this installer's %s (it updates itself) — left as it is",
                         r->dest, have, give);
                say(err, errcap, "%s", m); return -1;
            }
        }
    }

    /* Where on which volume — that is what GRUB will search for. */
    char uuid[64], rel[OSI_PATH_CAP];
    if (r->vol_uuid) {
        snprintf(uuid, sizeof uuid, "%s", r->vol_uuid);
        snprintf(rel, sizeof rel, "%s", r->vol_rel ? r->vol_rel : "");
    } else {
        osi_volume_t v;
        if (osi_plat_mkdirs(r->dest) != 0) { say(err, errcap, "cannot create %s", r->dest); return -1; }
        if (osi_volume_of(r->dest, &v, rel, sizeof rel) != 0) {
            say(err, errcap, "%s is not on a host volume GRUB can find", r->dest); return -1;
        }
        if (v.state != OSI_VOL_OK && v.state != OSI_VOL_FAT32 && v.state != OSI_VOL_REMOVABLE) {
            char m[160];
            snprintf(m, sizeof m, "%s: %s", v.dev, osi_vol_state_text(v.state));
            say(err, errcap, "%s", m); return -1;
        }
        if (!v.uuid[0]) { say(err, errcap, "%s has no filesystem UUID", v.dev); return -1; }
        snprintf(uuid, sizeof uuid, "%s", v.uuid);
    }

    char id[64] = "";
    int existing = osi_marker_read(r->dest, id, sizeof id, NULL, 0) == 0;
    if (!existing) osi_plat_new_id(id, sizeof id);

    static const char *subs[] = { "machines", "disks", "manager" };
    for (unsigned i = 0; i < sizeof subs / sizeof subs[0]; i++) {
        snprintf(p, sizeof p, "%s/%s", r->dest, subs[i]);
        if (osi_plat_mkdirs(p) != 0) { say(err, errcap, "cannot create %s", p); return -1; }
    }

    /* boot/: copy the payload beside it, then swap — a failed copy leaves the old
     * boot/ booting.  The Manager-owned machines.cfg moves into the new tree. */
    char boot[OSI_PATH_CAP + 16], bnew[OSI_PATH_CAP + 16], bold[OSI_PATH_CAP + 16];
    snprintf(boot, sizeof boot, "%s/boot", r->dest);
    /* its own scratch names: boot.new / boot.old belong to the self-update (a staged release ·
     * the previous version — DESIGN-SELF-UPDATE.md), which an install must not wipe */
    snprintf(bnew, sizeof bnew, "%s/.boot-install.new", r->dest);
    snprintf(bold, sizeof bold, "%s/.boot-install.old", r->dest);
    osi_plat_rm_tree(bnew);
    osi_plat_rm_tree(bold);
    if (osi_plat_copy_tree(r->payload, bnew, err, errcap) != 0) { osi_plat_rm_tree(bnew); return -1; }
    snprintf(p, sizeof p, "%s/grub", bnew);
    if (osi_plat_mkdirs(p) != 0) { say(err, errcap, "cannot create %s", p); return -1; }

    char cfgsrc[OSI_PATH_CAP + 64], cfgdst[OSI_PATH_CAP + 64];
    snprintf(cfgsrc, sizeof cfgsrc, "%s/grub/machines.cfg", boot);
    snprintf(cfgdst, sizeof cfgdst, "%s/grub/machines.cfg", bnew);
    int have_cfg = existing && osi_plat_exists(cfgsrc);
    if (have_cfg) {
        static char buf[65536], out[70000];
        size_t n;
        char common[512];
        kernel_common(common, sizeof common, r->bare_metal, r->kernel_args);
        static char list[65536], rel[65536];
        snprintf(p, sizeof p, "%s/machines", r->dest);
        if (osi_plat_read(cfgsrc, buf, sizeof buf, &n) != 0 ||
            machines_cfg_rekernel(buf, common, out, sizeof out) != 0 ||
            osi_machines_cfg_text(p, r->bare_metal, r->kernel_args, NULL, list, sizeof list) != 0 ||
            osi_plat_write_atomic(cfgdst, machines_cfg_relist(out, list, rel, sizeof rel), strlen(machines_cfg_relist(out, list, rel, sizeof rel))) != 0) {
            say(err, errcap, "cannot carry over %s", cfgsrc); return -1;
        }
    } else {
        static char buf[65536];
        snprintf(p, sizeof p, "%s/machines", r->dest);
        if (osi_machines_cfg_text(p, r->bare_metal, r->kernel_args, NULL, buf, sizeof buf) != 0 ||
            osi_plat_write_atomic(cfgdst, buf, strlen(buf)) != 0) {
            say(err, errcap, "cannot write %s", cfgdst); return -1;
        }
    }
    {
        char txt[2048];
        snprintf(p, sizeof p, "%s/grub/loader.cfg", bnew);
        if (osi_loader_cfg(uuid, rel, txt, sizeof txt) != 0 || osi_plat_write_atomic(p, txt, strlen(txt)) != 0) {
            say(err, errcap, "cannot write %s", p); return -1;
        }
    }
    if (osi_plat_exists(boot) && osi_plat_rename(boot, bold) != 0) { say(err, errcap, "cannot move %s aside", boot); return -1; }
    if (osi_plat_rename(bnew, boot) != 0) {
        osi_plat_rename(bold, boot);
        say(err, errcap, "cannot put the new %s in place", boot); return -1;
    }
    osi_plat_rm_tree(bold);

    if (marker_write(r->dest, id) != 0) { say(err, errcap, "cannot write the marker in %s", r->dest); return -1; }
    clock_seed(r->dest);                                   /* §host-clock — a help, never a failure */
    return 0;
}

const char *osi_vol_state_text(osi_vol_state_t s)
{
    switch (s) {
    case OSI_VOL_OK:             return "";
    case OSI_VOL_FAT32:          return "FAT32 - no disk image over 4 GB";
    case OSI_VOL_NOT_MOUNTED:    return "not mounted";
    case OSI_VOL_READ_ONLY:      return "read-only";
    case OSI_VOL_ENCRYPTED:      return "encrypted - cannot be read at boot";
    case OSI_VOL_FS_UNSUPPORTED: return "file system not supported";
    case OSI_VOL_REMOVABLE:      return "removable - use \"Install on a removable drive\"";
    }
    return "?";
}

int osi_find_installs(char (*out)[OSI_PATH_CAP], int cap)
{
    static osi_volume_t v[128];
    int nv = osi_volumes(v, 128, NULL, 0), n = 0;
    for (int i = 0; i < nv && n < cap; i++) {
        if (!v[i].mount[0]) continue;
        char top[OSI_PATH_CAP + 32];
        snprintf(top, sizeof top, "%s", v[i].mount);
        if (osi_marker_read(top, NULL, 0, NULL, 0) == 0) { snprintf(out[n++], OSI_PATH_CAP, "%.*s", OSI_PATH_CAP - 1, top); continue; }
        /* another Linux's root volume, opened here: its default place is deeper (this one's: below) */
        if (strcmp(top, "/") && strlen(top) + 20 < OSI_PATH_CAP) {
            strcat(top, "/var/lib/os-adapter");
            if (osi_marker_read(top, NULL, 0, NULL, 0) == 0) snprintf(out[n++], OSI_PATH_CAP, "%.*s", OSI_PATH_CAP - 1, top);
            snprintf(top, sizeof top, "%s", v[i].mount);
            if (n >= cap) break;
        }
        /* one level down: <volume>/<folder>/ */
        static char names[512][256];  /* (paths are cut at OSI_PATH_CAP) */
        int nn = osi_plat_list_dirs(top, names, 512);
        for (int k = 0; k < nn && n < cap; k++) {
            char q[OSI_PATH_CAP + 300];
            size_t tl = strlen(top);                     /* «/» · «D:\» end in a separator already */
            snprintf(q, sizeof q, "%s%s%s", top, tl && (top[tl - 1] == '/' || top[tl - 1] == '\\') ? "" : "/", names[k]);
            if (osi_marker_read(q, NULL, 0, NULL, 0) == 0 && strlen(q) < OSI_PATH_CAP) memcpy(out[n++], q, strlen(q) + 1);
        }
    }
    /* The Linux default on the root volume is deeper than one level. */
    if (n < cap && osi_marker_read("/var/lib/os-adapter", NULL, 0, NULL, 0) == 0) {
        int dup = 0;
        for (int i = 0; i < n; i++) if (!strcmp(out[i], "/var/lib/os-adapter")) dup = 1;
        if (!dup) snprintf(out[n++], OSI_PATH_CAP, "%s", "/var/lib/os-adapter");
    }
    return n;
}

/* one shell-ish word: quotes dropped («'/boot/grub'» · «"x"») */
static const char *stub_word(const char *s, char *out, size_t cap)
{
    while (*s == ' ' || *s == '\t') s++;
    size_t o = 0; char q = 0;
    for (; *s && *s != '\n'; s++) {
        if (q) { if (*s == q) q = 0; else if (o + 1 < cap) out[o++] = *s; continue; }
        if (*s == '\'' || *s == '"') { q = *s; continue; }
        if (*s == ' ' || *s == '\t') break;
        if (o + 1 < cap) out[o++] = *s;
    }
    out[o] = 0;
    return s;
}

int osi_grub_stub_parse(const char *txt, char *uuid, size_t ucap, char *prefix, size_t pcap, char *why, size_t wcap)
{
    uuid[0] = prefix[0] = 0;
    if (strstr(txt, "cryptomount")) { snprintf(why, wcap, "the Linux /boot is encrypted (cryptomount)"); return -1; }
    for (const char *l = txt; *l; ) {
        const char *e = strchr(l, '\n');
        char w[256];
        const char *s = stub_word(l, w, sizeof w);
        if (!strcmp(w, "search.fs_uuid")) {
            stub_word(s, uuid, ucap);
        } else if (!strcmp(w, "search")) {
            while (*s && *s != '\n') {
                s = stub_word(s, w, sizeof w);
                if (!strcmp(w, "--fs-uuid") || !strcmp(w, "-u")) {
                    /* the uuid is the first word that is not an option */
                    char t[256];
                    const char *q = s;
                    do { q = stub_word(q, t, sizeof t); } while (t[0] == '-' && *q && *q != '\n');
                    if (t[0] && t[0] != '-') snprintf(uuid, ucap, "%s", t);
                    break;
                }
            }
        } else if (!strncmp(w, "set", 3) && !w[3]) {
            s = stub_word(s, w, sizeof w);
            if (!strncmp(w, "prefix=", 7)) {
                /* «prefix=($root)/boot/grub» (quotes already dropped) → «/boot/grub» */
                const char *v = w + 7;
                if (*v == '(') { const char *c = strchr(v, ')'); v = c ? c + 1 : v; }
                snprintf(prefix, pcap, "%s", v);
            }
        }
        l = e ? e + 1 : l + strlen(l);
    }
    if (!uuid[0]) { snprintf(why, wcap, "the GRUB stub names no volume (search --fs-uuid)"); return -1; }
    if (!prefix[0] || prefix[0] != '/') { snprintf(why, wcap, "the GRUB stub sets no usable prefix"); return -1; }
    return 0;
}

/* UEFI spec 2.x §3.1.3 EFI_LOAD_OPTION: UINT32 Attributes · UINT16 FilePathListLength · CHAR16
 * Description[] (NUL-terminated) · EFI_DEVICE_PATH FilePathList[] · optional data.  Device path nodes:
 * type · subtype · UINT16 length; HD() = 4/1 (signature at +24, signature type at +41 — 2 = GPT GUID),
 * File() = 4/4 (CHAR16 path), end = 0x7f/0xff. */
int osi_efi_load_option_parse(const unsigned char *v, size_t n, unsigned *attr, char *partguid, size_t gcap,
                              char *path, size_t pcap)
{
    if (partguid && gcap) partguid[0] = 0;
    if (path && pcap) path[0] = 0;
    if (n < 6) return -1;
    if (attr) *attr = v[0] | v[1] << 8 | v[2] << 16 | (unsigned)v[3] << 24;
    size_t fpl = v[4] | v[5] << 8, i = 6;
    while (i + 1 < n && (v[i] | v[i + 1])) i += 2;                 /* the description */
    i += 2;
    if (i > n || fpl > n - i) return -1;
    size_t end = i + fpl;
    while (i + 4 <= end) {
        unsigned type = v[i], sub = v[i + 1];
        size_t len = v[i + 2] | v[i + 3] << 8;
        if (len < 4 || i + len > end) return -1;
        if (type == 0x7f && sub == 0xff) break;
        if (type == 4 && sub == 1 && len >= 42 && v[i + 41] == 2 && partguid && gcap) {
            const unsigned char *g = v + i + 24;
            snprintf(partguid, gcap, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                     g[3], g[2], g[1], g[0], g[5], g[4], g[7], g[6], g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15]);
        } else if (type == 4 && sub == 4 && path && pcap) {
            size_t o = strlen(path);                               /* several File() nodes concatenate */
            for (size_t k = i + 4; k + 1 < i + len; k += 2) {
                unsigned c = v[k] | v[k + 1] << 8;
                if (!c) break;
                if (o + 4 >= pcap) break;
                if (c < 0x80) path[o++] = (char)c;
                else if (c < 0x800) { path[o++] = (char)(0xc0 | c >> 6); path[o++] = (char)(0x80 | (c & 0x3f)); }
                else { path[o++] = (char)(0xe0 | c >> 12); path[o++] = (char)(0x80 | ((c >> 6) & 0x3f)); path[o++] = (char)(0x80 | (c & 0x3f)); }
            }
            path[o] = 0;
        }
        i += len;
    }
    return 0;
}

/* ---- §self-update: «previous version» in machines.cfg --------------------------------- */

/* machines.cfg `in` → `out` with the «OS Adapter Manager (previous version)» block (re)made from the
 * Manager entry's own kernel + initrd lines: boot/ → boot.old/, + osa.bootdir=boot.old.  GRUB shows it
 * only while boot.old/bzImage is there.  One per install folder — the Manager only (a machine can be
 * started from that Manager); after the Manager entry, which the Manager's rewrite keeps. */
int osi_machines_cfg_prev(const char *in, char *out, size_t cap)
{
    const char *me = strstr(in, "\nmenuentry \"OS Adapter Manager\"");
    if (!me) return -1;
    const char *lx = strstr(me, "\n    linux "), *ir = lx ? strstr(lx + 1, "\n    initrd ") : NULL;
    const char *end = ir ? strstr(ir + 1, "\n}") : NULL;
    if (!lx || !ir || !end) return -1;
    char lin[2048], ini[512], l2[2200], i2[600];
    snprintf(lin, sizeof lin, "%.*s", (int)(ir - (lx + 1)), lx + 1);
    snprintf(ini, sizeof ini, "%.*s", (int)(end - (ir + 1)), ir + 1);
    /* «$osa_dir/boot/» → «$osa_dir/boot.old/» */
    #define BOOTREP(src, dst) do { const char *q_ = strstr(src, "$osa_dir/boot/"); if (!q_) return -1; \
        snprintf(dst, sizeof dst, "%.*s$osa_dir/boot.old/%s", (int)(q_ - src), src, q_ + 14); } while (0)
    BOOTREP(lin, l2);
    BOOTREP(ini, i2);
    #undef BOOTREP
    /* drop an older block, then add the new one after everything else */
    const char *b = strstr(in, OSI_PREV_BEGIN), *e = b ? strstr(b, OSI_PREV_END) : NULL;
    if (b && !e) return -1;                                   /* half a block: leave the file alone */
    size_t pre = b ? (size_t)(b - in) : strlen(in);
    const char *rest = e ? e + strlen(OSI_PREV_END) : "";
    size_t o = 0;
    #define PUTS(p_, n_) do { size_t l_ = (n_); if (o + l_ + 1 >= cap) return -1; memcpy(out + o, (p_), l_); o += l_; } while (0)
    PUTS(in, pre);
    PUTS(rest, strlen(rest));
    #undef PUTS
    while (o && (out[o - 1] == '\n' || out[o - 1] == ' ')) o--;   /* one blank line before the block */
    int n = snprintf(out + o, cap - o,
        "\n\n%s\n"
        "if [ -f \"($osa_root)$osa_dir/boot.old/bzImage\" ]; then\n"
        "menuentry \"OS Adapter Manager (previous version)\" {\n"
        "%s osa.bootdir=boot.old\n"
        "%s\n"
        "}\n"
        "fi\n%s\n",
        OSI_PREV_BEGIN, l2, i2, OSI_PREV_END);
    if (n < 0 || (size_t)n >= cap - o) return -1;
    return 0;
}

int osi_machines_cfg_prev_file(const char *install)
{
    char p[OSI_PATH_CAP + 40];
    static char in[65536], out[70000];
    size_t n = 0;
    snprintf(p, sizeof p, "%s/boot/grub/machines.cfg", install);
    if (osi_plat_read(p, in, sizeof in, &n) != 0) return -1;
    if (osi_machines_cfg_prev(in, out, sizeof out) != 0) return -1;
    return osi_plat_write_atomic(p, out, strlen(out));
}

/* ---- what an install folder holds (§ins-move) ------------------------------------------- */

static int not_data(const char *n) { return !strcmp(n, ".") || !strcmp(n, "..") || !strncmp(n, "boot", 4) || !strncmp(n, ".boot", 5) || !strcmp(n, ".update"); }

uint64_t osi_used_by(const char *dir, int top)
{
    DIR *d = opendir(dir); struct dirent *e;
    uint64_t n = 0;
    while (d && (e = readdir(d))) {
        char p[OSI_PATH_CAP * 2]; struct stat st;
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..") || (top && not_data(e->d_name))) continue;
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        if (lstat(p, &st) != 0) continue;
        n += S_ISDIR(st.st_mode) ? osi_used_by(p, 0) : (uint64_t)st.st_blocks * 512;
    }
    if (d) closedir(d);
    return n;
}

static uint64_t sig_of(const char *dir, int top)            /* (the order of the names does not matter) */
{
    DIR *d = opendir(dir); struct dirent *e;
    uint64_t n = 0;
    while (d && (e = readdir(d))) {
        char p[OSI_PATH_CAP * 2]; struct stat st;
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..") || (top && not_data(e->d_name))) continue;
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        if (lstat(p, &st) != 0) continue;
        uint64_t h = 1469598103934665603ull;
        for (const char *c = p; *c; c++) h = (h ^ (unsigned char)*c) * 1099511628211ull;
        if (S_ISDIR(st.st_mode)) { n += h + sig_of(p, 0); continue; }
        const uint64_t w[3] = { (uint64_t)st.st_size, (uint64_t)st.st_mtim.tv_sec, (uint64_t)st.st_mtim.tv_nsec };
        for (int i = 0; i < 3; i++) h = (h ^ w[i]) * 1099511628211ull;
        n += h ^ (h >> 29);
    }
    if (d) closedir(d);
    return n;
}
uint64_t osi_folder_sig(const char *dir) { return sig_of(dir, 1); }

/* osi.h: the security directory (data directory 4) of a PE file's head */
int osi_pe_head_signed(const unsigned char *h, size_t n)
{
    if (n < 0x40) return 0;
    const uint32_t pe = h[0x3c] | h[0x3d] << 8 | h[0x3e] << 16 | (uint32_t)h[0x3f] << 24;
    if (pe >= n || pe + 24 + 2 > n || memcmp(h + pe, "PE\0\0", 4)) return 0;
    const unsigned magic = h[pe + 24] | h[pe + 25] << 8;
    const size_t dd = pe + 24 + (magic == 0x20b ? 112 : 96) + 4 * 8;
    if (dd + 8 > n) return 0;
    return (h[dd + 4] | h[dd + 5] | h[dd + 6] | h[dd + 7]) != 0;
}
