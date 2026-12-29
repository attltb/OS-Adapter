/*
 * install/osi_disks.c — a machine's hard disks on the host OS (the image mount bundle · «OS Adapter
 * Disks» · DESIGN-INSTALL-LAYOUT.md §이미지 마운트 · 2026-11-25 user): the machine's TOPOLOGY.INI
 * names its disks; each image is mounted INTO THE HOST OS (its own file manager shows it), so a guest
 * OS's disk is reachable from the OS that holds the install folder — as a multi-boot neighbour's is.
 *
 * The machine side (TOPOLOGY parse · which image file a reference means) is shared with Windows; the
 * mount is per OS — Linux: udisks (the desktop's own service for USB sticks: a loop device with its
 * partitions, no root — the install folder is the user's, §owner).  A disk changed here is seen as
 * «changed outside OS Adapter» by the machine that opens it next (disk_pool.c .osaw size/mtime).
 */
#include "install/osi.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#ifndef _WIN32
#include <dirent.h>
#include <limits.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#else
#define WIN32_LEAN_AND_MEAN
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#include <windows.h>
#include <winioctl.h>
#include <virtdisk.h>
#include <wchar.h>
#endif

/* ---- §vhd-tail — Windows attaches a raw image as a FIXED VHD (2026-11-25 user) -----------------------------
 * A fixed VHD is the raw bytes + a 512-byte footer.  The Windows mounter appends one for the mount and cuts it
 * off at the unmount, so the file is raw whenever it is not mounted on Windows.  A footer left behind (Windows
 * went down while mounted) is cut off by whoever opens the image next: the VMM (disk.c §vhd-tail), the Linux
 * mounter, the Windows one.  Ours = «conectix» · creator «osa » · current size = the rest of the file. */
static int vhd_tail_at(const unsigned char f[512], uint64_t fsize)
{
    if (memcmp(f, "conectix", 8) || memcmp(f + 28, "osa ", 4) || fsize < 1024) return 0;
    uint64_t cur = 0;
    for (int i = 0; i < 8; i++) cur = cur << 8 | f[48 + i];
    return cur == fsize - 512;
}

/* the VHD spec's CHS for a size (Appendix: CHS calculation) */
static void vhd_chs(uint64_t size, unsigned *cyl, unsigned *hd, unsigned *spt)
{
    uint64_t ts = size / 512, cth;
    if (ts > 65535ull * 16 * 255) ts = 65535ull * 16 * 255;
    if (ts >= 65535ull * 16 * 63) { *spt = 255; *hd = 16; cth = ts / *spt; }
    else {
        *spt = 17; cth = ts / *spt; *hd = (unsigned)((cth + 1023) / 1024);
        if (*hd < 4) *hd = 4;
        if (cth >= *hd * 1024ull || *hd > 16) { *spt = 31; *hd = 16; cth = ts / *spt; }
        if (cth >= *hd * 1024ull) { *spt = 63; *hd = 16; cth = ts / *spt; }
    }
    *cyl = (unsigned)(cth / *hd);
}

static void be(unsigned char *p, uint64_t v, int n) { for (int i = n - 1; i >= 0; i--) { p[i] = (unsigned char)v; v >>= 8; } }

static void vhd_footer(unsigned char f[512], uint64_t size)
{
    memset(f, 0, 512);
    memcpy(f, "conectix", 8);
    be(f + 8, 2, 4);                                     /* features: reserved bit */
    be(f + 12, 0x10000, 4);                              /* format 1.0 */
    be(f + 16, ~0ull, 8);                                /* data offset: none (fixed) */
    be(f + 24, (uint64_t)time(NULL) - 946684800ull, 4);  /* seconds since 2000-01-01 */
    memcpy(f + 28, "osa ", 4);
    be(f + 32, 0x10000, 4);
    memcpy(f + 36, "Wi2k", 4);
    be(f + 40, size, 8);                                 /* original · current size */
    be(f + 48, size, 8);
    unsigned c, h, sp;
    vhd_chs(size, &c, &h, &sp);
    be(f + 56, c, 2); f[58] = (unsigned char)h; f[59] = (unsigned char)sp;
    be(f + 60, 2, 4);                                    /* disk type: fixed */
    for (int i = 0; i < 16; i++) f[68 + i] = (unsigned char)(rand() ^ (i * 37));   /* unique id */
    uint32_t sum = 0;
    for (int i = 0; i < 512; i++) sum += f[i];
    be(f + 64, ~sum, 4);
}

static const char *ide_name(const char *v)
{
    if (!strcasecmp(v, "primary_master"))   return "Primary Master";
    if (!strcasecmp(v, "primary_slave"))    return "Primary Slave";
    if (!strcasecmp(v, "secondary_master")) return "Secondary Master";
    if (!strcasecmp(v, "secondary_slave"))  return "Secondary Slave";
    return v;
}

#ifdef _WIN32
static int ref_path_win(const char *ref, char *out, size_t cap, char *why, size_t wcap);
#endif
/* A reference (TOPOLOGY image =) → the image's path on this host.  0 = found.
 *   <name> · pool:<name>          the shared disk pool: <install>/disks/<name>
 *   gpt:<partguid>:<path>         a file on another volume — that partition, mounted here
 *   mbr:<sig8>/<idx>:<path>       (MBR partitions carry «<sig>-<idx>» as their PARTUUID)
 *   mbr:<serial8>/0:<path>        a disk formatted without a partition table, by its volume's serial (fs/volume_ref.h) */
static int ref_path(const char *install, const char *ref, char *out, size_t cap, char *why, size_t wcap)
{
    out[0] = 0;
    if (!strncasecmp(ref, "pool:", 5)) ref += 5;
    if (strncasecmp(ref, "gpt:", 4) && strncasecmp(ref, "mbr:", 4)) {
        while (*ref == '/') ref++;
#ifdef _WIN32
        snprintf(out, cap, "%s\\disks\\%s", install, ref);
        for (char *c = out; *c; c++) if (*c == '/') *c = '\\';
#else
        snprintf(out, cap, "%s/disks/%s", install, ref);
#endif
        if (!osi_plat_exists(out)) { snprintf(why, wcap, "not in the disk pool"); out[0] = 0; return -1; }
        return 0;
    }
#ifdef _WIN32
    return ref_path_win(ref, out, cap, why, wcap);
#else
    char partuuid[80];
    const char *p = ref + 4, *colon = strchr(p, ':');
    if (!colon) { snprintf(why, wcap, "a reference this tool does not know"); return -1; }
    if (!strncasecmp(ref, "gpt:", 4)) snprintf(partuuid, sizeof partuuid, "%.*s", (int)(colon - p), p);
    else {
        const char *sl = memchr(p, '/', (size_t)(colon - p));
        if (!sl) { snprintf(why, wcap, "a reference this tool does not know"); return -1; }
        snprintf(partuuid, sizeof partuuid, "%.*s-%02x", (int)(sl - p), p, atoi(sl + 1));
    }
    for (char *c = partuuid; *c; c++) *c = (char)tolower((unsigned char)*c);
    char link[160], dev[PATH_MAX];
    snprintf(link, sizeof link, "/dev/disk/by-partuuid/%s", partuuid);
    const size_t pl = strlen(partuuid);
    if (pl == 11 && !strcmp(partuuid + 8, "-00")) {        /* «1234-ABCD» · NTFS 16 digits · ext «1234abcd-…» */
        DIR *ud = opendir("/dev/disk/by-uuid");
        struct dirent *e;
        while (ud && (e = readdir(ud))) {
            const char *u = e->d_name;
            const size_t ul = strlen(u);
            if (ul == 9 ? !strncasecmp(u, partuuid, 4) && !strncasecmp(u + 5, partuuid + 4, 4)
                        : (ul == 16 || ul == 36) && !strncasecmp(ul == 16 ? u + 8 : u, partuuid, 8)) {
                snprintf(link, sizeof link, "/dev/disk/by-uuid/%.60s", u);
                break;
            }
        }
        if (ud) closedir(ud);
    }
    if (!realpath(link, dev)) { snprintf(why, wcap, "its volume is not connected"); return -1; }
    char mnt[OSI_PATH_CAP] = "";
    FILE *f = fopen("/proc/self/mounts", "r");
    char l[2 * OSI_PATH_CAP];
    while (f && !mnt[0] && fgets(l, sizeof l, f)) {
        char d[OSI_PATH_CAP], m[OSI_PATH_CAP];
        if (sscanf(l, "%1023s %1023s", d, m) != 2 || strcmp(d, dev)) continue;
        size_t o = 0;                                   /* «\040» → space … */
        for (const char *s = m; *s && o + 1 < sizeof mnt; s++) {
            if (s[0] == '\\' && isdigit((unsigned char)s[1]) && isdigit((unsigned char)s[2]) && isdigit((unsigned char)s[3]))
                { mnt[o++] = (char)((s[1] - '0') * 64 + (s[2] - '0') * 8 + (s[3] - '0')); s += 3; }
            else mnt[o++] = *s;
        }
        mnt[o] = 0;
    }
    if (f) fclose(f);
    if (!mnt[0]) { snprintf(why, wcap, "its volume (%s) is not mounted", dev); return -1; }
    snprintf(out, cap, "%s%s%s", strcmp(mnt, "/") ? mnt : "", colon[1] == '/' ? "" : "/", colon + 1);
    if (!osi_plat_exists(out)) { snprintf(why, wcap, "not found on its volume"); out[0] = 0; return -1; }
    return 0;
#endif
}

