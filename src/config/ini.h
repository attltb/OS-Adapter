#ifndef FS_INI_H
#define FS_INI_H

#include <efi.h>

/*
 * Minimal INI parser for OS Adapter configuration files.
 *
 * Grammar:
 *   ; comment          (lines beginning with ';' or '#')
 *   [section]          (strictly flat — no nesting)
 *   key = value        (leading/trailing whitespace around key and value trimmed)
 *   key=value          (spaces around '=' optional)
 *   key = "quoted"     (double quotes preserve leading/trailing whitespace
 *                       in the value and end the value early; backslash
 *                       escapes are NOT interpreted)
 *
 * Line endings: LF or CRLF (both accepted; bare CR rejected).
 * Blank lines ignored.  Unterminated sections or keys produce parse errors.
 *
 * Parsing is destructive and zero-copy: the buffer is modified in place,
 * section/key/value pointers passed to the callback point into the
 * buffer and are only valid for the duration of the callback.  Callers
 * that need to retain values must copy them out.
 *
 * Keys and sections outside a [section] header receive section=="" in
 * the callback.
 */

typedef EFI_STATUS (*ini_cb_t)(const char *section,
                               const char *key,
                               const char *value,
                               void       *ctx);

/* Parse buf (length size) in place.  Calls cb for each key=value pair.
 * If cb returns non-EFI_SUCCESS, parsing stops and that status is
 * returned to the caller.
 *
 * Returns EFI_SUCCESS on clean EOF, EFI_INVALID_PARAMETER on malformed
 * input (reports line number via serial_printf), or whatever cb returned. */
EFI_STATUS ini_parse(char *buf, UINTN size, ini_cb_t cb, void *ctx);

/* Case-insensitive ASCII compare; useful for cb implementations that want
 * to match section/key names without regard to case. */
BOOLEAN ini_streq_ci(const char *a, const char *b);

#endif /* FS_INI_H */
