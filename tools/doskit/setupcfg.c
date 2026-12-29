/*
 * tools/doskit/setupcfg.c — SETUPCFG.COM: write the MS-DOS boot menu our
 * test scenarios use (CONFIG.SYS + AUTOEXEC.BAT), from the files the installed
 * MS-DOS itself provides.  (FreeDOS needs none: its installer already writes
 * FDCONFIG.SYS / FDAUTO.BAT with the menu the masters carry.)
 *
 *   SETUPCFG [/N] [/F] [/D:name] [drive:]
 *
 *     /N       dry run — print what would be written, write nothing
 *     /F       replace files changed since the last run (backed up first)
 *     /D:name  default menu entry: EMM / EMMW / EMMBIG / EMMBIGW / XMS / BARE /
 *              BENCH / WIN / KDOS
 *     drive:   target drive (default C:)
 *
 * Nothing foreign is copied in: every file a menu names must already be on the
 * drive, from the OS's own install.  A REQUIRED file that is missing refuses
 * the whole run (nothing written).  OPTIONAL components — Windows, Korean DOS
 * (BILING + TB35), a CD driver + MSCDEX, Sound Blaster 16 tools, a mouse
 * driver — are used only if their files are there; a missing optional
 * component just leaves its menu entry / lines out (listed at the end).
 *
 * Existing files are kept as <name>.OSA before being replaced (only the
 * first time — a .OSA already there is the original and stays).
 *
 * A rerun regenerates both files from scratch, so whatever was added to them
 * since — a driver installer's DEVICE= line, Windows Setup's edits, a hand
 * edit — would be lost.  So each run also leaves a copy of what it wrote as
 * <name>.SCF, and the next run compares: a file that still equals its .SCF is
 * ours and is replaced; one that differs (or has a .OSA but no .SCF — written
 * by a SETUPCFG before this check, so unverifiable) refuses the whole run,
 * listing the lines that differ.  /F replaces it anyway after keeping it as
 * the first free <name>.OS1 .. .OS9.  Carrying such lines into the new menu
 * is left to the user — which section a line belonged to, or whether Windows
 * Setup rewrote one of ours, is not something to guess.  The batch file
 * ends with «IF EXIST <drive>\SCENE.BAT CALL <drive>\SCENE.BAT» — the hook
 * our host-side scenario scripts use.
 *
 * Menu = the one the masters already carry (experiments/masters/installed):
 * MSDOS622-installed's EMM / EMMBIG / XMS / BARE (its FULL used the FreeDOS
 * JEMM386 and is not made), plus BENCH (HIMEM only, no TSR — tools/bench-app.sh
 * selects it), WIN and KDOS when Windows / Korean DOS are installed.
 *
 * EMM386 comes in two builds once Windows 3.1 is installed: MS-DOS 6.22's
 * C:\DOS\EMM386.EXE (120926 bytes, 1994) and Windows 3.1's
X
 * EMM/EMMBIG and Windows Setup's own CONFIG.SYS use the WINDOWS one.  So EMMW /
 * EMMBIGW are the same entries with the WINDOWS build, made only when it is
 * there.  HIMEM is always C:\DOS\HIMEM.SYS (every master uses it).  That is
 * 9 entries at most — MS-DOS 6.22's menu limit.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <io.h>
#include <ctype.h>

static char drv[3] = "C:";
static int  dry;
static int  force;
static const char *g_default;
static char missing[1024];
static char skipped[1024];
static int  n_missing;

static int has(const char *rel)
{
    char p[96];
    sprintf(p, "%s%s", drv, rel);
    return access(p, 0) == 0;
}
static void need(const char *rel)
{
    if (has(rel)) return;
    n_missing++;
    if (strlen(missing) + strlen(rel) + 8 < sizeof missing) { strcat(missing, "  "); strcat(missing, drv); strcat(missing, rel); strcat(missing, "\r\n"); }
}
static void skip(const char *what)
{
    if (strlen(skipped) + strlen(what) + 8 < sizeof skipped) { strcat(skipped, "  "); strcat(skipped, what); strcat(skipped, "\r\n"); }
}

/* ---- output buffer: one file at a time, CRLF, written only when all is well */
static char obuf[8192];
static unsigned olen;
static void L(const char *fmt, ...);
#include <stdarg.h>
static void L(const char *fmt, ...)
{
    va_list ap;
    char line[256];
    va_start(ap, fmt);
    vsprintf(line, fmt, ap);
    va_end(ap);
    if (olen + strlen(line) + 3 >= sizeof obuf) { printf("SETUPCFG: internal buffer full\r\n"); exit(3); }
    strcpy(obuf + olen, line); olen += strlen(line);
    obuf[olen++] = '\r'; obuf[olen++] = '\n'; obuf[olen] = 0;
}

