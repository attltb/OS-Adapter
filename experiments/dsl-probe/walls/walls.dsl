include "prelude.dsl";

family move_fn(d, s) { mov { d = s; } }
fn stk2<w: width>() -> place<w> { return STK<w>[SS : SP]; }

// A — 오늘의 표면 (기준)
op pA<w: width{2|4}, dk: opnd_kind{REG|MEM}, f: move_fn>(o0: opnd<dk, w>) {
    place src = operand<dk, w>(o0);
    place dst = stk2<w>();
    f(dst, src);
    done;
}

// B — 벽② : 날 자원 첨자 (dk 를 MEM 으로 못박음)
op pB<w: width{2|4}, dk: opnd_kind{MEM}, f: move_fn>(o0: opnd<dk, w>) {
    place src = MEM<w>[o0.seg : o0.ea];
    place dst = stk2<w>();
    f(dst, src);
    done;
}

// C — 벽① : 자리가 `if` 안에 있다
op pC<w: width{2|4}, dk: opnd_kind{REG|MEM}, f: move_fn>(o0: opnd<dk, w>) {
    place dst = stk2<w>();
    if dk is MEM { place src = MEM<w>[o0.seg : o0.ea]; f(dst, src); }
    if dk is REG { place src = GPR<w>[o0.reg];         f(dst, src); }
    done;
}
