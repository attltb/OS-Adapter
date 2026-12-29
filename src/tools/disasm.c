/*
 * disasm.c — Zydis adapter implementation.
 *
 * Singleton decoder + formatter, lazily initialized.  Zydis is
 * thread-safe for read-only use of an initialized decoder/formatter,
 * which matches our usage (UI passive inspection, single tick).
 */

#include "tools/disasm.h"

#include <Zydis/Zydis.h>

static ZydisDecoder    decoder_16;     /* real / 16-bit protected */
static ZydisDecoder    decoder_32;     /* 32-bit protected */
static ZydisFormatter  formatter;
static BOOLEAN         initialized;

void disasm_init(void)
{
    if (initialized) return;

    /* Zydis treats 16-bit real mode and 16-bit protected as the same
     * decoder configuration for our purposes (instruction encoding is
     * identical; only the segment-base interpretation differs, and
     * that's not Zydis's concern). */
    ZydisDecoderInit(&decoder_16, ZYDIS_MACHINE_MODE_LEGACY_16,
                     ZYDIS_STACK_WIDTH_16);
    ZydisDecoderInit(&decoder_32, ZYDIS_MACHINE_MODE_LEGACY_32,
                     ZYDIS_STACK_WIDTH_32);
    ZydisFormatterInit(&formatter, ZYDIS_FORMATTER_STYLE_INTEL);

    initialized = TRUE;
}

BOOLEAN disasm_one(const UINT8 *bytes, UINTN avail,
                   UINT64 cs_ip, BOOLEAN cs_d_32,
                   disasm_result_t *out)
{
    if (!initialized) disasm_init();

    out->length  = 0;
    out->text[0] = 0;

    if (!bytes || avail == 0 || !out) return FALSE;

    const ZydisDecoder *dec = cs_d_32 ? &decoder_32 : &decoder_16;

    ZydisDecodedInstruction insn;
    ZydisDecodedOperand     ops[ZYDIS_MAX_OPERAND_COUNT];

    ZyanStatus st = ZydisDecoderDecodeFull(dec, bytes,
                                            (avail > 15) ? 15 : avail,
                                            &insn, ops);
    if (!ZYAN_SUCCESS(st)) {
        /* Zydis rejected — emit "(bad)" placeholder advancing by 1 byte. */
        out->length  = 1;
        const char *bad = "(bad)";
        UINT32 i = 0;
        while (bad[i] && i < sizeof(out->text) - 1) {
            out->text[i] = bad[i];
            i++;
        }
        out->text[i] = 0;
        return FALSE;
    }

    /* Format Intel syntax into out->text. */
    char buf[80];
    st = ZydisFormatterFormatInstruction(&formatter, &insn, ops,
                                         insn.operand_count_visible,
                                         buf, sizeof(buf), cs_ip,
                                         ZYAN_NULL);
    if (!ZYAN_SUCCESS(st)) {
        const char *fail = "(format-fail)";
        UINT32 i = 0;
        while (fail[i] && i < sizeof(out->text) - 1) {
            out->text[i] = fail[i];
            i++;
        }
        out->text[i] = 0;
        out->length = insn.length;
        return FALSE;
    }

    /* Copy formatter output into out->text (NUL-terminated, truncated). */
    UINT32 i = 0;
    while (buf[i] && i < sizeof(out->text) - 1) {
        out->text[i] = buf[i];
        i++;
    }
    out->text[i] = 0;
    out->length  = insn.length;
    return TRUE;
}