struct outf { char name[16]; char *data; unsigned len; };
static struct outf files[2];
static int nfiles;
static void take(const char *name)
{
    struct outf *f = &files[nfiles++];
    strcpy(f->name, name);
    f->data = (char *)malloc(olen + 1);
    if (!f->data) { printf("SETUPCFG: out of memory\r\n"); exit(3); }
    memcpy(f->data, obuf, olen + 1);
    f->len = olen;
    olen = 0; obuf[0] = 0;
}
/* <path> with its extension replaced by ext ("OSA", "SCF", "OS1") */
static void with_ext(char *out, const char *p, const char *ext)
{
    char *dot;
    strcpy(out, p);
    dot = strrchr(out, '.');
    if (dot) strcpy(dot + 1, ext);
}

/* whole file into a malloc'd, NUL-terminated buffer; 0 if it cannot be read */
static char *slurp(const char *p, unsigned *len)
{
    FILE *fp = fopen(p, "rb");
    char *b;
    long n;
    if (!fp) return 0;
    fseek(fp, 0, SEEK_END); n = ftell(fp); fseek(fp, 0, SEEK_SET);
    if (n < 0 || n > 16384) { fclose(fp); return 0; }
    b = (char *)malloc((unsigned)n + 1);
    if (!b) { fclose(fp); return 0; }
    if (fread(b, 1, (unsigned)n, fp) != (unsigned)n) { fclose(fp); free(b); return 0; }
    fclose(fp);
    b[n] = 0; *len = (unsigned)n;
    return b;
}

/* does line [l, l+n) occur as a whole line of buf?  (CR/LF not part of it) */
static int has_line(const char *buf, const char *l, unsigned n)
{
    const char *q = buf;
    while (*q) {
        const char *e = q;
        unsigned m;
        while (*e && *e != '\r' && *e != '\n') e++;
        m = (unsigned)(e - q);
        if (m == n && !memcmp(q, l, n)) return 1;
        q = e;
        if (*q == '\r') q++;
        if (*q == '\n') q++;
    }
    return 0;
}
/* print each line of a that is not a line of b, prefixed by tag */
static int lines_not_in(const char *a, const char *b, char tag)
{
    const char *q = a;
    int k = 0;
    while (*q) {
        const char *e = q;
        while (*e && *e != '\r' && *e != '\n') e++;
        if (e > q && !has_line(b, q, (unsigned)(e - q))) {
            printf("    %c %.*s\r\n", tag, (int)(e - q), q);
            k++;
        }
        q = e;
        if (*q == '\r') q++;
        if (*q == '\n') q++;
    }
    return k;
}

/* What happens to an existing target file before it is replaced. */
enum { ST_NEW, ST_ORIGINAL, ST_OURS, ST_CHANGED, ST_UNKNOWN };

static int file_state(const char *p)
{
    char bak[64], scf[64];
    char *cur, *old;
    unsigned cl, ol;
    int st;
    if (access(p, 0) != 0) return ST_NEW;
    with_ext(scf, p, "SCF");
    if (access(scf, 0) != 0) {
        with_ext(bak, p, "OSA");
        return access(bak, 0) == 0 ? ST_UNKNOWN : ST_ORIGINAL;
    }
    cur = slurp(p, &cl);
    old = slurp(scf, &ol);
    if (!cur || !old) st = ST_CHANGED;              /* too big / unreadable: not provably ours */
    else st = (cl == ol && !memcmp(cur, old, cl)) ? ST_OURS : ST_CHANGED;
    if (st == ST_CHANGED) {
        printf("  %s changed since SETUPCFG wrote it (%s):\r\n", p, scf);
        if (cur && old) {
            int k = lines_not_in(cur, old, '+') + lines_not_in(old, cur, '-');
            if (!k) printf("    (same lines - only order, blank lines or line ends differ)\r\n");
        } else printf("    (cannot read one of them to compare)\r\n");
    } else if (st == ST_OURS) printf("  %s unchanged since SETUPCFG wrote it\r\n", p);
    free(cur); free(old);
    return st;
}

