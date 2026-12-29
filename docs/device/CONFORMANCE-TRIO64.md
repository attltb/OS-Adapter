# S3 Trio64 스펙 적합성 카탈로그

> 비디오 카드 세 장(ViRGE/DX · Cirrus GD5446 · Trio64)의 기능을 스펙으로 판정하는 카탈로그의 Trio64 판이다
> (규칙은 [CONFORMANCE-VIRGE-DX.md](CONFORMANCE-VIRGE-DX.md) 와 같다).  행 = 스펙 기능 하나 → 우리 구현(파일 · 함수 · 상태)
> → 판정하는 스위트 행.  «남은 것» 목록은 맨 끝 절.

## 판정 규칙

- **판정자 = 스펙에서 계산한 기대값.**  스펙 = `docs/ref/datasheets/S3-DB014-B-Trio32-Trio64-1995-03.txt`
  (Trio32/Trio64 데이터북).  우리 칩은 Trio64(PCI 5333:8811) — Trio32 와 다른 곳은 행에 적었다.
- **86Box 는 판정자가 아니다.**  우리 Trio64 는 86Box `vid_s3.c` 계보라 일치는 독립 증거가 아니다.
- 행 상태: 구현 · 부분(빠진 것 한 줄; «저장만») · 없음 · 해당 없음 · 보류(스펙이 모호·침묵하거나 의도적 편차라 판정을 미룬 행 — 사유를 칸에 적는다).
- 집계는 기계적이다: 파트 A = 「우리 구현」 칸의 마지막 상태 표기, 파트 B = 첫 `**…**`.

## 총계

| 부 | 범위 | 행 | 구현 | 부분 | 없음 | 해당 없음 | 보류 |
|---|---|---|---|---|---|---|---|
| A | VGA 표준 · 확장 SR/CR · RAMDAC 색 모드 · 클럭 · HW 커서 · 선형 창 · PCI | 242 | 175 | 30 | 0 | 34 | 3 |
| B | Enhanced Commands 엔진 (8514 계열) · MMIO | 198 | 154 | 5 | 0 | 34 | 5 |

## 스위트

게스트 테스트 소스는 `tools/tests/device/` 에 있다.  행 id 는 각 카탈로그 행의 «우리 구현» 칸에 달려 있다.

| 스위트 | 판정 대상 |
|---|---|
| `t64rb` (+ `t64rb_tab.h`) | 되읽기·동작 — 파트 A 기능 목록 |
| `t64blt` | 가속기 정확 픽셀 (파트 B 엔진) |
| `t64scn` | 스캔아웃 (HW 커서 · CR67 · CR5D 블랭크 · 3DA 창) |
| `t64eng` | 엔진 확장 (폴리라인·다각형·사다리꼴 · READ_SEL · MULT_MISC · GP_STAT · 패킹 MMIO · 베이스 · 16/32 bpp) |
| `t64irq` | 인터럽트 (VGA 래치 · 42E8 상태 · INTA) |
| `t64lfb` | 선형 창 (CR58 b4 / 4AE8 b4 게이트 · 64K 창 · CR6A · A000 차단) |
| `t64res` | 잔여 행 (46E8 · 102 슬립 · PCI04 · READ_SEL 8146 · MISC b1 …) |
| `vgastd` | 표준 VGA (세 카드 공용 바이너리, 카드 자신의 책으로 판정) |

---

## S3 Trio64 (86C764) 기능 카탈로그 — 파트 A (VGA 표준 · 확장 SR · 확장 CR · RAMDAC · 클럭 · 커서 · PCI 구성)

- 판정 기준(정본) = **S3 DB014-B (1995-03) Trio32/Trio64 데이터북** `docs/ref/datasheets/S3-DB014-B-Trio32-Trio64-1995-03.txt` (아래 "txt 줄" 은 이 파일의 줄 번호).
  쪽 줄 = 각 장(§14-§19) 레지스터 설명 쪽의 줄, A-표 줄 = 부록 A 표(12906-14100)의 항목 줄.  **표와 본문이 갈리면 본문(장)을 따른다**(공통 판정 규칙).
- 대상 구현 = `video = s3_trio64` 판 (`vga_card_is_s3 && vga_s3_is_trio64`, vga_device.c · 966-974).  경로는 모두 `src/guest/vga/` 기준(달리 적은 것 제외).
- ★**전제 (모든 행에 걸림)**: 이 데이터북은 Trio32 와 Trio64 를 한 권으로 다룬다.  우리는 **Trio64 (PCI 5333:8811, CR2D/2E = 88/11)** 다(vga_device.c, vga_regs.c).  두 칩이 갈리는 자리(CR2E · 색 모드 12 · CR65 b4-3 · CR58 크기 11 · CR36 크기 코드 · SRA b6 · PD 버스 폭)는 행의 비고에 «Trio32 차이» 로 적었다.  부록 A 와 §19 에 Trio64V+(DB018) 기능(새 MMIO · 스트림)은 **없다** — 그 칩은 다른 부품이다.
- ★**86Box 계보**: 우리 Trio64 경로의 대부분은 `tools/86box/src/src/video/vid_s3.c` 에서 왔다(코드 주석에 줄이 있다).  86Box 와의 일치는 독립 증거가 아니다 — 비고의 «86Box 계보» 표시는 «스펙 근거가 아니라 오라클 근거로 서 있는 동작» 이라는 뜻이다.
- 상태: **구현** = 그 필드의 스펙 의미를 수행하는 코드를 확인함 · **부분** = 무엇이 빠졌는지 한 줄 · **없음** · **해당 없음**(핀/전기/테스트 전용/VL-Bus 전용 등 에뮬레이터에서 의미 없음).  "저장만" = 되읽기는 되나 동작 의미 없음 → 부분.
- 검증 채널: 되읽기 · 스캔아웃 · 타이밍 · 부작용 · 관측 불가.
- Section 2-4 (Mechanical / Pins / Electrical, txt 559-2118) · §6.2 VL-Bus (2671 부근) · §7.3-7.5 DRAM 타이밍·공유 프레임버퍼 (3136-3522): **해당 없음** — 에뮬레이터에 핀·전기·DRAM 특성 없음.  아래에서도 핀 방향/트라이스테이트/패드 타이밍/VL-Bus 비트는 "해당 없음" 으로 묶는다.
- Enhanced Commands (42E8 · 4AE8 · 9AE8 …, §13.2-13.4 · §18) 와 MMIO 레지스터 파일은 **파트 B**.  여기서는 그 레지스터가 파트 A 기능(선형 창 · MMIO 창 선택 · 인터럽트 · 커서 활성)을 OR 로 거드는 자리만 행에 적는다.

---

### 1. 일반 레지스터 (MISC · Feature · Input Status · 3C3 · 셋업 46E8/102)

| 기능 | 레지스터 (포트/인덱스 · 비트) | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| I/O 주소 선택 (3Bx/3Dx) | 3C2 W / 3CC R · b0 | §14.1 6857-6859 · A-1 12946 · 6832-6833 | vga_regs.c (쓰기 필터), 2163, 1751 · 구현 | 되읽기 · 부작용 (반대편 포트 무시) | |
| CPU 비디오 메모리 접근 허용 | 3C2/3CC · b1 | 6861-6863 | vga_regs.c 저장 — 바뀌면 EPT·선형 창 재평가(2415), 1970 되읽기; vga_dispmem_on vga_device.c = 메모리 디코드(PCI04 b1 · 46E8 b3 / 102 SLP) ∧ MISC b1 — A0000 창 vga_mem.c · EPT 1113 · 선형 창 매핑 vbe.c (레지스터(MMIO) 창은 표시 메모리가 아니라 제외) · 구현 (vgastd misc_b1_a0000 · t64res misc_b1_lfb) | 부작용 (b1=0 에서 A0000 · LFB 무응답) | ViRGE 카탈로그 §1 과 같은 공유 경로 |
| DCLK 선택 | 3C2/3CC · b3-2 | 6874-6881 · §9.2 3843-3850 | vga_regs.c; vga_dot_clock vga_regs.c — **Trio64 는 10·11 을 둘 다 PLL 로 읽는다**(708); 00/01 프리셋은 SR15 b1 아래 2366-2377 (t64rb misc_00_preset · misc_01_preset) · 부분(10 = Reserved(6877) 인데 PLL 사용) | 타이밍 (3DA 주기) · 되읽기(SR12/13) | 10→PLL 은 86Box 계보 (vid_s3.c s3_trio64_getclock 5377) |
| 예약 = 0 | 3C2 · b4 | 6883 · A-1 12949 | 되읽기 0 (vga_regs.c) · 구현 | 되읽기 | |
| 상위 64K 페이지 선택 | 3C2/3CC · b5 | 6885-6887 | vga_regs.c 저장, 1972 · 부분(저장만: 홀짝 페이지 선택 효과 없음) (vgastd misc_b5_page · misc_b5_m12 · misc_b5_chain · misc_b5_chain4 — S3 는 SILENT) | 부작용 (홀짝 모드 메모리) | DB014-B 는 «high/low 64K page» 만 — 어떤 모드에서 어느 주소 비트인지 침묵 |
| HSYNC/VSYNC 극성 | 3C2/3CC · b6, b7 | 6889-6895 | vga_regs.c · 부분(저장만) | 되읽기만 (극성은 관측 불가) | |
| 전원 값 00H | 3C2 | 6848-6850 "A hardware reset sets all bits to zero" | vga_regs.c 부근 (MISC 전원값 0 — §miscout-poweron) · 구현 | 되읽기 (POST 전) | |
| Feature Control VSYNC OR DE | 3?A W / 3CA R · b3 | 6899-6916 · A-1 12961-12968 | vga_regs.c (b3 저장), 1964-1965 되읽기 · 부분(저장만: VSYNC 출력 효과 없음) | 되읽기 | 핀 효과는 관측 불가 |
| 모니터 SENSE | 3C2 R (Input Status 0) · b4 | 6941-6943 · §8.4 3731-3736 · 3685-3688 | vga_regs.c (팔레트 0 의 R+G+B ≥ 0x4E → 0, 아니면 0x10) · 구현 | 되읽기 (DAC 0번 값 바꿔 가며) | 330 mV 비교기의 수치 대응은 스펙 침묵 — 임계 0x4E 는 86Box 계보 |
| CRT 인터럽트 대기 | 3C2 R · b7 | 6947-6951 · §10.7 4630-4644 | vga_regs.c `s3v_isr0_bit7` → vbe.c — 귀선 래치(s3v_vsync_tick 1356-1378)가 Trio64 에도 선다 · 구현 (t64irq v_pend · v_latch_only_st) | 되읽기 · 부작용(IRQ) | CR11 b4/b5 · CR32 b4 와 한 묶음 (§11) |
| 예약 비트 = 0 | 3C2 R · b3-0, b6-5 | 6939, 6945 | vga_regs.c (그 비트 0) · 구현 | 되읽기 | |
| 디스플레이 비활성 (H/V 블랭크) | 3?A R · b0 | 6967-6970 · A-1 12989 | vga_regs.c 부근 (vblank 또는 hblank 창) · 구현 | 타이밍 | hblank 창이 CR5D b2 · b3(+64 DCLK)를 쓴다(calculate_retrace_timing vga_regs.c, — §3 CR2/CR3 행).  CR43 b7 은 클럭 반감으로 들어온다(818-819) |
| 예약 = 1 | 3?A R · b2 | 6974 "Reserved = 1" · A-1 12991 | vga_regs.c — 두 S3 모두 0x04 · 구현 (t64rb ISR1) | 되읽기 | DB019-B 와 같은 정의 |
| 수직 귀선 활성 | 3?A R · b3 | 6976-6978 | vga_regs.c (vrstart..vrend 창 — S3 는 CR17 b7 = 0 이면 0), calculate_retrace_timing vga_regs.c (CR17 b2 이면 수직 값 ×2 1044) · 구현 (vgastd cr17b7_stop · cr17b2_ratio) | 타이밍 | |
| 비디오 피드백 (AR12 b5-4 MUX) | 3?A R · b5-4 | 6988-6992 · AR12 9233-9242 | vga_regs.c — 텍스트 모드 · 표준 16 색 평면 그래픽 · 모드 13h 는 AR12 b5-4 MUX 가 고르는 색 출력을 빔 위치에서 취함(§vdt-mux, vga_text_attr_out render.c · vga_gfx_attr_out render.c,; 모드 13h 는 AR10 b6 팔레트 우회라 출력 = 픽셀 바이트, S3 의 256 색 주사는 평평하게 센다 render.c), 확장(Enhanced) 모드만 읽을 때마다 토글(86Box `cgastat` 모델, 1747-1748) · 부분(Enhanced 모드에서 AR12 MUX/색 출력 미반영) (vgastd isr1_mux_gfx00-11 · isr1_mux_256_00-11) | 되읽기 | |
| 예약 = 0 | 3?A R · b1, b7-6 | 6972, 6994 | 0 · 구현 | 되읽기 | |
| AFF 리셋 | 3?A 읽기 부작용 | §14.5 9023-9024 | vga_regs.c `flip_flop = 0` · 구현 | 부작용 (다음 3C0 쓰기가 인덱스) | |
| 3C3 (VGA Enable) | 3C3 | **Trio64 데이터북에 3C3 VGA Enable 레지스터가 없다** — 3C3 은 CR65 b2=1 일 때만 셋업 주소(46E8 대체): 5142 · 9366 · 9406 · 11014-11018 | CR65 b2 = 1 이면 셋업 레지스터(46E8 대체) — 디코드가 꺼져 있어도 받는다 vga_regs.c → trio_decode_on vga_device.c; CR65 b2 = 0 이면 vga_regs.c 저장, 1820-1822 되읽기 (`vga_enabled`) · 부분(CR65 b2 = 0 에서 스펙에 없는 레지스터를 저장·되읽기) (t64res cr65_3c3_off · cr65_46e8_ign; t64rb 3C3 · vgastd p3c3_b0 SILENT) | 되읽기 · 부작용 | ViRGE(DB019-B §13.1) 와 정의가 **다르다**.  86Box 계보(공유 svga) |
| 비디오 서브시스템 셋업 모드 · 디코드 허용 | 46E8 W · b3, b4 | §14.6 9382-9408 · A-1 13375-13379 · §11.1 4688-4700 | 저장 s3_accel.c (`setup_md`, 매핑 재계산) → trio_decode_on vga_device.c: b3 = 1 ∧ b4 = 0 (∧ 102 b0 = 1) 일 때만 vga_pci_io_on / vga_pci_mem_on 이 참 (1088-1097) — VGA 포트 읽기·쓰기(vga_regs.c · 2232) · Enhanced 포트(s3_accel.c · 1992, 46E8 쓰기 자신은 예외) · A0000-BFFFF 창(vga_mem.c) 이 꺼진다 ; 선형 창(BAR0 — vbe_lfb_reeval vbe.c 이 vga_pci_mem_on 을 거쳐 이 게이트를 본다)과 Trio64 MMIO 창(s3_mmio_read/write vbe.c · 1950 — 엔진에 넘기기 전에 게이트)도 꺼진다 · 구현 (t64res se46e8_io_off · se46e8_mem_off · se46e8_reenable · se46e8_setup_io · se46e8_lfb_off) | 부작용 (디코드 끈 뒤 3C2/A0000 응답) | 46E8 은 쓰기 전용(9384) — 되읽기 채널 없음.  전원값 00H — 열린 VBIOS 가 맨 처음 08H 를 쓴다 |
| 셋업 옵션 선택 (슬립) | 102 · b0 | 9343-9368 · A-1 13372-13374 | 포트 102 s3_accel.c → trio_102_read8/write8 vga_device.c — 셋업 모드(46E8 b4, CR65 b2 면 3C3 b4 — trio_setup_reg 1067-1070)에서만 b0 저장·되읽기, 운영 모드에선 쓰기 무시·읽기 FFh; b0 = 0 이면 trio_decode_on(1075)이 모든 디코드를 끈다.  전원값 0(1066) — 열린 VBIOS 는 11.1 깨우기 순서(46E8 = 10h · 102 = 01h · 46E8 = 08h, vgasrc/s3trio64.c).  스냅샷 복원은 «깨어 있음»(s3_accel.c) · 구현 (t64res slp102_off · slp102_rd · slp102_on · slp102_ign) | 부작용 (셋업 모드에서 102 b0=0) · 되읽기 | 셋업 모드에서만 의미 — 46E8 b4 와 한 묶음.  응답 없는 상태의 102 읽기값(FFh)은 스펙 침묵 — 버스 부동값으로 둠 |

### 2. 시퀀서 (SR0-SR4 · 인덱스)

| 기능 | 레지스터 | 스펙 근거 | 우리 구현 | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| SR 인덱스 | 3C4 · b4-0 (b7-5 예약) | 7007-7022 · A-1 12996-12998 | vga_regs.c (8비트 저장), 1629-1630 되읽기 · 구현 | 되읽기 | b7-5 되읽기 값은 스펙 침묵(R) · 표 12-1 "3 to 4 bits"(5089) 는 본문과 모순(요약) |
| 비동기/동기 리셋 | SR0 · b0, b1 | 7060-7066 "no function for the Trio32/Trio64" · A-1 13003-13004 | vga_regs.c — S3 는 b0 1→0 에서 SR3·charmap 을 지우지 않는다(2275-2276, 두 S3) · 구현 (t64rb SR0) | 되읽기 · 부작용(SR3) | DB019-B 와 같은 정의 |
| 8/9 도트 문자 클럭 | SR1 · b0 | 7093-7095 | vga_dots_per_clock vga_regs.c, 타이밍 707 · 구현 | 스캔아웃 · 타이밍 | |
| 시리얼라이저 2/4 문자마다 로드 | SR1 · b2, b4 | 7099-7109 | vga_regs.c 저장; 소비자 = 그래픽 인덱스 경로 vga_render_gfx.c (loadevery 2/4) · 부분(텍스트 경로 미적용) | 스캔아웃 | |
| 내부 문자 클럭 = DCLK/2 | SR1 · b3 | 7103-7105 | vga_regs.c x_dotclockdiv2, 457, 710-711 · 구현 | 스캔아웃 · 타이밍 | |
| 화면 끔 | SR1 · b5 | 7111-7113 | vga_regs.c, vga_display_blanked vga_raster.c · 구현 | 스캔아웃 | |
| 평면 쓰기 허용 | SR2 · b3-0 | 7119-7132 | vga_regs.c, vga_mem.c/760 · 구현 | 부작용 (VRAM) | |
| 글꼴 B / 글꼴 A 선택 | SR3 · b4,1-0 / b5,3-2 | 7145-7179 | vga_text_charmap_addrs vga_regs.c — S3 는 SR4 b1 = 0 이면 글꼴 선택의 셋째 비트(b4/b5)만 남겨 글꼴 0/4 만 (1249,, 7154-7158) · 구현 (vgastd font_map1 · font_sr4b1) | 스캔아웃 (텍스트) | 7176-7177 "same table as the character font select A" — B 를 A 로 적은 오타(DB019-B 와 같은 문장) |
| 확장 메모리 (256K) | SR4 · b1 | 7208-7210 | vga_regs.c 저장, 바뀌면 창 재계산 2457 → vga_window_decodes vga_mem.c (b1 = 0 ∧ chain-4 아님 → 평면당 16 KB / 홀짝 32 KB 밖은 디코드 안 함), 빠른 쓰기 §uvga vga_mem.c 의 같은 조건 · 구현 (vgastd sr4_b1_hi · sr4_b1_lo) | 부작용 | 범위 밖 쓰기가 어디로 접히는지는 책이 말하지 않는다(우리: 버림).  SR3 글꼴 제한(7157-7158)은 §2 SR3 행 |
| 순차/홀짝 주소 | SR4 · b2 | 7212-7217 | vga_regs.c, vga_mem.c §chain2 · 구현 | 부작용 (VRAM) | |
| Chain-4 | SR4 · b3 | 7219-7229 | vga_regs.c, vga_mem.c · 구현 | 부작용 · 스캔아웃 | |
| 미정의 SR05-07 | SR5-7 | (표 없음 — A-1 13002-13041 에 05-07 없음) | vga_regs.c → 0xFF · 구현 | 되읽기 | 스펙 침묵 (86Box 계보, vid_s3.c 의 `seqaddr >= 5 && < 8`) |

### 3. CRTC 표준 + 확장 타이밍 (CR0-CR18 · CR22 · CR24/26 · CR3B · CR3C · CR42 · CR43 · CR5D · CR5E)

