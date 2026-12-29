#!/bin/bash
# tools/make-net486-floppy.sh — build/fixtures/net486.img: a 1.44 MB floppy with the
# Crynwr NE2000 packet driver and mTCP DHCP/PING, for experiments/ini/486/486vlb-net.ini
# (the 486 boards' ISA NE2000 — docs/device/DESIGN-486-CLASS.md §5).
# Source: the FreeDOS 1.4 Full image in experiments/lib/freedos/FD14-FullUSB.zip.
set -euo pipefail
cd "$(dirname "$0")/.."
OUT=build/fixtures/net486.img
W=$(mktemp -d)
trap 'rm -r "$W"' EXIT
unzip -q -o experiments/lib/freedos/FD14-FullUSB.zip FD14FULL.img -d "$W"
OFF=$(( $(python3 -c "import struct,sys;b=open(sys.argv[1],'rb').read(512);print(struct.unpack('<I',b[0x1c6:0x1ca])[0])" "$W/FD14FULL.img") * 512 ))
mcopy -o -i "$W/FD14FULL.img@@$OFF" ::/PACKAGES/NET/CRYNWR.ZIP ::/PACKAGES/NET/MTCP.ZIP "$W/"
unzip -q -o "$W/CRYNWR.ZIP" -d "$W/cr"
unzip -q -o "$W/MTCP.ZIP" -d "$W/mt"
printf 'NE2000 0x60 3 0x300\r\nSET MTCPCFG=B:MTCP.CFG\r\nDHCP\r\nPING -count 3 10.0.2.2\r\n' > "$W/T.BAT"
printf 'PACKETINT 0x60\r\n' > "$W/MTCP.CFG"
mkdir -p build/fixtures
rm -f "$OUT"
mformat -C -f 1440 -i "$OUT" ::
mcopy -i "$OUT" "$W/cr/DRIVERS/CRYNWR/NE2000.COM" "$W/mt/NET/mTCP/dhcp.exe" "$W/mt/NET/mTCP/ping.exe" \
      "$W/T.BAT" "$W/MTCP.CFG" ::/
echo "made $OUT — boot experiments/ini/486/486vlb-net.ini, then B: and T"
