// DIV — 나눗셈.  1-피연산자 DIV/IDIV (F6/F7 /6 /7) 이 이것이다.
//
// ★★**계산된 거절.**  나눗셈은 «못 하는 입력» 이 있다 (제수 0 · 몫 넘침).  그때 x86 은
//   #DE 를 낸다.  proc 은 **아무 자리도 안 건드린 채** 폴트를 예약하고 빠져나간다.
// ★거절이 **되쓰기 앞** 이라는 것이 규칙의 전부다: #DE 는 폴트라 rip 이 안 움직이고
//   그 명령은 «아무것도 안 한 것» 이어야 한다.  `q, r = divx(...)` 를 한 문으로 두면
//   그 순서가 문법에서 나온다 — 쪼개면 「몫만 쓰고 죽는」 판이 표현 가능해진다.
// ★호스트 `div/idiv` 폼 (`je_div_res_proc`, jit_link_host.inc).  집 RAX·RDX 가 곧
//   피제수·결과 자리라 호스트 나눗셈이 제자리에서 돌고, 제수 0·몫 넘침은 앞뒤에서 거른다.

include "prelude.dsl";
fn fixed<w: width>(r: gpr_num) -> place<w> {
    return GPR<w>[r];
}

// ── compute 축 ──────────────────────────────────────────────────────────────
//
// 플래그: ★**규격은 여섯을 다 미정의로 둔다.**  그런데 우리는 **고정 무늬**를 낸다 —
//   SF/ZF/PF 를 지우고 AF 를 세우며 CF/OF 는 그대로 둔다.  근거 둘:
//     ① 실측 (divprobe, 2026-06-10 · 777 케이스) — HV 실리콘이 그 무늬다
//     ② ★그리고 그걸 «안» 하면 게스트가 우리를 **Cyrix 로 읽는다**: 시대 소프트웨어가
//        `div bl / lahf / cmp ah,2` 로 CPU 를 지문 채취한다.  2026-08-04 실측에서
//        Award BIOS(p65up5)가 그 길로 가 DIR0 포트를 쑤시다 멈췄다.
//   ∴ `derives={AF,SF,ZF,PF}` · `preserves={CF,OF}` 는 규격의 사본이 아니라
//     **우리 구현의 약속**이다.
//
// ★그 무늬를 «언제나» 낸다 — `jit_no_undefined` 축이 없다 (실기와 같은 값이라
//   어느 구성에서든 오라클 대조가 선다).

family div_fn(q, r, lo, hi, s) {
    div  { q, r = divx(lo, hi, s);  }     // ★거절할 수 있다 (#DE) — 자리는 그대로
    idiv { q, r = idivx(lo, hi, s); }
}

// 폭 2·4: `DIV r/m16` 은 DX:AX 를 src 로 나눠 몫을 AX 에, 나머지를 DX 에 둔다.
// 폭 1:   `DIV r/m8` 은 **AX** 를 나눠 몫을 AL 에, 나머지를 **AH** 에 둔다 — `fixed<1>(4)` 가
//         AH 다 (바이트 레지스터 번호 4~7 = AH/CH/DH/BH).

family div8_fn(q, r, n, s) {
    div  { q, r = divx8(n, s);  }
    idiv { q, r = idivx8(n, s); }
}

// ★원천은 셸이 «값» 으로 읽어 넘긴다 (REG·MEM 은 셸의 자리 규칙) — proc 은 그 값을 값 인자
//   (parg 0) 로 받는다.  AX·DX 는 proc 이 집을 곧장 쓴다.
proc div1v_p<w: width{2|4}, f: div_fn>(src: arg<0, w>) -> u64 opcall {
    place acc = fixed<w>(0);
    place hi  = fixed<w>(2);
    f(acc, hi, acc, hi, src);
    done;
}
proc div1bv_p<w: width{1}, f: div8_fn>(src: arg<0, 1>) -> u64 opcall {
    place ax  = fixed<2>(0);
    place al  = fixed<1>(0);
    place ah  = fixed<1>(4);
    f(al, ah, ax, src);
    done;
}
