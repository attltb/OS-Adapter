// STRING — ★**자리가 «움직이는» 셰이프**.  STOS · LODS · SCAS · MOVS · CMPS 와 그 REP «런».
//
//   ① **자리가 ModRM 에서 오지 않는다.**  string 의 주소는 «세그먼트 + 인덱스 레지스터»
//      이고 ModRM 이 없다.  → 자리 종류 `STR`.
//   ② **자리가 움직인다.**  원소마다 인덱스가 ±폭 전진한다.  그건 계산의 결과를
//      되쓰는 것이 아니라 **자리 자신의 성질**이라 `advance` 로 적는다.
//
// ★**주소 크기 축** (a16/a32).  인덱스는 주소 크기로 접히고(`di & amask`), 그 접기를
//   빠뜨리면 16비트 STOSW 가 세그먼트 «밖» 으로 새어 나간다 (mode 12h stoswrap).
//
// ★★**정본에 없는 검사를 «넣지» 않는다.**  `do_string` 은 `seg_limit_vec` 를
//   부르지 않는다 — 평범한 접근(`lmem_get_i`)과 갈리는 자리다.


include "places.dsl";
axis addr_size { A16 | A32 }

// ── 자리 ────────────────────────────────────────────────────────────────────
//
// ★`STR<w>[seg : idx<a>]` — 세그먼트와 인덱스 레지스터로 이루어진 자리.
//   STOS 의 목적지는 세그먼트가 **ES 고정**이다 (오버라이드가 없다 — 그게 MOVS 의
//   원천(DS, 오버라이드 가능)과 갈리는 자리다).

fn di_place<w: width, a: addr_size>() -> place<w> {
    return STR<w>[ES : DI<a>];
}

// ★누산기 자리 — `sx`·`mul`과 «같은 선언» 이다.  인코딩이 안 적은 자리는
//   `.dsl` 이 스스로 세운다 (빌트인이 아니다 — 자리를 만드는 것은 언제나 `fn` 이다).
fn fixed<w: width>(r: gpr_num) -> place<w> {
    return GPR<w>[r];
}

// ── compute 축 ──────────────────────────────────────────────────────────────
//
// ★멤버가 하나이고 계산이 «없다» — `xchg`와 같은 자리다.  다른 것은 되쓰기가
//   교차하지 않고 «한 방향» 이라는 것뿐이다.

family move_fn(d, s) {
    mov { d = s; }
}

// ★누산기는 **암묵 자리**다 (`sx`·`mul`의 그것) — 인코딩이 안 적으므로
//   호출처가 줄 것이 없다.  폭은 니모닉이 정한다 (STOSB/W/D).

proc stos_p<w: width, a: addr_size, f: move_fn>() -> u64 opcall {
    place dst = di_place<w, a>();
    place src = fixed<w>(0);          // AL / AX / EAX
    f(dst, src);
    // ★자리의 전진.  방향은 DF 가 정하고, 접기는 주소 크기 축이 정한다.
    if FLAG.DF { advance dst by -w; } else { advance dst by w; }
    done;
}

// ── LODS / SCAS ──────────────────────────────────────────────────────────────
//
//   ① **자리를 읽는다** — 방향(write ↔ read)이 **선언이 아니라 유도**된다
//      (왼쪽에 나오면 쓰기, 식 안에 나오면 읽기).
//   ② **계산이 있는 멤버**가 «움직이는 자리» 를 먹는다 (SCAS = `flags(acc - mem)`).
//
// ★LODS 의 원천 세그먼트는 **DS 기본이고 접두사가 덮는다** — STOS/SCAS 의 ES 처럼
//   의미론이 못박은 것이 아니다.  디코더가 정리한 값이 `seg` 인자로 온다.

fn si_place<w: width, a: addr_size>(seg: seg_num) -> place<w> {             // DS 기본 — 접두사가 덮는다 (디코더가 정리한 값)
    return STR<w>[seg : SI<a>];
}

// ── compute 축 ──────────────────────────────────────────────────────────────

family cmp_fn(d, s) {
    cmp { flags(d - s); }            // ★값은 안 남고 플래그만 — `alu2` 의 `cmp` 다
}

