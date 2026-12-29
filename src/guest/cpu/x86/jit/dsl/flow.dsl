// FLOW — 종결자: INT n/INT3/INTO · IRET/IRETD · PM far RET/CALL/JMP.
//
// ★★**새 rip 이 겹의 «반환값» 이다.**  `var t = swint(i, n); ip = t;` — rip 이 «값» 이라는
//   사실이 소스에 보이고, 언어에 새 어휘가 없다.  그 걷기 안에서 CS·SS:ESP·EFLAGS 도
//   바뀐다 — 겹의 **암묵 자리**다.
//
// ★겹의 인수 둘: `i` = 즉치 하나에 접은 인코딩의 사실들 (벡터 · 명령 길이 · 즉치),
//   `n` = **다음 명령의 주소**(`nextip`).  겹은 `n - ilen` 으로 «이 명령» 의 주소를 알아
//   폴트 복귀 주소를 세우고, 밀 복귀 주소는 `n` 이다.
// ★겹은 **물러날 수 있다**(`bails`): 태스크 게이트 · 외부 특권 복귀 · 페이지된 목표 …
//   는 아무것도 안 바꾼 채 FALSE 고 VM 이 진다.  게이트 폴트(#GP/#NP)는 겹 «안» 에서
//   전달된다 — 그때 rip 은 폴트 핸들러 입구이고 그것이 곧 반환값이다.
// ★★블록은 여기서 «끝난다» — 그 판정은 디코더의 것이다 (`fx->ends_branch`; INT/IRET
//   은 `no_chain` 도).  proc 은 값을 썼을 뿐이다.
// ★`IPVAL` 의 폭은 언제나 4 다 (16 비트 IRET 이 32 비트 CS 로 돌아오는 폼 등 폭이
//   오퍼랜드 크기와 갈리는 자리가 있다).  오퍼랜드 크기는 `w` 축으로 겹에 간다.

include "prelude.dsl";

fn ip4<w: width{4}>() -> place<w> {
    return IPVAL<w>;
}

type farptr_h<w: width> = {
    seg: seg_num,
    ea:  offset,
}

fn farptr<w: width>(o: farptr_h<w>) -> place<w> {
    return FAR<w>[o.seg : o.ea];
}

// ── INT n · INT3 · INTO.  즉치 = 벡터 | ilen<<8 | 종류<<16 ───────────────
//
// ★셋이 한 proc 이다 — 갈리는 것(벡터 · IOPL 민감 · OF 게이트)은 정본 `ih_int_vec` 의
//   인수이고 즉치가 그것을 나른다.

family swint_fn(d, i, n) {
    swint { d = swint(i, n); }
}

proc flow_int_p<w: width{2|4}, f: swint_fn>(ip: nextip<4>, imm: arg<0, 4>) -> u64 opcall {
    var i = imm;
    var n = ip;
    var t = n;
    f(t, i, n);
    ip = t;
    done;
}

// ── IRET / IRETD.  즉치 = ilen ───────────────────────────────────────────

family iret_fn(d, i, n) {
    iret { d = iret(i, n); }
}

proc flow_iret_p<w: width{2|4}, f: iret_fn>(ip: nextip<4>, imm: arg<0, 4>) -> u64 opcall {
    var i = imm;
    var n = ip;
    var t = n;
    f(t, i, n);
    ip = t;
    done;
}

