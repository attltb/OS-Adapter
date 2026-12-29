# DSL 프로브 — §②③ 「값에 달린 주소」 슬라이스의 근거

이 디렉터리의 파일들이 2026-09-09 세션의 **판단 근거**다.  전부 일회성 프로브이고
빌드에 안 들어간다.  `.dsl` 은 `include "prelude.dsl"` 때문에 **dsl 디렉터리 안에서**
돌려야 한다.

## 돌리는 법

```sh
# .dsl 프로브 — dsl 소스 옆에 두고 돌린다
D=src/guest/cpu/x86/jit/dsl
cp experiments/dsl-probe/bit/*.dsl experiments/dsl-probe/walls/*.dsl $D/
( cd $D && python3 ../../../../../../tools/dslc.py <파일>.dsl --out-emit /tmp/out.inc )
rm -f $D/{bit_mem,bitp,bitp2,walls,addr,l2addr}.dsl     # ★끝나면 지운다
```

## 무엇이 무엇인가

| 파일 | 무엇을 재나 | 나온 값 |
|---|---|---|
| `walls/walls.dsl` | 벽 ①②의 **표면 셋**을 한 파일에: `operand<>()`(pA) · 날 `MEM<w>[…]`(pB) · `if` 안의 자리(pC) | 셋 다 컴파일되고 **pA ≡ pC 는 생성물이 완전 동일** |
| `walls/addr.dsl` | 「값에 달린 주소」의 **생산자** — `MEM[seg:ea]`(base) 대 `MEM[seg:ea+t]`(addr) | `a_.add_hr = 0u;` 대 **`a_.add_hr = JR_R8;`**, 나머지 몸통 동일 |
| `walls/l2addr.dsl` | 더한 값이 `var` 가 «아니면» L2 레인으로 새는가 | **거절**한다 (조용히 안 떨어뜨린다) |
| `walls/addrfn.dsl` | ★**(가-2) 착수 전**: 2 번(`fn operand_at`)이 ㉠을 없애 주나 | **아니다** — 백엔드에 닿지도 못한다.  `알 수 없는 값 파라미터 타입 `val`` (검사기) |
| `bit/bit_mr.dsl` | ★**(나) 의 MEM+REG op** 을 그대로 적은 것 — 축 `if` 가 없다 | (가-2) 뒤 **세 산출물 모두 컴파일**.  특수화 8 · emitter 골격 0 |
| `ea_probe.c` | 조립기가 낸 `add` 의 **바이트와 자리** | a32=1 → `41 03 F0`(`add esi,r8d`) · a32=0 → 거기에 `81 E6 FF FF 00 00`.  경계 앞뒤 동일 |
| `bit/bit_mem.dsl` | ★**6 번** — 오늘 `bit.dsl` 에 `dk:{REG\|MEM}` 과 주소 블록을 넣은 판 | 검사 통과, 그런데 **emitter 함수 17 → 0** |
| `bit/bitp.dsl` | 같은 것의 축소판(멤버 둘) | 〃 |
| `bit/bitp2.dsl` | 거기서 `bt`(=`flags(…)` 쓰는 유일한 멤버)를 뺀 판 | **둘째 벽**이 드러난다: 「`bts` 는 겹 호출이라 스크래치를 깬다」 |

## `ea_probe.c`

```sh
gcc -O2 -w -Isrc/host/shim -Itools/kvm-harness -Isrc -Ibuild \
    -Ithird_party/zydis/include -Ithird_party/zydis/src \
    -Ithird_party/zydis/dependencies/zycore/include -DZYAN_NO_LIBC \
    -o /tmp/ea_probe experiments/dsl-probe/ea_probe.c && /tmp/ea_probe
```

## (가-2) 의 네 «전/후» 를 직접 보는 법

```sh
D=src/guest/cpu/x86/jit/dsl
S=/tmp                                  # 아무 데나
# ① ㉢ — 덧셈이 조용히 사라지던 것.  `base`(덧셈 없음) 대 `addr`(덧셈 있음)
cp experiments/dsl-probe/walls/addr.dsl $D/
( cd $D && python3 ../../../../../../tools/dslc.py addr.dsl --out-c $S/addr.c )
rm -f $D/addr.dsl
grep -A2 "값에 달린 주소" $S/addr.c      # ← disp 이동.  (가-2) 전에는 두 함수가 이름만 달랐다

# ② ㉡ — `sext` 의 C 하강과 그 조각
cp experiments/dsl-probe/bit/bit_mr.dsl $D/
( cd $D && python3 ../../../../../../tools/dslc.py bit_mr.dsl --out-c $S/mr.c )
rm -f $D/bit_mr.dsl
grep -c DSL_PRIM_SXV $S/mr.c            # 2 — (가-2) 전에는 0 이었다 (링크 에러)
grep "bd =\|disp +=" $S/mr.c            # ← `(INT32)(bd)`.  전에는 `(INT32)(((UINT64)0))`
```
★`dsl_sxv` 를 `grep "static UINT64 dsl_sxv"` 로 세면 **0 이 나온다** — 산출물이
`static` 을 떼고 내보낸다.  `DSL_PRIM_SXV` 로 세라.

## 17 → 0 을 직접 세는 법

```sh
D=src/guest/cpu/x86/jit/dsl
cp experiments/dsl-probe/bit/bit_mem.dsl $D/
( cd $D && python3 ../../../../../../tools/dslc.py bit.dsl     --out-emit /tmp/a.inc \
        && python3 ../../../../../../tools/dslc.py bit_mem.dsl --out-emit /tmp/b.inc )
grep -c '^static int jed_bitop.*_seg' /tmp/a.inc /tmp/b.inc   # 17 · 0
grep    '조각.*내지 않는다' /tmp/b.inc                          # 이유가 이름으로 남는다
rm -f $D/bit_mem.dsl
```
