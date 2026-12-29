# LodePNG (vendored)

- Upstream: <https://github.com/lvandeve/lodepng>
- Commit: `22561883dd63fd1850f18e1f6adac321e4f609b0` (2026-02-10)
- License: zlib (see `LICENSE`).  Compatible with our project's GPL-2.0.

## Purpose

PNG encode + decode + ancillary chunk (`tEXt`) read/write for the
Screenshot feature (docs/host/DESIGN-SCREENSHOT.md §불변 인코더/디코더).
Capture path encodes guest/hypervisor surface to PNG with metadata;
gallery viewer decodes PNG + reads tEXt metadata.

## Trimmed contents

LodePNG is a true single-file library — only two files needed:
`lodepng.h` (public API) and `lodepng.c` (implementation, renamed from
upstream `lodepng.cpp` — the file is dual-language and compiles cleanly
as C with `LODEPNG_NO_COMPILE_CPP`).

Not vendored from upstream:

- C++ wrappers (`lodepng_util.cpp`, examples, tests, fuzzer,
  benchmark, Makefile, `pngdetail.cpp`).  We compile as C only.
- The `examples/` and `README.md` — not needed at runtime.

## Build flags

Set in the Makefile via `LODEPNG_CFLAGS`:

- `LODEPNG_NO_COMPILE_DISK` — drop `fopen`/`fread`/`fwrite` paths
  (we hand lodepng a memory buffer, never a file).
- `LODEPNG_NO_COMPILE_CPP` — drop the C++ `std::vector` / `std::string`
  wrappers.  We're compiling `lodepng.c` as plain C.
- `LODEPNG_NO_COMPILE_ALLOCATORS` — opt out of the upstream
  `malloc`/`free`/`realloc` defaults.  We provide
  `lodepng_malloc` / `lodepng_realloc` / `lodepng_free` ourselves
  (see `third_party/lodepng_shim/`).
- `LODEPNG_NO_COMPILE_ERROR_TEXT` — drop the per-error-code string
  table.  We just propagate the numeric code.

Kept (default `LODEPNG_COMPILE_*`):

- `PNG`, `ZLIB`, `DECODER`, `ENCODER`, `CRC` — core need.
- `ANCILLARY_CHUNKS` — required for `tEXt` read/write (the whole
  reason we picked lodepng over the stb pair).

## Memory model

lodepng allocates working buffers via the user-supplied
`lodepng_malloc` / `lodepng_realloc` / `lodepng_free`.  Our shim
(`third_party/lodepng_shim/`) routes these to a dedicated bump arena
sized for one decode/encode at a time.  The wrapper resets the arena
after each top-level call — lodepng's allocations don't outlive the
single encode/decode operation.  See the shim's source for the sizing
calculation.

## Updating

Re-clone upstream, copy `lodepng.h` and `lodepng.cpp` (rename to
`lodepng.c`) on top.  No local edits needed — all customization lives
in compile-time macros and the external allocator hooks.
