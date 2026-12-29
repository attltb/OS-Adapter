/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Implementation of a generic ESC/P 2 dot-matrix printer.
 *
 * Authors: Lili Kurek, <lili@lili.lgbt>
 *
 *          Based on code by Frederic Weymann (originally for DOSBox.)
 *
 *          Copyright 2025-2026 Lili Kurek.
 *
 * OS Adapter: ported from tools/86box/src/src/printer/prt_escp.c — the ESC/P
 * interpreter and rasteriser are 86Box's, unchanged except where a ★ comment
 * says otherwise.  Ours: the cable (port_dev.h lpt_dev_ops_t), the job → PDF
 * output (prt_pdf.c) instead of one PNG per page, the idle tick on our timer
 * wheel, and Setup's options instead of device_get_config_int.
 * docs/device/DESIGN-SERIAL-LPT.md §8.
 */

#include "guest/port/prt_escp.h"
#include "guest/port/port_dev.h"
#include "guest/port/lpt.h"
#include "guest/port/prt_pdf.h"
#include "tools/serial.h"
#include "tools/timer.h"
#include "fs/meta.h"

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ft2build.h>
#include FT_FREETYPE_H

#define fallthrough __attribute__((fallthrough))

/* 86Box include/86box/prt_papersizes.h — the sizes this printer takes. */
#define LETTER_PAGE_WIDTH  8.5
#define LETTER_PAGE_HEIGHT 11.0
#define LEGAL_PAGE_WIDTH   8.5
#define LEGAL_PAGE_HEIGHT  14.0
#define A4_PAGE_WIDTH      8.267716
#define A4_PAGE_HEIGHT     11.692913
#define B4_PAGE_WIDTH      9.8425197
#define B4_PAGE_HEIGHT     13.897637

/* 86Box include/86box/printer.h */
#define FONT_FILE_DOTMATRIX        "dotmatrix.otf"
#define FONT_FILE_DOTMATRIX_ITALIC "dotmatrix_italic.otf"
#define FONT_FILE_ROMAN            "roman.ttf"
#define FONT_FILE_SANSSERIF        "sansserif.ttf"
#define FONT_FILE_COURIER          "courier.ttf"
#define FONT_FILE_SCRIPT           "script.ttf"
#define FONT_FILE_OCRA             "ocra.ttf"
#define FONT_FILE_OCRB             "ocra.ttf"

/* 86Box printer/prt_cpmap.c (guest/port/prt_cpmap.c) */
void select_codepage(uint16_t code, uint16_t *curmap);

typedef struct { uint8_t r, g, b; } escp_rgb_t;

enum {
    LANG_EX1000 = 0, // last printer with ESC i and j
    LANG_9PIN,
    LANG_ESCP, // also known as 24/48-pin
    LANG_ESCP2
};

enum {
    QUALITY_DRAFT = 0,
    QUALITY_LQ
};

enum {
    PAPER_LETTER = 0,
    PAPER_A4,
    PAPER_LEGAL_SIDE,
    PAPER_B4_SIDE
};

/* Default page values (for now.) */
#define COLOR_BLACK  7 << 5
#define PAGE_CPI     10.0 /* standard 10 cpi */
#define PAGE_LPI     6.0  /* standard 6 lpi */

/* FreeType library handles - global so they can be shared. */
static FT_Library ft_lib = NULL;

/* The fonts. */
enum {
    FONT_DEFAULT   = 0,
    FONT_ROMAN,
    FONT_SANSSERIF,
    FONT_COURIER,
    FONT_SCRIPT,
    FONT_OCRA,
    FONT_OCRB
};

/* Font styles. */
#define STYLE_PROP               0x0002
#define STYLE_CONDENSED          0x0004
#define STYLE_BOLD               0x0008
#define STYLE_DOUBLESTRIKE       0x0010
#define STYLE_DOUBLEWIDTH        0x0020
#define STYLE_ITALICS            0x0040
#define STYLE_UNDERLINE          0x0080
#define STYLE_SUPERSCRIPT        0x0100
#define STYLE_SUBSCRIPT          0x0200
#define STYLE_STRIKETHROUGH      0x0400
#define STYLE_OVERSCORE          0x0800
#define STYLE_DOUBLEWIDTHONELINE 0x1000
#define STYLE_DOUBLEHEIGHT       0x2000

/* Underlining styles. */
#define SCORE_NONE         0x00
#define SCORE_SINGLE       0x01
#define SCORE_DOUBLE       0x02
#define SCORE_SINGLEBROKEN 0x05
#define SCORE_DOUBLEBROKEN 0x06

/* Typefaces. */
enum {
    TYPEFACE_ROMAN = 0,
    TYPEFACE_SANSSERIF,
    TYPEFACE_COURIER,
    TYPEFACE_PRESTIGE,
    TYPEFACE_SCRIPT,
    TYPEFACE_OCRB,
    TYPEFACE_OCRA,
    TYPEFACE_ORATOR,
    TYPEFACE_ORATORS,
    TYPEFACE_SCRIPTC,
    TYPEFACE_ROMANT,
    TYPEFACE_SANSSERIFH,
    TYPEFACE_SVBUSABA = 30,
    TYPEFACE_SVJITTRA
};

/* Some helper macros. */
#define PARAM16(x) (dev->esc_parms[x + 1] * 256 + dev->esc_parms[x])
#define PIXX       ((unsigned) round(dev->curr_x * dev->dpi))
#define PIXY       ((unsigned) round(dev->curr_y * dev->dpi))

typedef struct psurface_t {
    int8_t dirty; /* has the page been printed on? */
    char   pad;

    uint16_t w; /* size and pitch //INFO */
    uint16_t h;
    uint16_t pitch;

    uint8_t *pixels; /* grayscale pixel data */
} psurface_t;

typedef struct escp_t {
    const char *name;

    lpt_port_t *lpt;

    int lang;
    int paper_size;

    uint8_t color;

    bool dc1_selected;

    /* page data (TODO: make configurable) */
    double   page_width; /* all in inches */
    double   page_height;
    double   left_margin;
    double   top_margin;
    double   right_margin;
    double   bottom_margin;
    uint16_t dpi;
    double   cpi; /* defined chars per inch */
    double   lpi; /* defined lines per inch */

    /* font data */
    double actual_cpi;  /* actual cpi as with current font */
    double linespacing; /* in inch */
    double hmi;         /* hor. motion index (inch); overrides CPI */

    /* tabstops */
    double  horizontal_tabs[32];
    uint8_t num_horizontal_tabs;
    double  vertical_tabs[16];
    int8_t  num_vertical_tabs;

    /* bit graphics data */
    uint16_t bg_h_density; /* in dpi */
    uint16_t bg_v_density; /* in dpi */
    int8_t   bg_adjacent;  /* print adjacent pixels */
    uint8_t  bg_bytes_per_column;
    uint16_t bg_remaining_bytes; /* #bytes left before img is complete */
    uint8_t  bg_column[6];       /* #bytes of the current and last col */
    uint8_t  bg_previous[6];     // for non-adjacent pixels in graphics mode
    uint8_t  bg_bytes_read;      /* #bytes read so far for current col */

    /* raster graphics (ESC .) — OURS, see setup_raster() */
    uint32_t rg_left;            /* decoded bytes still to come (0 = not in a raster) */
    uint32_t rg_pos;             /* decoded bytes so far */
    uint16_t rg_cols;            /* dots per row */
    uint16_t rg_bpr;             /* bytes per row */
    uint8_t  rg_rle;             /* compression 1: PackBits-style run length */
    int16_t  rg_run;             /* RLE: >0 literal bytes left · <0 a repeat waiting for its byte · 0 = counter next */
    double   rg_dx, rg_dy;       /* one dot, in inches */
    double   rg_x0;              /* print position when the band began */

    /* handshake data */
    uint8_t data;
    bool ack;
    bool select;
    bool busy;
    bool int_pending;
    bool error;
    bool autofeed;

    /* ESC command data */
    bool     esc_seen; /* set if an ESC char was seen */
    bool     fss_seen;
    uint16_t esc_pending; /* in which ESC command are we */
    uint8_t  esc_parms_req;
    uint8_t  esc_parms_curr;
    uint8_t  esc_parms[20]; /* 20 should be enough for everybody */

    /* internal page data */
    char        fontpath[1024];
    psurface_t *page;
    double      curr_x; /* print head position (x, inch) */
    double      curr_y; /* print head position (y, inch) */
    uint16_t    current_font;
    FT_Face     fontface;     /* one of faces[] — not owned */
    FT_Face     faces[7];     /* k_font_files order */
    int8_t      lq_typeface;
    uint16_t    font_style;
    uint8_t     print_quality;
    uint8_t     font_score;
    double      extra_intra_space; /* extra spacing between chars (inch) */

    /* other internal data */
    uint16_t char_tables[4];  /* the character tables for ESC t */
    uint8_t  curr_char_table; /* the active char table index */
    uint16_t curr_cpmap[256]; /* current ASCII->Unicode map table */

    int8_t multipoint_mode; /* multipoint mode, ESC X */
    double multipoint_size; /* size of font, in points */
    double multipoint_cpi;  /* chars per inch in multipoint mode */

    uint8_t density_k; /* density modes for ESC K/L/Y/Z */
    uint8_t density_l;
    uint8_t density_y;
    uint8_t density_z;

    int8_t print_upper_control;    /* ESC 6, ESC 7 */
    int8_t print_everything_count; /* for ESC ( ^ */

    double defined_unit; /* internal unit for some ESC/P
                          * commands. -1 = use default */

    uint8_t msb; /* MSB mode, -1 = off */
    uint8_t ctrl;

    escp_rgb_t palcol[256];

    bool auto_lf;
    uint8_t cfg_quality; /* Setup's Quality — what reset_printer goes back to */

    prt_pdf_t *job;     /* the PDF this job's pages go into (NULL = no job) */
    char       out_host[96]; /* Output = Host Printer: where a NEW job goes ("" = PDF only) */
    UINT64     idle_us;    /* guest time since the last byte */
    int        idle_timer; /* the idle tick, armed while a job is live (-1 = none) */
} escp_t;

/* Codepage table, needed for ESC t ( */
static const uint16_t codepages[15] = {
    0, 437, 932, 850, 851, 853, 855, 860,
    863, 865, 852, 857, 862, 864, 866
};

/* "patches" to the codepage for the international charsets
 * these bytes patch the following 12 positions of the char table, in order:
 * 0x23  0x24  0x40  0x5b  0x5c  0x5d  0x5e  0x60  0x7b  0x7c  0x7d  0x7e
 */
