/* osi_update.c — OS Adapter's self-update, the appliance side (docs/platform/DESIGN-SELF-UPDATE.md §구현 순서 3).
 *
 * A release (tools/make-release.sh) is three files next to each other:
 *   osa-manifest.txt   «osa-update 1» · «version V» · «bundle NAME SIZE SHA512»
 *   osa-manifest.sig   Ed25519 signature of the manifest (the update key — keys/update-ed25519.pub is built in)
 *   NAME               the install folder's new boot/ as a tar
 * check   fetch manifest + signature, verify, compare with boot/VERSION → manager/UPDATE.INI
 * fetch   (the user said yes) fetch AGAIN + verify (UPDATE.INI is only a note), the bundle → its size and
 *         SHA-512 → boot.new/ (+ the folder's own boot/grub/, which the bundle does not carry)
 * swap    (at power-off / reboot) boot → boot.old, boot.new → boot
 * GitHub is not what we trust: the signature is.  So the transport needs no certificate check (busybox
 * wget's TLS does none) — a tampered or replayed file fails the signature, the hash or «newer than mine».
 * The appliance (check at start · swap at power-off) · the remote Manager on Linux and Windows (fetch, when the user
 * says yes — §win-selfupdate: Windows' own curl.exe and tar.exe, in every Windows 10 since 1803). */
#define _GNU_SOURCE
#include "install/osi.h"
#include "third_party/tweetnacl/tweetnacl.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifdef _WIN32
#include <windows.h>
#include <direct.h>
#include <io.h>
/* the volumes an install folder lives on from Windows (NTFS · exFAT · FAT) hold no symbolic links */
#define lstat stat
#ifndef S_ISLNK
#define S_ISLNK(m) 0
#endif
static ssize_t readlink(const char *p, char *t, size_t n) { (void)p; (void)t; (void)n; errno = ENOSYS; return -1; }
static int symlink(const char *t, const char *p) { (void)t; (void)p; errno = ENOSYS; return -1; }
static wchar_t *upd_w(const char *s)
{
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    wchar_t *w = malloc(sizeof *w * (size_t)(n > 0 ? n : 1));
    if (w) { w[0] = 0; if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n); }
    return w;
}
static int link(const char *from, const char *to)            /* a hard link where the volume has them (NTFS) */
{
    wchar_t *f = upd_w(from), *t = upd_w(to);
    int ok = f && t && CreateHardLinkW(t, f, NULL);
    free(f); free(t);
    return ok ? 0 : -1;
}
#define mkdir(p, m) _mkdir(p)
#define sync() ((void)0)
#else
#include <sys/wait.h>
#endif

#ifndef OSA_UPDATE_PUBKEY
#error "OSA_UPDATE_PUBKEY (hex, keys/update-ed25519.pub) is set by vmm.mk"
#endif

/* TweetNaCl wants it for key generation, which never happens here. */
void randombytes(unsigned char *p, unsigned long long n) { (void)p; (void)n; abort(); }

static int hexval(int c) { return c >= '0' && c <= '9' ? c - '0' : (c | 32) >= 'a' && (c | 32) <= 'f' ? (c | 32) - 'a' + 10 : -1; }
static int unhex(const char *h, unsigned char *out, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        int a = hexval(h[2 * i]), b = a < 0 ? -1 : hexval(h[2 * i + 1]);
        if (a < 0 || b < 0) return -1;
        out[i] = (unsigned char)(a << 4 | b);
    }
    return 0;
}

int osi_update_sig_ok(const char *msg, size_t n, const unsigned char sig[64])
{
    unsigned char pk[32];
    if (unhex(OSA_UPDATE_PUBKEY, pk, 32) != 0) return 0;
    unsigned char *sm = malloc(n + 64), *m = malloc(n + 64);
    if (!sm || !m) { free(sm); free(m); return 0; }
    memcpy(sm, sig, 64);
    memcpy(sm + 64, msg, n);
    unsigned long long mlen = 0;
    int ok = crypto_sign_open(m, &mlen, sm, n + 64, pk) == 0 && mlen == n;
    free(sm); free(m);
    return ok;
}

/* streaming SHA-512 over TweetNaCl's block function (its crypto_hash wants the whole input in memory) */
static const unsigned char sha512_iv[64] = {
    0x6a,0x09,0xe6,0x67,0xf3,0xbc,0xc9,0x08, 0xbb,0x67,0xae,0x85,0x84,0xca,0xa7,0x3b,
    0x3c,0x6e,0xf3,0x72,0xfe,0x94,0xf8,0x2b, 0xa5,0x4f,0xf5,0x3a,0x5f,0x1d,0x36,0xf1,
    0x51,0x0e,0x52,0x7f,0xad,0xe6,0x82,0xd1, 0x9b,0x05,0x68,0x8c,0x2b,0x3e,0x6c,0x1f,
    0x1f,0x83,0xd9,0xab,0xfb,0x41,0xbd,0x6b, 0x5b,0xe0,0xcd,0x19,0x13,0x7e,0x21,0x79 };

