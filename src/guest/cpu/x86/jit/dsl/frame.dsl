// FRAME — PUSHA / POPA 스택 proc.
//
// ★실기는 PUSHA 를 «푸시 여덟» 으로 돌고 슬롯 k 에서 #SS 를 내며 앞 슬롯은 써진 채
//   **SP 만 원복**한다.  그 «SP 원복» 은 머리의 §sp-undo 가 진다.
// ★POPA 의 슬롯 4 는 **읽지 않는다** — SDM 의사코드가 「ESP 를 올려 건너뛴다」다 (`spadd(w)`).

include "prelude.dsl";
fn fixed<w: width>(r: gpr_num) -> place<w> {
    return GPR<w>[r];
}

fn stk<w: width>() -> place<w> {
    return STK<w>[SS : SP];
}

// ★폭은 «오퍼랜드 크기» 다 — 스택 크기(SS.D)는 접근 구멍·`spset` 이 런타임에 읽는다.

// ── ★§stkproc — PUSHA: 블록에는 `call rel32` 하나, 여덟 번의 스택 접근은 proc 안 (스텁) ──────────
//   슬롯 4 = 원래 (E)SP — 첫 문장에서 읽어 둔다 (밀 때마다 SP 가 움직인다 · 폭 w 의 아래 바이트가 들어간다).
//   SP 를 먼저 커밋하고 다음 슬롯이 폴트하므로 머리가 §sp-undo 를 적는다 (`calc.needs_sp_undo` 의 스택 proc 규칙).
proc pusha_p<w: width{2|4}>() -> u64 opcall flagsafe {
    let sp0 = GPR<4>[4];
    STK<w>[SS : SP] = GPR<w>[0];
    STK<w>[SS : SP] = GPR<w>[1];
    STK<w>[SS : SP] = GPR<w>[2];
    STK<w>[SS : SP] = GPR<w>[3];
    STK<w>[SS : SP] = sp0;
    STK<w>[SS : SP] = GPR<w>[5];
    STK<w>[SS : SP] = GPR<w>[6];
    STK<w>[SS : SP] = GPR<w>[7];
    return 0;
}

// ── ★§stkproc — POPA (`pusha_p` 와 같은 규약).  슬롯 4 는 읽지 않고 SP 만 올린다 (`spadd`).
//   중간 슬롯이 폴트하면 앞에서 꺼낸 레지스터는 바뀐 채 · SP 는 머리의 §sp-undo 가 되돌린다.
proc popa_p<w: width{2|4}>() -> u64 opcall flagsafe {
    GPR<w>[7] = STK<w>[SS : SP];
    GPR<w>[6] = STK<w>[SS : SP];
    GPR<w>[5] = STK<w>[SS : SP];
    spadd(w);
    GPR<w>[3] = STK<w>[SS : SP];
    GPR<w>[2] = STK<w>[SS : SP];
    GPR<w>[1] = STK<w>[SS : SP];
    GPR<w>[0] = STK<w>[SS : SP];
    return 0;
}
