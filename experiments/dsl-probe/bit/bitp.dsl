include "prelude.dsl";
family bit_fn(d, n) {
    bt  { flags(bt(d, n));   FLAG.OF = undef; FLAG.SF = undef; FLAG.AF = undef; FLAG.PF = undef; }
    bts { d = bts(d, n);     FLAG.OF = undef; FLAG.SF = undef; FLAG.AF = undef; FLAG.PF = undef; }
}

op bitop<w: width{2|4}, f: bit_fn, dk: opnd_kind{REG|MEM}, nk: opnd_kind{REG|IMM}>
       (o0: opnd<dk, w>, o1: opnd<nk, w>) {
    place num = operand<nk, w>(o1);
    if dk is MEM {
        if nk is REG {
            // 정본: byte_disp = (bo & ~(bits-1)) / 8, bo 는 부호 있는 값
            var bo = sext<w>(num);
            var bd = asr(bo & ~(w * 8 - 1), 3);
            place dst = MEM<w>[o0.seg : o0.ea + bd];
            f(dst, num);
        }
        if nk is IMM {
            place dst = operand<dk, w>(o0);
            f(dst, num);
        }
    }
    if dk is REG {
        place dst = operand<dk, w>(o0);
        f(dst, num);
    }
    done;
}
