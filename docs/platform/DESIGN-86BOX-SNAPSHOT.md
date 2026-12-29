# DESIGN — 86Box 스냅샷 (우리 SNP2 와 호환)

> 관련: [../oracle/ORACLE-86BOX.md](../oracle/ORACLE-86BOX.md) · [DESIGN-SNAPSHOT-CORRECTNESS.md](DESIGN-SNAPSHOT-CORRECTNESS.md)
> 86Box 쪽 구현: `tools/86box/src/src/osa_snap*.c`, `include/86box/osa_snap.h`.
> 장치별 필드 매핑: `docs/oracle/INVESTIGATION-86box-*-mapping.md`.

## 왜

86Box(상류)에는 세이브스테이트가 없다.  우리 트리의 86Box 에 **우리 SNP2 포맷 그대로의**
save/load 를 넣어 두 가지를 얻는다.

1. **오라클도 반복 프로브** — 관심 지점 직전 스냅샷 하나에서 계측을 바꿔 가며 재개한다.
2. **같은 게스트 지점의 상태를 바이트로 비교** — 두 축의 스냅샷이 같은 포맷이면 게스트 RAM
   diff 가 곧 답이다.

## 규약

### D1. 교환 포맷의 스키마는 «우리 장치 페이로드» 다

컨테이너(SNP2 v2 헤더 / hw_state / 디바이스 TLV / 페이지 RLE)뿐 아니라 **per-device 페이로드
레이아웃까지 우리 것**이다.  86Box 는 자기 상태를 우리 레이아웃으로 마샬링한다.  86Box 가 들고
있는데 우리 페이로드에 자리가 없는 필드가 나오면 그것은 **우리 장치 구현의 갭**이다 — 우리 쪽을
구현하고 페이로드를 넓힌다.  ∴ 스냅샷 왕복이 **장치 충실도 래칫**으로 작동한다.

양 축의 거울 구조체는 크기를 `_Static_assert` 한다.  상대 축의 사적 레이아웃(예: 86Box `msr_t`)을
통째로 베끼지 않는다 — 중립 표현(예: MSR `(index, value)` 목록)으로 나르고 각 축이 자기 파일에서
매핑한다 (필드가 바뀌면 바꾼 축에서 컴파일이 깨지게).

### D2. 로드는 «동일 구성으로 이미 부팅된 살아있는 머신» 위에 값만 덮어쓴다

포인터·할당·mem_mapping·타이머 링크가 이미 서 있으므로 장치마다 필요한 것은 «필드 복원 + 파생
상태 재유도» 뿐이다.  디스크 이미지는 스냅샷에 안 들어간다 — 양 축 모두 저장 시점과 같은 디스크로
로드한다.  ★로드는 **자기가 대체하는 기계를 철거**해야 한다: 대체당한 머신이 큐·포트·타이머에
남긴 것(예: i8042 포트의 `out_new`, 리셋 직후 즉시 만기 타이머)이 복원된 게스트 위로 쏟아지면 안 된다.

### D3. 세이프포인트 = `pc_run()` 진입부

모니터 콘솔(별도 스레드)은 요청만 걸고, 실제 save/load 는 메인 스레드가 `pc_run()` 맨 앞 —
`cpu_exec()` 직전, hard-reset 처리 뒤 — 에서 한다.  명령 블록 경계이자 타이머가 정합한 유일한 지점이다.
(그래서 `pause` 중에는 세이프포인트가 오지 않아 snapsave 가 실행되지 않는다.)

### D4. 로드 후 버려도 되는 파생 캐시는 무효화한다

TLB lookup(`readlookup2`/`writelookup2`), dynarec 블록 캐시, `pages[]` 는 저장 대상이 아니라 flush 대상이다.

### D4b. 불일치는 «표준 문제» 와 «세부 일치» 로 갈라 처리한다

- **표준 문제 — 있다/없다가 갈리는 것**: 기본값 자체를 맞춘다, 바꾸기 쉬운 쪽에서.  예) COM·LPT 유무는
  실험 ini 의 `serial_enabled` / `parallel_enabled` 를 양 축이 따른다 (`OSA_86BOX_PORTS=1` = ini 무관
  강제 on).  [DESIGN-SERIAL-LPT.md](../device/DESIGN-SERIAL-LPT.md) §4.1.