| 기능 | 레지스터 | 스펙 근거 | 우리 구현 | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| CRTC 인덱스 폭 | 3?4 · b7-0 | 7811-7826 "Bits 7-0 CRTC ADDRESS" · A-1 13121-13122 "7-0" | vga_regs.c — 두 S3 모두 8비트 · 구현 (t64rb CRX) | 되읽기 · 부작용(0x92→CR12 별칭) | 86Box Trio64 는 7비트(vid_s3.c `(chip == S3_TRIO64V2) ? val : (val & 0x7f)`) — 데이터북(7825 · 13122)의 8비트를 따랐다 |
| 확장 CR 저장 공간 | 3?5 · idx>0x18 | §15 9591-9595 · §16 10176-10181 · §17 10481-10483 | vga_regs.c (읽기), 2753-2933 (쓰기, vs.s3.crtc[256]) · 구현 | 되읽기 | 0x19-0x2C·0x3D-0x3F·0x44·0x5B·0x5F·0x61-0x62·0x64·0x6D-0x7F 는 스펙에 없는 인덱스 — 원시 저장(스펙 침묵) |
| 수평 총계 (+b8 CR5D b0) | CR0 · b7-0 | 7856-7871 · 10898 · 표 11-2 4898-4899 | vga_regs.c (htotal, CR5D b0); CR43 b7 2배 818-819 (두 S3) · 구현 (t64rb cr5d_ht8 · cr43_hctr_x2) | 타이밍 | |
| 수평 표시 끝 (+b8 CR5D b1) | CR1 · b7-0 | 7875-7889 · 10900 | 향상 모드 폭 vbe_render.c (CR5D b1 포함), 블랭크 판정 vga_regs.c (CR5D b1), 레거시 폭 vga_render_gfx.c · 테두리 표시 끝 vga_regs.c (CR5D b1) · 부분(CR43 b7 은 타이밍에만 — 폭 계산엔 없음) (t64scn cr5d_b1_width SILENT — 2304 px 가 우리 표면 1600 px 에 안 들어간다) | 스캔아웃 | |
| 수평 블랭크 시작 (+b8 CR5D b2) | CR2 · b7-0 | 7902-7916 · 10902 | 스캔아웃 블랭크 vga_regs.c (CR5D b2, vga_blank_active 384-447) · 3DA b0 창·테두리가 쓰는 hbstart vga_regs.c 도 CR5D b2 · 구현 (t64scn hb_base · cr5d_b2_shb8 · cr5d_b2_3da) | 타이밍 · 스캔아웃(테두리) | |
| 수평 블랭크 끝 (6비트: CR3[4:0]+CR5[7]) + 64 DCLK 연장 | CR3 · b4-0, CR5 b7, CR5D b3 | 7932-7938 · 8024-8025 · 10904-10906 "BLANK pulse extended by 64 DCLKs" · 표 11-2 4903-4906 | 스캔아웃 블랭크 vga_regs.c (6비트 + Trio64 CR5D b3 = 64 DCLK 연장) · 3DA b0 창·테두리 hbend vga_regs.c 도 같은 연장 · 구현 (t64scn hb_base · cr5d_b3_ext64 · cr5d_b3_3da) | 타이밍 · 스캔아웃 | ★ViRGE(DB019-B) 는 CR5D b3 를 «EHB 의 7번째 비트» 로 정의 — Trio64 는 **다른 정의**(+64 DCLK) · 연장은 줄 끝에서 멈춘다 (§hblank-wrap — 스펙 침묵 · 실 ROM 의 0115h 가 b3 를 켜서 이어 세면 왼쪽 40 px 이 가려짐 · 2026-12-20) |
| 디스플레이 인에이블 스큐 | CR3 · b6-5 | 7940-7951 | 저장만 · 부분(저장만) (vgastd cr3_skew1 · cr3_skew2 · cr3_skew3 SILENT — 그림 위치는 책이 정하지 않는다) | 스캔아웃 | |
| 수평 동기 시작/끝·스큐 (+b8 CR5D b4, +32 DCLK CR5D b5) | CR4 · b7-0, CR5 · b4-0, b6-5, CR5D b4/b5 | 7965-8013 · 10908-10912 · 표 11-2 4907-4912 | 저장만 (HSYNC 를 아무 데서도 계산 안 함) · 부분(저장만) | 관측 불가 (상태 비트에 HSYNC 없음) — 되읽기만 | CR5D b5 도 ViRGE 와 다른 정의(+32 DCLK) |
| 수직 총계 (11비트) | CR6 + CR7 b0/b5 + CR5E b0 | 8029-8044 · 10937 | vga_regs.c · 구현 | 타이밍 | 모순: 표 12-1 "bit 9 is bit 5 of CR47"(5107-5108) vs 8035 "Bit 9 is bit 5 of CR7" |
| CRTC 오버플로 | CR7 · b0-b7 | 8048-8073 · A-1 13157-13169 | 각 필드 리더에 분산: VT/VRS/SVB vga_regs.c, VDE vga_vdisplay_end 394-426 · 구현 | 타이밍 · 스캔아웃 | |
| 프리셋 행 스캔 | CR8 · b4-0 | 8098-8101 | vga_raster.c · vga_render_gfx.c (공유 경로, ViRGE 카탈로그 §3) · 구현 | 스캔아웃 | |
| 바이트 팬 | CR8 · b6-5 | 8103-8104 | cirrus_start_latch cirrus_gd54xx.c · 구현 | 스캔아웃 | |
| 최대 스캔 라인 / SVB b9 / LC b9 / 더블 스캔 | CR9 · b4-0, b5, b6, b7 | 8110-8136 | vga_render_gfx.c (공유), vga_regs.c · 구현 | 스캔아웃 | |
| 텍스트 커서 시작/끔 · 끝 · 스큐 | CRA · b4-0, b5; CRB · b4-0, b6-5 | 8147-8198 | vga_device.c, vga_cursor_addr vga_regs.c (스큐 = 주소 가산) · 구현 | 스캔아웃 | |
| 표시 시작 주소 (20비트) | CRC/CRD + CR69 (+옛 CR31 b5-4 / CR51 b1-0) | 8208-8229 · 표 12-1 5122-5123 · 9715-9723 · 10554-10558 · 11170-11175 | cirrus_start_latch cirrus_gd54xx.c, vbe_render.c; 확장 = s3_bank_recompute vga_regs.c — CR69 b3-0 이 0 이 아니면 그것, 아니면 CR31 b5-4 · CR51 b1-0 (CR31/51/69 쓰기마다 3072 · 3096 · 3102) · 구현 | 스캔아웃 | 모순: CR69 폭 (요약 §모순 6) — 본문의 4 비트(11170-11171)를 따랐다.  레지스터는 쓴 값 그대로 읽힌다(86Box 는 합친 래치를 돌려준다) |
| 커서 위치 주소 (20비트) | CRE/CRF + CR69 | 8233-8254 · 표 12-1 5124-5125 | vga_cursor_addr vga_regs.c — S3 는 시작 주소 확장(CR69, 아니면 CR31 b5-4 · CR51 b1-0 — s3_bank_recompute 의 ma_ext)을 b19-16 으로 붙인다 (8237-8238 · 9715-9716) · 구현 (t64scn cur_ext) | 스캔아웃 (텍스트 커서) | A-1 은 CRE/CRF 를 «Enhanced Mode 의 HW 커서 전경/배경색» 이라고도 적는다(13205-13209) — 본문·CR4A/4B(10362-10394) 와 모순, CR4A/4B 가 이긴다 |
| 수직 귀선 시작 (11비트) | CR10 + CR7 b2/b7 + CR5E b4 | 8266-8277 | vga_regs.c · 구현 | 타이밍 | |
| 수직 귀선 끝 | CR11 · b3-0 | 8293-8298 | vga_regs.c · 구현 | 타이밍 | |
| 수직 인터럽트 클리어/비활성 | CR11 · b4, b5 | 8300-8314 · §10.7 4634-4644 | vbe.c (b4=0 → 래치 지움), 1370 (b4=1 동안 귀선마다 래치), 1270 (b5=1 → 핀 끔) — 세 카드 공용 · 구현 (t64irq v_clr · v_b4_held · v_b5_disables) | 부작용(IRQ) · 되읽기(3C2 b7) | §11 과 한 묶음 |
| 리프레시 3/5 | CR11 · b6 | 8327-8332 | 저장만 · 해당 없음 | 관측 불가 | DRAM 리프레시 |
| CR0-7 쓰기 잠금 (CR7 b4 제외) | CR11 · b7 | 8334-8338 | s3v_std_crtc_lockmask vga_regs.c → 3055-3058 (두 S3) · 구현 (t64rb cr11_cr0 · cr11_cr4 · cr11_cr6 · cr11_cr7_lcm8 · cr11_cr7_vde) | 부작용 (쓰기 무시) · 되읽기 | CR33 b1 · CR35 b4/b5 와 한 마스크(표 11-1 4814-4821, §6) |
| 수직 표시 끝 (11비트) | CR12 + CR7 b1/b6 + CR5E b1 | 8342-8356 · 10939 | vga_vdisplay_end vga_regs.c, vbe_render.c · 구현 | 스캔아웃 · 타이밍 | 모순: 8347 "8 bits of the 10-bit address" vs 8355 "11-bit Value" |
| 논리 화면 폭 (10비트) | CR13 + CR51 b5-4 (/ CR43 b2) | 8360-8389 · 10567-10569 · 10272-10274 · 표 11-3 4959-4960 | cirrus_rowoffset cirrus_gd54xx.c, vga_recalc_line_offset vga_regs.c, vbe_render.c · 부분(CR31 b3 "doubleword 강제"(8388-8389 · 9711-9712) 가 레거시 line_offset 에 미반영 — 향상 경로는 ×8 고정이라 결과적으로 맞음) | 스캔아웃 | rowoffset=0 → 256 처리는 86Box 계보, 스펙 침묵.  배수 모순(요약 §모순 9) |
| 밑줄 위치 | CR14 · b4-0 | 8406-8407 | vga_render_text render.c — AR10 b1 = 1 이고 속성 01h/09h 칸의 스캔라인 CR14[4:0] 을 전경으로 · 구현 (vgastd ul_ar10b1_on · ul_attr09) | 스캔아웃 (흑백 속성 텍스트) | AR10 b1 과 한 묶음.  DB014-B 는 어느 속성이 밑줄인지 적지 않는다 — 01h/09h 규칙은 GD5446 TRM(7421-7445) 의 VGA 표.  «(밑줄 스캔라인 수) − 1»(8407)을 0 기준 스캔라인으로 읽었다 |
| 4문자마다 카운트 | CR14 · b5 | 8409-8413 | 그래픽 인덱스 경로 vga_render_gfx.c (dwordincr → incevery 4) · 부분(텍스트 경로 미적용) | 스캔아웃 | |
| 더블워드 모드 | CR14 · b6 | 8415-8417 | vga_scan_remap vga_render_gfx.c, vga_regs.c · 구현 | 스캔아웃 | |
| 수직 블랭크 시작 (11비트) | CR15 + CR7 b3 + CR9 b5 + CR5E b2 | 8423-8437 · 10941 | vga_regs.c · 구현 | 스캔아웃 (높이 클램프) · 타이밍 | 첫 블랭크 줄 = 값 + 1 (§vblank-start 2026-12-29 · t64scn vb_start_edge · vgastd cr15_edge) |
| 수직 블랭크 끝 (8비트) | CR16 · b7-0 | 8449-8465 · 표 11-2 4927-4928 "Least significant eight bits" | 스캔아웃 블랭크 vga_regs.c · 435 (8비트 비교) · 테두리 계산 1012-1016 (`& 0x7F`, 7비트) · 보류(책 모순 — 8461 «least significant 8 bits» ↔ 8465 «maximum … 63 scan line units»: 테두리를 8 비트로 넓힐 판정 기준이 없다) (t64scn cr16_8bit; vgastd cr16_base · cr16_b7 SILENT — 8461/8465 자기모순) | 스캔아웃 (위쪽 테두리) | IBM/86Box 계보의 7비트.  모순: 8461 "8 bits" vs 8465 "maximum … 63 scan line units" |
| CGA/HGC 뱅크 (MA13/MA14 치환) | CR17 · b0, b1 | 8481-8496 | vga_scan_remap vga_render_gfx.c · 구현 | 스캔아웃 | |
| 수직 총계 2배 (HR/2) | CR17 · b2 | 8498-8514 | calculate_retrace_timing vga_regs.c — 수직 총계·표시 끝·귀선 µs 를 ×2, CR17 쓰기마다 재계산 3319-3322 · 부분(타이밍만 — 렌더러는 프로그램된 줄 수를 그대로 그린다) (vgastd cr17b2_ratio) | 타이밍 · 스캔아웃 | CR35 b5 가 잠그는 비트(9924) |
| 워드 모드 카운트 /2 | CR17 · b3 | 8516-8520 | 그래픽 인덱스 경로 vga_render_gfx.c (wordincr → incevery 2) · 부분(텍스트 경로 미적용) | 스캔아웃 | |
| 주소 랩 16K | CR17 · b5 | 8524-8531 | vga_scan_remap vga_render_gfx.c · 구현 | 스캔아웃 | |
| 바이트 모드 | CR17 · b6 | 8533-8537 | vga_render_gfx.c, vga_regs.c 부근 · 구현 | 스캔아웃 | |
| 귀선/동기 활성 (하드웨어 리셋) | CR17 · b7 | 8539-8543 | vga_display_blanked vga_raster.c (화면 블랭크), 3DA b3 귀선 정지 vga_regs.c (두 S3) · 구현 (vgastd cr17b7_stop; cr17b7_b0 관측) | 스캔아웃 · 타이밍 | 3DA b0 은 S3 책에서 «retrace period» — 정지 대상인지 침묵(관측만) |
| 라인 비교 (11비트) | CR18 + CR7 b4 + CR9 b6 + CR5E b6 | 8556-8573 · 10949 | vga_line_compare vga_regs.c, vga_split_display_line 386-392 · 구현 | 스캔아웃 (화면 분할) | ADVFUNC_CNTL b0 로 분할을 끄는 규칙(349-350)은 86Box 계보 — 스펙 침묵 |
| CPU 래치 읽기 | CR22 · b7-0 (R) | 8577-8588 · A-1 13263-13264 | vga_regs.c — GR4 b1-0 이 고르는 CPU 래치 (두 S3) · 구현 (t64rb CR22L) | 되읽기 | DB019-B 와 같은 정의 |
| 속성 인덱스/AFF 읽기 | CR24 = CR26 · b4-0, b5, b7 | 8600-8621 "It can be read at either index 24H or 26H" · A-1 13265-13268 | vga_regs.c — b7 AFF · b5 ENV · b4-0 인덱스, CR26 = CR24 (두 S3) · 구현 (t64rb CR24) | 되읽기 | ★Trio64 는 CR26 = CR24 가 **정의**(ViRGE/DX 는 CR26 재정의로 SILENT).  b7 = «Inverted» AFF(8620-8621) — 극성은 ViRGE 의 CR24 b7 과 같은 문제.  표 "5-0 index"(13266) vs 본문 b4-0 + b5 ENV |
| FIFO 페치 시작 (+b8 CR5D b6, CR34 b4) | CR3B | 10123-10140 · 10914 · 9858-9860 | 저장만 · 해당 없음 | 관측 불가 | 모순: 10130 "Bit 9 of this value is bit 6 of CR5D" vs 10138 "9-bit Value" · CR5D "SFF 8"(10914) — DB019-B 와 같은 오기 |
| 인터레이스 귀선 시작 | CR3C | 10144-10157 · A-2 13519-13520 | 확장 CR 원시 저장(vs.s3.crtc[0x3c]) 만 · 부분(저장만) | 타이밍 | |
| 인터레이스 모드 | CR42 · b5 | 10239-10254 · 표 11-3 4967-4968 | vga_interlace vga_regs.c, vbe_render.c · 구현 | 스캔아웃 (높이 2배) | |
| CR42 예약 비트 | CR42 · b4-0, b7-6 | 10247, 10256 | vga_regs.c 원시 저장, 2048 원시 되읽기 · 구현 | 되읽기 | 예약 비트 읽기값 = 스펙 침묵 (t64rb CR42 는 b5 만 판정) |
| 옛 논리 화면 폭 b8 | CR43 · b2 | 10272-10274 | cirrus_gd54xx.c, vga_regs.c · 구현 | 스캔아웃 | CR51 b5-4≠0 이면 비활성 규칙 구현(792) |
| 수평 카운터 2배 | CR43 · b7 | 10285-10287 · 표 12-1 5093-5106 | calculate_retrace_timing vga_regs.c — 두 S3 `clock >>= 1`, 쓰기 시 재계산 2896-2899 · 구현 (t64rb cr43_hctr_x2) | 타이밍 · 스캔아웃 | 타이밍만 — 폭·블랭크 기하엔 미적용(CR1 행).  86Box Trio64 는 16/18 dots/char 로 모델(vid_s3.c) |
| 확장 수평 오버플로 | CR5D · b0 / b1 / b2 / b3 / b4 / b5 / b6 / b7 | 10888-10916 · A-4 13686-13694 | b0 vga_regs.c 구현 · b1 vbe_render.c · 레거시 폭 vga_render_gfx.c · 테두리 vga_regs.c 구현 · b2 스캔아웃 블랭크 vga_regs.c · 3DA 창·테두리 988 구현 · b3(+64 DCLK) 스캔아웃 397 · 3DA 창·테두리 989-991 구현 · b4·b5(+32 DCLK) 저장만(관측 불가) · b6 해당 없음 · b7(CR5F 는 스펙에 없음) 해당 없음 → 행 상태: 구현 (t64scn cr5d_b2_shb8 · cr5d_b3_ext64 · cr5d_b2_3da · cr5d_b3_3da; cr5d_b1_width SILENT — 2304 px 가 우리 표면 1600 px 밖) | 타이밍 · 스캔아웃 | b7 "Bus-Grant Terminate Position (CR5F) Bit 8" — CR5F 쪽 설명이 데이터북에 없다 |
| 확장 수직 오버플로 | CR5E · b0 / b1 / b2 / b4 / b6 | 10927-10951 · A-4 13695-13703 | vga_regs.c (VT), 398 (VDE), 409/822 (SVB), 403/775 (VRS), 353 (LC) · 구현 | 타이밍 · 스캔아웃 | 쓰기 시 재계산 vga_regs.c |

### 4. 그래픽스 컨트롤러 (GR0-GR8)

| 기능 | 레지스터 | 스펙 근거 | 우리 구현 | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| GR 인덱스 | 3CE · b3-0 | 8641-8656 · A-1 13270-13272 | vga_regs.c (8비트 저장), 1759-1760 · 구현 | 되읽기 | S3 GR09-0F 원시 저장(2645-2649, 1835-1837) — 스펙 침묵(86Box 계보) |
| Set/Reset · Enable S/R | GR0 · b3-0, GR1 · b3-0 | 8692-8727 | vga_regs.c, vga_mem.c 부근 · 구현 | 부작용 (VRAM) · 되읽기 | |
| 색 비교 · Don't Care | GR2 · b3-0, GR7 · b3-0 | 8742-8758, 8969-8987 | vga_mem.c · 구현 | 부작용 (CPU 읽기) | |
| 회전 · 래스터 연산 | GR3 · b2-0, b4-3 | 8764-8803 | vga_mem.c · 구현 | 부작용 | |
| 읽기 평면 | GR4 · b1-0 | 8809-8826 | vga_mem.c · 구현 | 부작용 | |
| 쓰기 모드 0-3 · 읽기 모드 | GR5 · b1-0, b3 | 8840-8879 | vga_regs.c, vga_mem.c · 구현 | 부작용 | |
| 홀짝 주소 (CPU 읽기) | GR5 · b4 | 8901 | vga_regs.c, vga_mem.c §chain2 · 구현 | 부작용 | |
| 시프트 모드 (홀짝 / 256색) | GR5 · b5, b6 | 8909-8917 | shift_reg vga_regs.c, vga_render_gfx.c · 구현 | 스캔아웃 | ViRGE 의 «CR3A b4 → GR5 b6 강제» 는 Trio64 에서 꺼져 있다(vga_regs.c `!vga_s3_is_trio64`) — Trio64 스펙에도 그런 규칙 없음, 맞음 |
| 텍스트/그래픽스 | GR6 · b0 | 8935-8938 | vga_regs.c · 구현 | 스캔아웃 | |
| 홀짝 체인 (A0 치환) | GR6 · b1 | 8940-8945 | S3 레거시 경로(vga_mem.c)는 미사용 — GR5 b4 / SR4 b2 로만 결정 (저장 vga_regs.c) · 부분(저장만) | 부작용 | |
| 메모리 맵 | GR6 · b3-2 | 8957-8963 | vga_window_decodes vga_mem.c (CR31 b3 이면 64K@A0000 강제) · 구현 | 부작용 | CR31 b3 강제는 9711-9713 그대로 |
| 비트 마스크 | GR8 | 8991-9008 | vga_regs.c, vga_mem.c · 구현 | 부작용 | |

### 5. 속성 컨트롤러 (AR) · RAMDAC (3C6-3C9)

| 기능 | 레지스터 | 스펙 근거 | 우리 구현 | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| AR 인덱스 · 비디오 표시 활성 (ENB PLT) | 3C0 · b4-0, b5 | 9032-9057 · A-1 13324-13327 | vga_regs.c, 블랭크 vga_raster.c · 구현 | 스캔아웃 · 되읽기 | |
| AR 인덱스 읽기 | 3C0 R | 9026-9028 "does not toggle for I/O reads … Index register is read at 3C0H" | vga_regs.c — S3 는 AFF 와 무관하게 인덱스 (두 S3) · 구현 (t64rb ARX) | 되읽기 | DB019-B 와 같은 정의 |
| 팔레트 쓰기 보호 (ENB PLT=1) | 3C0 b5=1 일 때 AR0-F | 9052-9055 "cannot be accessed by the CPU … effective only in 8-bit PA mode (CR67_4 = 0)" | vga_regs.c — s3v_locks 가 두 S3 (ENB PLT=1 ∧ CR67 b4=0, 또는 CR33 b6) · 구현 (t64rb ar_pas_ar01) | 부작용 · 되읽기 | DB019-B 와 같은 정의 |
| 팔레트 AR0-ARF | 3C1/3C0 · b5-0 | 9085-9102 | vga_regs.c · 구현 | 스캔아웃 · 되읽기 | b7-6 예약(9102) 인데 8비트 저장·되읽기 — 스펙 침묵(R) |
| 그래픽스 모드 | AR10 · b0 | 9125-9127 | vga_regs.c · 구현 | 스캔아웃 | |
| 흑백 속성 | AR10 · b1 | 9129-9131 | 저장 vga_regs.c, 소비 = 텍스트 밑줄 render.c (속성 01h/09h, CR14 줄) · 구현 (vgastd ul_ar10b1_on · ul_attr09; ul_ar10b1_off SILENT) | 스캔아웃 (밑줄) | DB014-B 는 «monochrome display text attributes» 뿐 — 속성 규칙은 GD5446 TRM 의 VGA 표(§3 CR14 행) |
| 라인 그래픽스 (9번째 도트) | AR10 · b2 | 9133-9139 | vga_device.c · 구현 | 스캔아웃 | |
| 깜빡임 | AR10 · b3 | 9141-9154 | vga_device.c · 구현 | 스캔아웃 (시간축) | |
| 상단 팬 (분할 후 팬 0) | AR10 · b5 | 9158-9163 | vga_render_gfx.c · 구현 | 스캔아웃 | |
| 256색 모드 | AR10 · b6 | 9176-9180 | vga_render_gfx.c · 구현 | 스캔아웃 | §9.3 3907-3911: AR10 b6=1 · CR3A b4=0 의 4bpp 모드는 DCLK 반감(SR15 b4) — §10 행 |
| V5:4 ← AR14 | AR10 · b7, AR14 · b1-0, b3-2 | 9182-9185, 9310-9317 | render.c, vga_render_gfx.c · 구현 | 스캔아웃 | |
| 테두리 색 (8비트) | AR11 · b7-0 | 9189-9201 "8-bit register … only effective in 8-bit PA modes (CR67_4 = 0). See also CR33_5" | vga_regs.c (8비트, CR33 b6 잠금은 두 S3 2331), 테두리 border_pixel vga_device.c — CR33 b5 이면 검정(402) · 부분(«8-bit PA modes (CR67_4 = 0)» 조건 없음 — CR67 b4 = 1 에서도 AR11 이 테두리) (t64rb AR11 · cr33_pal_ar11; t64res cr33_b5) | 되읽기 · 스캔아웃 | |
| 색 평면 활성 | AR12 · b3-0 | 9218-9221 | vga_render_gfx.c · 구현 | 스캔아웃 | |
| 비디오 테스트 선택 | AR12 · b5-4 | 9233-9242 | vga_regs.c (`& 0x3F` 저장), 3DA 소비 1720-1750 (텍스트 · 16 색 평면 그래픽 · 모드 13h) · 부분(Enhanced 모드에선 3DA b5-4 가 MUX 를 따르지 않음 — 토글) (vgastd isr1_mux_gfx00 … isr1_mux_gfx11 · isr1_mux_256_00-11) | 되읽기 · 되읽기(3DA b5-4) | |
| 수평 픽셀 팬 | AR13 · b3-0 | 9248-9282 | vga_regs.c, vga_render_gfx.c · 구현 | 스캔아웃 | 9254-9255 "not available with Enhanced mode memory mappings (CR31_3 = 1)" — 우리 향상 8bpp 경로가 팬을 적용하면 스펙과 상충(ViRGE 카탈로그와 같은 의문) |
| DAC 마스크 | 3C6 | 9426-9441 · §8.1.1 3601-3606 | vga_regs.c, render.c, vbe_render.c · 구현 | 스캔아웃 · 되읽기 | |
| DAC 읽기 인덱스 · 3바이트 읽기 · 자동증가 | 3C7 W / 3C9 R | 9445-9483 | vga_regs.c · 구현 | 되읽기 | 쓰기 중 3C9 읽기 = 0x3F — 스펙은 «undefined»(9481-9483) |
| DAC 상태 (00 쓰기 / 11 읽기) | 3C7 R · b1-0 | 9487-9505 | vga_regs.c (dac_state 0x00/0x03) · 구현 | 되읽기 | |
| DAC 쓰기 인덱스 · 3바이트 쓰기 | 3C8 / 3C9 W | 9509-9543 · 9553-9571 | vga_regs.c · 구현 | 되읽기 · 스캔아웃 | |
| DAC 6비트 LUT | 3C9 · b5-0 | 9460-9462, 9521-9522 · §8 3527-3529 "three 256 6-bit word" | vga_regs.c (dac_shift=2 → `& 0x3F`) · 구현 | 되읽기 · 스캔아웃 | DISPI 8비트 DAC 는 Bochs 경로, Trio64 에 대응 스펙 없음 |
| RAMDAC 쓰기 잠금 | CR33 · b4 → 3C6-3C9 | 9805-9807 · 표 11-1 4818 · 표 12-1 5143 | vga_regs.c — s3v_locks 두 S3 · 구현 (t64rb cr33_dac_mask · cr33_dac_data) | 부작용 · 되읽기 | DB019-B 와 같은 정의 |
| GIP 읽기 (3C8 R, CR55 b2) | 3C8 R | 9546-9549 · §10.3 4125-4144 · 10674-10680 | 없음 · 해당 없음 | 관측 불가 | 외부 버퍼 입력 — 보드 의존 |

