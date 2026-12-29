// BCD — 십진 보정.  AAA/AAS (ASCII, AX) · DAA/DAS (packed, AL) · AAD.
//
// ★**자리가 «누산기 하나» 인데 플래그를 «읽고» 쓴다** — 들어오는 AF/CF 가 **계산의 입력**이다.
// ★★**AAM 은 거절할 수 있다** — imm==0 이면 #DE 다.
// ★누산기는 **암묵 자리**다 — 인코딩에 없다.

include "prelude.dsl";
include "flagbits.dsl";      // CF·AF·OF 비트 상수 · `flagraw` (날 rflags 자리)
fn fixed<w: width>(r: gpr_num) -> place<w> {
    return GPR<w>[r];
}

// ── ASCII 보정 (AAA/AAS).  자리는 **AX** 다 ──────────────────────────
//
// ★AL 이 아니라 AX 인 것이 규칙이다: 보정이 `AX ± 0x106` 이라 **AH 가 함께 움직인다**.
//   폭을 1 로 적으면 그 자리올림이 사라진다.
// ★들어오는 **AF** 를 읽는다 — 「AL 의 하위 니블이 9 를 넘거나 **AF 가 서 있으면**」이
//   보정 조건이다.

// ★멤버는 «보정량» 만 정한다 (+0x106 / −0x106 = 0xFEFA mod 2^16); 규칙은 proc 본문이 든다.
// ★플래그: CF=AF=보정 여부 · OF=0 · SZP = 16 비트 내부 결과(니블 마스킹 «전»)의 것 — 실기
//   (markverify) 무늬 하나를 낸다.  `flags(ax & 0xFFFF)` 가 SZP 를 커밋하고(CF/OF 는 0,
//   AF 는 호스트 잔재) 그 «뒤» 에 CF·AF 를 날 rflags 에 명시로 쓴다 — 순서가 규칙이다.

family aa_fn(delta) {
    aaa { delta = 0x0106; }
    aas { delta = 0xFEFA; }
}

proc bcd_aa_p<f: aa_fn>() -> u64 opcall {
    place ax = fixed<2>(0);           // AX — 읽고 되쓴다 (AH 가 같이 움직인다)
    place fl = flagraw<4>();
    var delta = 0;
    f(delta);
    var a = ax;
    var af = FLAG.AF;
    var adj = 0;
    if (a & 0x0F) > 9 or af != 0 {
        a = (a + delta) & 0xFFFF;
        adj = 1;
    }
    ax = a;                           // 16 비트 내부 결과 — SZP 의 원천
    flags(ax & 0xFFFF);               // SZP ← axint (CF·OF 는 여기서 0)
    a = a & 0xFF0F;                   // AL &= 0x0F, AH 는 그대로
    ax = a;
    fl = fl & ~(CF | AF);
    if adj != 0 { fl = fl | CF | AF; }
    done;
}


// ── packed 보정 (DAA/DAS).  자리는 **AL** 이다 ───────────────────────
//
// ★여기는 AH 가 안 움직인다 — 보정이 `AL ± 0x06 / ± 0x60` 이고 자리올림은 CF 로 나간다.
// ★★**CF 와 AF 를 둘 다 읽는다**.  그리고 둘의 «읽는 시점» 이 규칙의 일부다: 두 보정
//   단계가 **들어온** CF/AF 를 보지 자기가 방금 세운 것을 보지 않는다 (정본이 `cf`/`af`
//   를 맨 앞에서 한 번 읽어 둔다).  그 순서를 프리미티브가 진다.

// ★멤버는 «방향» 만 정한다.
// ★플래그: CF·AF 는 규칙대로, SZP 는 결과 AL 의 것, OF 는 **마지막 보정 덧셈의 부호 넘침**
//   (실기 무늬 — markverify).  두 보정 단계는 **들어온** CF/AF 와 **원래** AL 을 본다.

family da_fn(sgn) {
    daa { sgn = 0; }
    das { sgn = 1; }
}