proc lods_p<w: width, a: addr_size, f: move_fn>(seg: seg) -> u64 opcall {
    place dst = fixed<w>(0);          // AL / AX / EAX
    place src = si_place<w, a>(seg);
    f(dst, src);
    if FLAG.DF { advance src by -w; } else { advance src by w; }
    done;
}

proc scas_p<w: width, a: addr_size, f: cmp_fn>() -> u64 opcall {
    place acc = fixed<w>(0);
    place mem = di_place<w, a>();     // ★ES 고정 — 여기서는 «읽는다»
    f(acc, mem);
    if FLAG.DF { advance mem by -w; } else { advance mem by w; }
    done;
}

// ── MOVS / CMPS.  끝점이 «둘» 이다 ──────────────────────────────────────────
//
// ★자리 선언의 **순서가 계약**이다.  정본은 두 끝점을 «다 해결한 뒤» 부작용을
//   낸다(`str_probe` 둘 → `#AC` 둘 → 적재/저장).  섞이면 폴트 우선순위가 갈린다:
//   원천이 정렬 위반이고 목적지가 부재 페이지면 하드웨어는 **#PF 가 먼저**인데,
//   자리마다 probe→AC 로 내리면 #AC 가 먼저 나간다.  ∴ 백엔드의 하강 순서가
//   「자리 전부 probe → 자리 전부 AC」다.

proc movs_p<w: width, a: addr_size, f: move_fn>(seg: seg) -> u64 opcall {
    place src = si_place<w, a>(seg);     // ★원천을 «먼저» 선언한다 = 먼저 해결한다
    place dst = di_place<w, a>();
    f(dst, src);
    if FLAG.DF { advance src by -w; advance dst by -w; }
    else       { advance src by w;  advance dst by w;  }
    done;
}

proc cmps_p<w: width, a: addr_size, f: cmp_fn>(seg: seg) -> u64 opcall {
    place src = si_place<w, a>(seg);     // DS:SI — 뺄셈의 «왼쪽»
    place dst = di_place<w, a>();     // ES:DI — 오른쪽.  ★둘 다 읽기다
    f(src, dst);
    if FLAG.DF { advance src by -w; advance dst by -w; }
    else       { advance src by w;  advance dst by w;  }
    done;
}


// ── ★★«런» — REP ─────────────────────────────────────────────────────────────
//
// ★REP 폼은 **같은 규칙의 일반형**이다: 원소를
//   CX 번, 다만 「연속한 원소 몇 개를 지금 안전하게 접을 수 있나」를 묻고 그
//   답만큼 통째로 옮긴다.
//
// ★★그 답(`elems`)이 **요청보다 짧을 수 있고 0 일 수도 있으며 그게 계약이다**.
//   페이지 경계 · 주소 크기 랩 · 정렬 · RAM/MMIO · wwatch 를 **토큰 생성자가
//   소유**하므로, 본문은 `t.count` 가 무엇이든 옳다.  0 이면 «지금은 못 접는다»
//   이고 그때 본문은 원소 판(위의 `stos_p` 와 같은 문장)으로 **하나**를 간다 — 그게
//   MMIO 목적지 · 쓰기 감시 · 페이지 끝의 마지막 조각을 받는 길이다.
//   ∴ 「검사한 만큼만 달린다」가 저자가 지킬 규율이 아니라 **따름정리**다.
//
// ★★REP 의 «정책» 이 전부 본문에 있다:
//     · CX == 0 → 아무것도 안 하고 끝 (`done`)
//     · DF · TF → 원소 하나씩 (뒤로 가는 런은 없다 · 단일 스텝은 원소마다 #DB)
//     · CX 감산 → **자리**(`fixed_a<a>(1)`)에 쓴다 — 주소 크기가 CX/ECX 를 고른다
//     · 남으면 `again` — rip 을 안 올린 채 나가고 같은 명령으로 돌아온다.
//       그 경계에서 IRQ 가 배달된다 (실기가 원소 사이에서 인터럽트를 받는 자리).
//
// ★`bulk_run` 은 토큰의 증명(한 페이지 · RAM · 연속 · 정렬)의 따름정리다.  ★장치
//   목적지(MOVS 의 MMIO 런)는 장치가 «전부 아니면 전무» 로 사양할 수 있고, 사양하면
//   **0 을 돌려준다** (아무것도 안 쓰였다).  ∴ `n` 은 언제나 «실제로 돈 수» 다.