- **세부 일치 — 맞추는 게 우리 앱에 이득인지 불분명한 것**: 기본값은 두고 **실험 ini 한 줄로 opt-in**
  한다 (실 BIOS/VBIOS 와 같은 모델).  예) `cpu_model` (D6b).

### D4c. 무효화로 안 되는 파생 상태 — «재생» 한다

장치 안에는 `*_out()` 이 레지스터를 쓰는 순간 계산해 두는 **디코드 섀도**(VGA `pallook[]` · `chain4` ·
`fast` · hwcursor 등)가 있다.  레지스터 파일을 memcpy 해도 따라오지 않고, 0 으로 두면 장치가 안 돈다.

∴ 로드는 유도식을 한 벌 더 적지 않는다.  복원한 레지스터를 **게스트가 썼던 것과 같은 포트 쓰기로
다시 흘려보낸다** (MISC → SEQ → GDC → CRTC×2 → DAC → ATTR).  재생 전에 최종 레지스터 파일을 memcpy 로
깔아 두면 핸들러의 교차 참조도 옳은 값을 본다.

- `svga_out` 은 SEQ/GDC 인덱스를 `& 0xf` 로 접는다 → 재생 범위는 0x00–0x0F.  Cirrus 는 GR20–3F 가
  블리터라 재생하면 진짜 BitBLT 가 시작된다.
- S3 는 CR38/CR39/CR11 · SR08 잠금을 재생 동안만 열고 끝에 진짜 값으로 되돌린다.
- **§replay-direct**: 재생은 버스(`outb`)가 아니라 카드 핸들러(`svga->video_out`)로 직접 보낸다.  PCI S3 는
  리셋 때 레거시 포트를 놓았다가 게스트 PCI COMMAND 쓰기에서 다시 잡으므로, 게스트 명령 0 인 창의
  로드에서 버스 재생은 허공으로 간다.  게이트: `video_out` 이 없어 버스로 떨어지면 로그 · 재생 뒤
  `pallook_miss == 256` 이면 ★ (pallook 은 vgapal 의 순함수라 «재생이 카드에 닿았나» 를 절대적으로 묻는다).
- 왕복 게이트(`snapcheck`)는 이 부류를 못 잡는다 — 섀도가 페이로드에 없다.  `[osa_snap] VGAdiag` 의
  save ↔ load-post 대조가 잡는다.

### D4d. PC 스피커 — 포트 0x61 래치는 8254 페이로드가 싣는다

0x61 쓰기 래치 한 바이트 + valid 플래그가 8254 페이로드 헤더의 `reserved[2]` 에 있다 (페이로드 크기 74 B
그대로).  그 바이트가 카운터 2 의 GATE 와 스피커 드라이브를 만들기 때문이다.  로드는 `outb(0x61, latch)`
재생이고, 카운터 복원 **앞**에 둔다 (`set_gate` 가 타이머 위상을 흔들지 않게).

우리 쪽 count 는 저장할 때 «로더가 재현할 수 있는 값» 으로 접는다 — count → 앵커 역변환이 정수 상의
일부를 건너뛰므로, 접어서 **2회차부터 고정점**으로 만든다 (게스트 되읽기 최대 1 tick 오차).

### D4e. 인덱스 공간 «밖» 의 카드 상태 — 카드 부록 블록 (`'VCRD'`)

CRTC/SEQ/GDC/ATTR/DAC 로 서술되지 않는 카드 상태는 재생이 아니라 **값으로** 싣는다.  자리는 VGA 페이로드
의 **VRAM 스트림 뒤** 부록 블록(`osa_vga_card_t`, 매직 `'VCRD'`)이다.
- 존재 판정은 버전이 아니라 «TLV 에 남은 바이트 + 매직».  블록은 자기 `size` 를 들고 **필드는 끝에만
  덧붙인다** — 짧은 블록이면 못 받은 자리를 0 (= present 0 = «그 카드는 안 실렸다») 으로.  리더는 `size`
  기반이다.
- 카드 식별은 카드 파일이 `svga->hwcursor_draw` 비교로 한다 (등록 테이블 불필요).

