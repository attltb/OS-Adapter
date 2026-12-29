// SEGLOAD — ★**세그먼트 레지스터가 «자리» 다**.  POP Sreg · LDS/LES/LFS/LGS/LSS · 리얼/V86 far CALL/JMP ·
//   세그먼트 적재 proc.
//
// ★**쓰기가 «적재» 인 자리**: 세그먼트에 쓰는 것은 **기술자를 걷고 캐시를 채우는 일**이고,
//   그 과정에서 #GP/#NP 가 난다.  ∴ `SEG` 는 `GPR` 의 폭 변종이 아니라 **다른 자원**이다.
//   읽기는 평범하다: 선택자 하나다.
//
// ★폭이 **축이 아니다.**  선택자는 언제나 16비트다.

// ── 세그먼트 자리 ───────────────────────────────────────────────────────────
//
// ★첨자가 `reg_slot` 이다 — **인코딩이 고른다**(ModRM 의 reg 필드).  그것이 곧
//   CS 가드가 여기 붙는 이유다: 못박힌 세그먼트라면 CS 일 수가 없다.


include "prelude.dsl";
type sreg_h<w: width{2}> = {
    reg: reg_slot,
}

fn sreg<w: width{2}>(o: sreg_h<w>) -> place<w> {
    return SEG<w>[o.reg];
}

// ── compute 축 ──────────────────────────────────────────────────────────────
//
// ★계산이 «없다».  일어나는 모든 일은 **자리 자신의 성질**(적재)이다.

family move_fn(d, s) {
    mov { d = s; }
}

// ── ★POP Sreg ───────────────────────────────────────────────────────────────
//
//     스택 읽기 → SP 커밋 → 세그먼트 적재 → (실패하면 SP 되돌림)
//
// ★★**스택에서 먹는 바이트 수는 «피연산자 폭» 이지 세그먼트 폭이 아니다.**
//   POP Sreg 는 opw 바이트를 먹고 하위 16비트만 선택자로 쓴다 (세그먼트 폭(2)으로 먹으면
//   32비트 PM 에서 SP 가 2 모자란다 — Doom/DOS4GW `push ds; pop es`).

fn stk<w: width>() -> place<w> {
    return STK<w>[SS : SP];
}

// ★몸(팝 · 되돌림 기록 · 세그먼트 적재) — 세그먼트 레지스터는 굽기 열쇠다.
//   몸은 «값» 으로 적는다 (`let` — calc 레인).
proc pop_sreg_b_p<w: width{2|4}>(dst: sreg<2>) -> u64 opcall {
    place src = stk<w>();
    let v = src;
    dst = v;
    done;
}

// ── ★LDS/LES/LFS/LGS/LSS — 먼 포인터.  세그먼트가 «못박혀» 있다 ─────────────
//
//   ① **못박힌 세그먼트.**  첨자가 이름이다 — **니모닉이 정한다**.  그래서 CS 일
//      수가 없고, ∴ **CS 가드가 없다** (정본 `do_lxs` 도 그렇다).
//
//   ② **먼 포인터 — 접근이 «하나» 다.**  오프셋 w 바이트와 선택자 2 바이트를
//      따로 읽으면 페이지를 걸친 포인터에서 폴트가 두 번 나고, 그건 다른 기계다.
//      ∴ `FAR` 는 **한 번 읽고** `off | (sel << 8w)` 를 낸다 — 정본의 `fp` 그대로다.
//
// ★★그리고 **순서가 계약이다**: 세그먼트를 «먼저» 적재하고 GPR 은 그다음이다.
//   PM 에서 적재가 폴트나면 GPR 은 손대지 않은 채여야 한다 — 정본이 그 자리에
//   「GPR untouched」/「commit GPR after」라고 적어 두었다.
//
// ★LSS 는 `lds` 와 한 글자 다르다: 자리가 `SEG<2>[SS]` 다.  인터럽트 그림자는 디코더의 판정이고
//   (`fx->sets_shadow`) LSS 는 안 세운다.  PM 의 SS 규칙(`pm_check_ss`)은 세그먼트 자리의 느린 길이 진다.
// ★`FAR` 도 게스트 메모리라 주소가 «세그먼트 : 오프셋» 이다 (`MEM` 과 같은 규칙).
type farptr_h<w: width> = {
    seg: seg_num,
    ea:  offset,
}

fn farptr<w: width>(o: farptr_h<w>) -> place<w> {
    return FAR<w>[o.seg : o.ea];
}

fn seg_ds<w: width{2}>() -> place<w> { return SEG<w>[DS]; }
fn seg_es<w: width{2}>() -> place<w> { return SEG<w>[ES]; }
fn seg_fs<w: width{2}>() -> place<w> { return SEG<w>[FS]; }
fn seg_gs<w: width{2}>() -> place<w> { return SEG<w>[GS]; }
fn seg_ss<w: width{2}>() -> place<w> { return SEG<w>[SS]; }