static const uint16_t intCharSets[15][12] = {
    { 0x0023, 0x0024, 0x0040, 0x005b, 0x005c, 0x005d, /* 0 USA */
      0x005e, 0x0060, 0x007b, 0x007c, 0x007d, 0x007e},

    { 0x0023, 0x0024, 0x00e0, 0x00ba, 0x00e7, 0x00a7, /* 1 France */
      0x005e, 0x0060, 0x00e9, 0x00f9, 0x00e8, 0x00a8},

    { 0x0023, 0x0024, 0x00a7, 0x00c4, 0x00d6, 0x00dc, /* 2 Germany */
      0x005e, 0x0060, 0x00e4, 0x00f6, 0x00fc, 0x00df},

    { 0x00a3, 0x0024, 0x0040, 0x005b, 0x005c, 0x005d, /* 3 UK */
      0x005e, 0x0060, 0x007b, 0x007c, 0x007d, 0x007e},

    { 0x0023, 0x0024, 0x0040, 0x00c6, 0x00d8, 0x00c5, /* 4 Denmark I */
      0x005e, 0x0060, 0x00e6, 0x00f8, 0x00e5, 0x007e},

    { 0x0023, 0x00a4, 0x00c9, 0x00c4, 0x00d6, 0x00c5, /* 5 Sweden */
      0x00dc, 0x00e9, 0x00e4, 0x00f6, 0x00e5, 0x00fc},

    { 0x0023, 0x0024, 0x0040, 0x00ba, 0x005c, 0x00e9, /* 6 Italy */
      0x005e, 0x00f9, 0x00e0, 0x00f2, 0x00e8, 0x00ec},

    { 0x20a7, 0x0024, 0x0040, 0x00a1, 0x00d1, 0x00bf, /* 7 Spain I */
      0x005e, 0x0060, 0x00a8, 0x00f1, 0x007d, 0x007e},

    { 0x0023, 0x0024, 0x0040, 0x005b, 0x00a5, 0x005d, /* 8 Japan (Eng) */
      0x005e, 0x0060, 0x007b, 0x007c, 0x007d, 0x007e},

    { 0x0023, 0x00a4, 0x00c9, 0x00c6, 0x00d8, 0x00c5, /* 9 Norway */
      0x00dc, 0x00e9, 0x00e6, 0x00f8, 0x00e5, 0x00fc},

    { 0x0023, 0x0024, 0x00c9, 0x00c6, 0x00d8, 0x00c5, /* 10 Denmark II */
      0x00dc, 0x00e9, 0x00e6, 0x00f8, 0x00e5, 0x00fc},

    { 0x0023, 0x0024, 0x00e1, 0x00a1, 0x00d1, 0x00bf, /* 11 Spain II */
      0x00e9, 0x0060, 0x00ed, 0x00f1, 0x00f3, 0x00fa},

    { 0x0023, 0x0024, 0x00e1, 0x00a1, 0x00d1, 0x00bf, /* 12 Lat America */
      0x00e9, 0x00fc, 0x00ed, 0x00f1, 0x00f3, 0x00fa},

    { 0x0023, 0x0024, 0x0040, 0x005b, 0x20a9, 0x005d, /* 13 Korea */
      0x005e, 0x0060, 0x007b, 0x007c, 0x007d, 0x007e},

    { 0x0023, 0x0024, 0x00a7, 0x00ba, 0x2019, 0x201d, /* 64 Legal */
      0x00b6, 0x0060, 0x00a9, 0x00ae, 0x2020, 0x2122}
};

#define escp_log(fmt, ...) do { } while (0)

/* ------------------------------------------------------------------ */
/* Output — OUR part (86Box writes one PNG per page into usr_path).     */
/*                                                                     */
/* A print JOB is one PDF in the machine folder's PRINTOUT/: the first  */
/* page that comes off the printer opens it, every later page is       */
/* appended, and the job ends when the printer has sat idle for        */
/* ESCP_IDLE_US — the same 5 s after which 86Box ejects a half-printed */
/* page (its timeout_timer).  The parallel port has no "end of job"    */
/* signal; idleness is the only thing a printer can go by, and it is   */
/* what the spoolers of the era used too.                              */
/* ------------------------------------------------------------------ */

#define ESCP_IDLE_US      5000000ULL
#define ESCP_IDLE_TICK_US 500000ULL

_Static_assert(sizeof(escp_rgb_t) == 3, "palette must be packed RGB");

static void
dump_page(escp_t *dev)
{
    if (!dev->job)
        dev->job = prt_pdf_open(dev->out_host);
    if (dev->job)
        prt_pdf_page(dev->job, dev->page->pixels, dev->page->w, dev->page->h, dev->page->pitch,
                     (const uint8_t *) dev->palcol, dev->dpi);
}

static void
new_page(escp_t *dev, int8_t save, int8_t resetx)
{
    /* Dump the current page if needed. */
    if (save && dev->page)
        dump_page(dev);
    if (resetx)
        dev->curr_x = dev->left_margin;

    /* Clear page.  ★Only a page that was printed on: 86Box clears every time,
     * and the printer's reset does it at power-on — writing all 12 MB of an
     * A4 page that calloc handed over untouched.  A printer that is plugged in
     * but never prints (the default machine has one) then costs no memory. */
    dev->curr_y = dev->top_margin;
    if (dev->page && dev->page->dirty) {
        dev->page->dirty = 0;
        memset(dev->page->pixels, 0x00, (size_t) dev->page->pitch * dev->page->h);
    }
}

/* End of job: what is on the page goes out (86Box timeout_timer), then the
 * PDF is closed so it can be opened while the guest keeps running. */
static void
end_job(escp_t *dev)
{
    if (dev->page && dev->page->dirty)
        new_page(dev, 1, 1);
    if (dev->job) {
        prt_pdf_close(dev->job);
        dev->job = NULL;
    }
}

static void
idle_tick(void *arg, UINT64 sched)
{
    escp_t *dev = (escp_t *) arg;
    (void) sched;

    dev->idle_us += ESCP_IDLE_TICK_US;
    if (dev->idle_us < ESCP_IDLE_US)
        return;
    if (dev->idle_timer >= 0) {
        timer_unregister(dev->idle_timer);
        dev->idle_timer = -1;
    }
    end_job(dev);
}

/* A byte arrived: the job is live.  The tick is armed once per job, not per
 * byte — a Windows raster job is megabytes, and the wheel is not free. */
static void
kick_idle(escp_t *dev)
{
    dev->idle_us = 0;
    if (dev->idle_timer < 0) {
        dev->idle_timer = timer_register_bsp(idle_tick, dev, ESCP_IDLE_TICK_US);
        if (dev->idle_timer >= 0)
            timer_set_lazy(dev->idle_timer, TRUE);
    }
}

static void
fill_palette(uint8_t redmax, uint8_t greenmax, uint8_t bluemax, uint8_t colorID, escp_t *dev)
{
    const uint8_t colormask = colorID <<= 5;

    const double red   = (double) redmax / (double) 30.9;
    const double green = (double) greenmax / (double) 30.9;
    const double blue  = (double) bluemax / (double) 30.9;

    for (uint8_t i = 0; i < 32; i++) {
        dev->palcol[i + colormask].r = 255 - (uint8_t) floor(red * (double) i);
        dev->palcol[i + colormask].g = 255 - (uint8_t) floor(green * (double) i);
        dev->palcol[i + colormask].b = 255 - (uint8_t) floor(blue * (double) i);
    }
}

/* Faces, opened once per printer (escp_create → faces_open). */
static const char *const k_font_files[] = {
    FONT_FILE_DOTMATRIX, FONT_FILE_DOTMATRIX_ITALIC, FONT_FILE_ROMAN, FONT_FILE_SANSSERIF,
    FONT_FILE_COURIER, FONT_FILE_SCRIPT, FONT_FILE_OCRA,
};
#define N_FONT_FILES (sizeof k_font_files / sizeof k_font_files[0])

static FT_Face
face_get(escp_t *dev, const char *fn)
{
    for (unsigned i = 0; i < N_FONT_FILES; i++)
        if (!strcmp(k_font_files[i], fn))
            return dev->faces[i];
    return NULL;
}

static void
faces_open(escp_t *dev)
{
    for (unsigned i = 0; i < N_FONT_FILES; i++) {
        char path[1100];
        snprintf(path, sizeof path, "%s%s", dev->fontpath, k_font_files[i]);   /* fontpath ends in '/' */
        if (FT_New_Face(ft_lib, path, 0, &dev->faces[i])) {
            serial_printf("[PRT] cannot load font %a — text in it will not print\n", path);
            dev->faces[i] = NULL;
        }
    }
}

static void
update_font(escp_t *dev)
{
    const char *fn;
    FT_Matrix   matrix;
    double      hpoints = 10.5;
    double      vpoints = 10.5;

    /* We need the FreeType library. */
    if (!ft_lib)
        return;

    if (dev->print_quality == QUALITY_DRAFT) {
        if (dev->font_style & STYLE_ITALICS)
            fn = FONT_FILE_DOTMATRIX_ITALIC;
        else
            fn = FONT_FILE_DOTMATRIX;
    } else
        switch (dev->lq_typeface) {
            case TYPEFACE_ROMAN:
                fn = (dev->font_style & STYLE_PROP) ? FONT_FILE_ROMAN : FONT_FILE_COURIER;
                break;
            case TYPEFACE_SANSSERIF:
                fn = FONT_FILE_SANSSERIF;
                break;
            case TYPEFACE_COURIER:
                fn = FONT_FILE_COURIER;
                break;
            case TYPEFACE_SCRIPT:
                fn = FONT_FILE_SCRIPT;
                break;
            case TYPEFACE_OCRA:
                fn = FONT_FILE_OCRA;
                break;
            case TYPEFACE_OCRB:
                fn = FONT_FILE_OCRB;
                break;
            default:
                fn = FONT_FILE_ROMAN;
        }

    /* ★86Box opens the font file afresh on every update_font (FT_Done_Face +
     * FT_New_Face) — ESC @, ESC E, ESC 4 … each re-read a font of up to 3 MB.
     * Here the faces are opened once, when the printer is plugged in, and this
     * only picks one: this path runs inside the ring-0 runtime VM, where every
     * file system call is an exit. */
    dev->fontface = face_get(dev, fn);
    if (dev->fontface)
        FT_Set_Transform(dev->fontface, NULL, NULL);   /* a shared face keeps the last italic matrix */

    if (!dev->multipoint_mode) {
        dev->actual_cpi = dev->cpi;

        if (!(dev->font_style & STYLE_CONDENSED)) {
            hpoints *= 10.0 / dev->cpi;
            vpoints *= 10.0 / dev->cpi;
        }

        if (!(dev->font_style & STYLE_PROP)) {
            if ((dev->cpi == 10.0) && (dev->font_style & STYLE_CONDENSED)) {
                dev->actual_cpi = 17.14;
                hpoints *= 10.0 / 17.14;
            }

            if ((dev->cpi == 12) && (dev->font_style & STYLE_CONDENSED)) {
                dev->actual_cpi = 20.0;
                hpoints *= 10.0 / 20.0;
                vpoints *= 10.0 / 12.0;
            }
        } else if (dev->font_style & STYLE_CONDENSED)
            hpoints /= 2.0;

        if ((dev->font_style & STYLE_DOUBLEWIDTH) || (dev->font_style & STYLE_DOUBLEWIDTHONELINE)) {
            dev->actual_cpi /= 2.0;
            hpoints *= 2.0;
        }

        if (dev->font_style & STYLE_DOUBLEHEIGHT)
            vpoints *= 2.0;
    } else {
        /* Multipoint mode. */
        dev->actual_cpi = dev->multipoint_cpi;
        hpoints = vpoints = dev->multipoint_size;
    }

    if ((dev->font_style & STYLE_SUPERSCRIPT) || (dev->font_style & STYLE_SUBSCRIPT)) {
        hpoints *= 2.0 / 3.0;
        vpoints *= 2.0 / 3.0;
        dev->actual_cpi /= 2.0 / 3.0;
    }

    FT_Set_Char_Size(dev->fontface,
                     (uint16_t) (hpoints * 64), (uint16_t) (vpoints * 64),
                     dev->dpi, dev->dpi);

    if ((dev->print_quality != QUALITY_DRAFT) && ((dev->font_style & STYLE_ITALICS) || (dev->char_tables[dev->curr_char_table] == 0))) {
        /* Italics transformation. */
        matrix.xx = 0x10000L;
        matrix.xy = (FT_Fixed) (0.20 * 0x10000L);
        matrix.yx = 0;
        matrix.yy = 0x10000L;
        FT_Set_Transform(dev->fontface, &matrix, 0);
    }
}

/* Select a ASCII->Unicode mapping by CP number */
static void
init_codepage(escp_t *dev, uint16_t num)
{
    /* Get the codepage map for this number. */
    select_codepage(num, dev->curr_cpmap);
}