| 상태 | 왜 인덱스 공간 밖인가 | 접근자 |
|---|---|---|
| S3 하드웨어 커서 전/배경색 + 스택 포인터 | CR4A/4B = 쓰기마다 포인터가 도는 3바이트 스택 (재생이 항등이 아님) | `osa_s3_hwc_col_*` · `osa_s3_virge_hwc_col_*` |
| Cirrus hidden DAC ctrl + 시퀀스 카운터 | 3C6 «연속 4회 읽기» 매직 시퀀스가 여는 창 | `osa_cl_hidden_dac_*` |
| S3 2D 엔진 레지스터 파일 (D4g) | I/O `0x4AE8` + `0x82E8`–`0xE2E8` | `osa_s3_accel_t` ↔ `s3_accel_snap_t` |
| ViRGE 스트림 프로세서 · S3D 블리터 (D4h) | MMIO 0x8180–0x81FC · 0xA000–0xAFFF | `osa_s3_virge_*` ↔ `s3_virge_snap.h` |

**적용 순서 = recalc 가 읽는 상태는 앞, recalc 가 쓰는 상태는 뒤.**  Cirrus hidden DAC · ViRGE 스트림은
`*_recalctimings()` 가 **읽으므로** 재생 뒤·recalc 앞.  S3 2D 레지스터는 `s3_recalctimings()` 가 비-enhanced
모드에서 `multifunc[0xd/0xe]` 를 **쓰므로** recalc 뒤 (그 재유도는 로드가 만든 인공물이라 저장값이 이긴다).

0 은 콜드 부팅 직후의 합법값이라 «누가 썼나» 를 0 으로 추측하지 않는다 — 블록은 카드별 present 플래그를 든다.

★왕복(`snapcheck`)도 재생(`snapreplay`)도 이 부류를 못 잡는다.  재현은 **콜드 부팅한 다른 국면에서 로드**하고
판정은 산출물(프레임)로 한다.  음성 대조 노브 `OSA_SNAP_VGA_NOCARD=1` (부록 적용 끔).  하이컬러에 머무는
머신은 `tools/vga-hold.sh` 로 만든다.

### D4f. 상대 축이 모델링하지 않는 필드는 «값 + 유효비트» 로 싣는다

0 이 합법값인 필드에서 상대 축이 그 레지스터를 모델링하지 않으면(예: 86Box Cirrus/S3 의 `vga_enabled`
= 0x3C3, 쓰는 카드는 `vid_vga.c` 뿐) 받는 쪽이 0 을 곧이곧대로 받아 화면을 끈다.  ∴ 쓰는 쪽이 모델링
하지 않으면 유효비트를 안 세우고, 받는 쪽은 자기 값을 유지하며 로그를 남긴다 (코어 헤더 `reserved[2]`
의 1 B).  반대 방향(우리만 모델링 안 하는 것 — ViRGE 선/폴리곤 워커)도 같다: `s3_virge_ext_valid`.

음성 대조의 «정상» 표본은 **오염되지 않은 계보**(콜드 부팅한 우리 머신)에서 뜬다 — 교차 로드된 머신에서
뜬 스냅샷은 그 오염을 물려받는다.

### D4g. S3 2D 엔진 레지스터 파일

`osa_s3_accel_t`(175 B) ↔ `src/guest/vga/s3_accel.h` `s3_accel_snap_t`.  86Box 가 들고 우리가 안 드는 accel
필드는 전부 이 칩(Trio64)에 없는 분기다 (Vision868/968 ROPBlt, `chip <= S3_86C805I` 의 `color_16bit` 계열,
911/924 전용 버퍼).  `s3->width/bpp` 는 CR50/CR31/CR3A 에서 재유도하므로 안 싣는다.
- **FIFO 는 상태가 아니라 시점이다** — 86Box Trio64 는 포트 쓰기가 호스트 스레드 큐를 거치므로 접근자
  양쪽에서 `s3_wait_fifo_idle()` 로 비운다.  우리 쪽은 명령이 동기 실행이라 드레인이 없다.
- 부록이 커져도 **모듈 버전은 안 올린다** — 버전은 코어 레이아웃을 서술하고, 부록은 `size` + present 로
  읽힌다.  올리면 낡은 86Box 가 쓴 파일이 «모듈 통째 skip» 이 된다.