// ══ ★§far-pm — PM(¬V86) far RET/CALL/JMP: 자리 레인 proc 이 스택을 · `far_pm` 이 CS 를 (DESIGN-PROC §16) ══
//
// ★C 겹이 핫패스에 없다.  자리 레인 proc = 스택 걸음(팝/푸시 — `STK` 자리가 SMC·폴트 되돌림·걸침을 이미 진다) + `far_pm` 한 번.
//   `far_pm` = CS 기술자를 «매번» 인라인으로 걷고(캐시 없음 — 결정 A) 정본 `pm_check_cs` 의 규칙을 같은 순서로 본다 →
//   CS 숨은 캐시·segfb 커밋 · 모드 워드(CS.D 가 실제로 바뀐 때만) · RET imm 의 ESP 조정 · 새 (E)IP 반환.
// ★드문 경우(null · LDT 없음 · 테이블 밖 · 걸침 · TLB 미스/장치 · S=0 게이트/TSS · 데이터 · 특권 · P=0 · A=0 · 바깥 특권
//   복귀)는 proc 이 «파일 계약» 잎 `leaf_far_slow` 를 괄호째 부른다 — 잎이 스택 걸음을 되돌리고 정본 헬퍼
//   (`jit_helper_retf/callf/jmpf`)로 명령 전체를 한다.  폴트 분류·게이트·TSS 는 전부 거기다.
// ★알려진 편차 하나: CALL 은 스택 쓰기가 기술자 검사(`far_pm`)보다 앞이다 — «셀렉터도 나쁘고 스택도 폴트» 인 이중
//   실패에서만 먼저 나는 폴트가 정본(#GP/#NP 먼저)과 갈린다.  하나만 나쁘면 같다.
// ★속성 조립의 자리 이동 8 = KVM 교환 형식(`seg_db_bit = 10`) — jit.c 가 부팅에 단언한다.

axis farx { RET | CALL | JMP }
const FAR_TLB_MASK = 4095;       // TLB_N - 1 (jit.c 가 단언한다)

// 잎 — 파일을 읽고 쓴다 (괄호째).  kw = 종류(0 RET · 1 CALL · 2 JMP) | w<<4.  반환 = 새 rip · 상태 0 / 2(bail).
leaf leaf_far_slow(nip: u32, sel: u32, nx: u32, ci: u32, kw: u32) -> u64 file;

