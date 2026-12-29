# Zydis (vendored)

- Upstream: <https://github.com/zyantific/zydis>
- Version: **v4.1.1** (released 2025-02-16, commit pinned at clone time)
- Submodule: zycore-c at `dependencies/zycore/` (also MIT)
- License: MIT (see `LICENSE` and `dependencies/zycore/LICENSE`).
  Compatible with our project's GPL-2.0.

## Purpose

Disassembler backend for the Layer 3 Execution State app
(docs/host/DESIGN-HYPERVISOR-UI.md §App: Execution State).  Used purely as a
decode-and-format library — no encoding, no high-level disassembler
wrapper.

## Trimmed contents

Removed from upstream tree to keep the vendored copy focused:

- Encoder path: `src/Encoder.c`, `src/EncoderData.c`, `include/Zydis/Encoder.h`,
  `src/Generated/EncoderTables.inc`.
- High-level wrapper: `src/Disassembler.c`, `include/Zydis/Disassembler.h`
  (we don't need the convenience wrapper; we call decoder + formatter
  directly through the adapter).
- AT&T syntax: `src/FormatterATT.c` (Intel only).
- Build/dev infrastructure not used by our Makefile: `CMakeLists.txt`,
  `Makefile`, `meson*`, `Doxyfile*`, `cmake/`, `assets/`, `examples/`,
  `tests/`, `tools/`, `msvc/`, `man/`, `resources/`, `subprojects/`,
  `.github/`, `.gitattributes`, `.gitignore`, `.gitmodules`,
  `SECURITY.md`, `files.dox`.
- Same set of dev infrastructure removed from `dependencies/zycore/`.

## What's kept

Everything required to decode + Intel-format an x86 instruction stream:

- `src/Decoder.c`, `src/DecoderData.c`
- `src/Formatter.c`, `src/FormatterBase.c`, `src/FormatterBuffer.c`,
  `src/FormatterIntel.c`
- `src/Mnemonic.c`, `src/Register.c`, `src/Segment.c`, `src/MetaInfo.c`,
  `src/SharedData.c`, `src/String.c`, `src/Utils.c`, `src/Zydis.c`
- All `include/Zydis/*.h` except `Encoder.h` / `Disassembler.h`
- All `src/Generated/*.inc` except `EncoderTables.inc`
- All of `dependencies/zycore/{src,include}` (zycore is a small
  utility library used by Zydis internally)

## Build flags

Built with `-DZYAN_NO_LIBC` (Zydis's own freestanding switch) so it
does not depend on libc — matches our `-ffreestanding` build.

## Updating

Re-run the same trim against a newer upstream tag.  Verify the
generated tables still load cleanly (Zydis's own ABI compatibility
across minor versions is good).
