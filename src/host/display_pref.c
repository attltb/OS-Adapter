/* display_pref.c — monitor preference spec (see display_pref.h). */
#include "host/display_pref.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>

void display_edid_identity(const unsigned char *e, size_t len,
                           char *id, size_t id_cap, char *name, size_t name_cap)
{
    static const unsigned char hdr[8] = { 0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0 };
    if (id_cap) id[0] = 0;
    if (name_cap) name[0] = 0;
    if (!e || len < 128 || memcmp(e, hdr, 8) != 0) return;

    unsigned mfg = ((unsigned)e[8] << 8) | e[9];       /* big-endian, 3 × 5-bit letters */
    char m[4] = { (char)('A' - 1 + ((mfg >> 10) & 31)), (char)('A' - 1 + ((mfg >> 5) & 31)),
                  (char)('A' - 1 + (mfg & 31)), 0 };
    unsigned prod   = (unsigned)e[10] | ((unsigned)e[11] << 8);
    unsigned serial = (unsigned)e[12] | ((unsigned)e[13] << 8) | ((unsigned)e[14] << 16) |
                      ((unsigned)e[15] << 24);

    /* descriptors at 54/72/90/108: 0xFF = serial string, 0xFC = monitor name */
    char sstr[14] = "";
    for (int d = 54; d <= 108; d += 18) {
        if (e[d] || e[d + 1] || e[d + 2]) continue;     /* a timing, not a descriptor */
        char *dst = e[d + 3] == 0xFF ? sstr : e[d + 3] == 0xFC ? name : NULL;
        size_t cap = e[d + 3] == 0xFF ? sizeof sstr : name_cap;
        if (!dst || !cap) continue;
        size_t k = 0;
        for (int i = 5; i < 18 && k + 1 < cap; i++) {
            unsigned char ch = e[d + i];
            if (ch == 0x0A) break;
            dst[k++] = (ch >= 0x20 && ch < 0x7F) ? (char)ch : '?';
        }
        while (k && dst[k - 1] == ' ') k--;
        dst[k] = 0;
    }
    if (serial)
        snprintf(id, id_cap, "%s-%04X-%08X", m, prod, serial);
    else if (sstr[0])
        snprintf(id, id_cap, "%s-%04X-%s", m, prod, sstr);
    else
        snprintf(id, id_cap, "%s-%04X", m, prod);        /* model only — two of them tie */
}

/* next comma-separated token of *s into tok; 0 at the end */
static int next_tok(const char **s, char *tok, size_t cap)
{
    while (**s == ',' || **s == ' ') (*s)++;
    if (!**s) return 0;
    size_t k = 0;
    while (**s && **s != ',') { if (k + 1 < cap) tok[k++] = **s; (*s)++; }
    while (k && tok[k - 1] == ' ') k--;
    tok[k] = 0;
    return 1;
}

int display_pref_pick(const char *spec, const display_cand_t *c, int n)
{
    char tok[64];
    const char *s = spec ? spec : "";
    while (next_tok(&s, tok, sizeof tok)) {
        if (!strcasecmp(tok, "auto")) return -1;
        if (!strncasecmp(tok, "edid:", 5)) {
            for (int i = 0; i < n; i++)
                if (c[i].id[0] && !strcasecmp(c[i].id, tok + 5)) return i;
            continue;
        }
        const char *cn = !strncasecmp(tok, "conn:", 5) ? tok + 5 : tok;
        for (int i = 0; i < n; i++)
            if (!strcasecmp(c[i].conn, cn)) return i;
    }
    return -1;
}

int display_pref_fallback(const char *other, const display_cand_t *c, int n)
{
    const int k = display_pref_pick(other, c, n);
    for (int i = 0; i < n; i++) if (i != k) return i;
    return n > 0 ? 0 : -1;
}

void display_pref_make(char *out, size_t cap, const display_cand_t *c)
{
    if (c->id[0]) snprintf(out, cap, "edid:%s,conn:%s", c->id, c->conn);
    else          snprintf(out, cap, "conn:%s", c->conn);
}

void display_pref_label(const char *spec, const display_cand_t *c, int n, char *out, size_t cap)
{
    int i = display_pref_pick(spec, c, n);
    if (i >= 0) { snprintf(out, cap, "%s", c[i].name[0] ? c[i].name : c[i].conn); return; }
    char tok[64];
    const char *s = spec ? spec : "";
    while (next_tok(&s, tok, sizeof tok)) {
        if (!strncasecmp(tok, "conn:", 5)) { snprintf(out, cap, "%s", tok + 5); return; }
        if (strncasecmp(tok, "edid:", 5) && strcasecmp(tok, "auto")) { snprintf(out, cap, "%s", tok); return; }
    }
    for (s = spec ? spec : ""; next_tok(&s, tok, sizeof tok); )
        if (!strncasecmp(tok, "edid:", 5)) { snprintf(out, cap, "%s", tok + 5); return; }
    snprintf(out, cap, "(auto)");
}
