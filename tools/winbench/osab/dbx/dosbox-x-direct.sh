#!/bin/bash
# dosbox-x-direct.sh <인자...> — snap 의 dosbox-x 바이너리를 snap 래퍼 (confinement) 없이 직접 띄운다 (가르기용 · 12-14).
S=/snap/dosbox-x/current; B=/snap/core22/current/usr/lib/x86_64-linux-gnu
L=$(mktemp -d); ln -s $B/libunistring.so.2 "$L/"
export LD_LIBRARY_PATH=$S/usr/lib/x86_64-linux-gnu/pulseaudio:$S/usr/lib/x86_64-linux-gnu:$S/usr/lib:$L
exec $S/usr/bin/dosbox-x "$@"
