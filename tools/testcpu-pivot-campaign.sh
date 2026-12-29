#!/usr/bin/env bash
# tools/testcpu-pivot-campaign.sh — re-run the TESTCPU checksum+sweep oracle for
# each class on the Linux+KVM pivot (kvm-vmm), driven by the env-knob arming in
# checkpoint_break.  Logs per-class PASS/FAIL to $RES; per-leg host.logs under $OUT.
#
# ★레그와 엔진 — 빌드와 무관하다.  레그마다 `TEST_ENGINE` 이 엔진을 «필수로» 적고, 그것이 그 판의 CPU 모델을 정한다
#   (vmm_test.c · vcpu.c `vcpu_cpu_select`):
#
#       레그 | TEST_ENGINE                     | CPU 모델 (로그 `[exec-mode] guest runs on:`)
#       -----+--------------------------------+---------------------------------------------
#        g   | cksum,engine=HV,count=N        | HV_ONLY  — 골든
#        i   | cksum,engine=JIT,count=N       | JIT_ONLY + test-mode (갭에서 VM 폴백 없이 멈춤)
#        s   | sweep:8,test=JIT,ref=HV        | JIT_ONLY + markverify (구간마다 JIT ↔ HV)
#   s 레그의 엔진 쌍은 `SWEEP=test=…,ref=…` 로 바꾼다 (기본 test=JIT,ref=HV) — markverify 의 레그 경로(HV 재생 · JIT 재생)를 고르는 곳.
#
#   레그가 끝나면 로그의 CPU 모델을 확인한다 (`legcpu`) — 기대와 다르면 그 판은 대조가 아니다: 멈춘다.
#   · 미정의 비트 정렬(§no-undef)은 실행 노브(`JIT_NO_UNDEFINED`)이고 markverify·test-mode 가 무장되면 저절로 켜진다.
#
# ★스윕 레그의 한계: markverify 는 블록을 1 명령으로 강제한다
#   (jit.c: max_insn = jit_in_markverify() ? 1 : JIT_MAX_INSN).  그래서 블록 형성·
#   재번역·SMC 무효화처럼 «여러 명령 블록» 에서만 도는 경로는 정의상 안 태워진다.
#   그런 기능의 게이트로 이 스위트를 쓰지 마라 — 발화 계수기부터 봐라.
#
# ★그리고 이 스위트는 폼마다 **같은 160 B 버퍼**(g_codebuf)에 코드를 다시 합성한다
#   (testcpu_engine.h, 주석이 스스로 "imm/disp SMC patch" · "cache-guard" 라 부른다).
#   즉 여기서 일어나는 스탬프 불일치는 거의 전부 «진짜 코드 변경» 이다 — SMC 무효화의
#   «살리는» 경로를 검증하지 못한다.  그쪽은 실제 앱 장면(Doom2·Duke3D·SR)이 게이트다.
#
# Usage: tools/testcpu-pivot-campaign.sh [class ...]   (default: all below)
set +e
cd "$(dirname "$0")/.."
ROOT=$(pwd)
. tools/osa-busy.sh
osa_busy_guard "testcpu 캠페인" || exit 1   # 레그마다 VMM 을 띄운다 — 다른 판과 겹쳐 시작하지 않는다
VMM=${OSA_VMM:-build/kvm-vmm}   # ★OSA_VMM=<바이너리> — 빌드 없이 그 바이너리로 (prun 과 같은 노브 · 판 대조)
OUT=/tmp/tcpu-campaign; mkdir -p "$OUT"
RES=$OUT/results.txt
COUNT=${COUNT:-2000}        # per-form checksum count
GWIN=${GWIN:-120}           # golden run window (s)
IWIN=${IWIN:-220}           # jit run window (s)
SWIN=${SWIN:-300}           # sweep run window (s)

