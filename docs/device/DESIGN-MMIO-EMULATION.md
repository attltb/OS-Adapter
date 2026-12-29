# MMIO 에뮬레이션 설계 (HV 축)

게스트가 MMIO 영역(VGA 평면 RAM · PAM 영역 · 장치 창 등)에 접근할 때 EPT/NPT 위반을 받아 효과를
재현하는 경로.  구현: `src/guest/mmio.c` (`mmio_dispatch`) · `src/guest/insn_decode.{c,h}`.
호출자: `src/guest/cpu/x86/vm/vcpu.c` (NPF exit).

★이 문서는 **HV 엔진**(게스트 x86 를 하드웨어로) 의 진입 경로다.  JIT 엔진에서는 장치 메모리 접근이
처음부터 함수 호출(`mmio_try_access` · `mmio_region_read/write` …)이라 명령 디코드가 필요 없다.
영역 등록 API(`mmio_register` · 핸들 세대 §handle-gen · unclaimed 기본값)는 두 엔진이 공유한다.

## 원칙

- **KVM-QEMU 모델**: 실 CPU + EPT/NPT 트랩.  트랩된 명령을 **부분 디코드**해 폭 · 방향 · REP 를 처리한다.
  영역 콜백은 `(gpa, value, size)` 단위다.
- **장치 콜백 내부(`vga_mem_write` 의 평면 라우팅 · raster op 등)는 진입 경로와 무관하다.**
- **명령 길이는 SVM · VMX 모두 우리 디코더로 정한다.**  VMX 는 EPT 위반에 명령 길이를 주지 않고,
  SVM 의 NRIP 는 REP 도중 위반에서 트랩된 명령 자신을 가리켜 쓸 수 없다.  백엔드의 `next_rip` 는 무시한다.

## 세 층

1. **크기 인식 MMIO 인터페이스** — 콜백이 1/2/4 바이트를 받는다.
2. **MMIO 전용 미니 디코더** (`insn_decode`) — VGA/PAM 트랩이 실제로 받는 명령만:

   | 꼴 | 옵코드 |
   |---|---|
   | `mov mem,reg` · `mov reg,mem` · `mov mem,imm` · `mov AX,moffs` · `mov moffs,AX` | 88/89 · 8A/8B · C6/C7 · A0/A1 · A2/A3 |
   | `movs` · `stos` · `lods` (+ REP) | A4/A5 · AA/AB · AC/AD |
   | `and/or/xor mem,reg` (평면 raster op 의 RMW) | 20/21 · 08/09 · 30/31 |
   | `cmp mem,reg` · `cmp reg,mem` (VGA 메모리 탐침 루프) | 38/39 · 3A/3B |

   접두: REP/REPNE · 세그먼트 오버라이드 · 0x66 · 0x67.  기본 폭은 CR0.PE 와 CS.D 로 정한다.
   **그 밖은 진단 로그 (`log_unsupported` — RIP · 명령 바이트 · GPA) 뒤 미처리로 돌린다** — 새 꼴이 나오면 family 에 더한다.
3. **REP 인식 루프** (`do_string_loop`) — 한 트랩 안에서 최대 `MMIO_STRING_REP_MAX` (65535, QEMU TCG
   `REP_MAX` 와 같다) 회를 처리하고 SI/DI/CX 를 주소 크기 폭(16 bit 랩 포함) 으로 갱신, DF 반영.
   CX = 0 이면 RIP 를 넘기고, 그 전에 상한이나 영역 경계에 닿으면 RIP 를 그대로 두어 CPU 가 재진입한다
   (상한은 보류 중인 인터럽트 전달 기회를 보장한다).  MOVS 는 양쪽 어느 쪽이든 영역일 수 있다.

플래그: CMP 는 EFLAGS 가 유일한 효과이고 바로 뒤 Jcc 가 분기하므로 정확히 계산한다 (`set_flags_sub`).
AND/OR/XOR 의 플래그는 모델링하지 않는다 (raster op 뒤에 분기하지 않는다).

## 게스트 주소 변환 계층

페이징을 켠 게스트(DOS extender · Win3.x enhanced · Win9x)에서는 linear ≠ physical 이다.  EPT/NPT 모델에서
트랩된 operand 의 gva→gpa 는 하드웨어가 이미 끝냈다(받은 NPF gpa).  우리가 직접 걸어야 하는 곳은 하드웨어가
gpa 를 주지 않는 둘뿐이다:

1. **명령 fetch** — `CS:RIP` 에서 다시 읽는다 (`fetch_insn_bytes`, 15 바이트가 페이지를 가로지르면 나눠 읽는다).
2. **MOVS 의 트랩 안 된 쪽 operand** 와 string 루프 후속 반복의 주소 — SI/DI 를 우리가 전진시키므로.

`moffs` 꼴도 같은 변환을 쓴다.  같은 페이지 반복 변환은 1 엔트리 캐시(`xlate_cached`) 로 줄인다.

### 결정 1 — 경량 walk

읽기 전용 walk.  present 비트는 안전장치로만 본다(없으면 진단과 함께 실패 — 정상 게스트에선 안 생긴다).
**권한 검사 · A/D 비트 쓰기 · #PF 주입은 하지 않는다** — 하드웨어가 이미 했다.

### 결정 2 — 페이징 모드 커버리지

- legacy 32 bit 2 단계 + PSE 4 MB 라지페이지 · PAE (3 단계 · 2 MB 페이지, §pae-jit · 4 GB 위 프레임은 실패): 구현 (`guest_lin_to_phys`).  PSE-36 (4 GB 위) 는 없다.
- long mode / LA57: 영구 제외 (64 bit 게스트를 돌리지 않는다).

```
guest_lin_to_phys(lin):
    if !(CR0.PG):            return lin
    pde = mem_read32((CR3 & ~0xFFF) + ((lin >> 22) & 0x3FF)*4)
    if !(pde & P):           fail
    if (pde & PS) && CR4.PSE: return (pde & 0xFFC00000) | (lin & 0x3FFFFF)
    pte = mem_read32((pde & ~0xFFF) + ((lin >> 12) & 0x3FF)*4)
    if !(pte & P):           fail
    return (pte & ~0xFFF) | (lin & 0xFFF)
```

## 레퍼런스

- `docs/ref/qemu-master/target/i386/emulate/x86_mmu.c` (`mmu_gva_to_gpa` · `walk_gpt` · `x86_read_mem_ex`) — 변환 계층 템플릿.
- `docs/ref/qemu-master/target/i386/tcg/seg_helper.c` — string 명령 에뮬.
- `docs/ref/bochs-master/cpu/paging.cc` (`translate_linear_legacy`) — walk 알고리즘 (우리는 권한·A/D 생략).
