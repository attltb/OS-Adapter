// SYSDESC — «기술자» 부류.  여기 남은 것은 LAR / LSL (셀렉터 질의) proc 이다.
//
// ★규칙(기술자 걷기 · 권한 비교 · 타입 표)은 전부 **C 에 남는다** — 겹 `jit_helper_lar/lsl`.

include "prelude.dsl";
include "priv.dsl";

// ── LAR / LSL r, r/m16.  «셀렉터 질의» — ZF 가 답, 값은 ZF=1 일 때만 ──────────────
//
// ★겹이 두 가지를 낸다: **ZF**(질의의 답 — c->rflags 에 직접 쓴다) 와 **값**.  값은
//   ZF=1 일 때만 뜻이 있고, 그때만 목적지에 쓴다.  calc 는 `FLAG.x` 를 c->rflags 에서
//   읽고, 겹 호출 앞에서 잔류를 이미 내려 두었으므로 그 순서가 곧 올바른 값이다.
// ★목적지는 REG 뿐이다 (인코딩).  폭 2·4 — LAR 의 16 비트 폼은 access 바이트만.

family sq_fn(d, s) {
    lar { d = lar(s); }
    lsl { d = lsl(s); }
}

// ★셸이 셀렉터(parg 0)와 목적지의 지금 값(parg 1)을 «값» 으로 넘기고, proc 이 겹을 불러
//   ZF 를 세우고 ZF 로 둘 중 하나를 결과로 낸다 — 셸은 결과를 목적지에 그대로 쓴다.
//   레지스터 번호는 proc 의 축이 아니다.
proc sysdesc_sqv_p<w: width{2|4}, f: sq_fn>(sel: arg<0, 2>, old: arg<1, w>, dst: reg<w>) -> u64 opcall {
    var s = sel;
    var r = 0;
    f(r, s);
    if FLAG.ZF { dst = r; } else { dst = old; }
    done;
}