static void
reset_printer(escp_t *dev)
{
    dev->top_margin = dev->left_margin = 1.0 / 36.0;
    dev->right_margin         = dev->page_width;
    switch (dev->paper_size) {
        case PAPER_A4:
            dev->page_height = A4_PAGE_HEIGHT;
            break;
        case PAPER_LEGAL_SIDE:
            dev->page_height = LEGAL_PAGE_WIDTH;
            break;
        case PAPER_B4_SIDE:
            dev->page_height = B4_PAGE_WIDTH;
            break;
        case PAPER_LETTER:
        default:
            dev->page_height = LETTER_PAGE_HEIGHT;
    }
    dev->bottom_margin = dev->page_height - 1.0 / 36.0;
    /* TODO: these should be configurable. */
    dev->color  = COLOR_BLACK;
    dev->dc1_selected         = true;
    dev->curr_x = dev->curr_y = 0.0;
    dev->esc_seen             = false;
    dev->fss_seen             = false;
    dev->esc_pending          = 0;
    dev->esc_parms_req = dev->esc_parms_curr = 0;
    dev->lpi                  = PAGE_LPI;
    dev->linespacing          = 1.0 / dev->lpi;
    dev->cpi                  = PAGE_CPI;
    dev->curr_char_table      = 1;
    dev->font_style           = 0;
    dev->print_quality        = dev->cfg_quality;
    dev->extra_intra_space    = 0.0;
    dev->print_upper_control  = 1;
    dev->bg_remaining_bytes   = 0;
    dev->rg_left              = 0;
    dev->density_k            = 0;
    dev->density_l            = 1;
    dev->density_y            = 2;
    dev->density_z            = 3;
    dev->char_tables[0]       = 0;                             /* italics */
    dev->char_tables[1] = dev->char_tables[2] = dev->char_tables[3] = 437; /* all other tables use CP437 */
    dev->defined_unit                                               = -1.0;
    dev->multipoint_mode                                            = 0;
    dev->multipoint_size                                            = 0.0;
    dev->multipoint_cpi                                             = 0.0;
    dev->hmi                                                        = -1;
    dev->msb                                                        = 255;
    dev->print_everything_count                                     = 0;
    dev->lq_typeface                                                = TYPEFACE_COURIER;

    init_codepage(dev, dev->char_tables[dev->curr_char_table]);

    update_font(dev);

    /* ★86Box clears the page here (new_page(dev, 0, 1)), so a page that was
     * printed on and then followed by ESC @ or an INIT pulse — no form feed —
     * vanished.  On paper the ink is already there: what is on the sheet goes
     * out, and the printer starts over on a fresh one. */
    new_page(dev, dev->page && dev->page->dirty, 1);

    for (uint8_t i = 0; i < 32; i++)
        dev->horizontal_tabs[i] = i * 8.0 * (1.0 / dev->cpi);
    dev->num_horizontal_tabs = 32;
    dev->num_vertical_tabs   = -1;

    if (dev->page)
        dev->page->dirty = 0;

    escp_log("ESC/P: width=%.1fin,height=%.1fin dpi=%i cpi=%i lpi=%i\n",
             dev->page_width, dev->page_height, (int) dev->dpi,
             (int) dev->cpi, (int) dev->lpi);
}

static void
reset_printer_hard(escp_t *dev)
{
    dev->ack = false;
    reset_printer(dev);
}

static void
setup_bit_image(escp_t *dev, uint8_t density, uint16_t num_columns)
{
    escp_log("Density=%d\n", density);
    switch (density) {
        case 0:
            dev->bg_h_density        = 60;
            dev->bg_v_density        = dev->lang >= LANG_ESCP ? 60 : 72;
            dev->bg_adjacent         = 1;
            dev->bg_bytes_per_column = 1;
            break;

        case 1:
            dev->bg_h_density        = 120;
            dev->bg_v_density        = dev->lang >= LANG_ESCP ? 60 : 72;
            dev->bg_adjacent         = 1;
            dev->bg_bytes_per_column = 1;
            break;

        case 2:
            dev->bg_h_density        = 120;
            dev->bg_v_density        = dev->lang >= LANG_ESCP ? 60 : 72;
            dev->bg_adjacent         = 0;
            dev->bg_bytes_per_column = 1;
            break;

        case 3:
            dev->bg_h_density        = 240;
            dev->bg_v_density        = dev->lang >= LANG_ESCP ? 60 : 72;
            dev->bg_adjacent         = 0;
            dev->bg_bytes_per_column = 1;
            break;

        case 4:
            dev->bg_h_density        = 80;
            dev->bg_v_density        = dev->lang >= LANG_ESCP ? 60 : 72;
            dev->bg_adjacent         = 1;
            dev->bg_bytes_per_column = 1;
            break;

        case 5:
            if (dev->lang >= LANG_ESCP)
                break;
            dev->bg_h_density        = 72;
            dev->bg_v_density        = 72;
            dev->bg_adjacent         = 1;
            dev->bg_bytes_per_column = 1;
            break;

        case 6:
            dev->bg_h_density        = 90;
            dev->bg_v_density        = dev->lang >= LANG_ESCP ? 60 : 72;
            dev->bg_adjacent         = 1;
            dev->bg_bytes_per_column = 1;
            break;

        case 7:
            if (dev->lang >= LANG_ESCP)
                break;
            dev->bg_h_density        = 144;
            dev->bg_v_density        = 72;
            dev->bg_adjacent         = 1;
            dev->bg_bytes_per_column = 1;
            break;

        case 32:
            if (dev->lang < LANG_ESCP)
                break;
            dev->bg_h_density        = 60;
            dev->bg_v_density        = 180;
            dev->bg_adjacent         = 1;
            dev->bg_bytes_per_column = 3;
            break;

        case 33:
            if (dev->lang < LANG_ESCP)
                break;
            dev->bg_h_density        = 120;
            dev->bg_v_density        = 180;
            dev->bg_adjacent         = 1;
            dev->bg_bytes_per_column = 3;
            break;

        case 38:
            if (dev->lang < LANG_ESCP)
                break;
            dev->bg_h_density        = 90;
            dev->bg_v_density        = 180;
            dev->bg_adjacent         = 1;
            dev->bg_bytes_per_column = 3;
            break;

        case 39:
            if (dev->lang < LANG_ESCP)
                break;
            dev->bg_h_density        = 180;
            dev->bg_v_density        = 180;
            dev->bg_adjacent         = 1;
            dev->bg_bytes_per_column = 3;
            break;

        case 40:
            if (dev->lang < LANG_ESCP)
                break;
            dev->bg_h_density        = 360;
            dev->bg_v_density        = 180;
            dev->bg_adjacent         = 0;
            dev->bg_bytes_per_column = 3;
            break;

        case 71:
            if (dev->lang < LANG_ESCP)
                break;
            dev->bg_h_density        = 180;
            dev->bg_v_density        = 360;
            dev->bg_adjacent         = 1;
            dev->bg_bytes_per_column = 6;
            break;

        case 72:
            if (dev->lang < LANG_ESCP)
                break;
            dev->bg_h_density        = 360;
            dev->bg_v_density        = 360;
            dev->bg_adjacent         = 0;
            dev->bg_bytes_per_column = 6;
            break;

        case 73:
            if (dev->lang < LANG_ESCP2)
                break;
            dev->bg_h_density        = 360;
            dev->bg_v_density        = 360;
            dev->bg_adjacent         = 1;
            dev->bg_bytes_per_column = 6;
            break;

        case 254:
            if (dev->lang >= LANG_ESCP)
                break;
            dev->bg_h_density        = 120;
            dev->bg_v_density        = 72;
            dev->bg_adjacent         = 1;
            dev->bg_bytes_per_column = 2;
            break;

        case 255:
            if (dev->lang >= LANG_ESCP)
                break;
            dev->bg_h_density        = 60;
            dev->bg_v_density        = 72;
            dev->bg_adjacent         = 1;
            dev->bg_bytes_per_column = 2;
            break;

        default:
            escp_log("ESC/P: Unsupported bit image density %d.\n", density);
            break;
    }
    for (uint8_t i = 0; i < dev->bg_bytes_per_column; ++i)
        dev->bg_previous[i] = 0;

    dev->bg_remaining_bytes = num_columns * dev->bg_bytes_per_column;
    dev->bg_bytes_read      = 0;
}

static void setup_raster(escp_t *dev);