### 6. 칩 ID · 잠금 · 호환성 (CR2D-CR3A · CR40 · SR08)

| 기능 | 레지스터 | 스펙 근거 | 우리 구현 | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| 장치 ID 상 | CR2D (R) | 9601-9612 (기본 "SSH" = 88H 의 OCR) · 9606 "same value as the upper byte of the PCI Device ID" · 12703 (8811H) | vga_regs.c → 0x88 · 구현 | 되읽기 | A-2 13416 "B8H" 와 모순(요약) — PCI 8811 과 맞는 쪽(88) 채택 |
| 장치 ID 하 | CR2E (R) | 9615-9627 "10H (Trio32), 11H (Trio64)" · §11.3 4848-4857 | vga_regs.c → 0x11 · 구현 | 되읽기 | Trio32 차이: 10H |
| 리비전 | CR2F (R) | 9640-9649 "Power-On Default: See description" | vga_regs.c → 0x00 · 구현 | 되읽기 | 값은 스펙 침묵(설명이 없다) |
| 칩 ID/Rev (CR38 잠금 뒤) | CR30 (R) | 9652-9664 (기본 E1H, 상위 니블 EH) · §11.3 4838-4846 | vga_regs.c → CR38 패턴이면 0xE1, 아니면 0xFF · 구현 | 되읽기 | 잠긴 동안 0xFF 는 86Box 계보(vid_s3.c) — 잠긴 레지스터 읽기값은 스펙 침묵.  A-2 13422-13423 니블 뒤바뀜 모순 |
| 잠금 1 (01xx10xx → S3 VGA 레지스터) | CR38 | 10030-10039 · §11.2.1 4731-4741 "CR30-CR3F" · 9591-9595 | s3v_ext_crtc_write_ok vga_regs.c → 2851-2853 (두 S3, CR2D-3F 쓰기), CR30 읽기 1995-1997 · 구현 (t64rb cr38_00_cr3b · cr38_4c_cr3b · cr38_79_cr3b · cr38_00_cr3c) | 되읽기 · 부작용 | ★DB019-B 와 같은 키.  범위 모순: A-2 "CR30-CR3C"(13486) vs §11.2.1 "CR30-CR3F"(4734) vs §15 머리 "All of these registers"(9592-9595, CR2D-CR3C 를 덮음).  86Box Trio64 도 CR20-3F 쓰기를 잠근다(vid_s3.c) |
| 잠금 2 (101xxxxx → CR40-CRFF, A5 → CR36/37/68 쓰기) | CR39 | 10043-10050 · §11.2.1 4744-4753 "CR40-CRFF" · §16 10178-10180 · §17 10481-10483 | vga_regs.c · 144-146 (CR40-FF 키), 136 · 139-141 · 146 (A5 → CR37 · CR36 b7-2 · CR68) (두 S3) · 구현 (t64rb cr39_00_cr4e · cr39_80_cr4e · cr39_bf_cr4e · cr39_00_cr63 · cr39_a0_cr37 · cr39_a0_cr68 · cr68_a5) | 부작용 · 되읽기 | ★DB019-B 와 같은 키·같은 A5 규칙.  범위 모순: A-2 "CR40-CR4F, CR50-CR6D"(13489) vs 4745 "CR40-CRFF".  86Box Trio64 는 잠금(vid_s3.c) |
| 확장 SR 잠금 (xxxx0110 → SR9-SR18) | SR8 | 7244-7253 · §11.2.3 4806-4809 · §10.2 4104-4106 · A-1 13041-13042 | vga_regs.c — 잠긴 동안 SR9-SR18(Trio64) 쓰기 무시, SR0D 2402-2403 · 구현 (t64rb sr08_00_srb · sr08_07_srb · sr08_16_srb · sr08_00_sr18) | 부작용 · 되읽기 | 범위가 ViRGE(SR9-SR1C) 와 **다르다**(SR9-SR18).  4808-4809 "re-locks access to the SRD register" 는 SRD 만 잠그는 것처럼 읽힌다 — 7249 "all … SR9-SR18" 과 모순.  86Box Trio64 는 SRD 만(vid_s3.c) |
| 향상 레지스터 접근 (x2E8) | CR40 · b0 | 10198-10200 · §11.2.1 4757-4765 · A-5 13769-13770 | s3a_enabled s3_accel.c (포트 ≥ 0x8000 쓰기 1940-1951 · 읽기 1993-1995 · MMIO 창 2385 · 2397 만 게이트) · 구현 | 부작용 (엔진 응답) | 42E8/46E8/4AE8 은 게이트 밖(1926-1928 주석) — 스펙은 «Enhanced register (x2E8H) access» 전체(10200).  그 범위는 파트 B §1 에서 보류 |
| 전원 기본값 30H (RDY CTL · 예약=1) | CR40 · b4, b5, b7-6 | 10191 · 10204-10212 | Trio64 전원값 30H vga_regs.c · 구현 | 되읽기 (POST 전) | b4 는 VL-Bus 전용 → 동작은 해당 없음 |
| BIOS 플래그 | CR41 · CR52 | 10225-10235 · 10587-10599 | 원시 저장 (vga_regs.c 기본 경로) · 구현 | 되읽기 | 저장 자체가 스펙 의미 |
| BIOS 플래그 3/4 | CR6B · CR6C | 11211-11235 "R/W … reserved for use by the S3 BIOS" | vga_regs.c 원시 R/W, CR6C 전원값 00H 1290 · 구현 (t64rb CR6B · CR6C) | 되읽기 | 86Box 는 CR59/5A 를 비춘다(«Phoenix S3 BIOS» 추측) |
| 옛 CPU 베이스 (뱅크) b17-14 | CR35 · b3-0 | 9885-9894 | s3_bank_recompute vga_regs.c ← CR35 쓰기 3071 (CR6A 가 0 일 때만 CR35 b3-0 이 뱅크), 되읽기 = 쓴 값 그대로 (2110-2114) · 구현 (t64res cr35_base) (§7 뱅킹 참조) | 부작용 · 되읽기 | 86Box 는 뱅크 래치를 되읽힌다(vid_s3.c) |
| 수직/수평 타이밍 잠금 | CR35 · b4, b5 | 9896-9927 · 표 11-1 4820-4821 · 표 12-1 5093-5138 | s3v_std_crtc_lockmask vga_regs.c → 3055-3058 (두 S3) · 구현 (t64rb cr35h_cr00 … cr35h_cr17 · cr35v_cr06 … cr35v_cr16) | 부작용 (쓰기 무시) · 되읽기 | ★목록이 DB019-B 와 같다 — s3v_std_crtc_lockmask(98-119) 그대로 확장 가능 |
| VDE 쓰기 보호 해제 (CR7 b1/b6) | CR33 · b1 | 9793-9795 · 표 11-1 4817 · 5129-5130 | vga_regs.c (CR7 b1/b6 을 푼다, 두 S3) · 구현 (t64rb cr33_vde_cr7) | 부작용 | ★게이트 확장 대상 |
| VCLK = 내부 DCLK | CR33 · b3 | 9799-9803 · §9.3 3902-3911 | 저장만 · 해당 없음 | 관측 불가 | 피처 커넥터 클럭 / 4bpp 반클럭 조건 |
| BLANK = 전 비활성 구간 (테두리 없음) | CR33 · b5 | 9809-9811 · AR11 9201 | vga_blank_active vga_regs.c (표시 구간 안의 CR2/CR3 블랭크가 사라진다) + border_pixel vga_device.c (테두리 = 검정), 두 S3 · 구현 (t64res cr33_b5) | 스캔아웃 (테두리) | 86Box Trio64 는 dots/char 만 바꾼다(vid_s3.c) — 테두리 효과가 없다 |
| 팔레트/테두리 잠금 | CR33 · b6 | 9821-9823 · 표 11-1 4819 · 표 12-1 5141 | vga_regs.c (AR0-F), 2208 (AR11) · 구현 (t64rb cr33_pal_ar01 · cr33_pal_ar11) | 부작용 · 되읽기 | ★게이트 확장 대상 |
| CR33 예약 비트 | CR33 · b0, b2, b7 | 9791, 9797, 9825 | vga_regs.c — Trio64 는 원시 값 (ViRGE 만 b2 OR) · 구현 | 되읽기 | 예약 비트 읽기값 = 스펙 침묵 |
| 인터럽트 발생 허용 | CR32 · b4 | 9761-9763 · §10.7 4630-4632 | s3v_irq_update vbe.c (Trio64 갈래, CR32 b4 가 주 게이트) · 구현 (t64irq e_cr32_off · v_latch_only_irq) | 부작용 (IRQ) | §11 인터럽트 행 |
| VGA 256K 랩 | CR32 · b6 | 9767-9776 | cirrus_display_mask cirrus_gd54xx.c (스캔아웃 측) · 부분(CPU 접근 랩 쪽 없음 — 스캔아웃만) | 스캔아웃 · 부작용 | 본문은 «Memory accesses extending past a 256K boundary» — CPU 접근이 주어다 |
| PCI DAC 스누프 방식 / 마스터 어보트 / 재시도 | CR34 · b0, b1, b2 | 9839-9854 · §8.3 3713-3715 | 저장만 · 해당 없음 | 관측 불가 | |
| FIFO 페치 레지스터 사용 | CR34 · b4 | 9858-9860 | 저장만 · 해당 없음 | 관측 불가 | |
| 시스템 버스 (R) | CR36 · b1-0 | 9946 "Bits 1-0 are read only" · 9955-9959 · 표 5-2 2179-2183 | vga_regs.c — b1-0 쓰기 무시, b7-2 는 CR39=A5 뒤에만; init 10b=PCI 1276 · 구현 (t64rb CR36) | 되읽기 | ViRGE 와 같은 규칙 (DB019-B / DB014-B 9946) |
| 메모리 페이지 모드 · VL BIOS | CR36 · b3-2, b4 | 9960-9967 · 2184-2191 (10 = EDO, 11 = FPM) | init 11 = 고속 페이지, b4=1 (vga_regs.c) · 해당 없음 | 관측 불가 | ViRGE 와 부호가 다르다(DB019-B 00 = 1-cycle EDO).  4MB 는 FPM 필수(2852-2853) — init 과 일관.  A5 뒤에만 쓰기(vga_regs.c) |
| 메모리 크기 | CR36 · b7-5 | 9968-9976 · 2192-2200 (000 = 4MB Trio64 only) | init 000 (4MB) (vga_regs.c) · 구현 | 되읽기 | A5 뒤에만 쓰기(vga_regs.c).  Trio32 차이: 000 예약, 111 = 0.5MB |
| CR37 스트랩 (EV · 테스트 · ROM · CS · 스누프 · 모니터) | CR37 · b0-b4, b7-5 | 9988-10018 · 표 5-2 2201-2234 | init 0xE5 (vga_regs.c) · 부분(b1=0 은 스펙상 «Test mode enabled (all outputs tri-stated)»(10004), b3=0 은 «외부 DCLK/MCLK 테스트 모드»(10010-10011)) | 되읽기 | 실 VBIOS 덤프도 CR37=E5 (docs/ref/vbios/s3trio64-vbios-regdump.log:2) — 86Box 계보 값이 스펙 의미와 맞지 않음.  §8.3 3726 "If bit 7 of CR37 is set to 1 … claims all RAMDAC cycles" vs b7-5 모니터 정보(10016-10018) 모순 |
| 대체 리프레시 수 | CR3A · b1-0, b2 | 10075-10086 | 저장만 · 해당 없음 | 관측 불가 | 모순: 표 12-1 "CR3A_2-0"(5129) vs CR11 "bits 1-0 of CR3A"(8332) |
| VGA 텍스트+향상 동시 (Top of memory) | CR3A · b3 | 10088-10092 | 없음 (확장 CR 원시 저장만) · 보류(책이 «top 32- or 64-KByte area» 의 대상 영역과 «address bit 13» 이 무엇의 비트인지 정하지 않는다) (t64res cr3a_b3_away · cr3a_b3_top SILENT) | 부작용 · 스캔아웃 | |
| 8/16/24·32bpp 향상 모드 (속성 시프터) | CR3A · b4 | 10094-10097 · 표 11-3 4965-4966 | s3_decode_mode vbe_render.c, vga_render_gfx.c; b4=0 + CR31 b3 → 향상 4bpp vga_render_gfx.c (Trio64 만) · 구현 | 스캔아웃 | Trio64 의 향상 8bpp 게이트엔 GR05 항이 없다(vbe_render.c) — 86Box 계보이자 Trio64 스펙에도 GR05 조건 없음 |
| 고속 텍스트 글꼴 쓰기 · PCI 읽기 버스트 금지 | CR3A · b5, b7 | 10099-10112 | 저장만 · 해당 없음 | 관측 불가 | |
| 고속 텍스트 페치 · 16비트 VGA 버스 | CR31 · b6, b2 | 9725-9730, 9700-9705 | 저장만 · 해당 없음 | 관측 불가 | |

### 7. 뱅킹 · 선형 창 · MMIO 창 선택 (CR31 · CR35 · CR51 · CR53 · CR58-5A · CR6A · SR9 · 4AE8 b4/b5)

| 기능 | 레지스터 | 스펙 근거 | 우리 구현 | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| 베이스 오프셋(뱅크) 허용 | CR31 · b0 | 9677-9683 · 11194 "Bit 0 of CR31 must be set to 1 to enable this field" | s3_effective_bank vbe.c — 모드 조건 없이 b0 = 0 이면 뱅크 0 (335-336), CR31 쓰기마다 창 재계산 vga_regs.c · 구현 | 부작용 (A0000 창 내용) | 86Box 는 향상 모드에서 뱅크를 유지한다(vid_s3.c 의 비향상 갈래만 지움) — 스펙 본문(9677-9683)은 모드 조건이 없다 |
| 2 페이지 화면 (2K 맵) | CR31 · b1 | 9685-9688 · 표 11-3 4961-4962 · CR50 10533 | s3a_recalc_width s3_accel.c (엔진 폭 2048) · 구현 | 부작용 (엔진 좌표) | 판정은 파트 B 엔진 스위트 |
| 향상 모드 메모리 매핑 | CR31 · b3 | 9707-9713 · 표 11-3 4963-4964 · §13.1 5193-5195 | vga_mem.c (64K@A0000 고정), vga_regs.c, cirrus_display_mask cirrus_gd54xx.c · 부분(CR14 b6/CR17 b3 무시 → doubleword 강제는 레거시 line_offset 에 미반영) | 부작용 · 스캔아웃 | |
| 옛 표시 시작 b17-16 / b19-18 | CR31 · b5-4, CR51 · b1-0 | 9715-9723, 10554-10558 | s3_bank_recompute vga_regs.c (CR69 b3-0 = 0 일 때만 이 둘이 표시 시작 b19-16), 되읽기 = 쓴 값 그대로 · 구현 | 스캔아웃 · 되읽기 | «CR69≠0 이면 무시» 를 그대로 (§3 표시 시작 행) |
| 옛 CPU 베이스 b19-18 | CR51 · b3-2 | 10560-10565 | s3_bank_recompute vga_regs.c (CR6A 가 0 일 때만 뱅크 b5-4), CR51 쓰기 3072 · 구현 (t64res cr6a_over_cr51) | 부작용 · 되읽기 | |
| 새 CPU 베이스 b19-14 (64K 페이지) | CR6A · b5-0 | 11181-11200 · 9890-9894 | s3_bank_recompute vga_regs.c — CR6A b5-0 이 0 이 아니면 그것이 뱅크, 0 이면 CR35 b3-0 · CR51 b3-2 (CR6A 쓰기 3089-3093), s3_update_bank vbe.c 이후, 되읽기 = 쓴 값 그대로 · 구현 (t64res cr35_base · cr6a_over_cr35 · cr6a_zero_cr35 · cr6a_over_cr51; t64lfb law64_page0_rd …) | 부작용 (A0000 창) · 되읽기 | Trio32 차이: b5 는 늘 0(11197-11198) |
| 선형 창 크기 | CR58 · b1-0 | 10785-10789 (11 = 4MB, Trio64 only) | s3_linear_size vbe.c → vbe_lfb_reeval: 64K 이면 BAR0 에 64K 한 페이지(194-199), Trio64 1M/2M 이면 슬롯 길이 = 창 크기(201-206), 4M 은 VRAM 전체 · 구현 (t64res law1m_in · law1m_out · law2m_in · law2m_out; law1m_rd SILENT; t64lfb law64_*) | 부작용 (창 밖 주소 별칭) | 창 위 읽기 값은 스펙 침묵 |
| 선형 주소 허용 (CR58 b4 OR 4AE8 b4) | CR58 · b4, 4AE8 · b4 | 10800-10806 · 11405-11409 "ORed with bit 4 of CR58 and is equivalent" · §13.1 5201-5204 | s3_linear_on vbe.c (CR58 b4 OR 4AE8 b4) → LFB 매핑 게이트 vbe_lfb_reeval 155-157 · A0000 창 s3_banked_window_dark 541-564 · 구현 (t64lfb lfb_cr58_on_rd · lfb_cr58_on_wr · lfb_4ae8_on_rd · lfb_4ae8_on_wr · lfb_off_dead · lfb_off_rd · law_a000_dark_4m; t64scn la_cr58_a0000 · la_4ae8_a0000) | 부작용 (A0000 접근 거절 · LFB 접근) | ViRGE 와 같은 규칙(+4AE8 b4 를 MM850C b4 대신).  10804-10806 의 «CR31 b0 ∧ 64K ∧ A000» 예외는 셋을 다 요구(vbe.c) |
| 주소 래치 지연 · RAS 프리차지 | CR58 · b3, b7 | 10793-10798, 10819-10823 | 저장만 · 해당 없음 | 관측 불가 | VL-Bus / DRAM |
| 선형 창 위치 (= BAR0 b31-23) | CR59-5A | 10827-10858 · §19 12802-12805 · 12823-12825 | BAR0→CR59/5A vga_device.c (디코드 무관) · vbe.c; CR59/5A→BAR0 vga_device.c; Trio64 전원값 CR59-5A 0000H vga_regs.c · 구현 (t64rb LAWREL · PCI10) | 되읽기 (PCI 10h ↔ CR59/5A) · 부작용 | 공유 비트는 ViRGE(31-26) 와 **다르다**(31-23, 8MB) — Trio64 는 CR5A b7 하나만 BAR 비트 |
| 64K 창 + CR6A 페이지 (옛 선형) | CR58 b1-0=00 + CR31 b0 + CR6A | 10856-10858 · 11194-11197 · §13.1 5206-5210 | vbe_lfb_reeval vbe.c (BAR0 에 64K, CR31 b0 이면 CR6A b5-0 페이지) + s3_banked_window_dark vbe.c (A000 차단) · 구현 (t64lfb law64_page0_rd · law64_page3_rd · law64_page5_wr · law64_wr_not_page0 · law64_beyond · law64_a000_dark) | 부작용 | 실모드 프로그램이 쓰는 방식(5207-5208) |
| MMIO 허용 (CR53 b4 OR 4AE8 b5) | CR53 · b4, 4AE8 · b5 | 10619-10623 · 11420-11424 · §13.3.1 5367-5374 · 5385-5387 | s3_mmio_owns_a0000 vbe.c (둘 다), s3_update_mapping 562-600 (A0000 64K 를 등록) · 구현 | 부작용 (MMIO 응답) | 레지스터 파일 자체(A8000-AFFFF 배치 · A0000-A7FFF 이미지 포트)는 파트 B |
| **새 MMIO 창 없음** | CR53 · b3 (예약) | 10617 "Bits 3-1 Reserved" · A-4 13636 | s3_update_mapping vbe.c — 새 MMIO 는 ViRGE 만; init CR53 = 00h (vga_regs.c) · 구현 (t64scn cr53_b3_rsvd; cr53_b3_newmmio SILENT — V86 픽스처에서 BAR0+16MB 불가) | 부작용 (BAR0+16MB 응답) · 되읽기 (CR53 전원값 00H, 10606) | 단 엔진 MMIO 해석기는 CR53 b3 을 여전히 읽는다(s3_accel.c · 1539 · 1645 — 파트 B G4).  init 0x08 은 ViRGE 값으로 남는다(1286) |
| MMIO 창 B8000 이동 없음 | CR53 · b5 (예약) | 10625 | s3_mmio_owns_a0000 vbe.c · s3_banked_window_dark 548-550 — b5 의 B8000 재배치는 ViRGE 만 (`!vga_s3_is_trio64`) · 구현 | 부작용 | ★ViRGE 와 **다른** 정의 — 지금 게이트가 맞다 |
| 쓰기-비트 단위 허용 | CR53 · b0 | 10613-10615 | 없음 (확장 CR 원시 저장만) · 부분(저장만) | 부작용 | DRAM 쓰기마스크 기능 — 엔진 WRT_MASK 경로와의 관계는 스펙 침묵 |
| 니블 스왑 (선형) | CR53 · b6 | 10627-10629 | vbe_lfb_reeval vbe.c — CR53 b6 = 1 동안 선형 창을 트랩해 바이트마다 니블을 바꿔 읽고 쓴다(s3_nbl_read/write 112-126; CR53 쓰기마다 재평가 vga_regs.c) · 구현 (t64res nbl_wr · nbl_rd) | 부작용 (LFB 바이트 내용) | 켜진 동안 직접 슬롯이 없다(트랩 비용) |
| MMIO 전용 (PIO 금지) | SR9 · b7 | 7257-7270 · §13.3.1 5389 | vga_regs.c 저장(`& 0x80`) → MMIO 켜짐(CR53 b4 / 4AE8 b5)이면 0x8000+ 포트 쓰기 무시 s3a_write8 s3_accel.c · 포트 읽기도 FFh s3a_port_read8 2028-2033 · 구현 (t64scn sr9_mmio_only · t64res sr9_port_rd) | 부작용 (Enhanced 포트 PIO 무시) | 86Box 는 이 쓰기에서 I/O 핸들러를 다시 건다(vid_s3.c s3_io_set) |

### 8. 하드웨어 커서 (CR45-CR4F · CR55 b4 · §13.3.3.18)