# ★기본 목록은 «있는 클래스 전부» 가 아니다 — experiments/ini/cpu 의 일부만 실린다.
#   빠진 클래스는 그 부류의 결함을 숨길 수 있으므로, 목록에 넣고
#   빼는 판단은 「그 클래스가 그 부류의 결함을 무는가」로 한다(= 결함을 도로 주입해
#   재 본다).  근거 없는 추가는 런당 ~1 분과 1.1 GB 이미지를 그냥 태운다.
#
# ★tcpuseg{c,p,s,u}: EA 머리 스텐실이 PM 세그먼트 게이트(한계·권한 검사)를 빠뜨리는
#   부류는 다른 클래스가 못 문다 — 결함을 주입해 재면 판별자는 **tcpusegp** 하나다
#   (CKSUM-FAIL + SWEEP-FAIL).  tcpusegu 는 그 결함엔 통과하지만 세그먼트 축을 같이
#   두는 편이 읽기 쉬워 넣는다.
# ★tcpuzdw: 링 3 + 페이징 + ES·SS·DS 셋 다 아래로 확장 (Win32-under-Win9x 꼴) — §zdw 의 게이트 없는 ZD 창 길은 이 클래스
#   말고 아무 게이트도 안 지난다.  결함 주입 (ZD 창 아래 페이지를 안 비움) 에 CKSUM-FAIL 을 확인했다 (2026-11-11).
# ★testcpu(class `int`): 폼 수가 전 클래스 중 최대이고, IMUL 3/2-피연산자 폼처럼
#   이 클래스에만 있는 폼이 있다 — 빠지면 그 폼들은 어느 게이트에도 안 걸린다.
CLASSES=("$@")
# ★모드 드라이버 셋(pm16 `tcpup16*` · pm32 `tcpuc32*` · v86 `tcpu86*`)과
#   자기검사형(`*sem`·smcflag, SEM 판정)도 기본 목록에 — 전수 게이트가 이 목록이다.
[ ${#CLASSES[@]} -eq 0 ] && CLASSES=(testcpu tcpumem tcpustr tcpuctl tcpua32 tcpustk \
    tcpufpu tcpummx tcpusse tcpufpx tcpupm16 tcpupmi tcpupmf tcpupmc tcpuv86 \
    tcpuvme tcpuvif tcpupf tcpuirq tcpuirqp tcpuirqv tcputf tcpudevw tcpuctx tcpuctxp tcpulg tcpux87s \
    tcpusegc tcpusegp tcpusegs tcpusegu tcpuflat \
    tcpumemp tcpupriv tcpusys tcpudr tcpupop tcpulss tcpuiopl tcpuiret tcpuspan tcpus32 tcpupm32 \
    tcpuv86f tcpuv86i tcpuv86m tcpuv86p tcpuv86u tcpucsf tcpuflag tcpumemu tcpuzdw tcpuretf tcpureto tcpuretv tcpuseto tcpusslm tcpusslu tcpussu tcputss tcputspf \
    tcpuc32 tcpuc32m tcpuc32c tcpuc32s tcpuc32k tcpuc32f tcpuc32g tcpuc32x tcpuc32e tcpup16 tcpup16m tcpup16c tcpup16s tcpup16k tcpup16f tcpup16g tcpup16x tcpup16e \
    tcpu86i tcpu86m tcpu86c tcpu86s tcpu86k tcpu86f tcpu86g tcpu86x tcpu86e \
    divsem dshsem flagsem imulsem iosem movxsem mulsem setsem shiftsem smcflag dispsem striosem strsem sxsem xchgsem simdsem)

# Forms whose GOLDEN (HV/KVM) leg is NOT a faithful oracle are excluded from the
# checksum diff.  Currently EMPTY: the only such form was tcpuv86's bg_nest (V86
# nested async hardware-IRQ delivery — KVM raises #GP on V86 async injection, so HV
# is no golden), which was REMOVED from the suite entirely (2026-07-09) along with
# tf_pushpop's async spark: async IRQ delivery is not a deterministic function of the
# instruction stream and cannot be verified by the jit-vs-HV differential oracle
# (feedback_interp_irq_oracle_blindspot).  Kept as a hook for any future such form —
# a never-matching pattern excludes nothing.
# ★tcpuirqp `movss_shadow` (2026-09-29): `sti; mov ss; X` with an IRQ pending.  The SDM
#   guarantees only the FIRST of consecutive shadow-setters delays the interrupt, so where
#   it lands is implementation-defined: the HV leg (AMD + KVM) delivers after MOV SS (measured), 86Box
#   (canonical; by code reading — MOV SS runs X in the same step, STI countdown ends after it) and we deliver
#   after X.  HV is no golden here; the form's own SELF check asserts the 86Box landing.
HV_GOLDEN_EXCLUDE='^\[testcpu\] movss_shadow cksum='

run() { # $1=logfile $2.. = env knobs.  KVM_RUN_SECS=$TMO is the graceful hard
        # cap (the VM self-stops); we SIGKILL early the moment the COM prints
        # "[testcpu] end" (kvm-vmm ignores SIGTERM, so kill -9).
    local log="$1"; shift
    : >"$log"
    # META_MOUNT is REQUIRED — the VMM reads its disk topology from META; without
    # it the guest has no boot device ("No bootable device").  The class's machine
    # folder below (as tools/prun.sh — no loop/mount/root).
    # ★EXTRA_KNOBS — 캠페인 밖에서 노브를 얹는 구멍.  「이 오라클이 그 기능을 실제로
    # 태우나」를 물으려면 기능을 켜고 그 계수기를 봐야 하는데, 레그의 노브가 하드코딩돼
    # 있어 그럴 방법이 없었다.  (§str-run 때 오라클이 fast path 를 정의상 안 태운다는
    # 것을 몰라 「통과」를 게이트로 착각한 적이 있다 — 그 확인을 가능하게 한다.)
    env SDL_VIDEODRIVER=dummy META_MOUNT="$STAGE" OSA_POOL="$STAGE/disks" \
        KVM_HOST_DISKS="$HD" KVM_RUN_SECS="$TMO" ${EXTRA_KNOBS:-} "$@" "$VMM" >"$log" 2>&1 </dev/null &
    local pid=$!
    # Wall-clock watchdog: KVM_RUN_SECS should self-stop the VM first, but a leg
    # that TRIPLE-FAULTS into a warm-reset reboot loop never prints "[testcpu] end"
    # AND keeps resetting the run-seconds timer, so it self-stops NEVER (e.g. the
    # tcpuvme golden leg — AMD Zen VME hardware erratum).  Force-kill it once the
    # wall clock passes the run cap plus a grace margin, so one broken class can't
    # wedge the whole campaign for 40+ minutes.
    local deadline=$(( SECONDS + TMO + 30 ))
    while kill -0 "$pid" 2>/dev/null; do
        # ★자기검사형 COM(`*sem`·smcflag)은 `[<tag>] end` 를 찍고 halt_guest 로 돈다 —
        #   같은 끝 마커로 잡는다 (전에는 세 레그가 KVM_RUN_SECS 까지 돌아 11 분/클래스).
        if grep -aqE '\[[a-z0-9]+\] end$' "$log" 2>/dev/null; then
            sleep 1; kill -9 "$pid" 2>/dev/null; break
        fi
        # ★게스트가 트리플 폴트로 «워ム 리셋» 하면 VMM 이 re-exec 되어 COM 을 **다시** 돌린다 —
        #   그러면 폼이 두 번 찍혀 g=4 같은 거짓 FAIL 이 난다 (tcpuiret 골든 레그: 테스트 «뒤»
        #   DOS 복귀 길에서 리셋).  리셋이 보이면 그 판은 끝난 것이다.
        if grep -aq '\[RESET SRC\]' "$log" 2>/dev/null; then
            sleep 1; kill -9 "$pid" 2>/dev/null; break
        fi
        if [ "$SECONDS" -ge "$deadline" ]; then
            echo "[campaign] WATCHDOG: no [testcpu] end within $((TMO+30))s — force-killing (reboot-loop leg?)" >>"$log"
            kill -9 "$pid" 2>/dev/null; break
        fi
        sleep 2
    done
    wait "$pid" 2>/dev/null
}

# 레그의 실제 CPU 모델 — 기대와 다르면 대조가 아니다: 멈춘다.
legcpu() { # $1=log $2=HV_ONLY|JIT_ONLY
    local got; got=$(grep -a -m1 -oE "guest runs on: [A-Z_]+" "$1" | sed 's/guest runs on: //')
    if [ "$got" != "$2" ]; then
        echo "campaign: ★레그 CPU 모델이 «${got:-(없음)}» (기대 $2) — 대조가 아니다, 중단 ($1)" | tee -a "$RES"
        exit 3
    fi
}

# ★클래스마다 디스크 이미지 둘(fixture + GPT 사본, 합쳐 GB 단위)을 만든다 — 다음 클래스로 넘어갈 때 앞 클래스의 것을 지운다.
#   안 지우면 수십 클래스에서 디스크가 가득 찬다 (2026-09-26: 19 클래스 중 마지막 둘이 «남은 공간 없음» 으로 빌드 실패).
PREV_IMGS=()
drop_prev_imgs() { [ ${#PREV_IMGS[@]} -gt 0 ] && rm -f -- "${PREV_IMGS[@]}"; PREV_IMGS=(); }

echo "== campaign start $(date '+%H:%M:%S')  COUNT=$COUNT ==" | tee "$RES"
# ★VMM 을 «지금의» 트리로 빌드한다 — 이 스크립트가 쓰는 것은 build/kvm-vmm 이라, 빌드 없이 돌면 직전 바이너리로 돈다.
#   (레그의 엔진은 빌드와 무관하다 — TEST_ENGINE 이 정하고 legcpu 가 확인한다.)
if [ -n "${OSA_VMM:-}" ]; then
    [ -x "$OSA_VMM" ] || { echo "campaign: OSA_VMM=$OSA_VMM 가 실행 파일이 아니다" | tee -a "$RES"; exit 2; }
elif ! make --no-print-directory pivot >"$OUT/vmm.build" 2>&1; then
    echo "campaign: make pivot 실패 — $OUT/vmm.build" | tee -a "$RES"; exit 2
fi
for C in "${CLASSES[@]}"; do
    drop_prev_imgs
    PREV_IMGS=("build/fixtures/$C-rm.img")
    INI=experiments/ini/cpu/$C-rm.ini
    [ -f "$INI" ] || { echo "$C: NO-INI ($INI)"; echo "$C SKIP no-ini" >>"$RES"; continue; }
    echo "---- $C  $(date '+%H:%M:%S') ----"
    # build COM + real-mode fixture + GPT image
    bash tools/build-testcpu-fixture.sh "$C" </dev/null >"$OUT/$C.build" 2>&1
    if [ $? -ne 0 ]; then echo "$C FAIL build-fixture (see $OUT/$C.build)" >>"$RES"; continue; fi
    # The class's machine folder (META_MOUNT · disks/ — DESIGN-INSTALL-LAYOUT.md), made
    # fresh; dropped at the end of the class (the rm -rf "$STAGE" lines below).
    STAGE=$(make --no-print-directory print-machine-dir CONFIG="$INI" 2>/dev/null)
    make --no-print-directory machine-dir CONFIG="$INI" </dev/null >>"$OUT/$C.build" 2>&1
    if [ $? -ne 0 ] || [ ! -f "$STAGE/TOPOLOGY.INI" ]; then echo "$C FAIL build-machine-dir (see $OUT/$C.build)" >>"$RES"; STAGE=""; continue; fi
    STAGE=$(realpath "$STAGE")
    HD=$(tools/config.py kvm-host-disks "$INI" 2>/dev/null)

    # ★LEGS=i — JIT 체크섬 레그만 (대조 없음).  «블록을 내게 하는» 판 — 번역 바이트 대조(JIT_XDUMP 탐침)처럼 결과가 레그 밖에 있을 때.
    if [ "${LEGS:-}" = i ]; then
        TMO=$IWIN run "$OUT/$C.i.log" TEST_ENGINE="cksum,engine=JIT,count=$COUNT"
        echo "$C  I-ONLY(end=$(grep -acE '\[[a-z0-9]+\] end$' "$OUT/$C.i.log"))" | tee -a "$RES"
        [ -n "${STAGE:-}" ] && rm -rf "$STAGE"; STAGE=""
        continue
    fi

    # ── tcpuirqv: V86 IRQ-delivery KNOWN-ANSWER self-check ────────────────────
    # No faithful HV golden (KVM #GPs on async injection into V86, DESIGN-TESTCPU-MODES §6.1), so the
    # golden-diff and sweep do not apply.  Run ONLY the jit leg; the COM checks
    # the delivered 9-dword V86 frame against the SDM known answer itself and
    # emits `[testcpu] selfcheck P=<pass> F=<fail>` — assert F=0 and P=NFORMS.
    # ★tcpudevw (§pte-watch, 2026-09-27) — 같은 모양: 정답은 우리 모델(86Box 규칙: 장치 변환은 캐시하지 않는다)이고
    #   HV 는 실 CPU TLB 라 골든이 못 된다.  JIT 레그만 · 폼마다 pass/FAIL · selfcheck.
    # ★tcpux87s (§x87m-res, 2026-09-27) — 걸친 x87 저장: 같은 명령의 «안 걸친» 자리 결과가 정답 (빠른 길 대 staging+레시피 12).
    # ★tcpuflat (§flat-guard, 2026-09-29) — 블록 안에서 FLAT 이 뒤집히는 적재: 체크섬(JIT 빌드는 두 레그 다 JIT)·스윕(1 명령 블록)
    #   둘 다 그 자리를 못 만든다.  정답(읽은 값 = 넣은 값)을 시험이 안다.
    # ★tcputspf (2026-10-21) — 같은 모양: KVM 의 태스크 스위치 에뮬레이터는 «커밋 뒤 서술자 #PF» 에서 스위치를
    #   아예 안 해 골든이 못 된다.  정답 = Bochs·86Box·QEMU 일치 (tcputspf.c 머리말).
    if [ "$C" = tcpuirqv ] || [ "$C" = tcpudevw ] || [ "$C" = tcpux87s ] || [ "$C" = tcpuflat ] || [ "$C" = tcputspf ]; then
        TMO=$IWIN run "$OUT/$C.i.log" TEST_ENGINE=cksum,engine=JIT
        legcpu "$OUT/$C.i.log" JIT_ONLY
        SC=$(grep -aoE 'selfcheck P=[0-9a-f]+ F=[0-9a-f]+' "$OUT/$C.i.log" | tail -1)
        SP=$(echo "$SC" | sed -n 's/.*P=\([0-9a-f]*\).*/\1/p')
        SFa=$(echo "$SC" | sed -n 's/.*F=\([0-9a-f]*\).*/\1/p')
        NF=$(grep -acE '^\[testcpu\] [a-z0-9_]+ (pass|FAIL )' "$OUT/$C.i.log")
        IEND=$(grep -ac '\[testcpu\] end' "$OUT/$C.i.log")
        if [ "${SFa:-x}" = 00 ] && [ -n "${SP:-}" ] && [ "$SP" != 00 ] && [ "$IEND" -ge 1 ]; then
            echo "$C  SELFCHECK-PASS(P=$SP F=$SFa forms=$NF end=$IEND)" | tee -a "$RES"
        else
            echo "$C  SELFCHECK-FAIL(P=${SP:-?} F=${SFa:-?} forms=$NF end=$IEND — see $OUT/$C.i.log)" | tee -a "$RES"
        fi
        [ -n "${STAGE:-}" ] && rm -rf "$STAGE"; STAGE=""
        continue
    fi

    # ── ★tcpuctx (§win-ctx, 2026-10-04) — CR3 맥락 사이의 무효화 KNOWN-ANSWER.  정답이 «아키텍처» 라(MOV CR3·INVLPG 가
    #   비우기 사건) 실 CPU 도 같은 답을 내야 한다 → 두 레그 다 자기검사로 돌리고 둘 다 F=0 이어야 한다 (골든이 시험의 정답을
    #   실기로 검산한다 — tcpudevw 와 다른 점).
    if [ "$C" = tcpuctx ] || [ "$C" = tcpuctxp ] || [ "$C" = tcpulg ]; then   # tcpuctxp = PAE 판 (§ptw-pae) · tcpulg = 큰 페이지 (§win-large)
        TMO=$GWIN run "$OUT/$C.g.log" TEST_ENGINE=cksum,engine=HV
        legcpu "$OUT/$C.g.log" HV_ONLY
        TMO=$IWIN run "$OUT/$C.i.log" TEST_ENGINE=cksum,engine=JIT
        legcpu "$OUT/$C.i.log" JIT_ONLY
        V=""
        for L in g i; do
            SC=$(grep -aoE 'selfcheck P=[0-9a-f]+ F=[0-9a-f]+' "$OUT/$C.$L.log" | tail -1)
            SP=$(echo "$SC" | sed -n 's/.*P=\([0-9a-f]*\).*/\1/p')
            SFa=$(echo "$SC" | sed -n 's/.*F=\([0-9a-f]*\).*/\1/p')
            EN=$(grep -ac '\[testcpu\] end' "$OUT/$C.$L.log")
            if [ "${SFa:-x}" = 00 ] && [ -n "${SP:-}" ] && [ "$SP" != 00 ] && [ "$EN" -ge 1 ]; then V="$V $L:P=$SP"; else V="$V $L:FAIL(P=${SP:-?} F=${SFa:-?} end=$EN)"; fi
        done
        case "$V" in *FAIL*) echo "$C  SELFCHECK-FAIL($V — see $OUT/$C.{g,i}.log)" | tee -a "$RES" ;;
                     *)      echo "$C  SELFCHECK-PASS($V)" | tee -a "$RES" ;; esac
        [ -n "${STAGE:-}" ] && rm -rf "$STAGE"; STAGE=""
        continue
    fi

    # ── 자기검사형(`*sem`·smcflag): 골든 HV 레그와 JIT 레그의 «자기 줄» 을 통째로 대조 ──
    # 폼마다 `[<tag>] <form> val=… flg=…` 류를 찍고 `[<tag>] end` 로 끝난다 (checksum 판정기의
    # `[testcpu] … cksum=` 이 없다).  sweep 은 뜻이 없다 (마커가 없다).  판정 = 두 레그의
    # `[<tag>] ` 줄 집합이 같고 둘 다 end 에 닿음.
    if [[ "$C" == *sem || "$C" == smcflag ]]; then
        TMO=$GWIN run "$OUT/$C.g.log" TEST_ENGINE=cksum,engine=HV
        legcpu "$OUT/$C.g.log" HV_ONLY
        TMO=$IWIN run "$OUT/$C.i.log" TEST_ENGINE=cksum,engine=JIT
        legcpu "$OUT/$C.i.log" JIT_ONLY
        GL=$(grep -aE "^\[$C\] " "$OUT/$C.g.log" | grep -avE '^\[[a-z0-9]+\] (begin|end)$' | wc -l)
        IL=$(grep -aE "^\[$C\] " "$OUT/$C.i.log" | grep -avE '^\[[a-z0-9]+\] (begin|end)$' | wc -l)
        GEND=$(grep -acE "^\[$C\] end$" "$OUT/$C.g.log")
        IEND=$(grep -acE "^\[$C\] end$" "$OUT/$C.i.log")
        GAP=$(grep -ac '\[test-gap\]\|FREEZE on uncovered' "$OUT/$C.i.log")
        if [ "$GL" -gt 0 ] && [ "$GEND" -ge 1 ] && [ "$IEND" -ge 1 ] && [ "$GAP" = 0 ] && \
           diff <(grep -aE "^\[$C\] " "$OUT/$C.g.log") <(grep -aE "^\[$C\] " "$OUT/$C.i.log") >/dev/null; then
            echo "$C  SEM-PASS($GL lines,end g=$GEND i=$IEND)" | tee -a "$RES"
        else
            echo "$C  SEM-FAIL(g=$GL i=$IL gap=$GAP end g=$GEND i=$IEND — see $OUT/$C.{g,i}.log)" | tee -a "$RES"
        fi
        [ -n "${STAGE:-}" ] && rm -rf "$STAGE"; STAGE=""
        continue
    fi

    # ① checksum: golden vs jit, diff form cksum lines
    TMO=$GWIN run "$OUT/$C.g.log" TEST_ENGINE="cksum,engine=HV,count=$COUNT"
    legcpu "$OUT/$C.g.log" HV_ONLY
    TMO=$IWIN run "$OUT/$C.i.log" TEST_ENGINE="cksum,engine=JIT,count=$COUNT"
    legcpu "$OUT/$C.i.log" JIT_ONLY
    # Compare only the oracle-valid forms: drop the HV-golden-excluded lines
    # (see HV_GOLDEN_EXCLUDE) from BOTH legs before counting/diffing.
    # grep -a on EVERY log read: device chatter (SB16/FWCFG) or a UTF-8 em-dash
    # occasionally plants a NUL / high byte in a leg's log, and grep without -a then
    # treats the whole file as binary and prints NOTHING — a FALSE CKSUM-FAIL(g=0)
    # even when the golden and jit cksum lines are byte-identical.
    GF=$(grep -aE '^\[testcpu\] [a-z0-9_]+ cksum=' "$OUT/$C.g.log" | grep -cvE "$HV_GOLDEN_EXCLUDE")
    IF=$(grep -aE '^\[testcpu\] [a-z0-9_]+ cksum=' "$OUT/$C.i.log" | grep -cvE "$HV_GOLDEN_EXCLUDE")
    XCL=$(grep -aE '^\[testcpu\] [a-z0-9_]+ cksum=' "$OUT/$C.i.log" | grep -cE "$HV_GOLDEN_EXCLUDE")
    GEND=$(grep -ac '\[testcpu\] end' "$OUT/$C.g.log")
    IEND=$(grep -ac '\[testcpu\] end' "$OUT/$C.i.log")
    GAP=$(grep -ac '\[test-gap\]' "$OUT/$C.i.log")
    if [ "$GF" -gt 0 ] && [ "$GF" = "$IF" ] && \
       diff <(grep -aE '^\[testcpu\] [a-z0-9_]+ cksum=' "$OUT/$C.g.log" | grep -vE "$HV_GOLDEN_EXCLUDE") \
            <(grep -aE '^\[testcpu\] [a-z0-9_]+ cksum=' "$OUT/$C.i.log" | grep -vE "$HV_GOLDEN_EXCLUDE") >/dev/null; then
        CK="CKSUM-PASS($GF forms,gap=$GAP,end g=$GEND i=$IEND)"
        [ "$XCL" -gt 0 ] && CK="$CK CKSUM-EXCL($XCL HV-not-golden)"
    else
        CK="CKSUM-FAIL(g=$GF i=$IF gap=$GAP end g=$GEND i=$IEND)"
    fi

    # ② sweep: markverify mismatch must be 0 and reach [testcpu] end
    TMO=$SWIN run "$OUT/$C.s.log" TEST_ENGINE="sweep:8,${SWEEP:-test=JIT,ref=HV}"
    legcpu "$OUT/$C.s.log" JIT_ONLY
    MIS=$(grep -acE '\[markverify\] MISMATCH' "$OUT/$C.s.log")
    SEND=$(grep -ac '\[testcpu\] end' "$OUT/$C.s.log")
    SCMP=$(grep -ac '\[markverify\] first case compared' "$OUT/$C.s.log")   # 0 = 한 건도 대조 안 함
    # ★★sweep 레그의 자가검사도 «본다» — 여기가 **폴백 경로**다.
    #   markverify 는 블록을 1 명령으로 자르므로 STI 가 **절대 융합 못 한다**
    #   (예산 예외가 `max_insn > 1u` 로 markverify 를 명시적으로 제외한다).  즉
    #     · 체크섬 레그(상한 없음) = 융합 경로
    #     · sweep 레그(상한 1)      = 런타임 `int_shadow` 폴백 경로
    #   둘을 다 봐야 그림자 계약이 «양쪽 길에서» 지켜지는지 안다.
    #   ★이 방식은 **영구적**이다: 「지금 커버리지 밖인 명령」으로 폴백을 강제하면
    #     커버리지가 늘 때 그 폼이 조용히 융합으로 넘어가 테스트가 무력화된다.
    #     1 명령 상한은 그 오라클의 «정의» 라 그런 일이 없다.
    SCS=$(grep -aoE 'selfcheck P=[0-9a-f]+ F=[0-9a-f]+' "$OUT/$C.s.log" | tail -1)
    SSBAD=""
    if [ -n "$SCS" ]; then
        SSP=$(echo "$SCS" | sed -n 's/.*P=\([0-9a-f]*\).*/\1/p')
        SSF=$(echo "$SCS" | sed -n 's/.*F=\([0-9a-f]*\).*/\1/p')
        [ "${SSF:-x}" = 00 ] && [ -n "${SSP:-}" ] && [ "$SSP" != 00 ] || \
            SSBAD="★SWEEP-SELF-FAIL(P=${SSP:-?} F=${SSF:-?} — 폴백 경로.  grep SELF-FAIL $OUT/$C.s.log)"
    fi
    if [ -n "$SSBAD" ];                        then SW="$SSBAD"; \
    elif [ "$MIS" = 0 ] && [ "$SEND" -ge 1 ] && [ "$SCMP" = 0 ]; then SW="SWEEP-EMPTY(대조 0 건 — sweep 이 이 클래스를 검증하지 않는다)"; \
    elif [ "$MIS" = 0 ] && [ "$SEND" -ge 1 ];  then SW="SWEEP-PASS(end)"; \
    elif [ "$MIS" = 0 ]; then SW="SWEEP-INCOMPLETE(mis=0 no-end — raise SWIN)"; \
    else SW="SWEEP-FAIL(mis=$MIS end=$SEND)"; fi

    # ③ ★★알려진 정답 자가검사 — 클래스가 그걸 찍으면 **반드시 확인한다**.
    #   찍기만 하고 아무도 안 보면 그건 계측이 아니라 장식이다.
    #   ★그리고 이건 «차분» 이 아니라 **단언**이라, 골든 레그가 무엇이든(HV 든
    #   JIT 든) 문다.  CKSUM 은 두 레그가 같은 방향으로 틀리면 통과한다 —
    #   `DEBUG_EXEC_MODE=JIT` 빌드에서 실제로 그랬다 (2026-09-02: STI 그림자 융합이
    #   Win95 를 죽이는 동안 tcpuirq 는 CKSUM-PASS 였다).
    SC=$(grep -aoE 'selfcheck P=[0-9a-f]+ F=[0-9a-f]+' "$OUT/$C.i.log" | tail -1)
    if [ -n "$SC" ]; then
        SP=$(echo "$SC" | sed -n 's/.*P=\([0-9a-f]*\).*/\1/p')
        SFa=$(echo "$SC" | sed -n 's/.*F=\([0-9a-f]*\).*/\1/p')
        if [ "${SFa:-x}" = 00 ] && [ -n "${SP:-}" ] && [ "$SP" != 00 ]; then
            CK="$CK SELF-PASS(P=$SP)"
        else
            CK="$CK ★SELF-FAIL(P=${SP:-?} F=${SFa:-?} — grep SELF-FAIL $OUT/$C.i.log)"
        fi
    fi

    echo "$C  $CK  $SW" | tee -a "$RES"
    [ -n "${STAGE:-}" ] && rm -rf "$STAGE"; STAGE=""
done
drop_prev_imgs
echo "== campaign done $(date '+%H:%M:%S') ==" | tee -a "$RES"
