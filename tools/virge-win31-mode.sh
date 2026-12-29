#!/usr/bin/env bash
# virge-win31-mode.sh — put the frozen Win3.1-KR / S3 ViRGE master into one
# display mode without re-running Windows Setup, and (optionally) sweep them all.
#
#   tools/virge-win31-mode.sh 1024x768 24        # print the ini to boot
#   tools/virge-win31-mode.sh --list             # the 18 modes the driver offers
#   tools/virge-win31-mode.sh --sweep            # boot every one, dump geom+shot
#
# ── WHY THIS IS FAITHFUL, not a shortcut ─────────────────────────────────────
# The OEM driver disk ships its own Setup database, C:\WINDOWS\SYSTEM\OEM0.INF.
# Its [display] section lists 36 entries; every one names the SAME files
# (s3virge.drv / vga_kor.3gr / s3vdbcs.386 / vgacolor.2gr) and differs only in
# which [Dxxx] profile Setup then applies.  Read the profiles and the whole
# per-mode delta is three SYSTEM.INI [DISPLAY] keys:
#
#     screen-size=   640 | 800 | 1024 | 1152 | 1280 | 1600     (width alone)
#     color-format=  8 | 15 | 16 | 24                          (bpp selector)
#     dpi=           96 (small fonts) | 120 (large fonts)
#
# Every other key each profile writes (dac-type, fastmmio, scache, textrmw,
# polygon-support, ellipse-support, decimation, video-vfilter) carries the SAME
# value in all 36 — they are not the selector.  So writing these keys is exactly
# what Setup does.
#
# ★16.7M IS color-format=24, NOT 32.  Measured from OEM0.INF ([D0624] etc.).
# The s3vsnd driver family (the win31kr master) uses
# 32 for the same label — the two OEM stacks disagree, and reading the wrong
# one is how "nothing on this card reaches 24bpp" got written into the device
# and left 16.7M broken on every resolution.
#
# dpi=120 is out of scope for the same reason as the s3vsnd tool: it also swaps
# fonts.fon/fixedfon.fon/oemfonts.fon to the 8514 set, which ship LZ-compressed
# on the OEM disk.  Every resolution x depth pair is reachable at dpi=96, so the
# large-font axis buys no new video mode — only new glyphs.
#
# ── one pair only ────────────────────────────────────────────────────────────
# Both the working image and the ini are REGENERATED on every call, from the
# master, so a mode never inherits the previous one's SYSTEM.INI.  The master is
# never written.
set -u
cd "$(dirname "$0")/.."
. tools/osa-paths.sh && osa_env_check   # 마스터·스냅샷을 쓴다 — experiments/ 링크 확인 (osa-paths.conf)

# The base machine: Win3.1 KR on the ViRGE, SeaBIOS axis (the VBIOS is pinned
# below either way).  Its guest C: master is whatever that ini's [disk.c] names —
# read from it, so the two cannot drift apart (DESIGN-GUEST-DISK.md: C: = one
# image file, here an .osad master).
BASE_INI=${VIRGE_BASE_INI:-experiments/ini/win31kr/virge/installed.ini}
MASTER=${VIRGE_MASTER:-$(tools/config.py get "$BASE_INI" IMG.c.image 2>/dev/null)}
# The per-mode working copy: a flat raw image (osad.py copy-out); the master is never written.
WORK=${VIRGE_WORK:-experiments/masters/repro/virge-win31-mode.img}
OUT_INI=${VIRGE_OUT_INI:-build/virge-win31-mode.ini}

# The 18 distinct video modes (dpi=96 / small fonts).  Derived from OEM0.INF's
# [display] list, not invented: 640/800/1024/1280 carry all four depths,
# 1152 is 256-colour only, 1600 stops at 64K.
MODES="640x480:8 640x480:15 640x480:16 640x480:24
       800x600:8 800x600:15 800x600:16 800x600:24
       1024x768:8 1024x768:15 1024x768:16 1024x768:24
       1152x864:8
       1280x1024:8 1280x1024:15 1280x1024:16 1280x1024:24
       1600x1200:8 1600x1200:15 1600x1200:16"

# Guest C: is found by looking for WINDOWS/, not by a "biggest partition" rule —
# (the old GPT masters had EFI / Meta / MBR / guest partitions and a size rule picked the
# wrong one).
part_off() {
    local img=$1 off
    while read -r off; do
        [ "${off:-0}" -gt 0 ] || continue
        if MTOOLS_SKIP_CHECK=1 mdir -i "$img"@@$((off * 512)) ::/WINDOWS >/dev/null 2>&1; then
            echo $((off * 512)); return 0
        fi
    done < <(sfdisk -d "$img" 2>/dev/null |
             awk '/start=/{ s=$4; gsub(",","",s); print s+0 }' | sort -rn)
    return 1
}