// ★REP 계수 자리 — `fixed<w>(r)` 의 짝인데 폭이 «주소 크기» 다 (CX / ECX).
//   인코딩이 안 적는 암묵 자리라 `.dsl` 이 스스로 세운다 (누산기와 같은 자리).
fn fixed_a<a: addr_size>(r: gpr_num) -> place {
    if a is A16 { return GPR<2>[r]; }
    else        { return GPR<4>[r]; }
}

// ★§short-rep (2026-12-15 사용자) — 짧은 REP 는 C 벌크(`bulk_run` → str_token 둘 · TLB 탐침 · memcpy · 페이서)를
//   부르지 않고 이 proc 안의 원소 경로로 돈다.  원소 접근은 인라인 창 접근(하드웨어 페이지 표)이고 `again` 이
//   proc 안에서 몸 머리로 되돈다 — 블록은 그대로 `call rel32` 하나다.  쓰는 것은 GPR 뿐이다 (x87/MMX/SSE 는
//   게스트가 쥐고 있다).  긴 런은 예전대로 C 벌크가 호스트 memcpy 로 한 번에 간다.
//   ★문턱 = 요청 바이트 (CX × w) ≤ SHORT_REP_BYTES.  PT32(Win95 · WinBench 96) 의 REP MOVS 는 99 % 가 8 바이트 이하였다
//     (bench-results/20261214-pt32prof §3a).
//   ★LODS · CMPS · SCAS 도 같은 꼴 (12-15 사용자) — CMPS/SCAS 는 펼친 단마다 ZF 끝 조건 (REPE = ZF 인 동안 · REPNE = !ZF 인 동안).
//   ★원소 경로는 `pace_rep(ev)` 로 원소 하나의 REP 비용을 페이서 예산에서 뺀다 (C 벌크의 `rep_paced` 와 같은 값).
const SHORT_REP_BYTES = 8;
const EV_REP_MOVS = 2;                         // cpu_timing.h — CPU_EV_REP_INS 부터의 순번
const EV_REP_STOS = 3;
const EV_REP_LODS = 4;
const EV_REP_CMPS = 5;
const EV_REP_SCAS = 6;

proc stos_run_p<w: width, a: addr_size, f: move_fn>() -> u64 opcall {
    place dst = di_place<w, a>();
    place src = fixed<w>(0);
    place cx  = fixed_a<a>(1);                 // CX / ECX
    if cx == 0 { done; }
    var n = 0;                                   // 이번에 돈 원소 수
    if !FLAG.DF and !FLAG.TF {
        // ★단일-자리 튜플 토큰 + bulk_run(fill).  값(AL/AX/EAX)은 헬퍼가 gpr[0] 에서
        //   내부로 읽는다.  순방향 전용.
        if cx <= SHORT_REP_BYTES / w {           // ★§short-rep — 짧은 런 = 펼친 원소 (원소 사이 검사 없음 · 끝나면 done)
            f(dst, src);
            advance dst by w;
            cx = cx - 1;
            pace_rep(EV_REP_STOS);
            if cx != 0 {
                f(dst, src);
                advance dst by w;
                cx = cx - 1;
                pace_rep(EV_REP_STOS);
                if cx != 0 {
                    f(dst, src);
                    advance dst by w;
                    cx = cx - 1;
                    pace_rep(EV_REP_STOS);
                    if cx != 0 {
                        f(dst, src);
                        advance dst by w;
                        cx = cx - 1;
                        pace_rep(EV_REP_STOS);
                        if cx != 0 {
                            f(dst, src);
                            advance dst by w;
                            cx = cx - 1;
                            pace_rep(EV_REP_STOS);
                            if cx != 0 {
                                f(dst, src);
                                advance dst by w;
                                cx = cx - 1;
                                pace_rep(EV_REP_STOS);
                                if cx != 0 {
                                    f(dst, src);
                                    advance dst by w;
                                    cx = cx - 1;
                                    pace_rep(EV_REP_STOS);
                                    if cx != 0 {
                                        f(dst, src);
                                        advance dst by w;
                                        cx = cx - 1;
                                        pace_rep(EV_REP_STOS);
                                    }
                                }
                            }
                        }
                    }
                }
            }
            done;
        }
        token t = elems((dst), cx);
        n = bulk_run(f, t, w);
        advance dst by n * w;
    }
    if n == 0 {                                  // 못 접었다 · 짧다 · 뒤로 간다 · 단일 스텝
        f(dst, src);
        pace_rep(EV_REP_STOS);
        if FLAG.DF { advance dst by -w; } else { advance dst by w; }
        n = 1;
    }
    cx = cx - n;
    if cx == 0 { done; } else { again; }
}

