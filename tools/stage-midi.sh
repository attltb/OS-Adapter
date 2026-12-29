#!/bin/bash
# stage-midi.sh — put the MIDI synthesiser onto an image's META partition.
#
# The MPU-401 port's GM module (src/guest/sound/midi_fluid.c) needs two things
# at runtime, and NEITHER can live in the initramfs:
#
#   libfluidsynth.so.3 (+ its DT_NEEDED closure — libsndfile, FLAC, vorbis,
#              opus, mpg123, instpatch …)
#              The VMM dlopens it BY SONAME, so ldd on the VMM never mentions
#              it and build-initramfs.sh's closure will never pick it up.  That
#              is deliberate: as a DT_NEEDED dependency the whole chain becomes
#              mandatory and the appliance would refuse to boot on a machine
#              missing any one of them — to gain a feature that is optional by
#              nature.  See midi_fluid.c's header.
#
#   GM.sf3     the SoundFont, ~39 MB.  The initramfs is RAM-resident for the
#              whole session; a SoundFont has no business being there.
#
# Same split, and the same reasoning, as tools/stage-mesa.sh.  Absence stays a
# supported state: no libs or no SoundFont → the MIDI port still answers every
# probe and swallows the stream in silence, which is exactly what an SB16 with
# nothing plugged into its MIDI socket does.
#
# Everything lands under META:/MIDI, which is where midi_fluid.c already looks
# ($META_MOUNT/MIDI/GM.sf3), and appliance/appliance-init adds that directory to
# LD_LIBRARY_PATH before exec'ing the VMM.
#
# REDISTRIBUTION: this copies third-party binaries and data into a shipped
# image, so the licences travel with them (META:/MIDI/LICENSE.*).  MuseScore
# General is MIT; FluidSynth is LGPL-2.1+, which dynamic loading satisfies.
#
# Usage: tools/stage-midi.sh --dir DIR [--soundfont PATH]
#   DIR = an install folder's boot/ (docs/platform/DESIGN-INSTALL-LAYOUT.md) — plain files.
#   (Until 2026-11-13 this wrote into an image's META partition with mtools.)
set -eu
export LC_ALL=C          # sort and comm must order alike (Ubuntu 26.04's do not in ko_KR — the stage stopped there)
# ★제어 터미널을 뗀다 (mtools 를 쓰던 때의 규칙 — 남겨도 해가 없다).  mtools 는 이름 충돌 질문(이미 있는 디렉터리에
#   mmd 등)을 stdin 이 아니라 /dev/tty 로 직접 묻는다.  대화형 `make new-qemu` 에서는 그 질문이 (문구는
#   2>/dev/null 로 버려진 채) 터미널을 붙잡아, q 를 눌러야 넘어갔다 — Mesa·MIDI 가 이미 실린 이미지를
#   다시 스테이징할 때마다 (재현본 마스터가 그렇다).  새 세션 + stdin EOF 면 질문은 그냥 실패하고 넘어간다.
[ -n "${STAGE_SETSID:-}" ] || exec env STAGE_SETSID=1 setsid -w "$0" "$@"
exec </dev/null

ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"

OUTDIR=""; SF=""
while [ $# -gt 0 ]; do
    case "$1" in
        --dir)         shift; OUTDIR=$1 ;;
        --soundfont)   shift; SF=$1 ;;
        *)             echo "usage: $0 --dir DIR"; exit 2 ;;
    esac
    shift
done
OUTDIR=${OUTDIR:-}
[ -n "$OUTDIR" ] || { echo "usage: $0 --dir DIR [--soundfont PATH]"; exit 2; }
# Ask the image where its META partition is, rather than carrying an eleventh
# copy of the offset constant (stage-mesa.sh has the same note).

VMM=build/kvm-vmm-drm
[ -f "$VMM" ] || { echo "[midi] build $VMM first"; exit 2; }

# ── the dlopen ROOT ────────────────────────────────────────────────────────
# Exactly the soname midi_fluid.c passes to dlopen().  Resolve it the way ld.so
# would, so a machine with the library somewhere unusual still stages correctly.
SONAME=libfluidsynth.so.3
ROOTLIB=$(ldconfig -p 2>/dev/null | awk -v s="$SONAME" '$1 == s {print $NF; exit}')
if [ -z "${ROOTLIB:-}" ] || [ ! -e "$ROOTLIB" ]; then
    echo "[midi] $SONAME not found on this machine."
    echo "       Install it (apt install libfluidsynth3) or accept a silent MIDI"
    echo "       port — the image boots either way."
    exit 2
fi

