// STACK — 자리가 «스택» 인 proc: PUSHF/POPF · 리얼/V86 RETF.
//
// ★**접기 폭이 축이 아니다.**  스택은 `SS.D` 로 접히고 그건 **블록 키에 없다** — 매 실행
//   다시 읽는 런타임 사실이다.  ∴ `STK<w>[SS : SP]` 에 주소 크기 인수가 «없다».
// ★**규율이 선언이 아니라 «유도» 된다.**  자리 자체에는 방향이 없다 — 왼쪽에 나오면
//   PUSH(선감소 · 쓰기 · 성공한 «뒤» SP 커밋), 식 안에 나오면 POP.
// ★★**커밋 순서가 계약이다.**  스택 폴트가 나면 SP 는 **그대로**여야 한다.

// ── 스택 자리 ───────────────────────────────────────────────────────────────
//
// ★세그먼트도 인덱스도 **못박혀 있다** — 스택 접근이 다른 세그먼트를 쓰는 폼은
//   없고, 그래서 이름으로 적는다 (`STR` 의 ES 와 같은 자리).  문법이 그 둘만
//   받는다: 다른 것을 적을 수 없는 것이 그 사실의 선언이다.


include "prelude.dsl";
fn stk<w: width>() -> place<w> {
    return STK<w>[SS : SP];
}

// ── compute 축 ──────────────────────────────────────────────────────────────
//
// ★계산이 «없다» — 값을 옮길 뿐이고, 일어나는 모든 일은 **자리 자신의 성질**
//   (선감소·커밋)이다.

family move_fn(d, s) {
    mov { d = s; }
}

// ── ★PUSHF / POPF — 플래그 갱신 규칙이 «본문» 에 산다 ──────────────────────
//
// ★SP 규칙은 `STK` 자리가 진다 — 남는 것은 **플래그 쪽 규칙뿐**이다.
//
// ★`FLAGS<4>` 는 **날 rflags** 다 — 읽기도 쓰기도 대칭이다.  「스택에 올라가는
//   이미지」로 깎는 것도, 「어느 필드가 갱신되는가」도 이 자리의 성질이 아니라
//   **이 두 명령의 규칙**이라, 아래 본문이 그것을 적는다.  자리에 비대칭을 넣으면
//   같은 자리를 쓰는 다음 명령(IRET)에서 규칙이 또 갈린다.
//
// ★★모드가 규칙을 가르는데 그 모드가 **블록 캐시 키에 없다**: CPL·IOPL·CR4.VME 는
//   한 블록 안에서도 변한다.  ∴ 컴파일러가 판을 나눠 고를 수 없고, 언어가
//   **직접 물어야** 한다 — 그것이 `cpl()`·`iopl()`·`pe()`·`v86()`·`vme()` 다.
//   (키에 있는 것 — CS.D·PE·VM — 은 여전히 컴파일러가 굽는다.)
//
// ★★그리고 **게이트가 스택보다 먼저다**.  V86 에서 IOPL<3 이면(VME 없이) 둘 다
//   #GP(0) 인데, 정본은 그 검사를 스택을 건드리기 «전» 에 둔다 — 우선순위가
//   계약이다(먼저 스택을 만지면 #PF 가 앞질러 나갈 수 있다).  그래서 게이트를
//   자리를 «세우는» 자리에서 낸다.