// ── ★★끝점이 둘이면 «겹침» 이 관측을 바꾼다 ──────────────────────────────────
//
// ★`elems((dst, src), cx)` — 두 끝점의 런.  **겹치지 않는다** — 생성자가 진다.
// ★겹침이 왜 «접기 불가» 인가: 하드웨어는 원소마다 바이트를 **전파**하고, 벌크는
//   원본을 읽는다.  `dst = src+1` 로 한 바이트를 퍼뜨리는 옛 관용구가 정확히 그
//   차이를 관측한다.  ∴ 겹치면 런이 **애초에 성립하지 않는다** (count 0 → 원소).

proc movs_run_p<w: width, a: addr_size, f: move_fn>(seg: seg) -> u64 opcall {
    place dst = di_place<w, a>();
    place src = si_place<w, a>(seg);
    place cx  = fixed_a<a>(1);                 // CX / ECX
    if cx == 0 { done; }
    var n = 0;
    if !FLAG.DF and !FLAG.TF {
        // ★튜플 토큰 한 벌 + bulk_run 프리미티브 (측정+실행+마감 → used).  순방향 전용
        //   (이 게이트가 보장) — 역방향은 아래 원소 경로.
        if cx <= SHORT_REP_BYTES / w {           // ★§short-rep — 짧은 런 = 펼친 원소 (원소 사이 검사 없음 · 끝나면 done)
            f(dst, src);
            advance src by w;
            advance dst by w;
            cx = cx - 1;
            pace_rep(EV_REP_MOVS);
            if cx != 0 {
                f(dst, src);
                advance src by w;
                advance dst by w;
                cx = cx - 1;
                pace_rep(EV_REP_MOVS);
                if cx != 0 {
                    f(dst, src);
                    advance src by w;
                    advance dst by w;
                    cx = cx - 1;
                    pace_rep(EV_REP_MOVS);
                    if cx != 0 {
                        f(dst, src);
                        advance src by w;
                        advance dst by w;
                        cx = cx - 1;
                        pace_rep(EV_REP_MOVS);
                        if cx != 0 {
                            f(dst, src);
                            advance src by w;
                            advance dst by w;
                            cx = cx - 1;
                            pace_rep(EV_REP_MOVS);
                            if cx != 0 {
                                f(dst, src);
                                advance src by w;
                                advance dst by w;
                                cx = cx - 1;
                                pace_rep(EV_REP_MOVS);
                                if cx != 0 {
                                    f(dst, src);
                                    advance src by w;
                                    advance dst by w;
                                    cx = cx - 1;
                                    pace_rep(EV_REP_MOVS);
                                    if cx != 0 {
                                        f(dst, src);
                                        advance src by w;
                                        advance dst by w;
                                        cx = cx - 1;
                                        pace_rep(EV_REP_MOVS);
                                    }
                                }
                            }
                        }
                    }
                }
            }
            done;
        }
        token t = elems((dst, src), cx);
        n = bulk_run(f, t, w);
        advance src by n * w;
        advance dst by n * w;
    }
    if n == 0 {
        f(dst, src);
        pace_rep(EV_REP_MOVS);
        if FLAG.DF { advance src by -w; advance dst by -w; }
        else       { advance src by w;  advance dst by w;  }
        n = 1;
    }
    cx = cx - n;
    if cx == 0 { done; } else { again; }
}


