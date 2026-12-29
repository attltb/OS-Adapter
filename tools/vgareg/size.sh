#!/bin/bash
# PNG IHDR 에서 가로x세로만 뽑는다 — 연사 중 컷당 파이썬 기동(~0.3s)을 피하려고.
od -An -tu4 -j16 -N8 --endian=big "$1" 2>/dev/null | awk '{print $1"x"$2}'