- 검증: 프로브 `tools/tests/device/s3snap.c` + 판정기 `tools/s3snap-verify.py` + `tools/s3snap-run86.sh`,
  `experiments/ini/video/s3snap{,x}.ini`.  판정은 «값이 계산한 값과 같은가» (프로브가 단계 번호를
  레지스터에 싣고 판정기가 나머지를 다시 계산) — 엔진이 호스트 스레드에서 도는 한 두 실행 비교
  (`snapreplay`)는 결정적이지 않다.

### D4h. ViRGE — 스트림 프로세서 · S3D 블리터

86Box ViRGE 는 8514/A 포트를 모델링하지 않고 MMIO 두 블록으로 답한다.  `osa_s3_virge_streams_t`(88 B) ·
`osa_s3_virge_s3d_t`(868 B) · `osa_s3_virge_s3d_ext_t`(60 B) ↔ `src/guest/vga/s3_virge_snap.h`.
- 스트림 블록은 장식이 아니다 — CR67[3:2]=11 이면 주사 시작·폭·높이가 여기서 나온다.  적용은 recalc «앞».
- **레지스터를 싣고 받는 쪽이 자기 파생을 다시 만든다** — 받는 쪽은 자기 write 경로 헬퍼를 호출한다
  (우리 `s3_streams_write()`).  예외: 0x81E0/E4/E8 은 양 축 모두 raw 가 없어 디코드값을 그대로 싣는다.
- 우리 스트림 상태는 `vga_state_t` 안에 있다 (파일 static 에 두면 우리 자신의 스냅샷에서도 사라진다 —
  «어디에 두었나» 가 곧 «스냅샷이 아는가» 다).
- 86Box 쪽은 접근자 양쪽에서 `osa_virge_drain()` 이 FIFO + 렌더 링을 비운다 (5 초 상한).
- 부호확장: K1/DDA = 12 비트, K2 = 11 비트, 부호는 **마스크 바로 위 비트**.
- 기록만 한 갭: 2D LINE/POLY 미구현 · S3D 레지스터 파일 되읽기 미디코드 · src/dest_base 마스크
  (86Box 는 8 MB 아니면 0x3FFFF8) · pattern_8 저장 표현 차 (동작 동일) · 3D 삼각형 셋업 범위 밖.
- 검증: `tools/tests/device/virsnap.c` + `tools/virsnap-verify.py` + `tools/virsnap-run86.sh`,
  `experiments/ini/video/virsnap{,x}.ini`.

### D4i. 매핑에서 틀리는 것은 필드가 아니라 «색인과 표현» 이다

i8042 매핑 예: 86Box 는 8042 내부 RAM 을 «읽는 명령 번호» 로 색인한다 (바이트 N = `mem[0x20 + N]`,
커맨드 바이트 = `mem[0x20]`) · 마우스 모드 열거가 반대 (`STREAM=0` vs 우리 `RESET=0`) · 해상도 인코딩
(raw 0..3 vs counts-per-mm) · «마지막 명령» 과 «파라미터 대기» 플래그는 다른 필드 · 데이터 리포팅의 원장은
전역 `mouse_scan`.
- 매핑을 쓸 때 **그 필드를 읽는 쪽 코드**를 따라가 색인을 확인한다.
- 판정 상수가 상대 축의 file-static 이면 매핑을 그 파일로 가져간다 (베끼면 썩는다).
- 판별: `snap_inspect.py mod <f> 8042` 페이로드 오프셋 70 = cmd_byte.

### D4j. 메모리 섹션은 «게스트가 보는 주소공간» 이다

`save_memory_stream` 은 페이지마다 `guest_pages[]` 가 가리키는 **실제 backing**(VGAR · SBIO · PRD* …)에서
읽는다 — `guest_mem_base` 선형 덤프가 아니다.  86Box 는 그 범위를 하나의 `ram[]` 에 들고 메모리 섹션을
장치 모듈 **뒤**에 적용하므로, 선형 덤프의 0 이 방금 복원된 BIOS 섀도를 지운다.  로더는 선형 쓰기 그대로다.

### D4k. «누가 내용을 소유하는가» 를 포맷이 말한다 (`MOWN`)

게스트 뷰와 DRAM 이 진짜로 다른 창(PAM attribute 0 = «ROM 읽기, 쓰기 버림» 리전)은 D4j 로 못 닫는다.  소유자
가 범위를 선언하고(`MOWN` TLV v1, `snapshot_declare_owned_range` — i440fx · smm), 수신자는 섹션 순서와
무관하게 그 범위를 메모리 섹션으로 덮지 않는다.  ★받는 쪽에 범위를 하드코딩하지 않는다.
일반화: 한 GPA 를 두 섹션이 말할 수 있으면 누가 이기는지도 포맷이 말해야 한다.