| 기능 | 레지스터 | 스펙 근거 | 우리 구현 | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| HW 커서 활성 (향상 모드에서만) | CR45 · b0 | 10301-10303 · §11.4.3 5054-5057 · §13.3.3.18 6731-6738 | vga_regs.c, 그리기 vbe_render.c (향상 디코드 경로에서만 호출 809-826 · 905-919) · 구현 | 스캔아웃 | «Enhanced mode» 를 4AE8 b0 로 쓴 곳(6734)과 b1 로 쓴 곳(5055) 이 갈린다 — 4AE8 b1 은 예약(11395).  우리는 CR3A b4 디코드로 판정 |
| 오른쪽 저장 공간 (1280 모드) | CR45 · b4 | 10307-10313 | hwc_byte vbe_render.c — Trio64 CR45 b4 이면 커서 패턴 바이트를 줄마다 끝 512 B / 2 KB (8 bpp) · 256 B / 1 KB (4 bpp) 에서 가져온다 · 구현 (t64res hwc_1280; t64scn hwc_1280 SILENT) | 스캔아웃 | 1 KB 패턴이 그 512 바이트들에 «어떻게» 놓이는지는 책이 말하지 않는다 — 우리는 그 영역들을 차례로 채운다, t64res 는 배치 무관 판정 |
| 색 스택 포인터 리셋 (CR45 읽기) | CR45 R 부작용 | 10374-10376 · 6726-6728 | vga_regs.c · 구현 | 되읽기→부작용 | |
| 커서 X / Y (11비트) | CR46-47 · b10-0, CR48-49 · b10-0 | 10319-10358 · 6741-6779 | vga_regs.c — CR48 쓰기에서 X/Y 등록 (두 S3), 프레임당 래치 vbe_render.c · 911 · 구현 (t64scn hwc_reg_cr48 · hwc_reg_hold) | 스캔아웃 | DB019-B 와 같은 문장.  6746-6747 "right edge or top edge" — "bottom" 의 오타 |
| 전경/배경 색 스택 (3×8비트, 공용 포인터) | CR4A · CR4B | 10362-10394 · 6725-6729 | vga_regs.c (포인터 & 3) · 구현 | 스캔아웃 | 4번째 쓰기 동작은 스펙 침묵 |
| 깊이별 커서 색 해석 | CR4A/4B 값 → 8/15/16/24/32bpp | 10376-10377 "three writes provide 24 bits of true color" | vbe_render.c (8bpp=팔레트, 15/16=하위 워드, 24/32=24비트) · 구현 | 스캔아웃 | 깊이별 해석은 스펙 침묵, 86Box 계보 |
| 저장 시작 주소 (1KB 단위) | CR4C-4D | 10404-10416 "Bits 11-0" · 6785-6797 | vga_regs.c (`& 0xFFF` ×1024 + yoff×16) · 구현 | 스캔아웃 | 모순: A-3 "12-0"(13589) vs 본문 11-0 · 6789 "CR4C_11-8" |
| 패턴 표시 시작 X/Y 오프셋 | CR4E · b5-0, CR4F · b5-0 | 10420-10452 · 6750-6755 | vga_regs.c, vbe_render.c · 구현 | 스캔아웃 | |
| MS-Windows 진리표 (AND/XOR) | 커서 패턴, CR55 b4=0 | 6712-6723 | vbe_render.c · 구현 | 스캔아웃 | 워드 안 비트 순서는 스펙 침묵 — 6783-6784 은 "word interleaved" 만 말함 |
| X11 커서 모드 | CR55 · b4 | 10684-10690 · 6712-6723 | vbe_render.c (카드 게이트 없음 → Trio64 에도 적용) · 구현 | 스캔아웃 | ViRGE 와 같은 진리표가 Trio64 에도 걸린다.  86Box Trio64 도 같다(vid_s3.c) |
| 커서 = 패딩 투명 | 패턴 해석 결과 | 6801-6803 | (진리표 구현으로 따라옴) · 구현 | 스캔아웃 | |
| 24비트 패킹 모드에서 커서 불가 | 모드 12 | 3658-3659 "The internal hardware cursor cannot be used in this mode" | 해당 없음 (Trio32 전용 모드) · 해당 없음 | — | Trio32 차이 |

### 9. 색 모드 · RAMDAC 경로 (CR67 · CR50 · SR18 · SRB · CR55)

| 기능 | 레지스터 | 스펙 근거 | 우리 구현 | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| RAMDAC 색 모드 0 (8bpp LUT) | CR67 · b7-4 = 0000 | 11089-11090 · 표 8-1 3585 · §8.1.1 3599-3609 | vbe_render.c default=8 · 구현 | 스캔아웃 | |
| 모드 8 (8bpp, 2 픽셀/VCLK, 클럭 2배) | CR67 · b7-4 = 0001 + SR18 b7 + (SR15 b4 또는 b6) | 11091 · 표 8-1 3586 · §8.1.2 3611-3618, 3594-3602 · 7663-7664 · 7784-7789 | 8bpp 로 처리 (vbe_render.c), 클럭: s3v_dclk_div 의 모드 8 예외 vga_regs.c (Trio64 PLL·크리스털 경로 모두 689-691), SR15·SR18 쓰기 시 재계산 2372-2373 · 구현 | 스캔아웃 · 타이밍 | 1280x1024x8 (135 MHz, 3602) 에 필요.  SR15 b6 대체 조건은 b4=0 이라 반분이 없어 결과가 같다 |
| 모드 9/10 (15/16bpp) | CR67 · b7-4 = 0011 / 0101 | 11092-11093 · 표 8-1 3587-3588 (MAX DCLK = 픽셀률 80 MHz) · §8.1.3 3613-3618 "one pixel … each VCLK" | vbe_render.c (2,3→15 · 4,5→16), 폭 절반 vbe_render.c, 클럭 ×2 vga_regs.c · 부분(0010/0100 은 스펙 «reserved»(11097) 인데 수용; 폭 절반·클럭 ×2 는 표 8-1 의 «1 pixel/VCLK» 와 정면으로 맞지는 않음) | 스캔아웃 · 타이밍 | 폭 절반·×2 는 86Box 계보(vid_s3.c) — 스펙으로 판정 불가, 실기 대조로 넘김 |
| 모드 12 (640x480x24 패킹) | CR67 · b7-4 = 0111 (+SRB) | 11094 "(Trio32 only)" · 표 8-1 3589 · §8.1.4 3657-3662 | vbe_render.c (7→24bpp 패킹) · 부분(Trio64 에서 예약 값인데 24bpp 로 그린다) | 스캔아웃 | Trio32 차이.  86Box 계보.  모드 선택 문장 자체가 모순(요약) |
| 모드 13 (24비트 트루컬러) | CR67 · b7-4 = 1101 | 11095 · 표 8-1 3590 · §8.1.5 3663-3687 · CR50 10516 "4 bytes … 32 bits/pixel" · 4982-4983 | vbe_render.c (13→32bpp XRGB) · 구현 | 스캔아웃 | ViRGE(DB019-B) 와 달리 스트림 프로세서 조건이 없다 |
| 스트림 프로세서 모드 없음 | CR67 · b3-1 (예약) | 11076 "Bits 3-1 Reserved" · A-4 13735 | s3_streams_mode vga_device.c — `!g_vga_s3_trio64` 게이트 한 곳, 소비자 vbe_render.c · 634 · 809 · 951, cirrus_gd54xx.c · 구현 (t64scn cr67_b32_01 · cr67_b32_10 · cr67_b32_11) | 스캔아웃 | ★ViRGE 와 **다른** 정의 — `!vga_s3_is_trio64()` 게이트(s3_streams_mode) |
| VCLK 위상 | CR67 · b0 | 11072-11074 · §9.3 3887-3889 | 저장만 · 해당 없음 | 관측 불가 | |
| 엔진 픽셀 길이 | CR50 · b5-4 | 10511-10519 · 표 11-3 4978-4983 | s3a_bpp s3_accel.c (`>> 4 & 3`, 10 → 24bpp) · 부분(10 = Reserved(10515) 인데 24bpp 로 씀) | 부작용 (엔진 출력 폭) | 판정은 파트 B.  4bpp/8bpp 구분 모순(요약) |
| 엔진 화면 폭 | CR50 · b7-6, b0 | 10500, 10531-10540 · 표 11-3 4969-4977 | s3a_recalc_width s3_accel.c (000/001/010/011/100/110 + 4AE8 b2) · 구현 | 부작용 (엔진 좌표) | 101/111 예약 → «변경 없음» 은 86Box 계보 |
| BREQ/BGNT 공유 프레임버퍼 | CR50 · b2 | 10504-10507 · §7.5 | 저장만 · 해당 없음 | 관측 불가 | |
| 피처 커넥터 입력 색 모드 · 24BPP · VCLKI | SRB · b7-4, b3, b1, b0 | 7324-7374 · A-1 13051-13055 | vga_regs.c 저장만 · 해당 없음 | 되읽기만 | b3 은 Trio32 전용(7346-7351).  A-1 은 b3-2 를 예약으로 적는다(13054) |
| RAMDAC 테스트 카운터 · 색 데이터 버스 | SR18 · b0-4 | 7736-7764 "S3 test purposes only" | 저장만 (vga_regs.c) · 해당 없음 | 관측 불가 | DB019-B 와 달리 CR6E 시그니처가 없다 — 되읽기 경로도 없음 |
| RAMDAC 파워다운 · 1사이클 LUT 쓰기 | SR18 · b5, b6 | 7774-7782 | 저장만 · 해당 없음 | 관측 불가 | |
| 클럭 2배 모드 허용 | SR18 · b7 | 7784-7789 | s3v_dclk_div vga_regs.c (모드 8 예외 조건), SR18 쓰기 시 재계산 2372-2373 (두 S3) · 구현 | 스캔아웃 · 타이밍 | 7788 "CR67 or SRC" — SRB 의 오타 |
| GIP 읽기 · VCLK 트라이스테이트 | CR55 · b2 / b7 | 10674-10680 · 10703-10705 | 해당 없음 / 해당 없음 | — | 이름: A-4 "Extended DAC Control"(13644) vs 본문 "Extended RAMDAC Control"(10662) |

### 10. 클럭 PLL (SR10-SR15 · §9)

| 기능 | 레지스터 | 스펙 근거 | 우리 구현 | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| DCLK PLL 값 (N · R · M) | SR12 · b4-0 N, b6-5 R; SR13 · b6-0 M | 7483-7530 · §9.1 3760-3790 (f = (M+2)/((N+2)·2^R) · fREF) · 표 9-1 3782-3790 | vga_dot_clock vga_regs.c (fREF=14.318184, 적재된 값 s3v_dclk12/13), Trio64 R = SR12[6:5] 2비트(721), M = SR13 b6-0 (719) · 구현 (t64res pll_m_ratio · pll_m_b7) | 타이밍 (3DA 주기) | 86Box 는 Trio64 M 을 8비트로 읽는다(s3_trio64_getclock) — 실 ROM 의 SR13 값은 모두 < 80h.  fREF 값은 스펙 침묵(크리스털).  §9.1 VCO 제약 135-270 MHz(3783) 는 프로그래밍 규칙 |
| DCLK 적재 시점 (SR15 b1 + 3C2=11, 또는 SR15 b5 토글) | SR15 · b1, b5 · 3C2 b3-2 | 7630-7638 · 7666-7673 · §9.2 3810-3850 · 7492-7493 · 7519-7520 | s3v_dclk_load vga_regs.c ← SR15 b5 / SR15 b1 ∧ 3C2=11 (2369-2371), 3C2=11 쓰기 2250-2252 (두 S3) · 구현 (t64rb sr15_b1_load · sr15_b5_load · sr15_noload) | 타이밍 | DB019-B 와 같은 규칙 |
| 3C2 = 00/01 프리셋 적재 | 3C2 b3-2 → SR12/SR13 | 6880-6881 (SR15 b1 조건) · 7488-7491 · 7515-7518 (무조건) | vga_regs.c — SR15 b1=1 일 때 00 → 61/28, 01 → 64/5D (두 S3) · 구현 (t64rb misc_00_preset · misc_01_preset · misc_00_b1off · misc_clk_00_01) | 되읽기 (SR12/13) | 조건부 읽기(6880-6881)를 택했다 — 무조건(7489-7490)과 모순.  프리셋 값은 스펙 침묵이지만 Trio64 실 VBIOS 도 25.175 MHz 에 61/28 (docs/ref/vbios/s3trio64-vbios-regdump.log:31).  28.322 MHz 짝 64/5D 는 실 덤프로 미확인 |
| 전원 투입 기본값 (DCLK 25.175 / MCLK 45 MHz) | SR10-SR13 | 7436-7438 · 7460-7462 · 7488-7489 · 7515-7516 · §9.2 3843-3845 | SR12/SR13 = 61/28 적재 상태로 전원 투입 (vga_regs.c, 두 S3); SR10/SR11 없음 → 0 · 부분(MCLK 45 MHz 전원값 없음 — 되읽기만, 동작은 관측 불가) | 되읽기 · 타이밍 | 25.125(3844) vs 25.175(6875, 7489) 모순 |
| MCLK PLL 값 | SR10 · SR11 | 7431-7472 | 저장만 (vga_regs.c) — 클럭 시험 계수기가 SR14 b3 = 1 일 때 이 값으로 센다(s3_pll_hz 673-683) · 부분(저장만: MCLK 효과 없음) | 관측 불가 | |
| MCLK 적재 (SR15 b0 / b5) | SR15 · b0 | 7621-7628 · 3865-3877 | 없음 · 해당 없음 | 관측 불가 | MCLK 는 게스트에 보이는 효과가 없다 |
| DCLK ÷2 | SR15 · b4 | 7659-7664 · §9.3 3891-3896 · 3907-3911 | s3v_dclk_div vga_regs.c — PLL·크리스털 경로 모두(689 · 691), SR15 쓰기 시 재계산 2372-2373 (두 S3) · 구현 (t64rb sr15_dclk2) | 타이밍 · 스캔아웃 | 4bpp 반클럭 조건(AR10 b6 · CR3A b4 · CR33 b3 = 0, 3907-3911)은 프로그래밍 규칙 — CR33 b3 은 피처 커넥터 쪽(해당 없음).  모드 8 예외는 §9 행 |
| DCLK 반전 · 2 MCLK 쓰기 · MCLK 출력 · VCLK 방향 | SR15 · b6, b7, b2, b3 | 7640-7688 | 저장만 · 해당 없음 | 관측 불가 | b6 은 모드 8 의 대체 조건이기도 하다(7675-7680) |
| 클럭 합성기 테스트 카운터 | SR14 · b2-4, SR16 · SR17 | 7542-7607 · 7692-7721 "reserved for S3 testing" | SR14 쓰기 시 계수기 시작/정지/지움 vga_regs.c · 2493, SR16/SR17 읽기 = 계수기 상/하 바이트 1870-1871 (ViRGE 의 §clk-test, 카드 게이트 없음) · 해당 없음 | 관측 불가 | DB019-B 와 달리 SR16/17 의 카운터 의미를 정의하지 않는다(전부 R) — Trio64 에서 계수기 값을 돌려주는 것은 «reserved for S3 testing» 과 어긋나지 않는다.  SR17 쓰기 가능 여부 모순(요약) |
| PLL 파워다운 · 외부 클럭 · 핀 146 | SR14 · b0, b1, b5-7 | 7552-7607 | 저장만 · 해당 없음 | 관측 불가 | |
| 2 MCLK 쓰기 · 핀 50 · PD 트라이스테이트 · P 값 | SRA · b7, b6, b5, b4-0 | 7274-7320 · A-1 13046-13050 | vga_regs.c — Trio64 는 8비트 전체 저장 · 구현 (t64rb SR0A) | 되읽기 | 동작(2 MCLK · 핀 50 · PD 구동 · P 값)은 관측 불가 — 되읽기만 판정.  b6 는 Trio64 전용(7306).  A-1 13049 "RAS1 if CR36_2 is 1 (EDO memory)" vs 본문 7307-7309 "fast page" 모순 |
| 피처 커넥터 허용 | SRD · b0 | 7392-7403 · §10.5 4318-4325 | SR08 게이트 아래 저장 (vga_regs.c) · 해당 없음 (되읽기만 의미) | 되읽기 | |
| DPMS HSYNC/VSYNC 제어 | SRD · b5-4, b7-6 | 7407-7427 · §10.2 4096-4110 | 저장만 (SR08 게이트 아래 vga_regs.c; 화면 끔 미모델, 주석 2534-2537) · 부분(저장만) | 스캔아웃 (DPMS 대기 = 무신호) | 86Box 는 `seqregs[0x0d] & 0x50` · CR56 & 0x06 으로 dpms 를 세운다 |

### 11. 확장 시스템 제어 · 피처 커넥터 · 젠록 · 인터럽트 (CR32 b4 · CR54-57 · CR5C · CR60 · CR63 · CR65-66 · CR68)

| 기능 | 레지스터 | 스펙 근거 | 우리 구현 | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| VGA 모드 수직 귀선 인터럽트 | CR32 b4 + CR11 b4/b5 → 3C2 b7 · INTA | §10.7 4594-4644 · 9761-9763 · 8300-8314 · 6947-6951 | s3v_irq_update vbe.c (Trio64 갈래 1277-1283: CR32 b4 ∧ (4AE8 b0=0 → CR11 래치 / 1 → 42E8)), 래치 1298-1309 · 1356-1378 · 구현 (t64irq v_pin_on · v_level · v_clr · v_b4_held · v_b5_disables · v_42e8_none) | 부작용 (IRQ) · 되읽기 (3C2 b7) | DB019-B 와 같은 VGA 쪽 규칙.  향상 모드 인터럽트(42E8 b0-3 / b8-11, 4646-4659) 는 파트 B §2 |
| 디스플레이 FIFO M / N 파라미터 | CR54 · b7-3, CR60 | 10643-10658 · 10955-10968 · 표 11-4 5022-5035 | 저장만 · 해당 없음 | 관측 불가 | Trio32 차이: N 의 단위 4/8 바이트(10965-10966) |
| 젠록 원격 모드 · 동기 트라이스테이트 · 리셋 선택 | CR56 · b0-4 | 10709-10745 · §10.6 4546-4598 | 저장만 · 해당 없음 | 관측 불가 | 외부 VSYNC 입력이 없다.  86Box 는 CR56 b1/b2 를 DPMS 로 쓴다 |
| VSYNC 리셋 조정 · HSYNC 리셋 조정 · 문자 클럭 지연 | CR57, CR63 | 10759-10771 · 10981-10998 | 저장만 · 해당 없음 | 관측 불가 | |
| 범용 출력 포트 | CR5C | 10872-10884 · §10.4 4110-4138 · 표 11-4 5025-5027 | vga_regs.c — 원시 R/W · 구현 (t64rb CR5C) | 되읽기 | 86Box 는 하위 니블에 클럭 셀렉트를 싣는다(vid_s3.c).  실 ROM 이 86Box 와 다른 바이트를 쓰게 되지만 스펙상 결함 아님.  출력 핀 자체는 관측 불가 |
| 3C3 셋업 주소 | CR65 · b2 | 11014-11018 · 표 12-1 5142 · 9366 · 9406 | CR65 b2 = 1 이면 3C3 쓰기 = 셋업 레지스터(디코드가 꺼져 있어도 받는다) vga_regs.c, 그동안 46E8 은 무시 — trio_decode_on vga_device.c · 구현 (t64res cr65_3c3_off · cr65_46e8_ign) | 부작용 (3C3 쓰기로 셋업) | ViRGE CR65 b2 (DAC MMIO) 와 **다른** 정의 |
| BLANK 지연 (Trio32 전용) | CR65 · b4-3 | 11020-11024 · §8.1.4 3656-3658 | 저장만 · 해당 없음 | 관측 불가 | Trio32 차이.  A-4 표 13727-13728 의 비트 범위 모순 |
| PA 트라이스테이트 · PCI 끊기 | CR66 · b6, b7 | 11046-11058 · §6.1.1 2298-2300 | 저장만 · 해당 없음 | 관측 불가 | CR3A b7 의 전제(10112) |
| 메모리 타이밍 스트랩 · 모니터 정보 · 버스 폭 | CR68 · b7-0 | 11101-11157 · 표 5-2 2235-2253 | 원시 저장 · 해당 없음 | 관측 불가 | CR39=A5 쓰기 게이트(11107-11108) 있음 — vga_regs.c (§6 CR39 행).  A-4 13738-13739 비트 모순 |

### 12. PCI 구성 공간 (§19 · §6.1.1)

| 기능 | 레지스터 | 스펙 근거 | 우리 구현 | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| 제조사 ID 5333 | 00h · b15-0 | 12671-12682 · 2296-2301 | vga_device.c · 구현 | 되읽기 | |
| 장치 ID 8811 | 02h · b15-0 | 12696-12712 "same value for either a Trio32 or Trio64" · 2302-2310 | vga_device.c → 8811 · 구현 | 되읽기 | Trio32 도 8811 — 구분은 CR2E 뿐 |
| I/O 응답 허용 | 04h · b0 | 12728-12730 · 2279-2281 | 쓰기 마스크 0x23 vga_device.c → vga_pci_io_on vga_device.c — VGA 포트 읽기·쓰기(vga_regs.c · 2232) · Enhanced 포트(s3_accel.c · 1992) 가 꺼진다 (세 카드 공통) · 구현 | 부작용 | Trio64 는 46E8 b3/b4 와 AND (§1) |
| 메모리 응답 허용 | 04h · b1 | 12732-12734 · 2277-2279 | LFB 매핑 게이트 vbe_lfb_reeval vbe.c, A0000-BFFFF 창 vga_mem.c · 1113, Trio64 MMIO 창 s3_mmio_read/write vbe.c · 1950 — 엔진에 넘기기 전에 게이트 · 구현 (t64res pci04_b1_lfb_off) | 부작용 | |
| DAC 스누프 | 04h · b5 | 12738-12741 · §8.3 3696-3711 | 저장만 · 해당 없음 | 관측 불가 (보조 DAC 없음) | |
| 예약 비트 (버스 마스터 등) | 04h · b4-2, b15-6 | 12736, 12743 · 12725 | 쓰기 마스크 0x23 (b2 쓰기 불가, vga_device.c), 상위 바이트 0x00 — b8 SERR 은 예약이라 읽기 전용 0 (vga_device.c) · 구현 | 되읽기 | 0x23 = b0·b1·b5 정확히 스펙 그대로 (ViRGE 는 0x27) |
| Command 기본값 | 04h | 12719 "Power-On Default: 0000H" | init 0x0003 (vga_device.c) · 보류(스펙 0000H — 그런데 vga_pci_io_on/mem_on 이 이 비트로 레거시 VGA 포트·창까지 끄므로(§12 04h b0/b1 행) 0 으로 두면 펌웨어가 켜기 전에는 VGA 가 응답하지 않는다; 판단 보류) | 되읽기 (POST 전) | |
| 상태: DEVSEL 중간 | 06h · b10-9 | 12756-12769 (기본 0200H) · 2313-2315 | vga_device.c · 구현 | 되읽기 | b8-0 · b15-11 예약 → 0 (구현) |
| 클래스 코드 030000 + 리비전 | 08h-0Bh | 12773-12784 · 2316-2319 | vga_device.c (rev 0x00) · 구현 | 되읽기 | 리비전 값은 스펙 침묵.  "30000H"(12776) vs "3000000H"(12778) 모순 |
| 지연 타이머 · 헤더 · BIST · 캐시 라인 | 0Ch-0Fh | 12662-12664 "supports or returns 0 for the first 64 bytes" (해당 레지스터 기재 없음) | 0 (Trio64 는 쓰기 마스크 없음, vga_device.c 는 ViRGE 만) · 구현 | 되읽기 | |
| BAR0 메모리·32비트·비프리페치 | 10h · b3-0 | 12814-12820 · 2321-2326 | 하위 바이트 0 (vga_device.c 은 Cirrus 만 0x08; 쓰기 마스크 1126) · 구현 | 되읽기 | |
| BAR0 베이스 (8MB 디코드) | 10h · b31-23 | 12823-12825 · 12802-12805 · 10850-10854 | 쓰기 마스크 0xFF800000 (vga_device.c — Trio64 는 b23 만 열린 0x80 / 0xFF) · 구현 | 되읽기 (크기 탐침) | ViRGE(64MB) 와 **다른** 크기, 스펙과 일치.  전원값 0000 0000H(12800) vs 우리 init VBE_DISPI_LFB_PHYSICAL_ADDRESS(1030) — 펌웨어가 재배정 → 부분적 편차 |
| BAR0 ↔ CR59/5A 공용 비트 | 10h b31-23 ↔ CR59 · CR5A b7 | 12803-12805 "Bit 23 maps to bit 7 of CR5A and bits [31:24] map to bits 7-0 of CR59" · 12824-12825 | §7 CR59-5A 행 — 쌍방향 미러 vga_device.c · 938-947 · 구현 (t64rb LAWREL · PCI10) | 되읽기 | |
| 서브시스템 ID | 2Ch-2Fh | 12662-12664 (0) | 0 (vga_device.c 은 ViRGE 만 설정) · 구현 | 되읽기 | |
| BIOS ROM 베이스 + 디코드 허용 | 30h · b0, b31-16 | 12836-12853 · §10.1.1 3930-3934 · §10.1.4 4050-4052 | pci_emu.c (64KB 마스크, 허용 비트), vga_device.c 이후 ROM 등록 · 구현 | 되읽기 · 부작용 (ROM 매핑) | 기본값 000C 0000H(12839) vs 우리 0 |
| 인터럽트 라인 | 3Ch | 12857-12869 | 쓰기 마스크 0xFF vga_device.c, 기본 0 (1050) · 구현 | 되읽기 | 기본값 00H(12860) 일치 |
| 인터럽트 핀 = INTA | 3Dh | 12882-12893 · §10.7 4596-4599 | vga_device.c · 구현 | 되읽기 | INTA# 구동 vbe.c (§11) |
| 최소 그랜트 / 최대 지연 | 3Eh-3Fh | 12662-12664 (기재 없음 → 0) | 0 (vga_device.c 는 ViRGE 만 04/FF) · 구현 | 되읽기 | |
| 40h 이후 0 | 40h-FFh | 12662-12664 | 구성 배열 기본 0 · 구현 | 되읽기 | |

