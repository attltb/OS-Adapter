/*
 * src/host/zydis_att_stub.c — UI-campaign incr 4 dev-box link shim.
 *
 * The vendored Zydis (third_party/zydis) trimmed FormatterATT.c — we only use the
 * Intel formatter (see third_party/zydis/VENDOR.md).  But Formatter.c's
 * FORMATTER_ATT preset (defined in the header) still takes the addresses of the
 * ATT formatter functions, so they appear as undefined references.  The original
 * gnu-efi build linked as a -shared object, which tolerated undefined symbols
 * never called at runtime; the pivot's hosted-executable link does not.  disasm.c only
 * ever selects ZYDIS_FORMATTER_STYLE_INTEL, so the ATT path is dead — these inert
 * stubs just satisfy the linker.
 */
#include <Zydis/Zydis.h>
#include <Zydis/Internal/FormatterATT.h>

#define ATT_STUB return ZYAN_STATUS_FAILED

ZyanStatus ZydisFormatterATTFormatInstruction(const ZydisFormatter* f,
    ZydisFormatterBuffer* b, ZydisFormatterContext* c) { (void)f;(void)b;(void)c; ATT_STUB; }
ZyanStatus ZydisFormatterATTFormatOperandMEM(const ZydisFormatter* f,
    ZydisFormatterBuffer* b, ZydisFormatterContext* c) { (void)f;(void)b;(void)c; ATT_STUB; }
ZyanStatus ZydisFormatterATTPrintMnemonic(const ZydisFormatter* f,
    ZydisFormatterBuffer* b, ZydisFormatterContext* c) { (void)f;(void)b;(void)c; ATT_STUB; }
ZyanStatus ZydisFormatterATTPrintRegister(const ZydisFormatter* f,
    ZydisFormatterBuffer* b, ZydisFormatterContext* c, ZydisRegister reg)
    { (void)f;(void)b;(void)c;(void)reg; ATT_STUB; }
ZyanStatus ZydisFormatterATTPrintAddressABS(const ZydisFormatter* f,
    ZydisFormatterBuffer* b, ZydisFormatterContext* c) { (void)f;(void)b;(void)c; ATT_STUB; }
ZyanStatus ZydisFormatterATTPrintDISP(const ZydisFormatter* f,
    ZydisFormatterBuffer* b, ZydisFormatterContext* c) { (void)f;(void)b;(void)c; ATT_STUB; }
ZyanStatus ZydisFormatterATTPrintIMM(const ZydisFormatter* f,
    ZydisFormatterBuffer* b, ZydisFormatterContext* c) { (void)f;(void)b;(void)c; ATT_STUB; }