/* This is the actual ESC/P interpreter. */
static int
process_char(escp_t *dev, uint8_t ch)
{
    double   new_x;
    double   new_y;
    double   move_to;
    double   unit_size;
    double   reverse;
    double   new_top;
    double   new_bottom;
    uint16_t rel_move;
    int16_t  i;

    escp_log("Esc_seen=%d, fss_seen=%d\n", dev->esc_seen, dev->fss_seen);
    /* Determine number of additional command params that are expected. */
    if (dev->esc_seen || dev->fss_seen) {
        dev->esc_pending = ch;
        if (dev->fss_seen)
            dev->esc_pending |= 0x800;
        dev->esc_seen = dev->fss_seen = false;
        dev->esc_parms_curr           = 0;

        escp_log("Command pending=%02x, font path=%s\n", dev->esc_pending, dev->fontpath);
        switch (dev->esc_pending) {
            case 0x02: // Undocumented
            case 0x0e: // Select double-width printing (one line) (ESC SO)
            case 0x0f: // Select condensed printing (ESC SI)
            case '#': // Cancel MSB control
            case '0': // Select 1/8-inch line spacing
            case '2': // Select 1/6-inch line spacing
            case '4': // Select italic font
            case '5': // Cancel italic font
            case '6': // Enable printing of upper control codes
            case '7': // Enable upper control codes
            case '<': // Unidirectional mode (one line)
            case '=': // Set MSB to 0
            case '>': // Set MSB to 1
            case '@': // Initialize printer
            case 'E': // Select bold font
            case 'F': // Cancel bold font
            case 'G': // Select double-strike printing
            case 'H': // Cancel double-strike printing
            case 'M': // Select 10.5-point, 12-cpi
            case 'O': // Cancel bottom margin
            case 'P': // Select 10.5-point, 10-cpi
            case 'T': // Cancel superscript/subscript printing
                dev->esc_parms_req = 0;
                break;
            case 'g': // Select 10.5-point, 15-cpi
                dev->esc_parms_req = 0;
                if (dev->lang == LANG_EX1000) {
                    dev->esc_pending = 0;
                    return 1;
                }
                break;
            case '1': // Select 7/72-inch line spacing
            case '8': // Disable paper-out detector
            case '9': // Enable paper-out detector
                dev->esc_parms_req = 0;
                if (dev->lang >= LANG_ESCP) {
                    dev->esc_pending = 0;
                    return 1;
                }
                break;
            case 0x0a: // Reverse line feed (IBM's ESC LF)
            case 0x0c: // Return to top of current page (IBM's ESC FF)
            case 0x834: // Select italic font (FS 4)    (= ESC 4)
            case 0x835: // Cancel italic font (FS 5)    (= ESC 5)
            case 0x846: // Select forward feed mode (FS F)
            case 0x852: // Select reverse feed mode (FS R)
                dev->esc_parms_req = 0;
                if (dev->lang < LANG_ESCP2) {
                    dev->esc_pending = 0;
                    return 1;
                }
                break;

            case 'h':  // Select double or quadruple size (IBM's)
            case '~':  // Select/Deselect slash zero (IBM's?)
            case 0x832: // Select 1/6-inch line spacing (FS 2)    (= ESC 2)
            case 0x833: // Set n/360-inch line spacing (FS 3)    (= ESC +)
            case 0x841: // Set n/60-inch line spacing (FS A)    (= ESC A)
            case 0x843: // Select LQ type style (FS C)    (= ESC k)
            case 0x845: // Select character width (FS E)
            case 0x849: // Select character table (FS I)    (= ESC t)
            case 0x853: // Select High Speed/High Density elite pitch (FS S)
            case 0x856: // Turn double-height printing on/off (FS V)    (= ESC w)
                if (dev->lang < LANG_ESCP2) {
                    dev->esc_parms_req = 0;
                    dev->esc_pending = 0;
                    return 1;
                }
            case '+':  // Set n/360-inch line spacing
                if (dev->lang < LANG_ESCP) {
                    dev->esc_parms_req = 0;
                    dev->esc_pending = 0;
                    return 1;
                }
            case 'w':  // Turn double-height printing on/off
                if (dev->lang == LANG_EX1000) {
                    dev->esc_parms_req = 0;
                    dev->esc_pending = 0;
                    return 1;
                }
            case 0x19:  // Control paper loading/ejecting (ESC EM)
            case ' ':  // Set intercharacter space
            case '!':  // Master select
            case '-':  // Turn underline on/off
            case '/':  // Select vertical tab channel
            case '3':  // Set n/180-inch line spacing
            case 'A':  // Set n/60-inch line spacing
            case 'C':  // Set page length in lines
            case 'I':  // Select character type and print pitch
            case 'J':  // Advance print position vertically
            case 'N':  // Set bottom margin
            case 'Q':  // Set right margin
            case 'R':  // Select an international character set
            case 'S':  // Select superscript/subscript printing
            case 'U':  // Turn unidirectional mode on/off
            case 'W':  // Turn double-width printing on/off
            case 'a':  // Select justification
            case 'k':  // Select typeface
            case 'l':  // Set left margin
            case 'p':  // Turn proportional mode on/off
            case 'r':  // Select printing color
            case 's':  // Select low-speed mode
            case 't':  // Select character table
            case 'x':  // Select LQ or draft
                dev->esc_parms_req = 1;
                break;
            case 'f':  // Absolute horizontal tab in columns
                if (dev->lang != LANG_9PIN) {
                    dev->esc_parms_req = 0;
                    dev->esc_pending = 0;
                    return 1;
                }
                dev->esc_parms_req = 1;
                break;
            case 'i':  // Immediate print
            case 'j':  // Reverse paper feed
                if (dev->lang != LANG_EX1000) {
                    dev->esc_parms_req = 0;
                    dev->esc_pending = 0;
                    return 1;
                }
                dev->esc_parms_req = 1;
                break;

            case 'c':  // Set horizontal motion index (HMI)
                if (dev->lang < LANG_ESCP2) {
                    dev->esc_parms_req = 0;
                    dev->esc_pending = 0;
                    return 1;
                }
            case '$':  // Set absolute horizontal print position
            case '?':  // Reassign bit-image mode
            case 'K':  // Select 60-dpi graphics
            case 'L':  // Select 120-dpi graphics
            case 'Y':  // Select 120-dpi, double-speed graphics
            case 'Z':  // Select 240-dpi graphics
            case '\\':  // Set relative horizontal print position
            case 0x85a: // Print 24-bit hex-density graphics (FS Z)
                dev->esc_parms_req = 2;
                break;
            case 'e':  // Set vertical tab stops every n lines
                if (dev->lang != LANG_9PIN) {
                    dev->esc_parms_req = 0;
                    dev->esc_pending = 0;
                    return 1;
                }
                dev->esc_parms_req = 2;
                break;

            case 'X': // Select font by pitch and point
                if (dev->lang < LANG_ESCP2) {
                    dev->esc_parms_req = 0;
                    dev->esc_pending = 0;
                    return 1;
                }
            case '^': /* 9-pin ESC/P: Select 60/120-dpi, 9-bit graphics
                         IBM: Enable printing of all character codes on next character */
                if (dev->lang <= LANG_9PIN)
                    dev->esc_parms_req = 3;
                else {
                    dev->esc_parms_req = 0;
                    if (dev->lang == LANG_ESCP)
                        dev->esc_pending = 0;
                }
                break;
            case '*': // Select bit image
                dev->esc_parms_req = 3;
                break;

            case '[': // Select character height, width, line spacing (IBM's)
                if (dev->lang < LANG_ESCP2) {
                    dev->esc_parms_req = 0;
                    dev->esc_pending = 0;
                    return 1;
                }
                dev->esc_parms_req = 7;
                break;

            case 'b': // Set vertical tabs in VFU channels
            case 'B': // Set vertical tabs
                dev->num_vertical_tabs = 0;
                return 1;

            case 'D': // Set horizontal tabs
                dev->num_horizontal_tabs = 0;
                return 1;

            case '%': // Select user-defined set
            case '&': // Define user-defined characters
            case ':': // Copy ROM to RAM
                escp_log("ESC/P: User-defined characters not supported (0x%02x).\n", dev->esc_pending);
                return 1;

            case '(': // Two bytes sequence
                if (dev->lang == LANG_EX1000) {
                    dev->esc_parms_req = 0;
                    dev->esc_pending = 0;
                }
                /* return and wait for second ESC byte */
                return 1;

            case '.':
                /* ★86Box stops the emulator here ("not implemented").  ESC . is
                 * how ESC/P 2 drivers send graphics — Windows' LQ-570+ / Stylus
                 * drivers among them — so it is implemented: setup_raster(). */
                if (dev->lang >= LANG_ESCP2) {
                    dev->esc_parms_req = 6;
                    break;
                }
                dev->esc_parms_req = 0;
                dev->esc_pending = 0;
                return 1;

            default:
                escp_log("ESC/P: Unknown command ESC %c (0x%02x). Unable to skip parameters.\n",
                         dev->esc_pending >= 0x20 ? dev->esc_pending : '?', dev->esc_pending);
                dev->esc_parms_req = 0;
                dev->esc_pending   = 0;
                return 1;
        }

        if (dev->esc_parms_req > 0) {
            /* return and wait for parameters to appear */
            return 1;
        }
    }

    /* parameter checking for the 2-byte ESC/P2 commands */
    if (dev->esc_pending == '(') {
        dev->esc_pending = 0x0200 + ch;

        escp_log("Two-byte command pending=%03x, font path=%s\n", dev->esc_pending, dev->fontpath);
        switch (dev->esc_pending) {
            case 0x025e: // Print data as characters (ESC (^)
                if (dev->lang < LANG_ESCP2)
            default:
                /* ESC ( commands are always followed by a "number of parameters" word parameter */
                    dev->esc_pending = 0x101; /* dummy value to be checked later */
            case 0x0242: // Bar code setup and print (ESC (B)
                dev->esc_parms_req = 2;
                break;

            case 0x0255: // Set unit (ESC (U)
                if (dev->lang < LANG_ESCP2) {
                    dev->esc_parms_req = 2;
                    dev->esc_pending = 0x101;
                    break;
                }
                dev->esc_parms_req = 3;
                break;

            case 0x0243: // Set page length in defined unit (ESC (C)
            case 0x0256: // Set absolute vertical print position (ESC (V)
            case 0x0276: // Set relative vertical print position (ESC (v)
                if (dev->lang < LANG_ESCP2) {
                    dev->esc_parms_req = 2;
                    dev->esc_pending = 0x101;
                    break;
                }
                dev->esc_parms_req = 4;
                break;

            case 0x022d: // Select line/score (ESC (-)
                if (dev->lang == LANG_9PIN) {
                    dev->esc_parms_req = 2;
                    dev->esc_pending = 0x101;
                    break;
                }
            case 0x0228: // Assign character table (ESC (t)
                dev->esc_parms_req = 5;
                break;

            case 0x0263: // Set page format (ESC (c)
                if (dev->lang < LANG_ESCP2) {
                    dev->esc_parms_req = 2;
                    dev->esc_pending = 0x101;
                    break;
                }
                dev->esc_parms_req = 6;
                break;
        }

        // Wait for more parameters.
        return 1;
    }

    /* Ignore VFU channel setting. */
    if (dev->esc_pending == 'b') {
        dev->esc_pending = 'B';
        return 1;
    }

    /* Collect vertical tabs. */
    if (dev->esc_pending == 'B') {
        /* check if we're done */
        if ((ch == 0) || (dev->num_vertical_tabs > 0 && dev->vertical_tabs[dev->num_vertical_tabs - 1] > (double) ch * dev->linespacing)) {
            dev->esc_pending = 0;
        } else {
            if (dev->num_vertical_tabs >= 0 && dev->num_vertical_tabs < 16)
                dev->vertical_tabs[dev->num_vertical_tabs++] = (double) ch * dev->linespacing;
        }
    }

    /* Collect horizontal tabs. */
    if (dev->esc_pending == 'D') {
        /* check if we're done... */
        if ((ch == 0) || (dev->num_horizontal_tabs > 0 && dev->horizontal_tabs[dev->num_horizontal_tabs - 1] > (double) ch * (1.0 / dev->cpi))) {
            dev->esc_pending = 0;
        } else {
            if (dev->num_horizontal_tabs < 32)
                dev->horizontal_tabs[dev->num_horizontal_tabs++] = (double) ch * (1.0 / dev->cpi);
        }
    }

    /* Check if we're still collecting parameters for the current command. */
    if (dev->esc_parms_curr < dev->esc_parms_req) {
        /* store current parameter */
        dev->esc_parms[dev->esc_parms_curr++] = ch;

        /* do we still need to continue collecting parameters? */
        if (dev->esc_parms_curr < dev->esc_parms_req)
            return 1;
    }

    /* Handle the pending ESC command. */
    if (dev->esc_pending != 0) {
        switch (dev->esc_pending) {
            case 0x02: /* undocumented; ignore */
                break;

            case 0x0e: /* select double-width (one line) (ESC SO) */
                if (!dev->multipoint_mode) {
                    dev->hmi = -1;
                    dev->font_style |= STYLE_DOUBLEWIDTHONELINE;
                    update_font(dev);
                }
                break;

            case 0x0f: /* select condensed printing (ESC SI) */
                if (!dev->multipoint_mode && (dev->cpi != 15.0)) {
                    dev->hmi = -1;
                    dev->font_style |= STYLE_CONDENSED;
                    update_font(dev);
                }
                break;

            case 0x19: /* control paper loading/ejecting (ESC EM) */
                       /* We are not really loading paper, so most
                        * commands can be ignored */
                if (dev->esc_parms[0] == 'R')
                    new_page(dev, 1, 0);

                break;
            case 0x20: /* set intercharacter space (ESC SP) */
                if (!dev->multipoint_mode) {
                    dev->extra_intra_space = (double) dev->esc_parms[0] / (dev->print_quality == QUALITY_DRAFT ? 120.0 : 180.0);
                    dev->hmi               = -1;
                    update_font(dev);
                }
                break;

            case '!': /* master select */
                dev->cpi = (dev->esc_parms[0]) & 0x01 ? 12.0 : 10.0;

                /* Reset first seven style bits (starting from two as CPI had one). */
                dev->font_style &= 0xFF01;
                dev->font_style |= dev->esc_parms[0];
                if (dev->esc_parms[0] & 0x80)
                    dev->font_score = SCORE_SINGLE;

                dev->hmi             = -1;
                dev->multipoint_mode = 0;
                update_font(dev);
                break;

            case '#': /* cancel MSB control */
                dev->msb = 255;
                break;

            case '$': /* set abs horizontal print position */
                unit_size = dev->defined_unit;
                if (unit_size < 0)
                    unit_size = 60.0;

                new_x = dev->left_margin + ((double) PARAM16(0) / unit_size);
                if (new_x <= dev->right_margin)
                    dev->curr_x = new_x;
                break;

            case 0x85a: /* Print 24-bit hex-density graphics (FS Z) */
                setup_bit_image(dev, 40, PARAM16(0));
                break;

            case '*': /* select bit image */
                setup_bit_image(dev, dev->esc_parms[0], PARAM16(1));
                break;

            case '.': /* print raster graphics (ESC .) */
                setup_raster(dev);
                break;

            case 0x833: /* Set n/360-inch line spacing (FS 3) */
            case '+':  /* set n/360-inch line spacing */
                dev->linespacing = (double) dev->esc_parms[0] / 360.0;
                break;

            case 0x2d: /* turn underline on/off (ESC -) */
                if (dev->esc_parms[0] == 0 || dev->esc_parms[0] == '0')
                    dev->font_style &= ~STYLE_UNDERLINE;
                if (dev->esc_parms[0] == 1 || dev->esc_parms[0] == '1') {
                    dev->font_style |= STYLE_UNDERLINE;
                    dev->font_score = SCORE_SINGLE;
                }
                update_font(dev);
                break;

            case '/': /* select vertical tab channel */
                /* Ignore */
                break;

            case '0': /* select 1/8-inch line spacing */
                dev->linespacing = 1.0 / 8.0;
                break;

            case '1': /* select 7/72-inch line spacing */
                dev->linespacing = 7.0 / 72.0;
                break;

            case '2': /* select 1/6-inch line spacing */
                dev->linespacing = 1.0 / 6.0;
                break;

            case '3': /* set n/180 or n/216-inch line spacing */
                dev->linespacing = (double) dev->esc_parms[0] / (dev->lang >= LANG_ESCP ? 180.0 : 216.0);
                break;

            case '4': /* select italic font */
                dev->font_style |= STYLE_ITALICS;
                update_font(dev);
                break;

            case '5': /* cancel italic font */
                dev->font_style &= ~STYLE_ITALICS;
                update_font(dev);
                break;

            case '6': /* enable printing of upper control codes */
                dev->print_upper_control = 1;
                break;

            case '7': /* enable upper control codes */
                dev->print_upper_control = 0;
                break;

            case '8': // disable
            case '9': // enable  paper-out sensor
                // We don't have real paper, ignore.

            case '<': /* unidirectional mode (one line) */
                       /* We don't have a print head, so just
                        * ignore this. */
                break;

            case '=': /* set MSB to 0 */
                dev->msb = 0;
                break;

            case '>': /* set MSB to 1 */
                dev->msb = 1;
                break;

            case '?': /* reassign bit-image mode */
                if ((dev->esc_parms[1] == 3 || dev->esc_parms[1] == 5) && dev->lang >= LANG_ESCP)
                    break;
                if (dev->esc_parms[1] > 7) {
                    if (dev->lang < LANG_ESCP)
                        break;
                    if (dev->esc_parms[1] > 40 && dev->lang < LANG_ESCP2)
                        break;
                }
                if (dev->esc_parms[0] == 'K')
                    dev->density_k = dev->esc_parms[1];
                if (dev->esc_parms[0] == 'L')
                    dev->density_l = dev->esc_parms[1];
                if (dev->esc_parms[0] == 'Y')
                    dev->density_y = dev->esc_parms[1];
                if (dev->esc_parms[0] == 'Z')
                    dev->density_z = dev->esc_parms[1];
                break;

            case '@': /* initialize printer */
                reset_printer(dev);
                break;

            case 'A': /* set n/60 or n/72-inch line spacing */
            case 0x841: // FS A
                dev->linespacing = (double) dev->esc_parms[0] / (dev->lang >= LANG_ESCP ? 60.0 : 72.0);
                break;

            case 'C': /* set page length in lines */
                if (dev->esc_parms[0] != 0) {
                    dev->page_height = dev->bottom_margin = (double) dev->esc_parms[0] * dev->linespacing;
                } else { /* == 0 => Set page length in inches */
                    dev->esc_parms_req  = 1;
                    dev->esc_parms_curr = 0;
                    dev->esc_pending    = 0x100; /* dummy value for later */
                    return 1;
                }
                break;

            case 'E': /* select bold font */
                dev->font_style |= STYLE_BOLD;
                update_font(dev);
                break;

            case 'F': /* cancel bold font */
                dev->font_style &= ~STYLE_BOLD;
                update_font(dev);
                break;

            case 'G': /* select double-strike printing */
                dev->font_style |= STYLE_DOUBLESTRIKE;
                break;

            case 'H': /* cancel double-strike printing */
                dev->font_style &= ~STYLE_DOUBLESTRIKE;
                break;

            case 'J': /* advance print pos vertically */
                dev->curr_y += ((double) dev->esc_parms[0] / (dev->lang >= LANG_ESCP ? 180.0 : 216.0));
                if (dev->curr_y > dev->bottom_margin)
                    new_page(dev, 1, 0);
                break;

            case 'K': /* select 60-dpi graphics */
                setup_bit_image(dev, dev->density_k, PARAM16(0));
                break;

            case 'L': /* select 120-dpi graphics */
                setup_bit_image(dev, dev->density_l, PARAM16(0));
                break;

            case 'M': /* select 10.5-point, 12-cpi */
                dev->cpi             = 12.0;
                dev->hmi             = -1;
                dev->multipoint_mode = 0;
                update_font(dev);
                break;

            case 'N': /* set bottom margin */
                dev->top_margin    = 0.0;
                dev->bottom_margin = (double) dev->esc_parms[0] * dev->linespacing;
                break;

            case 'O': /* cancel bottom (and top) margin */
                dev->top_margin    = 0.0;
                dev->bottom_margin = dev->page_height;
                break;

            case 'P': /* select 10.5-point, 10-cpi */
                dev->cpi             = 10.0;
                dev->hmi             = -1;
                dev->multipoint_mode = 0;
                update_font(dev);
                break;

            case 'Q': /* set right margin */
                dev->right_margin = ((double) dev->esc_parms[0] - 1.0) / dev->cpi;
                break;

            case 'R': /* select an intl character set */
                if ((dev->esc_parms[0] <= 13) || (dev->esc_parms[0] == 64)) {
                    if (dev->esc_parms[0] == 64)
                        dev->esc_parms[0] = 14;

                    dev->curr_cpmap[0x23] = intCharSets[dev->esc_parms[0]][0];
                    dev->curr_cpmap[0x24] = intCharSets[dev->esc_parms[0]][1];
                    dev->curr_cpmap[0x40] = intCharSets[dev->esc_parms[0]][2];
                    dev->curr_cpmap[0x5b] = intCharSets[dev->esc_parms[0]][3];
                    dev->curr_cpmap[0x5c] = intCharSets[dev->esc_parms[0]][4];
                    dev->curr_cpmap[0x5d] = intCharSets[dev->esc_parms[0]][5];
                    dev->curr_cpmap[0x5e] = intCharSets[dev->esc_parms[0]][6];
                    dev->curr_cpmap[0x60] = intCharSets[dev->esc_parms[0]][7];
                    dev->curr_cpmap[0x7b] = intCharSets[dev->esc_parms[0]][8];
                    dev->curr_cpmap[0x7c] = intCharSets[dev->esc_parms[0]][9];
                    dev->curr_cpmap[0x7d] = intCharSets[dev->esc_parms[0]][10];
                    dev->curr_cpmap[0x7e] = intCharSets[dev->esc_parms[0]][11];
                }
                break;

            case 'S': /* select superscript/subscript printing */
                if ((dev->esc_parms[0] == 0) || (dev->esc_parms[0] == '0'))
                    dev->font_style |= STYLE_SUBSCRIPT;
                if ((dev->esc_parms[0] == 1) || (dev->esc_parms[1] == '1'))
                    dev->font_style |= STYLE_SUPERSCRIPT;
                update_font(dev);
                break;

            case 'T': /* cancel superscript/subscript printing */
                dev->font_style &= ~(STYLE_SUPERSCRIPT | STYLE_SUBSCRIPT);
                update_font(dev);
                break;

            case 'U': /* turn unidirectional mode on/off */
                /* We don't have a print head, so just ignore this. */
                break;

            case 'W': /* turn double-width printing on/off */
                if (!dev->multipoint_mode) {
                    dev->hmi = -1;
                    if ((dev->esc_parms[0] == 0) || (dev->esc_parms[0] == '0'))
                        dev->font_style &= ~STYLE_DOUBLEWIDTH;
                    if ((dev->esc_parms[0] == 1) || (dev->esc_parms[0] == '1'))
                        dev->font_style |= STYLE_DOUBLEWIDTH;
                    update_font(dev);
                }
                break;

            case 'X': /* select font by pitch and point */
                dev->multipoint_mode = 1;
                /* Copy currently non-multipoint CPI if no value was set so far. */
                if (dev->multipoint_cpi == 0.0) {
                    dev->multipoint_cpi = dev->cpi;
                }
                if (dev->esc_parms[0] > 0) { /* set CPI */
                    if (dev->esc_parms[0] == 1) {
                        /* Proportional spacing. */
                        dev->font_style |= STYLE_PROP;
                    } else if (dev->esc_parms[0] >= 5)
                        dev->multipoint_cpi = 360.0 / (double) dev->esc_parms[0];
                }
                if (dev->multipoint_size == 0.0)
                    dev->multipoint_size = 10.5;
                if (PARAM16(1) > 0) {
                    /* set points */
                    dev->multipoint_size = ((double) PARAM16(1)) / 2.0;
                }
                update_font(dev);
                break;

            case 'Y': /* select 120-dpi, double-speed graphics */
                setup_bit_image(dev, dev->density_y, PARAM16(0));
                break;

            case 'Z': /* select 240-dpi graphics */
                setup_bit_image(dev, dev->density_z, PARAM16(0));
                break;

            case '\\': /* set relative horizontal print pos */
                rel_move  = PARAM16(0);
                unit_size = dev->defined_unit;
                if (unit_size < 0)
                    unit_size = (dev->print_quality == QUALITY_DRAFT || dev->lang < LANG_ESCP) ? 120.0 : 180.0;
                if (dev->curr_x + ((double) rel_move / unit_size) < dev->right_margin)
                    dev->curr_x += ((double) rel_move / unit_size);
                break;

            case '^': // Select 60/120-dpi, 9-pin graphics)
                setup_bit_image(dev, 255 - dev->esc_parms[0], PARAM16(0));
                break;

            case 'a': /* select justification */
                /* Ignore. */
                break;

            case 'c': /* set horizontal motion index (HMI) */
                dev->hmi               = (double) PARAM16(0) / 360.0;
                dev->extra_intra_space = 0.0;
                break;

            case 'g': /* select 10.5-point, 15-cpi */
                dev->cpi             = 15;
                dev->hmi             = -1;
                dev->multipoint_mode = 0;
                update_font(dev);
                break;

            case 0x846: // Select forward feed mode (FS F) - set reverse not implemented yet
                if (dev->linespacing < 0)
                    dev->linespacing *= -1;
                break;

            case 'j': // Reverse paper feed (ESC j)
                reverse = dev->curr_y - (double) PARAM16(0) / (double) 216.0;
                if (reverse < dev->left_margin)
                    dev->curr_y = dev->left_margin;
                else
                    dev->curr_y = reverse;
                break;

            case 'k': /* select typeface */
                if ((dev->esc_parms[0] <= 11) || (dev->esc_parms[0] == 30) ||
                    (dev->esc_parms[0] == 31))
                    dev->lq_typeface = dev->esc_parms[0];
                update_font(dev);
                break;

            case 'l': /* set left margin */
                dev->left_margin = ((double) dev->esc_parms[0] - 1.0) / dev->cpi;
                if (dev->curr_x < dev->left_margin)
                    dev->curr_x = dev->left_margin;
                break;

            case 'p': /* Turn proportional mode on/off */
                if ((dev->esc_parms[0] == 0) || (dev->esc_parms[0] == '0'))
                    dev->font_style &= ~STYLE_PROP;
                if ((dev->esc_parms[0] == 1) || (dev->esc_parms[0] == '1')) {
                    dev->font_style |= STYLE_PROP;
                    dev->print_quality = QUALITY_LQ;
                }
                dev->multipoint_mode = 0;
                dev->hmi             = -1;
                update_font(dev);
                break;

            case 'r': /* select printing color */
                if (dev->esc_parms[0] == 0 || dev->esc_parms[0] > 6)
                    dev->color = COLOR_BLACK;
                else
                    dev->color = dev->esc_parms[0] << 5;
                break;

            case 's': /* select low-speed mode */
                /* Ignore. */
                break;

            case 't':  /* select character table */
            case 0x849: /* Select character table (FS I) */
                if (dev->esc_parms[0] < 4) {
                    dev->curr_char_table = dev->esc_parms[0];
                } else if ((dev->esc_parms[0] >= '0') && (dev->esc_parms[0] <= '3')) {
                    dev->curr_char_table = dev->esc_parms[0] - '0';
                }
                init_codepage(dev, dev->char_tables[dev->curr_char_table]);
                update_font(dev);
                break;

            case 'w': /* turn double-height printing on/off */
                if (!dev->multipoint_mode) {
                    if ((dev->esc_parms[0] == 0) || (dev->esc_parms[0] == '0'))
                        dev->font_style &= ~STYLE_DOUBLEHEIGHT;
                    if ((dev->esc_parms[0] == 1) || (dev->esc_parms[0] == '1'))
                        dev->font_style |= STYLE_DOUBLEHEIGHT;
                    update_font(dev);
                }
                break;

            case 'x': /* select LQ or draft */
                if ((dev->esc_parms[0] == 0) || (dev->esc_parms[0] == '0')) {
                    dev->print_quality = QUALITY_DRAFT;
                    dev->font_style |= STYLE_CONDENSED;
                }
                if ((dev->esc_parms[0] == 1) || (dev->esc_parms[0] == '1')) {
                    dev->print_quality = QUALITY_LQ;
                    dev->font_style &= ~STYLE_CONDENSED;
                }
                dev->hmi = -1;
                update_font(dev);
                break;

            /* Our special command markers. */
            case 0x0100: /* set page length in inches (ESC C NUL) */
                dev->page_height   = (double) dev->esc_parms[0];
                dev->bottom_margin = dev->page_height;
                dev->top_margin    = 0.0;
                break;

            case 0x0101: /* skip unsupported ESC ( command */
                dev->esc_parms_req  = PARAM16(0);
                dev->esc_parms_curr = 0;
                break;

            /* Extended ESC ( <x> commands */
            case 0x0228: /* assign character table (ESC (t) */
            case 0x0274:
                if (dev->esc_parms[2] < 4 && dev->esc_parms[3] < 16) {
                    dev->char_tables[dev->esc_parms[2]] = codepages[dev->esc_parms[3]];
                    if (dev->esc_parms[2] == dev->curr_char_table)
                        init_codepage(dev, dev->char_tables[dev->curr_char_table]);
                }
                break;

            case 0x022d: /* select line/score (ESC (-)  */
                dev->font_style &= ~(STYLE_UNDERLINE | STYLE_STRIKETHROUGH | STYLE_OVERSCORE);
                dev->font_score = dev->esc_parms[4];
                if (dev->font_score) {
                    if (dev->esc_parms[3] == 1)
                        dev->font_style |= STYLE_UNDERLINE;
                    if (dev->esc_parms[3] == 2)
                        dev->font_style |= STYLE_STRIKETHROUGH;
                    if (dev->esc_parms[3] == 3)
                        dev->font_style |= STYLE_OVERSCORE;
                }
                update_font(dev);
                break;

            case 0x0242: /* bar code setup and print (ESC (B) */
                // ERRLOG("ESC/P: Barcode printing not supported.\n");

                /* Find out how many bytes to skip. */
                dev->esc_parms_req  = PARAM16(0);
                dev->esc_parms_curr = 0;
                break;

            /* ★Units.  defined_unit holds units PER INCH (ESC ( U m: a unit is
             * m/3600 inch, so 3600/m of them per inch), and '$' / '\\' divide by
             * it — but 86Box (and the DOSBox code it came from) MULTIPLIED by it
             * in ESC ( C / V / v / c, so a driver's «move down 360/360 inch»
             * landed 129600 inches away and ejected the sheet: every Windows
             * ESC/P 2 page came out as a run of near-empty pages.  These four
             * divide, and without an ESC ( U take ESC/P 2's default 1/360 inch. */
            case 0x0243: /* set page length in defined unit (ESC (C) */
                unit_size = dev->defined_unit > 0.0 ? dev->defined_unit : 360.0;
                if (PARAM16(2)) {
                    dev->page_height = dev->bottom_margin = (double) PARAM16(2) / unit_size;
                    dev->top_margin                       = 0.0;
                }
                break;

            case 0x0255: /* set unit (ESC (U) */
                dev->defined_unit = 3600.0 / (double) dev->esc_parms[2];
                break;

            case 0x0256: /* set abse vertical print pos (ESC (V) */
                unit_size = dev->defined_unit;
                if (unit_size < 0)
                    unit_size = 360.0;
                new_y = dev->top_margin + (double) PARAM16(2) / unit_size;
                if (new_y > dev->bottom_margin)
                    new_page(dev, 1, 0);
                else
                    dev->curr_y = new_y;
                break;

            case 0x025e: /* print data as characters (ESC (^) */
                dev->print_everything_count = PARAM16(0);
                break;

            case 0x0263: /* set page format (ESC (c) */
                {
                    unit_size  = dev->defined_unit > 0.0 ? dev->defined_unit : 360.0;
                    new_top    = (double) PARAM16(2) / unit_size;
                    new_bottom = (double) PARAM16(4) / unit_size;
                    if (new_top >= new_bottom)
                        break;
                    if (new_top < dev->page_height)
                        dev->top_margin = new_top;
                    if (new_bottom < dev->page_height)
                        dev->bottom_margin = new_bottom;
                    if (dev->top_margin > dev->curr_y)
                        dev->curr_y = dev->top_margin;
                }
                break;

            case 0x0276: /* set relative vertical print pos (ESC (v) */
                {
                    unit_size = dev->defined_unit;
                    if (unit_size < 0.0)
                        unit_size = 360.0;
                    new_y = dev->curr_y + (double) ((int16_t) PARAM16(2)) / unit_size;
                    if (new_y > dev->top_margin) {
                        if (new_y > dev->bottom_margin)
                            new_page(dev, 1, 0);
                        else
                            dev->curr_y = new_y;
                    }
                }
                break;

            default:
                break;
        }

        dev->esc_pending = 0;
        return 1;
    }

    escp_log("CH=%02x\n", ch);

    /* Now handle the "regular" control characters. */
    switch (ch) {
        case 0x00:
            return 1;

        case 0x07: /* Beeper (BEL) */
            /* TODO: beep? */
            return 1;

        case 0x08: /* Backspace (BS) */
            new_x = dev->curr_x - (1.0 / dev->actual_cpi);
            if (dev->hmi > 0)
                new_x = dev->curr_x - dev->hmi;
            if (new_x >= dev->left_margin)
                dev->curr_x = new_x;
            return 1;

        case 0x09: /* Tab horizontally (HT) */
            /* Find tab right to current pos. */
            move_to = -1.0;
            for (i = 0; i < dev->num_horizontal_tabs; i++) {
                if (dev->horizontal_tabs[i] > dev->curr_x)
                    move_to = dev->horizontal_tabs[i];
            }

            /* Nothing found or out of page bounds => Ignore. */
            if (move_to > 0.0 && move_to < dev->right_margin)
                dev->curr_x = move_to;

            return 1;

        case 0x0b: /* Tab vertically (VT) */
            if (dev->num_vertical_tabs == 0) {
                /* All tabs cleared? => Act like CR */
                dev->curr_x = dev->left_margin;
            } else if (dev->num_vertical_tabs < 0) {
                /* No tabs set since reset => Act like LF */
                dev->curr_x = dev->left_margin;
                dev->curr_y += dev->linespacing;
                if (dev->curr_y > dev->bottom_margin)
                    new_page(dev, 1, 0);
            } else {
                /* Find tab below current pos. */
                move_to = -1;
                for (i = 0; i < dev->num_vertical_tabs; i++) {
                    if (dev->vertical_tabs[i] > dev->curr_y)
                        move_to = dev->vertical_tabs[i];
                }

                /* Nothing found => Act like FF. */
                if (move_to > dev->bottom_margin || move_to < 0)
                    new_page(dev, 1, 0);
                else
                    dev->curr_y = move_to;
            }

            if (dev->font_style & STYLE_DOUBLEWIDTHONELINE) {
                dev->font_style &= ~STYLE_DOUBLEWIDTHONELINE;
                update_font(dev);
            }
            return 1;

        case 0x0c: /* Form feed (FF) */
            if (dev->font_style & STYLE_DOUBLEWIDTHONELINE) {
                dev->font_style &= ~STYLE_DOUBLEWIDTHONELINE;
                update_font(dev);
            }
            new_page(dev, 1, 1);
            return 1;

        case 0x0d: /* Carriage Return (CR) */
            dev->curr_x = dev->left_margin;
            if (!dev->autofeed && !dev->auto_lf)
                return 1;
            fallthrough;

        case 0x0a: /* Line feed */
            if (dev->font_style & STYLE_DOUBLEWIDTHONELINE) {
                dev->font_style &= ~STYLE_DOUBLEWIDTHONELINE;
                update_font(dev);
            }
            dev->curr_x = dev->left_margin;
            dev->curr_y += dev->linespacing;
            if ((dev->curr_y + 0.0001f) > dev->bottom_margin)
                new_page(dev, 1, 0);
            return 1;

        case 0x0e: /* select Real64-width printing (one line) (SO) */
            if (!dev->multipoint_mode) {
                dev->hmi = -1;
                dev->font_style |= STYLE_DOUBLEWIDTHONELINE;
                update_font(dev);
            }
            return 1;

        case 0x0f: /* select condensed printing (SI) */
            if (!dev->multipoint_mode) {
                dev->hmi = -1;
                dev->font_style |= STYLE_CONDENSED;
                update_font(dev);
            }
            return 1;

        case 0x11: /* select printer (DC1) */
            dev->dc1_selected = true;
            return 1;

        case 0x12: /* cancel condensed printing (DC2) */
            dev->hmi = -1;
            dev->font_style &= ~STYLE_CONDENSED;
            update_font(dev);
            return 1;

        case 0x13: /* deselect printer (DC3) */
            dev->dc1_selected = false;
            return 1;

        case 0x14: /* cancel double-width printing (one line) (DC4) */
            dev->hmi = -1;
            dev->font_style &= ~STYLE_DOUBLEWIDTHONELINE;
            update_font(dev);
            return 1;

        case 0x18: /* cancel line (CAN) */
            return 1;

        case 0x1b: /* ESC */
            dev->esc_seen = true;
            return 1;

        case 0x1c: /* FS (IBM Proprinter II)
                      TODO: Make an IBM printer. */
            if (dev->lang == LANG_ESCP2) {
                dev->fss_seen = true;
                return 1;
            }

        default:
            /* This is a printable character -> print it. */
            return 0;
    }
}