### D5. 이식(graft)된 상태로 얻은 결과는 «독립 축» 이 아니다

우리 상태를 86Box 에 올려 재개한 실행은 진단용 차분 실험이지 오라클의 독립 증언이 아니다.  콜드 부팅한
86Box 만 독립 축이다.  86Box 로드는 `backend_id` 로 축을 읽어 교차 축이면 D5 배너를 찍는다.

### D6. «어느 축이 썼나» 는 `backend_id` 가 답한다

헤더의 `backend_id` 가 축 라벨이다 (`VM_BACKEND_*`: 1/2/3 = 우리, 4 = 86Box, 모르는 값 = 남).  0 을 «86Box
가 썼다» 의 센티넬로 쓰지 않는다.
- 교차 로드에서 여는 게이트는 **우리 호스트 인벤토리 셋뿐**: `vga_vram_mb` · `pci_inventory_hash` ·
  `disk_topology_hash` (상대 축이 계산할 수 없다).  magic · 컨테이너 버전 · valid · `guest_ram_mb` 는 건다.
- 모듈 버전 불일치: 같은 축이면 하드 거절, 교차 축이면 **그 모듈만 건너뛰고 시끄럽게 남긴다**.  로드 끝에
  건너뛴 건수를 한 줄로 요약한다.
- 86Box 의 파생 캐시(x87 표현 · `cpu_cur_status`/`use32`/`stack32`/`oldcpl` · 사이클 회계)는 CPUX v2 에
  싣지 않는다.  86Box 로더는 v1 파일에서도 그것을 **자기가 쓴 파일에서만** 적용한다.

### D6b. 축이 갈리는 디폴트는 ini 키로 맞출 수 있게 — `cpu_model`

ini 키는 **부품 이름**(`cpu_model`)이지 축 이름이 아니다 — ini 가 머신을 서술하고 각 축이 번역한다.
기본값 `pentium2`.
- 우리 앱: CPUID 테이블을 통째로 바꾼다.  ★`cpuid_program_kvm` **전**에 골라야 한다 — 늦으면 같은 게스트가
  엔진에 따라 다른 CPU 를 본다.
- `tools/86run.sh`: 같은 값을 `cpu_family` 로 번역한다 (`cpu_speed`/`cpu_multi` 도 스크립트가 쓴다).
- `cpu_hz`/`cpu_multi` 는 ini 키로 만들지 않는다 — 우리 앱이 지킬 수 없는 서술이다 (타임베이스는 TSC
  스케일링 문제).  호스트가 숨기는 CPUID 비트(예: AMD Zen 의 VME)도 ini 로 못 바꾼다.
- **의도적 차이**: pentiumpro 프로필에서도 `0x8000xxxx` 리프는 남긴다 — SeaBIOS `mtrr_setup()` 이
  0x80000008 의 물리주소 폭으로 physMask 를 만든다.

### D7. 두 축은 «같은 머신» 이어야 한다 — 슬롯 배치까지

교차 로드는 PCI BDF 로 컨피그 공간을 맞춘다.  보드 = **ASUS P/I-P65UP5** (0x00 노스브리지 · 0x01 사우스브리지 ·
0x09–0x0D 확장 슬롯), 비디오는 `0:09.0`.  `pci_inventory_hash()` 가 BDF 를 해싱하므로 슬롯표가 바뀌면 이전
우리 스냅샷은 거절된다.  고정 세트 lockstep 목록은 `tools/86run.sh` 머리 주석에 있다.

한쪽에만 있는 카드(우리 ACPI `0:01.3` 는 PIIX3 오라클에 없다)는 구성 차이다.  ⚠정책이 대칭이 아니다:
86Box 는 로그 후 `continue`, 우리 `pci_emu_snap_load` 는 «saved BDF … not registered» 로
`EFI_INCOMPATIBLE_VERSION` 을 돌려 로드 전체가 중단된다 — 우리 축은 오라클의 BDF 집합이 **우리의
부분집합일 때만** 교차 로드된다.

