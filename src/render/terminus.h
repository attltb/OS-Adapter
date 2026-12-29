/* terminus.h — the Terminus console font sizes built in (build/terminus_gen.c,
 * tools/gen-terminus.py, third_party/terminus).  Smallest first. */
#ifndef RENDER_TERMINUS_H
#define RENDER_TERMINUS_H

#include <efi.h>

typedef struct {
    UINT32        w, h;       /* cell, pixels */
    const UINT8  *bits;       /* glyph rows, ceil(w/8) bytes a row */
    const UINT32 *cp;         /* sorted code points … */
    const UINT16 *glyph;      /* … and the glyph each draws */
    UINT32        count;
} terminus_font_t;

extern const terminus_font_t terminus_fonts[];
extern const UINT32          terminus_font_count;

#endif /* RENDER_TERMINUS_H */