static int write_file(const char *p, const char *data, unsigned len)
{
    FILE *fp = fopen(p, "wb");
    if (!fp || fwrite(data, 1, len, fp) != len) {
        printf("SETUPCFG: cannot write %s\r\n", p);
        if (fp) fclose(fp);
        return 0;
    }
    fclose(fp);
    return 1;
}

static int commit(void)
{
    int i, st[2], blocked = 0;
    char p[64], bak[64], scf[64];

    /* Check every file before touching any: a refusal writes nothing. */
    for (i = 0; i < nfiles; i++) {
        sprintf(p, "%s\\%s", drv, files[i].name);
        st[i] = file_state(p);
        if (st[i] == ST_UNKNOWN) {
            with_ext(bak, p, "OSA");
            printf("  %s has %s but no .SCF - written by an older SETUPCFG,\r\n"
                   "    so whether it was changed since cannot be told\r\n", p, bak);
        }
        if (st[i] == ST_CHANGED || st[i] == ST_UNKNOWN) blocked++;
    }
    if (blocked && !force) {
        printf("SETUPCFG: %s - the changes above would be lost.  Move what you need\r\n"
               "  into the new menu afterwards, then run SETUPCFG /F (keeps the old file\r\n"
               "  as .OS1 .. .OS9).%s\r\n",
               dry ? "a real run would refuse" : "refused", dry ? "" : "  Nothing written.");
        if (!dry) return -1;
    }

    for (i = 0; i < nfiles; i++) {
        sprintf(p, "%s\\%s", drv, files[i].name);
        if (dry) {
            printf("==== %s ====\r\n%s", p, files[i].data);
            continue;
        }
        if (st[i] == ST_ORIGINAL) {
            with_ext(bak, p, "OSA");
            if (rename(p, bak) != 0) { printf("SETUPCFG: cannot back up %s\r\n", p); return 0; }
            printf("  kept old %s as %s\r\n", p, bak);
        } else if (st[i] == ST_CHANGED || st[i] == ST_UNKNOWN) {
            int n;
            for (n = 1; n <= 9; n++) {
                char ext[4];
                sprintf(ext, "OS%d", n);
                with_ext(bak, p, ext);
                if (access(bak, 0) != 0) break;
            }
            if (n > 9) { printf("SETUPCFG: .OS1 .. .OS9 of %s all taken - clear some\r\n", p); return 0; }
            if (rename(p, bak) != 0) { printf("SETUPCFG: cannot back up %s\r\n", p); return 0; }
            printf("  /F: kept changed %s as %s\r\n", p, bak);
        } else if (st[i] == ST_OURS) {
            if (remove(p) != 0) { printf("SETUPCFG: cannot replace %s\r\n", p); return 0; }
        }
        if (!write_file(p, files[i].data, files[i].len)) return 0;
        with_ext(scf, p, "SCF");
        if (!write_file(scf, files[i].data, files[i].len)) return 0;
        printf("  wrote %s (%u bytes) + %s\r\n", p, files[i].len, scf);
    }
    return 1;
}

/* ======================================================= MS-DOS */
static void emm_section(const char *name, const char *emm, const char *args, int cd, const char *cddrv)
{
    L("[%s]", name);
    L("DEVICE=%s\\DOS\\SETVER.EXE", drv);
    L("DEVICE=%s\\DOS\\HIMEM.SYS", drv);
    L("DEVICE=%s%s %s", drv, emm, args);
    L("DOS=HIGH,UMB");
    if (cd) L("DEVICEHIGH=%s%s /D:MSCD000", drv, cddrv);
    L("");
}