### D7b. 슬롯표는 파일 하나 — `src/guest/pci/board_slots.inc`

`$PIR` 과 `piix_pci_slot_get_irq()` 는 같은 배선의 서술이라 둘이 따로 옳을 수 없다.  세 소비자가 그 파일을
**include** 한다: `pci_irq.c`(배선) · `third_party/seabios` 의 `pciinit.c`(IRQ 배정) · `pirtable.c`($PIR,
X-매크로).  슬롯 밖 온보드 기능은 옛 QEMU 스위즐을 폴백으로 쓴다.
- ⚠벤더링된 SeaBIOS 는 상대경로로 우리 트리를 include 하므로 OS Adapter 체크아웃 안에서만 빌드된다.
  `.inc` 수정은 SeaBIOS 의 `-MD` 의존성으로 재빌드된다.
- 게스트가 보는 NIC IRQ = 11 (슬롯 0x0A INTA → PIRQ 인덱스 2).

### D8. 로드 지점은 «리셋 전이가 소진된 뒤» 다

부팅 자동 로드(`OSA_SNAP_LOAD`)는 **두 번째 세이프포인트부터** 무장한다.  첫 폴은 `pc_reset_hard_init()`
직후의 같은 `pc_run()` 안이라 리셋이 걸어 둔 장치 타이머가 전부 «즉시 만기» 로 줄서 있고, 로드는 그것을
철거하지 않는다.  `OSA_SNAP_LOAD_AT=<n>` 으로 다시 이분할 수 있다 (`0` = 그 알려진 고장).

A20: i8042 `p2` 와 포트 0x92 래치는 실리지만 `mem_a20_key/alt` → `rammask` 는 86Box 메모리 서브시스템 전역이라
로드가 A20 부분만 같은 식으로 재유도한다 (`write_p2()` 전체 재생은 비트 0 이 CPU 리셋 펄스라 불가).

### D9. 교차 로드의 쓸모 = «앞 단계를 오라클이 밟는 것»

「A 를 한 다음 B 앱의 C 기능을 쓰면 깨진다」 류에서 A·B 를 오라클이 실행하고 결과만 넘긴다.  도구 =
`tools/make-repro-86box.sh`(`make-repro.sh` 의 거울), 사용법은 ORACLE 문서.  디스크 되감기 =
`tools/import-86box-disk.sh` · `make-repro-86box.sh`: 86Box 디스크(`build-86box-disk.sh` 가 만든 «C: 이미지 +
실린더 패딩»)의 앞 C: 크기만큼이 곧 우리 C: 이미지다.

**게스트가 보는 디스크의 원장은 하나 — C: 이미지 파일 그 자체** ([DESIGN-GUEST-DISK.md](DESIGN-GUEST-DISK.md)).
우리 앱이 그것을 통째로 내주고 게스트 쓰기도 그대로 받으므로, 다른 축(86Box · Bochs · QEMU native)도 같은
바이트를 그대로 쓴다 — MBR 을 합성하거나 파티션을 다시 배치하지 않는다.

### D10. MIDI 와이어 상태 — `'MIDW'`

MPU-401 모듈(`'MPU '`)은 칩을 싣는다.  프로그램 체인지·뱅크·볼륨·팬·피치벤드는 와이어를 한 번 지나가고 칩엔
안 남으므로 `'MIDW'`(244 B) 가 따로 싣는다 (86Box 쪽 `src/sound/midi.c` §MIDW).
- 그림자는 와이어의 유일한 통로 한 곳에서 만든다 (`midi_raw_out_byte()` / 우리 `mpu401_midi_out`).
  ★sink 유무 검사보다 **위** — 출력장치가 없어도 게스트 상태는 있다.
- 복원은 바이트 재생: 채널마다 All Sound Off → All Notes Off, 그다음 **뱅크(CC 0/32) → 프로그램 → 벤드**.
  게스트가 건드린 것만(`*_seen`) 되돌린다.

86Box 축이 받지 않는 모듈: `IPTR`(입력 라우터) · `ACPI`.  `PIRQ` 는 의도적 no-op (`osa_snap_pirq.c`) · `SIO ` · `SMM ` 은 받는다.

### D10b. Voodoo 카드 이미지는 «이름별» 로 옮긴다 (2026-11-08)