/* TODO: This can be optimized quite a bit... I'm just too lazy right now ;-) */
static void
blit_glyph(escp_t *dev, unsigned destx, unsigned desty, int8_t add)
{
    const FT_Bitmap *bitmap = &dev->fontface->glyph->bitmap;
    uint8_t          src;
    uint8_t         *dst;

    /* check if freetype is available */
    if (!ft_lib)
        return;

    for (unsigned int y = 0; y < bitmap->rows; y++) {
        for (unsigned int x = 0; x < bitmap->width; x++) {
            src = *(bitmap->buffer + x + y * bitmap->pitch);
            /* ignore background, and respect page size */
            if (src > 0 && (destx + x < (unsigned) dev->page->w) && (desty + y < (unsigned) dev->page->h)) {
                dst = (uint8_t *) dev->page->pixels + (x + destx) + (y + desty) * dev->page->pitch;
                src >>= 3;

                if (add) {
                    if (((*dst) & 0x1f) + src > 31)
                        *dst |= (dev->color | 0x1f);
                    else {
                        *dst += src;
                        *dst |= dev->color;
                    }
                } else
                    *dst = src | dev->color;
            }
        }
    }
}

/* Draw anti-aliased line. */
static void
draw_hline(escp_t *dev, unsigned from_x, unsigned to_x, unsigned y, int8_t broken)
{
    unsigned breakmod = dev->dpi / 15;
    unsigned gapstart = (breakmod * 4) / 5;

    for (unsigned int x = from_x; x <= to_x; x++) {
        /* Skip parts if broken line or going over the border. */
        if ((!broken || (x % breakmod <= gapstart)) && (x < dev->page->w)) {
            if (y > 0 && (y - 1) < dev->page->h)
                *((uint8_t *) dev->page->pixels + x + (y - 1) * (unsigned) dev->page->pitch) = 240;
            if (y < dev->page->h)
                *((uint8_t *) dev->page->pixels + x + y * (unsigned) dev->page->pitch) = !broken ? 255 : 240;
            if (y + 1 < dev->page->h)
                *((uint8_t *) dev->page->pixels + x + (y + 1) * (unsigned) dev->page->pitch) = 240;
        }
    }
}

