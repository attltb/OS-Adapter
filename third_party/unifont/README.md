# GNU Unifont 17.0.05 (BMP)

The Setup UI's font for everything past ASCII / CP437 — Hangul, CJK, kana,
Cyrillic, accented Latin … (file names in the Picker, Korean log lines in the
Host Log).  8×16 glyphs are one UI cell, 16×16 glyphs (full width) two.

- Source: https://ftp.gnu.org/gnu/unifont/unifont-17.0.05/unifont-17.0.05.tar.gz,
  file `font/precompiled/unifont-17.0.05.hex` (Plane 0), gzipped here unchanged.
- Licence: dual — SIL Open Font License 1.1 (`OFL-1.1.txt`) and GNU GPL v2 or later
  with the GNU font embedding exception (`COPYING`).
- Built into the VMM by `tools/gen-unifont.py` → `build/unifont_gen.c`.