// ── ★★나머지 «런» 셋: REP LODS · REPE/REPNE CMPS · REPE/REPNE SCAS ──────────────
//
// ★LODS 의 런은 목적지가 «레지스터» 라 마지막 원소만 남는다 — 앞 원소들의 읽기는 토큰의
//   증명(RAM · 한 페이지)이 «폴트 없음» 을 보장하므로 마지막 하나만 읽는 것과 관측상 같다.
//   백엔드가 그 모양을 «last» 로 내린다.
// ★★CMPS/SCAS 의 런은 원소마다 플래그가 갱신되고 **그 플래그가 종료 조건**이다 (REPE = ZF 인
//   동안 · REPNE = !ZF 인 동안).  `bulk_run(f, t, w, cont_zf)` 는 원소마다 비교하되 그 원소 뒤의
//   플래그가 조건을 어기면 거기서 멈춘다.  멈춘 원소까지가 `n` 이 되고 마지막 원소의 플래그가
//   남는다.  ∴ 원소마다 돈 것과 관측상 같다.
// ★REP 의 종류는 **인코딩의 사실**(F3/F2)이라 축이다 — proc 이 둘 구워지고 번역기가 고른다.
// ★`again` 뒤의 재진입: 멈춘 이유가 ZF 면 다음 진입에서 `cx != 0` 이어도 조건이 곧바로
//   `done` 을 고른다 — 그 한 번의 되돌기가 관측을 안 바꾼다 (rip 은 안 올라간 채였다).

axis rep_kind { RE | RNE }

proc lods_run_p<w: width, a: addr_size, f: move_fn>(seg: seg) -> u64 opcall {
    place dst = fixed<w>(0);                   // AL / AX / EAX
    place src = si_place<w, a>(seg);
    place cx  = fixed_a<a>(1);
    if cx == 0 { done; }
    var n = 0;
    if !FLAG.DF and !FLAG.TF {
        // ★단일-자리 튜플 토큰 + bulk_run(last).  마지막 원소는 헬퍼가 gpr[0](AL/AX/EAX)에
        //   내부로 쓴다.  순방향 전용.
        if cx <= SHORT_REP_BYTES / w {           // ★§short-rep — 짧은 런 = 펼친 원소 (원소 사이 검사 없음 · 끝나면 done)
            f(dst, src);
            advance src by w;
            cx = cx - 1;
            pace_rep(EV_REP_LODS);
            if cx != 0 {
                f(dst, src);
                advance src by w;
                cx = cx - 1;
                pace_rep(EV_REP_LODS);
                if cx != 0 {
                    f(dst, src);
                    advance src by w;
                    cx = cx - 1;
                    pace_rep(EV_REP_LODS);
                    if cx != 0 {
                        f(dst, src);
                        advance src by w;
                        cx = cx - 1;
                        pace_rep(EV_REP_LODS);
                        if cx != 0 {
                            f(dst, src);
                            advance src by w;
                            cx = cx - 1;
                            pace_rep(EV_REP_LODS);
                            if cx != 0 {
                                f(dst, src);
                                advance src by w;
                                cx = cx - 1;
                                pace_rep(EV_REP_LODS);
                                if cx != 0 {
                                    f(dst, src);
                                    advance src by w;
                                    cx = cx - 1;
                                    pace_rep(EV_REP_LODS);
                                    if cx != 0 {
                                        f(dst, src);
                                        advance src by w;
                                        cx = cx - 1;
                                        pace_rep(EV_REP_LODS);
                                    }
                                }
                            }
                        }
                    }
                }
            }
            done;
        }
        token t = elems((src), cx);
        n = bulk_run(f, t, w);
        advance src by n * w;
    }
    if n == 0 {
        f(dst, src);
        pace_rep(EV_REP_LODS);
        if FLAG.DF { advance src by -w; } else { advance src by w; }
        n = 1;
    }
    cx = cx - n;
    if cx == 0 { done; } else { again; }
}

