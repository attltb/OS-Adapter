// PRELUDE — 셰이프들이 **공유하는 어휘**.  `include "prelude.dsl";` 로 끌어온다.
//
// ★헤더가 내놓는 것은 «어휘» 뿐이다 — `axis` · `type` · `fn` · `family`.
//   자리 레인 proc 은 여기 못 온다 (드라이버가 거절한다).

include "places.dsl";        // ★언어의 구멍 타입 — 이 헤더가 그 위에 선다

// ── 피연산자의 «종류» 축 ────────────────────────────────────────────────────
//
// ★세 경우를 **다 둔다**.  즉치 폼이 없는 명령은 그 사실을 *사용 지점*에서
//   `opnd_kind{REG|MEM}` 으로 말한다 — 「없는 경우는 축의 부재로 말한다」는
//   이 언어의 규칙 그대로이고, 그러면 헤더가 하나로 족하다.

axis opnd_kind { REG | MEM | IMM }

// ── 피연산자 하나의 «구멍» ──────────────────────────────────────────────────
//
// ★가드가 「이 특수화에 이 칸이 있나」를 말하고, 축이 「셋 중 정확히 하나가
//   참」임을 보장한다.
//
// ★★**칸이 전부 구멍인 것은 아니다**.  `reg`·`imm` 은 구멍이지만 `seg`·`ea` 는
//   번역기에게 건네는 **정보**다.  `MEM` 이 **둘 다** 요구한다 — 게스트 주소는
//   «세그먼트 : 오프셋» 이다.

type opnd<k: opnd_kind, w: width> = {
    reg: reg_slot   if k is REG,
    imm: imm_val<w> if k is IMM,
    seg: seg_num    if k is MEM,
    ea:  offset     if k is MEM,
}

fn operand<k: opnd_kind, w: width>(o: opnd<k, w>) -> place<w> {
    if k is REG { return GPR<w>[o.reg];        }
    if k is MEM { return MEM<w>[o.seg : o.ea]; }
    if k is IMM { return HOLE<w>[o.imm];       }
}
