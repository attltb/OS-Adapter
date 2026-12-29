// STRIO — 장치 포트와 «움직이는 자리» 사이의 전송.  REP INS/OUTS (6C~6F) «런» proc.
//
// ★상대가 `STR` 자리라 놓인 값을 **자리로 옮겨야** 하고, INS/OUTS 는 AX 를 바꾸지 않는다.
//   페이싱 · 부분 되쓰기는 겹(`str_tok_port`·`strio_elem`) 안이다.
// ★rip 은 **원소가 아니라 명령의 것**이다 — 원소는 rip 을 안 올린다.
//
// 대응하는 손으로 쓴 C: `do_insouts` (handlers.c) — 규칙의 기준이다.


include "places.dsl";
axis addr_size { A16 | A32 }

// ── 자리 ────────────────────────────────────────────────────────────────────
//
// ★INS 의 목적지는 **ES 고정**이고(오버라이드가 없다), OUTS 의 원천은 **DS 기본이고
//   접두사가 덮는다** — `string`이 이미 그렇게 갈라 놓았다.

fn di_place<w: width, a: addr_size>() -> place<w> {
    return STR<w>[ES : DI<a>];
}

fn si_place<w: width, a: addr_size>(seg: seg_num) -> place<w> {             // DS 기본 — 디코더가 정리한 값
    return STR<w>[seg : SI<a>];
}

// ── 포트 ────────────────────────────────────────────────────────────────────
//
// ★★**포트는 «자리» 가 아니라 프리미티브다.**  모든 IO 포트 접근이 통하는 공통 경로는
//   `ioport_dispatch` **하나**이고 JIT 이 할 일은 그것을 부르는 것뿐이다.
// ★인수는 «움직이는 자리» 그 자체다 — 겹이 거기서 끝점을 푼다
//   (`jit_helper_strio_elem`: 슬롯·주소크기·세그먼트 한 바이트 + 폭 + 방향).
//   포트(DX)는 인코딩이 안 적는 **암묵 자리**라 인수가 아니다.

family ins_fn(p)  { ioin  { strio_in(p);  } }
family outs_fn(p) { ioout { strio_out(p); } }

// ── ★★«런» — REP INS/OUTS ─────────────────────────────────────────────────────────
//
// `string.dsl` 의 런 proc 과 **같은 모양**이고 새 어휘가 0 이다: 계수 자리
// `fixed_a<a>` · 토큰 하나 · `bulk_run` · 실제로 돈 만큼의 전진 · CX 감산 ·
// `done`/`again`.  다른 것은 멤버가 대입이 아니라 **장치 프리미티브**
// (`strio_in(p)`)라는 것뿐이다.
//
// ★그래서 벌크의 «따름정리» 가 한 칸 달라진다.  토큰이 증명한 것은 메모리 쪽
//   (「한 페이지 · RAM · 연속 · 정렬」)이고, 포트 쪽은 하드웨어도 **원소마다 순서대로**
//   친다 — 벌크(`str_tok_port`)가 하는 것이 정확히 그것이다(같은 순서로 N 번
//   `ioport_dispatch`).  ∴ 「통째로」가 「하나씩」과 관측상 같다는 근거가 memcpy 의
//   그것과 다르다: 메모리는 토큰의 증명, 포트는 **순서 보존**.
// ★장치 목적지(MMIO)는 토큰이 사양한다 — 포트 런의 메모리 쪽은 RAM 뿐이다
//   (`run_mmio_tokens` 가 «copy» 만 장치 런으로 세는 그 규칙).  그때 count 0 →
//   원소 하나(`strio_in(dst)`)가 받는다 — 원소 겹은 MMIO 자리도 푼다.
// ★#GP(IOPL) 은 벌크가 전송 «전» 에 보고 count 0 으로 물러선다 — 그러면 원소
//   겹(`strio_elem`)이 같은 검사를 하고 폴트를 **무장한 채 bail** 한다.  rip 은 이
//   명령이고, 전송은 하나도 안 났다.
// ★REP 의 정책(CX==0 · DF · TF · 감산 · `again`)은 `string.dsl` 의 그 절 그대로다.

fn fixed_a<a: addr_size>(r: gpr_num) -> place {
    if a is A16 { return GPR<2>[r]; }
    else        { return GPR<4>[r]; }
}

proc ins_run_p<w: width, a: addr_size, f: ins_fn>() -> u64 opcall {
    place dst = di_place<w, a>();
    place cx  = fixed_a<a>(1);                 // CX / ECX
    if cx == 0 { done; }
    var n = 0;
    if !FLAG.DF and !FLAG.TF {
        // ★단일-자리 튜플 토큰 + bulk_run(port).  포트(DX)는 bulk_port 가 gpr[2]
        //   에서 내부로.  순방향 전용.
        token t = elems((dst), cx);
        n = bulk_run(f, t, w);
        advance dst by n * w;
    }
    if n == 0 {
        f(dst);
        if FLAG.DF { advance dst by -w; } else { advance dst by w; }
        n = 1;
    }
    cx = cx - n;
    if cx == 0 { done; } else { again; }
}

proc outs_run_p<w: width, a: addr_size, f: outs_fn>(seg: seg) -> u64 opcall {
    place src = si_place<w, a>(seg);
    place cx  = fixed_a<a>(1);                 // CX / ECX
    if cx == 0 { done; }
    var n = 0;
    if !FLAG.DF and !FLAG.TF {
        // ★단일-자리 튜플 토큰 + bulk_run(port).  포트(DX)는 bulk_port 가 gpr[2] 에서.
        token t = elems((src), cx);
        n = bulk_run(f, t, w);
        advance src by n * w;
    }
    if n == 0 {
        f(src);
        if FLAG.DF { advance src by -w; } else { advance src by w; }
        n = 1;
    }
    cx = cx - n;
    if cx == 0 { done; } else { again; }
}
