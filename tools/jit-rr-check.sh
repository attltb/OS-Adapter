#!/usr/bin/env bash
# tools/jit-rr-check.sh — JIT_RECORD/REPLAY 자기검증 (DEBUG-INFRA §8.1).
#
#   tools/jit-rr-check.sh <ini> <secs> <N> [outdir] [VAR=VAL ...]
#
# 같은 ini 로 기록 판과 재생 판을 한 번씩 돌리고, 둘 다 `TRAP=icount:N/snap+exit` 로
# 정확히 N 번째 게스트 명령에서 SNAPDBG 를 뜬다.  두 스냅샷의 게스트 RAM 전부와 CPU
# 레지스터가 같으면 PASS.  (장치의 시간 상태 — PIT·CMOS·PIC 대기 비트 등 — 는 재생이
# 일부러 라이브로 두므로 대조하지 않는다.)
# N 은 기록 판이 <secs> 안에 닿는 값이어야 한다 — 못 닿으면 기록 판 스냅샷이 없다.
# VAR=VAL 은 두 판에 똑같이 붙는다 (예: TEST_ENGINE=cksum,engine=JIT).
set -euo pipefail
cd "$(dirname "$0")/.."
[ $# -ge 3 ] || { sed -n 2,11p "$0"; exit 2; }
INI=$1; SECS=$2; N=$3
OUT=${4:-$(mktemp -d /tmp/jit-rr-check.XXXXXX)}
shift $(( $# < 4 ? $# : 4 ))
EXTRA=("$@")
mkdir -p "$OUT"
RR="$OUT/rec.rr"
rm -f -- "$RR" "$OUT/snap-RECORD.bin" "$OUT/snap-REPLAY.bin"

for MODE in RECORD REPLAY; do
    res=$(tools/prun.sh once "$INI" "$SECS" "JIT_$MODE=$RR" "TRAP=icount:$N/snap+exit" "${EXTRA[@]}" 2>&1 | tail -8)
    log=$(printf '%s\n' "$res" | grep -oE 'log=[^ ]+' | head -1 | sed 's/^log=//')
    stage=$(printf '%s\n' "$res" | sed -n 's/^\[prun\] machine folder \(.*\) \/ log .*/\1/p' | head -1)
    if [ -n "$log" ] && [ -f "$log" ]; then
        /bin/grep -a -E '\[jit-rr\]|\[trap\] 발화' "$log" | sed "s/^/  [$MODE] /" || true
        cp -- "$log" "$OUT/$MODE.log"
        rm -f -- "$log" "${log%.log}.mark"
    fi
    if [ -n "$stage" ] && [ -f "$stage/SNAPSHOT/SNAPDBG.BIN" ]; then
        cp -- "$stage/SNAPSHOT/SNAPDBG.BIN" "$OUT/snap-$MODE.bin"
    fi
    if /bin/grep -a -q 'DESYNC' "$OUT/$MODE.log" 2>/dev/null; then
        echo "RESULT: FAIL — $MODE 판 DESYNC ($OUT/$MODE.log)"; exit 1
    fi
    [ -f "$OUT/snap-$MODE.bin" ] || { echo "RESULT: FAIL — $MODE 판이 gcount $N 에 못 닿았다 (secs 를 늘리거나 N 을 줄여라)"; exit 1; }
done

python3 - "$OUT/snap-RECORD.bin" "$OUT/snap-REPLAY.bin" <<'EOF'
import sys, subprocess
sys.path.insert(0, 'tools')
from snap_inspect import Snapshot
a, b = sys.argv[1], sys.argv[2]
ra = subprocess.run(['python3', 'tools/snap_inspect.py', 'regs', a], capture_output=True, text=True).stdout
rb = subprocess.run(['python3', 'tools/snap_inspect.py', 'regs', b], capture_output=True, text=True).stdout
sa, sb = Snapshot.from_file(a), Snapshot.from_file(b)
size = sa.header['guest_ram_mb'] << 20
import io, contextlib
with contextlib.redirect_stderr(io.StringIO()):
    ma, mb = sa.read_gpa(0, size), sb.read_gpa(0, size)
bad = [p for p in range(0, size, 4096) if ma[p:p + 4096] != mb[p:p + 4096]]
ok = (ra == rb) and not bad
print('  CPU 레지스터 %s · RAM %d MB 중 다른 페이지 %d%s' % (
    '같음' if ra == rb else '다름', size >> 20, len(bad),
    (' (' + ' '.join(hex(p) for p in bad[:8]) + ')') if bad else ''))
print('RESULT: %s' % ('PASS' if ok else 'FAIL'))
sys.exit(0 if ok else 1)
EOF