// PUSHF/PUSHFD — 스택에 올라가는 것은 «실행 상태» 가 아니다: 폭 4 는 VM·RF 를
// 지우고, 폭 2 는 아래 16 비트만 올린다.
proc pushf_p<w: width{2|4}>() -> u64 opcall {
    // ★스택보다 «먼저» — 우선순위가 계약이다
    var vmev = 0;
    if !flags_plain() {
        if !vme_v86() or w == 4 { raise #GP(0); }   // VME 없음 · PUSHFD → 모니터
        vmev = 1;                                    // §vme-vif — 16 비트: IF 자리에 VIF · IOPL 자리에 3
    }
    place fl  = flagraw<4>();
    place dst = stk<w>();
    var img = fl;
    if w == 4 { img = img & ~(VM | RF); }
    if w == 2 { img = img & 0xFFFF; }
    if vmev != 0 {
        img = (img & ~IF) | IOPL;
        if (fl & VIF) != 0 { img = img | IF; }
    }
    dst = img;
    done;
}

// POPF/POPFD — 갱신되는 비트를 «마스크 하나» 로 모으고 한 번에 합성한다.
// 필드마다 대입하지 않는 이유: 그러면 최적화가 마스크를 복원해 주기를 기대하는
// 코드가 되고, 규칙이 여러 줄에 흩어져 어느 비트가 왜 갱신되는지 안 보인다.
proc popf_p<w: width{2|4}>() -> u64 opcall {
    // ★스택보다 «먼저» — 우선순위가 계약이다
    var vmev = 0;
    if !flags_plain() {
        if !vme_v86() or w == 4 { raise #GP(0); }   // VME 없음 · POPFD → 모니터
        vmev = 1;
    }
    place fl  = flagraw<4>();
    place src = stk<w>();
    FLAG.TF = undef;              // 단일 스텝이 TF 를 흔든다 — 대조에서 뺀다
    var popped = src;
    // §vme-vif — 16 비트 VME: TF 를 세우거나 VIP 인 채 IF 를 세우면 꺼낸 «뒤» #GP(0) (SP 는 §sp-undo 가 되돌린다) ·
    //   IF · IOPL 은 그대로 · VIF ← 꺼낸 IF (Bochs POPF_Fw)
    if vmev != 0 {
        if (popped & TF) != 0 or ((popped & IF) != 0 and (fl & VIP) != 0) { raise #GP(0); }
        var vm_ = CF | PF | AF | ZF | SF | TF | DF | OF | NT | VIF;
        var vv = popped;
        if (popped & IF) != 0 { vv = vv | VIF; }
        fl = (fl & ~vm_) | (vv & vm_) | 0x2;
        done;
    }
    var m = CF | PF | AF | ZF | SF | TF | DF | OF | NT;
    // AC·ID 는 32 비트 폼에만 있다 — 폭은 빌드 상수라 이 분기는 «접힌다».
    // ID 는 부품이 CPUID 를 가질 때만 쓰기 가능 (`idbit()` = ID 또는 0 — 486 이 0).
    if w == 4 { m = m | AC | idbit(); }
    // IF — `if_writable` 그대로 (리얼 · V86 IOPL 3 · PM CPL <= IOPL).  PM 에서 못 쓰면 폴트 없이 그대로 둔다.
    if if_writable() { m = m | IF; }
    // IOPL 은 CPL 0 에서만 (리얼모드는 특권이 없으니 언제나).
    if !pe() or (!v86() and cpl() == 0) { m = m | IOPL; }
    fl = (fl & ~m) | (popped & m) | 0x2;   // 예약 비트 1 은 언제나 선다
    done;
}

// ★`IPVAL<w>` — 명령 포인터가 «값» 인 자리.  읽기 = **다음 명령의 주소**, 쓰기 = rip 을
//   그 값으로 **커밋**.

fn ip<w: width>() -> place<w> {
    return IPVAL<w>;
}

// ── ★RETF [imm16] (CB · CA) — 리얼 · V86, 16 비트 프레임 ─────────────────────────
//
// ★모드는 번역 시점 상수다 — 리얼/V86 의 먼 복귀에는 기술자도 특권도 없다: 워드 둘을 팝하고
//   CS 를 «리얼 적재»(선택자 · base = sel<<4, V86 은 속성 F3 · 한계 FFFF 까지 — `SEG` 자리의
//   리얼/V86 문맥이 `load_seg_realmode` 그대로 인라인으로 낸다) 한 뒤 IP 로 뛴다.  C 겹이 없다.
//   PM 은 `flow.dsl` 의 `retf_pm_p`.
// ★팝은 워드 «둘» 이다 — 4 바이트 한 번이 아니다: SP=FFFE 에서 워드 둘은 64K 를 감싸 돌고
//   dword 하나는 한계를 넘는다 (#SS).  중간 팝의 폴트 되돌림은 `popa_p` 와 같은 기구(§sp-undo)가 진다.
// ★모드 워드가 안 바뀐다 — 리얼 적재는 속성을 보존하고 V86 은 늘 F3(D=0)이라 CS.D 가 그대로다.
// ★`spadd` 는 SS.D 로 접는 덧셈 프리미티브다 — 스택 폭이 축이 아니라 `sp = sp + n` 을 적을 수 없다.

fn seg_cs<w: width{2}>() -> place<w> {
    return SEG<w>[CS];
}

proc retf_rm_p<w: width{2}>(ipp: nextip<2>) -> u64 opcall {
    place s0  = stk<2>();         // IP
    place s1  = stk<2>();         // CS
    place cs  = seg_cs<2>();
    var nip = s0;
    cs  = s1;
    ipp = nip;
    done;
}

// ── ★IRET (CF) — 리얼 · V86, 16 비트 프레임 ─────────────────────────────────────────
//
// ★RETF 의 워드 둘 + POPF 의 플래그 규칙 — C 겹(`iret`, handlers.c `do_iret_` 의 «real mode + V86(IOPL=3)» 꼬리)이 하던 그것.
//   게이트(V86 IOPL<3 → #GP(0) · VME → 미모델)는 스택보다 먼저 (`popf_p` 와 같은 우선순위).  팝 셋(IP · CS · FLAGS) 뒤에
//   플래그 → CS 리얼 적재 → IP.  IF 는 리얼이면 언제나 · V86 은 IOPL 3 ∧ VME 없음일 때만 · IOPL 은 리얼에서만 (`popf_p` 규칙).
//   VM 은 16 비트 프레임에 없다 — 모드 워드가 안 바뀐다 (CS.D 는 리얼·V86 에서 늘 0).  사건 비용(IRET_RM · IRET_V86)은 번역이
//   그 명령 레코드에 더한다 (jit_fast — 모드는 번역 상수).
proc iret_rm_p<w: width{2}>(ipp: nextip<2>) -> u64 opcall {
    var vmev = 0;
    if !flags_plain() {
        if !vme_v86() { raise #GP(0); }
        vmev = 1;                     // §vme-vif — iret16_stack_return_from_v86 의 VME 꼴
    }
    place s0 = stk<2>();          // IP
    place s1 = stk<2>();          // CS
    place s2 = stk<2>();          // FLAGS
    place cs = seg_cs<2>();
    place fl = flagraw<4>();
    FLAG.TF = undef;              // 단일 스텝이 TF 를 흔든다 — 대조에서 뺀다 (C 꼴과 같다)
    var nip = s0;
    var ncs = s1;
    var popped = s2;
    if vmev != 0 {
        // 팝 셋 «뒤» 검사 (Bochs 순서) — 폴트면 SP 는 §sp-undo 가 되돌린다 · IF · IOPL 그대로 · VIF ← 꺼낸 IF
        if (popped & TF) != 0 or ((popped & IF) != 0 and (fl & VIP) != 0) { raise #GP(0); }
        var vm_ = CF | PF | AF | ZF | SF | TF | DF | OF | NT | VIF;
        var vv = popped;
        if (popped & IF) != 0 { vv = vv | VIF; }
        fl = (fl & ~vm_) | (vv & vm_) | 0x2;
        cs = ncs;
        ipp = nip;
        done;
    }
    var m = CF | PF | AF | ZF | SF | TF | DF | OF | NT;
    if if_writable() { m = m | IF; }
    if !pe() { m = m | IOPL; }
    fl = (fl & ~m) | (popped & m) | 0x2;
    cs = ncs;
    ipp = nip;
    done;
}

proc retfi_rm_p<w: width{2}>(n: arg<0, 2>, ipp: nextip<2>) -> u64 opcall {
    place s0  = stk<2>();
    place s1  = stk<2>();
    place cs  = seg_cs<2>();
    var nip = s0;
    cs  = s1;
    ipp = nip;
    var k = n;
    spadd(k);                     // 팝 «뒤» (E)SP += imm16
    done;
}