# ── the SoundFont ──────────────────────────────────────────────────────────
# MuseScore General is the default because it is MIT and ~39 MB.  Two rejected
# alternatives, recorded so the choice is not re-litigated from scratch:
# GeneralUser GS is permissively licensed but its author states he cannot be
# certain where all of its samples came from; libADLMIDI's OPL banks are worse
# still (its own README says they were taken from games without permission).
if [ -z "$SF" ]; then
    for c in /usr/share/sounds/sf3/MuseScore_General.sf3 \
             /usr/share/sounds/sf3/MuseScore_General_Lite.sf3 \
             /usr/share/sounds/sf2/MuseScore_General.sf2 \
             /usr/share/sounds/sf2/FluidR3_GM.sf2; do
        [ -e "$c" ] && { SF=$c; break; }
    done
fi
if [ -z "${SF:-}" ] || [ ! -e "$SF" ]; then
    echo "[midi] no SoundFont found (apt install musescore-general-soundfont-small,"
    echo "       or pass --soundfont PATH).  Without one the MIDI port is silent."
    exit 2
fi
case "$SF" in *.sf2) SFDEST=GM.sf2 ;; *) SFDEST=GM.sf3 ;; esac

STAGE=$(mktemp -d); trap 'rm -rf "$STAGE"' EXIT
mkdir -p "$STAGE/MIDI"

# What the initramfs already carries — do not duplicate it onto META.  glib in
# particular is DT_NEEDED by the VMM itself (slirp), so it is already there.
ldd "$VMM" | awk '/=>/ {print $3}' | grep -v '^$' | sort -u > "$STAGE/init-set"

# The root plus its DT_NEEDED closure.  ldd's third column is the SONAME path,
# which is what ld.so will look for by name — so basename() of these entries is
# the name each file must have on META.  cp -L then writes the real content
# under that name (META is FAT: no symlinks).
{
    echo "$ROOTLIB"
    ldd "$ROOTLIB" | awk '/=>/ {print $3}'
} | grep -v '^$' | sort -u > "$STAGE/midi-raw"

comm -23 "$STAGE/midi-raw" "$STAGE/init-set" > "$STAGE/midi-set"

n=0
while read -r lib; do
    [ -f "$lib" ] || continue
    cp -L "$lib" "$STAGE/MIDI/"
    n=$((n + 1))
done < "$STAGE/midi-set"

# ★The dlopen root must be present under its SONAME even if it was filtered out
# above (it never should be, but a VMM that grew a direct link to fluidsynth
# would silently remove the very file this script exists to place).
[ -f "$STAGE/MIDI/$SONAME" ] || cp -L "$ROOTLIB" "$STAGE/MIDI/$SONAME"

cp -L "$SF" "$STAGE/MIDI/$SFDEST"

# Licences travel with the binaries they cover — this image gets shipped.
for pair in "musescore-general-soundfont-small:LICENSE.soundfont.txt" \
            "musescore-general-soundfont:LICENSE.soundfont.txt" \
            "libfluidsynth3:LICENSE.fluidsynth.txt"; do
    pkg=${pair%%:*}; dest=${pair##*:}
    src=/usr/share/doc/$pkg/copyright
    [ -e "$src" ] && [ ! -e "$STAGE/MIDI/$dest" ] && cp -L "$src" "$STAGE/MIDI/$dest"
done
: > "$STAGE/MIDI/SOURCE.txt"
{
    echo "MIDI synthesiser payload for the OS Adapter MPU-401 port."
    echo
    echo "SoundFont : $(basename "$SF")  -> $SFDEST"
    echo "Synth     : $SONAME + DT_NEEDED closure ($n files)"
    echo
    echo "Staged by tools/stage-midi.sh from this build machine's packages."
    echo "Licences: LICENSE.soundfont.txt (MIT), LICENSE.fluidsynth.txt (LGPL-2.1+)."
} >> "$STAGE/MIDI/SOURCE.txt"

# ★-L on both: the distro path is a symlink into /etc/alternatives, and the
# unresolved link measures 39 BYTES.  That fed the truncation check below a
# source size of 39 and turned a perfectly good copy into a FAIL.
echo "[midi] staging $n libs + $(basename "$SF") ($(du -hL "$SF" | cut -f1))"
echo "[midi] size: $(du -sh "$STAGE/MIDI" | cut -f1)"
# Most of the non-SoundFont bulk is FluidSynth's audio-driver backends
# (pipewire/jack/pulse/SDL2/oss), which are DT_NEEDED even though we never ask
# it to open one — we render into our own mixer.  ld.so still has to resolve
# them, so they ship.  ~20 MB, against Mesa's ~217 MB next door.

mkdir -p "$OUTDIR" && rm -rf "$OUTDIR/MIDI" && cp -a "$STAGE/MIDI" "$OUTDIR/" \
    || { echo "[midi] FAIL: copy into $OUTDIR failed"; exit 3; }
echo "[midi] staged $OUTDIR/MIDI ($(du -sh "$OUTDIR/MIDI" | cut -f1))"