int osi_sha512_file(const char *path, unsigned char out[64], unsigned long long *size)
{
#ifdef _WIN32
    int fd = open(path, O_RDONLY | O_BINARY);      /* text mode would turn CR LF into LF — and stop at ^Z */
#else
    int fd = open(path, O_RDONLY | O_CLOEXEC);
#endif
    if (fd < 0) return -1;
    unsigned char h[64], buf[1 << 16], x[256];
    memcpy(h, sha512_iv, 64);
    unsigned long long total = 0;
    size_t have = 0;
    for (;;) {
        ssize_t r = read(fd, buf + have, sizeof buf - have);
        if (r < 0) { close(fd); return -1; }
        total += (unsigned long long)r;
        have += (size_t)r;
        size_t whole = have & ~(size_t)127;
        if (whole) {
            crypto_hashblocks(h, buf, whole);
            memmove(buf, buf + whole, have - whole);
            have -= whole;
        }
        if (r == 0) break;
    }
    close(fd);
    memset(x, 0, sizeof x);                       /* the padding, as crypto_hash does it */
    memcpy(x, buf, have);
    x[have] = 128;
    size_t n = have < 112 ? 128 : 256;
    x[n - 9] = (unsigned char)(total >> 61);
    for (int i = 0; i < 8; i++) x[n - 1 - i] = (unsigned char)((total << 3) >> (8 * i));
    crypto_hashblocks(h, x, n);
    memcpy(out, h, 64);
    if (size) *size = total;
    return 0;
}

/* ---- pieces (DESIGN-SELF-UPDATE.md §나눠 받기) ------------------------------------------- */

