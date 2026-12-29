// FLAGBITS — EFLAGS 의 비트 이름.
//
// ★표가 컴파일러 «안» 에 있으면 안 되는 것의 예다: 늘어날 때 두 곳을 고치게 되고,
//   한쪽만 고쳐도 조용하다.  소스가 말하면 한 곳이다.
// ★이름은 «마스크» 다 (`IF` = 0x200), 비트 «번호» 가 아니다 — 마스크 합성이
//   플래그 갱신 규칙의 본래 모양이기 때문이다:
//       rflags = (rflags & ~m) | (v & m)

const CF   = 0x000001;   // 자리올림
const PF   = 0x000004;   // 짝수 패리티
const AF   = 0x000010;   // 보조 자리올림 (BCD)
const ZF   = 0x000040;
const SF   = 0x000080;
const TF   = 0x000100;   // 단일 스텝
const IF   = 0x000200;   // 인터럽트 허용 — ★갱신에 특권이 걸린다
const DF   = 0x000400;   // 문자열 방향
const OF   = 0x000800;
const IOPL = 0x003000;   // ★두 비트짜리 «필드» 다 (12~13)
const NT   = 0x004000;   // 중첩 태스크
const RF   = 0x010000;   // 재개 — PUSHF 이미지에서 지워진다
const VM   = 0x020000;   // V86 — 〃
const AC   = 0x040000;   // 정렬 검사 (폭 4 에서만 갱신)
const VIF  = 0x080000;
const VIP  = 0x100000;
const ID   = 0x200000;   // CPUID 가능 (폭 4 에서만 갱신)

// ── FLAGS 자리를 여는 문 ────────────────────────────────────────────────────
//
// ★이름이 `flags` 면 안 된다 — 내장(`flags(d - s)`)과 부딪힌다.
// ★**날 rflags** 다.  「스택에 올라가는 이미지」로 깎는 것은 PUSHF 의 규칙이지
//   이 자리의 규칙이 아니다.

fn flagraw<w: width{4}>() -> place<w> {
    return FLAGS<w>;
}

// ── ★IF 를 쓸 수 있는가 ────────────────────────────────────────────────────
//
// CLI · STI · POPF 가 **같은 규칙**을 쓴다.  「이름 붙인 술어」(함의를 `&&`·`||` 로
// 풀어 쓰지 않는다)가 실제로 값을 하는 자리다 — 사본을 셋 두면 그 셋이 갈린다.
//
// 리얼모드는 특권이 없다 · V86 은 IOPL 3 일 때 (VME 는 IOPL<3 에서만 일한다 — IOPL 3 이면
// VME 가 켜져 있어도 평범한 IF 다: Bochs flag_ctrl.cc · SDM CLI/STI/PUSHF/POPF) · PM 은 CPL <= IOPL.

fn if_writable() -> bool {
    return !pe() or (v86() and iopl() == 3) or (!v86() and cpl() <= iopl());
}

// ★§vme-vif — V86 + IOPL<3 + CR4.VME: 하드웨어가 IF 대신 VIF 를 가상화한다 (폴트가 아니다).
//   16 비트 CLI/STI/PUSHF/POPF/IRET 가 VIF 를 읽고 쓰고 (Bochs flag_ctrl.cc · vm8086.cc
//   iret16_stack_return_from_v86) · 32 비트 PUSHFD/POPFD/IRETD 는 그대로 #GP(0) 다.
fn vme_v86() -> bool {
    return v86() and iopl() < 3 and vme();
}

// CR4.PVI — PM CPL 3 · IOPL<3 의 CLI/STI 가 VIF 를 쓴다.  우리가 «안 내는» 경우다 (XP 는 PVI 를 안 켠다).
fn pvi_cpl3() -> bool {
    return pe() and !v86() and pvi() and cpl() == 3;
}

// ── ★PUSHF/POPF 가 «평범한 밀기/꺼내기» 인가 ───────────────────────────────
//
// V86 에서만 갈린다: IOPL 3 일 때만 평범하다.  IOPL<3 이면 VME 없이는 CPU 가 #GP(0) 를
// 내고 V86 모니터(EMM386/JEMMEX)가 그것을 에뮬레이션하며, VME 면 16 비트 꼴이 IF 대신
// VIF 를 다룬다 (`vme_v86`).
//
// ★리얼모드·PM 은 언제나 평범하다 — IOPL 에 안 걸린다.

fn flags_plain() -> bool {
    return !v86() or iopl() == 3;
}