/* ---- the block devices this OS sees (lsblk: the udev database — no root) ------------------------------ */
#ifndef _WIN32
typedef struct { char path[48], type[8], pk[32], ptuuid[48], uuid[48], mnt[OSI_PATH_CAP], model[64], size[16]; } blk_t;
static blk_t g_blk[256];
static int   g_nblk;

static void pair(const char *l, const char *key, char *out, size_t cap)
{
    out[0] = 0;
    char k[24];
    snprintf(k, sizeof k, " %s=\"", key);
    char line[4096];
    snprintf(line, sizeof line, " %s", l);
    const char *b = strstr(line, k);
    if (!b) return;
    b += strlen(k);
    size_t o = 0;
    for (; *b && *b != '"' && o + 1 < cap; b++) {
        if (b[0] == '\\' && b[1] == 'x' && isxdigit((unsigned char)b[2]) && isxdigit((unsigned char)b[3])) {
            char h[3] = { b[2], b[3], 0 }; out[o++] = (char)strtol(h, NULL, 16); b += 3;
        } else out[o++] = *b;
    }
    out[o] = 0;
}

static void blk_scan(void)
{
    g_nblk = 0;
    FILE *f = popen("LC_ALL=C lsblk -P -b -o PATH,TYPE,PKNAME,PTUUID,UUID,MOUNTPOINT,MODEL,SIZE 2>/dev/null", "r");
    char l[4096];
    while (f && fgets(l, sizeof l, f) && g_nblk < 256) {
        blk_t *b = &g_blk[g_nblk++];
        pair(l, "PATH", b->path, sizeof b->path);   pair(l, "TYPE", b->type, sizeof b->type);
        pair(l, "PKNAME", b->pk, sizeof b->pk);     pair(l, "PTUUID", b->ptuuid, sizeof b->ptuuid);
        pair(l, "UUID", b->uuid, sizeof b->uuid);   pair(l, "MOUNTPOINT", b->mnt, sizeof b->mnt);
        pair(l, "MODEL", b->model, sizeof b->model); pair(l, "SIZE", b->size, sizeof b->size);
    }
    if (f) pclose(f);
}

/* A passthrough disk's identity → its /dev node here (the guest's own rules: the GPT disk GUID, else the MBR
 * signature — the first FAT partition's volume serial settles a signature two disks share, or none). */