stage_mode() {   # $1 = WxH, $2 = color-format
    local res=$1 depth=$2 width=${1%%x*}
    [ -f "$MASTER" ] || { echo "no master: $MASTER" >&2; return 1; }
    python3 tools/osad.py copy-out "$MASTER" "$WORK" >/dev/null || { echo "cannot expand $MASTER" >&2; return 1; }
    local off; off=$(part_off "$WORK") || { echo "no guest C:" >&2; return 1; }
    local tmp; tmp=$(mktemp -d); trap "rm -rf '$tmp'" RETURN

    MTOOLS_SKIP_CHECK=1 mcopy -n -i "$WORK"@@"$off" ::/WINDOWS/SYSTEM.INI "$tmp/SYSTEM.INI" || return 1
    # Rewrite in place: these three keys live only in [DISPLAY] on this install
    # (checked), so a plain substitution cannot stray into another section.
    sed -e "s/^screen-size=.*/screen-size=$width/" \
        -e "s/^color-format=.*/color-format=$depth/" \
        -e "s/^dpi=.*/dpi=96/" "$tmp/SYSTEM.INI" > "$tmp/SYSTEM.NEW"
    grep -q "^screen-size=$width"  "$tmp/SYSTEM.NEW" &&
    grep -q "^color-format=$depth" "$tmp/SYSTEM.NEW" || {
        echo "SYSTEM.INI did not take the new keys — is this the ViRGE master?" >&2
        return 1
    }
    MTOOLS_SKIP_CHECK=1 mcopy -o -i "$WORK"@@"$off" "$tmp/SYSTEM.NEW" ::/WINDOWS/SYSTEM.INI || return 1

    # Only [disk.c] carries `image =` in this ini (the other disks are assets, named in their slots).
    sed -E "s|^image([[:space:]]*)=.*|image\1= $WORK|" "$BASE_INI" > "$OUT_INI"
    grep -q "^image.*= $WORK" "$OUT_INI" || { echo "base ini has no image = line: $BASE_INI" >&2; return 1; }

    # ★PIN THE FIRMWARE HERE, do not inherit whatever the base ini happens to say.
    #
    # The base ini is a hand-edited experiment file: whether `video_bios = real`
    # is present there tracks whatever its owner was last testing, and it has
    # already been removed once (to exercise our own VBIOS after a cursor bug).
    # Inheriting that would silently change WHICH FIRMWARE the recordings are
    # taken under — and the vgamset-virge / vgarender-virge goldens are frozen
    # from real-ROM recordings, so a later re-record would disagree with them for
    # a reason nothing in the report names.
    #
    # Default real, because that is what the verifier axes run and what the
    # oracle loads (86run maps video=s3_virge_dx -> virge_dx_pci, whose ROM is
    # the same 86c375_1.bin).  VIRGE_VBIOS=ours drops the line to boot our own
    # (third_party/seabios/vgasrc/s3virge.c) — the app-level way to test the
    # firmware we ship, which no differential axis covers.
    sed -i '/^video_bios[[:space:]]*=/d' "$OUT_INI"
    if [ "${VIRGE_VBIOS:-real}" = real ]; then
        sed -i 's|^\(video[[:space:]]*=.*\)$|\1\nvideo_bios       = real|' "$OUT_INI"
    fi
    echo "[virge-mode] $res ${depth}bpp vbios=${VIRGE_VBIOS:-real} -> $(basename "$WORK")" >&2
}

case "${1:-}" in
--list)
    printf '%s\n' $MODES | sed 's/:/  color-format=/' ; exit 0 ;;
--sweep)
    out=${2:-build/virge-modesweep}
    mkdir -p "$out"
    export SDL_AUDIODRIVER=dummy
    for m in $MODES; do
        res=${m%%:*}; depth=${m##*:}
        stage_mode "$res" "$depth" || continue
        tools/prun.sh stop >/dev/null 2>&1; sleep 1
        : > /tmp/osa-run/default/log 2>/dev/null || true
        AUDIO_DEVICE=null tools/prun.sh start "$OUT_INI" RENDDBG=1 >/dev/null 2>&1 || continue
        sleep "${VIRGE_SETTLE:-130}"
        tools/prun.sh shot "$out/$res-$depth.png" >/dev/null 2>&1
        # The console `shot` is what runs vga_geom_dump (ui_console.c) — the
        # FIFO shot above only grabs pixels.
        tools/prun.sh open >/dev/null 2>&1; sleep 2
        tools/prun.sh cmd "shot" >/dev/null 2>&1; sleep 4
        { grep -a 'geom\] C S3' /tmp/osa-run/default/log | tail -1
          grep -a 'RENDDBG'     /tmp/osa-run/default/log | tail -1
        } > "$out/$res-$depth.geom"
        tools/prun.sh stop >/dev/null 2>&1; sleep 1
        printf '%-12s %2sbpp  %s\n' "$res" "$depth" \
               "$(sed -n 's/.*-> \([a-z]*\).*bpp=\([0-9]*\).*/\1 bpp=\2/p' "$out/$res-$depth.geom" | head -1)"
    done
    echo "[virge-mode] sweep -> $out/" >&2 ; exit 0 ;;
"")
    echo "usage: virge-win31-mode.sh <WxH> <color-format> | --list | --sweep [outdir]" >&2
    exit 1 ;;
*)
    stage_mode "$1" "${2:?color-format required (8|15|16|24)}" || exit 1
    echo "$OUT_INI" ;;
esac