proc bcd_da_p<f: da_fn>() -> u64 opcall {
    place al = fixed<1>(0);           // AL
    place fl = flagraw<4>();
    var sgn = 0;
    f(sgn);
    var a = al;
    var old = a;
    var cf = FLAG.CF;
    var af = FLAG.AF;
    var ncf = 0;
    var naf = 0;
    var ovf = 0;
    var prev = 0;
    if (a & 0x0F) > 9 or af != 0 {
        prev = a;
        if sgn == 0 {
            if old > 0xF9 or cf != 0 { ncf = 1; }
            a = (a + 0x06) & 0xFF;
            ovf = (~(prev ^ 0x06)) & (prev ^ a) & 0x80;
        } else {
            if old < 0x06 or cf != 0 { ncf = 1; }
            a = (a - 0x06) & 0xFF;
            ovf = (prev ^ 0x06) & (prev ^ a) & 0x80;
        }
        naf = 1;
    }
    if old > 0x99 or cf != 0 {
        prev = a;
        if sgn == 0 {
            a = (a + 0x60) & 0xFF;
            ovf = (~(prev ^ 0x60)) & (prev ^ a) & 0x80;
        } else {
            a = (a - 0x60) & 0xFF;
            ovf = (prev ^ 0x60) & (prev ^ a) & 0x80;
        }
        ncf = 1;
    }
    al = a;
    flags(al & 0xFF);                 // SZP ← 결과 AL — ★자리(폭 1)를 읽어 8 비트 폭으로 (SF = 비트 7)
    fl = fl & ~(CF | AF | OF);
    if ncf != 0 { fl = fl | CF; }
    if naf != 0 { fl = fl | AF; }
    if ovf != 0 { fl = fl | OF; }
    done;
}


// ── AAD.  자리 하나 + **즉치** ───────────────────────────────────────
//
// ★AAD 는 「AH × imm + AL 을 AL 에 넣고 AH 를 0 으로」다.  즉치가 밑수이고 0x0A 가
//   기본이지만 인코딩은 아무 바이트나 실을 수 있다 — 그래서 **자리로** 받는다.
// ★자리는 AX 다 (AH 를 읽고 AH 를 0 으로 쓴다).

// ★플래그: 실기는 AAD 의 «미정의» AF/CF/OF 를 **내부 8 비트 덧셈**(AH×imm + AL)에서 낸다
//   (markverify 56/56).  그러니 그 덧셈을 `flags(al + lo)` 로 8 비트 폭에서 그대로 하면 여섯이
//   전부 실기와 같다 — 명시로 쓸 플래그가 없다.

family aad_fn(m) {
    aad { m = 1; }                    // 멤버가 하나 — 축의 자리표
}

proc bcd_aad_p<f: aad_fn>(num: arg<0, 1>) -> u64 opcall {
    // num: imm8 — 밑수
    place ax  = fixed<2>(0);          // AX
    place al  = fixed<1>(0);          // AL — 8 비트 덧셈의 자리
    var m = 0;
    f(m);
    var a = ax;
    var n = num;
    var lo = a & 0xFF;
    var prod = (((a >> 8) & 0xFF) * (n & 0xFF)) & 0xFF;
    al = prod;
    flags(al + lo);                   // 여섯 플래그 전부 ← 8 비트 덧셈 (실기 무늬)
    ax = (prod + lo) & 0xFF;          // AL = 결과, AH = 0
    done;
}


// ── AAM.  ★**거절할 수 있다** (밑수 0 → #DE) ────────────────────────
//
// ★AAM 은 「AL 을 밑수로 나눠 몫을 AH, 나머지를 AL 에」다.  밑수가 0 이면 **#DE** —
//   자리에 **쓰기 전에** 폴트를 예약하고 빠져나간다 (`div` 와 같은 계약).
// ★나눗셈은 calc 의 런타임 `/`·`%`
//   (호스트 `div r32`, 집 RAX·RDX 를 스택에 잠깐 내린다).  AL 은 8 비트라 몫이 넘칠 수 없다.
// ★플래그: 실기(HV) 는 SZP ← AL(나머지), OF=AF=CF=0.

family aam_fn(m) {
    aam { m = 1; }                    // 멤버가 하나 — 축의 자리표
}

proc bcd_aam_p<f: aam_fn>(num: arg<0, 1>) -> u64 opcall {
    // num: imm8 — 밑수.  0 이면 #DE
    place ax  = fixed<2>(0);          // AX — 쓴다 (AH=몫 · AL=나머지)
    place al  = fixed<1>(0);          // AL — 읽는다 · SZP 의 자리
    place fl  = flagraw<4>();
    var m = 0;
    f(m);
    var n = num & 0xFF;
    if n == 0 { raise #DE; }
    var a = al;
    var q = a / n;
    var r = a % n;
    al = r;
    flags(al & 0xFF);                 // SZP ← 나머지 (8 비트 폭)
    fl = fl & ~(CF | AF | OF);        // 실기 무늬
    ax = (q << 8) | r;
    done;
}
