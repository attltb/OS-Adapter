#ifndef TOOLS_MACRO_SCREEN_H
#define TOOLS_MACRO_SCREEN_H
/*
 * macro_screen.h — pixel data a script compares with the guest's picture (DESIGN-MACRO §5.1 · §mac-needle).
 *
 * An image = areas (place · size · pixels), and maybe the size of the picture they were taken from.  What it means
 * (appears · changes · somewhere in a range · tolerance) is the script's: the function it calls and that call's
 * options (mscr_opt_t).  Small ones are written in the script (image{…} · macro.c parses them); big ones live in the
 * machine folder's MACRO/SCREEN/:
 *
 *   NAME.REF  the areas and their pixels — what the engine reads (no PNG decode off the UI thread: the lodepng
 *             arena is one, global)
 *   NAME.PNG  the whole picture they were picked on — for people, and for Pick Image to open it again
 *
 * Coordinates and pixels are the published guest frame's (what a screenshot saves: before host scaling and
 * effects).
 */
#include <efi.h>

#define MSCR_DIR        "/MACRO/SCREEN"
#define MSCR_NAME_LEN   17           /* 1–16 of A–Z 0–9 _ - (kept upper case: one name, any file system) */
#define MSCR_MAX_AREAS  16
#define MSCR_TOL_MAX    5            /* tolerance, % — past this a look slows (§11.21) */

typedef struct { UINT16 x, y, w, h; } mscr_area_t;

typedef struct {
    char        name[MSCR_NAME_LEN]; /* "" = written in the script */
    UINT32      fw, fh;              /* the picture it is for · 0 = any size */
    UINT32      narea;
    mscr_area_t area[MSCR_MAX_AREAS];
    UINT32     *px;                  /* the areas' pixels, area after area, row by row */
    UINT32      npx;
    /* kept by mscr_match (the engine's thread; mscr_free drops them): each pixel's place (x | y << 16) · the pixel to
     * compare first (§11.21) · where it was last found */
    UINT32     *pos;
    UINT32      first;
    INT32       ldx, ldy;
    BOOLEAN     lhave;
} mscr_t;

/* how a script looks for it — tolerance = % of its pixels that may differ · anywhere = at any place in the picture
 * (else only where it was picked) — where it was last found first, then where it was picked, then every place */
typedef struct {
    UINT8       tol;
    BOOLEAN     anywhere;
} mscr_opt_t;

/* "abc-1" → "ABC-1".  FALSE = not a name (empty, too long, another character). */
BOOLEAN mscr_name_norm(const char *in, char out[MSCR_NAME_LEN]);

/* Pick Image's save (UI thread — it encodes the PNG): the frame (0x00RRGGBB, `stride` pixels a row) and the areas.
 * Writes NAME.REF and NAME.PNG; one of that name is replaced. */
EFI_STATUS mscr_save(const char *name, const UINT32 *frame, UINT32 stride, UINT32 fw, UINT32 fh,
                     const mscr_area_t *area, UINT32 narea);

/* Read NAME.REF — any thread.  FALSE + why. */
BOOLEAN mscr_load(const char *name, mscr_t *out, char *why, UINTN why_cap);
void    mscr_free(mscr_t *m);
BOOLEAN mscr_exists(const char *name);
EFI_STATUS mscr_delete(const char *name);

/* The saved ones' names, sorted.  Returns how many (≤ cap). */
UINT32 mscr_list(char (*names)[MSCR_NAME_LEN], UINT32 cap);

/* The top-left of the areas' bounding box, where they were taken. */
void    mscr_origin(const mscr_t *m, UINT32 *x, UINT32 *y);

/* Does it look so in this frame (the options say where) — *x, *y = where its areas' box's top-left is then.  A frame of another
 * size than the one it is for never matches. */
BOOLEAN mscr_match(const mscr_t *m, const mscr_opt_t *o, const UINT32 *frame, UINT32 stride, UINT32 fw, UINT32 fh,
                   UINT32 *x, UINT32 *y);

#endif /* TOOLS_MACRO_SCREEN_H */