static void phys_find(osi_mdisk_t *x)
{
    blk_scan();
    int hit = -1, nsig = 0;
    for (int i = 0; i < g_nblk; i++) {
        if (strcmp(g_blk[i].type, "disk") || !g_blk[i].ptuuid[0]) continue;
        if (x->id_gpt[0] && !strcasecmp(g_blk[i].ptuuid, x->id_gpt)) { hit = i; nsig = 1; break; }
        if (x->id_mbr[0] && strtoul(x->id_mbr, NULL, 16) && strtoul(g_blk[i].ptuuid, NULL, 16) == strtoul(x->id_mbr, NULL, 16)
            && strlen(g_blk[i].ptuuid) == 8) { if (!nsig++) hit = i; }
    }
    if (nsig != 1 && x->id_volser[0]) {                 /* the volume serial: «XXXX-XXXX» on a FAT partition */
        unsigned long vs = strtoul(x->id_volser, NULL, 16);
        char want[16];
        snprintf(want, sizeof want, "%04lX-%04lX", (vs >> 16) & 0xFFFF, vs & 0xFFFF);
        hit = -1;
        for (int i = 0; i < g_nblk && hit < 0; i++)
            if (!strcmp(g_blk[i].type, "part") && !strcasecmp(g_blk[i].uuid, want))
                for (int k = 0; k < g_nblk; k++)
                    if (!strcmp(g_blk[k].type, "disk") && !strcmp(g_blk[k].path + 5, g_blk[i].pk)) hit = k;
    }
    if (hit < 0) { snprintf(x->why, sizeof x->why, "this physical disk is not connected to this computer"); return; }
    blk_t *b = &g_blk[hit];
    snprintf(x->path, sizeof x->path, "%s", b->path);
    unsigned long long sz = strtoull(b->size, NULL, 10);
    char gb[32];
    if (sz >= 1000000000ull) snprintf(gb, sizeof gb, "%.1f GB", sz / 1e9); else snprintf(gb, sizeof gb, "%llu MB", sz / 1000000ull);
    snprintf(x->name, sizeof x->name, "%s (%s)", b->model[0] ? b->model : "Physical disk", gb);
}
#else
/* A passthrough disk's identity → «\\.\PhysicalDriveN» here (the GPT disk GUID, else the MBR signature). */
static void phys_find(osi_mdisk_t *x)
{
    char want[48];
    snprintf(want, sizeof want, "%s", x->id_gpt[0] ? x->id_gpt : x->id_mbr);
    for (char *c = want; *c; c++) *c = (char)tolower((unsigned char)*c);
    for (int n = 0; n < 64; n++) {
        wchar_t dp[40];
        _snwprintf(dp, 40, L"\\\\.\\PhysicalDrive%d", n);
        HANDLE h = CreateFileW(dp, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        if (h == INVALID_HANDLE_VALUE) continue;
        union { DRIVE_LAYOUT_INFORMATION_EX l; unsigned char b[sizeof(DRIVE_LAYOUT_INFORMATION_EX) + 128 * sizeof(PARTITION_INFORMATION_EX)]; } L;
        DISK_GEOMETRY_EX geo = { 0 };                     /* (LENGTH_INFO wants read access — this handle has none) */
        DWORD got;
        int ok = DeviceIoControl(h, IOCTL_DISK_GET_DRIVE_LAYOUT_EX, NULL, 0, &L, sizeof L, &got, NULL);
        DeviceIoControl(h, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX, NULL, 0, &geo, sizeof geo, &got, NULL);
        CloseHandle(h);
        if (!ok) continue;
        char id[48] = "";
        if (L.l.PartitionStyle == PARTITION_STYLE_GPT) {
            GUID *g = &L.l.Gpt.DiskId;
            snprintf(id, sizeof id, "%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x", g->Data1, g->Data2, g->Data3,
                     g->Data4[0], g->Data4[1], g->Data4[2], g->Data4[3], g->Data4[4], g->Data4[5], g->Data4[6], g->Data4[7]);
        } else if (L.l.PartitionStyle == PARTITION_STYLE_MBR) snprintf(id, sizeof id, "%08lx", (unsigned long)L.l.Mbr.Signature);
        if (!id[0] || strcmp(id, want)) continue;
        snprintf(x->path, sizeof x->path, "\\\\.\\PhysicalDrive%d", n);
        uint64_t sz = (uint64_t)geo.DiskSize.QuadPart;
        char gb[32];
        if (sz >= 1000000000ull) snprintf(gb, sizeof gb, "%.1f GB", sz / 1e9); else snprintf(gb, sizeof gb, "%llu MB", (unsigned long long)(sz / 1000000ull));
        snprintf(x->name, sizeof x->name, "Disk %d (%s)", n, gb);
        return;
    }
    snprintf(x->why, sizeof x->why, "this physical disk is not connected to this computer");
}
#endif

int osi_machine_disks(const char *install, const char *machine, osi_mdisk_t *out, int cap)
{
    char p[OSI_PATH_CAP + 300];
    snprintf(p, sizeof p, "%s/machines/%s/TOPOLOGY.INI", install, machine);
    static char txt[65536];
    size_t n = 0;
    if (osi_plat_read(p, txt, sizeof txt - 1, &n) != 0) return 0;      /* no hard disk (the defaults have none) */
    txt[n] = 0;
    int k = 0;
    osi_mdisk_t *d = NULL;
    for (char *l = txt; l && *l && k <= cap; ) {
        char *e = strchr(l, '\n');
        if (e) *e = 0;
        char *s = l;
        while (*s == ' ' || *s == '\t') s++;
        size_t sl = strcspn(s, "\r");
        s[sl] = 0;
        if (*s == '[') {
            d = NULL;
            if (!strncasecmp(s, "[hdd.", 5) && k < cap) {
                d = &out[k++];
                memset(d, 0, sizeof *d);
                snprintf(d->slot, sizeof d->slot, "Hard Disk %d", atoi(s + 5) + 1);
            }
        } else if (d && *s && *s != ';' && *s != '#') {
            char *eq = strchr(s, '=');
            if (eq) {
                char key[48], *v = eq + 1;
                snprintf(key, sizeof key, "%.*s", (int)(eq - s), s);
                for (int i = (int)strlen(key) - 1; i >= 0 && (key[i] == ' ' || key[i] == '\t'); i--) key[i] = 0;
                while (*v == ' ' || *v == '\t') v++;
                if (!strcasecmp(key, "ide"))        snprintf(d->where, sizeof d->where, "%s", ide_name(v));
                else if (!strcasecmp(key, "image")) snprintf(d->ref, sizeof d->ref, "%s", v);
                else if (!strcasecmp(key, "identity_gpt_disk")) { snprintf(d->id_gpt, sizeof d->id_gpt, "%s", v); d->passthrough = 1; }
                else if (!strcasecmp(key, "identity_mbr"))      { snprintf(d->id_mbr, sizeof d->id_mbr, "%s", v); d->passthrough = 1; }
                else if (!strcasecmp(key, "identity_volser"))   { snprintf(d->id_volser, sizeof d->id_volser, "%s", v); d->passthrough = 1; }
            }
        }
        l = e ? e + 1 : NULL;
    }
    for (int i = 1; i < k; i++)                         /* by slot number, whatever order the file has */
        for (int j = i; j > 0 && atoi(out[j - 1].slot + 10) > atoi(out[j].slot + 10); j--) {
            osi_mdisk_t t = out[j]; out[j] = out[j - 1]; out[j - 1] = t;
        }
    for (int i = 0; i < k; i++) {
        osi_mdisk_t *x = &out[i];
        if (x->ref[0]) {
            x->passthrough = 0;
            const char *b = strrchr(x->ref, '/'), *c = strrchr(x->ref, ':');
            if (c && (!b || c > b)) b = c;
            snprintf(x->name, sizeof x->name, "%s", b ? b + 1 : x->ref);
            ref_path(install, x->ref, x->path, sizeof x->path, x->why, sizeof x->why);
        } else if (x->passthrough) {
            snprintf(x->name, sizeof x->name, "(physical disk)");
            phys_find(x);
        } else {
            snprintf(x->name, sizeof x->name, "(none)");
            snprintf(x->why, sizeof x->why, "no disk in this slot");
        }
    }
    return k;
}

int osi_list_machines(const char *install, char (*names)[256], int cap)
{
    char p[OSI_PATH_CAP + 16];
    snprintf(p, sizeof p, "%s/machines", install);
    int n = osi_plat_list_dirs(p, names, cap);
    for (int i = 1; i < n; i++)                         /* by name, as the Manager lists them */
        for (int j = i; j > 0 && strcasecmp(names[j - 1], names[j]) > 0; j--) {
            char t[256]; memcpy(t, names[j], 256); memcpy(names[j], names[j - 1], 256); memcpy(names[j - 1], t, 256);
        }
    return n;
}

#ifndef _WIN32
/* §vhd-tail: a footer a Windows mount left → cut off (1 = cut) */
int osi_vhd_strip(const char *img)
{
    struct stat st;
    if (stat(img, &st) || st.st_size < 1024 || (st.st_size & 511)) return 0;
    int fd = open(img, O_RDWR | O_CLOEXEC);
    if (fd < 0) return 0;
    unsigned char f[512];
    int cut = pread(fd, f, 512, st.st_size - 512) == 512 && vhd_tail_at(f, (uint64_t)st.st_size) &&
              ftruncate(fd, st.st_size - 512) == 0;
    close(fd);
    return cut;
}

/* ---- Linux: udisks ------------------------------------------------------------------------ */

/* The loop device backing `img` now («loop12»), or "" — /sys/block/loopN/loop/backing_file. */
static void loop_of(const char *img, char *out, size_t cap)
{
    out[0] = 0;
    char want[PATH_MAX];
    if (!realpath(img, want)) return;
    DIR *dir = opendir("/sys/block");
    struct dirent *e;
    while (dir && (e = readdir(dir))) {
        if (strncmp(e->d_name, "loop", 4)) continue;
        char p[300], b[PATH_MAX] = "";
        snprintf(p, sizeof p, "/sys/block/%s/loop/backing_file", e->d_name);
        FILE *f = fopen(p, "r");
        if (!f) continue;
        if (fgets(b, sizeof b, f)) b[strcspn(b, "\n")] = 0;
        fclose(f);
        if (!strcmp(b, want)) { snprintf(out, cap, "%s", e->d_name); break; }
    }
    if (dir) closedir(dir);
}

static void mount_of(const char *dev, char *out, size_t cap)
{
    out[0] = 0;
    FILE *f = fopen("/proc/self/mounts", "r");
    char l[2 * OSI_PATH_CAP];
    while (f && fgets(l, sizeof l, f)) {
        char d[OSI_PATH_CAP], m[OSI_PATH_CAP];
        if (sscanf(l, "%1023s %1023s", d, m) != 2 || strcmp(d, dev)) continue;
        size_t o = 0;
        for (const char *s = m; *s && o + 1 < cap; s++) {
            if (s[0] == '\\' && isdigit((unsigned char)s[1]) && isdigit((unsigned char)s[2]) && isdigit((unsigned char)s[3]))
                { out[o++] = (char)((s[1] - '0') * 64 + (s[2] - '0') * 8 + (s[3] - '0')); s += 3; }
            else out[o++] = *s;
        }
        out[o] = 0;
        break;
    }
    if (f) fclose(f);
}

/* The partitions of loop device `loop` («loop12p1» …) — none: the whole device (a disk with no table). */
static int loop_parts(const char *loop, char (*parts)[32], int cap)
{
    char p[300];
    snprintf(p, sizeof p, "/sys/block/%s", loop);
    DIR *dir = opendir(p);
    struct dirent *e;
    int n = 0;
    size_t ll = strlen(loop);
    while (dir && (e = readdir(dir)) && n < cap)
        if (!strncmp(e->d_name, loop, ll) && e->d_name[ll] == 'p') snprintf(parts[n++], 32, "%s", e->d_name);
    if (dir) closedir(dir);
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && atoi(parts[j - 1] + ll + 1) > atoi(parts[j] + ll + 1); j--)
            { char t[32]; memcpy(t, parts[j], 32); memcpy(parts[j], parts[j - 1], 32); memcpy(parts[j - 1], t, 32); }
    return n;
}