/* ESC . c v h m nL nH — OURS (86Box has none).  Epson ESC/P 2 raster graphics:
 * m rows of n dots, a dot v/3600 inch tall and h/3600 inch wide, rows of
 * (n+7)/8 bytes, MSB = leftmost dot.  c = 0 raw, 1 run-length: a counter byte
 * 0..127 = that many + 1 literal bytes follow, 128..255 = the next byte
 * repeated 257 - counter times; runs may cross rows.  The band starts at the
 * print position, which moves right by n dots afterwards and not down — the
 * driver moves the paper itself (ESC ( v).  c = 2 (TIFF, Stylus Color only)
 * is a command stream of its own and is not decoded. */
static void
setup_raster(escp_t *dev)
{
    const uint8_t  c = dev->esc_parms[0], v = dev->esc_parms[1], h = dev->esc_parms[2];
    const uint8_t  m = dev->esc_parms[3];
    const uint16_t n = PARAM16(4);

    if (c > 1 || !v || !h || !m || !n) {
        serial_printf("[PRT] ESC . c=%u v=%u h=%u m=%u n=%u not supported — band skipped\n",
                      (UINT64) c, (UINT64) v, (UINT64) h, (UINT64) m, (UINT64) n);
        return;
    }
    dev->rg_rle  = c;
    dev->rg_run  = 0;
    dev->rg_cols = n;
    dev->rg_bpr  = (n + 7) / 8;
    dev->rg_pos  = 0;
    dev->rg_left = (uint32_t) m * dev->rg_bpr;
    dev->rg_dx   = h / 3600.0;
    dev->rg_dy   = v / 3600.0;
    dev->rg_x0   = dev->curr_x;
}