proc lds_p<w: width{2|4}>(dst: reg<w>, src: farptr<w>) -> u64 opcall {
    place sg  = seg_ds<2>();
    let fp = src;                  // ★접근 하나
    sg  = fp >> (8 * w);           // 선택자 — «먼저» 적재한다
    dst = fp;                      // 오프셋 — 성공한 뒤 커밋 (자리 폭으로 잘린다)
    done;
}

proc les_p<w: width{2|4}>(dst: reg<w>, src: farptr<w>) -> u64 opcall {
    place sg  = seg_es<2>();
    let fp = src;
    sg  = fp >> (8 * w);
    dst = fp;
    done;
}

proc lfs_p<w: width{2|4}>(dst: reg<w>, src: farptr<w>) -> u64 opcall {
    place sg  = seg_fs<2>();
    let fp = src;
    sg  = fp >> (8 * w);
    dst = fp;
    done;
}

proc lgs_p<w: width{2|4}>(dst: reg<w>, src: farptr<w>) -> u64 opcall {
    place sg  = seg_gs<2>();
    let fp = src;
    sg  = fp >> (8 * w);
    dst = fp;
    done;
}

proc lss_p<w: width{2|4}>(dst: reg<w>, src: farptr<w>) -> u64 opcall {
    place sg  = seg_ss<2>();
    let fp = src;
    sg  = fp >> (8 * w);
    dst = fp;
    done;
}


// ── ★§far-rm — far CALL / JMP 리얼 · V86, 16 비트 오퍼랜드 (직접 9A·EA · 간접 FF /3 · /5) ──────
//
// ★모드는 번역 시점 상수다 — 리얼/V86 의 먼 이동에는 기술자도 특권도 없다: CS 를 «리얼 적재»
//   (`SEG` 자리의 리얼/V86 문맥 = `load_seg_realmode` 그대로, 인라인) 하고 IP 로 뛴다.  C 겹이 없다.
//   정본 = `ih_callf`/`ih_jmpf` 의 리얼 팔 (16 비트 폼은 한계 검사가 없다).  PM 은 `flow.dsl` 의
//   `callf_pm_p`/`jmpf_pm_p`.
// ★순서 = 정본: 먼 포인터 읽기(간접, 한 접근) → 옛 CS 밀기 → 복귀 IP 밀기 → CS 적재 → IP.
//   두 번째 밀기의 폴트 되돌림은 `pusha_p` 와 같은 기구(§sp-undo)가 진다.  모드 워드는 안 바뀐다 (리얼 적재).
// ★«옛 CS» 는 `SEG` 자리를 읽은 값(선택자)이다 — 쓰기(적재) «앞» 에 읽는다.

fn seg_cs<w: width{2}>() -> place<w> { return SEG<w>[CS]; }

// ★직접 폼의 즉치는 «하나» 다 — ptr16:16 은 인코딩 그대로 `off | sel<<16` (4 바이트)이고, 그래서 간접 폼의
//   먼 포인터 값과 같은 모양이다 (자원 읽기도 셋: 즉치 · 옛 CS · 복귀 IP).
proc callf_rm_p<w: width{2}>(fpi: arg<0, 4>, ipp: nextip<2>) -> u64 opcall {
    place s0  = stk<2>();
    place s1  = stk<2>();
    place cs  = seg_cs<2>();
    let fp = fpi;
    s0  = cs;                     // 옛 CS
    s1  = ipp;                    // 복귀 IP (다음 명령)
    cs  = fp >> 16;
    ipp = fp;
    done;
}

proc jmpf_rm_p<w: width{2}>(fpi: arg<0, 4>, ipp: nextip<2>) -> u64 opcall {
    place cs  = seg_cs<2>();
    let fp = fpi;
    cs  = fp >> 16;
    ipp = fp;
    done;
}


// ══ ★§desc-nocache — PM 데이터 세그먼트(DS/ES/FS/GS) 적재: 기술자를 캐시 없이 매번 인라인으로 걷는다 ══
//
// `SEG` 자리의 PM 내림이 부른다 (SS 는 부르기 전에 C 스텁으로 간다).  널 선택자(색인 0, RPL 무관)는 폴트가
// 아니라 «사용 불가» 적재다 — 속성만 0 이 되고 base·limit 은 옛 값이 남는다 (정본 `load_seg_protected_ex`).  규칙 = 정본 `pm_seg_walk_data`
// 순서: 테이블(LDT 사용 가능 · 한계) → S=0 → 실행 전용 코드 → 특권(conforming 이 아니면 max(CPL,RPL) ≤ DPL) → P.
// A=0(되쓰기) · TLB 미스·장치·걸침 · expand-down 의 한계 4G−1 · 폴트는 전부 «느린 길» — `sel | 0x10000` 을 돌려주면
// 부른 자리가 기존 C 스텁(SEGLOAD)을 탄다 (폴트 분류는 C 정본 한 벌).  성공이면 숨은 캐시·segfb 를 커밋하고 0.
// 모드 워드(FLAT)는 여기서 안 본다 — ES/SS/DS 적재 뒤 §flat-guard 가 본다.

axis segx { ES | CS | SS | DS | FS | GS }
const SEG_TLB_MASK = 4095;

