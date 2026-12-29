include "prelude.dsl";
fn fixed<w: width>(r: gpr_num) -> place<w> { return GPR<w>[r]; }

// 기준 — 덧셈 «없는» 주소
op base<w: width{2|4}, sk: opnd_kind{MEM}>(o0: opnd<sk, w>) {
    place acc = fixed<w>(0);
    var t = acc;                      // 자리를 읽으면 `val`
    place p = MEM<w>[o0.seg : o0.ea];
    acc = p + t;
    done;
}

// 「값에 달린 주소」 — `ea + t`
op addr<w: width{2|4}, sk: opnd_kind{MEM}>(o0: opnd<sk, w>) {
    place acc = fixed<w>(0);
    var t = acc;
    place p = MEM<w>[o0.seg : o0.ea + t];
    acc = p + t;
    done;
}
