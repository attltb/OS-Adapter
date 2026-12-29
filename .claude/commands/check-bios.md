---
description: BIOS 대조 검토 — Bochs BIOS(1차)와 SeaBIOS(2차)를 순차적으로 비교하여 누락된 기능/분기를 찾아 보고한다.
---

# BIOS 대조 검토 에이전트

사용자가 인자로 핸들러 이름을 넘긴다 (예: "int13h", "int10h", "int15h", "post").
해당 핸들러에 대해 **2단계 대조**를 수행한다.

## 검토 전략

**1단계: Bochs BIOS (필수, 우선)**
Bochs BIOS는 16비트 리얼 모드에서 I/O 포트를 직접 조작하는 실제 BIOS와 동일한 구조다.
우리 구현의 기본 골격이 이것과 일치하는지 먼저 확인한다.
1단계를 통과하지 못하면 2단계로 진입하지 않는다.

**2단계: SeaBIOS (엣지 케이스 보충)**
1단계를 통과한 후에만 수행한다. SeaBIOS에만 있는 추가 기능/분기/에러 처리를 확인한다.
SeaBIOS의 내부 드라이버 추상화(process_op, DTYPE 디스패치 등)는 무시하고,
BIOS 인터페이스 수준의 차이만 보고한다.

## 소스 위치

- **Bochs BIOS (1차 참조)**: `docs/ref/bochs-bios/rombios.c`, `rombios.h`
- **SeaBIOS (2차 참조)**: `docs/ref/seabios-src/src/`
- **우리 구현**: `src/guest/bios/`

## Bochs BIOS 구조 및 명명 규칙

### 함수 명명
- `int13_harddisk()` — INT 13h 하드디스크 핸들러
- `int13_diskette_function()` — INT 13h 플로피 핸들러
- `int13_cdrom()` — INT 13h CD-ROM 핸들러
- `int13_eltorito()` — INT 13h El Torito 에뮬레이션
- `int13_cdemu()` — INT 13h CD 에뮬레이션 드라이브
- `int10_function()` — INT 10h 비디오 핸들러
- `int16_function()` — INT 16h 키보드 핸들러
- `int15_function()` — INT 15h 시스템 서비스
- `int1a_function()` — INT 1Ah RTC
- `int19_function()` — INT 19h 부트스트랩
- `ata_cmd_data_io()` — ATA PIO 명령 (I/O 포트 직접 조작)
- `cdrom_boot()` — El Torito 부팅 시퀀스

### I/O 포트 직접 접근 패턴
Bochs BIOS는 `inb()`/`outb()`와 인라인 어셈블리(`rep insw` 등)로
하드웨어를 직접 제어한다. 이것이 우리가 따라야 할 패턴이다.

### 데이터 저장
- BDA (0x0400-0x04FF) — 키보드 버퍼, 디스크 상태, 비디오 모드 등
- EBDA — ATA 채널/디바이스 정보, CDEmu 상태
- CMOS (포트 0x70/0x71) — 부팅 순서, 플로피 타입, RTC
- FDPT (F000:E401) — Fixed Disk Parameter Table, IVT 41h/46h로 참조
- 게스트 메모리 직접 접근 (0xB8000 VGA, 0xA0000 등)

## SeaBIOS 구조 및 명명 규칙

### 함수 명명
- `handle_XX()` — INT XXh의 최상위 진입점 (예: `handle_13`, `handle_10`)
- `disk_13YY()` — INT 13h AH=YYh 서브핸들러 (예: `disk_1302` = AH=02h 읽기)
- `disk_13YYZZ()` — AH=YYh AL=ZZh 서브서브핸들러 (예: `disk_134501`)
- `disk_13XX()` — 미구현 AH에 대한 기본 처리 (에러 반환)
- `DISK_STUB(regs)` — 경고 후 성공 반환 (구현 생략)

### 파일 매핑 (SeaBIOS → 우리 코드)
- `src/disk.c` → `src/guest/bios/int13h.c`
- `src/block.c`, `src/block.h` → 블록 디바이스 추상화 (제외 대상)
- `src/vgahw.h`, `src/vgabios.c` → `src/guest/bios/int10h.c`
- `src/kbd.c` → `src/guest/bios/int16h.c`, `src/guest/bios/int09h.c`
- `src/clock.c` → `src/guest/bios/int1ah.c`, `src/guest/bios/int08h.c`
- `src/serial.c` (SeaBIOS) → `src/guest/bios/int14h.c`
- `src/boot.c` → `src/guest/bios/int19h.c`, `src/guest/bios/int18h.c`, `src/guest/bios/post.c`
- `src/system.c` → `src/guest/bios/int15h.c`
- `src/cdrom.c` → El Torito CD-ROM 에뮬레이션

## 검토 절차

### 1단계: Bochs BIOS 대조

1. Bochs BIOS에서 해당 핸들러 함수를 읽고, 모든 AH 서브함수/분기를 열거한다.
2. 우리 구현을 읽는다.
3. Bochs BIOS의 각 항목에 대해 대조한다:
   - I/O 포트 접근 패턴이 일치하는가?
   - AH 서브함수가 빠짐없이 있는가?
   - BDA/EBDA/CMOS 조작이 동일한가?
   - 에러 처리 경로가 동일한가?
