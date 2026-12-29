#!/bin/bash
# tools/guestdrv/glide-pt/vxd/build.sh <out-dir> — OSAPT.VXD (Open Watcom 2.0 in tools/watcom · fixlink from vmdisp9x, MIT-0)
set -e
H=$(cd "$(dirname "$0")" && pwd); ROOT=$(cd "$H/../../../.." && pwd); O=$(readlink -f "${1:?out dir}"); mkdir -p $O
export WATCOM=$ROOT/tools/watcom; export PATH=$WATCOM/binl64:$PATH; export INCLUDE=$WATCOM/h
[ -x $O/fixlink ] || gcc -O1 -w $H/fixlink.c -o $O/fixlink
cd $O
wcc386 -q -wx -s -zls -mf -DVXD32 -fpi87 -ei -oeatxhn -6s -fp6 -d0 -wcd=303 -I$WATCOM/h/win -I$WATCOM/h -I$H -fo=osapt.obj $H/osapt.c
cat > osapt.lnk <<LNK
system win_vxd dynamic
option map=osapt.map
option nodefaultlibs
name osapt.vxd
file osapt.obj
segment '_TEXT'  PRELOAD NONDISCARDABLE
segment '_DATA'  PRELOAD NONDISCARDABLE
segment 'CONST'  PRELOAD NONDISCARDABLE
segment 'CONST2' PRELOAD NONDISCARDABLE
segment '_BSS'   PRELOAD NONDISCARDABLE
export VXD_DDB.1
LNK
wlink op quiet @osapt.lnk
./fixlink -vxd32 osapt.vxd
echo "ok: $O/osapt.vxd"
