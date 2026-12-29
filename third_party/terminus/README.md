# Terminus Font (console PSF, 8x16 and 16x32)

The font of the log console on spare monitors — host monitors no guest monitor
uses (Host Displays ▶ Log on Spare Monitors, `src/host/drm_spare.c`).  Terminus
is what a current Linux framebuffer console shows; the log console is not part
of the emulated machine, so it looks like the host's console rather than the
VGA text mode.  The size (8x16 · 10x20 · 12x24 · 14x28 · 16x32) is the one whose
line is closest to 5.5 mm tall on that monitor.  Code points the
font lacks (Hangul in log lines …) fall back to GNU Unifont (`third_party/unifont`).

- Source: Ubuntu 24.04 `console-setup-linux` 1.226ubuntu1.1,
  `/usr/share/consolefonts/Uni2-Terminus16.psf.gz` (PSF1) and
  `Uni2-Terminus20x10` · `24x12` · `28x14` · `32x16.psf.gz` (PSF2), copied here unchanged.  console-setup
  builds them from Terminus Font by Dimitar Toshkov Zhekov.
- Licence: SIL Open Font License 1.1 (`OFL-1.1.txt`).  The glyphs are used
  unmodified (only converted to C arrays), so the Reserved Font Name is kept.
- Built into the VMM by `tools/gen-terminus.py` → `build/terminus_gen.c`.