### 13. 문맥 기능 (§5 · §7 · §10 · §11 · §12 · 표 12-1)

| 기능 | 레지스터 | 스펙 근거 | 우리 구현 | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| 프레임버퍼 4 MB (Trio64) | CR36 b7-5 | §1.1 451-459 · §7.1 2841-2866 · 표 1-2 482-520 | 4MB 고정 (vga_device.c/1299, CR36) · 구현 | 되읽기 · 부작용 | 1/2MB 구성은 없음.  Trio32 차이: 최대 2MB |
| 전원 투입 스트랩 → CR36/37/68 | PD[23:0] | §5.1 2134-2164 · 표 5-2 2176-2253 | init 상수 (vga_regs.c), CR68 없음 · 부분(CR37 b1/b3 값이 테스트 모드를 뜻함 — §6) | 되읽기 | |
| DRAM 타이밍·리프레시·FIFO·공유 버퍼 | CR11 b6 · CR3A · CR54 · CR60 · CR68 · SRA | §7.2-7.5 3136-3522 | 해당 없음 | 관측 불가 | |
| 비디오 BIOS ROM 인터페이스 | PCI 30h · CR36 b4 · CR37 b2 | §10.1 3937-4053 | ROM BAR + 64KB VBIOS (vga_device.c) · 구현 | 부작용 | VL-Bus 전용 부분은 해당 없음 |
| Green PC (DPMS) | SR8 · SRD | §10.2 4094-4110 · §1.5 453-466 | §10 SRD 행 · 부분 | 스캔아웃 | |
| DDC 모니터 통신 | — | §1 401 · §1.5 463-466 "supports the VESA Display Data Channel (DDC)" — **레지스터 정의 없음** | MMFF20 (CR40 b0 뒤) → 모니터 EDID ddc.c — 86Box vid_s3.c 를 따름 (s3_accel.c · vbe.c s3_ddc_*) · 해당 없음 | — | 데이터북은 기능 이름만 적는다.  스펙 침묵 — 판정 불가.  실 ROM 의 4F15 는 CR5C 비트뱅을 시도하나 그 배선은 없다 |
| 범용 입력/출력 포트 | CR55 b2 · 3C8 · CR5C | §10.3-10.4 4112-4312 | CR5C 원시 R/W (§11 CR5C 행), GIP 는 보드 의존(§5 GIP 행 해당 없음) · 구현 | 되읽기 | |
| 피처 커넥터 (VAFC · 패스스루) | SRD b0 · SRB · CR33 b3 · SR15 b3 | §10.5 4315-4544 | 해당 없음 | 관측 불가 | |
| 젠록 | CR56 · CR57 · CR63 | §10.6 4546-4598 | 해당 없음 | 관측 불가 | |
| 인터럽트 발생 (VGA: CR11 b4/b5 + CR32 b4; 향상: 42E8) | — | §10.7 4594-4659 | VGA 갈래 vbe.c · 1298-1309 · 1356-1378, 향상 갈래 42E8 상태 s3_accel.c · vbe.c · 구현 (t64irq; FIFO EMP 는 파트 B §2) | 부작용 (IRQ) · 되읽기 (3C2 b7) | 향상 쪽은 파트 B |
| 칩 웨이크업 (46E8 · 102 · 4AE8 · 3C6 · 3C2) | — | §11.1 4678-4724 | 46E8 b3/b4 디코드·셋업 모드(§1), 102 b0 슬립(§1, — 열린 VBIOS 가 이 순서로 깨운다), 4AE8·3C6·3C2 는 동작, 46E8 b3 = 0 은 선형·MMIO 창도 끈다 · 구현 (t64res se46e8_lfb_off) | 부작용 | |
| 잠금 해제 · 재잠금 · 탐지 · 모드 설정 시퀀스 | CR38 · CR39 · CR40 · SR8 · CR30 · CR2E | §11.2-11.4 4727-5057 | 시퀀스 통과(CR30=E1, CR2E=11 로 Trio64 탐지 성공), 재잠금 효과 있음 — CR38/CR39/SR08 잠금(§6) · 구현 (t64rb cr38_* · cr39_* · sr08_*) | 되읽기 · 부작용 | §11.2.2 4790 "bit 9 of 9AE8H" — 엔진 바쁨 비트(파트 B) |
| 1024x768x8 75Hz 향상 모드 예시 | 표 11-4 | 4997-5037 | 각 레지스터 행 참조 · 구현 | 스캔아웃 · 타이밍 | 예시 값으로 판정 가능한 유일한 «모드 단위» 기대값 |
| 표준 VGA 수정 사항 표 | CR0-CR18 · AR · 3C6-9 · 46E8 | §12.1 표 12-1 5086-5143 | CR5D/CR5E 확장 · CR35/CR33 잠금 · CR43 b7 · CR65 b2(3C3 셋업) · 46E8 구현(위 각 행), CR5D b2/b3 는 스캔아웃과 3DA 창·테두리 모두 · 구현 | — | |
| VESA 수퍼 VGA 모드 | — | §12.2 5149-5152 | 자체 VBIOS (vgasrc/s3trio64modes.inc) · 구현 | 스캔아웃 | 모드 목록은 VBIOS 의 일 — 칩 스펙 밖 |

---

### 요약

#### 상태별 행 수 (총 242 행)

| 상태 | 행 수 |
|---|---|
| 구현 | 175 |
| 부분 | 30 |
| 없음 | 0 |
| 해당 없음 | 34 |
| 보류 | 3 |

여러 비트를 한 행에 묶은 경우(CR5D 등)는 가장 약한 비트의 상태로 셌다.  행 수는 「우리 구현」 칸의 마지막 상태 표기를 기계적으로 센 값이다.  「구현」 의 다수는 ViRGE 와 같은 공유 VGA 경로다 — Trio64 에만 있는 판단(게이트 · 86Box 계보 값)이 걸린 행은 대부분 「부분」 쪽에 있다.

#### 스펙 내부 모순 (txt 줄)

1. CR38 잠금 범위: A-2 "Unlock S3 VGA registers (CR30-CR3C)"(13486) ↔ §11.2.1 "CR30-CR3F"(4734) ↔ §11.2.1 "CR30 and higher plus the Enhanced Commands registers"(4731).
2. CR39 잠금 범위: A-2 "CR40-CR4F, CR50-CR6D"(13489) ↔ §11.2.1 "CR40-CRFF"(4745).
3. SR8 잠금 범위: 7249 "unlocks … all the S3 extensions (SR9 - SR18)" ↔ 4808-4809 "re-locks access to the SRD register" ↔ 4104-4106 "unlock access to the SRD register".
4. SR 인덱스 폭: 표 12-1 "extended from 3 to 4 bits to support the new SR8 - SR18"(5089-5090) ↔ SEQX "Bits 4-0"(7019) — 4비트로는 SR10-SR18 에 닿지 않는다.
5. CR2D 값: 본문 기본값 "SSH"(9604, 88H 의 OCR) · "same value as the upper byte of the PCI Device ID"(9606) · 8811H(12703) ↔ A-2 "High byte of device ID (B8H)"(13416).
6. CR69 폭: 본문 "Bits 3-0 … (19-16)"(11170-11171) · CRC "bits 3-0 of CR69"(8217) · CRE "bits 3-0"(8242) ↔ A-4 "4-0 … bits 19-16"(13745) ↔ 표 12-1 "(20-16) are bits 4-0 of CR69"(5122-5125) ↔ CR32 "bits 4-0 of CR69"(9772).
7. CR30 니블: 본문 "EH in the upper nibble"(9657) · §11.3 `and al,0F0h / cmp al,0E0h`(4843-4844) ↔ A-2 "3-0 Chip Identification - EH / 7-4 Chip revision status"(13422-13423).
8. CR6 bit 9: 표 12-1 "bit 9 is bit 5 of CR47"(5107-5108) ↔ CR6 "Bit 9 is bit 5 of CR7"(8035) · CR7 b5(8069).
9. CR13 배수: 8375-8376 "2 (word mode), 4 (doubleword mode) or 8 (quadword mode)" ↔ 표 11-2 "2 (byte mode), 4 (word mode) or 8 (doubleword mode)"(4921-4923) ↔ 8366 "two, four or eight times".
10. CR12 폭: 8347 "8 bits of the 10-bit address" ↔ 8355 "11-bit Value".
11. CR16: 8461 "least significant 8 bits" ↔ 8465 "maximum vertical blanking pulse of 63 scan line units".
12. CRE/CRF: A-1 "(& Hardware Cursor Foreground/Background Color in Enhanced Mode)"(13205-13209) ↔ HW 커서 색은 CR4A/CR4B(10362-10394, 6725-6729).
13. CR4C-4D 폭: A-3 "12-0"(13589) ↔ 본문 "Bits 11-0"(10414) · "high order four bits"(10409) · 6789 "CR4C_11-8".
14. CR24 필드: A-1 "5-0 Value of the attribute controller index"(13266) ↔ 본문 b4-0 인덱스 + b5 ENV(8611-8616).
15. CR3B: "Bit 9 of this value is bit 6 of CR5D"(10130-10131) ↔ "9-bit Value"(10138) ↔ CR5D b6 "SFF 8"(10914).
16. CR3A 리프레시: 표 12-1 "CR3A_2-0"(5129) ↔ CR11 "bits 1-0 of CR3A"(8332).
17. CR31 b0 / CR35: A-2 "Enable base address offset (CR6A 6-0)"(13425) · "(see CR6A 6-0)"(13469) ↔ CR6A "Bits 5-0"(11190) · CR31 본문 "5-0 of CR6A"(9679-9683).
18. CR65 비트: A-4 "7-5 Delay BLANK by DCLK" + "7-3 Reserved"(13727-13728) ↔ 본문 "Bits 4-3 DLK BLANK"(11020) · §8.1.4 "Bits 4-3 of CR65 … 10b"(3656-3657).
19. CR68 비트: A-4 "0 CAS, WE and OE stretch time / 1 Reserved"(13738-13739) ↔ 본문 "Bits 1-0"(11115).
20. SRA b6: A-1 "Pin 50 is RAS1 if CR36_2 is 1 (EDO memory)"(13049) ↔ 본문 "If bit 2 of CR36 is set to 1 to indicate fast page memory"(7307-7309) — 그리고 CR36 b3-2 부호(10 = EDO, 11 = FPM, 9963-9964)로는 b2 하나로 페이지 모드를 말할 수 없다.
21. SR17: A-1 "CLKSYN Test High (SR17) R/W"(13109-13110) ↔ 본문 "CLKSYN Test Low … Read Only"(7713-7715).
22. PLL 필드: §9.1 "N … bits 15-11 of SR10 / SR12"(3768-3770) ↔ SR10/SR12 "Bits 4-0"(7443, 7498).  SR10/SR12 "R VALUE … (1, 2, 4, 8)"(7448, 7503) ↔ §9.1 "the R value is the code, not the actual frequency divisor"(3751-3752) · "0 to 3"(3776).
23. DCLK 전원값: §9.2 "25.125 MHz"(3844, 3847) ↔ 3C2 "25.175 MHz"(6875) · SR12/13 "25.175 MHz"(7489, 7516).
24. 3C2 프리셋 조건: 3C2 "if bit 1 of SR15 is set to 1"(6880-6881) ↔ SR12/SR13 «automatically placed … when bits 3-2 of 3C2H are programmed to 00b»(7489-7490, 7516-7517, 조건 없음).  SR12/13 "bits 3-2 of CR2H"(7490, 7517)는 3C2H 의 오기.  §9.2 예시 "DCLK specified by CR12 and CR13 … CR12 index"(3832-3839)는 SR12/SR13 의 오기.
25. SR18 b7: "bits 7-4 of CR67 or SRC"(7788) — SRC 는 없다(SRB).
26. 모드 12 선택: §8.1.4 "setting bit 3 of SRB to 1, bits 7-4 of CR67 to 0111b and bits 7-4 of CR67 to 0000b"(3660-3662, CR67 이 두 번) ↔ SRB "bits 7-4 of this register must be programmed to 0111b and bits 7-4 of CR67 … 0000b"(7350-7351) ↔ 표 8-1 · CR67 "0111 = Mode 12"(3589, 11094).
27. 4bpp/8bpp 선택 극성: 표 11-3 "Bit 2 of 4AE8H selects between 4 (=0) and 8 (=1) bits/pixel"(4979) ↔ 4AE8 "Bit 2 … 0 = 8 or more bits/pixel, 1 = 4 bits/pixel"(11397-11399) · "set to 1 for 4 bits/pixel modes"(4985).
28. «Enhanced mode» 비트: §11.4.3 "Enhanced mode (bit 1 of 4AE8H = 1)"(5055) ↔ §13.3.3.18 "bit 0 of 4AE8H = 1"(6734) · §10.7 "bit 0 of 4AE8H"(4635, 4647) ↔ 4AE8 b1 "Reserved"(11395).
29. CR37 b7: §8.3 "If bit 7 of CR37 is set to 1, the Trio32/Trio64 claims all RAMDAC read and write cycles"(3726-3728) ↔ CR37 b7-5 모니터 정보(10016-10018, 표 5-2 2233-2234).
30. PCI 클래스 코드: "Power-On Default: 30000H"(12776) · §6.1.1 "30000H"(2317) ↔ "hardwired to 3000000H"(12778).
31. HW 커서 문장: §13.3.3.18 "partial cursor is visible at the right edge or top edge"(6746-6747) — "bottom" 의 오기.  SR3 "according to the same table as the character font select A"(7176-7177) — B 를 A 로 적은 오기.  §8.1 "listed in Table 3-1"(3594) · §11.2.3 "listed in Table 9-1"(4812) · §11.4.1 "Table 9-2"(4891) — 표 번호 오기(표 8-1 · 11-1 · 11-2).

---

## S3 Trio64 (86C764) 기능 카탈로그 — Part B: Enhanced Commands 그래픽 엔진 (8514/A 호환)

- 판정자 = 스펙: `docs/ref/datasheets/S3-DB014-B-Trio32-Trio64-1995-03.txt` (DB014-B, 1995-03, pdftotext). 아래 «txt 줄» 은 모두 이 파일의 줄 번호다. 주요 장: §13 Enhanced Mode Programming (5172-6806), §18 Enhanced Commands Register Descriptions (11247-12650), 부록 A.5 표 (13766-14005), CR50 (10490-10540), CR53 (10603-10630), SR9 (7257-7270).
- 우리 구현: 엔진 전체가 `src/guest/vga/s3_accel.c` 에 있다 — 그리기 `s3a_start` 261-996, 레지스터 쓰기 `s3a_out_fifo` 1016-1450, 이미지 포트 `s3a_out_pixtrans_w/_l` 1454-1570, 되읽기 `s3a_in_fifo` 1576-1734, 포트 디스패치 1743-1835, MMIO 별칭 1840-2170, 포트 등록 2176-2289. 창 매핑은 `src/guest/vga/vbe.c` (선형 350-354, A0000 MMIO 소유 360-385·574-600, 카드별 분기 `s3_mmio_is_legacy_engine` 1246-1249 → 1373·1620).
- ★계보: 엔진은 86Box `tools/86box/src/src/video/vid_s3.c` 의 포팅이다(`s3_accel_start` 8627~, `s3_accel_out_fifo` 822~, `s3_accel_in` 5485~, `s3_accel_write_fifo` 2003~; 우리 파일 머리 주석 20-24). 그러므로 **86Box 와의 일치는 이 파트의 어떤 행에서도 독립 증거가 아니다.** 아래 «86Box 유래» 표시는 스펙과 다른 동작이 포팅으로 들어온 곳이다.
- 상태 정의: **구현** = 스펙 의미를 실행하는 코드를 확인함 · **부분** = 일부만(빠진 것 한 줄) · **없음** = 코드 없음 · **해당 없음** = 스펙상 동작이 없거나 정의되지 않음(예약·undefined·타이밍 전용).
- 검증 채널: VRAM 산출 / 되읽기 / 상태 비트 / 인터럽트 / 관측 불가.

### 0. 전역 사실 (모든 행에 영향)

| # | 사실 | 근거 |
|---|---|---|
| G1 | **동기 실행.** 명령은 CMD 상위 바이트 쓰기(9AE9) 안에서 끝까지 그려진다(CPU 데이터 명령은 E2E8 쓰기마다 그만큼 진행). FIFO·스레드가 없어서 GP_STAT 의 FIFO 필드는 늘 «비었음» 이고, BEE8 되읽기 전에 NOP 를 넣으라는 파이프라인 규칙(12265-12268)은 우리에게 필요 없다(스펙보다 강함). | s3_accel.c |
| G2 | **86Box 포팅.** 위 계보 항목. 86Box 가 스펙과 다른 곳은 우리도 다르다 — 86Box 대조 스위트는 그런 행을 못 잡는다. 예: §3 ERR_TERM2 packed 8112 → 0x92EE (86Box vid_s3.c 그대로), §9 선 판정식, §7 DST/SRC-BASE 단위. | s3_accel.c |
| G3 | 【보류 — 범위 판단】 **CR40 bit0 게이트는 0x8000 이상 포트와 MMIO 창에만 있다.** 42E8/46E8/4AE8 는 CR40 과 무관하게 응답한다. 스펙은 §18 전체(42E8·4AE8 포함)가 CR40 bit0 로 열린다고 적는다(11251-11252, A.5 13768-13770). | s3_accel.c |
| G4 | **CR53 리셋값은 00h, «새 MMIO» 창은 ViRGE 만.** 이 데이터북에서 CR53 bit3 은 예약(10617)이다. 단 엔진 해석기는 아직 b3 을 읽는다(s3_accel.c 의 MMIO 이미지 쓰기 형식) — 게스트가 b3 을 쓰지 않으면 닿지 않는다. | vga_regs.c (CR53 리셋) · vbe.c s3_update_mapping · s3_accel.c |
| G5 | **Trio64 판의 명령 9 종이 다 있다.** 4-point 사다리꼴 채우기(0100·1100), Bresenham 사다리꼴 채우기(0101·1101), 패턴 위치 레지스터 PAT_Y/PAT_X(EAE8/EAEA) 포함 — t64eng. | s3_accel.c `s3a_start` |
| G6 | **인터럽트 상태 · INTA#.** VSY INT · FIFO EMP 상태와 INTA#, SUBSYS_CNTL 의 enable · GE-RST 가 구현돼 있다(t64irq · t64res gerst_idle). GE BSY 상태만 세우지 않는다 — 언제 서는지 스펙 침묵(보류). | 세우기 vbe.c · s3_accel.c `subsys_stat`, 지우기 · GE-RST s3_accel.c |
| G7 | **24 bpp 엔진 모드는 이 칩에 없다.** CR50[5:4]=10 은 예약(4981, 10515), 트루컬러는 32 bpp 로 처리(4982-4983). 우리 코드의 bpp==2(24 bpp) 갈래(146-147, 163, 305, 341-344)는 스펙 밖 조합에서만 닿는다. 4 bpp enhanced(4AE8 bit2=1, 11397-11399)는 반대로 없다(8 bpp 로 처리). | s3_accel.c |

### 1. 접근 게이트 · 모드 · 창 (CR40 · 4AE8 · CR50 · CR53 · SR9)

| 기능 | 레지스터 · 비트/값 | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| Enhanced 레지스터 접근 게이트 | CR40 bit0 | §18 머리 11251-11252; A.5 13768-13770; 11.4.2 4947-4948 | **보류** — 0x8000+ 포트(s3_accel.c · 1994)·MMIO(2385 · 2397) 만 게이트, 42E8/46E8/4AE8 는 항상 열림 (G3) 1955-1985 — 스펙의 «x2E8H 전체»(11251-11252) 와 86Box·드라이버 순서(엔진을 켜는 포트가 게이트 밖) 사이의 범위 판단을 미룬다 | 되읽기(CR40_0=0 에서 4AE8 이 응답하나) · VRAM 산출(명령 무시) | 86Box 유래(우리 주석 1740-1742 «that is how the guest turns the engine on») — 스펙은 4948 에서 CR40 를 **먼저** 켜고 그다음 4AE8 을 쓰라 한다 |
| CR40_0=0 일 때 읽기 | — | 스펙 침묵 | **해당 없음** — 포트는 0xFF, MMIO 는 all-ones s3_accel.c | 되읽기 | |
| ENB EHFC (Enhanced 기능 켜기) | 4AE8 bit0 | 11391-11393; 4948; 5193-5195 | **보류 — Win95 Trio64 HW 커서 경로와 엮일 수 있음** — 저장·되읽기(s3_accel.c · 2003) + 분할 화면 끄기(vga_regs.c) + 인터럽트 원천 선택(vbe.c). «VGA/planar ↔ Enhanced» 표시 경로 선택에는 쓰이지 않는다(렌더러에 참조 없음) — 표시 경로를 이 비트에 묶으면 42E8 b3 FIFO EMP 행과 같은 Win95 실 BIOS 데스크톱 HW 커서 경로를 건드린다 | 되읽기 · 화면 | 엔진 실행 자체도 이 비트로 게이트되지 않는다 — 스펙은 엔진이 bit0 에 묶인다고 명시하지 않는다(침묵) |
| ENH PL (4 bpp enhanced) | 4AE8 bit2 (1 = 4 bpp) | 11397-11401; 4984-4985 | **부분** — 피치 800↔1600 선택에만 쓰임 s3_accel.c; 4 bpp 픽셀 형식은 없다 (G7) | VRAM 산출 | ★스펙 내부 모순: 4979 «Bit 2 of 4AE8H selects between 4 (=0) and 8 (=1)» vs 11398-11399 «0 = 8 or more, 1 = 4» (4985 도 1 = 4 bpp) |
| LA 선형 주소 켜기 | 4AE8 bit4 (CR58 bit4 와 OR) | 11405-11409; 5201-5202 | **구현** — s3_linear_on vbe.c (t64lfb lfb_4ae8_on_rd · lfb_4ae8_on_wr) | 되읽기 · 선형 창 VRAM | |
| MIO MMIO 켜기 | 4AE8 bit5 (CR53 bit4 와 OR) | 11420-11424; 5367-5368 | **구현** — vbe.c | 되읽기 · MMIO 응답 | |
| 4AE8 예약 비트 / 상위 바이트 | 4AE8 bits1,3,15-6 | 11395, 11403, 11426 | **해당 없음** — 하위 바이트를 통째 저장·되읽기, 4AE9 는 버리고 0 을 읽힘 s3_accel.c | 되읽기 | 예약(write 0, read undefined 11254) |
| 4AE8 쓰기 시 매핑 재계산 | — | (함의) 11405-11424 | **구현** — `s3_update_mapping` s3_accel.c | MMIO/선형 응답 | |
| CR53 bit4 ENB MMIO | CR53_4 | 10619-10623; 5367-5368 | **구현** — vbe.c | MMIO 응답 | |
| CR53 bit3 «new MMIO» | CR53_3 | 10617 «Bits 3-1 Reserved» | **해당 없음**(스펙 밖) — 그러나 우리는 해석한다 (G4) s3_accel.c · 1539 · 1645 | — | Trio64V+ 계열 기능.  Trio64 리셋값은 00h (vga_regs.c) — 게스트가 b3 을 쓰면 해석이 바뀐다 |
| CR53 bit5 B8000 재배치 | CR53_5 | 10625 «Reserved» | **해당 없음** — Trio64 에서는 무시 vbe.c · 548-550 | — | 스펙과 일치(비트 없음) |
| SR9 bit7 MMIO 전용 | SR9_7 | 7267-7270; 5389 | **구현** — MMIO 가 켜져 있으면(CR53 b4 / 4AE8 b5) 0x8000+ 포트 쓰기 무시 s3_accel.c, 포트 읽기도 FFh s3a_port_read8 2028-2033 — MMIO 경로는 s3a_read8 을 직접 부른다 (t64scn sr9_mmio_only · t64res sr9_port_rd) | 되읽기(SR9_7=1 에서 포트가 무응답이어야) | |
| 엔진 피치 (화면 폭) | CR50 bits 0,7,6 (+CR31 bit1) | 10531-10540; 표 11-3 4969-4977 | **구현** — 000=1024/2048, 001=640, 010=800/1600, 011=1280, 100=1152, 110=1600 s3_accel.c | VRAM 산출 | 101·111 예약 → 우리는 «직전 값 유지» (해당 없음). 010 의 1600 판정에 우리는 `!CR3A_4` 를 더한다(86Box 유래, 스펙은 4AE8 bit2 만) |
| 엔진 픽셀 길이 | CR50 bits5-4 (00=1B, 01=2B, 11=4B) | 10511-10522; 4978-4983 | **구현** (00·01·11) s3_accel.c | VRAM 산출 | 10=예약 → 우리는 24 bpp (G7, 해당 없음) |
| 피치 래치 시점 | — | 스펙 침묵 | **해당 없음** — 명령 시작마다 CR50 에서 재계산 s3_accel.c | — | 86Box 는 recalctimings 래치(알려진 편차, 주석) |

