// BIT — 비트 하나를 «본다/고친다».  BT/BTS/BTR/BTC + BSWAP.
//
// ★축을 **REG 목적지로 제한**한다: MEM 목적지는 비트
//   오프셋이 자리의 «주소를 움직인다» (`byte_disp = (off & ~(bits-1))/8`) — 그건
//   `advance`(string)와도 다른 새 층이고, 이 셰이프가 청구하지 않는다.  정본
//   `ih_bt_family` 가 그 폼을 그대로 진다.
//
// 대응하는 손으로 쓴 C: `ih_bt_family` (REG 갈래) · `ih_bswap`.




// ── compute 축 ──────────────────────────────────────────────────────────────
//
// ★CF 만 «낸다».  ZF 는 **보존**되고(규격이 그렇게 못박았다) OF/SF/AF/PF 는 미정의다
//   — 셋째 상태(`preserves`)와 미정의가 한 멤버에 같이 서는 첫 자리다.
// ★`bt` 는 **되쓰지 않는다** — `alu2` 의 `cmp` 와 같은 모양(`flags(...)`)이다.


include "prelude.dsl";
family bit_fn(d, n) {
    bt  { flags(bt(d, n));   FLAG.OF = undef; FLAG.SF = undef; FLAG.AF = undef; FLAG.PF = undef; }
    bts { d = bts(d, n);     FLAG.OF = undef; FLAG.SF = undef; FLAG.AF = undef; FLAG.PF = undef; }
    btr { d = btr(d, n);     FLAG.OF = undef; FLAG.SF = undef; FLAG.AF = undef; FLAG.PF = undef; }
    btc { d = btc(d, n);     FLAG.OF = undef; FLAG.SF = undef; FLAG.AF = undef; FLAG.PF = undef; }
}

op bitop<w: width{2|4}, f: bit_fn, dk: opnd_kind{REG|MEM}, nk: opnd_kind{REG|IMM}>
       (o0: opnd<dk, w>, o1: opnd<nk, w>) {
    place num = operand<nk, w>(o1);
    if dk is MEM {
        if nk is REG {
            var bo = sext<w>(num);
            var bd = asr(bo & ~(w * 8 - 1), 3);
            place dst = MEM<w>[o0.seg : o0.ea + bd];
            f(dst, num);
        }
        if nk is IMM { place dst = operand<dk, w>(o0); f(dst, num); }
    }
    if dk is REG { place dst = operand<dk, w>(o0); f(dst, num); }
    done;
}

// 특수화 2(w) × 4(f) × 1(dk) × 2(nk) = 16.

// ── BSWAP — 바이트 순서를 뒤집는다.  플래그를 하나도 안 낸다 ────────────────

family bswap_fn(d) {
    bswap { d = bswap(d); }
}

op bswapop<w: width{2|4}, f: bswap_fn, dk: opnd_kind{REG}>
       (o0: opnd<dk, w>) {
    place dst = operand<dk, w>(o0);
    f(dst);
    done;
}

// 특수화 2(w) × 1(f) × 1(dk) = 2.