static int gen_msdos(void)
{
    int win, kdos, cd, sb16, mouse, wemm;
    const char *mscdex = 0, *cddrv = 0, *mousef = 0;
    const char *def;

    need("\\COMMAND.COM");
    need("\\DOS\\HIMEM.SYS");
    need("\\DOS\\EMM386.EXE");
    need("\\DOS\\SETVER.EXE");

    win = has("\\WINDOWS\\WIN.COM");
    if (win) need("\\DOS\\SMARTDRV.EXE");                 /* the WIN entry runs it */
    else skip("WIN menu (no \\WINDOWS\\WIN.COM)");
    kdos = has("\\DOS\\BILING.SYS") && has("\\TB35\\STEALTH.SYS") && has("\\TB35\\TB.EXE");
    if (kdos) { need("\\DOS\\NLSFUNC.EXE"); need("\\DOS\\COUNTRY.SYS"); }
    else skip("KDOS menu (no \\DOS\\BILING.SYS + \\TB35\\STEALTH.SYS + \\TB35\\TB.EXE)");
    if (has("\\CDROM\\MSCDEX.EXE")) mscdex = "\\CDROM\\MSCDEX.EXE";
    else if (has("\\DOS\\MSCDEX.EXE")) mscdex = "\\DOS\\MSCDEX.EXE";
    if (has("\\CDROM\\GSCDROM.SYS")) cddrv = "\\CDROM\\GSCDROM.SYS";
    else if (has("\\CDROM\\OAKCDROM.SYS")) cddrv = "\\CDROM\\OAKCDROM.SYS";
    else if (has("\\DOS\\OAKCDROM.SYS")) cddrv = "\\DOS\\OAKCDROM.SYS";
    cd = mscdex && cddrv;
    if (!cd) skip("CD lines (needs a CD driver in \\CDROM or \\DOS and MSCDEX.EXE)");
    sb16 = has("\\SB16\\DIAGNOSE.EXE") && has("\\SB16\\MIXERSET.EXE");
    if (!sb16) skip("SB16 lines (no \\SB16\\DIAGNOSE.EXE + MIXERSET.EXE)");
    if (has("\\DOS\\MOUSE.COM")) mousef = "\\DOS\\MOUSE.COM";
    else if (has("\\WINDOWS\\MOUSE.COM")) mousef = "\\WINDOWS\\MOUSE.COM";
    mouse = mousef != 0;
    if (!mouse) skip("mouse lines (no \\DOS\\MOUSE.COM or \\WINDOWS\\MOUSE.COM)");
    wemm = has("\\WINDOWS\\EMM386.EXE");
    if (!wemm) skip("EMMW / EMMBIGW menus (no \\WINDOWS\\EMM386.EXE)");

    def = g_default ? g_default : (win ? "WIN" : "EMMBIG");
    if (!strcmp(def, "WIN") && !win) { printf("SETUPCFG: /D:WIN but Windows is not installed\r\n"); return 0; }
    if (!strcmp(def, "KDOS") && !kdos) { printf("SETUPCFG: /D:KDOS but Korean DOS is not installed\r\n"); return 0; }
    if ((!strcmp(def, "EMMW") || !strcmp(def, "EMMBIGW")) && !wemm) { printf("SETUPCFG: /D:%s but there is no \\WINDOWS\\EMM386.EXE\r\n", def); return 0; }
    if (strcmp(def, "EMM") && strcmp(def, "EMMW") && strcmp(def, "EMMBIG") && strcmp(def, "EMMBIGW") &&
        strcmp(def, "XMS") && strcmp(def, "BARE") && strcmp(def, "BENCH") && strcmp(def, "WIN") && strcmp(def, "KDOS")) {
        printf("SETUPCFG: /D: must be EMM, EMMW, EMMBIG, EMMBIGW, XMS, BARE, BENCH, WIN or KDOS\r\n"); return 0;
    }
    if (n_missing) return 0;

    L("[MENU]");
    if (win)  L("menuitem=WIN, Windows 3.x  (HIMEM + EMM386 32MB EMS%s%s)", kdos ? " + TB35" : "", cd ? " + CD" : "");
    if (kdos) L("menuitem=KDOS, Korean DOS  (HIMEM + EMM386 + BILING + TB35%s)", cd ? " + CD" : "");
    L("menuitem=EMM, XMS + EMS/UMB/VCPI  (HIMEM + DOS EMM386)");
    if (wemm) L("menuitem=EMMW, XMS + EMS/UMB/VCPI  (HIMEM + WINDOWS EMM386)");
    L("menuitem=EMMBIG, XMS + EMS/UMB/VCPI  (HIMEM + DOS EMM386, 32MB EMS)");
    if (wemm) L("menuitem=EMMBIGW, XMS + EMS/UMB/VCPI  (HIMEM + WINDOWS EMM386, 32MB EMS)");
    L("menuitem=XMS, XMS only  (HIMEM, no V86)");
    L("menuitem=BARE, pure real mode  (no memory manager)");
    L("menuitem=BENCH, bench  (HIMEM only, no TSR)");
    L("menudefault=%s,5", def);
    L("menucolor=7,0");
    L("");
    /* Korean Windows 3.1 needs the hangul stack under it (BILING + STEALTH +
     * NLSFUNC here, TB in AUTOEXEC) or it warns about HBIOS — the WIN entry of
     * the HDOS62 masters, copied as is. */
    if (win && kdos) {
        L("[WIN]");
        L("DEVICE=%s\\DOS\\SETVER.EXE", drv);
        L("DEVICE=%s\\DOS\\HIMEM.SYS", drv);
        L("DOS=HIGH");
        L("DEVICE=%s\\DOS\\BILING.SYS", drv);
        L("DEVICE=%s\\DOS\\EMM386.EXE 32768 RAM", drv);
        L("DEVICE=%s\\TB35\\STEALTH.SYS", drv);
        if (cd) L("DEVICEHIGH=%s%s /D:MSCD000", drv, cddrv);
        L("INSTALL=%s\\DOS\\NLSFUNC.EXE %s\\DOS\\COUNTRY.SYS", drv, drv);
        L("");
    } else if (win) {
        L("[WIN]");
        L("DEVICE=%s\\DOS\\SETVER.EXE", drv);
        L("DEVICE=%s\\DOS\\HIMEM.SYS", drv);
        L("DEVICE=%s\\DOS\\EMM386.EXE 32768 RAM", drv);
        L("DOS=HIGH,UMB");
        if (cd) L("DEVICEHIGH=%s%s /D:MSCD000", drv, cddrv);
        L("");
    }
    if (kdos) {
        L("[KDOS]");
        L("DEVICE=%s\\DOS\\SETVER.EXE", drv);
        L("DEVICE=%s\\DOS\\HIMEM.SYS", drv);
        L("DOS=HIGH,UMB");
        L("DEVICE=%s\\DOS\\BILING.SYS", drv);
        L("DEVICE=%s\\DOS\\EMM386.EXE 32768 RAM", drv);
        L("DEVICE=%s\\TB35\\STEALTH.SYS", drv);
        if (cd) L("DEVICEHIGH=%s%s /D:MSCD000", drv, cddrv);
        L("INSTALL=%s\\DOS\\NLSFUNC.EXE %s\\DOS\\COUNTRY.SYS", drv, drv);
        L("");
    }
    emm_section("EMM", "\\DOS\\EMM386.EXE", "RAM", cd, cddrv);
    if (wemm) emm_section("EMMW", "\\WINDOWS\\EMM386.EXE", "RAM", cd, cddrv);
    emm_section("EMMBIG", "\\DOS\\EMM386.EXE", "32768 RAM", cd, cddrv);
    if (wemm) emm_section("EMMBIGW", "\\WINDOWS\\EMM386.EXE", "32768 RAM", cd, cddrv);
    L("[XMS]");
    L("DEVICE=%s\\DOS\\SETVER.EXE", drv);
    L("DEVICE=%s\\DOS\\HIMEM.SYS", drv);
    L("DOS=HIGH");
    if (cd) L("DEVICE=%s%s /D:MSCD000", drv, cddrv);
    L("");
    L("[BARE]");
    L("DEVICE=%s\\DOS\\SETVER.EXE", drv);
    L("");
    L("[BENCH]");
    L("DEVICE=%s\\DOS\\HIMEM.SYS", drv);
    L("DOS=HIGH");
    L("");
    L("[COMMON]");
    L("FILES=40");
    L("BUFFERS=20");
    L("LASTDRIVE=Z");
    L("STACKS=9,256");
    take("CONFIG.SYS");

    L("@ECHO OFF");
    L("PROMPT $p$g");
    if (win) L("PATH %s\\WINDOWS;%s\\DOS%s%s%s", drv, drv, kdos ? ";" : "", kdos ? drv : "", kdos ? "\\TB35" : "");
    else     L("PATH %s\\DOS%s%s%s", drv, kdos ? ";" : "", kdos ? drv : "", kdos ? "\\TB35" : "");
    L("SET TEMP=%s\\DOS", drv);
    L("SET BLASTER=A220 I5 D1 H5 P330 T6");
    if (sb16) { L("SET SOUND=%s\\SB16", drv); L("SET MIDI=SYNTH:1 MAP:E"); }
    L("GOTO %%CONFIG%%");
    L("");
    if (win) {
        L(":WIN");
        if (sb16) { L("%s\\SB16\\DIAGNOSE /S", drv); L("%s\\SB16\\MIXERSET /P /Q", drv); }
        L("%s\\DOS\\SMARTDRV.EXE /X", drv);
        if (kdos) L("TB");
        if (cd) L("LH %s%s /D:MSCD000", drv, mscdex);
        L("WIN");
        L("GOTO END");
        L("");
    }
    if (kdos) {
        L(":KDOS");
        if (sb16) { L("%s\\SB16\\DIAGNOSE /S", drv); L("%s\\SB16\\MIXERSET /P /Q", drv); }
        L("TB");
        if (cd) L("LH %s%s /D:MSCD000", drv, mscdex);
        if (mouse) L("LH %s%s", drv, mousef);
        L("GOTO END");
        L("");
    }
    L(":EMM");
    if (wemm) L(":EMMW");
    L(":EMMBIG");
    if (wemm) L(":EMMBIGW");
    if (sb16) { L("%s\\SB16\\DIAGNOSE /S", drv); L("%s\\SB16\\MIXERSET /P /Q", drv); }
    if (cd) L("LH %s%s /D:MSCD000", drv, mscdex);
    if (mouse) L("LH %s%s", drv, mousef);
    L("GOTO END");
    L("");
    L(":XMS");
    if (sb16) { L("%s\\SB16\\DIAGNOSE /S", drv); L("%s\\SB16\\MIXERSET /P /Q", drv); }
    if (cd) L("%s%s /D:MSCD000", drv, mscdex);
    if (mouse) L("%s%s", drv, mousef);
    L("GOTO END");
    L("");
    L(":BARE");
    if (sb16) L("%s\\SB16\\DIAGNOSE /S", drv);
    if (mouse) L("%s%s", drv, mousef);
    L("GOTO END");
    L("");
    L(":BENCH");
    L("GOTO END");
    L("");
    L(":END");
    L("IF EXIST %s\\SCENE.BAT CALL %s\\SCENE.BAT", drv, drv);
    take("AUTOEXEC.BAT");
    return 1;
}

