/*
 * Minimal INI parser — see ini.h.
 */

#include "ini.h"
#include "tools/serial.h"

static BOOLEAN is_space(char c) { return c == ' ' || c == '\t'; }

static char to_lower(char c)
{
    if (c >= 'A' && c <= 'Z') return (char)(c - 'A' + 'a');
    return c;
}

BOOLEAN ini_streq_ci(const char *a, const char *b)
{
    while (*a && *b) {
        if (to_lower(*a) != to_lower(*b)) return FALSE;
        a++; b++;
    }
    return *a == *b;
}

/* Trim leading whitespace by advancing the pointer; trim trailing by
 * writing a NUL.  Both return the resulting start pointer. */
static char *trim(char *s, char *end)
{
    while (s < end && is_space(*s)) s++;
    while (end > s && is_space(end[-1])) { end--; *end = '\0'; }
    return s;
}

EFI_STATUS ini_parse(char *buf, UINTN size, ini_cb_t cb, void *ctx)
{
    if (!buf || !cb) return EFI_INVALID_PARAMETER;

    char       *p      = buf;
    char       *eof    = buf + size;
    UINTN       lineno = 0;
    const char *section = "";

    while (p < eof) {
        lineno++;

        /* Locate end of line (LF).  Accept CRLF by stripping trailing CR. */
        char *line = p;
        char *nl   = line;
        while (nl < eof && *nl != '\n') nl++;
        char *line_end = nl;
        if (line_end > line && line_end[-1] == '\r') line_end--;
        *line_end = '\0';               /* Destructive: terminate the line */
        p = (nl < eof) ? nl + 1 : eof;

        /* Trim the line; skip blanks and comments. */
        char *s = trim(line, line_end);
        if (*s == '\0' || *s == ';' || *s == '#') continue;

        /* [section] */
        if (*s == '[') {
            char *close = s + 1;
            while (*close && *close != ']') close++;
            if (*close != ']') {
                serial_printf("ini: line %d: unterminated section\n",
                              (INT64)lineno);
                return EFI_INVALID_PARAMETER;
            }
            *close = '\0';
            section = trim(s + 1, close);
            /* Anything after ']' (except comments) is a syntax error. */
            char *tail = trim(close + 1, line_end);
            if (*tail != '\0' && *tail != ';' && *tail != '#') {
                serial_printf("ini: line %d: trailing garbage after section\n",
                              (INT64)lineno);
                return EFI_INVALID_PARAMETER;
            }
            continue;
        }

        /* key = value */
        char *eq = s;
        while (*eq && *eq != '=') eq++;
        if (*eq != '=') {
            serial_printf("ini: line %d: missing '='\n", (INT64)lineno);
            return EFI_INVALID_PARAMETER;
        }
        *eq = '\0';
        char *key = trim(s, eq);
        if (*key == '\0') {
            serial_printf("ini: line %d: empty key\n", (INT64)lineno);
            return EFI_INVALID_PARAMETER;
        }

        char *value = trim(eq + 1, line_end);
        if (*value == '"') {
            char *qend = value + 1;
            while (*qend && *qend != '"') qend++;
            if (*qend != '"') {
                serial_printf("ini: line %d: unterminated quoted value\n",
                              (INT64)lineno);
                return EFI_INVALID_PARAMETER;
            }
            *qend = '\0';
            value = value + 1;
            /* Trailing content after closing quote must be blank or comment. */
            char *tail = trim(qend + 1, line_end);
            if (*tail != '\0' && *tail != ';' && *tail != '#') {
                serial_printf("ini: line %d: trailing garbage after quote\n",
                              (INT64)lineno);
                return EFI_INVALID_PARAMETER;
            }
        }

        EFI_STATUS st = cb(section, key, value, ctx);
        if (EFI_ERROR(st)) return st;
    }

    return EFI_SUCCESS;
}
