// (나) 의 **MEM+REG** op 을 그대로 적은 프로브 — 축 `if` 가 없다.
// ㉡·㉢ 을 C 백엔드에서 재는 자리.
include "prelude.dsl";
family bit_fn(d, n) {
    bt  { flags(bt(d, n));   FLAG.OF = undef; FLAG.SF = undef; FLAG.AF = undef; FLAG.PF = undef; }
    bts { d = bts(d, n);     FLAG.OF = undef; FLAG.SF = undef; FLAG.AF = undef; FLAG.PF = undef; }
    btr { d = btr(d, n);     FLAG.OF = undef; FLAG.SF = undef; FLAG.AF = undef; FLAG.PF = undef; }
    btc { d = btc(d, n);     FLAG.OF = undef; FLAG.SF = undef; FLAG.AF = undef; FLAG.PF = undef; }
}

op bitop_mr<w: width{2|4}, f: bit_fn, dk: opnd_kind{MEM}, nk: opnd_kind{REG}>
       (o0: opnd<dk, w>, o1: opnd<nk, w>) {
    place num = operand<nk, w>(o1);
    var bo = sext<w>(num);
    var bd = asr(bo & ~(w * 8 - 1), 3);
    place dst = MEM<w>[o0.seg : o0.ea + bd];
    f(dst, num);
    done;
}