static void
raster_put(escp_t *dev, uint8_t b)
{
    const uint32_t row = dev->rg_pos / dev->rg_bpr, col0 = (dev->rg_pos % dev->rg_bpr) * 8;
    dev->rg_pos++;
    dev->rg_left--;

    if (b) {
        const unsigned w = (unsigned) ceil(dev->rg_dx * dev->dpi - 0.001);
        const unsigned h = (unsigned) ceil(dev->rg_dy * dev->dpi - 0.001);
        const unsigned y = (unsigned) round((dev->curr_y + row * dev->rg_dy) * dev->dpi);
        for (unsigned bit = 0; bit < 8; bit++) {
            if (!(b & (0x80 >> bit)) || col0 + bit >= dev->rg_cols)
                continue;
            const unsigned x = (unsigned) round((dev->rg_x0 + (col0 + bit) * dev->rg_dx) * dev->dpi);
            for (unsigned yy = y; yy < y + h && yy < (unsigned) dev->page->h; yy++)
                for (unsigned xx = x; xx < x + w && xx < (unsigned) dev->page->w; xx++)
                    dev->page->pixels[xx + (size_t) yy * dev->page->pitch] |= (dev->color | 0x1f);
        }
        dev->page->dirty = 1;
    }
    if (!dev->rg_left) {
        dev->curr_x = dev->rg_x0 + dev->rg_cols * dev->rg_dx;
        dev->rg_run = 0;
    }
}

static void
raster_byte(escp_t *dev, uint8_t ch)
{
    if (!dev->rg_rle) {
        raster_put(dev, ch);
        return;
    }
    if (dev->rg_run == 0) {                 /* a counter */
        if (ch < 128)
            dev->rg_run = (int16_t) (ch + 1);
        else
            dev->rg_run = (int16_t) -(257 - ch);
        return;
    }
    if (dev->rg_run > 0) {                  /* a literal */
        dev->rg_run--;
        raster_put(dev, ch);
        return;
    }
    for (int16_t i = dev->rg_run; i < 0 && dev->rg_left; i++)   /* the repeated byte */
        raster_put(dev, ch);
    dev->rg_run = 0;
}

static void
print_bit_graph(escp_t *dev, uint8_t ch)
{
    dev->bg_column[dev->bg_bytes_read++] = ch;
    dev->bg_remaining_bytes--;

    /* Only print after reading a full column. */
    if (dev->bg_bytes_read < dev->bg_bytes_per_column)
        return;

    /* vertical density is how big the dot is
     * (horziontal / vertical / 2) is how many middle points between two full dots are
     * if horizontal < vertical, this means a column is printed multiple times
     */
    uint8_t dot_size_x;
    const uint8_t dot_size_y = round((double) dev->dpi / (double) dev->bg_v_density);
    if (dev->bg_h_density < dev->bg_v_density)
        dot_size_x = round((double) dev->dpi / (double) dev->bg_h_density);
    else
        dot_size_x = dot_size_y;

    const double old_y = dev->curr_y;

    for (uint8_t i = 0; i < dev->bg_bytes_per_column; i++) {
        /* for each byte */
        for (uint8_t j = 128; j != 0; j >>= 1) {
            if (dev->bg_v_density == 72 && i == 1 && j != 128) // 9-bit mode from ESC ^
                break;
            /* for each bit */
            if (dev->bg_column[i] & j) {
                if (!(dev->bg_adjacent) && (dev->bg_previous[i] & j)) {
                    dev->bg_column[i] &= ~j;
                    dev->curr_y += 1.0 / (double) dev->bg_v_density;
                    continue;
                }
                /* draw a dot */
                for (uint8_t xx = 0; xx < dot_size_x; ++xx) {
                    if ((PIXX + xx) >= (unsigned) dev->page->w)
                        break;

                    for (uint8_t yy = 0; yy < dot_size_y; ++yy) {
                        if ((PIXY + yy) >= (unsigned) dev->page->h)
                            break;

                        *((uint8_t *) dev->page->pixels + (PIXX + xx) + (PIXY + yy) * dev->page->pitch) |= (dev->color | 0x1f);
                    }
                }
            }

            dev->curr_y += 1.0 / (double) dev->bg_v_density;
        }
    }

    memcpy(dev->bg_previous, dev->bg_column, dev->bg_bytes_per_column * sizeof(uint8_t));

    /* Mark page dirty. */
    dev->page->dirty = 1;

    /* Restore Y-position. */
    dev->curr_y = old_y;

    dev->bg_bytes_read = 0;

    /* Advance print head. */
    dev->curr_x += 1.0 / dev->bg_h_density;
}

static void
handle_char(escp_t *dev, uint8_t ch)
{
    FT_UInt  char_index;
    uint16_t pen_x;
    uint16_t pen_y;
    uint16_t line_start;
    uint16_t line_y;
    double   x_advance;

    if (!(dev->page))
        return;

    /* Raster data is data: no MSB mode, no DC1/DC3. */
    if (dev->rg_left > 0) {
        raster_byte(dev, ch);
        return;
    }

    /* MSB mode */
    if (dev->msb == 0)
        ch &= 0x7f;
    else if (dev->msb == 1)
        ch |= 0x80;
    // else it's neutral at 255

    if (!(dev->dc1_selected) && ch != 0x11)
        return;

    if (dev->bg_remaining_bytes > 0) {
        print_bit_graph(dev, ch);
        return;
    }

    /* "print everything" mode? aka. ESC ( ^ */
    if (dev->print_everything_count > 0) {
        escp_log("Print everything count=%d\n", dev->print_everything_count);
        /* do not process command char, just continue */
        dev->print_everything_count--;
    } else if (process_char(dev, ch)) {
        /* command was processed */
        return;
    }

    /* We cannot print if we have no font loaded. */
    if (!(dev->fontface))
        return;

    if (ch == 0x01)
        ch = 0x20;

    /* ok, so we need to print the character now */
    if (ft_lib) {
        char_index = FT_Get_Char_Index(dev->fontface, dev->curr_cpmap[ch]);
        FT_Load_Glyph(dev->fontface, char_index, FT_LOAD_DEFAULT);
        FT_Render_Glyph(dev->fontface->glyph, FT_RENDER_MODE_NORMAL);
    }

    pen_x = PIXX + fmax(0.0, dev->fontface->glyph->bitmap_left);
    pen_y = (uint16_t) (PIXY + fmax(0.0, -dev->fontface->glyph->bitmap_top + dev->fontface->size->metrics.ascender / 64));

    if (dev->font_style & STYLE_SUBSCRIPT)
        pen_y += dev->fontface->glyph->bitmap.rows / 2;

    /* mark the page as dirty if anything is drawn */
    if ((ch != 0x20) || (dev->font_score != SCORE_NONE))
        dev->page->dirty = 1;

    /* draw the glyph */
    blit_glyph(dev, pen_x, pen_y, 0);
    blit_glyph(dev, pen_x + 1, pen_y, 1);

    /* doublestrike -> draw glyph a second time, 1px below */
    if (dev->font_style & STYLE_DOUBLESTRIKE) {
        blit_glyph(dev, pen_x, pen_y + 1, 1);
        blit_glyph(dev, pen_x + 1, pen_y + 1, 1);
    }

    /* bold -> draw glyph a second time, 1px to the right */
    if (dev->font_style & STYLE_BOLD) {
        blit_glyph(dev, pen_x + 1, pen_y, 1);
        blit_glyph(dev, pen_x + 2, pen_y, 1);
        blit_glyph(dev, pen_x + 3, pen_y, 1);
    }

    line_start = PIXX;

    if (dev->font_style & STYLE_PROP)
        x_advance = dev->fontface->glyph->advance.x / (dev->dpi * 64.0);
    else {
        if (dev->hmi < 0)
            x_advance = 1.0 / dev->actual_cpi;
        else
            x_advance = dev->hmi;
    }

    x_advance += dev->extra_intra_space;
    dev->curr_x += x_advance;

    /* Line printing (underline etc.) */
    if (dev->font_score != SCORE_NONE && (dev->font_style & (STYLE_UNDERLINE | STYLE_STRIKETHROUGH | STYLE_OVERSCORE))) {
        /* Find out where to put the line. */
        line_y = PIXY;

        if (dev->font_style & STYLE_UNDERLINE)
            line_y = (PIXY + (uint16_t) (dev->fontface->size->metrics.y_ppem * 0.9));
        if (dev->font_style & STYLE_STRIKETHROUGH)
            line_y = (PIXY + (uint16_t) (dev->fontface->size->metrics.y_ppem * 0.45));
        if (dev->font_style & STYLE_OVERSCORE)
            line_y = PIXY - ((dev->font_score == SCORE_DOUBLE || dev->font_score == SCORE_DOUBLEBROKEN) ? 5 : 0);

        draw_hline(dev, pen_x, PIXX, line_y, dev->font_score == SCORE_SINGLEBROKEN || dev->font_score == SCORE_DOUBLEBROKEN);

        if (dev->font_score == SCORE_DOUBLE || dev->font_score == SCORE_DOUBLEBROKEN)
            draw_hline(dev, line_start, PIXX, line_y + 5, dev->font_score == SCORE_SINGLEBROKEN || dev->font_score == SCORE_DOUBLEBROKEN);
    }

    if ((dev->curr_x + x_advance) > dev->right_margin) {
        dev->curr_x = dev->left_margin;
        dev->curr_y += dev->linespacing;
        if (dev->curr_y > dev->bottom_margin)
            new_page(dev, 1, 0);
    }
}