proc cmps_run_p<w: width, a: addr_size, f: cmp_fn, z: rep_kind>(seg: seg) -> u64 opcall {
    place src = si_place<w, a>(seg);           // DS:SI — 뺄셈의 «왼쪽»
    place dst = di_place<w, a>();              // ES:DI — 오른쪽
    place cx  = fixed_a<a>(1);
    if cx == 0 { done; }
    var n = 0;
    if !FLAG.DF and !FLAG.TF {
        // ★튜플 토큰(src,dst) + bulk_run(scan).  cont_zf 는 z-분기가 4번째
        //   인자로 (1=REPE·0=REPNE).  겹침·정합은 bulk_cmps 가 소유(측정 시점).
        if cx <= SHORT_REP_BYTES / w {           // ★§short-rep — 짧은 런 = 펼친 원소 · 원소마다 ZF 끝 조건 (z 는 빌드 상수)
            if z is RE {
                f(src, dst);
                advance src by w;
                advance dst by w;
                cx = cx - 1;
                pace_rep(EV_REP_CMPS);
                if cx != 0 and FLAG.ZF {
                    f(src, dst);
                    advance src by w;
                    advance dst by w;
                    cx = cx - 1;
                    pace_rep(EV_REP_CMPS);
                    if cx != 0 and FLAG.ZF {
                        f(src, dst);
                        advance src by w;
                        advance dst by w;
                        cx = cx - 1;
                        pace_rep(EV_REP_CMPS);
                        if cx != 0 and FLAG.ZF {
                            f(src, dst);
                            advance src by w;
                            advance dst by w;
                            cx = cx - 1;
                            pace_rep(EV_REP_CMPS);
                            if cx != 0 and FLAG.ZF {
                                f(src, dst);
                                advance src by w;
                                advance dst by w;
                                cx = cx - 1;
                                pace_rep(EV_REP_CMPS);
                                if cx != 0 and FLAG.ZF {
                                    f(src, dst);
                                    advance src by w;
                                    advance dst by w;
                                    cx = cx - 1;
                                    pace_rep(EV_REP_CMPS);
                                    if cx != 0 and FLAG.ZF {
                                        f(src, dst);
                                        advance src by w;
                                        advance dst by w;
                                        cx = cx - 1;
                                        pace_rep(EV_REP_CMPS);
                                        if cx != 0 and FLAG.ZF {
                                            f(src, dst);
                                            advance src by w;
                                            advance dst by w;
                                            cx = cx - 1;
                                            pace_rep(EV_REP_CMPS);
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            } else {
                f(src, dst);
                advance src by w;
                advance dst by w;
                cx = cx - 1;
                pace_rep(EV_REP_CMPS);
                if cx != 0 and !FLAG.ZF {
                    f(src, dst);
                    advance src by w;
                    advance dst by w;
                    cx = cx - 1;
                    pace_rep(EV_REP_CMPS);
                    if cx != 0 and !FLAG.ZF {
                        f(src, dst);
                        advance src by w;
                        advance dst by w;
                        cx = cx - 1;
                        pace_rep(EV_REP_CMPS);
                        if cx != 0 and !FLAG.ZF {
                            f(src, dst);
                            advance src by w;
                            advance dst by w;
                            cx = cx - 1;
                            pace_rep(EV_REP_CMPS);
                            if cx != 0 and !FLAG.ZF {
                                f(src, dst);
                                advance src by w;
                                advance dst by w;
                                cx = cx - 1;
                                pace_rep(EV_REP_CMPS);
                                if cx != 0 and !FLAG.ZF {
                                    f(src, dst);
                                    advance src by w;
                                    advance dst by w;
                                    cx = cx - 1;
                                    pace_rep(EV_REP_CMPS);
                                    if cx != 0 and !FLAG.ZF {
                                        f(src, dst);
                                        advance src by w;
                                        advance dst by w;
                                        cx = cx - 1;
                                        pace_rep(EV_REP_CMPS);
                                        if cx != 0 and !FLAG.ZF {
                                            f(src, dst);
                                            advance src by w;
                                            advance dst by w;
                                            cx = cx - 1;
                                            pace_rep(EV_REP_CMPS);
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
            done;
        }
        token t = elems((src, dst), cx);
        if z is RE { n = bulk_run(f, t, w, 1); }
        else       { n = bulk_run(f, t, w, 0); }
        advance src by n * w;
        advance dst by n * w;
    }
    if n == 0 {
        f(src, dst);
        pace_rep(EV_REP_CMPS);
        if FLAG.DF { advance src by -w; advance dst by -w; }
        else       { advance src by w;  advance dst by w;  }
        n = 1;
    }
    cx = cx - n;
    if cx == 0 { done; }
    if z is RE { if FLAG.ZF { again; } else { done; } }
    else       { if FLAG.ZF { done; }  else { again; } }
}

proc scas_run_p<w: width, a: addr_size, f: cmp_fn, z: rep_kind>() -> u64 opcall {
    place acc = fixed<w>(0);
    place mem = di_place<w, a>();              // ES 고정 — 읽는다
    place cx  = fixed_a<a>(1);
    if cx == 0 { done; }
    var n = 0;
    if !FLAG.DF and !FLAG.TF {
        // ★단일-자리 튜플 토큰 + bulk_run(scan).  cont_zf 는 z-분기가 4번째
        //   인자로 (1=REPE·0=REPNE).  누산기(AL)는 bulk_scas 가 gpr[0] 에서 내부로.
        if cx <= SHORT_REP_BYTES / w {           // ★§short-rep — 짧은 런 = 펼친 원소 · 원소마다 ZF 끝 조건 (z 는 빌드 상수)
            if z is RE {
                f(acc, mem);
                advance mem by w;
                cx = cx - 1;
                pace_rep(EV_REP_SCAS);
                if cx != 0 and FLAG.ZF {
                    f(acc, mem);
                    advance mem by w;
                    cx = cx - 1;
                    pace_rep(EV_REP_SCAS);
                    if cx != 0 and FLAG.ZF {
                        f(acc, mem);
                        advance mem by w;
                        cx = cx - 1;
                        pace_rep(EV_REP_SCAS);
                        if cx != 0 and FLAG.ZF {
                            f(acc, mem);
                            advance mem by w;
                            cx = cx - 1;
                            pace_rep(EV_REP_SCAS);
                            if cx != 0 and FLAG.ZF {
                                f(acc, mem);
                                advance mem by w;
                                cx = cx - 1;
                                pace_rep(EV_REP_SCAS);
                                if cx != 0 and FLAG.ZF {
                                    f(acc, mem);
                                    advance mem by w;
                                    cx = cx - 1;
                                    pace_rep(EV_REP_SCAS);
                                    if cx != 0 and FLAG.ZF {
                                        f(acc, mem);
                                        advance mem by w;
                                        cx = cx - 1;
                                        pace_rep(EV_REP_SCAS);
                                        if cx != 0 and FLAG.ZF {
                                            f(acc, mem);
                                            advance mem by w;
                                            cx = cx - 1;
                                            pace_rep(EV_REP_SCAS);
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            } else {
                f(acc, mem);
                advance mem by w;
                cx = cx - 1;
                pace_rep(EV_REP_SCAS);
                if cx != 0 and !FLAG.ZF {
                    f(acc, mem);
                    advance mem by w;
                    cx = cx - 1;
                    pace_rep(EV_REP_SCAS);
                    if cx != 0 and !FLAG.ZF {
                        f(acc, mem);
                        advance mem by w;
                        cx = cx - 1;
                        pace_rep(EV_REP_SCAS);
                        if cx != 0 and !FLAG.ZF {
                            f(acc, mem);
                            advance mem by w;
                            cx = cx - 1;
                            pace_rep(EV_REP_SCAS);
                            if cx != 0 and !FLAG.ZF {
                                f(acc, mem);
                                advance mem by w;
                                cx = cx - 1;
                                pace_rep(EV_REP_SCAS);
                                if cx != 0 and !FLAG.ZF {
                                    f(acc, mem);
                                    advance mem by w;
                                    cx = cx - 1;
                                    pace_rep(EV_REP_SCAS);
                                    if cx != 0 and !FLAG.ZF {
                                        f(acc, mem);
                                        advance mem by w;
                                        cx = cx - 1;
                                        pace_rep(EV_REP_SCAS);
                                        if cx != 0 and !FLAG.ZF {
                                            f(acc, mem);
                                            advance mem by w;
                                            cx = cx - 1;
                                            pace_rep(EV_REP_SCAS);
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
            done;
        }
        token t = elems((mem), cx);
        if z is RE { n = bulk_run(f, t, w, 1); }
        else       { n = bulk_run(f, t, w, 0); }
        advance mem by n * w;
    }
    if n == 0 {
        f(acc, mem);
        pace_rep(EV_REP_SCAS);
        if FLAG.DF { advance mem by -w; } else { advance mem by w; }
        n = 1;
    }
    cx = cx - n;
    if cx == 0 { done; }
    if z is RE { if FLAG.ZF { again; } else { done; } }
    else       { if FLAG.ZF { done; }  else { again; } }
}
