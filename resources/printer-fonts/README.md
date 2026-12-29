# Printer fonts (the ESC/P 2 printer on LPT1)

`guest/port/prt_escp.c` draws a printed page with these; the install folder carries them as
`boot/PRINTER/FONTS/` (tools/make-install-dir.sh).  Without them the printer is not plugged in.

The file names are 86Box's (whose ROM set they came from, 2026-07); each font carries its own
free licence, checked from the font's name table on 2026-11-24 — so they ship with OS Adapter:

| File | Font | Author | Licence |
|---|---|---|---|
| `courier.ttf` | FreeMono | GNU FreeFont contributors (2002–2012) — https://savannah.gnu.org/projects/freefont/ | GPL v3 or later — `LICENSES/GPL-3.txt` |
| `roman.ttf` | FreeSerif | GNU FreeFont contributors | GPL v3 or later |
| `sansserif.ttf` | FreeSans | GNU FreeFont contributors | GPL v3 or later |
| `dotmatrix.otf` · `dotmatrix_italic.otf` | FX Matrix 105 Mono Pica | Robin Eckert (2013), Reserved Font Name «FX Matrix» | SIL Open Font License 1.1 — `LICENSES/OFL-1.1-FXMatrix.txt` (the text in the font) |
| `script.ttf` | Domestic Manners | Dustin Norlander (2003) | GPL v2 or later — `LICENSES/GPL-2.txt` |
| `ocra.ttf` | OCR-A (ANSI X3.17-1977) | John Sauter (TrueType via FontForge) | Public domain (Debian `fonts-ocr-a`: upstream John Sauter, «Public Domain» — the font itself names only its maker) |

GNU FreeFont's licence carries the usual font exception: a document that uses the font is not
thereby covered by the GPL.  The fonts are unmodified; a font file is its own source form.