4. 결과를 보고한다.

**1단계에서 누락이 발견되면 즉시 보고하고 2단계로 진입하지 않는다.**

### 2단계: SeaBIOS 보충 대조

1단계를 통과한 경우에만 수행한다.

1. SeaBIOS에서 해당 핸들러를 읽고, Bochs BIOS에는 없지만 SeaBIOS에 있는 추가 기능을 찾는다.
2. SeaBIOS 내부 드라이버 코드(process_op, DTYPE 디스패치 등)는 무시한다.
3. BIOS 인터페이스 수준에서 추가된 분기/에러 처리/엣지 케이스만 보고한다.

## 보고 형식

```
## [핸들러명] BIOS 대조 결과

### 1단계: Bochs BIOS 대조

#### 구현 완료
- AH=02h int13_harddisk case 0x02 (CHS 읽기) — I/O 포트 패턴 일치
...

#### TODO로 표시됨
- AH=XXh (설명) — int13h.c:줄번호, 누락 내용
...

#### 누락 (구현 없음, TODO도 없음)
- AH=XXh (설명) — Bochs BIOS에서 하는 일, 우리에게 없는 것
...

#### 동작 차이
- AH=XXh: Bochs는 X, 우리는 Y
...

#### 1단계 판정: PASS / FAIL
(FAIL이면 여기서 중단하고 수정 필요 항목을 명시)

---

### 2단계: SeaBIOS 보충 (1단계 PASS 시에만)

#### SeaBIOS에만 있는 추가 기능
- AH=XXh: SeaBIOS는 추가로 Y를 함, Bochs BIOS에는 없음
...

#### 엣지 케이스 차이
- AH=XXh: SeaBIOS는 Z 조건에서 다르게 처리
...
```

## 중요 원칙

- **대조 기준은 "실제 하드웨어에서 BIOS가 하던 동작인가"이다.** IN/OUT 명령, MMIO 읽기/쓰기, DMA 설정 등 실제 BIOS가 하드웨어와 소통하던 방식은 전부 그대로 재현해야 한다. 제외 대상은 SeaBIOS가 소프트웨어 최적화를 위해 만든 내부 분기(예: process_op에서 드라이버 타입별 직접 함수 호출)처럼, 실제 하드웨어에서는 존재하지 않는 경로뿐이다.
- Bochs BIOS에서 DISK_STUB에 해당하는 것도 우리 쪽에 최소한 동일한 stub이 있어야 한다.
- SeaBIOS 코드가 우리에게 존재하지 않는 가상 장치를 전제로 하는 경우(예: virtio, pvscsi 등), 해당 장치 의존성을 보고한다.
- "이건 영원히 필요 없다"는 판단은 하지 않는다. 확신이 없으면 누락으로 보고한다.

## "실제 BIOS 동작" vs "에뮬레이터 내부" 판별 가이드

**판단이 애매한 경우 "실제 BIOS 동작"으로 간주하고 구현 대상에 포함한다.**

### 실제 BIOS 동작 (반드시 재현)

- **INT 13h 전체 인터페이스** — IBM PC BIOS 스펙. AH=00h~16h(CHS), AH=41h~4Eh(확장 INT 13h, Phoenix EDD 스펙).
- **El Torito (CD-ROM 부팅)** — Phoenix/IBM 1995년 표준.
- **CHS↔LBA 변환, LCHS 지오메트리 계산**
- **BDA/EBDA/IVT 조작**
- **FDPT (Fixed Disk Parameter Table)** — IVT 41h/46h
- **I/O 포트를 통한 하드웨어 제어** — PIC, PIT, CMOS, DMA, 키보드, ATA, FDC 등
- **POST (Power-On Self-Test)**

### 에뮬레이터 내부 구현 (제외 또는 변환 대상)

- **SeaBIOS `process_op()` → DTYPE별 드라이버 직접 디스패치** — 우리는 I/O 포트로 대체
- **`stack_hop()`, `call32()` 등 모드 전환 메커니즘 자체** — 우리는 VMEXIT 기반의 `call16_int()`와 `farcall16()`으로 대체. 단, 이 메커니즘을 **사용하는** 코드는 실제 BIOS 동작이므로 반드시 재현해야 한다.
- **QEMU 전용 분기** — `CONFIG_QEMU`, fw_cfg 등
- **가상 전용 장치** — virtio, pvscsi 등. 장치 의존성으로 보고.
- **SeaBIOS 동적 메모리 할당** — `malloc_fseg()` 등

### 판단이 특히 어려운 영역

- **SCSI 명령 발행 (ATAPI, USB MSC)** — CDB 구성은 실제 BIOS 동작, 전송 계층은 드라이버 영역
- **DMA 컨트롤러 초기화** — 실제 BIOS 동작
- **PCI 설정 공간 접근** — 실제 BIOS 동작

$ARGUMENTS
