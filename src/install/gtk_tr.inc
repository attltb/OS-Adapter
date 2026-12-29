/*
 * install/gtk_tr.inc — the GTK apps' translation (osa_setup_gtk.c · osa_disks_gtk.c): our own .mo reader,
 * not gettext() — gettext follows the process locale (it ignores LANGUAGE under «C», and an English
 * desktop has no Korean locale generated).  The catalog is the usual gettext file (po/ko.po → msgfmt),
 * domain «os-adapter».  Included once per app, after OSA_LOCALEDIR.
 */
static struct { unsigned char *mo; size_t len; uint32_t n, orig, trans; int swap; } T;

static uint32_t mo32(uint32_t off)
{
    if (off + 4 > T.len) return 0;
    uint32_t v; memcpy(&v, T.mo + off, 4);
    return T.swap ? __builtin_bswap32(v) : v;
}

static void tr_load(const char *lang)
{
    free(T.mo); memset(&T, 0, sizeof T);
    if (!lang) return;
    char path[512];
    snprintf(path, sizeof path, "%s/%s/LC_MESSAGES/os-adapter.mo", OSA_LOCALEDIR, lang);
    FILE *f = fopen(path, "rb");
    if (!f && getenv("OSA_LOCALEDIR_TEST")) {
        snprintf(path, sizeof path, "%s/%s/LC_MESSAGES/os-adapter.mo", getenv("OSA_LOCALEDIR_TEST"), lang);
        f = fopen(path, "rb");
    }
    if (!f) return;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    T.mo = malloc((size_t)n);
    if (!T.mo || fread(T.mo, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(T.mo); T.mo = NULL; return; }
    fclose(f);
    T.len = (size_t)n;
    uint32_t magic; memcpy(&magic, T.mo, 4);
    if (magic == 0x950412de) T.swap = 0; else if (magic == 0xde120495) T.swap = 1; else { free(T.mo); T.mo = NULL; return; }
    T.n = mo32(8); T.orig = mo32(12); T.trans = mo32(16);
}

static const char *tr(const char *s)
{
    if (!T.mo || !s || !*s) return s;
    for (uint32_t i = 0; i < T.n; i++) {             /* 60 strings: a straight scan is fine */
        uint32_t ol = mo32(T.orig + i * 8), oo = mo32(T.orig + i * 8 + 4);
        if (oo + ol >= T.len || strlen(s) != ol || memcmp(T.mo + oo, s, ol)) continue;
        uint32_t tl = mo32(T.trans + i * 8), to = mo32(T.trans + i * 8 + 4);
        return (to + tl < T.len && tl) ? (const char *)T.mo + to : s;
    }
    return s;
}