// ★V86 세그먼트 적재: 선택자 · base = sel<<4 · 타입 3 데이터 기술자(attrib F3 · limit FFFF) · segfb 구간 [0, FFFF].
//   `SEG` 자리의 V86 내림이 `call [rbp + rdi*8 + seg_proc + 48]` 로 부른다 (리얼은 선택자·base 둘뿐이라 인라인).
proc seg_v86<seg: segx>(sel: u32) -> u64 opcall {
    CPU<2>[sg_sel] = sel;
    CPU<8>[sg_base] = sel << 4;
    CPU<2>[sg_attr] = 0xF3;
    CPU<4>[sg_limit] = 0xFFFF;
    CPU<8>[sg_fb_lo_r] = 0;
    CPU<8>[sg_fb_hi_r] = 0xFFFF;
    CPU<8>[sg_fb_lo_w] = 0;
    CPU<8>[sg_fb_hi_w] = 0xFFFF;
    return 0;
}

proc seg_pm<seg: segx>(sel: u32) -> u64 opcall {
    if (sel & 0xFFFC) == 0 {
        CPU<2>[sg_sel] = sel;
        CPU<2>[sg_attr] = 0;
        // §null-clr — 검증 판 (§no-undef) 이고 호스트가 NullSelectorClearsBase 면 숨은 base·limit 도 0 (HV 축 = 실리콘 · jit_null_hidden).
        if null_clears() != 0 {
            CPU<8>[sg_base] = 0;
            CPU<4>[sg_limit] = 0;
        }
        CPU<8>[sg_fb_lo_r] = 1;
        CPU<8>[sg_fb_hi_r] = 0xFFFFFFFFFFFFFFFF;
        CPU<8>[sg_fb_lo_w] = 1;
        CPU<8>[sg_fb_hi_w] = 0xFFFFFFFFFFFFFFFF;
        return 0;
    }
    let cpl_ = cpl();
    var ok = 1;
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
    if ok == 0 { return sel | 0x10000; }
    let t = TLB<1>[((dlin >> 12) + (dlin >> 20)) & SEG_TLB_MASK];
    if t.valid == 0 or t.tag != (dlin >> 12) or t.large != 0 or t.hostpg == 0 { return sel | 0x10000; }
    if ((cr0() >> 31) & 1) != 0 and t.accessed == 0 { return sel | 0x10000; }
    let lo = HOST<4>[t.hostpg + (dlin & 0xFFF)];
    let hi = HOST<4>[t.hostpg + (dlin & 0xFFF) + 4];
    let acc = (hi >> 8) & 0xFF;
    var ok2 = 1;
    if (acc & 0x10) == 0 { ok2 = 0; }                  // S=0 → #GP (C)
    if (acc & 0x0A) == 0x08 { ok2 = 0; }               // 실행 전용 코드 → #GP (C)
    if (acc & 0x0C) != 0x0C {                          // conforming 코드가 아니면 특권
        let rpl = sel & 3;
        var eff = cpl_;
        if rpl > cpl_ { eff = rpl; }
        if eff > ((acc >> 5) & 3) { ok2 = 0; }
    }
    if (acc & 0x81) != 0x81 { ok2 = 0; }               // P=0 → #NP (C) · A=0 → 되쓰기 (C)
    if ok2 == 0 { return sel | 0x10000; }
    let base = ((lo >> 16) & 0xFFFF) | ((hi & 0xFF) << 16) | (hi & 0xFF000000);
    var lim = (lo & 0xFFFF) | (hi & 0xF0000);
    if (hi & 0x800000) != 0 { lim = (lim << 12) | 0xFFF; }
    // segfb (`jit_segfb_calc`) — 데이터 expand-down: [limit+1, D ? 4G−1 : FFFF] · 그 밖 [0, limit] · 쓰기는 «데이터 ∧ W» 만
    var lo_r = 0;
    var hi_r = lim;
    if (acc & 0x1C) == 0x14 {
        if lim == 0xFFFFFFFF { return sel | 0x10000; }   // limit+1 이 32 비트를 넘는다 — C 가 64 비트로
        lo_r = lim + 1;
        if (hi & 0x400000) != 0 { hi_r = 0xFFFFFFFF; } else { hi_r = 0xFFFF; }
    }
    CPU<2>[sg_sel] = sel;
    CPU<8>[sg_base] = base;
    CPU<4>[sg_limit] = lim;
    CPU<2>[sg_attr] = acc | (((hi >> 20) & 0xF) << 8);
    CPU<8>[sg_fb_lo_r] = lo_r;
    CPU<8>[sg_fb_hi_r] = hi_r;
    if (acc & 0x1A) == 0x12 {
        CPU<8>[sg_fb_lo_w] = lo_r;
        CPU<8>[sg_fb_hi_w] = hi_r;
    } else {
        CPU<8>[sg_fb_lo_w] = 1;
        CPU<8>[sg_fb_hi_w] = 0xFFFFFFFFFFFFFFFF;
    }
    return 0;
}