int main(int argc, char **argv)
{
    int i;
    for (i = 1; i < argc; i++) {
        char *a = argv[i];
        if (!stricmp(a, "/N")) dry = 1;
        else if (!stricmp(a, "/F")) force = 1;
        else if (!strnicmp(a, "/D:", 3)) { g_default = strupr(a + 3); }
        else if (a[0] && a[1] == ':' && !a[2]) { drv[0] = (char)toupper(a[0]); }
        else {
            printf("SETUPCFG [/N] [/F] [/D:name] [drive:]   - MS-DOS boot menu (CONFIG.SYS, AUTOEXEC.BAT)\r\n"
                   "  /N dry run   /F replace files changed since the last run (kept as .OS1..)\r\n"
                   "  /D:name default (EMM EMMW EMMBIG EMMBIGW XMS BARE BENCH WIN KDOS)\r\n"
                   "  drive: default C:\r\n");
            return 1;
        }
    }
    if (!has("\\DOS\\HIMEM.SYS") && has("\\FREEDOS\\BIN\\COMMAND.COM")) {
        printf("SETUPCFG: %s is FreeDOS - its installer already made the boot menu\r\n", drv);
        return 2;
    }
    printf("SETUPCFG: MS-DOS boot menu on %s%s\r\n", drv, dry ? " (dry run)" : "");
    if (!gen_msdos()) {
        if (n_missing) printf("SETUPCFG: refused - required files not found:\r\n%s", missing);
        return 2;
    }
    if (skipped[0]) printf("left out (not installed):\r\n%s", skipped);
    i = commit();
    if (i < 0) return 4;
    if (!i) return 3;
    printf("SETUPCFG: done%s\r\n", dry ? " (nothing written)" : " - reboot to use the menu");
    return 0;
}
