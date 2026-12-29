#!/usr/bin/env bash
# tools/check-x87-users.sh [binary] — §x87-always 계약 검사 (docs/cpu/DESIGN-JIT-X87.md «Always resident»).
#
# JIT 창 안에서 vCPU 스레드의 호스트 x87 은 «곧 게스트 x87» 이다.  그래서 vCPU 스레드에서 도는 C 가 호스트 x87 을
# 쓰면 (long double · x87 을 쓰는 라이브러리 함수 · 인라인 asm) 게스트 상태를 깨거나 게스트 CW (언마스크 · 정밀도) 에
# 물린다.  이 스크립트는 바이너리를 역어셈블해 x87 명령이 든 함수를 모으고 허용 목록 밖의 것을 실패로 낸다.
#
# 허용 = JIT 자신의 x87 자리 · 링 0 운반 · 다른 스레드에서만 도는 것 (근거를 줄마다 적는다).  새 함수가 걸리면:
#   vCPU 스레드에서 안 돈다는 근거가 있으면 여기 한 줄로 더하고, 아니면 x87 을 안 쓰게 고친다.
# ★동적 라이브러리는 이 스캔 밖이다 (2026-11-29 조사: 바이너리가 부르는 libm 14 개는 x87 0).
set -euo pipefail
cd "$(dirname "$0")/.."
BIN=${1:-build/kvm-vmm}
T=$(mktemp)
ALLOW='^(x87_exec|x87_cur_cw|x87_cur_sw|jit_x87_import|jit_x87_export|jit_fpu_block_[a-z]+|jit_helper_x87_[a-z]+|jit_helper_simd_gate|simd_gate_body'\
'|simd_xsave_sse|simd_xrstor_sse|xmm_fxsave|ring0_call|r0_xm_entry|r0_mf_entry'\
'|_ZN7MT32Emu22LA32FloatWaveGenerator18generateNextSampleEjtj'\
'|_ZSt14__convert_to_vIeEvPKcRT_RSt12_Ios_IostateRKP15__locale_struct'\
'|_ZNSt13__facet_shims11__money_put.*|_ZNKSt13__facet_shims12_GLOBAL__N_114money_get_shim.*)(\..*)?$'
# 근거: x87_* · jit_x87_* · jit_fpu_block_* (#NM·#MF·MMX 판정) · jit_helper_x87_* · simd gate = JIT 의 x87/SIMD 자리 (fpu.c) · ring0_call / r0_*_entry = 링 0 VM
#   안팎 FPU 운반·예외 입구 · MT32Emu = 오디오 스레드 (midi_mt32.c — 게스트 스레드는 바이트만 큐에) · libstdc++ long double
#   로캘·화폐 = 우리 코드가 안 부른다.
objdump -d --no-show-raw-insn "$BIN" | awk '
  /^[0-9a-f]+ <.*>:$/ { fn = substr($2, 2, length($2) - 3) }
  /\t(fld|fst|fild|fist|fisttp|fadd|fsub|fmul|fdiv|fcom|fucom|fxch|fchs|fabs|fsqrt|fsin|fcos|fsincos|fptan|fpatan|fyl2x|f2xm1|fscale|fprem|frndint|fninit|fnstsw|fstsw|fnstcw|fldcw|fwait|fnclex|fnsave|frstor|fnstenv|fldenv|fcmov|fxam|ftst|fld1|fldz|ffree|fdecstp|fincstp|emms|fxsave|fxrstor|xsave|xrstor)/ { c[fn]++ }
  END { for (f in c) print f }' | sort > "$T"
bad=$(grep -Ev "$ALLOW" "$T" || true)
n=$(wc -l < "$T")
rm -f "$T"
if [ -n "$bad" ]; then
    echo "check-x87-users: ★허용 목록 밖에서 호스트 x87 을 쓰는 함수 — §x87-always 계약 위반 후보:" >&2
    echo "$bad" | sed 's/^/  /' >&2
    exit 1
fi
echo "check-x87-users: OK ($n functions with x87, all allowed)"