우리 `VDOO` 모듈은 `voodoo_t` 를 우리 빌드 배치 그대로 싣는다 (`voodoo_host_snap_save`).  두 축의 `voodoo_t` 는 같은
소스지만 호스트 타입(`pc_timer_t` 32/64 B · `mem_mapping_t` 48/112 B) 크기가 달라 그 뒤 필드가 밀린다.  86Box 쪽
(`osa_snap_voodoo.c`) 은 우리 배치표 `osa_voodoo_layout.h` 와 자기 `offsetof` 로 필드를 이름별로 옮긴다 — 표는
`tools/gen-voodoo-layout.py` 가 만들고 `--check` 로 낡음을 본다.  머리의 `sizeof` 가 표와 다르면 거절한다.
옮기지 않는 것 = 프로세스 몫 (사상 · 메모리 포인터 · 스레드·이벤트 · 큐 · 텍스처 캐시 · 재컴파일러 · 타이머 구조체 — 우리
로더의 keep 목록과 같다).  타이머는 «남은 시간» 으로 다시 건다.  저장도 같은 표로 우리 배치를 만든다 (86Box 저장본을
우리가 읽는다 — 2026-11-08 왕복 확인).

### D11. 교차 왕복은 «페이로드 바이트» 로 묻는다

판정 = 우리가 저장한 A 를 86Box 가 로드하고 **곧바로** 다시 저장한 B 에서 그 모듈이 바이트로 같은가.
- 모듈 버전이 어긋나면 그 모듈만 건너뛰어 «로드했는데 값이 다르다» 처럼 보인다 — 엔진 로그부터 읽는다.
- **§canonical**: `populated = 0` 인 슬롯의 나머지 바이트는 0.  큐는 «가장 오래된 것부터» 선형으로, head = 0,
  큐 밖은 0.  (정보가 아닌 바이트를 실으면 교차 대조가 영구 잡음을 낸다.)
- i8042 교차 게이트는 0 이 될 수 없다 — 로더가 의도적으로 재생하는 «저장한 호스트가 빚진 키 뗌»(Ctrl/Alt
  브레이크)과 타이프매틱 재유도 몫 8 바이트가 기대값이다.

### D12. 로드는 포트의 «아직 OB 로 안 올라간 바이트» 도 철거한다

`osa_i8042_load` 는 `kbc_at_port_t::out_new` 를 비운다 — 안 비우면 대체당한 머신의 BAT `0xAA` 가 먼저
올라가 게스트의 마우스 패킷이 한 바이트 밀린다 (서명: 요청하지 않은 축으로 커서가 움직인다).
- 헤드리스 86Box: PS/2 폴은 `(mouse_capture || video_fullscreen) && mouse_scan` 아래라 모니터 `mmove` 가
  `mouse_capture = 1` 을 먼저 세운다.  진단 명령은 `fflush(stdout)` 한다.
- `OSA86_MOUSELOG=1` = 게스트가 실제로 받는 3 바이트를 찍는다 (`[osa_mouse] dx=.. dy=.. -> B0 B1 B2`).

### D13. 게스트 명령 0 인 창의 로드 — MMIO 핸들 · 레거시 창

재현 환경(새 부팅 + `initial_state`)은 게스트가 한 명령도 안 돈 창에서 로드한다.  거기서 성립하는 규약:
- 오라클 축: §replay-direct (D4c).
- 우리 축 **§mmio-sentinel**: VGA MMIO 핸들 센티널(-1)은 카드 분기 밖에서 세운다 (§load-mmio-teardown 이
  셋을 무조건 해제하므로).  `mmio_register()` 핸들은 **세대 태그**(`(gen<<5)|slot`)를 달아 스테일 핸들의
  unregister 를 거절하고 `★ stale unregister` 로 말한다 — 0 은 유효한 핸들이 아니다.
- **§legacy-window** 게이트 (`snapshot.c`, 로드 끝): `0xA0000–0xBFFFF` 의 모든 페이지가 «W 직결» 이거나
  «MMIO 리전이 덮거나» 여야 한다 (`holes=0`).  장치 `load_stream` 안에서 재면 안 된다 — EPT extent 적용과
  다른 모듈의 리전 재유도가 그 뒤다.

## 교차 로드 (M4) · ini 배선 (M5)

