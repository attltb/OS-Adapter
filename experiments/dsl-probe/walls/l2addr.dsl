include "prelude.dsl";
family move_fn(d, s) { mov { d = s; } }
fn fixed<w: width>(r: gpr_num) -> place<w> { return GPR<w>[r]; }
// `t` 가 `var` 가 «아니다» — 자리 이름이라 L2 레인으로 간다
op l2<w: width{2|4}, sk: opnd_kind{MEM}, f: move_fn>(o0: opnd<sk, w>) {
    place acc = fixed<w>(0);
    place p = MEM<w>[o0.seg : o0.ea + acc];
    f(acc, p);
    done;
}
