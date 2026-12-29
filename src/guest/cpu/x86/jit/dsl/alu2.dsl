// ALU2 — 2-피연산자 ALU 의 메모리 RMW proc (add/or/adc/sbb/and/sub/xor).
//
// 언어 설명: docs/cpu/dsl/LANGUAGE.md

// ── compute 축 ──────────────────────────────────────────────────────────────
//
// ★**멤버는 «자리» 를 받는다** — 값이 아니라.  그래서 「목적지를 읽는가」와
//   「되쓰는가」가 선언이 아니라 **유도**된다: 왼쪽에 나오면 쓰기, 식 안에 나오면
//   읽기.  `reads_dst`/`writes_back` 같은 속성이 아예 필요 없다 (블록 성형도 이 write-set 에서 유도한다).
//
// ★플래그는 «연산자에서 유도» 된다 (각 비트는 유도 · 보존 · `undef` 중 하나다).  손으로 적힌 것은 유도되지 않는 하나뿐
//   이다: AND/OR/XOR 의 AF 를 SDM 이 미정의로 둔다.  실리콘(HV)이 0 으로
//   지우므로 `undef(0)` — 대입과 오라클 마스크가 «같은 텍스트» 에서 나온다.


include "prelude.dsl";

fn fixed<w: width>(r: gpr_num) -> place<w> {
    return GPR<w>[r];
}

// 메모리 RMW 의 일곱 (alu_fn 에서 cmp·test·mov 를 뺀 것 — 몸은 alu_fn 과 같다; family 는 부분집합을 못 받는다)
family alu_rmw_fn(d, s) {
    add  { d = d + s; }
    or   { d = d | s;               FLAG.AF = undef(0); }
    adc  { d = addc(d, s, FLAG.CF); }
    sbb  { d = subb(d, s, FLAG.CF); }
    and  { d = d & s;               FLAG.AF = undef(0); }
    sub  { d = d - s; }
    xor  { d = d ^ s;               FLAG.AF = undef(0); }
}

// ★메모리 RMW(목적지 MEM) proc — 축(폭 · f)을 가진 몸을 한 번 부르고 안에서 인라인 RMW 하나로 끝난다.
//   셸은 EA «오프셋» 을 RSI 로 (세그먼트는 굽기 열쇠) · 즉치는 값 인자(parg 1)로 넘긴다 — proc 은 그 칸을
//   레지스터에 올려 `op [mem], r` 로 쓴다.  cmp·test·mov 는 RMW 가 아니라 축에 없다.
proc alu2m_p<w: width, f: alu_rmw_fn>(dst: mem<w>, src: arg<1, w>) -> u64 opcall {
    f(dst, src);
    done;
}

// ★메모리 RMW · 원천 레지스터: 레지스터 «번호» 는 굽기 열쇠다 (proc 이 그 집 레지스터를 곧장 쓴다 — 분기 없음).
//   proc 색인 = ((특수화·2 + pe)·8 + 레지스터)·6 + 세그.
proc alu2mr_p<w: width, f: alu_rmw_fn>(dst: mem<w>, src: reg<w>) -> u64 opcall {
    f(dst, src);
    done;
}
