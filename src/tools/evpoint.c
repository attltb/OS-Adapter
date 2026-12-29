/* evpoint.c — the named event points' table (evpoint.h · DESIGN-MACRO.md §5.3).  evp_fire is the macro engine's
 * (macro.c): the points only describe themselves here. */
#include <string.h>
#include "tools/evpoint.h"

volatile UINT8 g_evp_on[EVP_N];
volatile UINT8 g_evp_io_port[65536 / 8];

static const evp_desc_t g_desc[EVP_N] = {
    [EVP_VIDEO_MODE] = { "video.mode",  { "width", "height", NULL }, NULL,   "the guest picture changed size (a video mode set)" },
    [EVP_DISK_READ]  = { "disk.read",   { "drive", "lba", "count" }, NULL,   "sectors read from a guest disk (drive = BIOS number)" },
    [EVP_DISK_WRITE] = { "disk.write",  { "drive", "lba", "count" }, NULL,   "sectors written to a guest disk (drive = BIOS number)" },
    [EVP_COM_LINE]   = { "com.line",    { "port", NULL, NULL },      "text", "a line of text the guest sent out of a serial port" },
    [EVP_SPEAKER_ON] = { "speaker.on",  { "hz", NULL, NULL },        NULL,   "the PC speaker started a tone" },
    [EVP_IO_OUT]     = { "io.out",      { "port", "value", "size" }, NULL,   "the guest wrote an I/O port (io(port) names which)" },
    [EVP_IO_IN]      = { "io.in",       { "port", "value", "size" }, NULL,   "the guest read an I/O port (io(port, \"in\") names which)" },
};

const evp_desc_t *evp_desc(int p) { return p >= 0 && p < EVP_N ? &g_desc[p] : NULL; }

int evp_find(const char *name)
{
    if (!name) return -1;
    for (int p = 0; p < EVP_N; p++) if (!strcmp(g_desc[p].name, name)) return p;
    return -1;
}