typedef struct { char **v; size_t n, cap; } strs_t;
static int strs_add(strs_t *s, const char *x)
{
    if (s->n == s->cap) {
        size_t c = s->cap ? s->cap * 2 : 256;
        char **nv = realloc(s->v, c * sizeof *nv);
        if (!nv) return -1;
        s->v = nv; s->cap = c;
    }
    if (!(s->v[s->n] = strdup(x))) return -1;
    s->n++;
    return 0;
}
static void strs_free(strs_t *s) { for (size_t i = 0; i < s->n; i++) free(s->v[i]); free(s->v); memset(s, 0, sizeof *s); }
static int cmp_str(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

/* every path under `rel` (relative to root) that is not a directory: files and symlinks */
static int walk(const char *root, const char *rel, strs_t *out)
{
    char p[OSI_PATH_CAP * 2];
    snprintf(p, sizeof p, "%s/%s", root, rel);
    struct stat st;
    if (lstat(p, &st) != 0) return -1;
    if (!S_ISDIR(st.st_mode)) return strs_add(out, rel);
    DIR *d = opendir(p);
    if (!d) return -1;
    struct dirent *e;
    int rc = 0;
    while (rc == 0 && (e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char r2[OSI_PATH_CAP];
        if ((size_t)snprintf(r2, sizeof r2, "%s/%s", rel, e->d_name) >= sizeof r2) { rc = -1; break; }
        rc = walk(root, r2, out);
    }
    closedir(d);
    return rc;
}

int osi_piece_hash(const char *dir, const char *const *members, int n, char hex[129], char *why, size_t wcap)
{
    strs_t paths = {0};
    char *text = NULL;
    size_t tl = 0, tcap = 0;
    int rc = -1;
    /* the text hashed: one line per member that is ABSENT («- M»), per file («F path size sha512»),
     * per symlink («L path target») — paths in byte order, so neither mtimes nor the order a tar
     * or a directory lists them in change it */
    for (int i = 0; i < n; i++) {
        char p[OSI_PATH_CAP * 2];
        struct stat st;
        if (!members[i][0] || strchr(members[i], '/') || members[i][0] == '.') { snprintf(why, wcap, "odd member «%s»", members[i]); goto out; }
        snprintf(p, sizeof p, "%s/%s", dir, members[i]);
        if (lstat(p, &st) != 0) {
            char l[OSI_PATH_CAP + 8];
            snprintf(l, sizeof l, "- %s", members[i]);
            if (strs_add(&paths, l) != 0) goto oom;
            continue;
        }
        if (walk(dir, members[i], &paths) != 0) { snprintf(why, wcap, "cannot read %s", p); goto out; }
    }
    qsort(paths.v, paths.n, sizeof *paths.v, cmp_str);
    for (size_t i = 0; i < paths.n; i++) {
        char line[OSI_PATH_CAP * 2 + 200], p[OSI_PATH_CAP * 2];
        const char *r = paths.v[i];
        if (r[0] == '-' && r[1] == ' ') snprintf(line, sizeof line, "%s\n", r);
        else {
            snprintf(p, sizeof p, "%s/%s", dir, r);
            struct stat st;
            if (lstat(p, &st) != 0) { snprintf(why, wcap, "cannot read %s", p); goto out; }
            if (S_ISLNK(st.st_mode)) {
                char t[OSI_PATH_CAP];
                ssize_t k = readlink(p, t, sizeof t - 1);
                if (k < 0) { snprintf(why, wcap, "cannot read link %s", p); goto out; }
                t[k] = 0;
                snprintf(line, sizeof line, "L %s %s\n", r, t);
            } else if (S_ISREG(st.st_mode)) {
                unsigned char h[64];
                unsigned long long sz;
                if (osi_sha512_file(p, h, &sz) != 0) { snprintf(why, wcap, "cannot read %s", p); goto out; }
                int k = snprintf(line, sizeof line, "F %s %llu ", r, sz);
                for (int j = 0; j < 64; j++) k += snprintf(line + k, sizeof line - (size_t)k, "%02x", h[j]);
                snprintf(line + k, sizeof line - (size_t)k, "\n");
            } else { snprintf(why, wcap, "%s is not a file", p); goto out; }
        }
        size_t ll = strlen(line);
        if (tl + ll > tcap) {
            size_t c = (tcap ? tcap * 2 : 1 << 16) + ll;
            char *nt = realloc(text, c);
            if (!nt) goto oom;
            text = nt; tcap = c;
        }
        memcpy(text + tl, line, ll);
        tl += ll;
    }
    {
        unsigned char h[64];
        crypto_hash(h, (const unsigned char *)(text ? text : ""), tl);
        for (int j = 0; j < 64; j++) snprintf(hex + 2 * j, 3, "%02x", h[j]);
    }
    rc = 0;
    goto out;
oom:
    snprintf(why, wcap, "out of memory");
out:
    strs_free(&paths);
    free(text);
    return rc;
}

/* ---- manifest ------------------------------------------------------------------- */

typedef struct {
    char version[64], bundle[128], sha512[129];
    unsigned long long size;
} manifest_t;

static int manifest_parse(const char *t, manifest_t *m, char *why, size_t wcap)
{
    memset(m, 0, sizeof *m);
    if (strncmp(t, "osa-update 1\n", 13)) { snprintf(why, wcap, "not an OS Adapter update manifest (format 1)"); return -1; }
    for (const char *l = t; *l; ) {
        const char *e = strchr(l, '\n');
        size_t n = e ? (size_t)(e - l) : strlen(l);
        char line[400];
        snprintf(line, sizeof line, "%.*s", (int)(n < sizeof line ? n : sizeof line - 1), l);
        if (!strncmp(line, "version ", 8)) snprintf(m->version, sizeof m->version, "%.63s", line + 8);
        else if (!strncmp(line, "bundle ", 7) &&
                 sscanf(line + 7, "%127s %llu %128s", m->bundle, &m->size, m->sha512) != 3) m->bundle[0] = 0;
        l = e ? e + 1 : l + n;
    }
    if (!m->version[0] || !m->bundle[0] || strlen(m->sha512) != 128) { snprintf(why, wcap, "incomplete manifest"); return -1; }
    if (strchr(m->bundle, '/') || m->bundle[0] == '.') { snprintf(why, wcap, "odd bundle name"); return -1; }
    return 0;
}

/* ---- fetching ------------------------------------------------------------------- */

#ifdef _WIN32
/* argv[0] = a program in System32 (never one found on PATH or in the current folder); 127 = it is not there */
static int run_argv(char *const argv[])
{
    wchar_t sys[MAX_PATH], exe[MAX_PATH + 32];
    UINT sl = GetSystemDirectoryW(sys, MAX_PATH);
    if (!sl || sl >= MAX_PATH) return -1;
    wchar_t *a0 = upd_w(argv[0]);
    if (!a0) return -1;
    _snwprintf(exe, MAX_PATH + 32, L"%ls\\%ls", sys, a0);
    exe[MAX_PATH + 31] = 0;
    free(a0);
    if (GetFileAttributesW(exe) == INVALID_FILE_ATTRIBUTES) return 127;
    /* the command line: each argument in quotes (none of ours holds a quote — paths and URLs) */
    size_t cap = 64;
    for (int i = 0; argv[i]; i++) cap += strlen(argv[i]) + 3;
    char *cl = malloc(cap);
    if (!cl) return -1;
    size_t k = 0;
    for (int i = 0; argv[i]; i++) k += (size_t)snprintf(cl + k, cap - k, "%s\"%s\"", i ? " " : "", argv[i]);
    wchar_t *wcl = upd_w(cl);
    free(cl);
    if (!wcl) return -1;
    STARTUPINFOW si = { 0 };
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;            /* its messages go where ours go (the fetch log) */
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION pi;
    BOOL ok = CreateProcessW(exe, wcl, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi);
    free(wcl);
    if (!ok) return -1;
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    return (int)code;
}

/* url → file: Windows' curl.exe — -f: an HTTP error is a failure, not a saved error page · -L: GitHub's redirect */
static int fetch(const char *base, const char *name, const char *out)
{
    char url[1024];
    snprintf(url, sizeof url, "%s%s%s", base, base[0] && base[strlen(base) - 1] == '/' ? "" : "/", name);
    char *a[] = { "curl.exe", "-f", "-s", "-S", "-L", "-o", (char *)out, url, NULL };
    return run_argv(a);
}
#else
static int run_argv(char *const argv[])
{
    pid_t p = fork();
    if (p < 0) return -1;
    if (p == 0) { execvp(argv[0], argv); _exit(127); }
    int st;
    if (waitpid(p, &st, 0) < 0) return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* url → file: «wget» (busybox applet in the appliance, GNU wget on a dev box); busybox follows GitHub's redirect */
static int fetch(const char *base, const char *name, const char *out)
{
    char url[1024];
    snprintf(url, sizeof url, "%s%s%s", base, base[0] && base[strlen(base) - 1] == '/' ? "" : "/", name);
    char *a[] = { "wget", "-q", "-O", (char *)out, url, NULL };
    int r = run_argv(a);
    if (r == 127) { char *b[] = { "busybox", "wget", "-q", "-O", (char *)out, url, NULL }; r = run_argv(b); }
    return r;
}
#endif

static int read_small(const char *p, char *buf, size_t cap, size_t *n)
{
    if (osi_plat_read(p, buf, cap - 1, n) != 0) return -1;
    buf[*n] = 0;
    return 0;
}

/* manifest + signature into dir/.update (fetched again for every step that acts on it) */
static int get_manifest(const char *install, const char *base, manifest_t *m, char *why, size_t wcap)
{
    char d[OSI_PATH_CAP + 16], mp[OSI_PATH_CAP + 48], sp[OSI_PATH_CAP + 48], txt[4096];
    unsigned char sig[128];   /* osi_plat_read: a file of exactly cap-1 bytes reads as «too big» — room, then n == 64 */
    size_t n = 0, sn = 0;
    snprintf(d, sizeof d, "%s/.update", install);
    if (osi_plat_mkdirs(d) != 0) { snprintf(why, wcap, "cannot create %s", d); return -1; }
    snprintf(mp, sizeof mp, "%s/osa-manifest.txt", d);
    snprintf(sp, sizeof sp, "%s/osa-manifest.sig", d);
    unlink(mp); unlink(sp);
    if (fetch(base, "osa-manifest.txt", mp) != 0 || fetch(base, "osa-manifest.sig", sp) != 0) {
        fprintf(stderr, "osa-install: (release site: %s)\n", base);     /* the log keeps where; the UI says what */
        snprintf(why, wcap, "cannot reach the release site"); return -1;
    }
    if (read_small(mp, txt, sizeof txt, &n) != 0 || osi_plat_read(sp, (char *)sig, sizeof sig, &sn) != 0 || sn != 64) {
        snprintf(why, wcap, "unreadable manifest / signature"); return -1;
    }
    if (!osi_update_sig_ok(txt, n, sig)) { snprintf(why, wcap, "the manifest's signature is NOT OS Adapter's — ignored"); return -1; }
    return manifest_parse(txt, m, why, wcap);
}

/* ---- format 2: pieces (DESIGN §나눠 받기) ---------------------------------------------- */

#define PIECE_MAX 16
#define MEMB_MAX  16
typedef struct {
    char name[24], hash[129], sha512[129];
    unsigned long long size;
    char mem[MEMB_MAX][64];
    int nmem;
} piece_t;
typedef struct { char version[64]; piece_t p[PIECE_MAX]; int n; } manifest2_t;

static int manifest2_parse(const char *t, manifest2_t *m, char *why, size_t wcap)
{
    memset(m, 0, sizeof *m);
    if (strncmp(t, "osa-update 2\n", 13)) { snprintf(why, wcap, "not an OS Adapter update manifest (format 2)"); return -1; }
    for (const char *l = t; *l; ) {
        const char *e = strchr(l, '\n');
        size_t n = e ? (size_t)(e - l) : strlen(l);
        char line[2048];
        snprintf(line, sizeof line, "%.*s", (int)(n < sizeof line ? n : sizeof line - 1), l);
        if (!strncmp(line, "version ", 8)) snprintf(m->version, sizeof m->version, "%.63s", line + 8);
        else if (!strncmp(line, "piece ", 6)) {
            if (m->n == PIECE_MAX) { snprintf(why, wcap, "too many pieces"); return -1; }
            piece_t *p = &m->p[m->n];
            int off = 0;
            if (sscanf(line + 6, "%23s %128s %llu %128s %n", p->name, p->hash, &p->size, p->sha512, &off) != 4 ||
                strlen(p->hash) != 128 || strlen(p->sha512) != 128) { snprintf(why, wcap, "bad piece line"); return -1; }
            for (char *tok = strtok(line + 6 + off, " "); tok; tok = strtok(NULL, " ")) {
                if (p->nmem == MEMB_MAX || strlen(tok) >= sizeof p->mem[0] || strchr(tok, '/') || tok[0] == '.')
                    { snprintf(why, wcap, "bad piece member"); return -1; }
                snprintf(p->mem[p->nmem++], sizeof p->mem[0], "%s", tok);
            }
            if (!p->nmem || strchr(p->name, '/') || p->name[0] == '.') { snprintf(why, wcap, "bad piece line"); return -1; }
            m->n++;
        }
        l = e ? e + 1 : l + n;
    }
    if (!m->version[0] || !m->n) { snprintf(why, wcap, "incomplete manifest"); return -1; }
    return 0;
}

/* 0 = ok · 1 = the site has no format-2 manifest (an older release: use format 1) · -1 = why */
static int get_manifest2(const char *install, const char *base, manifest2_t *m, char *why, size_t wcap)
{
    char d[OSI_PATH_CAP + 16], mp[OSI_PATH_CAP + 48], sp[OSI_PATH_CAP + 48];
    static char txt[16384];
    unsigned char sig[128];
    size_t n = 0, sn = 0;
    snprintf(d, sizeof d, "%s/.update", install);
    if (osi_plat_mkdirs(d) != 0) { snprintf(why, wcap, "cannot create %s", d); return -1; }
    snprintf(mp, sizeof mp, "%s/osa-manifest-2.txt", d);
    snprintf(sp, sizeof sp, "%s/osa-manifest-2.sig", d);
    unlink(mp); unlink(sp);
    if (fetch(base, "osa-manifest-2.txt", mp) != 0) { unlink(mp); return 1; }
    if (fetch(base, "osa-manifest-2.sig", sp) != 0) { snprintf(why, wcap, "cannot reach the release site"); return -1; }
    if (read_small(mp, txt, sizeof txt, &n) != 0 || osi_plat_read(sp, (char *)sig, sizeof sig, &sn) != 0 || sn != 64) {
        snprintf(why, wcap, "unreadable manifest / signature"); return -1;
    }
    if (!osi_update_sig_ok(txt, n, sig)) { snprintf(why, wcap, "the manifest's signature is NOT OS Adapter's — ignored"); return -1; }
    return manifest2_parse(txt, m, why, wcap);
}

/* what `bootdir` holds of piece p: its PIECES line · else (a folder from before PIECES) computed */
static void local_hash(const char *bootdir, const piece_t *p, char out[129])
{
    char f[OSI_PATH_CAP + 16], t[4096], why[200];
    size_t n = 0;
    out[0] = 0;
    snprintf(f, sizeof f, "%s/PIECES", bootdir);
    if (read_small(f, t, sizeof t, &n) == 0) {
        size_t nl = strlen(p->name);
        for (const char *l = t; *l; ) {
            if (!strncmp(l, p->name, nl) && l[nl] == ' ') { sscanf(l + nl + 1, "%128s", out); return; }
            const char *e = strchr(l, '\n');
            if (!e) break;
            l = e + 1;
        }
    }
    const char *mem[MEMB_MAX];
    for (int i = 0; i < p->nmem; i++) mem[i] = p->mem[i];
    if (osi_piece_hash(bootdir, mem, p->nmem, out, why, sizeof why) != 0) out[0] = 0;
}

/* src → dst as hard links where the volume has them (ext4 · btrfs · NTFS), copies where not (FAT · exFAT):
 * nothing in boot/ is ever written in place — an update only puts new files beside — so sharing is safe */
static int link_tree(const char *src, const char *dst)
{
    struct stat st;
    if (lstat(src, &st) != 0) return -1;
    if (S_ISLNK(st.st_mode)) {
        char t[OSI_PATH_CAP];
        ssize_t k = readlink(src, t, sizeof t - 1);
        if (k < 0) return -1;
        t[k] = 0;
        return symlink(t, dst);
    }
    if (!S_ISDIR(st.st_mode)) {
        if (link(src, dst) == 0) return 0;
        return osi_plat_copy_tree(src, dst, NULL, 0);
    }
    if (mkdir(dst, 0755) != 0 && errno != EEXIST) return -1;
    DIR *d = opendir(src);
    if (!d) return -1;
    struct dirent *e;
    int rc = 0;
    while (rc == 0 && (e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char s2[OSI_PATH_CAP * 2], d2[OSI_PATH_CAP * 2];
        snprintf(s2, sizeof s2, "%s/%s", src, e->d_name);
        snprintf(d2, sizeof d2, "%s/%s", dst, e->d_name);
        rc = link_tree(s2, d2);
    }
    closedir(d);
    return rc;
}

static int piece_ok(const char *dir, const piece_t *p)
{
    const char *mem[MEMB_MAX];
    char h[129], why[200];
    for (int i = 0; i < p->nmem; i++) mem[i] = p->mem[i];
    return osi_piece_hash(dir, mem, p->nmem, h, why, sizeof why) == 0 && !strcmp(h, p->hash);
}
static void piece_rm(const char *dir, const piece_t *p)
{
    char q[OSI_PATH_CAP + 80];
    for (int i = 0; i < p->nmem; i++) { snprintf(q, sizeof q, "%s/%s", dir, p->mem[i]); osi_plat_rm_tree(q); }
}
static void tar_name(const piece_t *p, const char *ver, char *out, size_t cap) { snprintf(out, cap, "osa-%s-%s.tar", p->name, ver); }

/* .update/osa-*.tar from an earlier attempt (the UI sums what is there as the progress) */
static void clear_tars(const char *d)
{
    DIR *dd = opendir(d);
    if (!dd) return;
    struct dirent *e;
    char q[OSI_PATH_CAP + 300];
    while ((e = readdir(dd))) {
        size_t l = strlen(e->d_name);
        if (!strncmp(e->d_name, "osa-", 4) && l > 4 && !strcmp(e->d_name + l - 4, ".tar")) {
            snprintf(q, sizeof q, "%s/%s", d, e->d_name); unlink(q);
        }
    }
    closedir(dd);
}

static int untar(const char *tarp, const char *into)
{
#ifdef _WIN32
    char *tx[] = { "tar.exe", "-x", "-f", (char *)tarp, "-C", (char *)into, NULL };   /* Windows' bsdtar */
    return run_argv(tx);
#else
    char *tx[] = { "tar", "-x", "-f", (char *)tarp, "-C", (char *)into, NULL };
    int r = run_argv(tx);
    if (r == 127) { char *bx[] = { "busybox", "tar", "-x", "-f", (char *)tarp, "-C", (char *)into, NULL }; r = run_argv(bx); }
    return r;
#endif
}

static int fetch2(const char *install, const char *base, const manifest2_t *m, char *why, size_t wcap)
{
    char d[OSI_PATH_CAP + 16], bd[OSI_PATH_CAP + 16], nd[OSI_PATH_CAP + 16], q[OSI_PATH_CAP * 2 + 64];
    int need[PIECE_MAX] = {0};
    snprintf(d, sizeof d, "%s/.update", install);
    snprintf(bd, sizeof bd, "%s/boot", install);
    snprintf(nd, sizeof nd, "%s/boot.new", install);
    clear_tars(d);
    osi_plat_rm_tree(nd);
    if (osi_plat_mkdirs(nd) != 0) { snprintf(why, wcap, "cannot create %s", nd); return -1; }
    /* the pieces this folder has: from boot/ — and checked, so a damaged local file is fetched instead */
    for (int i = 0; i < m->n; i++) {
        const piece_t *p = &m->p[i];
        char h[129];
        local_hash(bd, p, h);
        need[i] = strcmp(h, p->hash) != 0;
        if (need[i]) continue;
        int ok = 1;
        for (int j = 0; j < p->nmem && ok; j++) {
            char s2[OSI_PATH_CAP + 80], d2[OSI_PATH_CAP + 80];
            snprintf(s2, sizeof s2, "%s/%s", bd, p->mem[j]);
            snprintf(d2, sizeof d2, "%s/%s", nd, p->mem[j]);
            struct stat st;
            if (lstat(s2, &st) != 0) continue;              /* an absent member is part of the hash */
            ok = link_tree(s2, d2) == 0;
        }
        if (!ok || !piece_ok(nd, p)) {
            fprintf(stderr, "osa-install: piece %s: this folder's copy does not match — fetching it\n", p->name);
            piece_rm(nd, p);
            need[i] = 1;
        }
    }
    /* the rest from the release: size + SHA-512 against the signed manifest, then its content */
    for (int i = 0; i < m->n; i++) {
        if (!need[i]) continue;
        const piece_t *p = &m->p[i];
        char tn[160], tarp[OSI_PATH_CAP + 200];
        tar_name(p, m->version, tn, sizeof tn);
        snprintf(tarp, sizeof tarp, "%s/%s", d, tn);
        fprintf(stderr, "osa-install: fetching %s (%llu bytes)\n", tn, p->size);
        if (fetch(base, tn, tarp) != 0) { snprintf(why, wcap, "cannot download %s", tn); goto fail; }
        unsigned char h[64], want[64];
        unsigned long long sz = 0;
        if (osi_sha512_file(tarp, h, &sz) != 0 || unhex(p->sha512, want, 64) != 0 || sz != p->size || memcmp(h, want, 64)) {
            snprintf(why, wcap, "%s does not match the signed manifest (size or SHA-512)", tn); goto fail;
        }
        if (untar(tarp, nd) != 0 || !piece_ok(nd, p)) { snprintf(why, wcap, "%s did not unpack as signed", tn); goto fail; }
    }
    clear_tars(d);
    char nv[64];
    osi_boot_version(nd, nv, sizeof nv);
    if (strcmp(nv, m->version)) { snprintf(why, wcap, "the release did not unpack as %s", m->version); goto fail; }
    /* boot.new/PIECES = the manifest's: what it now holds (checked above, piece by piece) */
    {
        char t[PIECE_MAX * 160];
        size_t k = 0;
        for (int i = 0; i < m->n; i++) k += (size_t)snprintf(t + k, sizeof t - k, "%s %s\n", m->p[i].name, m->p[i].hash);
        snprintf(q, sizeof q, "%s/PIECES", nd);
        if (osi_plat_write_atomic(q, t, k) != 0) { snprintf(why, wcap, "cannot write %s", q); goto fail; }
    }
    return 0;
fail:
    clear_tars(d);
    osi_plat_rm_tree(nd);
    return -1;
}

static void installed_version(const char *install, char *v, size_t cap)
{
    char b[OSI_PATH_CAP + 8];
    snprintf(b, sizeof b, "%s/boot", install);
    osi_boot_version(b, v, cap);
}

/* ---- the three steps ------------------------------------------------------------ */

static void write_ini(const char *install, const char *cur, const char *avail, unsigned long long size,
                      unsigned long long total, const char *base)
{
    char p[OSI_PATH_CAP + 32], txt[640], when[32];
    time_t t = time(NULL);
    strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S", gmtime(&t));
    int n = snprintf(txt, sizeof txt,
        "; OS Adapter self-update — what the last check found (a note only: the update itself is\n"
        "; fetched and verified again).  docs/platform/DESIGN-SELF-UPDATE.md\n"
        "; size = what this folder would download (the pieces it lacks) · total = the whole release\n"
        "[update]\ninstalled = %s\navailable = %s\nsize = %llu\ntotal = %llu\nchecked = %s UTC\nfrom = %s\n",
        cur, avail, size, total, when, base);
    snprintf(p, sizeof p, "%s/manager", install);
    osi_plat_mkdirs(p);
    snprintf(p, sizeof p, "%s/manager/UPDATE.INI", install);
    osi_plat_write_atomic(p, txt, (size_t)n);
}

int osi_update_check(const char *install, const char *base, char *avail, size_t acap, char *why, size_t wcap)
{
    char cur[64], bd[OSI_PATH_CAP + 16];
    avail[0] = 0;
    installed_version(install, cur, sizeof cur);
    snprintf(bd, sizeof bd, "%s/boot", install);
    static manifest2_t m2;
    int r = get_manifest2(install, base, &m2, why, wcap);
    if (r < 0) return -1;
    if (r == 0) {
        int newer = osi_version_cmp(m2.version, cur) > 0;      /* never the same or older (a replayed release) */
        unsigned long long size = 0, total = 0;
        for (int i = 0; i < m2.n; i++) {
            total += m2.p[i].size;
            if (!newer) continue;
            char h[129];
            local_hash(bd, &m2.p[i], h);
            if (strcmp(h, m2.p[i].hash)) size += m2.p[i].size;
        }
        if (newer) snprintf(avail, acap, "%s", m2.version);
        write_ini(install, cur, newer ? m2.version : "", newer ? size : 0, newer ? total : 0, base);
        return 0;
    }
    manifest_t m;                                              /* an older release: the whole bundle */
    if (get_manifest(install, base, &m, why, wcap) != 0) return -1;
    int newer = osi_version_cmp(m.version, cur) > 0;
    if (newer) snprintf(avail, acap, "%s", m.version);
    write_ini(install, cur, newer ? m.version : "", newer ? m.size : 0, newer ? m.size : 0, base);
    return 0;
}

int osi_update_fetch(const char *install, const char *base, char *ver, size_t vcap, char *why, size_t wcap)
{
    manifest_t m;
    char cur[64], d[OSI_PATH_CAP + 16], tarp[OSI_PATH_CAP + 160], nd[OSI_PATH_CAP + 16], q[OSI_PATH_CAP * 2 + 64];
    installed_version(install, cur, sizeof cur);
    snprintf(nd, sizeof nd, "%s/boot.new", install);
    static manifest2_t m2;
    int r2 = get_manifest2(install, base, &m2, why, wcap);
    if (r2 < 0) return -1;
    if (r2 == 0) {
        if (osi_version_cmp(m2.version, cur) <= 0) { snprintf(why, wcap, "%s is not newer than %s", m2.version, cur); return -1; }
        if (fetch2(install, base, &m2, why, wcap) != 0) return -1;
        snprintf(m.version, sizeof m.version, "%s", m2.version);
        goto staged;
    }
    if (get_manifest(install, base, &m, why, wcap) != 0) return -1;
    if (osi_version_cmp(m.version, cur) <= 0) { snprintf(why, wcap, "%s is not newer than %s", m.version, cur); return -1; }
    snprintf(d, sizeof d, "%s/.update", install);
    snprintf(tarp, sizeof tarp, "%s/%s", d, m.bundle);
    unlink(tarp);
    if (fetch(base, m.bundle, tarp) != 0) { snprintf(why, wcap, "cannot download %s", m.bundle); return -1; }
    unsigned char h[64], want[64];
    unsigned long long sz = 0;
    if (osi_sha512_file(tarp, h, &sz) != 0 || unhex(m.sha512, want, 64) != 0 || sz != m.size || memcmp(h, want, 64)) {
        unlink(tarp);
        snprintf(why, wcap, "the download does not match the signed manifest (size or SHA-512)"); return -1;
    }
    osi_plat_rm_tree(nd);
    if (osi_plat_mkdirs(nd) != 0) { snprintf(why, wcap, "cannot create %s", nd); return -1; }
    int r = untar(tarp, nd);
    unlink(tarp);
    char nv[64];
    osi_boot_version(nd, nv, sizeof nv);
    if (r != 0 || strcmp(nv, m.version)) { osi_plat_rm_tree(nd); snprintf(why, wcap, "the bundle did not unpack as %s", m.version); return -1; }
staged:
    /* the folder's own part of boot/ — GRUB's loader.cfg + machines.cfg — comes along */
    snprintf(q, sizeof q, "%s/boot/grub", install);
    char ng[OSI_PATH_CAP + 32];
    snprintf(ng, sizeof ng, "%s/grub", nd);
    if (osi_plat_is_dir(q) && osi_plat_copy_tree(q, ng, why, wcap) != 0) { osi_plat_rm_tree(nd); return -1; }
    snprintf(q, sizeof q, "%s/.staged", nd);
    if (osi_plat_write_atomic(q, m.version, strlen(m.version)) != 0) { osi_plat_rm_tree(nd); snprintf(why, wcap, "cannot mark boot.new"); return -1; }
    snprintf(ver, vcap, "%s", m.version);
    return 0;
}

int osi_update_swap(const char *install, char *ver, size_t vcap, char *why, size_t wcap)
{
    char nd[OSI_PATH_CAP + 16], bd[OSI_PATH_CAP + 16], od[OSI_PATH_CAP + 16], st[OSI_PATH_CAP + 32], v[64];
    size_t n = 0;
    ver[0] = 0;
    snprintf(nd, sizeof nd, "%s/boot.new", install);
    snprintf(bd, sizeof bd, "%s/boot", install);
    snprintf(od, sizeof od, "%s/boot.old", install);
    snprintf(st, sizeof st, "%s/.staged", nd);
    if (read_small(st, v, sizeof v, &n) != 0) return 0;      /* nothing staged (or half-done: left alone) */
    /* no boot/ = an earlier swap was cut between its two renames: boot.old/ is the version that runs */
    const int cut = !osi_plat_is_dir(bd) && osi_plat_is_dir(od);
    if (!cut) osi_plat_rm_tree(od);
    if (!cut && osi_plat_rename(bd, od) != 0) { snprintf(why, wcap, "cannot move boot/ aside: %s", strerror(errno)); return -1; }
    if (osi_plat_rename(nd, bd) != 0) {
        osi_plat_rename(od, bd);                               /* put the running version back */
        snprintf(why, wcap, "cannot put boot.new in place: %s", strerror(errno)); return -1;
    }
    snprintf(st, sizeof st, "%s/.staged", bd);
    unlink(st);
    osi_marker_touch(install);                                /* OSADAPTER.INI: the version now installed */
    osi_machines_cfg_prev_file(install);                      /* the GRUB «previous version» entry (boot.old) */
#ifndef _WIN32
    {   char m[300];                                           /* §own-grub: this version's GRUB · the previous version's entry */
        if (osi_place_sync(install, m, sizeof m) != 0) fprintf(stderr, "osa-install: %s\n", m);
    }
#endif
    sync();
    snprintf(ver, vcap, "%s", v);
    return 1;
}