### 2. 상태 · 인터럽트 · 리셋 (42E8 · 9AE8 R)

| 기능 | 레지스터 · 비트/값 | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| VSY INT 상태 | 42E8 R bit0 | 11273-11275 | **구현** — 프레임마다 vbe.c, 읽기 s3_accel.c (t64irq e_vsy_st · e_vsy_irq · e_vsy_clr) | 상태 비트 · 인터럽트 | 허용 없이도 서는지는 스펙 침묵(t64irq e_vsy_noenb_st SILENT) |
| GE BSY INT 상태 | 42E8 R bit1 | 11277-11279 | **보류 (책이 모호 — 실제 앱에서 이 부분이 문제로 드러나면 수정 후보; 사용자 결정)** — 세우는 코드 없음 (언제 서는지 스펙 침묵 — t64irq e_gebsy_st SILENT; t64res 도 건너뛴다) | 상태 비트 | 동기 엔진에서도 «명령 끝마다 세움» 으로 구현 가능 |
| FIFO OVF INT 상태 | 42E8 R bit2 | 11281-11283 | **해당 없음** — 동기 엔진이라 FIFO 넘침 사건이 없다; 비트는 늘 0 (세우는 코드 없음) | 상태 비트 | FIFO 가 없으니 넘침도 없다 — 0 이 스펙상 맞는 값일 수 있음 |
| FIFO EMP INT 상태 | 42E8 R bit3 | 11285-11287 | **구현** — 명령마다(9AE9 쓰기 뒤) subsys_stat 에 0x08 을 OR s3_accel.c → vga_vint_update (t64irq e_emp_st · e_emp_irq, e_emp_clr SILENT) | 상태 비트 · 인터럽트 | ★Win95 실 BIOS Trio64 데스크톱의 HW 커서가 사라지거나 잘리는 현상이 이 상태 비트(드라이버가 42E8 을 읽는다)와 엮인 적이 있다 — 이 경로를 바꾸면 그 데스크톱으로 확인한다.  «비었다» 조건인지 «비게 됐다» 사건인지 스펙 침묵(11284-11286) |
| PXL LNG | 42E8 R bit7 (0=4, 1=8 bit planes) | 11301-11306 | **구현** — CR3A bit4 미러 s3_accel.c | 상태 비트 | 4965-4966 «CR3A_4 0 = 4-bit, 1 = 8/16/24/32» 와 맞물린다 |
| 42E8 R 예약 비트 / 42E9 | bits 6-4, 15-8 | 11289, 11308 | **해당 없음** — 42E9 는 SUBSYS_CNTL 상위를 읽힘 s3_accel.c | 되읽기 | 예약 읽기 = undefined |
| INT 상태 지우기 | 42E8 W bits3-0 (1=clear) | 11325-11339 | **구현** — 1 을 쓰면 지움 s3_accel.c (+ MMIO 8504 2244-2245 · 2314-2315), 핀 재계산 vga_vint_update (t64irq e_vsy_clr) | 상태 비트 | |
| INT enable | 42E8 W bits11-8 | 11343-11367 | **구현** — 저장 s3_accel.c, 핀 = CR32 b4 ∧ 4AE8 b0 ∧ (상태 b3-0 & 허용 b11-8) vbe.c (t64irq e_vsy_irq · e_emp_irq · e_none · e_level) | 인터럽트 | |
| GE-RST 소프트 리셋 | 42E8 W bits15-14 (01 enable · 10 reset) | 11371-11375 | **구현** — 10 을 쓰면 진행 중 명령을 버린다(sy · SSV 상태 · force_busy · 데이터 대기 지움) s3_accel.c (t64res gerst_idle, gerst_after SILENT) | VRAM 산출(리셋 후 진행 중 이미지 전송이 끊기는가) · 상태 비트 | 동기 엔진이라 «진행 중» 은 CPU 데이터 대기 명령뿐.  리셋이 그 밖에 무엇을 지우는지는 스펙 침묵 |
| GP_STAT FIFO 하위 8 비트 | 9AE8 R bits7-0 (0 = 8 슬롯 비어 있음) | 11761-11778 | **구현** — 항상 0 s3_accel.c | 상태 비트 | 빈 FIFO 에 0 은 스펙 값 |
| GP_STAT FIFO 상위 5 비트 (Trio64) | 9AE8 R bits15-11 (0 = 13 슬롯) | 11799-11816 | **구현** — 항상 0 s3_accel.c | 상태 비트 | |
| HDW BSY | 9AE8 R bit9 (1 = 실행 중) | 11791-11793; 5201, 5802 | **보류 — Win95 Trio64 HW 커서 경로와 엮일 수 있음** (남은 확장이 FIFO EMP 와 같은 상태 비트 경로다) — CPU 데이터를 기다리는 사각형·BitBLT·PatBLT 는 마지막 데이터까지 1 s3_accel.c, 그 밖의 CPU 데이터 명령(텍스처 선 등 — AE 판정 switch 의 default 갈래)은 시작 직후 **한 번의 읽기**만 1(force_busy, 읽으면 소진 322-324 · 1780-1784) (t64res hdwbsy_wait) | 상태 비트 | 86Box 유래 «force_busy».  t64res 는 «명령이 끝나지 않았다 = 실행 중» 으로 읽는다(t64blt busy_mid_xfer 는 SILENT) |
| AE (FIFO 전부 빔) | 9AE8 R bit10 (1 = 빔) | 11795-11797 | **구현** — 4 비트 명령 종류로 판정, CPU 데이터를 기다리는 사각형·BitBLT·PatBLT 만 0 s3_accel.c (t64eng gp_ae_pline · gp_ae_poly · gp_ae_trap4 · gp_ae_trapb, t64blt gpstat_idle) | 상태 비트 | 86Box 는 PASS |
| GP_STAT bit8 | 9AE8 R bit8 | 11780 «Reserved» | **해당 없음** — 86Box 의 «data available» 을 싣는다 s3_accel.c | 상태 비트 | |

### 3. 좌표 · 파라미터 레지스터 (82E8-96EA · EAE8/EAEA)

| 기능 | 레지스터 · 비트/값 | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| CUR_Y | 82E8 bits11-0 | 11430-11447; A.5 13804-13806 | **구현** — 12 비트 저장 s3_accel.c; 되읽기 = 현재 그리기 Y 1581-1582 | 되읽기 · VRAM 산출 | |
| CUR_Y2 (Trio64) | 82EA bits11-0 | 11451-11465 | **구현** — 저장 s3_accel.c, 되읽기 1735-1736 (t64eng rb_cur_y2) | 되읽기 | 스펙 R/W (11453, 13807) |
| CUR_X | 86E8 bits11-0 | 11479-11496 | **구현** — 1039-1050; 되읽기 1583-1584 | 되읽기 · VRAM 산출 | |
| CUR_X2 (Trio64) | 86EA bits11-0 | 11500-11514 | **구현** — 저장 s3_accel.c, 되읽기 1739-1740 (t64eng rb_cur_x2) | 되읽기 | |
| DESTY_AXSTP | 8AE8: 11-0 Y 또는 13-0 axial step | 11526-11555; 11549-11551 | **구현** — 14 비트 부호 확장 1061-1071; 되읽기 1585-1586 | 되읽기 · VRAM 산출 | 0xCAE8 도 같은 레지스터로 받는다(86Box 유래 별칭, 스펙 침묵) |
| Y2_AXSTP2 (Trio64) | 8AEA | 11559-11591 | **구현** — 저장 s3_accel.c, 되읽기 1743-1744 (t64eng rb_y2) | 되읽기 | |
| DESTX_DIASTP | 8EE8: 11-0 X 또는 13-0 diagonal step | 11595-11621; 11616-11617 | **구현** — 1083-1093; 되읽기 1587-1588 | 되읽기 · VRAM 산출 | |
| X2 (Trio64) | 8EEA bits11-0 | 11632-11646 | **구현** — 저장 s3_accel.c (Bresenham 사다리꼴에선 14 비트 대각 단계 2 g_diag2), 되읽기 1747-1748 (t64eng rb_x2) | 되읽기 | |
| ERR_TERM | 92E8 bits13-0 | 11650-11669 | **구현** — 14 비트 부호 확장 1098-1102; 되읽기 1589-1590 | 되읽기 · VRAM 산출 | ★스펙 내부 모순 — §5 «선» 행 참조 (11661-11662 vs 5621-5624) |
| ERR_TERM2 (Trio64) | 92EA bits13-0 | 11683-11701 | **구현** — 저장 s3_accel.c, 되읽기 1757-1758, packed 8112 → 92EA 2089, 소비 = Bresenham 사다리꼴 1063 (t64eng rb_err2 · trapb_solid, t64blt mm_err2) | 되읽기 | 86Box 는 8112 → 0x92EE (vid_s3.c) |
| MAJ_AXIS_PCNT | 96E8 bits11-0 (= 픽셀 수 − 1) | 11705-11720 | **구현** — 1110-1111; 되읽기 1591-1592 | 되읽기 · VRAM 산출 | |
| MAJ_AXIS_PCNT2 (Trio64) | 96EA bits11-0 | 11732-11746 | **구현** — 저장 s3_accel.c, 되읽기 1749-1750, 소비 = Bresenham 사다리꼴 1064 (t64eng rb_maj2) | 되읽기 | |
| PAT_Y (Trio64) | EAE8 bits11-0 R/W | 12602-12616; A.5 14000-14002 | **구현** — 포트 EAE8 등록(4 바이트, s3_accel.c · 2383), 저장 1276-1277, 되읽기 1751-1752, packed 8168 2127, 소비 999-1000 · 1078-1079 (t64eng rb_pat_y · mm_pat · poly_pat) | 되읽기 · VRAM 산출(패턴 다각형 원점) | G5.  86Box 는 Vision868 전용으로 본다.  s3_accel.c · 2362-2365 주석은 아직 «Trio64 에 없다» 고 적는다(낡음) |
| PAT_X (Trio64) | EAEA bits11-0 R/W | 12628-12642 | **구현** — 저장 s3_accel.c, 되읽기 1753-1754, packed 816A 2128 (t64eng rb_pat_x · mm_pat) | 되읽기 · VRAM 산출 | G5 |
| 좌표 감김 | 12 비트 | 비트 폭만 (11445, 11494) | **해당 없음** — 그리기 중 `& 0xfff` 로 감김 (다수, 예 410-411) | VRAM 산출 | 스펙 침묵 |

### 4. CMD (9AE8 W) — 필드·값별

| 기능 | 레지스터 · 비트/값 | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| 실행 시점 = CMD 상위 바이트 쓰기 | 9AE9 | 스펙 침묵(예제는 워드 쓰기, 5625 등) | **해당 없음** — 9AE9 쓰기에서 `s3a_start(-1…)` 1120-1126 | VRAM 산출 | 9AE8 바이트만 쓰면 실행 안 됨 — 스펙 판정 불가 |
| bit0 «항상 1» | bit0 | 11833 | **해당 없음** — 보지 않는다 | — | 0 을 쓴 경우 정의 없음 |
| PX MD (across-the-plane, 다픽셀) | bit1 | 11835-11837; 5643, 5881 | **구현** — CPU 데이터를 믹스 선택 비트로 해석하는 조건 1354, 1460, 1520 등 | VRAM 산출 | 86Box 식: PIX_CNTL=10 이거나 bit1=1 이면 모노 |
| LAST POF (마지막 픽셀 끔) | bit2 | 11839-11841; 6229 | **구현** — 선 s3_accel.c, SSV 442; 폴리라인은 끝점을 원래 안 그린다(925 · 951) (t64blt line_lpo · ssv_lpo, t64eng pl_lpo) | VRAM 산출 | 정확 판정 가능(끝 픽셀 유무). §9 선 행의 «MAX−1» 모호성과 같이 볼 것 |
| DIR TYP (radial) | bit3 | 11855-11857; 11924-11925 | **구현** — 선 452-460, SSV 366 | VRAM 산출 | |
| DRAW YES | bit4 (0 = 위치만 이동) | 11859-11861 | **구현** — 선 s3_accel.c · SSV 는 자기 bit4(ssv_draw 442) · 사각형 587 · BitBLT 718 · 773 · PatBLT 860 · 다각형 660 · 1028 · 폴리라인 934 · 960 · 사다리꼴 1114 (t64blt line_de0 · de0_fill · de0_blt · de0_blt_across, t64eng pl_de0 · poly_de0) | VRAM 산출 · 되읽기(CUR 이동) | 86Box 는 선을 무조건 그린다(PIX_CNTL=11 BitBLT 도 bit4 무시) |
| DRWG-DIR bit5 (+X) | bit5 | 11863-11877; 5600-5602 | **구현** — 선 467/472, 사각형 539, BitBLT 720, PatBLT 809 | VRAM 산출 | |
| DRWG-DIR bit6 (Y major) | bit6 | 표 11868-11877 (010 = Y maj) | **구현** — 선 462 | VRAM 산출 | ★스펙 내부 모순: 5599 «bit 6 = 1 means Y is major (ABS(x2-x1) > ABS(y2-y1))»(괄호가 반대), 5784·5977·6130 «bit 6 … set to 1 to specify X as the major axis» vs 표 11870-11877·5754 «X major (bit 6 = 0)»·예제 이진값 5749/5803/6013 (bit6=0). 사각형·블릿에선 우리는 bit6 을 보지 않는다 |
| DRWG-DIR bit7 (+Y) | bit7 | 11863-11877; 5597-5599 | **구현** — 선 463/476, 사각형 549, BitBLT 735, PatBLT 825 | VRAM 산출 | |
| WAIT YES (CPU 데이터) | bit8 | 11880-11882 | **구현** — `s3a_cpu_src` 215-218; 대기 return 421, 501, 571, 639, 773, 857, 924 | VRAM 산출 | CPU→화면 방향만(Vision964+ 에서 cpu_dest 없음, 주석 31-33). 스펙 11882 «to or from the CPU» — 읽기 방향은 PIX_TRANS 가 Write Only(12574 · 12588)라 해당 없음(§8 «CPU 로 읽기» 행) |
| BUS SIZE 00/01/10 | bits10-9 | 11884-11897 | **구현** — 포트 1350-1445, 워드 1454-1504, dword 1515-1570; 모노 마스크 폭 332-339 | VRAM 산출 | |
| BUS SIZE 11 | bits10-9 = 11 | 11890-11894 «Trio32 … only» | **해당 없음** — Trio64 에는 없는 형식. 우리는 마스크는 dword 로, 이미지 경로는 버림 338, 1400-1401, 1567-1568 | — | ★스펙 내부 불일치: 11890 «Trio32 8, 16 and 32 bpp» vs 5953 «Trio32 8, 16 and 24 bpp»; 5945 «(Trio32 only)» |
| CMD 3 (명령 4 비트화) | bit11 | 11899; 11919 | **구현** — 294-295 | VRAM 산출 | ★스펙 내부 모순: A.5 13890 «11 W Reserved» |
| BYTE SWP | bit12 (0 = 높은 바이트 먼저, 1 = 낮은 바이트 먼저) | 11901-11903; 5782-5783 | **구현** — 색 데이터 1 = 낮은 바이트 먼저: 워드 s3_accel.c, 바이트 포트 1533 · 1577; 모노 1611 · 1626 · 1643 · 1672 · 1688 (t64blt img_c16_swp0 · img_c16_swp1 · mono_cpu16_swp0 · mono_cpu16_swp1) | VRAM 산출 | 86Box 는 색 데이터를 뒤집지 않는다.  32 비트 모노에서 bit12 = dword 바이트 역순 1708-1710, 32 비트 색 데이터는 그대로 — 스펙은 바이트 둘의 순서만 말한다(침묵) |
| SSV 벡터 순서 | bit12 + 9EE8 | 12022-12023; 6251-6253 | **구현** — bit12=1 → 낮은 바이트 먼저 1138-1144 | VRAM 산출 | |
| CMD-TYPE 0000 NOP | bits15-13,11 | 11921 | **구현** — radial SSV 상태가 아니면 무동작 363-367 | VRAM 산출 | |
| 0001 Draw Line | | 11922-11925 | **부분** — §9 | VRAM 산출 | |
| 0010 Rectangle Fill | | 11926-11927 | **구현** — §9 | VRAM 산출 | |
| 0011 Polygon Fill Solid (Trio64) | | 11928-11931 | **구현** (래스터 규칙은 86Box 의 것) — §9 | VRAM 산출 | |
| 0100 4-point Trapezoid Solid (Trio64) |  | 11932-11933 | **구현** — 다각형 채우기 + 둘째 모서리 CUR_X2 → X2 s3_accel.c · 271-278 (t64eng trap4_solid) | VRAM 산출 | |
| 0101 Bresenham Trapezoid Solid (Trio64) |  | 11934-11937 | **구현** — 모서리별 Bresenham s3_accel.c · 285-308 (t64eng trapb_solid); CPU 데이터 판은 그리지 않음 1068 | VRAM 산출 | |
| 0110 BitBLT | | 11938-11939 | **구현** — §9 | VRAM 산출 | |
| 0111 PatBLT | | 11940-11945 | **구현** — §9 | VRAM 산출 | |
| 1001 Polyline/2-Point Line (Trio64) | | 11946-11949 | **구현** (Bresenham 은 우리 것 — 스펙상 «hardware fixed» 6298) — §9 | VRAM 산출 | |
| 1011 Polygon Fill Pattern (Trio64) |  | 11957-11959 | **구현** — 패턴 원점 = PAT_X/PAT_Y s3_accel.c (t64eng poly_pat · poly_pat_mono) | VRAM 산출 | G5 |
| 1100 4-point Trapezoid Pattern (Trio64) |  | 11954-11956 | **구현** — s3_accel.c (t64eng trap4_pat) | VRAM 산출 | |
| 1101 Bresenham Trapezoid Pattern (Trio64) |  | 11950-11953 | **구현** — s3_accel.c · 1086-1100 (t64eng trapb_pat) | VRAM 산출 | |
| 예약 명령값 (1000·1010·1110·1111) | | 11921-11959 (목록에 없음) | **해당 없음** — 무동작 991-995 | — | 1110 은 Vision868/968 ROPBlt(우리 주석) |
| CMD2 (Trio64) | 9AEA bits7-5 (둘째 변 방향) | 11973-12004; 6635-6641 | **구현** — 저장 s3_accel.c, 소비 = Bresenham 사다리꼴 둘째 변 방향 1065; packed ALT_CMD dword 는 CMD2(811A)를 먼저 2276-2281 (t64eng mm_trapb · trapb_solid) | VRAM 산출 | 6639-6641 «CMD2 must precede CMD» 와 맞다 |

### 5. 색 · 마스크 · 비교 레지스터 (A2E8-B2E8)

| 기능 | 레지스터 · 비트/값 | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| BKGD_COLOR | A2E8 (16 비트 ×2 / 32 비트) | 12062-12083 | **구현** — 1151-1181; 되읽기 1627-1637 | 되읽기 · VRAM 산출 | |
| FRGD_COLOR | A6E8 | 12087-12108 | **구현** — 1184-1214; 되읽기 1638-1648 | 되읽기 · VRAM 산출 | |
| WRT_MASK (평면 쓰기 마스크) | AAE8, bit i = 평면 i 갱신 | 12120-12141; 5241-5243 | **구현** — 저장 1217-1247, 적용 `(mix & wm) | (old & ~wm)` 197-203 | VRAM 산출 · 되읽기 | 정확 계산 가능. 리셋 0xFFFFFFFF 2266 (스펙 기본값 undefined 12123) |
| RD_MASK (평면 읽기 마스크) | AEE8 | 12145-12166; 5346-5349 | **구현** — 1250-1280; PIX_CNTL=11 판정에 사용 693, 702 | VRAM 산출 · 되읽기 | |
| COLOR_CMP | B2E8 | 12178-12199 | **구현** — 1285-1315; 비교 208-212 | VRAM 산출 · 되읽기 | |
| 32 bpp 반쪽 선택 RSF | BEE8 E bit4; 16 비트 레지스터 쌍 | 12078-12083 (각 색/마스크 레지스터 같은 문단), 12483-12485 | **구현** — bpp==3 · CMR32B=0 일 때 RSF 로 하위/상위 16 비트, 상위 바이트 접근마다 토글 1152-1162 등 | 되읽기 · VRAM 산출 | 우리는 8/16 bpp 에서도 RSF 를 토글한다(쓰임은 없음 1162). 9AE9 쓰기마다 32 bpp 에서 RSF=0 리셋 1123-1124 (스펙 침묵, 86Box 유래). 12080 «upper and lower doublewords» 는 «words» 의 오기 |
| CMR 32B (32 비트 레지스터) | BEE8 E bit9 | 12520-12526 | **구현** — PIO 는 b9 로 상위 반쪽 쓰기 경로를 고르고, MMIO 쓰기는 늘 32 비트 꼴 — `S3A_CMR32B` = b9 ∨ MMIO 쓰기 중 s3_accel.c · s3a_mmio_write_fifo8 2208 (t64res cmr32b_mmio) | 되읽기 | 스펙 12525-12526 «PIO only, don't care for MMIO». ★스펙 내부 모순: 5386-5387 «Only 32-bit writes (bit 9 of BEE8H_E set to 1) are supported» (MMIO 절) — 둘 다 «MMIO 는 32 비트 꼴» 로 읽힌다 |
| 레지스터 폭 기본 (8/16 bpp) | — | 13769 «byte or word-addressed» | **해당 없음** — 상위 반쪽(A2EA…)은 32 bpp 또는 CMR32B 일 때만 받는다 1164-1171 | 되읽기 | 13769 는 32 비트 레지스터(12077 등)와 문구가 어긋난다 |
| 8/16 bpp 에서 색 비교 폭 | — | 스펙 침묵 | **해당 없음** — compare 만 0xFF/0xFFFF 로 자르고 FRGD/BKGD 색은 안 자른다 329-330, 373-376 | VRAM 산출 | 색 레지스터 상위 비트에 쓰레기가 있으면 비교가 늘 «다름» — 스펙 판정 불가 |

### 6. 믹스 (B6E8 BKGD_MIX · BAE8 FRGD_MIX)