proc far_pm<k: farx, w: width{2|4}>(nip: u32, sel: u32, nx: u32, ci: u32) -> u64 opcall {
    let kw = (k is CALL) + 2 * (k is JMP) + 16 * w;
    let cpl_ = cpl();
    let rpl = sel & 3;
    // ① 기술자 자리 — null · (RET) 같은 특권 · LDT · 테이블 한계 · 걸침
    var ok = 1;
    if (sel & 0xFFFC) == 0 { ok = 0; }
    if k is RET { if rpl != cpl_ { ok = 0; } }
    var tb = 0;
    var tl = 0;
    if (sel & 4) != 0 {
        if (CPU<2>[ldtr_attr] & 0x80) == 0 { ok = 0; }
        tb = CPU<8>[ldtr_base];
        tl = CPU<4>[ldtr_limit];
    } else {
        tb = gdtr_base();
        tl = gdtr_limit();
    }
    let off = sel & 0xFFF8;
    if off + 7 > tl { ok = 0; }
    let dlin = tb + off;
    if (dlin & 0xFFF) > 0xFF8 { ok = 0; }
    if ok == 0 { return leaf_far_slow(nip, sel, nx, ci, kw); }
    // ② 읽기 — TLB 항목 하나 (감독자 읽기: U/S·W 무관).  못 미치면 잎이 (워크·A 비트·장치)
    let t = TLB<1>[((dlin >> 12) + (dlin >> 20)) & FAR_TLB_MASK];
    if t.valid == 0 or t.tag != (dlin >> 12) or t.large != 0 or t.hostpg == 0 { return leaf_far_slow(nip, sel, nx, ci, kw); }
    if ((cr0() >> 31) & 1) != 0 and t.accessed == 0 { return leaf_far_slow(nip, sel, nx, ci, kw); }
    let lo = HOST<4>[t.hostpg + (dlin & 0xFFF)];
    let hi = HOST<4>[t.hostpg + (dlin & 0xFFF) + 4];
    // ③ `pm_check_cs` 순서 — 형 → 특권 → P (A=0 은 되쓰기가 들어 잎으로)
    let acc = (hi >> 8) & 0xFF;
    let dpl = (acc >> 5) & 3;
    var ok2 = 1;
    if (acc & 0x18) != 0x18 { ok2 = 0; }
    if (acc & 4) != 0 {
        if k is RET { if dpl > rpl { ok2 = 0; } } else { if dpl > cpl_ { ok2 = 0; } }
    } else {
        if k is RET { if dpl != rpl { ok2 = 0; } } else { if dpl != cpl_ or rpl > cpl_ { ok2 = 0; } }
    }
    if (acc & 0x81) != 0x81 { ok2 = 0; }
    if ok2 == 0 { return leaf_far_slow(nip, sel, nx, ci, kw); }
    // ④ 조립 · (E)IP 한계 (#GP(0) — 아무것도 커밋 전, 스택 걸음은 bail 이 되돌린다)
    let base = ((lo >> 16) & 0xFFFF) | ((hi & 0xFF) << 16) | (hi & 0xFF000000);
    var lim = (lo & 0xFFFF) | (hi & 0xF0000);
    if (hi & 0x800000) != 0 { lim = (lim << 12) | 0xFFF; }
    if nip > lim { raise #GP(0); }
    let attr = acc | (((hi >> 20) & 0xF) << 8);
    // ⑤ 커밋 — 모드 워드는 CS.D 가 실제로 바뀐 때만 (CPL 은 같은 특권이라 그대로)
    if ((CPU<2>[cs_attr] ^ attr) & 0x400) != 0 { CPU<1>[mode_dirty] = 1; }
    CPU<2>[cs_sel] = (sel & 0xFFFC) | cpl_;
    CPU<8>[cs_base] = base;
    CPU<4>[cs_limit] = lim;
    CPU<2>[cs_attr] = attr;
    CPU<8>[cs_fb_lo_r] = 0;           // 코드 세그먼트 구간: 읽기 [0, limit] · 쓰기 없음 [1, −1] (`jit_segfb_calc`)
    CPU<8>[cs_fb_hi_r] = lim;
    CPU<8>[cs_fb_lo_w] = 1;
    CPU<8>[cs_fb_hi_w] = 0xFFFFFFFFFFFFFFFF;
    if k is RET {
        if ((ci >> 24) & 1) != 0 {    // RETF imm16 — 팝 «뒤» (E)SP += imm (SS.D 로 접는다)
            let adj = ci & 0xFFFF;
            let esp = GPR<4>[4];
            if (CPU<2>[ss_attr] & 0x400) != 0 { GPR<4>[4] = esp + adj; }
            else { GPR<4>[4] = (esp & 0xFFFF0000) | ((esp + adj) & 0xFFFF); }
        }
    }
    return nip;
}

fn stkf<w: width>() -> place<w> { return STK<w>[SS : SP]; }
fn seg_csf<w: width{2}>() -> place<w> { return SEG<w>[CS]; }

// RETF [imm16] — 즉치 = adj | ilen<<16 | 즉치있음<<24
// ★「즉치가 있다」는 **비트**다 — ilen 으로 유도하면 `66 CA imm16`(ilen 4)에서 조정 즉치가 버려진다.
proc retf_pm_p<w: width{2|4}>(ip: nextip<4>, imm: arg<0, 4>) -> u64 opcall {
    place s0  = stkf<w>();
    place s1  = stkf<w>();
    var ci  = imm;
    var nx  = ip;
    var nip = s0;
    var ncs = s1;
    let r = far_pm<RET, w>(nip, ncs & 0xFFFF, nx, ci);
    ip = r;
    done;
}

// far CALL 직접 — `o0` = 오프셋(폭 w, 셸이 접는다) · `o1` = 셀렉터 | ilen<<16
proc callf_pm_p<w: width{2|4}>(ip: nextip<4>, off: arg<0, 4>, si: arg<1, 4>) -> u64 opcall {
    place s0  = stkf<w>();
    place s1  = stkf<w>();
    place cs  = seg_csf<2>();
    var o  = off;
    var sx = si;
    var nx = ip;
    s0 = cs;                          // 옛 CS (폭 w, 0 확장 — 정본 stack_write 그대로)
    s1 = nx;                          // 복귀 (E)IP
    let r = far_pm<CALL, w>(o, sx & 0xFFFF, nx, (sx >> 16) & 0xFF);
    ip = r;
    done;
}

proc jmpf_pm_p<w: width{2|4}>(ip: nextip<4>, off: arg<0, 4>, si: arg<1, 4>) -> u64 opcall {
    var o  = off;
    var sx = si;
    var nx = ip;
    let r = far_pm<JMP, w>(o, sx & 0xFFFF, nx, (sx >> 16) & 0xFF);
    ip = r;
    done;
}