static int is_dev(const char *t) { return !strncmp(t, "/dev/", 5); }

/* A physical disk's partitions (none: the disk itself) and their mounts, from lsblk. */
static int phys_parts(const char *disk, osi_mpart_t *parts, int cap)
{
    blk_scan();
    int k = 0;
    for (int i = 0; i < g_nblk && k < cap; i++)
        if (!strcmp(g_blk[i].type, "part") && !strcmp(g_blk[i].pk, disk + 5)) {
            snprintf(parts[k].dev, sizeof parts[k].dev, "%s", g_blk[i].path);
            snprintf(parts[k].mnt, sizeof parts[k].mnt, "%s", g_blk[i].mnt);
            k++;
        }
    for (int i = 0; i < g_nblk && !k && cap; i++)
        if (!strcmp(g_blk[i].path, disk)) {
            snprintf(parts[0].dev, sizeof parts[0].dev, "%s", disk);
            snprintf(parts[0].mnt, sizeof parts[0].mnt, "%s", g_blk[i].mnt);
            k = 1;
        }
    return k;
}
static int udisks_mount_point(const char *m) { return !strncmp(m, "/media/", 7) || !strncmp(m, "/run/media/", 11); }

int osi_disk_state(const char *img, osi_mpart_t *parts, int cap, int *attached)
{
    if (is_dev(img)) {
        int n = phys_parts(img, parts, cap);
        *attached = 0;
        for (int i = 0; i < n; i++) if (parts[i].mnt[0]) *attached = 1;
        return n;
    }
    char loop[64], pn[16][32];
    loop_of(img, loop, sizeof loop);
    *attached = loop[0] != 0;
    if (!loop[0]) return 0;
    int np = loop_parts(loop, pn, 16), k = 0;
    if (np == 0) { snprintf(pn[0], 32, "%s", loop); np = 1; }
    for (int i = 0; i < np && k < cap; i++) {
        osi_mpart_t *m = &parts[k++];
        memset(m, 0, sizeof *m);
        snprintf(m->dev, sizeof m->dev, "/dev/%s", pn[i]);
        mount_of(m->dev, m->mnt, sizeof m->mnt);
    }
    return k;
}

static int disk_mount_raw(const char *img, char *err, size_t errcap)
{
    char o[1024], loop[64];
    err[0] = 0;
    if (access("/usr/bin/udisksctl", X_OK) && access("/bin/udisksctl", X_OK))
        { snprintf(err, errcap, "udisks is not installed (the udisks2 package)"); return -1; }
    if (is_dev(img)) {                                  /* a physical disk: its partitions, as they are */
        osi_mpart_t mp[16];
        int np = phys_parts(img, mp, 16), mounted = 0;
        char lasterr[512] = "";
        for (int i = 0; i < np; i++) {
            if (mp[i].mnt[0]) { mounted++; continue; }
            if (osi_udisksctl(o, sizeof o, "mount", "-b", mp[i].dev, NULL) == 0) mounted++;
            else if (np == 1 || (!strstr(o, "not a mountable filesystem") && !strstr(o, "No filesystem")))
                snprintf(lasterr, sizeof lasterr, "%s: %s", mp[i].dev, o);
        }
        if (!mounted) { snprintf(err, errcap, "%s", lasterr[0] ? lasterr : "no partition with a filesystem on it"); return -1; }
        if (lasterr[0]) snprintf(err, errcap, "%s", lasterr);
        return 0;
    }
    loop_of(img, loop, sizeof loop);
    if (!loop[0]) osi_vhd_strip(img);                    /* §vhd-tail: not one more sector at the end */
    int ours = !loop[0];                                 /* set up by this call: let it go again on failure */
    if (!loop[0]) {
        if (osi_udisksctl(o, sizeof o, "loop-setup", "-f", img, NULL) != 0) { snprintf(err, errcap, "%s", o); return -1; }
        for (int i = 0; i < 40 && !loop[0]; i++) {     /* «Mapped file … as /dev/loopN.» — and /sys knows it */
            loop_of(img, loop, sizeof loop);
            if (!loop[0]) { struct timespec ts = { 0, 50000000 }; nanosleep(&ts, NULL); }
        }
        if (!loop[0]) { snprintf(err, errcap, "the loop device did not appear (%s)", o); return -1; }
    }
    /* the kernel reads the partition table a moment after the device is set up */
    char pn[16][32];
    int np = 0;
    for (int i = 0; i < 20 && !(np = loop_parts(loop, pn, 16)); i++) { struct timespec ts = { 0, 50000000 }; nanosleep(&ts, NULL); }
    if (np == 0) { snprintf(pn[0], 32, "%s", loop); np = 1; }
    int mounted = 0;
    char lasterr[512] = "";
    for (int i = 0; i < np; i++) {
        char dev[48], m[OSI_PATH_CAP];
        snprintf(dev, sizeof dev, "/dev/%s", pn[i]);
        mount_of(dev, m, sizeof m);
        if (m[0]) { mounted++; continue; }
        if (osi_udisksctl(o, sizeof o, "mount", "-b", dev, NULL) == 0) mounted++;
        else if (np == 1 || (!strstr(o, "NotSupported") && !strstr(o, "not a mountable filesystem") && !strstr(o, "No filesystem")))
            snprintf(lasterr, sizeof lasterr, "%s: %s", dev, o);  /* an extended partition has no filesystem: quiet */
    }
    if (!mounted) {
        snprintf(err, errcap, "%s", lasterr[0] ? lasterr : "no partition with a filesystem on it");
        if (ours) { char dev[48]; snprintf(dev, sizeof dev, "/dev/%s", loop); osi_udisksctl(o, sizeof o, "loop-delete", "-b", dev, NULL); }
        return -1;
    }
    if (lasterr[0]) snprintf(err, errcap, "%s", lasterr);         /* some mounted, one did not */
    return 0;
}

