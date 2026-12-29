#!/bin/sh
# tools/shots.sh OUT.png A.png B.png … — screenshots side by side, two in a row (same size each)
o=$1; shift; n=$#; i=0; in=; l=
for f in "$@"; do in="$in -i $f"; r=$((i / 2)); y=0; k=0; while [ $k -lt $r ]; do y="$y+h0"; k=$((k + 1)); done; x=0; [ $((i % 2)) = 1 ] && x=w0; l="$l${l:+|}${x}_$y"; i=$((i + 1)); done
exec ffmpeg -v error -y $in -filter_complex "xstack=inputs=$n:layout=$l:fill=black,scale=1800:-1" "$o"
