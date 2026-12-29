// ㉠ 이 2 번(`fn operand_at`)으로 없어지는가 — C 백엔드에 물려 재는 프로브.
// `addr.dsl` 과 «같은 프로그램» 이고 표면만 fn 으로 바꿨다.
include "prelude.dsl";
fn fixed<w: width>(r: gpr_num) -> place<w> { return GPR<w>[r]; }

fn operand_at<k: opnd_kind, w: width>(o: opnd<k, w>, d: val) -> place<w> {
    if k is MEM { return MEM<w>[o.seg : o.ea + d]; }
}

op addrfn<w: width{2|4}, sk: opnd_kind{MEM}>(o0: opnd<sk, w>) {
    place acc = fixed<w>(0);
    var t = acc;
    place p = operand_at<sk, w>(o0, t);
    acc = p + t;
    done;
}