| 기능 | 레지스터 · 비트/값 | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| CLR-SRC 00 = BKGD_COLOR | bits6-5 | 12245-12246; 5262-5268 | **구현** — 373, 428, 517, 696, 783, 946 | VRAM 산출 | |
| CLR-SRC 01 = FRGD_COLOR | bits6-5 | 12247 | **구현** | VRAM 산출 | |
| CLR-SRC 10 = CPU 데이터 | bits6-5 | 12248; 5791 (0047H) | **구현** — `cpu_dat` 375, 519, 698 | VRAM 산출 | |
| CLR-SRC 11 = 표시 메모리 | bits6-5 | 12249; 6003 (0067H) | **부분** — BitBLT·PatBLT·패턴 다각형·패턴 사다리꼴은 소스 화소 s3_accel.c; **SSV·선·사각형·단색 다각형은 0** 438, 498, 591, 665 | VRAM 산출 | 사각형 등은 «소스 좌표» 가 없어 스펙상 의미가 없다 → 그 경우는 침묵 |
| MIX 0000 !current | bits3-0 | 표 12233 | **구현** — `~d` 176 | VRAM 산출 | 정확 계산 가능 (아래 16 행 전부) |
| MIX 0001 logical zero | | 12234 | **구현** — 177 | VRAM 산출 | |
| MIX 0010 logical one | | 12235 | **구현** — 178 | VRAM 산출 | |
| MIX 0011 leave current | | 12236 | **구현** — 179 | VRAM 산출 | |
| MIX 0100 !new | | 12237 | **구현** — 180 | VRAM 산출 | |
| MIX 0101 current XOR new | | 12238 | **구현** — 181 | VRAM 산출 | |
| MIX 0110 !(current XOR new) | | 12239 | **구현** — 182 | VRAM 산출 | |
| MIX 0111 new | | 12240 | **구현** — 183 | VRAM 산출 | |
| MIX 1000 !current OR !new | | 12233 (오른쪽 열) | **구현** — `~(s&d)` 184 | VRAM 산출 | |
| MIX 1001 current OR !new | | 12234 | **구현** — `~s|d` 185 | VRAM 산출 | |
| MIX 1010 !current OR new | | 12235 | **구현** — `s|~d` 186 | VRAM 산출 | |
| MIX 1011 current OR new | | 12236 | **구현** — 187 | VRAM 산출 | |
| MIX 1100 current AND new | | 12237 | **구현** — 188 | VRAM 산출 | |
| MIX 1101 !current AND new | | 12238 | **구현** — `s&~d` 189 | VRAM 산출 | |
| MIX 1110 current AND !new | | 12239 | **구현** — `~s&d` 190 | VRAM 산출 | |
| MIX 1111 !current AND !new | | 12240 | **구현** — `~(s|d)` 191 | VRAM 산출 | 16/16 이 표와 일치(손으로 대조) |
| 믹스 레지스터 되읽기 | B6E8/BAE8 | 12205 «Read/Write» vs A.5 13913/13934 «W» | **구현** — 하위 바이트 되읽기 1683-1684 | 되읽기 | ★스펙 내부 불일치(R/W 열) |
| bit4 · bits15-7 | | 12243, 12251 Reserved | **해당 없음** — 하위 바이트 통째 저장, 상위 바이트 버림 1318-1321 | — | 5561·5563 «Mix = 00111b in bits 4-0» 는 bit4 를 예약(12243)과 다르게 적는다(오기) |

### 7. BEE8 다기능 레지스터 (인덱스 0-F) · 되읽기

| 기능 | 레지스터 · 비트/값 | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| 인덱스 쓰기 형식 | BEE8 bits15-12 = 인덱스, 11-0 = 데이터 | 12270-12271 | **구현** — 상위 바이트 쓰기에서 `multifunc[idx] = val & 0xfff` 1325-1346 | 되읽기 | 높이 레지스터 «phase» 보정 1326-1344 는 86Box 유래(스펙 침묵) |
| MIN_AXIS_PCNT (높이 − 1) | BEE8 0 bits11-0 | 12285-12298 | **구현** — 494, 628, 756 | VRAM 산출 · 되읽기 | |
| SCISSORS_T | BEE8 1 (그려질 가장 작은 Y) | 12302-12314 | **구현** — 271 | VRAM 산출 | 포함 경계, 정확 계산 가능 |
| SCISSORS_L | BEE8 2 (가장 작은 X) | 12318-12330 | **구현** — 272 | VRAM 산출 | |
| SCISSORS_B | BEE8 3 (가장 큰 Y) | 12342-12354 | **구현** — 273 | VRAM 산출 | |
| SCISSORS_R | BEE8 4 (가장 큰 X) | 12358-12370 | **구현** — 274 | VRAM 산출 | |
| 내부 클리핑 적용 | 모든 명령 | 5511-5513; 12488 | **구현** — 모든 명령이 한 매크로 `S3A_CLIP` s3_accel.c (`L≤x≤R && T≤y≤B`, EXT CLIP 이면 반전) — 433, 488, 658, 723, 759, 848, 935, 960, 1013, 1089 | VRAM 산출 | 정확 계산 가능 |
| EXT CLIP (바깥만 그림) | BEE8 E bit5 | 12487-12489 | **구현** — 모든 명령(선·SSV·사각형·BitBLT·PatBLT·폴리라인·다각형·사다리꼴)이 `S3A_CLIP` 의 `!= ext_clip` 로 바깥만 s3_accel.c (t64blt ext_clip, t64res extclip_line · extclip_blt) | VRAM 산출 | 86Box 의 반전 조건(`x<L && x>R`)은 언제나 거짓 — 86Box 는 바깥 클리핑이 없다 |
| PIX_CNTL 00 = 항상 FRGD_MIX | BEE8 A bits7-6 | 12401-12402; 5335-5337 | **구현** — 트리거 `mix_dat = 0xffffffff` 1125, 1009 | VRAM 산출 | |
| PIX_CNTL 01 | | 12403 Reserved | **해당 없음** | — | |
| PIX_CNTL 10 = CPU 데이터가 믹스 선택 | bits7-6 | 12404; 5339-5344 | **구현** — 모노 경로 1354-1358, 1460-1464, 1520-1525 | VRAM 산출 | «색 소스가 CPU 면 마스크는 CPU 일 수 없다»(5342-5343): 두 믹스가 다 CPU 면 우리는 색 데이터로 본다 1355 |
| PIX_CNTL 11 = 표시 메모리가 믹스 선택 | bits7-6 | 12405; 5346-5352 | **구현** — 대상/소스 화소 `(px & rd_mask) == rd_mask` → FRGD: 선 492, 사각형 584, BitBLT 763 · 773, PatBLT 849 · 859, 패턴 다각형 1014 · 1024, 사다리꼴 1093 · 1103 (t64res pixcntl11_rect · pixcntl11_line) | VRAM 산출 | 정확 계산 가능(«읽기 허용 평면이 전부 1 이면 1» 5347-5349). 이 칩의 PIX_CNTL 에는 모노 패턴 비트가 없다(bits5-0 예약 12388) |
| PIX_CNTL 11 + CLR-SRC 11 | | 5350-5351 «cannot also be the bitmap» | **해당 없음** — 우리는 소스를 0/1 로 바꿔 쓴다 701-702 | — | 정의 안 된 조합 |
| PIX_CNTL 11 지원 명령 |  | 6033-6036 (BitBLT), 6172-6175 (PatBLT), 6438-6440 (패턴 다각형) | **부분** — 사각형·선·BitBLT·PatBLT·패턴 다각형·패턴 사다리꼴(s3_accel.c · 584 · 763 · 849 · 1014 · 1093); SSV·폴리라인·단색 다각형은 PIX_CNTL=11 을 보지 않는다(438 · 935 · 665) (t64res pixcntl11_rect · pixcntl11_line) | VRAM 산출 | 스펙 예는 BitBLT·PatBLT·패턴 다각형뿐(6033-6036 · 6172-6175 · 6438-6440) |
| MULT_MISC2 DST-BASE | BEE8 D bits2-0 | 12421-12428 | **구현** — 1 MB 단위 바이트 오프셋 s3_accel.c (t64blt dstbase16 · dstbase_8, t64eng dstbase4_8 · supersede_8) | VRAM 산출 | 86Box 는 dest 가 픽셀 색인이라 ÷픽셀 바이트수가 맞다 — 우리는 바이트 주소라 나누지 않는다 |
| MULT_MISC2 SRC-BASE | BEE8 D bits6-4 | 12432-12439 | **구현** — s3_accel.c (t64blt srcbase16 · srcbase_8) | VRAM 산출 | |
| D 가 0 이 아니면 E 의 base 를 대체 | | 12427, 12438, 12471, 12480 | **구현** — 300-303 | VRAM 산출 | 3·4 MB 값은 Trio64 만; 우리는 3 비트(최대 7 MB) 다 받는다 — 4-7 은 스펙 정의 없음 |
| MULT_MISC DEST-BA/SRC-BA (21-20) | BEE8 E bits1-0, 3-2 | 12465-12481 | **구현** — s3_accel.c · 363 (t64blt dstba_e_8, t64eng srcba_e_8) | VRAM 산출 | |
| SLW RMW | BEE8 E bit6 | 12491-12498 | **해당 없음** — 타이밍 전용 | 관측 불가 | |
| SRC NE / ENB CMP (색 비교) | BEE8 E bit8 켜기, bit7 극성 | 12500-12518; 5245-5253; 5515-5517 | **구현** — bit7=0 → 같으면 갱신 안 함, 1 → 다르면 갱신 안 함 208-212; 모든 명령의 쓰기 앞 | VRAM 산출 | 비교 대상 = 믹스 **전** 소스(src_dat). ★스펙 내부 모순: 5245·5255 «new color(= 믹스 결과) 를 비교» vs 5251-5253·12502 «source color» vs 12183-12185·13911 «compared against the current bitmap color». 믹스 NEW 에서만 세 해석이 일치 → 정확 판정은 NEW 로 |
| MULT_MISC 기본값 E000H / MULT_MISC2 D000H | | 12458, 12416 | **해당 없음** — 데이터 비트는 0 (인덱스 니블만 다름) 2265-2267 | 되읽기 | |
| READ_SEL 쓰기 | BEE8 F bits2-0 (값은 0000-1010) | 12534-12562 | **구현** — 4 비트로 저장 1334-1335 | 되읽기 | ★스펙 내부 모순: 필드는 «bits 2-0»(12542, A.5 13993) 인데 값은 4 비트(12546-12556, 1010 까지). 13939 «bits 2-0 of BEE8H E» 는 F 의 오기 |
| RD_REG_DT 되읽기 0-6 (BEE8 0,1,2,3,4,A,E) | BEE8 R | 12255-12263, 12546-12552 | **구현** — 1688-1715 | 되읽기 | |
| RD_REG_DT 7 = 9AE8 (bits15-13 = 0) |  | 12553 | **구현** — CMD 상위 바이트의 bits15-13 만 지운다 s3_accel.c (t64eng rdsel7_hi) | 되읽기 | 86Box 는 두 마스크가 뒤바뀌어 있다(15-12 를 지움) |
| RD_REG_DT 8 = 42E8 (bits15-12 = 0) |  | 12554 | **구현** — SUBSYS_CNTL 상위 바이트의 bits15-12 를 지운다 s3_accel.c (t64eng rdsel8_hi) | 되읽기 | 86Box 는 15-13 만 지운다. 42E8 «읽기» 레지스터는 SUBSYS_STAT 인데 우리는 CNTL — 강제 0 필드(15-12 = GE-RST+예약)로 보아 CNTL 해석이 그럴듯하다(스펙 문구는 모호) |
| RD_REG_DT 9 = 46E8 · A = BEE8 D | | 12555-12556 | **구현** — 1700-1701, 1718-1719 | 되읽기 | |
| 읽을 때마다 인덱스 +1 | | 12261-12263, 12558 | **구현** — 상위 바이트 읽기에서 +1 1706-1707 | 되읽기 | 16 비트 읽기 = 한 번 증가 |
| BEE8 쓰기 파이프라인 | | 12265-12268 | **해당 없음** — 동기라 NOP 없이도 바로 읽힌다 (G1) | 되읽기 | |

### 8. PIX_TRANS (E2E8/E2EA) · 이미지 전송 데이터 경로

| 기능 | 레지스터 · 비트/값 | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| E2E8 포트 쓰기 = CPU→엔진 | E2E8 bits15-0 | 12574-12584; 5226-5228 | **구현** — 바이트 1350-1445, 워드 1454-1504, dword 1515-1570 | VRAM 산출 | |
| E2EA = 32 비트 연산의 상위 워드 | E2EA bits15-0 | 12588-12598 | **보류** — dword `OUT E2E8` 은 한 단위 s3a_write32; **워드 OUT E2EA 는 독립 단위로 실행**(하위와 합치지 않음) s3a_write16 s3_accel.c — 책은 E2EA 를 «an extension of E2E8H for 32-bit operations» 라고만 하고 워드 짝 규칙을 정하지 않는다 (t64res e2ea_pair SILENT) | VRAM 산출 | BUS=10 에서 E2E8·E2EA 워드 쌍을 dword 하나로 읽을지는 해석 — 판단 보류 |
| 32 비트 버스: 바이트 포트 경로가 CR53 bit3 을 요구 | E2E9, BUS=10 | 스펙 침묵(CR53_3 예약) | **해당 없음**(스펙 밖) — 1388-1398 | VRAM 산출 | G4 |
| 줄마다 새 전송 단위 (패딩 버림) | BUS 00/01/10 | 5683-5701, 5812-5825, 5916-5923; 11887-11888 | **구현** — 줄 끝에서 `if (cpu_input) return` 으로 남은 비트 버림 555-556, 742-743, 832-833 | VRAM 산출 | 정확 계산 가능 |
| 색 전송 개수 8 bpp | (W+3)/4·H dwords 등 | 5842-5846 | **구현** — 단위당 픽셀 수 = 폭/8 324-325 | VRAM 산출 | |
| 색 전송 개수 16 bpp | W·H words / (W+1)/2·H dwords; 8 비트 버스 금지 | 5848-5852 | **구현** — 324 | VRAM 산출 | 8 비트 버스 16 bpp → 우리는 0 픽셀/바이트(무동작) — 스펙 «Do not use» 라 해당 없음 |
| 색 전송 개수 32 bpp | 2W·H words / W·H dwords | 5854-5861 | **구현** — 워드 둘을 `dat_buf` 로 짝지어 한 픽셀 313-323 | VRAM 산출 | 상위 바이트는 패딩(5860-5861): 우리는 4 바이트를 그대로 쓴다 167 — 표시엔 무관 |
| 모노 전송 개수 | (W+7)/8·H bytes 등 | 5935-5945; 5677-5710 (선) | **구현** — 단위 = 8/16/32 마스크 비트 1356, 1373, 1393 | VRAM 산출 | |
| 모노 비트 순서 (바이트 안) | — | 스펙 침묵 (5647 패턴 예는 순서를 판정할 수 없다) | **해당 없음** — MSB 먼저(마스크 0x80/0x8000/0x80000000) 332-339 | VRAM 산출 | 86Box 유래 |
| 바이트 순서 | CMD bit12 | 11901-11903 | **구현** — §4 BYTE SWP 행 | VRAM 산출 | |
| 이미지 전송 뒤 CP (BUS=10) | CUR_X/CUR_Y | 11888-11889 «one pixel below the lower left hand corner»; 5951-5952 | **구현** — 사각형이 끝나면 CPU 입력이어도 CUR 갱신 s3_accel.c (t64blt img_cp32) | 되읽기(82E8/86E8) | 정확 판정 가능. CPU 없는 사각형은 «아래 줄 · 왼쪽 끝» 으로 맞게 갱신 557-560 |
| MMIO 이미지 창 A0000-A7FFF | 어느 주소든 | 5370-5374; 5499-5500 | **구현** — `off < 0x8000` → 이미지 경로 2011, 2053, 2084 | VRAM 산출 | |
| MMIO 이미지 바이트 쓰기 | | 5372-5373 «even word or doubleword addresses» | **해당 없음** — 받아서 8 비트 단위로(new MMIO) 또는 CMD[10:9] 로 해석 1960-1984 | — | 스펙 범위 밖 접근 |
| A7FFF 를 넘는 이미지 쓰기 | | 5374 «must not» | **해당 없음** — A8000+ 는 레지스터로 해석 | — | |
| CPU 로 읽기(화면→CPU) | WAIT YES «to or from» | 11882 · PIX_TRANS «Write Only» 12574 · PIX_TRANS_EXT «Write Only» 12588 | **해당 없음** — 이미지 포트가 쓰기 전용이라 이 칩에 읽기 경로가 없다; 이미지 창 읽기는 0 s3a_mmio_read8 s3_accel.c | 되읽기 | ★스펙 내부 모순: 11882 «to or from the CPU» ↔ 12574 · 12588 Write Only — 레지스터 쪽을 따랐다(t64res 도 같은 판단으로 건너뛴다).  우리 주석: Vision964+ 에서 cpu_dest 없음(86Box 유래) |
| 명령 끝 뒤 남는 데이터 | | 스펙 침묵 | **해당 없음** — `sy < 0` 이면 무시 505, 685 | VRAM 산출 | |

### 9. 명령별 동작

| 기능 | 레지스터 · 비트/값 | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| 선: 파라미터 의미 | AXSTP=2·MIN, DIASTP=2·(MIN−MAX), ERR, MAJ=MAX−1 | 11549-11551, 11616, 11661-11662, 5591-5626 | **구현**(저장·소비) 415-489 | VRAM 산출 | ★스펙 내부 모순: ERR_TERM 의 «−1» 조건 — 11661 «−1 if starting X < ending X» vs 5621-5624/5670-5673/6621-6624 «X 음의 방향이면 −1». 6620 «(MIN-MAX)» 는 2· 누락 |
| 선: 단계 판정식 | err ≥ ? → 대각 | 스펙은 판정식을 적지 않는다; 파라미터(2MIN−MAX, +2MIN, +2(MIN−MAX))는 고전 Bresenham(err ≥ 0 → 대각)과만 맞물린다 | **부분** — **`err >= MAJ_AXIS_PCNT`** 이면 대각 s3_accel.c | VRAM 산출 | ★편차 후보(스펙 «함의», 86Box 유래 vid_s3.c·9143). 예 (0,0)→(10,3): 고전 = y 0,0,1,1,1,{1 | 2},2,2,2,3 (x=0..9), 우리 = 0,0,0,0,1,1,1,2,2,2 — 동률 아닌 x=2,3,9 에서 갈린다. 수평·수직·45° 선은 두 식이 같다 |
| 선: 픽셀 개수 | MAJ_AXIS_PCNT+1 | 11717-11718 «number of pixels − 1»; 5618 «MAX − 1» | **구현** — `sy = maj` 부터 0 까지 419, 424, 447 | VRAM 산출 | ★스펙 모호: MAX−1 이면 x1..x2 중 MAX 픽셀 → 끝점이 이미 빠진다. 그러면 LAST POF(11839-11841)의 뜻이 겹친다 |
| 선: radial (8 방향 · 길이) | bit3=1, bits7-5, MAJ | 11864-11877, 11924-11925 | **구현** — 450-460 | VRAM 산출 | 정확 계산 가능 (0°=+X, 90°=−Y …) |
| 선: 텍스처 (CPU 마스크) | PIX_CNTL=10, bit8, bit1, BUS | 5637-5710 | **구현** — 마스크 비트 순 소비 443-444 | VRAM 산출 | 비트 순서 침묵(§8) |
| 선: 끝난 뒤 CP | CUR_X/Y = 현재 위치 | 11439-11440, 11489 | **구현** — 마지막 그린 픽셀 487-488 | 되읽기 | |
| 선: DRAW YES=0 | bit4 | 11859-11861 | **구현** — s3_accel.c (t64blt line_de0) | VRAM 산출 | |
| 사각형 채우기: 좌표·크기 | CUR = 모서리, MAJ=W−1, MIN=H−1 | 5723-5761; 11710-11711, 12290-12296 | **구현** — 491-564 | VRAM 산출 | 정확 계산 가능 (W·H 픽셀, 클립 포함 경계) |
| 사각형: 네 모서리 지정 | bit5/bit7 표 | 5753-5761 | **구현** — 방향대로 걸으며 같은 영역을 덮는다 539-552 | VRAM 산출 | 스펙 5755 «always fills left to right and top to bottom» — 단색 채우기 결과 픽셀은 같고, 걷는 순서(=CPU 데이터 순서·끝 CP)만 다를 수 있다 |
| 사각형: 끝난 뒤 CP | | 스펙 침묵(사각형 일반), 11888-11889 (BUS=10 이미지) | **구현**(CPU 없음) — 마지막 줄 다음 줄 · 시작 X 557-560 | 되읽기 | |
| 이미지 전송 through the plane | 사각형 + bit8 + CLR-SRC=CPU | 5775-5861 | **구현** — BYTE SWP 두 값 · 버스 폭별 개수 · 끝 CP (t64blt img_c8 · img_c16_swp0 · img_c32 · img_cp32); E2EA 워드 짝은 §8 보류 | VRAM 산출 · 되읽기 | 예제 5803 그대로(SWP=1, BUS=10) |
| 이미지 전송 across the plane | PIX_CNTL=10, bit1, FG/BG 믹스 | 5873-5959 | **구현** | VRAM 산출 | ★스펙 예 모순: 5884·5886-5887 «NEW … 0 → color index 0» vs 설정 5892-5895 (BKGD XOR, 색 0 → 0 비트 픽셀은 그대로). 단일 평면 쓰기법 5958-5959 (FG 0002 · BG 0001 · WRT_MASK) 정확 계산 가능 |
| BitBLT through the plane | CUR=소스, DEST=목적지, MAJ/MIN, CLR-SRC=11 | 5972-6013; 11531, 11600 | **구현** — 625-751; +X+Y 직복사 고속 경로 645-683 | VRAM 산출 | 정확 계산 가능 |
| BitBLT 겹침 (방향 비트) | bit5/bit7 + 시작 모서리 | 5986-6000 | **구현** — 감소 방향 720-736 | VRAM 산출 | 네 경우 정확 계산 가능(소프트웨어가 모서리를 고른다) |
| BitBLT across the plane (단색화) | PIX_CNTL=11, RD/WRT_MASK, bit1 | 6026-6110 | **구현** — 691-713 | VRAM 산출 | 6100-6110 (FG 0027·BG 0007·색 4/1 → 2 색 확장) 정확 계산 가능 |
| BitBLT: 끝난 뒤 레지스터 | | 스펙 침묵 | **해당 없음** — DESTX/DESTY 를 끝 위치로 갱신, CUR 는 그대로 677-678, 745-746 | 되읽기 | 86Box 유래 |
| PatBLT through the plane | CUR=패턴(8 정렬), DEST, CLR-SRC=11 | 6122-6153; 11940-11945 | **구현** — 753-841; 패턴 위상 = 목적지 & 7 767-768 | VRAM 산출 | «Each copy is aligned to an 8-pixel boundary» 6126-6127 → 정확 계산 가능. 패턴 X 가 8 정렬이 아니면 «should» (11944) — 판정 불가 |
| PatBLT across the plane | PIX_CNTL=11 | 6165-6211 | **구현** — 778-790 | VRAM 산출 | 6209-6211 (FG 27H · BG 7H) 정확 계산 가능 |
| PatBLT 소스·목적지 겹침 | | 6126 «must not overlap» | **해당 없음** | — | |
| Short Stroke Vectors | 9EE8 bits3-0 길이−1, bit4 그림/이동, bits7-5 방향, 상위 바이트 = 둘째 벡터 | 12017-12049; 6224-6257 | **구현** — 1132-1145, 1000-1010, 363-413 | VRAM 산출 · 되읽기 | 정확 계산 가능(LAST POF 제외 — 없음). radial(bit3=1) 일 때만 그린다 366 — 스펙 예 6246 도 bit3=1. 12047 «110=315°» 는 111 의 오기 |
| SSV 끝 CP | | 스펙 침묵 | **해당 없음** — 마지막 픽셀 위치 393-396 | 되읽기 | |
| Polyline / 2-point line | CUR=P1, DEST=P2, 반복 시 P2 만 | 6269-6299; 11533, 11602 | **구현** — 843-917 (끝점 제외, 다음 시작 = 끝점) | VRAM 산출 | Bresenham 은 «fixed in hardware» 6298 → 스펙만으로 픽셀 판정 불가(수평·수직·45° 만). 색은 FRGD_COLOR 고정 866 (스펙도 «must be FG» 6274-6275) |
| Polygon fill solid | CURXY/CURXY2 시작, STEP/STEP2 끝, 변별 갱신 | 6311-6418; 11436-11437, 11456-11458 | **구현** — 566-623, 기울기 224-251 (S11.20 고정소수점 — 86Box) | VRAM 산출 | 스팬 포함 규칙 침묵 → 정확 픽셀은 수평 윗변·수직 변 정도만. 노트 5 «각진 교점의 공통 픽셀은 안 그림» 6417-6418 — 판정 가능 후보 |
| Polygon 시작 y 동일 규칙 | | 6404-6405, 6413-6416 | **해당 없음** — 프로그래밍 규칙 | — | |
| Polygon fill pattern | + PAT_Y/PAT_X, 8 정렬 | 6429-6476 | **구현** — PAT_X/PAT_Y 원점 s3_accel.c (t64eng poly_pat · poly_pat_mono) | VRAM 산출 | |
| 4-point trapezoid solid/pattern |  | 6489-6582 | **구현** — s3_accel.c · 981-991 · 271-278 (t64eng trap4_solid · trap4_pat) | VRAM 산출 | |
| Bresenham trapezoid solid/pattern | ERR/ERR2, MAJ/MAJ2, STEP/STEP2, CMD2 | 6594-6699 | **구현** — s3_accel.c (모서리 Bresenham 285-308: err ≥ 0 → 대각) (t64eng trapb_solid · trapb_pat · mm_trapb); CPU 데이터 판 없음 1068 | VRAM 산출 | 6631 edge 2 «ERR_TERM» 은 ERR_TERM2 오기 |