static int disk_unmount_raw(const char *img, char *err, size_t errcap)
{
    char o[1024], loop[64], pn[16][32];
    err[0] = 0;
    if (is_dev(img)) {                                  /* a physical disk: what udisks mounted — never the system's */
        osi_mpart_t mp[16];
        int np = phys_parts(img, mp, 16);
        for (int i = 0; i < np; i++) {
            if (!mp[i].mnt[0]) continue;
            if (!udisks_mount_point(mp[i].mnt)) { snprintf(err, errcap, "%s is mounted by the system - left as it is", mp[i].mnt); continue; }
            if (osi_udisksctl(o, sizeof o, "unmount", "-b", mp[i].dev, NULL) != 0) {
                snprintf(err, errcap, strstr(o, "busy") ? "%s is in use - close the files and windows open there" : "%s: %s",
                         mp[i].mnt, o);
                return -1;
            }
        }
        return 0;
    }
    loop_of(img, loop, sizeof loop);
    if (!loop[0]) return 0;                              /* not mounted */
    int np = loop_parts(loop, pn, 16);
    if (np == 0) { snprintf(pn[0], 32, "%s", loop); np = 1; }
    for (int i = 0; i < np; i++) {
        char dev[48], m[OSI_PATH_CAP];
        snprintf(dev, sizeof dev, "/dev/%s", pn[i]);
        mount_of(dev, m, sizeof m);
        if (!m[0]) continue;
        if (osi_udisksctl(o, sizeof o, "unmount", "-b", dev, NULL) != 0) {
            snprintf(err, errcap, strstr(o, "busy") ? "%s is in use - close the files and windows open there" : "%s: %s",
                     m, o);
            return -1;
        }
    }
    char dev[48];
    snprintf(dev, sizeof dev, "/dev/%s", loop);
    loop_of(img, loop, sizeof loop);                    /* udisks may have let it go by itself (autoclear) */
    if (loop[0] && osi_udisksctl(o, sizeof o, "loop-delete", "-b", dev, NULL) != 0) { snprintf(err, errcap, "%s", o); return -1; }
    return 0;
}
/* ---- «mounted by us» — a runtime mark per target (the box runner unmounts those by itself) ---------------- */
static void mark_path(const char *target, char *out, size_t cap)
{
    const char *rt = getenv("XDG_RUNTIME_DIR");
    char base[256];
    if (rt && *rt) snprintf(base, sizeof base, "%s/os-adapter", rt);
    else           snprintf(base, sizeof base, "/run/user/%u/os-adapter", (unsigned)getuid());
    char name[OSI_PATH_CAP];
    size_t o = 0;
    for (const char *c = target; *c && o + 1 < sizeof name; c++) name[o++] = *c == '/' ? '%' : *c;
    name[o] = 0;
    snprintf(out, cap, "%s/mounts/%s", base, name);
}
static void mark_set(const char *target, int on)
{
    char p[OSI_PATH_CAP + 300];
    mark_path(target, p, sizeof p);
    if (!on) { unlink(p); return; }
    char d[OSI_PATH_CAP + 300];
    snprintf(d, sizeof d, "%s", p);
    char *sl = strrchr(d, '/');
    if (sl) { *sl = 0; osi_plat_mkdirs(d); }
    FILE *f = fopen(p, "w");
    if (f) { fprintf(f, "%s\n", target); fclose(f); }
}
int osi_disk_ours(const char *target)
{
    char p[OSI_PATH_CAP + 300];
    mark_path(target, p, sizeof p);
    return access(p, F_OK) == 0;
}

/* A machine running on this OS (the box runner) has it: an image — the VMM's own lock (§pool-lock flock) · a
 * physical disk — the box's mark ($XDG_RUNTIME_DIR/os-adapter/box/<dev> = its pid, alive). */
static int in_box(const char *target)
{
    if (!is_dev(target)) {
        int fd = open(target, O_RDONLY | O_CLOEXEC);
        if (fd < 0) return 0;
        int busy = flock(fd, LOCK_EX | LOCK_NB) != 0 && (errno == EWOULDBLOCK || errno == EAGAIN);
        close(fd);
        return busy;
    }
    char p[OSI_PATH_CAP + 300];
    mark_path(target, p, sizeof p);
    char *m = strstr(p, "/mounts/");
    if (!m) return 0;
    char q[OSI_PATH_CAP + 300];
    snprintf(q, sizeof q, "%.*s/box/%s", (int)(m - p), p, m + 8);
    FILE *f = fopen(q, "r");
    if (!f) return 0;
    long pid = 0;
    if (fscanf(f, "%ld", &pid) != 1) pid = 0;
    fclose(f);
    return pid > 0 && kill((pid_t)pid, 0) == 0;
}

int osi_disk_mount(const char *img, char *err, size_t errcap)
{
    if (in_box(img)) { snprintf(err, errcap, "a machine running on this computer is using it - turn the machine off first"); return -1; }
    int rc = disk_mount_raw(img, err, errcap);
    if (rc == 0) mark_set(img, 1);
    return rc;
}

int osi_disk_unmount(const char *img, char *err, size_t errcap)
{
    int rc = disk_unmount_raw(img, err, errcap);
    if (rc == 0) {
        osi_mpart_t mp[16]; int att = 0;
        osi_disk_state(img, mp, 16, &att);
        if (!att) mark_set(img, 0);
    }
    return rc;
}

/* ---- the box runner: may this machine start here? (DESIGN-INSTALL-LAYOUT.md §박스 실행기 · 2026-11-25 user) ----
 * A guest disk the host has mounted is refused with what to do («unmount it first»); one OUR mount bundle
 * mounted is unmounted here, unless that fails (files in use).  phys = the passthrough disks' /dev nodes
 * (the runner opens each through pkexec).  0 = may start · 1 = refused (msg says why). */
int osi_box_check(const char *install, const char *machine, char *msg, size_t cap, char (*phys)[48], int *nphys)
{
    static osi_mdisk_t d[8];
    int nd = osi_machine_disks(install, machine, d, 8);
    msg[0] = 0;
    *nphys = 0;
    for (int i = 0; i < nd; i++) {
        if (!d[i].path[0]) continue;                       /* not reachable: the machine says so at start */
        osi_mpart_t mp[16]; int att = 0;
        int np = osi_disk_state(d[i].path, mp, 16, &att);
        if (att) {
            const char *where = "";
            for (int k = 0; k < np && !where[0]; k++) if (mp[k].mnt[0]) where = mp[k].mnt;
            if (osi_disk_ours(d[i].path)) {
                char e[512];
                if (osi_disk_unmount(d[i].path, e, sizeof e) != 0) {
                    snprintf(msg, cap, "%s (%s) is mounted at %s and cannot be unmounted now: %s",
                             d[i].slot, d[i].name, where[0] ? where : "?", e);
                    return 1;
                }
                continue;
            }
            if (where[0]) snprintf(msg, cap, "%s (%s) is mounted at %s - unmount it first.", d[i].slot, d[i].name, where);
            else          snprintf(msg, cap, "%s (%s) is attached to this computer (a loop device) - detach it first.",
                                   d[i].slot, d[i].name);
            return 1;
        }
        if (d[i].passthrough && *nphys < 8) snprintf(phys[(*nphys)++], 48, "%s", d[i].path);
    }
    return 0;
}
/* ---- §box passthrough — one whole disk opened as root, handed to the user's runner (pkexec osa-install open-disk) ----
 * The runner listens on a unix socket of its own; this connects and sends the descriptor (SCM_RIGHTS) — the
 * machine then uses that disk and no other.  A disk with anything mounted on it is refused (the host's own). */
#include <sys/socket.h>
#include <sys/un.h>
int osi_open_disk_send(const char *dev, const char *sock, char *err, size_t errcap)
{
    char real[PATH_MAX];
    int fd = -1;
    err[0] = 0;
    if (!realpath(dev, real) || strncmp(real, "/dev/", 5)) snprintf(err, errcap, "%s is not a disk", dev);
    else {
        char sys[300];
        snprintf(sys, sizeof sys, "/sys/block/%s", real + 5);
        osi_mpart_t mp[16]; int att = 0;
        if (access(sys, F_OK) != 0) snprintf(err, errcap, "%s is not a whole disk", real);
        else if (osi_disk_state(real, mp, 16, &att), att) snprintf(err, errcap, "%s has a mounted partition - it is in use here", real);
        else if ((fd = open(real, O_RDWR | O_CLOEXEC)) < 0) snprintf(err, errcap, "%s: %s", real, strerror(errno));
    }
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    snprintf(a.sun_path, sizeof a.sun_path, "%s", sock);
    if (s < 0 || connect(s, (struct sockaddr *)&a, sizeof a) != 0) {
        if (!err[0]) snprintf(err, errcap, "cannot reach the runner (%s)", strerror(errno));
        if (s >= 0) close(s);
        if (fd >= 0) close(fd);
        return -1;
    }
    char msg[600];
    snprintf(msg, sizeof msg, "%s", err[0] ? err : "ok");
    struct iovec io = { msg, strlen(msg) + 1 };
    union { struct cmsghdr h; char b[CMSG_SPACE(sizeof(int))]; } c;
    struct msghdr m = { .msg_iov = &io, .msg_iovlen = 1 };
    if (fd >= 0) {
        memset(&c, 0, sizeof c);
        m.msg_control = c.b; m.msg_controllen = sizeof c.b;
        struct cmsghdr *h = CMSG_FIRSTHDR(&m);
        h->cmsg_level = SOL_SOCKET; h->cmsg_type = SCM_RIGHTS; h->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(h), &fd, sizeof fd);
    }
    int rc = sendmsg(s, &m, 0) < 0 ? -1 : (fd >= 0 ? 0 : -1);
    close(s);
    if (fd >= 0) close(fd);
    return rc;
}
#endif

