// SYSFLAG — 권한이 걸린 «상태 변경».  CLI/STI.
//
// ★★**결과가 «없는» 거절.**  산출물이 자리가 아니라 **CPU 상태**(IF)라 되쓸 자리가 없다.

include "prelude.dsl";
include "priv.dsl";

// ── ★CLI / STI — 결과가 «셋» ─────────────────────────────────────────────
//
// ★★여기서 갈리는 것이 이 파일의 요점이다:
//
//     수행         — IF 를 쓸 수 있다
//     #GP(0)       — 아키텍처가 폴트를 낸다 (PM 에서 CPL>IOPL, V86 IOPL<3)
//     VIF          — V86 + IOPL<3 + CR4.VME: IF 대신 VIF (§vme-vif · 2026-12-15 구현)
//     unmodeled    — **우리가** 그 경우를 안 낸다 (PM + CR4.PVI 의 VIF 가상화)
//
//   뒤의 둘은 **다른 사건**이다.  앞의 것은 게스트가 보는 것이고, 뒤의 것은 우리
//   구현의 한계다.  한 값으로 접으면 안 내야 할 폴트가 나간다.
//
// ★IF 를 쓸 수 있는 조건은 `flagbits.dsl` 의 `if_writable` — `stack.dsl` 의 POPF 와
//   **같은 규칙**이다.

// ★검사는 proc 안에 «그 자리에» 편다 (`if`/`raise`).  리얼모드 판은 조건이 통째로
//   접혀 검사가 0 이다.


proc cli_p() -> u64 opcall {
    place fl = flagraw<4>();
    if !if_writable() {
        if vme_v86() {                // §vme-vif — VIF ← 0
            fl = fl & ~VIF;
            done;
        }
        if pvi_cpl3() { unmodeled(pvi_vif); }
        raise #GP(0);
    }
    fl = fl & ~IF;
    done;
}

// ★★인터럽트 그림자는 **여기 없다** — 블록 종결자·그림자 여부는 디코더 소관이다
//   (`fx->sets_shadow`).  무장은 «무조건» 이다 (86Box `opSTI` 를 따른다 —
//   `docs/cpu/DESIGN-JIT.md` §3.1 · §3.2).
proc sti_p() -> u64 opcall {
    place fl = flagraw<4>();
    if !if_writable() {
        if vme_v86() {                // §vme-vif — VIP 가 서 있으면 모니터로 (#GP), 아니면 VIF ← 1
            if (fl & VIP) != 0 { raise #GP(0); }
            fl = fl | VIF;
            done;
        }
        if pvi_cpl3() { unmodeled(pvi_vif); }
        raise #GP(0);
    }
    fl = fl | IF;
    done;
}


fn ip4<w: width{4}>() -> place<w> {
    return IPVAL<w>;
}