/* ------------------------------------------------------------------ */
/* The cable — port_dev.h's lpt_dev_ops_t (86Box hands lpt_attach nine  */
/* positional callbacks; same bodies).                                  */
/* ------------------------------------------------------------------ */

static void
write_data(lpt_port_t *p, void *priv, UINT8 val)
{
    escp_t *dev = (escp_t *) priv;
    (void) p;

    dev->data = val;
}

/* ★The byte is taken on STROBE's falling edge, here and only here.  86Box
 * catches that edge in write_ctrl (its strobe callback fires only from the
 * ECP FIFO); our lpt.c reports the edge for every control write AND for the
 * FIFO's own handshake through this one callback, so handling it in
 * write_ctrl as well would print every byte twice. */
static void
strobe(lpt_port_t *p, void *priv, UINT8 old, UINT8 val)
{
    escp_t *dev = (escp_t *) priv;

    if (!(val & 0x01) && (old & 0x01)) {
        handle_char(dev, dev->data);
        kick_idle(dev);

        /* ACK.  86Box drops nACK, raises the IRQ one ISA cycle later and
         * shows the low nACK to the next status read; with no faster reader
         * than the guest itself, the pulse and the read collapse into one:
         * the IRQ now (if CONTROL bit 4 allows it), nACK low on the next
         * status read. */
        dev->ack = true;
        lpt_raise_ack(p);
    }
}

static void
write_ctrl(lpt_port_t *p, void *priv, UINT8 val)
{
    escp_t *dev = (escp_t *) priv;
    (void) p;

    if (val & 0x08) { /* SELECT */
        /* select printer */
        dev->select = true;
    }

    if ((val & 0x04) && !(dev->ctrl & 0x04)) {
        /* reset printer */
        dev->select = false;

        reset_printer_hard(dev);
    }

    dev->ctrl = val;

    dev->autofeed = ((val & 0x02) > 0);
}

static UINT8
read_ctrl(lpt_port_t *p, void *priv)
{
    const escp_t *dev = (escp_t *) priv;
    (void) p;

    return 0xc0 | (dev->autofeed ? 0x02 : 0x00) | (dev->ctrl & 0xfd);
}

static UINT8
read_status(lpt_port_t *p, void *priv)
{
    escp_t *dev = (escp_t *) priv;
    uint8_t ret = 0x1f;
    (void) p;

    ret |= 0x80;

    if (!dev->ack)
        ret |= 0x40;
    dev->ack = false; /* the pulse is over once it has been seen (see strobe) */

    return ret;
}

static const lpt_dev_ops_t escp_ops = {
    .write_data  = write_data,
    .write_ctrl  = write_ctrl,
    .strobe      = strobe,
    .read_status = read_status,
    .read_ctrl   = read_ctrl,
};

/* ------------------------------------------------------------------ */
/* Plug / unplug (machine_port_devices_sync)                            */
/* ------------------------------------------------------------------ */

/* Where the fonts are: $PRINTER_FONT_DIR, the shared assets' PRINTER/FONTS
 * (beside MIDI/ — meta_asset_root), then resources/printer-fonts in a dev checkout
 * (the free fonts that ship — resources/printer-fonts/README.md). */
static BOOLEAN
find_fonts(char *out, size_t cap)
{
    const char *env  = getenv("PRINTER_FONT_DIR");
    const char *meta = meta_asset_root();
    char        cand[3][900];
    int         n = 0;

    if (env && *env)
        snprintf(cand[n++], sizeof cand[0], "%s", env);
    if (meta && *meta)
        snprintf(cand[n++], sizeof cand[0], "%s/PRINTER/FONTS", meta);
    snprintf(cand[n++], sizeof cand[0], "resources/printer-fonts");

    for (int i = 0; i < n; i++) {
        char  probe[1100];
        snprintf(probe, sizeof probe, "%s/" FONT_FILE_DOTMATRIX, cand[i]);
        FILE *f = fopen(probe, "rb");
        if (f) {
            fclose(f);
            snprintf(out, cap, "%s/", cand[i]);
            return TRUE;
        }
    }
    return FALSE;
}

static void
set_paper(escp_t *dev)
{
    switch (dev->paper_size) {
        case PAPER_A4:
            dev->page_width  = A4_PAGE_WIDTH;
            dev->page_height = A4_PAGE_HEIGHT;
            break;
        case PAPER_LEGAL_SIDE:
            dev->page_height = LEGAL_PAGE_WIDTH;
            dev->page_width  = LEGAL_PAGE_HEIGHT;
            break;
        case PAPER_B4_SIDE:
            dev->page_height = B4_PAGE_WIDTH;
            dev->page_width  = B4_PAGE_HEIGHT;
            break;
        case PAPER_LETTER:
        default:
            dev->page_width  = LETTER_PAGE_WIDTH;
            dev->page_height = LETTER_PAGE_HEIGHT;
    }
}

static escp_t *
escp_create(const prt_escp_cfg_t *cfg)
{
    escp_t *dev = NULL;

    /* Initialize FreeType. */
    if (!ft_lib) {
        if (FT_Init_FreeType(&ft_lib)) {
            serial_printf("[PRT] FreeType init failed — no printer\n");
            ft_lib = NULL;
            return NULL;
        }
    }

    /* Initialize a device instance. */
    dev = (escp_t *) calloc(1, sizeof(escp_t));
    if (!dev)
        return NULL;
    dev->ctrl       = 0x04;
    dev->lang       = LANG_ESCP2;
    dev->idle_timer = -1;

    if (!find_fonts(dev->fontpath, sizeof dev->fontpath)) {
        /* 86Box refuses to create the printer here; a printer that loses its
         * text but still prints graphics is no better, so do the same. */
        serial_printf("[PRT] printer fonts not found (PRINTER_FONT_DIR · <assets>/PRINTER/FONTS) — no printer\n");
        free(dev);
        return NULL;
    }

    dev->paper_size  = cfg->paper;
    dev->cfg_quality = cfg->quality;
    dev->auto_lf     = cfg->auto_lf;
    set_paper(dev);

    dev->dpi           = dev->lang >= LANG_ESCP ? 360 : 240;

    /* Create 8-bit grayscale buffer for the page. */
    dev->page         = (psurface_t *) calloc(1, sizeof(psurface_t));
    dev->page->w      = (int) (dev->dpi * dev->page_width);
    dev->page->h      = (int) (dev->dpi * dev->page_height);
    dev->page->pitch  = dev->page->w;
    dev->page->pixels = (uint8_t *) calloc(dev->page->h, (size_t) dev->page->pitch);

    /* Initialize parameters. */
    /* 0 = all white needed for logic 000 */
    for (uint8_t i = 0; i < 32; i++) {
        dev->palcol[i].r = 255;
        dev->palcol[i].g = 255;
        dev->palcol[i].b = 255;
    }

    /* 1 = magenta* 001 */
    fill_palette(0, 255, 0, 1, dev);
    /* 2 = cyan*    010 */
    fill_palette(255, 0, 0, 2, dev);
    /* 3 = "violet" 011 */
    fill_palette(255, 255, 0, 3, dev);
    /* 4 = yellow*  100 */
    fill_palette(0, 0, 255, 4, dev);
    /* 5 = red      101 */
    fill_palette(0, 255, 255, 5, dev);
    /* 6 = green    110 */
    fill_palette(255, 0, 255, 6, dev);
    /* 7 = black    111 */
    fill_palette(255, 255, 255, 7, dev);

    dev->color    = COLOR_BLACK;
    dev->fontface = 0;
    dev->autofeed = false;

    faces_open(dev);
    reset_printer(dev);

    serial_printf("[PRT] ESC/P 2 printer: %ux%u px page (%u dpi), fonts %a\n",
                  (UINT64) dev->page->w, (UINT64) dev->page->h, (UINT64) dev->dpi, dev->fontpath);
    return dev;
}

static void
escp_destroy(escp_t *dev)
{
    end_job(dev);
    if (dev->page) {
        free(dev->page->pixels);
        free(dev->page);
    }
    for (unsigned i = 0; i < N_FONT_FILES; i++)
        if (dev->faces[i])
            FT_Done_Face(dev->faces[i]);
    free(dev);
}

static escp_t *g_dev[LPT_PORT_MAX];
static prt_escp_cfg_t g_cfg[LPT_PORT_MAX];

BOOLEAN
prt_escp_plug(int port, const prt_escp_cfg_t *cfg)
{
    if (port < 0 || port >= LPT_PORT_MAX)
        return FALSE;
    if (!lpt_port_get(port))      /* Integrated Peripherals ▶ Onboard Parallel = Disabled */
        return FALSE;
    if (g_dev[port] && g_cfg[port].paper == cfg->paper && g_cfg[port].quality == cfg->quality &&
        g_cfg[port].auto_lf == cfg->auto_lf) {
        /* Output only: from the next job on (one already printing keeps its target). */
        g_cfg[port] = *cfg;
        snprintf(g_dev[port]->out_host, sizeof g_dev[port]->out_host, "%s",
                 cfg->output == 1 ? cfg->host : "");
        return TRUE;
    }
    /* A new paper size is a new page buffer — the same as switching the printer
     * off and on: whatever was in it goes out first. */
    prt_escp_unplug(port);

    escp_t *dev = escp_create(cfg);
    if (!dev)
        return FALSE;
    prt_pdf_start();
    if (!lpt_attach(port, &escp_ops, dev)) {
        serial_printf("[PRT] LPT%u: no port to plug into\n", (UINT64) (port + 1));
        escp_destroy(dev);
        return FALSE;
    }
    dev->lpt     = lpt_port_get(port);
    snprintf(dev->out_host, sizeof dev->out_host, "%s", cfg->output == 1 ? cfg->host : "");
    g_dev[port]  = dev;
    g_cfg[port]  = *cfg;

    /* Quitting the VMM mid-job must not lose the job (or leave a .part). */
    static BOOLEAN at_exit;
    if (!at_exit) {
        at_exit = TRUE;
        atexit(prt_escp_shutdown);
    }
    return TRUE;
}

void
prt_escp_unplug(int port)
{
    if (port < 0 || port >= LPT_PORT_MAX || !g_dev[port])
        return;
    lpt_detach(port);
    if (g_dev[port]->idle_timer >= 0) {
        timer_unregister(g_dev[port]->idle_timer);
        g_dev[port]->idle_timer = -1;
    }
    escp_destroy(g_dev[port]);
    g_dev[port] = NULL;
}

void
prt_escp_shutdown(void)
{
    for (int i = 0; i < LPT_PORT_MAX; i++)
        if (g_dev[i])
            end_job(g_dev[i]);
    prt_pdf_drain();
}