#ifdef _WIN32
/* ---- Windows: virtdisk (a raw image attached as a fixed VHD — §vhd-tail) ------------------------------------
 * Attach = Windows' own: the image's partitions get drive letters and show in Explorer like a USB stick.
 * PERMANENT_LIFETIME: it stays attached when this program exits (as Explorer's own «Mount»); detach is ours. */

static wchar_t *w8(const char *s)
{
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    wchar_t *w = malloc((size_t)(n > 0 ? n : 1) * sizeof *w);
    if (w) { if (n <= 0) w[0] = 0; else MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n); }
    return w;
}
static void u8(const wchar_t *w, char *out, size_t cap)
{
    if (!WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)cap, NULL, NULL) && cap) out[0] = 0;
}
/* an absolute Windows path (virtdisk wants backslashes) */
static wchar_t *wpath(const char *p)
{
    char q[OSI_PATH_CAP];
    snprintf(q, sizeof q, "%s", p);
    for (char *c = q; *c; c++) if (*c == '/') *c = '\\';
    wchar_t *w = w8(q), *full = malloc(32768 * sizeof *full);
    if (w && full && GetFullPathNameW(w, 32768, full, NULL)) { free(w); return full; }
    free(full);
    return w;
}
static void win_err(DWORD e, char *out, size_t cap)
{
    wchar_t m[512];
    if (e == ERROR_SHARING_VIOLATION) { snprintf(out, cap, "the image is in use - turn the machine off first"); return; }
    if (!FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, e,
                        MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US), m, 512, NULL) &&
        !FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, e, 0, m, 512, NULL)) {
        snprintf(out, cap, "error %lu", e); return;
    }
    u8(m, out, cap);
    size_t n = strlen(out);
    while (n && (out[n - 1] == '\n' || out[n - 1] == '\r' || out[n - 1] == '.')) out[--n] = 0;
}

