# SMM (System Management Mode)

코드: `src/guest/smm.{h,c}` (소프트웨어 SMM · SMRAM 오버레이 정책) · `src/kvm.c` (`kvm_raise_smi`,
SMM 주소 공간 AS1) · `src/guest/pci/i440fx.c` (SMRAMC 0x72) · `src/guest/pci/piix3.c` (APM 포트 0xB2 →
SMI#) · `jit/handlers.c` `ih_rsm`.

## 무엇

SMI# 로 진입해 SMRAM(SMBASE+0x8000)에서 핸들러를 돌고 RSM 으로 돌아오는 모드다.  OS 에 투명하다 —
APM 포트 0xB2 에 OUT 하나를 했더니 결과가 반영돼 있는 것처럼 보인다.  우리는 SMM 을 생략하지 않고
**펌웨어(SeaBIOS·실 BIOS)가 SMRAM 에 설치한 핸들러를 그대로 돌린다** — 호스트가 APM 커맨드를 대신
처리하지 않는다.

## SMI# 경로

`piix3.c` 가 APM_CNT 쓰기를 받으면 칩셋 게이트(PIIX3 SMICNTL 비트 0 && SMIEN 비트 7, PIIX4 보드는
APMC 게이트)를 보고, 열려 있으면 SMIREQ(0xAA) 비트 7 에 사유를 적고 `smm_enter()` 를 부른다.  사유와
SMI 는 같이 움직인다(SMI 없이 사유만 남기지 않는다).

`smm_enter()` 는 **지금 실행 중인 엔진**으로 가른다.

| 실행 엔진 | 경로 |
|---|---|
| HV (KVM) | `raise_smi` → `KVM_SMI`.  KVM 이 커널 안에서 저장·진입·RSM 을 다 한다.  SMM 주소 공간(AS1)이 필요하다 (`KVM_CAP_X86_SMM` && 주소 공간 >1) |
| JIT, 또는 AS1 없음 | **소프트웨어 SMM** (`smm.c`): 상태를 SMRAM save state(P6 32 비트 배치, Bochs `smm.cc` 기준)에 쓰고 오버레이를 켠 뒤 CS:IP = SMBASE:8000 으로.  닫는 `rsm` 은 JIT `ih_rsm` → `smm_rsm()` |

JIT 이 돌 때 `KVM_SMI` 를 쏘면 쉬고 있는 KVM vCPU 에 들어가 핸들러가 영영 안 돌므로 `jit_is_executing()`
이면 소프트웨어 경로로 간다.  중첩 SMI 는 무시한다.

## 메모리

- SMRAM 내용 = 주 DRAM `guest_mem_base + 0xA0000` (늘 있다).  평소 0xA0000-0xBFFFF 는 VGA 다.
- **소프트웨어 경로 오버레이**: `smm_update_overlay(SMRAMC)` 가 정책 한 곳이다 — G_SMRAME 이고 (D_OPEN 또는
  SMM 안)이면 그 창을 DRAM 으로 `vm_remap_page`, 아니면 이전 매핑으로 되돌리고 `vga_mem_ept_update()` 로 VGA
  트랩을 다시 건다.  RSM 뒤에도 무조건 끄지 않고 SMRAMC 로 다시 판정한다 — SeaBIOS 는 D_OPEN=1 인 채 RSM
  직후 SMRAM 에 쓴다.
- **KVM 경로**: 모든 메모리 슬롯을 AS1 에도 거울로 넣고(`kvm_emit_slot`), AS1 의 0xA0000-0xBFFFF 는 **무조건
  DRAM**(`kvm_emit_smram_slot`) — AS0 슬롯 목록에서 유도하면 VGA 가 그 창을 트랩으로 잡는 순간 AS1 에도 구멍이
  나고, KVM `enter_smm()` 의 save state 쓰기가 구멍에 떨어지면 VM 이 아무 출력 없이 죽는다(이후 vcpu ioctl 이
  전부 `-EIO`).

## SMBASE 는 두 곳에 산다

소프트웨어 경로는 `smm.c` 의 `smbase`, KVM 은 커널 안 `vcpu->arch.smbase`(자기가 실행한 RSM 으로만 갱신).
실 BIOS 는 POST 초반에 SMBASE 를 옮기므로 재배치 SMI 가 JIT 에서, 뒤의 SMI 가 HV 에서 돌면 KVM 이 옛 기본값
(0x30000+0x8000)으로 뛰어 트리플 폴트한다.  그래서 **바뀔 때마다** `MSR_IA32_SMBASE`(0x9E)로 KVM 에 거울한다
(`smbase_set`) — 엔진 핸드오프는 단일 초크포인트가 없어서 거기서 맞추지 않는다.

## 스냅샷

`smm.c` 는 정책 상태(in_smm · overlay_active · smbase · SMRAMC 캐시)만 저장한다 — SMRAM 내용은 RAM 덤프에
같이 간다.  `saved_hpa[]`(오버레이 전 호스트 매핑)는 호스트 포인터라 오버레이가 꺼져 있으면 0 으로 저장한다.

## 진단

매 SMI 마다 `[smi] #N — guest at cs:eip` 를 찍고 `TRAP=smi[:N]/…` 으로 그 지점에서 행동(스냅샷·링 등)을 건다
(`guest/debug/trap.h`).
