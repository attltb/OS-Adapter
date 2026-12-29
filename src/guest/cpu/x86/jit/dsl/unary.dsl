// UNARY — 한 자리 읽기-고쳐-쓰기.  INC / DEC / NOT / NEG 가 전부 이것이다.
//
// ★NOT 은 «플래그를 하나도 안 건드린다» — 보존 집합이 여섯 전부이고, 그러면
//   커밋 마스크가 **비어** 낼 코드가 없다.

// ── compute 축 ──────────────────────────────────────────────────────────────
//
// ★`inv` 는 x86 의 NOT 이다.  `not` 이 언어의 예약어라(`is not`) 이름을 바꿨다 —
//   니모닉과 프리미티브 이름의 대응은 어차피 번역기가 드는 표다.


include "prelude.dsl";
family unary_fn(d) {
    inc { d = inc(d); }          // CF 보존 · 나머지 다섯 유도
    dec { d = dec(d); }          // 〃
    inv { d = inv(d); }          // ★플래그를 하나도 안 건드린다 (보존 여섯)
    neg { d = neg(d); }          // 0 - d — 산술 여섯 전부 유도
}

// ★메모리 RMW proc — 축(폭 · f)을 가진 몸을 한 번 부르고, 안에서 인라인 RMW 하나로 끝난다.
//   셸은 EA «오프셋» 만 넘긴다 (메모리 피연산자 = 메모리 열쇠).  플래그는 proc 이 «낸 채» 나온다.
proc unarym_p<w: width, f: unary_fn>(dst: mem<w>) -> u64 opcall {
    f(dst);
    done;
}