- **M4 — 교차 로드.**  우리 스냅샷 → 86Box 재개, 그 반대도.  86Box 는 EPT shadow 섹션에 «레코드 0개» 를
  **명시적으로** 쓴다(8 B) — 우리 로더는 그 오프셋에서 `record_count`(u64)를 먼저 읽으므로 0 바이트면 뒤 RAM
  RLE 를 개수로 오독한다.  VGA 페이로드는 층이다: **공통 코어**(86Box `osa_vga_hdr_t` 와 바이트 동일) →
  VRAM → `'VCRD'` → `'VOSA'`(우리만 가진 상태: Bochs DISPI · 플레인 래치 등).  save 는 읽기 핸들러,
  load 는 포트 쓰기 재생 (확장 인덱스 공간은 raw 배열 복사).  `SNAP_VGA_CORE=1` = 같은 축에서도 코어
  경로 강제.  양방향 스냅샷이 되므로 `tools/make-repro-86box.sh` 가 성립한다.
- **M5 — ini 배선.**  ini 의 `initial_state` 를 `tools/86run.sh` 가 읽어 `OSA_SNAP_LOAD` 로 넘긴다 (경로 =
  ini 디렉터리 기준, 없는 파일은 fatal).  `OSA_86BOX_COLD=1` 이 콜드 부팅(독립 축)으로 되돌린다.
  자동 로드 경로 시험 = `tools/snap-autoload-test.sh`.
- 게이트: `snapcheck` = save→load→save 바이트 동일 (섭동으로 «load 가 no-op 이어도 통과» 를 막는다,
  `OSA_SNAP_CHECK_NEGATIVE=1` 음성 대조).  ★왕복은 로드가 통째로 뭉개도 통과할 수 있으므로 새 모듈은
  «TLV 를 구별되는 값으로 패치 → snapload → snapsave → 필드 대조» 로 살아있는 머신을 통과시켜 검증한다.
  패치 세트는 그 축이 실제로 가질 수 있는 상태로 축마다 따로 짠다.  캡처 증명은 그 장치를 실제로 쓰는
  워크로드에서, 패치 시험은 조용한 게스트에서.

## 장치별 메모

- **세이프포인트가 전송 중일 수 있다 (ATA).**  READ 프리페치는 캐시라 버리고, WRITE 의 미flush 섹터는 저장
  시점에 디스크로 flush 하고, 진행중 512 B 만 싣는다.  파생 필드는 save·load **둘 다** 같은 식에서 나와야
  한다.  ATAPI 는 86Box 쪽이 `scsi_common_t`/`cdrom_t` 라 CDROM 모듈로 분리.
- **정규화하는 표현은 2회차부터 고정점** (ATAPI 결과 버퍼, OPL3 상태 bit 7, PIT count).  1회 왕복 항등을
  요구하지 않는다.
- **OPL3**: 양 축 모두 512 B 레지스터 섀도를 write-through 로 받아 두고, 로드는 리셋된 칩에 재생한다 (Nuked
  `opl3_chip` 은 자기참조 포인터 덩어리).  교환 대상이 아키텍처 레지스터 공간이라 코어 무관.
- **칩셋**: 우리 로드는 PCI 콜백을 타지 않고 파생물을 따로 싣지만 86Box 로드는 write 경로가 BAR·PAM·SMRAM
  라우팅을 재유도한다 → **모듈 등록 순서가 규약** (pci 가 i440fx 보다 먼저).  `pci_irq` 는 86Box 에 등록하지
  않는다 — 없는 상태를 지어내지 않는다 (우리 로더는 TLV 가 없으면 그 모듈을 건드리지 않는다).
- **CPUX v2**: MSR 은 중립 `(index, value)` 목록 (실 BIOS Win95 부팅이 쓰는 31개 — 대부분 MTRR).  읽기가
  실패한 인덱스는 싣지 않는다 (부재 ≠ 0).
- **타이머 위상**: 86Box `pc_timer_t` 는 32:32 고정소수 TSC.  CMOS 는 중립 표현 «그 초 안의 μs» 를 페이로드
  v3 에 둔다.  ★엔진이 리베이스했으면(`osa_snap_timers_rebased()`) 장치는 자기 타이머를 다시 걸지 않는다 —
  혼자 다른 시간축에 놓여 86Box 실행 분할이 바뀐다.  페이로드 위상은 교차 로드용이다.
