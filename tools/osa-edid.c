/* tools/osa-edid.c — write a guest monitor model's EDID (src/config/monitor_model.c) to a file.
 *   cc -I src -o build/osa-edid tools/osa-edid.c && build/osa-edid build/osa-monitor.edid [model]
 * tools/86run.sh does this so the oracle sees the same PnP monitor as our machine.  No model = the
 * default (the 17" CRT 1997 — the built-in monitor of every machine before the models).
 *   build/osa-edid <out> host <host EDID> <max w> <max h> — §host-mon: a host monitor fitted to a card. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define OSA_EDID_TOOL
typedef uint8_t UINT8; typedef uint16_t UINT16; typedef uint32_t UINT32; typedef int32_t INT32; typedef int16_t INT16; typedef int BOOLEAN;
#define TRUE 1
#define FALSE 0
#include "config/monitor_model.c"
int main(int argc, char **argv)
{
    UINT8 e[128];
    FILE *f;
    if (argc == 6 && !strcmp(argv[2], "host")) {   /* §host-mon: osa-edid <out> host <host EDID file> <max w> <max h> */
        UINT8 h[256];
        UINT16 w, hh;
        size_t n = 0;
        if ((f = fopen(argv[3], "rb"))) { n = fread(h, 1, sizeof h, f); fclose(f); }
        if (n < 128 || !monitor_fit_edid(h, (UINT16)atoi(argv[4]), (UINT16)atoi(argv[5]), e, &w, &hh)) {
            fprintf(stderr, "osa-edid: %s is not an EDID with a preferred timing\n", argv[3]);
            return 1;
        }
        fprintf(stderr, "osa-edid: fitted %ux%u\n", w, hh);
        if (!(f = fopen(argv[1], "wb")) || fwrite(e, 1, 128, f) != 128 || fclose(f)) { perror(argv[1]); return 1; }
        return 0;
    }
    INT32 i = monitor_model_find(argc > 2 ? argv[2] : "");
    if (argc < 2 || argc > 3 || i < 0 || !monitor_model_edid((UINT32)i, e)) {
        fprintf(stderr, "usage: osa-edid <out> [model]   models:");
        for (UINT32 k = 1; k < monitor_model_count(); k++) fprintf(stderr, " %s", monitor_model_at(k)->name);
        fprintf(stderr, "\n");
        return 1;
    }
    if (!(f = fopen(argv[1], "wb")) || fwrite(e, 1, 128, f) != 128 || fclose(f)) { perror(argv[1]); return 1; }
    return 0;
}