static int file_tail(const wchar_t *w, unsigned char f[512], uint64_t *size)
{
    HANDLE h = CreateFileW(w, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return -1;
    LARGE_INTEGER sz, at;
    DWORD got = 0;
    int ok = GetFileSizeEx(h, &sz) && sz.QuadPart >= 512 && (at.QuadPart = sz.QuadPart - 512, SetFilePointerEx(h, at, NULL, FILE_BEGIN)) &&
             ReadFile(h, f, 512, &got, NULL) && got == 512;
    CloseHandle(h);
    *size = ok ? (uint64_t)sz.QuadPart : 0;
    return ok ? 0 : -1;
}

int osi_vhd_strip(const char *img)
{
    wchar_t *w = wpath(img);
    unsigned char f[512];
    uint64_t sz;
    int cut = 0;
    if (w && file_tail(w, f, &sz) == 0 && vhd_tail_at(f, sz)) {
        HANDLE h = CreateFileW(w, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
        if (h != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER at; at.QuadPart = (LONGLONG)(sz - 512);
            cut = SetFilePointerEx(h, at, NULL, FILE_BEGIN) && SetEndOfFile(h);
            CloseHandle(h);
        }
    }
    free(w);
    return cut;
}

static const VIRTUAL_STORAGE_TYPE VHD_TYPE = { VIRTUAL_STORAGE_TYPE_DEVICE_VHD,
    { 0xec984aec, 0xa0f9, 0x47e9, { 0x90, 0x1f, 0x71, 0x41, 0x5a, 0x66, 0x34, 0x5b } } };   /* VENDOR_MICROSOFT */

/* §vhd-sparse (2026-12-26, a real PC) — an image this Windows' Manager made is a sparse file (§win-sparse), which the plain open refuses
 * («must not be sparse», C03A001A); 0x400 = OPEN_VIRTUAL_DISK_FLAG_SUPPORT_SPARSE_FILES_ANY_FS takes it.  A Windows that does not
 * know the flag gets the plain open. */
static DWORD vhd_open(const wchar_t *w, VIRTUAL_DISK_ACCESS_MASK acc, HANDLE *h)
{
    DWORD e = OpenVirtualDisk((PVIRTUAL_STORAGE_TYPE)&VHD_TYPE, w, acc, (OPEN_VIRTUAL_DISK_FLAG)0x400, NULL, h);
    return e == ERROR_INVALID_PARAMETER || e == ERROR_NOT_SUPPORTED
         ? OpenVirtualDisk((PVIRTUAL_STORAGE_TYPE)&VHD_TYPE, w, acc, OPEN_VIRTUAL_DISK_FLAG_NONE, NULL, h) : e;
}
/* the attached image's disk number, or -1 (not attached · no footer) */
static int vhd_disknum(const wchar_t *w)
{
    unsigned char f[512];
    uint64_t sz;
    if (file_tail(w, f, &sz) != 0 || !vhd_tail_at(f, sz)) return -1;
    HANDLE h;
    if (vhd_open(w, VIRTUAL_DISK_ACCESS_GET_INFO, &h))
        return -1;
    wchar_t p[MAX_PATH];
    ULONG n = sizeof p;
    int num = -1;
    if (!GetVirtualDiskPhysicalPath(h, &n, p)) {          /* «\\.\PhysicalDrive3» — only while attached */
        const wchar_t *d = wcsstr(p, L"PhysicalDrive");
        if (d) num = _wtoi(d + 13);
    }
    CloseHandle(h);
    return num;
}

/* the volumes on disk `num`: «Volume{…}» + its first mount path (a drive letter, «D:\»), "" = none */
static int vols_on_disk(int num, osi_mpart_t *parts, int cap)
{
    wchar_t vn[MAX_PATH];
    HANDLE fv = FindFirstVolumeW(vn, MAX_PATH);
    int n = 0;
    if (fv == INVALID_HANDLE_VALUE) return 0;
    do {
        size_t l = wcslen(vn);
        if (l < 2) continue;
        vn[l - 1] = 0;                                     /* «\\?\Volume{…}» without its «\» to open it */
        HANDLE h = CreateFileW(vn, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        vn[l - 1] = L'\\';
        if (h == INVALID_HANDLE_VALUE) continue;
        union { VOLUME_DISK_EXTENTS v; unsigned char b[sizeof(VOLUME_DISK_EXTENTS) + 8 * sizeof(DISK_EXTENT)]; } x;
        DWORD got;
        int on = 0;
        if (DeviceIoControl(h, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, NULL, 0, &x, sizeof x, &got, NULL))
            for (DWORD i = 0; i < x.v.NumberOfDiskExtents; i++) if ((int)x.v.Extents[i].DiskNumber == num) on = 1;
        CloseHandle(h);
        if (!on || n >= cap) continue;
        wchar_t paths[1024];
        DWORD pl = 0;
        osi_mpart_t *m = &parts[n++];
        memset(m, 0, sizeof *m);
        u8(vn + 4, m->dev, sizeof m->dev);                 /* «Volume{…}\» */
        size_t dl = strlen(m->dev);
        if (dl && m->dev[dl - 1] == '\\') m->dev[dl - 1] = 0;
        if (GetVolumePathNamesForVolumeNameW(vn, paths, 1024, &pl) && paths[0]) u8(paths, m->mnt, sizeof m->mnt);
    } while (FindNextVolumeW(fv, vn, MAX_PATH));
    FindVolumeClose(fv);
    return n;
}

static int phys_num(const char *t)
{
    const char *d = strstr(t, "PhysicalDrive");
    return d ? atoi(d + 13) : -1;
}

int osi_disk_state(const char *img, osi_mpart_t *parts, int cap, int *attached)
{
    *attached = 0;
    int num = phys_num(img);
    if (num < 0) { wchar_t *w = wpath(img); num = w ? vhd_disknum(w) : -1; free(w); if (num >= 0) *attached = 1; }
    if (num < 0) return 0;
    int n = vols_on_disk(num, parts, cap);
    if (phys_num(img) >= 0) for (int i = 0; i < n; i++) if (parts[i].mnt[0]) *attached = 1;
    return n;
}

int osi_disk_ours(const char *target) { return phys_num(target) < 0; }   /* every attached image is the mounter's */

int osi_disk_mount(const char *img, char *err, size_t errcap)
{
    err[0] = 0;
    if (phys_num(img) >= 0) {                              /* a passthrough disk: Windows mounts its volumes itself */
        osi_mpart_t mp[16]; int att = 0;
        int np = osi_disk_state(img, mp, 16, &att);
        if (att) return 0;
        snprintf(err, errcap, np ? "Windows gives this disk's volumes no drive letter (Disk Management can assign one)"
                                 : "Windows sees no volume it can read on this disk");
        return -1;
    }
    wchar_t *w = wpath(img);
    if (!w) { snprintf(err, errcap, "out of memory"); return -1; }
    int rc = -1, added = 0;
    unsigned char f[512];
    uint64_t sz;
    if (vhd_disknum(w) >= 0) { rc = 0; goto out; }         /* attached already */
    if (file_tail(w, f, &sz) != 0) { snprintf(err, errcap, "cannot read the image"); goto out; }
    if (!vhd_tail_at(f, sz)) {
        if (sz & 511) { snprintf(err, errcap, "the image size is not a whole number of sectors"); goto out; }
        if (sz > 2040ull << 30) { snprintf(err, errcap, "the image is larger than Windows can attach (2040 GB)"); goto out; }
        HANDLE h = CreateFileW(w, FILE_APPEND_DATA, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
        if (h == INVALID_HANDLE_VALUE) {
            DWORD e = GetLastError();
            if (e == ERROR_ACCESS_DENIED) snprintf(err, errcap, "the image is read-only (or in use)");
            else win_err(e, err, errcap);
            goto out;
        }
        vhd_footer(f, sz);
        DWORD put = 0;
        added = WriteFile(h, f, 512, &put, NULL) && put == 512;
        CloseHandle(h);
        if (!added) { snprintf(err, errcap, "cannot write to the image"); goto out; }
    }
    HANDLE vd;
    DWORD e = vhd_open(w, VIRTUAL_DISK_ACCESS_ALL, &vd);
    if (!e) {
        e = AttachVirtualDisk(vd, NULL, ATTACH_VIRTUAL_DISK_FLAG_PERMANENT_LIFETIME, 0, NULL, NULL);
        CloseHandle(vd);
    }
    if (e) { win_err(e, err, errcap); if (added) osi_vhd_strip(img); goto out; }
    /* Windows gives the volumes their letters a moment later */
    for (int i = 0; i < 40; i++) {
        osi_mpart_t mp[16]; int att = 0;
        int np = osi_disk_state(img, mp, 16, &att), lettered = 0;
        for (int k = 0; k < np; k++) if (mp[k].mnt[0]) lettered = 1;
        if (lettered) break;
        if (i == 39) snprintf(err, errcap, np ? "attached, but Windows gave its volumes no drive letter"
                                              : "attached, but Windows finds no volume it can read on it");
        Sleep(200);
    }
    rc = 0;
out:
    free(w);
    return rc;
}

int osi_disk_unmount(const char *img, char *err, size_t errcap)
{
    err[0] = 0;
    if (phys_num(img) >= 0) { snprintf(err, errcap, "a disk of this computer: Windows manages it"); return -1; }
    wchar_t *w = wpath(img);
    if (!w) { snprintf(err, errcap, "out of memory"); return -1; }
    int rc = -1;
    if (vhd_disknum(w) < 0) { osi_vhd_strip(img); rc = 0; goto out; }   /* not attached (a footer left: cut) */
    HANDLE vd;
    DWORD e = vhd_open(w, VIRTUAL_DISK_ACCESS_DETACH | VIRTUAL_DISK_ACCESS_GET_INFO, &vd);
    if (!e) { e = DetachVirtualDisk(vd, DETACH_VIRTUAL_DISK_FLAG_NONE, 0); CloseHandle(vd); }
    if (e) {
        if (e == ERROR_BUSY || e == ERROR_SHARING_VIOLATION || e == ERROR_ACCESS_DENIED)
            snprintf(err, errcap, "files on it are in use - close them first");
        else if (e == ERROR_PRIVILEGE_NOT_HELD)            /* the Manager runs without administrator rights */
            snprintf(err, errcap, "unmount it in " OSI_NAME_DISKS " first");
        else win_err(e, err, errcap);
        goto out;
    }
    for (int i = 0; i < 25 && !osi_vhd_strip(img); i++) Sleep(200);   /* the file is free a moment after the detach */
    rc = 0;
out:
    free(w);
    return rc;
}

/* gpt:<partguid>:<path> · mbr:<sig8>/<idx>:<path> → that partition's drive letter + path */
static int ref_path_win(const char *ref, char *out, size_t cap, char *why, size_t wcap)
{
    const char *p = ref + 4, *colon = strchr(p, ':');
    if (!colon) { snprintf(why, wcap, "a reference this tool does not know"); return -1; }
    int gpt = !strncasecmp(ref, "gpt:", 4), pidx = 0;
    char want[48];
    if (gpt) snprintf(want, sizeof want, "%.*s", (int)(colon - p), p);
    else {
        const char *sl = memchr(p, '/', (size_t)(colon - p));
        if (!sl) { snprintf(why, wcap, "a reference this tool does not know"); return -1; }
        snprintf(want, sizeof want, "%.*s", (int)(sl - p), p);
        pidx = atoi(sl + 1);
    }
    for (char *c = want; *c; c++) *c = (char)tolower((unsigned char)*c);
    wchar_t vn[MAX_PATH];
    HANDLE fv = FindFirstVolumeW(vn, MAX_PATH);
    char mnt[OSI_PATH_CAP] = "";
    int seen = 0;
    if (fv != INVALID_HANDLE_VALUE) {
        do {
            size_t l = wcslen(vn);
            vn[l - 1] = 0;
            HANDLE h = CreateFileW(vn, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
            vn[l - 1] = L'\\';
            if (h == INVALID_HANDLE_VALUE) continue;
            PARTITION_INFORMATION_EX pi;
            DWORD got;
            int match = 0;
            if (DeviceIoControl(h, IOCTL_DISK_GET_PARTITION_INFO_EX, NULL, 0, &pi, sizeof pi, &got, NULL)) {
                if (gpt && pi.PartitionStyle == PARTITION_STYLE_GPT) {
                    GUID *g = &pi.Gpt.PartitionId;
                    char id[48];
                    snprintf(id, sizeof id, "%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x", g->Data1, g->Data2, g->Data3,
                             g->Data4[0], g->Data4[1], g->Data4[2], g->Data4[3], g->Data4[4], g->Data4[5], g->Data4[6], g->Data4[7]);
                    match = !strcmp(id, want);
                } else if (!gpt && !pidx) {                    /* no partition table: the volume's serial */
                    DWORD sn;
                    char id[16];
                    if (pi.StartingOffset.QuadPart == 0 && GetVolumeInformationW(vn, NULL, 0, &sn, NULL, NULL, NULL, 0)) {
                        snprintf(id, sizeof id, "%08lx", (unsigned long)sn);
                        match = !strcmp(id, want);
                    }
                } else if (!gpt && pi.PartitionStyle == PARTITION_STYLE_MBR && (int)pi.PartitionNumber == pidx) {
                    VOLUME_DISK_EXTENTS x;                     /* the disk's MBR signature */
                    if (DeviceIoControl(h, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, NULL, 0, &x, sizeof x, &got, NULL)) {
                        wchar_t dp[40];
                        _snwprintf(dp, 40, L"\\\\.\\PhysicalDrive%lu", x.Extents[0].DiskNumber);
                        HANDLE d = CreateFileW(dp, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
                        union { DRIVE_LAYOUT_INFORMATION_EX l; unsigned char b[sizeof(DRIVE_LAYOUT_INFORMATION_EX) + 128 * sizeof(PARTITION_INFORMATION_EX)]; } L;
                        if (d != INVALID_HANDLE_VALUE) {
                            if (DeviceIoControl(d, IOCTL_DISK_GET_DRIVE_LAYOUT_EX, NULL, 0, &L, sizeof L, &got, NULL) &&
                                L.l.PartitionStyle == PARTITION_STYLE_MBR) {
                                char id[16];
                                snprintf(id, sizeof id, "%08lx", (unsigned long)L.l.Mbr.Signature);
                                match = !strcmp(id, want);
                            }
                            CloseHandle(d);
                        }
                    }
                }
            }
            CloseHandle(h);
            if (!match) continue;
            seen = 1;
            wchar_t paths[1024];
            DWORD pl = 0;
            if (GetVolumePathNamesForVolumeNameW(vn, paths, 1024, &pl) && paths[0]) u8(paths, mnt, sizeof mnt);
            break;
        } while (FindNextVolumeW(fv, vn, MAX_PATH));
        FindVolumeClose(fv);
    }
    if (!seen) { snprintf(why, wcap, "its volume is not connected"); return -1; }
    if (!mnt[0]) { snprintf(why, wcap, "its volume has no drive letter"); return -1; }
    const char *rel = colon + 1;
    while (*rel == '/' || *rel == '\\') rel++;
    snprintf(out, cap, "%s%s", mnt, rel);                  /* «E:\» + «disks/x.img» */
    for (char *c = out; *c; c++) if (*c == '/') *c = '\\';
    if (!osi_plat_exists(out)) { snprintf(why, wcap, "not found on its volume"); out[0] = 0; return -1; }
    return 0;
}

/* ---- §win-box — the box runner on Windows (DESIGN-WINDOWS-PORT 3 단계) ----------------------------------------
 * box-check: an image OS Adapter Disks has attached is detached first (every attached image is the mounter's) ·
 * phys = the passthrough disks («\\.\PhysicalDriveN»).  Their volumes are NOT refused here — Windows mounts a USB
 * stick's volumes by itself, and there is no «unmount» short of ejecting the device: the elevated open-disk locks and
 * dismounts them instead (2026-11-26 user), and refuses when files are open there or the disk holds Windows. */
int osi_box_check(const char *install, const char *machine, char *msg, size_t cap, char (*phys)[48], int *nphys)
{
    static osi_mdisk_t d[8];
    int nd = osi_machine_disks(install, machine, d, 8);
    msg[0] = 0;
    *nphys = 0;
    for (int i = 0; i < nd; i++) {
        if (!d[i].path[0]) continue;                       /* not reachable: the machine says so at start */
        if (d[i].passthrough) { if (*nphys < 8) snprintf(phys[(*nphys)++], 48, "%s", d[i].path); continue; }
        osi_mpart_t mp[16]; int att = 0;
        osi_disk_state(d[i].path, mp, 16, &att);
        if (!att) continue;
        char e[512];
        if (osi_disk_unmount(d[i].path, e, sizeof e) != 0) {
            snprintf(msg, cap, "%s (%s) is attached to this computer and cannot be detached now: %s", d[i].slot, d[i].name, e);
            return 1;
        }
    }
    return 0;
}

/* the disk numbers Windows itself is on (the volume of the Windows folder) */
static int system_disk(int num)
{
    wchar_t win[MAX_PATH], mp[MAX_PATH], vn[MAX_PATH];
    if (!GetSystemWindowsDirectoryW(win, MAX_PATH) || !GetVolumePathNameW(win, mp, MAX_PATH) ||
        !GetVolumeNameForVolumeMountPointW(mp, vn, MAX_PATH)) return 1;      /* unknown: as if it were */
    size_t l = wcslen(vn);
    if (l && vn[l - 1] == L'\\') vn[l - 1] = 0;
    HANDLE h = CreateFileW(vn, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return 1;
    union { VOLUME_DISK_EXTENTS v; unsigned char b[sizeof(VOLUME_DISK_EXTENTS) + 8 * sizeof(DISK_EXTENT)]; } x;
    DWORD got;
    int on = 1;
    if (DeviceIoControl(h, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, NULL, 0, &x, sizeof x, &got, NULL)) {
        on = 0;
        for (DWORD i = 0; i < x.v.NumberOfDiskExtents; i++) if ((int)x.v.Extents[i].DiskNumber == num) on = 1;
    }
    CloseHandle(h);
    return on;
}

int osi_open_disk_give(const char *dev, const char *pipe, unsigned long pid, char *err, size_t errcap)
{
    HANDLE vol[16], disk = INVALID_HANDLE_VALUE, proc = NULL;
    int nv = 0, num = phys_num(dev), rc = -1;
    char ans[600] = "";
    err[0] = 0;
    if (num < 0) { snprintf(err, errcap, "%s is not a disk", dev); goto reply; }
    if (system_disk(num)) { snprintf(err, errcap, "Disk %d holds Windows itself", num); goto reply; }
    osi_mpart_t mp[16];
    int np = vols_on_disk(num, mp, 16);
    for (int i = 0; i < np && nv < 16; i++) {              /* lock + dismount: the guest owns the whole disk */
        wchar_t vp[MAX_PATH];
        _snwprintf(vp, MAX_PATH, L"\\\\.\\%hs", mp[i].dev);
        HANDLE h = CreateFileW(vp, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        DWORD got;
        if (h == INVALID_HANDLE_VALUE) { win_err(GetLastError(), err, errcap); goto reply; }
        vol[nv++] = h;
        if (!DeviceIoControl(h, FSCTL_LOCK_VOLUME, NULL, 0, NULL, 0, &got, NULL)) {
            snprintf(err, errcap, "files are open on %s - close them first", mp[i].mnt[0] ? mp[i].mnt : "one of its volumes");
            goto reply;
        }
        DeviceIoControl(h, FSCTL_DISMOUNT_VOLUME, NULL, 0, NULL, 0, &got, NULL);
    }
    wchar_t dp[40];
    _snwprintf(dp, 40, L"\\\\.\\PhysicalDrive%d", num);
    disk = CreateFileW(dp, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (disk == INVALID_HANDLE_VALUE) { win_err(GetLastError(), err, errcap); goto reply; }
    proc = OpenProcess(PROCESS_DUP_HANDLE, FALSE, (DWORD)pid);
    if (!proc) { snprintf(err, errcap, "the runner is gone"); goto reply; }
    HANDLE t;
    if (!DuplicateHandle(GetCurrentProcess(), disk, proc, &t, 0, TRUE, DUPLICATE_SAME_ACCESS)) { win_err(GetLastError(), err, errcap); goto reply; }
    snprintf(ans, sizeof ans, "ok h=%llx", (unsigned long long)(uintptr_t)t);
    for (int i = 0; i < nv; i++)
        if (DuplicateHandle(GetCurrentProcess(), vol[i], proc, &t, 0, TRUE, DUPLICATE_SAME_ACCESS)) {
            size_t o = strlen(ans);
            snprintf(ans + o, sizeof ans - o, " v=%llx", (unsigned long long)(uintptr_t)t);
        }
    rc = 0;
reply:
    if (rc) snprintf(ans, sizeof ans, "err %s", err);
    HANDLE p = CreateFileA(pipe, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (p != INVALID_HANDLE_VALUE) {
        DWORD put;
        WriteFile(p, ans, (DWORD)strlen(ans) + 1, &put, NULL);
        CloseHandle(p);
    } else if (!rc) { rc = -1; snprintf(err, errcap, "cannot reach the runner"); }
    for (int i = 0; i < nv; i++) CloseHandle(vol[i]);      /* the runner's copies keep the locks */
    if (disk != INVALID_HANDLE_VALUE) CloseHandle(disk);
    if (proc) CloseHandle(proc);
    return rc;
}
#endif
