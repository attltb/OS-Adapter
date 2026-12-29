#!/usr/bin/env bash
# tools/win-genpack.sh — the generated sources a Windows-native build cannot make itself (박스 러너 0b · 2026-11-25).
#
#   bash win-genpack.sh <저장소 경로>          (리눅스에서 · 결과는 이 스크립트가 있는 폴더의 genpack/ 에)
#
# Windows has no i386 ELF gcc for SeaBIOS and no iasl (사용자 11-25: 리눅스 gen pack).  This builds, in the Linux
# checkout, the 8 SeaBIOS ROM .inc files + dsdt_aml.h and copies them out.  They are all open builds (SeaBIOS · our
# VBIOSes · our DSDT) — no period ROM.  compare/ = the Linux jem output, to diff against the Windows one (LP64 vs
# LLP64 struct offsets read by jemgen's cconst).
set -euo pipefail
REPO=${1:?"usage: $0 <OS-Adapter 저장소 경로>"}
OUT="$(cd "$(dirname "$0")" && pwd)/genpack"
cd "$REPO"
INCS="build/seabios.inc build/seabiosisa.inc build/seavgabios.inc build/s3vbios.inc build/trio64vbios.inc
      build/stdvbios.inc build/isavbios.inc build/clisavbios.inc build/dsdt_aml.h build/dsdt_i845_aml.h
      build/kvmvapic.inc"
# dsdt_i845_aml.h (P4 · iasl) · kvmvapic.inc (§vapic · i386 ELF) — 12-01.  Windows can make kvmvapic.inc itself with
# clang/ld.lld, but the Linux (gcc/GNU as) one is the reference: copy this one over it.
echo "[genpack] $(git rev-parse --short HEAD 2>/dev/null || echo '?') · make ${INCS//build\//}"
make $INCS $(make -s --eval 'osa-p: ; @echo $(JEM_GEN)' osa-p | tail -1)
mkdir -p "$OUT/compare"
cp -f $INCS "$OUT/"
cp -f build/jem_*.inc "$OUT/compare/"
# ── testcpu 골든 (HV 레그) — 윈도우엔 HV 가 없어 JIT 레그만 돈다 (박스 러너 0b 끝 기준 `tcpu86s`).  골든 = 이 리눅스의 KVM
#    실행이라 리눅스 저장소의 커밋과 무관하다 (테스트 .COM 소스만 같으면).  OSA_GENPACK_TCPU="…" (none = 건너뜀).
#    캠페인 (tools/testcpu-pivot-campaign.sh) 의 g 레그와 같은 판: 픽스처 → 머신 폴더 → TEST_ENGINE=cksum,engine=HV.
TC=${OSA_GENPACK_TCPU:-"tcpu86s tcpup16s tcpus32 tcpumemp tcpustr tcpusegs tcpupop tcpustk tcpupm16 tcpupm32 tcpuretf tcpuiret tcpuv86p tcpufpu tcpuzdw"}
if [ "$TC" != none ]; then
    mkdir -p "$OUT/tcpu"; make --no-print-directory pivot >/dev/null 2>&1 || echo "[genpack] ★make pivot 실패"
    for C in $TC; do
        INI=experiments/ini/cpu/$C-rm.ini
        bash tools/build-testcpu-fixture.sh "$C" >/dev/null 2>&1 && make --no-print-directory machine-dir CONFIG="$INI" >/dev/null 2>&1 \
            || { echo "[genpack] ★$C 픽스처/머신 폴더 실패"; continue; }
        ST=$(realpath "$(make --no-print-directory print-machine-dir CONFIG="$INI")"); LOG="$OUT/tcpu/$C.g.log"
        env SDL_VIDEODRIVER=dummy META_MOUNT="$ST" OSA_POOL="$ST/disks" KVM_HOST_DISKS="$(tools/config.py kvm-host-disks "$INI")" \
            KVM_RUN_SECS=120 TEST_ENGINE="cksum,engine=HV,count=2000" build/kvm-vmm >"$LOG" 2>&1 </dev/null &
        pid=$!
        for i in $(seq 1 150); do kill -0 $pid 2>/dev/null || break; grep -aqE '\[[a-z0-9]+\] end$' "$LOG" && { sleep 1; break; }; sleep 1; done
        kill -9 $pid 2>/dev/null || true; wait $pid 2>/dev/null || true   # set -e: 죽인 판의 wait = 137
        echo "[genpack] golden $C: $(grep -acE '^\[testcpu\] [a-z0-9_]+ cksum=' "$LOG") forms · end $(grep -ac '\[testcpu\] end' "$LOG")"
        rm -f "build/fixtures/$C-rm.img"
    done
fi
git rev-parse HEAD > "$OUT/REV" 2>/dev/null || true
( cd "$OUT" && sha1sum *.inc *.h > SHA1SUMS )
ls -la "$OUT"
echo "[genpack] 끝 — 윈도우로 부팅하면 된다"