### 10. MMIO 레지스터 매핑 (표 13-1 · §13.3)

| 기능 | 레지스터 · 비트/값 | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| 표준 MMIO: 포트 xxxx → A8000-AFFFF 의 Axxxx | 82E8-EAEA (표 13-1 왼쪽) | 5385-5387, 5391-5418 | **구현** — `off & 0x8000` → 포트 디스패치 2003, 2108 | 되읽기 · VRAM 산출 | 42E8/46E8/4AE8 는 A42E8… 이라 이미지 창에 걸린다 → 표 13-1 에도 없다(일치) |
| 표준 MMIO 16 비트 읽기·쓰기 | | 5386 | **구현** — 2049-2064, 2116-2130 | 되읽기 | |
| 표준 MMIO 32 비트 쓰기 | | 5386-5387 | **구현** — 바이트 넷으로 분해 2069-2078 | 되읽기 · VRAM 산출 | |
| packed: 쓰기 전용 | 8100-816A | 5420-5425 | **구현** — packed 영역 읽기는 미디코드 → 0xFF 1733 | 되읽기 | |
| ALT_CURXY 8100/8102 (Y 낮은 워드, X 높은 워드) | | 5396; 5465-5467 | **구현** — 1899-1900 | VRAM 산출 | |
| ALT_CURXY2 8104/8106 (Trio64) | | 5397 | **구현** — 1901-1902 | VRAM 산출 | |
| ALT_STEP 8108/810A | | 5398; 5620 | **구현** — 1903-1904 | VRAM 산출 | |
| ALT_STEP2 810C/810E (Trio64) | | 5399 | **구현** — 1905-1906 | VRAM 산출 | |
| ALT_ERR 8110 (ERR_TERM) | | 5400 | **구현** — 1907 | VRAM 산출 | |
| ALT_ERR 8112 (ERR_TERM2) |  | 5400 | **구현** — 8112 → 92EA s3_accel.c (t64blt mm_err2) | 되읽기(포트 92EA) | 86Box 유래 vid_s3.c |
| ALT_CMD 8118/811A (CMD, CMD2) |  | 5401; 6639-6641 | **구현** — dword 는 CMD2(811A)를 먼저 쓰고 CMD(8118)로 실행 s3_accel.c (t64eng mm_trapb) | VRAM 산출 | §4 CMD2 행 |
| SHORT_STROKE 811C | | 5402 | **구현** — 워드 통째 2042 | VRAM 산출 | |
| BKGD/FRGD_COLOR 8120/8124 · WRT/RD_MASK 8128/812C · COLOR_CMP 8130 | | 5403-5407 | **구현** — 각 +2 에 상위 반쪽 1912-1921 | 되읽기(포트) · VRAM 산출 | |
| ALT_MIX 8134/8136 (BKGD 낮은, FRGD 높은) | | 5408; 5656-5657 | **구현** — 1922-1923 | VRAM 산출 | |
| SCISSORS 8138/813A/813C/813E (T·L·B·R) | | 5409-5410 | **구현** — 1925-1928 | VRAM 산출 | 표 13-1 5409 «SCISSORS T. SCISSORS R … BEE8 1. BEE8 2» 는 L 의 오기 |
| PIX_CNTL/MULT_MISC2 8140/8142 | | 5411 | **구현** — 1929-1930 | VRAM 산출 | |
| MULT_MISC / READ_SEL 8144 |  | 5412 (주소 하나에 둘) | **구현** — MULT_MISC 는 8144, READ_SEL 은 8146 — 8146 압축 쓰기가 `multifunc[0xf]` 에 쓰고 BEE8 인덱스 F 처럼 되읽기 선택자(read_sel_reg)를 바꾼다 s3_accel.c (포트 경로 BEE8 F 1492-1495) (t64res rdsel_8146) | 되읽기 | 표 13-1 이 READ_SEL 위치를 8144 하나로 적어 모호(8146 이 자연스러운 해석) |
| ALT_PCNT 8148/814A (MIN 낮은, MAJ 높은) | | 5413; 5747 | **구현** — 1933-1935 | VRAM 산출 | |
| MAJ_AXIS_PCNT2 814C (Trio64) | | 5414 | **구현** — 1936 | 되읽기(포트) | |
| ALT_PAT 8168/816A (Trio64) |  | 5416 | **구현** — 8168/816A → EAE8/EAEA s3_accel.c → 1276-1279 (t64eng mm_pat) | VRAM 산출 | G5 |
| packed 영역의 표에 없는 자리 (8114-8116, 814E-8166, 816C-816E) | | 표 13-1 에 없음 | **해당 없음** — 일부는 86Box 의 Vision 계열 항목(D2E8 · E6E8 · EEE8)으로 보내져 버려진다 1941-1949 | — | |
| 8504/850C/83B0-83DF 디코드 | | 이 데이터북에 없음 | **해당 없음**(스펙 밖) — 2013-2033, 2087-2092, 2103-2105 | — | ViRGE/Trio64V+ 의 MMIO 판. Trio64 에서는 정의 없음 |
| new MMIO 창 (선형+16 MB) |  | 이 데이터북에 없음 (CR53_3 예약 10617) | **해당 없음**(스펙 밖) — Trio64 에선 열지 않는다 vbe.c; 엔진 해석기는 b3 을 읽는다 s3_accel.c (G4) | — | G4 |

### 요약

#### 상태별 개수 (위 표의 행 기준, `**…**` 첫 토큰으로 셈)

| 상태 | 행 수 |
|---|---|
| 구현 | 154 |
| 부분 | 5 |
| 없음 | 0 |
| 해당 없음 | 34 |
| 보류 | 5 |
| 합계 | 198 |

- 구현 행의 중심: **16 믹스 전부, 4 색 소스, 클립(안쪽·바깥 — 전 명령), 사각형·BitBLT·PatBLT·SSV·radial 선, Trio64 명령(사다리꼴·폴리라인·다각형·PAT_Y/X), PIX_CNTL 세 모드, 색 비교, 32 bpp 워드 짝짓기, 인터럽트 상태·GE-RST, SR9 MMIO 전용, 표준·packed MMIO 대부분.**
- 남은 «부분» 5 · «보류» 5 는 맨 끝 절에 있다.  CPU 로 읽기는 PIX_TRANS 가 Write Only 라 「해당 없음」.

#### 남은 갭 — 게스트 영향 순

1. **선 판정식 `err >= MAJ_AXIS_PCNT` (86Box 유래).** 스펙 파라미터(5618-5624)를 그대로 쓰는 드라이버는 기울어진 선이 이상선에서 한 픽셀씩 벗어날 수 있다 — Windows GDI 선·도형 외곽선 경로. 수평·수직·45° 는 같아서 눈에 덜 띈다. 판정식이 스펙에 없어 86Box 대조로도 스펙으로도 못 잡는다(사다리꼴 모서리는 err ≥ 0).
2. **CLR-SRC 11 · PIX_CNTL 11 의 일부 명령 미지원 · 4 bpp ENH PL 형식 없음.** 영향 낮음.

#### 스펙만으로 정확한 기대 픽셀을 계산할 수 있는 곳

- **16 믹스 진리표** (12233-12240) × **4 색 소스** (12245-12249) — 각 믹스를 D=0xAA·S=0xCC 로 한 번씩.
- **WRT_MASK** 비트 단위 갱신 (12131-12133), **RD_MASK** 와 PIX_CNTL=11 의 «읽기 허용 평면 전부 1 → FG» (5346-5349, 6030-6032).
- **사각형 채우기**: 좌표·W−1/H−1 (5743-5749), 네 모서리 지정 (5753-5761) — 단색이면 어느 모서리든 같은 픽셀 집합.
- **클립 포함 경계** T/L/B/R (12307, 12323, 12347, 12363) — 사각형 하나를 네 변에 걸쳐 그려 경계 픽셀 유무. EXT CLIP=1 은 바깥만 (12487-12489).
- **색 비교** ENB/SRC NE 두 극성 (12500-12518) — 믹스 NEW 로(비교 대상 해석이 갈리지 않게).
- **BitBLT** 겹침 네 경우 (5986-6000), across-the-plane 2 색 확장 (6100-6110).
- **PatBLT** 8 정렬 위상 (6126-6127) — 목적지 x·y 가 8 의 배수가 아닌 경우 포함.
- **단색 확장 (CPU 마스크)**: FG/BG 선택과 줄 패딩 규칙 (5916-5945) — 비트 순서는 MSB 먼저로 «가정» 해야 한다(침묵).
- **SSV** 8 방향·길이−1·그림/이동·바이트 순서 (12032-12049, 6246-6253).
- **radial 선** 8 방향 (11868-11877); **Bresenham 선**은 «고전 판정식(err ≥ 0)» 을 가정할 때만 — 예 (0,0)→(10,3) 기대 y = 0,0,1,1,1,{1|2},2,2,2,3 (우리 판정식은 다르다 — 위 갭 1).
- **DRAW YES=0** → VRAM 불변 (11859-11861); **NOP** → 무동작.
- **DST-BASE** 16 bpp·BA=1 사각형 (0,0) → 바이트 0x100000 (12421-12428).
- **이미지 전송 개수** 전 조합 (5836-5861, 5942-5945) 과 BUS=10 뒤 CP «왼쪽 아래 한 줄 밑» (11888-11889).
- 상태: idle 에서 GP_STAT = 0x0400 (bits7-0=0, bit9=0, bit10=1, bits15-11=0) (11755-11816).
- 되읽기: READ_SEL 7 → CMD bits15-13 만 0, 8 → bits15-12 만 0 (12553-12554); 인덱스 자동 증가 (12558).

#### 스펙이 정확한 픽셀을 주지 않는 곳 (테스트가 스펙만으로 판정 불가)

- 선의 **단계 판정식**(적혀 있지 않다), 마지막 픽셀이 MAJ=MAX−1 로 빠지는지 LAST POF 로 빠지는지(11717 · 5618 · 11839).
- **Polyline** 내부 Bresenham(«fixed in hardware» 6298), **다각형·사다리꼴 스팬 포함 규칙**(노트 6402-6418 은 방향만).
- **모노 비트 순서**(바이트 안 MSB/LSB), 32 비트 단위에서 BYTE SWP 의 뜻, 9AE8 바이트 하나 쓰기, 명령 뒤 남는 데이터.
- 사각형·선에서 CLR-SRC=11(표시 메모리), PIX_CNTL=11 + CLR-SRC=11, 두 믹스가 다 CPU 일 때의 PIX_CNTL=10 (5342-5343, 5350-5351 은 «cannot» 만).
- 예약값: CMD-TYPE 1000/1010/1110/1111, BUS SIZE 11(Trio64), CR50 10, CR50 피치 101/111, PIX_CNTL 01, base 4-7.
- 색 비교가 믹스 전 소스인지 믹스 결과인지 대상 화소인지(아래 모순) — NEW 이외 믹스.
- 8/16 bpp 에서 색 레지스터 상위 비트 처리, 좌표 12 비트 감김, VRAM 감김.
- GP_STAT HDW BSY 가 CPU 데이터를 기다리는 동안 계속 1 인지; 예약 비트 읽기값(11254).

#### 스펙 내부 모순·오기 (양쪽 줄 번호)

- **DRWG-DIR bit6 뜻**: 5599(괄호가 반대) · 5784 · 5977 · 6130 («bit 6 = 1 → X major») vs 표 11868-11877 · 5754 («X major = bit6 0») · 예제 이진값 5749/5803/6013.
- **ERR_TERM −1 조건**: 11661-11662 · 11693-11694 (시작 X < 끝 X 이면 −1) vs 5621-5624 · 5670-5673 · 6621-6624 (X 음의 방향이면 −1). 6620 «(MIN-MAX)» 는 2· 누락.
- **색 비교 대상**: 5245 · 5255 (new color = 믹스 결과) vs 5251-5253 · 12502 (source) vs 12183-12185 · 13911 (current bitmap color).
- **4AE8 bit2 극성**: 4979 (0 = 4 bpp) vs 11397-11399 · 4985 (1 = 4 bpp).
- **CMD bit11**: 11899 (CMD 3) vs A.5 13890 (Reserved).
- **BUS SIZE 11 범위**: 11890 (Trio32 8/16/32 bpp) vs 5953 (Trio32 8/16/24 bpp) vs 5945 (Trio32 only).
- **MMIO 32 비트**: 5386-5387 (MMIO 는 BEE8 E bit9=1 일 때만 32 비트 쓰기) vs 12525-12526 (bit9 는 MMIO 에 don't care).
- **레지스터 폭**: 13769 («byte or word-addressed») vs 12077 등 32 비트 레지스터.
- **B6E8/BAE8 R/W**: 12205 (R/W) vs 13913 · 13934 (W).
- **READ_SEL 필드 폭**: 12542 · 13993 (bits 2-0) vs 12546-12556 (4 비트 값 1010 까지); 13939 «BEE8H E» (→ F).
- **across-the-plane 예**: 5884 · 5886-5887 («NEW», 0 → 색 0) vs 5892-5895 (BKGD XOR).
- **SSV 표**: 12047 «110 = 315°» (→ 111).
- **표 13-1**: 5409 «SCISSORS T, SCISSORS R … BEE8 1, BEE8 2» (→ L); 5412 MULT_MISC·READ_SEL 이 주소 하나(8144).
- **주소 오기**: 5347 «Read Mask register (AAE8H)» (→ AEE8); 5374 «98E8H» (→ 9AE8); 5442 «(B2E8H and B6E8H)» (→ 82E8/86E8); 5561 · 5563 «bits 4-0 = 00111b/00101b» (bit4 예약 12243); 12080 등 «upper and lower doublewords» (→ words).
- **명령 이진값 오기**: 6370 · 6455 (17 자리); 6564 4-point 패턴(색) 이 1011(다각형 패턴) — 6582 의 1100 과 다름; 6679 Bresenham 패턴(색)에 bit1 이 켜져 있다(주석은 없음, 6698 단색판과 같음); 6359 «segment 2 of right side» (→ left, 표 13-2 6395); 6631 edge 2 «ERR_TERM» (→ ERR_TERM2).
- **CR40 게이트 범위**: §18 머리 11251-11252 · A.5 13768-13770 (42E8·4AE8 포함 전부) — 우리와 86Box 는 0x8000 미만을 열어 둔다(G3) — 모순은 아니고 스펙 대 구현 차이.
- **PAT_Y/PAT_X 소속**: 데이터북은 Trio64 레지스터(12602-12642, 표 13-1 5416) — 우리 주석(1937-1940, 2172-2175)의 «Vision868/968 전용» 과 어긋난다(구현 쪽 오류 후보).

---

## 남은 없음·부분·보류

한 줄 = 기능 · 레지스터 · 스펙 줄 · 빠진 것.  상태 앞 표기 = 【없음】/【부분】/【보류】.  상세·file:line 은 각 행.

### 파트 A

**§1 일반 레지스터**
- 【부분】 DCLK 선택 · MISC b3-2 · 6874-6881 · 10 = Reserved 를 PLL 로 읽음(86Box 계보)
- 【부분】 상위 64K 페이지 선택 · MISC b5 · 6885-6887 · 저장만 — 홀짝 페이지 효과 없음(어느 주소 비트인지 책도 침묵)
- 【부분】 HSYNC/VSYNC 극성 · MISC b6/b7 · 6889-6895 · 저장만(관측 불가)
- 【부분】 Feature Control VSYNC OR DE · 3?A W b3 · 6899-6916 · 저장만
- 【부분】 비디오 피드백 · 3?A R b5-4 · 6988-6992 · Enhanced 모드는 토글 — AR12 MUX/색 출력 미반영(텍스트·16 색 평면·모드 13h 는 반영)
- 【부분】 3C3 · 3C3 · 11014-11018 · CR65 b2 = 0 에서 스펙에 없는 VGA Enable 을 저장·되읽기

**§2 시퀀서**
- 【부분】 시리얼라이저 2/4 문자마다 로드 · SR1 b2/b4 · 7099-7109 · 그래픽 인덱스 경로만 — 텍스트 경로 미적용

**§3 CRTC**
- 【부분】 수평 표시 끝 · CR1 (+CR5D b1) · 7875-7889 · CR43 b7 은 폭 계산에 없음 (CR5D b1 은 반영 — t64scn cr5d_b1_width SILENT, 2304 px > 우리 표면 1600 px)
- 【부분】 디스플레이 인에이블 스큐 · CR3 b6-5 · 7940-7951 · 저장만(그림 위치는 책도 침묵 — vgastd SILENT)
- 【부분】 수평 동기 · CR4/CR5 (+CR5D b4/b5) · 7965-8013 · 저장만(HSYNC 미계산)
- 【부분】 논리 화면 폭 · CR13 + CR51 · 8360-8389 · CR31 b3 doubleword 강제가 레거시 line_offset 에 없음
- 【부분】 4문자마다 카운트 · CR14 b5 · 8409-8413 · 텍스트 경로 미적용
- 【부분】 수직 총계 2배 · CR17 b2 · 8498-8514 · 타이밍만 ×2 — 렌더러 줄 수는 그대로
- 【부분】 워드 모드 카운트 /2 · CR17 b3 · 8516-8520 · 텍스트 경로 미적용
- 【부분】 인터레이스 귀선 시작 · CR3C · 10144-10157 · 저장만

**§4-§5 그래픽스 · 속성**
- 【부분】 홀짝 체인 · GR6 b1 · 8940-8945 · 저장만
- 【부분】 테두리 색 · AR11 · 9189-9201 · «8-bit PA modes (CR67_4 = 0)» 조건 없음
- 【부분】 비디오 테스트 선택 · AR12 b5-4 · 9233-9242 · Enhanced 모드에서 3DA b5-4 가 MUX 를 따르지 않음 (모드 13h 는 반영)

**§6 칩 ID · 잠금**
- 【부분】 VGA 256K 랩 · CR32 b6 · 9767-9776 · CPU 접근 랩 없음(스캔아웃만)
- 【부분】 CR37 스트랩 · CR37 · 9988-10018 · init E5 의 b1=0 / b3=0 이 스펙상 테스트 모드

**§7 뱅킹 · 선형 창 · MMIO**
- 【부분】 향상 모드 메모리 매핑 · CR31 b3 · 9707-9713 · doubleword 강제가 레거시 line_offset 에 없음
- 【부분】 쓰기-비트 단위 허용 · CR53 b0 · 10613-10615 · 저장만

**§8-§10 커서 · 색 모드 · 클럭**
- 【부분】 모드 9/10 · CR67 0011/0101 · 11092-11093 · 예약 0010/0100 수용, 폭 절반·클럭 ×2 는 86Box 계보
- 【부분】 모드 12 · CR67 0111 · 11094 · Trio32 전용 값을 24bpp 로 그림
- 【부분】 엔진 픽셀 길이 · CR50 b5-4 · 10511-10519 · 예약 10 을 24bpp 로 씀
- 【부분】 전원 기본값 · SR10-SR13 · 7436-7462 · SR10/SR11 MCLK 45 MHz 전원값 없음
- 【부분】 MCLK PLL 값 · SR10/SR11 · 7431-7472 · 저장만(관측 불가)
- 【부분】 DPMS · SRD b7-4 · 7407-7427 · 저장만 — 화면 끔 미모델

**§11-§13 시스템 제어 · PCI · 문맥**
- 【부분】 전원 투입 스트랩 · PD[23:0] → CR36/37/68 · 2134-2253 · CR37 b1/b3 테스트 모드 값, CR68 없음
- 【부분】 Green PC · SR8 · SRD · 4094-4110 · SRD 저장만

**보류**
- 【보류】 VGA 텍스트+향상 동시 · CR3A b3 · 10088-10092 · 대상 영역(top 32/64 KB)과 «address bit 13» 이 무엇의 비트인지 책이 정하지 않는다 (t64res cr3a_b3_* SILENT)
- 【보류】 Command 기본값 · PCI 04h · 12719 · 전원값 0003 (스펙 0000H) — 0 이면 펌웨어 전 레거시 VGA 디코드가 꺼진다
- 【보류】 수직 블랭크 끝 · CR16 · 8449-8465 · 테두리 기하가 7비트(스캔아웃 블랭크는 8비트) — 책 모순(8461 «least significant 8 bits» ↔ 8465 «maximum … 63 scan line units»)이라 테두리를 넓힐 기준이 없다

### 파트 B

- 【보류 — Win95 Trio64 HW 커서 경로와 엮일 수 있음】 ENB EHFC · 4AE8 b0 · 11391-11393 · 표시 경로 선택(VGA ↔ Enhanced)에 안 쓰임
- 【부분】 ENH PL · 4AE8 b2 · 11397-11401 · 4 bpp 픽셀 형식 없음(피치 선택만)
- 【보류 — 앱에서 문제가 나면 후보】 GE BSY INT 상태 · 42E8 R b1 · 11277-11279 · 세우는 코드 없음(언제 서는지 스펙 침묵)
- 【보류 — Win95 Trio64 HW 커서 경로와 엮일 수 있음】 HDW BSY · 9AE8 R b9 · 11791-11793 · CPU 데이터를 기다리는 선 등 사각형·BLT 밖의 명령은 명령 직후 한 번의 읽기만 1(사각형·BitBLT·PatBLT 는 끝까지 1)
- 【부분】 0001 Draw Line · CMD · 11922-11925 · 단계 판정식(§9 아래 줄)
- 【부분】 CLR-SRC 11 · 믹스 b6-5 · 12249 · SSV·선·사각형·단색 다각형은 0 (스펙상 의미 없음 쪽은 침묵)
- 【부분】 PIX_CNTL 11 지원 명령 · BEE8 A b7-6 · 6033-6440 · SSV·폴리라인·단색 다각형은 PIX_CNTL=11 을 안 봄
- 【부분】 선: 단계 판정식 · CMD 0001 · 5591-5626 (함의) · `err >= MAJ_AXIS_PCNT` (86Box 유래 — 고전 err ≥ 0 과 갈림; 사다리꼴 모서리는 err ≥ 0)
- 【보류】 Enhanced 레지스터 접근 게이트 · CR40 b0 · 11251-11252 · 42E8/46E8/4AE8 는 CR40 과 무관하게 응답 (G3) — 범위 판단 보류
- 【보류】 E2EA 상위 워드 · E2EA · 12588-12598 · 워드 OUT E2EA 가 독립 단위 — 책이 워드 짝 규칙을 정하지 않는다 (t64res e2ea_pair SILENT)
