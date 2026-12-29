# CL-GD5446 스펙 적합성 카탈로그

> 비디오 카드 세 장(ViRGE/DX · Cirrus GD5446 · Trio64)의 모든 기능을 스펙으로 판정하는 게스트 테스트로 닫는
> 카탈로그의 Cirrus 판이다([CONFORMANCE-VIRGE-DX.md](CONFORMANCE-VIRGE-DX.md) 와 같은 규칙).  행 = 스펙 기능 하나 →
> 우리 구현(파일 · 함수 · 상태) → 판정하는 스위트 행.  «남은 것» 목록은 맨 끝 절.

## 판정 규칙

- **판정자 = 스펙에서 계산한 기대값.**  스펙 = `docs/ref/datasheets/Cirrus-CL-GD5446-TRM.txt`
  (CL-GD5446 Technical Reference Manual, 1996-11; 받는 곳은 그 폴더 README).  줄 번호는 이 txt 기준.
- 확장 장(5-9 장)과 상속된 IBM-VGA 호환 페이지(4 장)가 갈리면 **확장 장이 이긴다**.
- **86Box 는 판정자가 아니다.**  우리 Cirrus 는 대부분 86Box `vid_cl54xx.c` 포팅이라 86Box 와의
  일치는 독립 증거가 아니다.  QEMU `cirrus_vga.c` 는 다른 계보지만 스펙과 다른 곳이 있다
  (ROP 0x90/0xDA — 부 B §5).
- **리비전**: 우리 기계는 Revision A 모양이다(BAR0 16 MB · PCI14 없음).  Rev B 전용 행은 «해당 없음».
- 행 상태: 구현 · 부분(빠진 것 한 줄; «저장만» = 되읽기만) · 없음 · 해당 없음 · 보류(시도했거나 실측으로 정한 의도적 편차 —
  사용자 판단 대기).

## 총계

| 부 | 범위 | 행 | 구현 | 부분 | 없음 | 해당 없음 | 보류 |
|---|---|---|---|---|---|---|---|
| A | VGA 표준 · 확장 SR/GR/CR · HDR · 클럭 · 커서 · 뱅킹/선형 창 · PCI | 192 | 140 | 24 | 0 | 20 | 8 |
| B | BitBLT 엔진 | 138 | 104 | 9 | 0 | 25 | 0 |
| C | 비디오 창 · 키잉 · 비디오 어퍼처 · V-Port 캡처 | 92 | 45 | 10 | 3 | 31 | 3 |

V-Port 캡처 C61-C72 12 행은 사용자 결정으로 «해당 없음 (V-Port 입력 장치 없음)» — 디코더를 안 꽂은 실기와 같은 상태다.

## 스위트

게스트 테스트 소스는 `tools/tests/device/` 에 있다.  행 id 는 각 카탈로그 행의 «우리 구현» 칸에 달려 있다.

| 스위트 | 판정 대상 |
|---|---|
| `cl46rb` (+ `cl46rb_tab.h`) | 되읽기 — 파트 A 레지스터 목록 + BitBLT 레지스터 |
| `cl46blt` | BitBLT 정확 픽셀 (ROP · 색 확장 · 색 키 · 클립) |
| `cl46bx` | BitBLT 확장 (이중 버퍼 · AutoStart 대기열 · A0000 시스템 소스 · GR2F[6:5] · 패턴 캐시) |
| `cl46ovl` | 비디오 창 (파트 C) |
| `cl46scn` | 스캔아웃 · 제어 (HDR · GRE · 수직 귀선 래치 · VCLK · MCLK) |
| `cl46irq` | 인터럽트 핀 (GR17[2] · CR3F[5] · CR11 → INTA) |
| `vgastd` | 표준 VGA (세 카드 공용) |
| `cl46res` · `cl46res-open` | 잔여 행 (실 BIOS · 열린 BIOS 두 축) |
| `cl46vap` | 비디오 애퍼처 (YUV12 · 데시메이션) · 선형 창 게이트 |

★`cl46rb` SR6 는 의도적 편차(잠김 되읽기 0Fh, 스펙 FFh): TRM 대로 FFh 를 답하면 Win95 Cirrus 드라이버(실 BIOS · SeaBIOS 둘 다)가
«디스플레이 어댑터가 올바로 구성되지 않았습니다» 로, Win3.1 실 ROM CLMODE 가 모드 거절로 끝난다 — 그래서 FAIL 1 행이 남는다.

---

## Cirrus Logic CL-GD5446 기능 카탈로그 — 파트 A (VGA 표준 · 확장 SR/GR/CR · HDR · 클럭 · 커서 · 뱅킹/선형 창 · PCI 구성)

> 범위 밖(파트 B/C): BitBLT 엔진(GR20-GR35 · §5 · §9.4 · MMIO 블록의 동작), 비디오 창/캡처(CR31-CR3F · CR50-CR5E · GR1C-GR1F · §6 · §9.5-9.6).

### 총계 (이 파트)

| 절 | 범위 | 행 | 구현 | 부분 | 없음 | 해당 없음 | 보류 |
|---|---|---|---|---|---|---|---|
| 1 | 일반 레지스터 (MISC · FC · ISR0/1 · 3C3/46E8/102/94) | 15 | 9 | 4 | 0 | 2 | 0 |
| 2 | 시퀀서 SR0-SR4 · 인덱스 | 11 | 9 | 2 | 0 | 0 | 0 |
| 3 | CRTC 표준 CR0-CR18 · CR22/24/26 | 31 | 25 | 5 | 0 | 0 | 1 |
| 4 | 그래픽스 컨트롤러 GR0-GR8 | 12 | 11 | 1 | 0 | 0 | 0 |
| 5 | 속성 컨트롤러 · RAMDAC · HDR 접근 | 19 | 18 | 1 | 0 | 0 | 0 |
| 6 | 확장 시퀀서 SR5-SRA · SRF · SR14-SR1A · 인덱스 >1F | 14 | 4 | 4 | 0 | 5 | 1 |
| 7 | 클럭 (MISC 3:2 · SRB-SRE · SR1B-SR1E · SR1F) | 6 | 4 | 0 | 0 | 2 | 0 |
| 8 | 하드웨어 커서 (SR10-SR13 · 확장 LUT) | 8 | 7 | 1 | 0 | 0 | 0 |
| 9 | 뱅킹 · 확장 쓰기 · 선형 창 · 어퍼처 (GR9-GRB · GR0/1 · GR10-15 · SR7 b7-4 · SR17) | 15 | 10 | 1 | 0 | 1 | 3 |
| 10 | 확장 CRTC (CR19-CR1D · CR25 · CR27) | 18 | 9 | 3 | 0 | 4 | 2 |
| 11 | 색 깊이 · 픽셀 모드 디코드 (HDR · SR7[3:0]) | 10 | 9 | 1 | 0 | 0 | 0 |
| 12 | 확장 GR (GRC-GRE · GR16-GR1B) · DPMS · DDC | 11 | 9 | 0 | 0 | 2 | 0 |
| 13 | PCI 구성 공간 · 문맥 기능 (인터럽트 · 식별 · BIOS ROM) | 22 | 16 | 1 | 0 | 4 | 1 |
| **계** | | **192** | **140** | **24** | **0** | **20** | **8** |

(묶인 행은 가장 약한 비트로 셌다.  요약 절의 표와 같은 수다.)

## 판정 규칙 (이 파트에 걸리는 것만)

- 판정자 = **CL-GD5446 Technical Reference Manual (Cirrus Logic, 1996-11)** `docs/ref/datasheets/Cirrus-CL-GD5446-TRM.txt`.  아래 "txt 줄" 은 그 파일의 줄 번호다.
- ★**표준 VGA 호환 페이지(§4)와 확장 장(§5-§9)이 다르면 확장 장이 이긴다.**  실례: CRX 인덱스 폭 — §4.20 은 "[5:0]"(5397) 이지만 CR50-CR5E 캡처 레지스터(9227-9816)가 존재하므로 7비트가 정본.  같은 식으로 GR5 b2 는 §4.55 에서 "Reserved"(7074)이지만 GRB 가 "GR5[2] Enabled: Extended Write modes 4 and 5"(11690)라 재정의한다.
- 대상 구현 = `vs.cirrus.active` 판 (CR27=0xB8, PCI 1013:00B8).  경로는 모두 `src/guest/vga/` 기준(달리 적은 것 제외).
- ★**리비전 전제**: TRM 은 리비전 A/B 를 같이 적는다.  우리 BAR0 는 16 MB (vga_device.c → 쓰기 마스크 0xFF000000), PCI14/18/2C 는 0 이다 — 이것은 **리비전 A, CF3=1(VGA 재배치·GPIO 끔) 구성**의 모습이다(10181, 10241, 13134).  리비전 B 전용 항목(32 MB BAR0 · PCI14 4K MMIO · PCI18 · PCI2C)은 "리비전 B 기준으로는 없음" 으로 표시한다.
- ★**PCI 전용 칩**: 3C3/46E8/102/94 의 수면(sleep) 레지스터는 "VESA VL-Bus 에서만, PCI 로 구성되면 접근 불가"(4488-4492, 4569-4570, 4609-4610)다.
- **86Box 계보**: 우리 Cirrus 계층은 대부분 86Box `vid_cl54xx.c` 의 포팅이다(cirrus_gd54xx.c 머리말, 각 함수 주석).  86Box 와의 일치는 독립 증거가 아니다 — 비고에 "86Box 계보" 로 표시하고, 스펙과 갈리는 곳은 "스펙과 상충" 으로 적는다.  일부 규칙은 QEMU/Bochs 계보다(그것도 표시).
- 상태: **구현**(그 필드의 스펙 의미를 수행하는 코드를 확인함) · **부분**(빠진 것 한 줄; «저장만» = 되읽기는 되나 동작 없음) · **없음** · **해당 없음**(핀/전기/DRAM 타이밍/외부 버스처럼 에뮬레이터에서 의미 없음).
- 검증 채널: 되읽기 · 스캔아웃 · 타이밍 · 부작용 · 관측 불가.
- 스펙이 의미를 주지 않는 곳은 "스펙 침묵" 으로 적고 의미를 지어내지 않는다.

---

### 1. 일반 레지스터 (MISC · Feature · Input Status · 3C3/46E8/102/94)

| 기능 | 레지스터 (포트/인덱스 · 비트) | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| I/O 주소 선택 (3Bx/3Dx) | 3C2 W / 3CC R · b0 | §4.5 4735-4742 · 9.2.1.1 12822-12823 | vga_regs.c (읽기 필터 → 0xFF), 2027-2032 (쓰기 필터), 2113, 되읽기 1736 · 구현 | 되읽기 · 부작용 (반대편 포트 0xFF/무시) | |
| 디스플레이 메모리 응답 허용 | 3C2/3CC · b1 | §4.5 4731-4733 | vga_regs.c 저장 — 바뀌면 EPT·선형 창을 다시 정한다(2415), 1970 되읽기; vga_dispmem_on vga_device.c = 메모리 디코드(PCI04 b1) ∧ MISC b1 ∧ ¬GRE[4] 를 A0000 창 판정 vga_mem.c · EPT 직결 1113 · Cirrus 쓰기/읽기 cirrus_gd54xx.c · 319 · 381 · 창 트랩 789 · 선형 창 매핑 vbe.c 이 본다 — 레지스터(MMIO) 창은 표시 메모리가 아니라 제외 · 구현 — vgastd misc_b1_a0000 · cl46vap misc_b1_lfb | 부작용 (b1=0 에서 A0000 · LFB 무응답) | GRE[4] 도 이 비트를 가리킨다(11821-11822).  응답하지 않을 때의 읽기값은 스펙 침묵(우리 0xFF) |
| VCLK 선택 | 3C2/3CC · b3-2 | §4.5 4707-4729 · §9.9.1.2 15807-15826 | vga_regs.c, vga_dot_clock vga_regs.c → cirrus_vclk_hz(sel) 500-524 · 구현 (§7 참조) | 타이밍 (3DA 주기) · 되읽기 | 10 = VCLK2 41.165 MHz 도 PLL 로 디코드 — S3 와 다름.  EDCLK# 핀 분기(4722-4726)는 해당 없음 |
| 예약 | 3C2 · b4 | 4652, 4705 | 되읽기 0 (vga_regs.c 에 b4 없음) · 구현 | 되읽기 | |
| 페이지 선택 (홀짝 모드) | 3C2/3CC · b5 | 4698-4703 | vga_regs.c 저장, 1972 되읽기, 주소 디코드(svga_core.c · vga_mem.c)에 소비자 없음 · 부분(저장만) — vgastd misc_b5_chain · misc_b5_chain4 (Chain/Chain-4 에서 무시) 통과, 효과 자체는 misc_b5_page · misc_b5_m12 SILENT (스펙 모순) | 부작용 (모드 6/D/E/11/12) | 스펙: Chain/Chain-4 이면 무시.  괄호(SR4[2]=1)와 SR4 b2 정의(5353)가 반대이고 열거된 모드는 홀짝 모드가 아니다 — 효과는 판정 불가 |
| HSYNC/VSYNC 극성 | 3C2/3CC · b6, b7 | 4663-4683 | vga_regs.c 저장, 1973-1974 되읽기 · 부분(저장만) | 되읽기 (극성 자체는 관측 불가) | GRE[2:1] 정적 동기의 레벨도 이 비트(11858-11866) |
| Feature Control VSYNC OR DE | 3?A W / 3CA R · b3 | §4.6 4753-4775 | vga_regs.c (`& 0x08` 저장), 1965 되읽기 · 부분(되읽기만: 핀 효과는 관측 불가) | 되읽기 | 표 9-1 은 3CA 를 "FEAT Readback"(12811) 이라 부른다 — 기능은 FC 되읽기(4754) |
| VGA 인터럽트 대기 | 3C2 R (FEAT) · b7 | §4.7 4805-4808 · §9.13 16176-16190 | 수직 귀선 래치 s3v_vint_pending — vint_card 가 GD5446 포함 (vbe.c), 프레임마다 CR11 b4 로 무장된 래치가 선다(1266-1277), 3C2 b7 = s3v_isr0_bit7 (1251-1255, vga_regs.c) · 구현 — cl46scn irq_sets · irq_holds · irq_clear_write · irq_b4_0_clear | 되읽기 · 부작용 (IRQ) | CR11 b4/b5 · GR17 b2 · PCI3C 와 한 묶음 (§13) |
| DAC 감지 (모니터) | 3C2 R · b4 | 4812-4813 | vga_regs.c (팔레트 0 의 R+G+B ≥ 0x4E → 0, 아니면 0x10) · 구현 | 되읽기 (DAC 0 번 값 바꿔 가며) | 스펙은 "BIOS 가 쓰는 감지 비트" 라고만 한다 — 비교기 수치·임계값은 스펙 침묵, 0x4E 는 86Box 계보 |
| 디스플레이 비활성 (H/V 블랭크) | 3?A R (STAT) · b0 | §4.8 4869-4870 | vga_regs.c — 수직 쪽은 표시 끝(CR12) ~ vtotal, 수평 쪽은 hblank 창 · 보류 — vgastd cr16_b7_3da SILENT | 타이밍 | 모호 행: 비트 이름 «Display Enable»(= 표시 끝) 과 설명 «vertical or horizontal blanking active»(= CR15/CR16 창) 이 어긋난다.  설명대로(CR15/CR16 창) 하면 SR CREDITS 의 start/pan 쌍이 갈라지고, 그에 맞춰 시작주소 래치를 꼭대기로 옮기면 Keen 이 떨린다 — 두 앱이 함께 맞는 것은 표시 끝.  S3 두 장은 b0 를 «retrace period» 로 정의 |
| 수직 귀선 | 3?A R · b3 | 4865 | vga_regs.c (vrstart..vrend 창), calculate_retrace_timing vga_regs.c · 구현 | 타이밍 | |
| 진단 비트 (AR12 b5-4 MUX, P[7:0]) | 3?A R · b5-4 | 4847-4863 · AR12 7519-7530 | vga_regs.c — 텍스트 모드 · 표준 16색 평면 그래픽 · 모드 13h 는 빔 위치의 속성 출력 중 AR12 b5-4 가 고른 두 비트(`vga_text_attr_out` · `vga_gfx_attr_out` render.c, vga_regs.c) — 모드 13h 는 AR10 b6 이 «Palette registers, AR0–ARF, are bypassed»(7388-7390)라 속성 출력 = 픽셀 바이트(render.c); 패킹 SVGA(SR7[0])만 읽을 때마다 토글(86Box `cgastat` 모델, 1747-1748 — Win3.1 386 VDD 가 데스크톱에서 그 변화를 기다린다) · 부분(패킹 SVGA 모드의 AR12 MUX/P 버스 미반영) — vgastd isr1_mux_gfx00-11 (모드 12h) · isr1_mux_256_00-11 (모드 13h) | 되읽기 | 예약 b2-1 · b7-6 은 0 으로 읽힘 (Cirrus 는 b2 를 세우지 않음 vga_regs.c) |
| AFF 리셋 (STAT 읽기 부작용) | 3?A 읽기 | 9.2.1.1 12857-12858 | vga_regs.c · 구현 | 부작용 (다음 3C0 쓰기가 인덱스) | |
| 3C3 수면 레지스터 (Display Subsystem Enable) | 3C3 · b0 | §4.3 4558-4584 "not accessible when … PCI" (4569-4570) | GD5446 이면 3C3 쓰기 무시(vga_regs.c, «not accessible» 4569-4570), 읽기는 고정값 vs.vga_enabled (1821-1822) · 해당 없음 — cl46rb 3C3 (쓰기가 되읽기를 안 바꾼다) · vgastd p3c3_b0 (3C3=00 뒤에도 I/O · VRAM 정상) 통과 | 되읽기 (스펙: 디코드 안 됨 → 0xFF 가 PCI 칩의 모습) | ★우리는 응답한다(ViRGE 와 공용 코드).  PCI 구성에서 접근 불가라는 스펙과 상충 — 되읽기 테스트를 걸면 걸린다 |
| 46E8 / 102 / 94 (어댑터 수면 · POS) | 46E8 · b4, b3 · 102 b0 · 94 b5 | §4.1-4.4 4472-4631 (모두 "VL-Bus only") | Cirrus 경로에 디코드 없음 (46E8 은 S3 가속 포트로만 s3_accel.c) · 해당 없음 | 관측 불가 | 4492 "marketed as PCI-compatible only" |

### 2. 시퀀서 (SR0-SR4 · 인덱스)

| 기능 | 레지스터 | 스펙 근거 | 우리 구현 | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| SR 인덱스 | 3C4 · b4-0 (b7-5 예약) | §4.14 5066-5084 | vga_regs.c (8비트 저장), 1825-1833 되읽기; 확장 SR 경로는 `index <= 0x1F` 에서만 응답(읽기 1876-1891, 쓰기 2563-2634) · 부분(b7-5 가 붙은 인덱스는 SR10/SR11(쓰기 2551-2562, 읽기 1826-1832) 외에는 별칭되지 않고 0/무시) — cl46rb SRX(b4-0) 통과 | 되읽기 · 부작용 | 스펙은 b7-5 를 예약으로 두지만 SR10/SR11 만은 b7-5 를 커서 위치 하위 비트로 쓴다(10995-11002) — 다른 인덱스의 b7-5 처리는 스펙 침묵 |
| 비동기 리셋 (SR3 지움) | SR0 · b0 | §4.15 5118-5119 "register SR3 is cleared" | vga_regs.c (b0 1→0 에서 SR3·charmap 지움), 1600 되읽기 · 구현 | 되읽기 · 부작용 (SR3) | GD5446 TRM 은 이 부작용을 명시한다(ViRGE 데이터북은 무기능) |
| 동기 리셋 | SR0 · b1 | 5114-5116 | vga_regs.c 저장 · 구현 | 되읽기 | "화면 리프레시 정지" 는 렌더러가 의도적으로 무시(cirrus_gd54xx.c 의 §blank 주석: Bochs·86Box 모두 검은 화면으로 안 함) — 실기 순간 상태라 관측 차이 없음 |
| 8/9 도트 문자 클럭 | SR1 · b0 | 5178-5180 | vga_dots_per_clock vga_regs.c, 타이밍 685 · 구현 | 스캔아웃 · 타이밍 | |
| 시프트/로드 16 · 32 | SR1 · b2, b4 | 5157-5174 | render_indexed_gfx vga_render_gfx.c (wordload/dwordload), vga_render_gfx.c (CGA) · 구현 | 스캔아웃 | |
| 도트 클럭 ÷2 | SR1 · b3 | 5170-5172 | vga_regs.c, vga_dots_per_clock 435 · 구현 | 스캔아웃 · 타이밍 | |
| 전 대역 (화면 끔) | SR1 · b5 | 5152-5155 | vga_display_blanked vga_raster.c · 구현 | 스캔아웃 | HSYNC/VSYNC 는 계속 → 3DA 계속 돔(우리도 그렇다) |
| 평면 쓰기 마스크 (+GRB[2] 이면 8비트) | SR2 · b3-0 (b7-4) | §4.17 5211-5213 · GRB 11693 "SR2 Extended … 4 to 8 bits" | vga_regs.c (map_mask 4비트 + seq2_raw 8비트), cirrus_gd54xx.c/216, vga_mem.c · 구현 | 부작용 (VRAM) | 되읽기는 4비트(vga_regs.c) — GRB[2]=1 일 때 8비트 되읽기 여부는 스펙 침묵 |
| 글꼴 A/B 선택 · 512 문자 | SR3 · b5,3-2 / b4,1-0 | §4.18 5247-5314 (512 문자 = 둘이 다르고 SR4[1]=1, 5307-5310) | vga_text_charmap_addrs vga_regs.c, render.c · 부분(SR4 b1=1 조건 미적용 — 둘이 다르기만 하면 이중 글꼴) — vgastd font_map1 통과 · font_sr4b1 SILENT (S3 책의 «SR4 b1 = 0 이면 글꼴 0/4» 규칙은 이 TRM 에 없다 는 S3 만) | 스캔아웃 (텍스트) | |
| 확장 메모리 (64K 제한) | SR4 · b1 | 5359-5361 | vga_regs.c 저장, 1849-1852 되읽기; b1=0 이고 Chain-4 가 아니면 평면당 16 KB · 홀짝 32 KB 밖의 창 접근을 버린다(읽기 0xFF) — 일반 경로 vga_mem.c · 엔진 svga_core.c · Cirrus 빠른 쓰기/창 cirrus_gd54xx.c (128, 318, 376) · §uvga 직결 끔 vga_mem.c · 구현 — vgastd sr4_b1_hi · sr4_b1_lo | 부작용 | 범위 밖 쓰기가 어디로 접히는지는 스펙 침묵(우리는 버린다).  패킹 SVGA(SR7[0])도 전체 배열이 필요해 제외 |
| 홀짝 · Chain-4 (SR7[0] 와의 상호작용 포함) | SR4 · b2, b3 | 5345-5357 · SR7 10702-10714 | vga_regs.c, cirrus_gd54xx.c (chain4/chain2_write), svga_core.c · 구현 | 부작용 · 스캔아웃 | Chain-4 가 GR4 를 무시(5350) — svga_core.c |

### 3. CRTC 표준 (CR0-CR18 · CR22/24/26)

| 기능 | 레지스터 | 스펙 근거 | 우리 구현 | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| CRTC 인덱스 폭 | 3?4 · b6-0 | §4.20 5395-5399 "[5:0]" ↔ CR50-CR5E 존재(9227-9816) — 확장 장 채택 | vga_regs.c (Cirrus 0x7F) · 구현 | 되읽기 · 부작용 (0x51 → CR11 별칭 없음) | 86Box 도 GD5446 부터 0x7F(같은 계보) — 이번 판정은 스펙(확장 장)에서 왔다 |
| 수평 총계 | CR0 · b7-0 | §4.21 5537-5545 "minus five" | vga_regs.c (+5) · 구현 | 타이밍 | Cirrus 에 HT 확장 비트 없음(표 4-2 5470) — `s3_crtc_ext` 는 Cirrus 에서 0 |
| 수평 표시 끝 | CR1 · b7-0 | §4.22 5579-5586 | determine_screen_dimensions vga_render_gfx.c, vga_cirrus_geometry vbe_render.c · 구현 | 스캔아웃 | 5583 "can be 16 for modes that use clock doubling" — §11 클럭 2배 행 참조 |
| 수평 블랭크 시작 | CR2 · b7-0 | §4.23 5620-5622 | vga_regs.c, 테두리 807 · 구현 | 타이밍 · 스캔아웃 (테두리) | |
| 수평 블랭크 끝 (6비트 · +CR1A b5-4 → 8비트) | CR3 · b4-0, CR5 · b7, CR1A · b5-4 | §4.24 5696-5705 · 표 4-2 5476 · CR1A 12234-12238 | vga_regs.c (6비트, 타이밍), vga_blank_active 396 · 420 (6비트 비교) — CR1A b5-4 는 의도적으로 안 읽는다 (vga_regs.c) · 보류(CR1A 확장 미적용 — §10) | 타이밍 · 스캔아웃 | |
| 디스플레이 인에이블 스큐 | CR3 · b6-5 | 5662-5681 | 저장만 (CR3 b6-5 를 읽는 곳 없음) · 부분(저장만) — vgastd cr3_skew1 · cr3_skew2 · cr3_skew3 SILENT (스펙이 «맞는» 스큐 위치를 정하지 않는다) | 스캔아웃 | |
| CR10/CR11 호환 읽기 | CR3 · b7 | 5659-5660 "If this bit is ‘0’, registers CR10 and CR11 are write-only" | CR3 b7=0 이면 CR10/CR11 읽기가 저장값 대신 0 (vga_regs.c), b7=1 이면 되읽힘 · 구현 — cl46res cr3b7_cr10_rd · cr3b7_cr11_rd | 되읽기 | ★IBM VGA 와 다른 Cirrus 정의.  쓰기 전용 레지스터를 읽은 값은 스펙 침묵(우리 0) |
| 수평 동기 시작 · 끝 · 지연 | CR4 · b7-0, CR5 · b4-0, b6-5 | §4.25 5740-5745 · §4.26 5786-5823 | 저장만 (HSYNC 를 계산하는 곳 없음 — CR4 소비자 없음) · 부분(저장만) | 관측 불가 (상태 비트에 HSYNC 없음) — 되읽기만 | 모순: CR4 본문 "extended with CR1A[4]"(5741) ↔ 표 4-2 HSS 확장 없음(5478) · CR1A[4] = HBE b6(12217) |
| 수직 총계 (10비트) | CR6 + CR7 b0/b5 | §4.27 5859-5862 · 표 4-2 5482 | vga_regs.c · 구현 | 타이밍 | |
| CRTC 오버플로 | CR7 · b0-b7 | §4.28 5900-5919 | vga_regs.c (VDE·LC), 708-711/750-752/797-798 (VT·VRS·VBS) · 구현 | 타이밍 · 스캔아웃 | |
| 프리셋 행 스캔 | CR8 · b4-0 | §4.29 5974-5976 | vga_device.c, vga_render_gfx.c · 구현 | 스캔아웃 | |
| 바이트 팬 | CR8 · b6-5 | 5956-5969 | cirrus_start_latch cirrus_gd54xx.c · 구현 | 스캔아웃 | 5956 "This 10-bit field" — 2비트 필드의 오기 |
| 셀 높이 · VBS b9 · LC b9 · 더블 스캔 | CR9 · b4-0, b5, b6, b7 | §4.30 6011-6023 | vga_render_gfx.c, vga_regs.c · 구현 | 스캔아웃 | |
| 텍스트 커서 시작/끔 · 끝 · 스큐 | CRA · b4-0, b5; CRB · b4-0, b6-5 | §4.31 6061-6067 · §4.32 6105-6110 | vga_device.c, render.c, 스큐 vga_cursor_addr vga_regs.c · 구현 | 스캔아웃 | |
| 표시 시작 주소 (20비트) | CRC/CRD + CR1B b0/b2/b3 + CR1D b7 | §4.33 6145-6148 · §4.34 6185-6188 · 표 4-3 5501-5505 | cirrus_start_latch cirrus_gd54xx.c · 구현 | 스캔아웃 | 비트 배치(16 ← CR1B b0, 18:17 ← CR1B b3:2, 19 ← CR1D b7)가 표 4-3 과 일치 |
| 커서 위치 (16비트) | CRE/CRF | §4.35 6225-6231 · §4.36 6268-6270 | vga_cursor_addr vga_regs.c · 구현 | 스캔아웃 (텍스트 커서) | 스펙 16비트 — 확장 없음 |
| 수직 귀선 시작 (10비트) | CR10 + CR7 b2/b7 | §4.37 6307-6308 | vga_regs.c · 구현 | 타이밍 | |
| 수직 귀선 끝 | CR11 · b3-0 | 6377-6383 | vga_regs.c · 구현 | 타이밍 | |
| 수직 인터럽트 클리어 / 비활성 | CR11 · b4, b5 | 6355-6362 · §9.13 16186-16190 | CR11 쓰기 → s3v_crtc_written (vga_regs.c): b4=0 이면 래치 지움 (vbe.c), 프레임마다 b4=1 이면 섬 (1274), b5=1 이면 INTR# 요청 막음 (1216); GR17[2] · CR3F[5] 게이트 (1218-1222) · 구현 — cl46scn irq_* · cl46irq b5_disables · b4_held · latch_only | 부작용 (IRQ) · 되읽기 (3C2 b7) | 모순: 표 9-44 "Enable CR11[4] / Clear CR11[5]"(16188-16190) ↔ 본문 b5=Disable · b4=Clear(6355-6362) — 본문(레지스터 장) 채택 |
| 리프레시 3/5 | CR11 · b6 | 6351-6353 | 저장만 · 구현 | 되읽기 | DRAM 리프레시는 관측 불가 — 저장 자체가 관측 가능한 전부라 구현으로 셈 |
| CR0-7 쓰기 잠금 (CR7 b4 제외) | CR11 · b7 | 6346-6349 | vga_regs.c · 구현 | 부작용 (쓰기 무시) · 되읽기 | |
| 수직 표시 끝 (10비트) | CR12 + CR7 b1/b6 | §4.39 6419-6420 | vga_regs.c, vga_vdisplay_end 372- · 구현 | 스캔아웃 · 타이밍 | |
| 오프셋 (9비트) | CR13 + CR1B b4 | §4.40 6457-6462 · 표 4-2 5496 | cirrus_rowoffset cirrus_gd54xx.c, vga_recalc_line_offset vga_regs.c, vbe_render.c (×8) · 구현 | 스캔아웃 | 6462 "left-shifted one or two bit positions depending on CR17[6]" — 패킹 모드의 ×8 단위는 스펙 장 9 에 명시 없음, 86Box/SeaBIOS clext 계보 |
| 밑줄 위치 | CR14 · b4-0 | §4.41 6508-6509 | AR10 b1=1 이면 속성 01h/09h 칸의 CR14[4:0] 스캔라인을 전경으로 (vga_render_text render.c) · 구현 — vgastd ul_ar10b1_on · ul_attr09 · ul_ar10b1_off | 스캔아웃 (흑백 속성 텍스트) | AR10 b1 과 한 묶음 |
| 4문자마다 카운트 · 더블워드 | CR14 · b5, b6 | 6498-6506 | render_indexed_gfx vga_render_gfx.c (dwordincr), vga_scan_remap vga_render_gfx.c · 구현 | 스캔아웃 | |
| 수직 블랭크 시작 (10비트) | CR15 + CR7 b3 + CR9 b5 | §4.42 6543-6545 | vga_regs.c · 구현 | 스캔아웃 (테두리) · 타이밍 | 첫 블랭크 줄 = 값 + 1 (§vblank-start 2026-12-29 · vgastd cr15_edge) |
| 수직 블랭크 끝 (8비트 · +CR1A b7-6) | CR16 · b7-0 | §4.43 6581-6585 "255 scanlines if CR1B[5] is ‘0’" | 블랭크-활성(§blank-active) 은 8비트 비교 (vga_blank_active vga_regs.c · 435); 테두리 기하는 아직 7비트 (`& 0x7F`, 967-971); CR1A b7-6 확장은 의도적 미적용(375-378) · 부분(테두리 기하 7비트; CR1A 확장은 보류) — vgastd cr16_base · cr16_b7 (cr16_b7_3da 는 SILENT — 3DA b0 행 참조) | 스캔아웃 (위쪽 테두리) | IBM/86Box 계보의 7비트 — 스펙과 상충 |
| CGA/HGC 치환 · 수직 ×2 · 워드 카운트 · 주소 랩 · 바이트 모드 | CR17 · b0, b1, b2, b3, b5, b6 | §4.44 6621-6665 | b0/b1 vga_scan_remap vga_render_gfx.c; b5/b6 214-222; b3 render_indexed_gfx (c17 695-); b2 는 수직 타이밍 전부 ×2 (calculate_retrace_timing vga_regs.c · 1067-1068, CR17 쓰기마다 재계산 3319-3322) · 부분(b2: 렌더러는 프로그램된 줄을 한 번씩만 걷는다 — 스캔아웃 높이 미반영) — vgastd cr17b2_ratio | 스캔아웃 · 타이밍 | |
| 타이밍 활성 | CR17 · b7 | 6621-6622 | vga_display_blanked vga_raster.c (블랭크로) · 부분(블랭크만, 3DA 귀선 비트는 계속 돈다 — 귀선 정지는 S3 두 장만, vga_regs.c) — vgastd cr17b7_stop SILENT (TRM 은 «CRTC timing logic is disabled» 뿐, 3DA 에 무엇이 오는지 안 말한다) | 스캔아웃 · 타이밍 | |
| 라인 비교 (10비트) | CR18 + CR7 b4 + CR9 b6 | §4.45 6699-6705 | vga_line_compare vga_regs.c, vga_split_display_line 364-370 · 구현 | 스캔아웃 (화면 분할) | |
| CPU 래치 · 속성 토글 · 속성 인덱스 되읽기 | CR22 · CR24 b7 · CR26 b5, b4-0 (R) | §4.46-4.48 6741-6814 | vga_regs.c — CR22 = cirrus_cpu_latch(GR4[1:0]) (61-67, 엔진 소유 모드면 엔진 래치), CR24 b7 = AFF, CR26 = b5 PAS · b4-0 인덱스; CR22/24/25/26 쓰기 무시 (3038-3041) · 구현 — cl46rb CR22 · CR24 · CR24T · CR26 · CR26I (CR22L 홀짝 래치 오프셋은 SILENT) | 되읽기 | CR22 읽기가 GR5 의 읽기 모드 0 을 강제(7114-7115)하는지는 따로 판정하지 않았다 |

### 4. 그래픽스 컨트롤러 (GR0-GR8)

| 기능 | 레지스터 | 스펙 근거 | 우리 구현 | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| GR 인덱스 | 3CE · b5-0 | §4.49 6850-6852 | vga_regs.c (8비트 저장), 1744-1745; 확장 경로는 `0x09..0x3F` 만 (1798-1800, 2595-2596) · 구현 | 되읽기 | 6비트를 넘는 인덱스(≥0x40)의 별칭 여부는 스펙 침묵(b7-6 예약) |
| Set/Reset · Enable S/R | GR0 · b3-0, GR1 · b3-0 | §4.50 6885-6887 · §4.51 6920-6924 | vga_regs.c, svga_core.c/168 · 구현 | 부작용 (VRAM) · 되읽기 | 8비트 확장(GRB[2])은 §9 |
| 색 비교 · Don't Care | GR2 · b3-0, GR7 · b3-0 | 6955-6958 · 7233-7236 | svga_core.c · 구현 | 부작용 (CPU 읽기) | |
| 회전 · 래스터 연산 | GR3 · b2-0, b4-3 | §4.53 6990-7009 | svga_core.c · 구현 | 부작용 | |
| 읽기 평면 | GR4 · b1-0 | §4.54 7038-7051 | svga_core.c · 구현 | 부작용 | |
| 쓰기 모드 0-3 · 읽기 모드 | GR5 · b1-0, b3 | §4.55 7110-7148 | svga_core.c; GR5 원시 되읽기 vga_regs.c · 구현 | 부작용 · 되읽기 | 7133 "If SR7[0] is ‘1’, CPU data is written regardless of GR1" — set_reset_disabled cirrus_gd54xx.c |
| 홀짝 (CPU 읽기) | GR5 · b4 | 7094-7095 | chain2_read cirrus_gd54xx.c, svga_core.c · 구현 | 부작용 | |
| 시프트 모드 (CGA / 256색) | GR5 · b5, b6 | 7086-7092 | cirrus_recalctimings cirrus_gd54xx.c (shift_reg ≥2 → 8bpp, ==1 → CGA) · 구현 | 스캔아웃 | |
| 확장 쓰기 모드 비트 | GR5 · b2 | §4.55 7125 "Reserved" ↔ GRB 11690 "GR5[2] Enabled: Extended Write modes 4 and 5" | vga_regs.c 원시 저장, 1778 원시 되읽기, vga_mem.c · 구현 | 되읽기 · 부작용 | 쓰기 모드 4/5 의 의미는 이 TRM 에 정의가 없다(→ 543x 매뉴얼 참조, 13153-13157) — §9 행 참조 |
| 텍스트/그래픽스 | GR6 · b0 | §4.56 7201-7202 | vga_alphanumeric vga_regs.c · 구현 | 스캔아웃 | |
| 홀수 맵 → 짝수 체인 | GR6 · b1 | 7196-7199 | gdcreg[6] 에 재구성(cirrus_gd54xx.c)만, 주소 디코드는 SR4 b2/GR5 b4 로만 결정 (cirrus_gd54xx.c) · 부분(저장만) | 부작용 | 7199 "also modifies the meaning of SR7[0]" — 그 수정의 내용은 스펙 침묵 |
| 메모리 맵 · 비트 마스크 | GR6 · b3-2, GR8 | 7179-7192 · §4.58 7268-7272 | cirrus_decodes cirrus_gd54xx.c (창 밖 = 0xFF), svga_core.c (GR8) · 구현 | 부작용 | |

### 5. 속성 컨트롤러 (AR) · RAMDAC (3C6-3C9) · HDR 접근

| 기능 | 레지스터 | 스펙 근거 | 우리 구현 | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| AR 인덱스 · 디스플레이 활성 | 3C0 · b4-0, b5 | §4.59 7309-7316 | vga_regs.c, 블랭크 vga_raster.c · 구현 | 스캔아웃 · 되읽기 | b5=0 → 화면은 AR11 색(7311-7312).  ViRGE 와 달리 PAS 로 팔레트 쓰기를 막는 규칙이 이 TRM 에 없다 — 우리도 Cirrus 에선 안 막는다(2060-2063 은 S3 전용) |
| AR 인덱스 읽기 | 3C0 R | 9.2.1.1 12856-12857 "3C0 writes … 3C1 is used for reads" · 7303 "index value at register CR26" | vga_regs.c (AFF=0 이면 인덱스, 아니면 0) · 구현 | 되읽기 | 3C0 읽기 값은 스펙 침묵 — 인덱스 읽기의 정본 경로는 CR26(§3, 구현 · cl46rb CR26I).  cl46rb ARX SILENT |
| 팔레트 AR0-ARF | 3C1 R / 3C0 W · b5-0 | §4.60 7343-7351 | vga_regs.c · 구현 | 스캔아웃 · 되읽기 | |
| 그래픽스 모드 | AR10 · b0 | 7447-7448 | vga_alphanumeric · 구현 | 스캔아웃 | |
| 흑백(MDA) 속성 | AR10 · b1 | 7421-7445 | b1=1 이면 속성 01h(밑줄) · 09h(밑줄 강조) 칸에 CR14 밑줄 (render.c, display_type 저장 vga_regs.c) · 구현 — vgastd ul_ar10b1_on · ul_attr09 · ul_ar10b1_off | 스캔아웃 (밑줄) | 밑줄 외의 MDA 속성(반전 70h · 숨김 00h 등)은 색 속성 해석과 결과가 같거나 표 밖이라 따로 다루지 않았다 |
| 라인 그래픽스 (9번째 도트) | AR10 · b2 | 7403-7406 | vga_device.c · 구현 | 스캔아웃 | |
| 깜빡임 (VSYNC/32) | AR10 · b3 | 7400-7401 | vga_device.c/202, vga_render_gfx.c · 구현 | 스캔아웃 (시간축) | 주기 "vertical refresh divided by 32" — 우리 blink_counter 16 (vga_regs.c 초기화) 의 ×2 토글 = 32 프레임 주기인지는 테스트로 확인할 것 |
| 팬 호환 (분할 후 팬 0) | AR10 · b5 | 7393-7396 | vga_render_gfx.c, vga_raster.c · 구현 | 스캔아웃 | |
| 픽셀 2배 클럭 (모드 13) | AR10 · b6 | 7388-7391 | vga_render_gfx.c · 구현 | 스캔아웃 | |
| C5:4 ← AR14 | AR10 · b7, AR14 · b1-0, b3-2 | 7383-7386 · §4.65 7624-7631 | render.c, vga_render_gfx.c · 구현 | 스캔아웃 | 7630 "drive P[7:6]" — C5:4 는 P[5:4] 여야 한다(오기) |
| 테두리 색 | AR11 · b5-0 (b7-6 예약) | §4.62 7475-7485 | vga_regs.c (8비트 저장), border_pixel vga_device.c (`& pel.mask`) · 구현 | 스캔아웃 · 되읽기 | 스펙은 6비트 — 예약 b7-6 를 색 인덱스에 쓰는 것은 스펙 침묵.  SR12 b7 테두리 보호는 §8 |
| 색 평면 활성 | AR12 · b3-0 | 7534-7538 | vga_render_gfx.c · 구현 | 스캔아웃 | |
| 비디오 상태 MUX | AR12 · b5-4 | 7519-7530 | vga_regs.c (`& 0x3F` 저장) — 3DA b5-4 는 텍스트 모드 · 표준 16색 평면 그래픽 · 모드 13h 에서 MUX 를 따른다(§1, 1720-1750) · 부분(패킹 SVGA 모드만 토글) — vgastd isr1_mux_gfx00-11 · isr1_mux_256_00-11 | 되읽기 · 되읽기(3DA b5-4) | |
| 수평 픽셀 팬 | AR13 · b3-0 | §4.64 7570-7593 | vga_regs.c, vga_render_gfx.c, vga_raster.c/261 · 구현 | 스캔아웃 | 표의 "8-F: 9-bit No shift / 8-bit 1 bit right"(7593) 행을 테스트로 직접 짚을 것 |
| 픽셀 마스크 | 3C6 · b7-0 | §4.9 4900-4907 | vga_regs.c, render.c, vbe_render.c · 구현 | 스캔아웃 · 되읽기 | |
| DAC 읽기 인덱스 · 상태 · 자동증가 | 3C7 W / 3C7 R b1-0 / 3C9 R | §4.10 4940-4941 · §4.11 4970-4973 · §4.13 5046-5049 | vga_regs.c · 구현 | 되읽기 | 쓰기 진행 중 3C9 읽기 = 0x3F — 스펙 침묵 |
| DAC 쓰기 인덱스 · 3바이트 쓰기 | 3C8 / 3C9 W | §4.12 5006-5008 · §4.13 5040-5045 | vga_regs.c · 구현 | 되읽기 · 스캔아웃 | 3C8 읽기 = 쓰기 인덱스(1700-1702) — §4.12 는 "Write only"(4988), 읽기 값은 스펙 침묵 |
| DAC LUT 폭 | 3C9 · b7-0 | §4.13 5025-5043 (8비트 필드로 적힘) · 9.3.2.1 13409-13411 "three 6-bit color values" | vga_regs.c (dac_shift=2 → `& 0x3F`) · 구현 | 되읽기 · 스캔아웃 | §4.13 은 Pixel Data [7:0] 을 R/W 로 적지만 장 9 는 6비트 LUT — 확장 장(9) 채택.  8비트 DAC 모드는 이 TRM 에 없다 |
| HDR 접근 순서 (3C6 읽기 4회 → 다음 접근) | 3C6 | §8.37 12647-12649 · 9.2.9 13298-13306 | vga_regs.c (읽기: 넷째까지는 픽셀 마스크, **다음** 접근이 HDR), 2496-2510 (쓰기), 3C7/3C8/3C9 접근이 무장 해제 1820/1824/1828/2515/2524/2563 · 구현 — cl46rb HDR | 되읽기 | 86Box 는 넷째 읽기에 HDR 를 준다.  3C7-3C9 접근이 카운터를 리셋하는 규칙, 3C6 쓰기가 리셋하는 규칙은 스펙 침묵 |

### 6. 확장 시퀀서 (SR6 · SR7 b0 · SR8 · SR9/SRA · SRF · SR14/SR15 · SR16 · SR17 · SR18-SR1A)

SR7 b3-1 · b7-4 는 §9/§11, SR10-SR13 은 §8, SRB-SRE · SR1B-SR1F 는 §7.

| 기능 | 레지스터 | 스펙 근거 | 우리 구현 | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| 키 (12h → 12h, 그 외 → FFh) | SR6 · b7-0 | §8.1 10601-10618 | vga_regs.c (`(v & 0x17) == 0x12` → 0x12, 아니면 0x0F), 초기 0x0F 1294 · 보류(의도적 편차 — 잠김 되읽기 0x0F, 스펙 FFh: FFh 로 하자 Win95/Win3.1 Cirrus 드라이버가 탐지 실패) — cl46rb SR6 FAIL 유지 | 되읽기 | QEMU 계보.  `& 0x17` 마스크는 스펙 리셋 표의 "Don't Care / Unlock" 열(10602-10609: b7·b6·b5·b3 don't care)과 일치.  10612-10613 "does not control access to the Extension registers" — 우리도 SR6 으로 아무것도 막지 않는다(일치) |
| 고해상도 패킹 픽셀 모드 활성 | SR7 · b0 | §8.2 10688-10714 | cirrus_gd54xx.c (packed_chain4 · set_reset 끔), cirrus_recalctimings 931-932 (렌더 선택), vga_regs.c (재매핑) · 부분(b0=0 일 때 "첫 1 MB 만 표시·접근"(10689-10691) 제한 없음) | 스캔아웃 · 부작용 | b0=1 + SR4[3]=1 → WM2/3·RM1·GR3 회전 비활성(10702-10707) — 우리 엔진은 set_reset 만 끄고 WM2/3·RM1 은 그대로(86Box 계보) — 테스트 대상 |
| DDC2B / EEPROM 제어 | SR8 · b7-0 | §8.3 10740-10804 · 부록 B8 24297-24312 | 원시 저장(vga_regs.c), 읽기는 cirrus_sr8_read vga_regs.c (1927): SR8[6] = 1(DDC2B)이면 b7/b2 = DDCDAT/DDCCLK 핀 — 열린 컬렉터, SR8[1]/[0] 과 모니터 EDID (ddc.c, monitor_edid) 의 wired-AND; SR8[6] = 0(EEPROM)이면 SR8[1] = 0 동안 b7 = 0 · 구현 (cl46res sr8_ddc_pins · sr8_ee_b7; cl46rb SR8 는 R/W 비트 b6/b1/b0) | 되읽기 (b7/b2 = 핀 레벨) | monitor_edid = none 이면 버스에 모니터가 없다.  EEPROM 구성 SR8[1] = 1 의 EEDI 읽기값(풀업 1)은 스펙 침묵 |
| 스크래치 패드 0/1 | SR9 · SRA | §8.4 10830-10837 | 원시 저장/되읽기 · 구현 | 되읽기 | "BIOS 전용" — 저장 자체가 스펙 의미 |
| DRAM 제어 | SRF · b7, b6, b4-3, b2 (R) | §8.6 10912-10969 | 원시 저장, 초기 0x98 (vga_regs.c); b2 (CF[9] 스트랩)는 쓰기를 막아 읽기 전용 (2435-2437) · 해당 없음 — cl46rb SRF 통과 | 관측 불가 | b6 "font load 시 1"(10921-10922) 은 동작 무관 |
| 스크래치 패드 2/3 | SR14 · SR15 | §8.11 11162-11168 | SR14 · SR15 원시 R/W (vga_regs.c · 2433-2438); SR15 는 리셋에만 VRAM 크기 코드(1MB=2, 2MB=3, 4MB=4)를 심는다 (1296-1305) · 구현 — cl46rb SR14 · SR15 | 되읽기 | 86Box 는 읽을 때마다 덮어쓴다.  리셋값 시드는 실 VBIOS 관행(스펙 침묵 영역) |
| 디스플레이 FIFO 문턱 | SR16 · b3-0 | §8.12 11198-11204 | 원시 저장 · 해당 없음 | 관측 불가 | |
| DRAM 뱅크 크기 · 뱅크 스왑 | SR17 · b7, b1 | §8.13 11231-11257 | 원시 저장 · 해당 없음 | 관측 불가 | |
| PCI2C 쓰기 허용 (리비전 B) | SR17 · b3 | 11245-11246 | 되읽기 시 b5-3 를 `100` 으로 강제 (vga_regs.c) → b3 는 항상 0 · 해당 없음 (리비전 B 전용 — 판정 규칙; cl46rb SR17 은 b3 를 판정하지 않는다) | 되읽기 | 리비전 A 해석이면 b3 의미 없음.  b5-4 "Reserved" 에 버스 종류(PCI=b5)를 넣는 것은 543x/86Box 계보 — GD5446 TRM 은 정의하지 않는다(상충은 아님, 스펙 침묵) |
| MMIO 허용 · 위치 | SR17 · b2, b6 | 11236-11253 · 9.2.2 12953-12961 | cirrus_mmio_owns_b8000 vbe.c, cirrus_update_mmio 3578-3625 (B8000 16 KB 등록 3582-3591 — 256 B 블록이 B8000-BBF00 에 별칭, 3525; 선형 배치 §clmmio-pciaddr 3602-3623) · 부분(선형 위치는 애퍼처 0 의 끝 한 곳뿐 — 스펙은 "각 4 MB 어퍼처의 끝"(12956); SR7 b0 를 추가 조건으로 요구(86Box 계보)) — cl46bx mmio_* (B8000 배치) · cl46res mmio_alias_rd_b8140 · mmio_alias_rd_bbf40 · mmio_alias_wr_baa40 · mmio_noalias_bc040 통과 | 부작용 (MMIO 읽기/쓰기) | MMIO 블록의 내용(BLT 레지스터)은 파트 B |
| 시그니처 생성기 | SR18 · b7-0, SR19, SR1A | §8.14-8.16 11285-11409 · 부록 B6 23310-23321 | 원시 저장/되읽기 (vga_regs.c); SR18[0] = 1 (b1 = 0) 쓰기에서 cirrus_sg_start vga_regs.c (2622-2625) — 다음 VSYNC 에서 시작해 한 프레임 뒤 읽기 b0 = 0 (cirrus_sr18_read 97-102, 1928) · 부분(서명 값 SR19/SR1A 계산 없음 — TRM 부록 B6 에 다항식이 없어 스펙 침묵) (cl46res sg_one_frame) | 되읽기 · 타이밍 (b0 자동 클리어) | 시그니처 다항식은 스펙 침묵(23314-23317) — 결과값은 판정 불가, b0 자동 클리어만 판정 가능 |
| (예약) 데이터 생성기 | SR18 · b5 | 11295-11297 "factory testing only" | 원시 저장 · 해당 없음 | 관측 불가 | |
| SR 인덱스 0x05 | SR5 | §4.14 5076-5077 "Indices greater than five point to … Chapter 8" | 원시 저장/되읽기 (vga_regs.c) · 구현 | 되읽기 | SR5 자체는 어느 장에도 정의 없음 — 스펙 침묵, 저장만이 최소 가정 |
| SR 인덱스 > 0x1F | SR20-SRFF (b7-5 ≠ 0) | §4.14 5083-5084 ("[4:0]") | 읽기 0 (vga_regs.c `<= 0x1F` 밖 → 1892), 쓰기 무시 (SR10/SR11 별칭만 2551-2562) · 부분 | 되읽기 | 5비트 인덱스라면 0x27 은 SR07 이어야 — 스펙이 예약 비트의 디코드를 말하지 않아 판정은 "약함" |

### 7. 클럭 (MISC 3:2 · SRB-SRE · SR1B-SR1E · SR1F)

| 기능 | 레지스터 | 스펙 근거 | 우리 구현 | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| VCLK 합성식 (N / D · P) | SRB-SRE · b6-0, SR1B-SR1E · b7-1, b0 | §8.5 10870-10883 · §8.17 11442-11444 · §9.9.1.2 15829-15843 (식 9-6/9-7) | cirrus_vclk_hz vga_regs.c (`d = den >> 1`, 7비트 — 615-618) · 구현 — cl46scn vclk_pair · vclk_d_b5 · vclk_d_b6 | 타이밍 (3DA 주기) | 86Box 는 0x3E (5비트) 마스크라 D ≥ 32 인 쌍의 주기가 틀린다(UPSTREAM-DEFECTS §1.21) |
| VCLK 리셋 값 | SRB/SR1B … SRE/SR1E | 10877-10883 (VCLK0 66h/3Bh = 25.180, VCLK1 5Bh/2Fh, VCLK2 45h/30h, VCLK3 7Eh/33h) | vga_regs.c — VCLK0 66h/3Bh = 25.180 MHz, VCLK1-3 은 표 그대로 · 구현 | 되읽기 · 타이밍 | 리셋 직후 값이라 POST 뒤 되읽기로는 못 본다(펌웨어가 다시 쓴다).  86Box 계보는 4Ah/2Bh (vid_cl54xx.c) |
| SR7[3:1]=001 → 클럭 ÷2 | SR7 · b3-1 | 10657-10673 ("001 Reserved") | vga_regs.c (`== 0x02` 이면 f/2) · 구현 | 타이밍 | 86Box BPP_16_DOUBLEVCLK 계보 — 스펙은 예약.  스펙 침묵 영역의 동작이라 구현으로 셈(스펙을 어기지 않음) |
| MCLK 를 VCLK 로 (MCLK / MCLK÷2) | SR1F · b6 (+SR1E b0) | §8.18 11477-11486 · 표 9-38 15783-15793 · §9.9.1.3 15869-15874 | cirrus_vclk_hz vga_regs.c (SR1F[6] → MCLK = 14.318 × SR1F[5:0] / 8, SR1E[0] 이면 ÷2) · 구현 — cl46scn mclk_div2 (mclk_as_vclk 는 선택된 쌍이 SR1E 일 때 SILENT; 클럭 변경 직후 측정이라 4 판 중 1 판 흔들림) | 타이밍 | |
| MCLK 주파수 | SR1F · b5-0 | 식 8-1 11490-11495 · 표 9-40 15886-15912 | 원시 저장 · 해당 없음 | 관측 불가 | 메모리 타이밍 모델 없음 |
| EDCLK# / DCLK 핀 클럭원 · GENLOCK 외부 클럭 | MISC b3-2 + EDCLK# 핀 | 4710-4726 · 표 9-38 15769-15795 | 해당 없음 (핀 고정 = 내부 VCLK) | 관측 불가 | 모순: MISC 표 "0 0X → DCLK pin (DAC only)"(4726) ↔ 표 9-38 "0 0 X 00 → DAC=VCLK0, CRTC=DCLK pin"(15787) — 어느 쪽이 DCLK 를 받는지가 반대 |

### 8. 하드웨어 커서 (SR10-SR13 · 확장 LUT)

| 기능 | 레지스터 | 스펙 근거 | 우리 구현 | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| X 위치 (11비트, 인덱스 b7-5 = 하위 3비트) | SR10 (인덱스 10/30/…/F0) | §8.7 10995-11008 | vga_regs.c (`hwc_x = (v<<3) + (idx>>5)`) · 구현 | 스캔아웃 | 16비트 OUT 한 번으로 쓰는 관용(11000)이 그대로 동작 |
| Y 위치 (11비트) | SR11 (인덱스 11/31/…/F1) | §8.8 11034-11047 | vga_regs.c · 구현 | 스캔아웃 | |
| 저장된 하위 3비트 되읽기 (3C4 읽기) | 3C4 R (SR10/11 쓴 뒤) | 11001-11002, 11040-11041 | 인덱스 하위 5비트가 10h/11h 면 3C4 읽기 = 인덱스 OR (저장된 X/Y 하위 3비트 << 5) (vga_regs.c) · 구현 — cl46res sr10_lo_rd · sr11_lo_rd (cl46rb SR10L 은 SILENT) | 되읽기 | 스펙 문구("byte write to 3C4 using the data values 10, 30, 50..F0. A read of 3C4 then returns the previously stored three bits")는 바이트 안 위치를 말하지 않는다 — 스위트는 «다른 두 저장값 → 다른 두 읽기» 만 판정, b7-5 배치는 SR10 인덱스 관용을 따랐다 |
| 커서 활성 · 크기 32/64 | SR12 · b0, b2 | §8.9 11084-11096 | vga_regs.c, cirrus_draw_hwcursor vga_render_gfx.c · 구현 | 스캔아웃 | 16색 플레이너와 모든 패킹 모드에서 동작(15739-15740) — cirrus_il_arm vga_device.c |
| 확장 LUT 접근 (x0h 배경, xFh 전경, x2h 테두리) | SR12 · b1 | 11087-11092 | 쓰기: vga_regs.c (16칸 ext_pal), 읽기: 1926-1937 (같은 3 사이클 걸음), 그리기 cirrus_ext_col vga_render_gfx.c · 구현 — cl46res extlut_rd · extlut_apart | 되읽기 · 스캔아웃 | 16칸 중 0/2/F 만 정의(11088-11091) — 나머지 13칸의 별칭 여부는 스펙 침묵 |
| 테두리 색 보호 (LUT 258) | SR12 · b7 | 11076-11080 | SR12[7]=1 이면 테두리 = 확장 엔트리 258 (ext_pal[2]), 아니면 팔레트[AR11] (border_pixel vga_device.c) · 구현 — cl46res sr12b7_border | 스캔아웃 (테두리) | 캡처에 테두리가 없는 구성이면 스위트 행이 SILENT |
| 패턴 선택 · 위치 (VRAM 끝 16 KB) | SR13 · b5-0 / b5-2 | §8.10 11121-11136 | cirrus_hwc_addr cirrus_gd54xx.c · 부분(16색 플레이너에서는 VRAM 크기와 무관하게 2 MB-16 KB 를 쓴다 — 스펙 11130 "top (highest addressed 16 Kbytes) of display memory") — cl46scn hwc64 · hwc32 · hwc64_565 (패킹 모드) 통과 | 스캔아웃 | 2 MB 규칙은 Bochs 계보 + 실 Win3.1 드라이버 실측(주석).  ★스펙 본문과 상충 — 단, TRM 예제(16799 `0x200000UL - 0x4000UL; // 2 MB DISPLAY MEM`)가 2 MB 카드를 가정하고 있어 이 상충은 실기 대조로 판정해야 한다 |
| 패턴 형식 (2비트 = 평면 0/1, 투명·반전·배경·전경) | VRAM 패턴 | §9.14.2 16346-16354 (주석) · 16724-16726, 16792-16807 | cirrus_draw_hwcursor vga_render_gfx.c (comb = d1 + 2×d0 : 0 투명 · 1 배경 · 2 반전 · 3 전경; 64×64 는 8+8 바이트 행, 32×32 는 평면 1 이 +0x80) · 구현 | 스캔아웃 | ★스펙은 코드값(0 투명, 1 반전, 2 = LUT 00h, 3 = LUT FFh)만 주고 평면 비트 ↔ 코드 대응·32×32 배치를 주지 않는다(16793 "8 bytes from plane 0 … 8 bytes from plane 1" 은 32×32 행 폭 4 바이트와 맞지 않음) — 86Box 계보, 판정은 실기 대조 |

### 9. 뱅킹 · 확장 쓰기 · 선형 창 · 어퍼처 (GR9-GRB · GR0/GR1 확장 · GR10-GR15 · SR7 b7-4 · PCI10 어퍼처)

| 기능 | 레지스터 | 스펙 근거 | 우리 구현 | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| 오프셋 레지스터 0 (4K 단위) | GR9 · b7-0 | §8.19 11523-11581 · 표 8-2 11548-11553 | gd54xx_recalc_banking cirrus_gd54xx.c, cirrus_update_bank vbe.c, vga_mem.c · 구현 | 부작용 (A0000 → VRAM 오프셋) | |
| 오프셋 레지스터 1 · 이중 뱅크 (SA15 로 선택) | GRA · b7-0, GRB · b0 | §8.20 11607-11618 · GRB 11703-11706 | cirrus_gd54xx.c (b0=0 이면 bank1 = bank0 + 32K), 319-320 (`extra_banks[(addr>>15)&1]`) · 구현 | 부작용 | "1 MB 선형이면 b0 는 0 이어야"(11705-11706) — 경고일 뿐 |
| 16K 단위 | GRB · b5 | 11650-11653 · 표 8-3 11567-11572 | cirrus_gd54xx.c (shift 14) · 구현 | 부작용 | 모순: GR9 본문 "bits 6:0 … A[20:14] … 4 Mbytes"(11528-11529) ↔ GRB "bits [6:0] … [21:14]"(11651) ↔ 표 8-3 OFF[7] → XMA[21](11570-11572) ↔ GRA "2 Mbytes"(11609-11610).  우리는 8비트 전부 << 14 (86Box 계보) |
| 128K 창 (GR6=00) 에서의 뱅킹 | GR6 b3-2=00 + GR9/GRA | 11534-11542 (표가 64K 구성만 다룸) | cirrus_gd54xx.c (banked_mask 0xFFFF — 128K 창이 64K 로 접힘) · 구현 | 부작용 | 128K 창의 XA[16] 처리는 스펙 침묵 — 86Box 계보 |
| BY8 주소 | GRB · b1 | 11698-11701 | cirrus_gd54xx.c, svga_core.c/87, vga_mem.c · 구현 | 부작용 | |
| 확장 쓰기 모드 허용 (GR0/GR1/SR2 8비트) | GRB · b2 | 11685-11695 | GR0/GR1 원시 8비트 저장 vga_regs.c; GRB[2]=1 이면 8비트 되읽기 1873-1876 (0 이면 4비트); GR0B 쓰기의 GRB[2] 1→0 에서 GR0/GR1[7:4] · GR5[2] 지움 (vga_regs.c §GRB[2] 1→0); WM4/5 vga_mem.c, svga_core.c · 구현 — cl46rb GR0X · GR1X · GRBCLR (지움은 GRB[2] 를 다시 켜고 8비트로 본다 · GR09 쓰기는 안 지운다) | 되읽기 · 부작용 | GR5[2] 지움은 TRM 에 없다 — 86Box gd54xx_out 과 Win3.1 SVGA256.DRV(GR05 를 되읽어 b1-0 만 바꿔 래치 복사) 가 근거.  ★지움을 GR09/GR0A 쓰기에도 걸면(쓰는 값의 b2 를 봄) SVGA256 흰 채움이 색 0F 로 깨진다 — GR0B 쓰기에만 건다.  보류: WM4/5 의 비트 의미(전경만 / 전경·배경) 는 이 TRM 에 없다 — 86Box 계보, 판정 불가 영역.  엔진 소유 모드에서 WM4/5 가 0-3 으로 접히는 것(cirrus_gd54xx.c)도 그 의미에 매인다 |
| 8바이트 래치 | GRB · b3 | 11669-11670 | cirrus_gd54xx.c, svga_core.c/273, vga_mem.c · 구현 | 부작용 | |
| 16비트 픽셀 향상 쓰기 (BY16 · GR10/GR11 · SR2 2배) | GRB · b4 (+b2) | 11655-11666 | 엔진: cirrus_gd54xx.c (ADDR_BY16), svga_core.c; 레거시 경로: vga_mem.c 은 ×8 주소에 8비트 fg/bg 1바이트만 · 보류(16비트 색 확장 = GR10/GR11 상위 바이트·SR2 픽셀 마스크 2배는 WM4/5 의미에 매인다 — TRM 부재) | 부작용 | 엔진 쓰기 모드는 0-3 만 공급(cirrus_gd54xx.c "EXT_WRITE 4/5 later") — 엔진이 소유하는 모드(플레이너 등)에서 WM4/5 를 쓰면 무시됨 |
| 색 확장 전경/배경 바이트 1-3 | GR10-GR15 · b7-0 | §5.1 7742-7773 · 표 5-1 7659-7673 | 원시 저장/되읽기 (vga_regs.c), BLT 래치 vbe.c · 보류(CPU 쓰기 경로(WM4/5, GRB[4])에서 미사용 — WM4/5 의미 TRM 부재) — cl46rb GR10-GR15 통과 | 되읽기 · 부작용 | BLT 쪽 동작은 파트 B |
| 선형 프레임 버퍼 허용 | SR7 · b7-4 | §8.2 10648-10650 · 9.2.7.3 13169-13171 | 레거시 창 끄기 판정에만 사용 (cirrus_linear_aperture cirrus_gd54xx.c) — BAR0 의 LFB 는 Cirrus 면 **항상** 매핑 (vbe_lfb_reeval vbe.c) · 보류(b7-4=0 이어도 선형 창이 디코드됨 — 게이트를 걸면 Win95 실 BIOS Cirrus 데스크톱의 HW 커서가 잘리거나 사라진다, 사용자 판단) — cl46scn sr7_lfb SILENT | 부작용 (BAR0 접근) | "SR7≠0 이면 A0000 창이 죽는다"는 86Box 계보 — 스펙(9.2.7.3)은 A0000 창의 생사를 말하지 않는다(스펙 침묵).  모순: SR7 b7-4 = LFB(10648) ↔ GRB "SR7[4] (least-significant bit of 1-Mbyte address page)"(11652-11653) — 543x 의 유산 |
| 선형 창 크기 · 위치 | PCI10 · b31-24 | §7.4 10191-10204 · 9.2.7.3 13173-13183 | vga_device.c (16 MB), vbe.c · 구현 | 되읽기 (크기 탐침) · 부작용 | 리비전 A 의 16 MB.  SR7 의 "requests a 16-Mbyte space"(10650) 도 리비전 A 기준 |
| 바이트 스왑 어퍼처 1 (워드) · 2 (더블워드) | PCI10 + 4 MB × 4 | 표 9-6 13184-13219 | cirrus_blt_apertures_map vbe.c (어퍼처 1-3 트랩), cl_aperture_read/write 3132-3163 — 직접 저장은 스왑 없이 VRAM 에; 레인 조정 cl_memsys_pos_adj 3041-3049 · 부분(BLT 소스 스트림의 바이트 단위 색 확장만 레인 조정, 프레임 버퍼 직접 읽기/쓰기는 무스왑) | 되읽기 · 부작용 | ★빅엔디안 게스트 전용이라 x86 게스트 영향은 작다 |
| 비디오 어퍼처 (YUV12 플레이너 보조) | PCI10 + 12 MB | 9.2.7.4 13230-13254 · 표 9-7 13241-13249 | §cl-vap cl_aperture_write vbe.c — CR3F[4] = 1 이면 어퍼처 3 쓰기를 YUV12 평면 보조(CR3E[3:1] = 000) · RGB 자동 데시메이션(100/101)으로 VRAM 에 재배열; CR3F[4] = 0 이면 평범한 VRAM 별칭 · 구현 (cl46vap yuv12_* · decim_*; 상세 파트 C C49-C53) | 부작용 (VRAM 배치) | CR3E/CR3F 와 묶임(비디오 창, 파트 C 에 가까움).  어퍼처 3 읽기는 재배열하지 않는다(역방향은 스펙 침묵) |
| 리비전 B 32 MB · 두 번째 16 MB (시스템→화면 BLT 어퍼처) | PCI10 · b31-25 | 10194-10198 · 부록 A2 21044-21051 | 없음 (16 MB) · 해당 없음 (리비전 B 전용 — 판정 규칙) | 되읽기 (크기 탐침) | 리비전 A 전제면 의도적 편차 |
| A0000 창에서의 VGA 데이터 조작 (SR7[0]=1 + SR4[3]) | SR7 b0 + SR4 b3 | 10702-10707 | cirrus_gd54xx.c (gd54xx_write: SR7 b0 이면 svga_write_linear) · 구현 | 부작용 | |

### 10. 확장 CRTC (CR19-CR1D · CR25 · CR27)

| 기능 | 레지스터 | 스펙 근거 | 우리 구현 | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| 인터레이스 끝 | CR19 · b7-0 | §8.30 12189-12196 | 원시 저장 (vga_regs.c) · 부분(저장만) | 타이밍 | 홀수 필드 VSYNC 위치 — 3DA 로 보이는 유일한 흔적 |
| 인터레이스 | CR1A · b0 | §8.31 12273-12279 | vga_interlace vga_regs.c (텍스트면 무시), 높이 2배 vbe_render.c · 수직 인터럽트는 홀수 필드 끝에만 — 필드마다 교대하는 래치 무장 vbe.c · 구현 — cl46res cr1a_ilace_irq (cl46scn cr1a_interlace SILENT) | 스캔아웃 · 타이밍 · 부작용 (IRQ) | 동기 펄스 모양(홀수 필드 VSYNC 반 줄 이동)은 핀 타이밍 — 관측 불가.  텍스트에서 비트 무시는 86Box 계보 — 스펙은 "Interlaced sync in Text mode"(12274)로 텍스트도 인터레이스 동기라 한다 → 스캔아웃 높이 규칙은 스펙 침묵 |
| 이중 버퍼 시작 주소 | CR1A · b1 | 12267-12271 | 시작 주소는 항상 프레임 경계에서 래치 (vga_raster_note_sa vga_regs.c, §edge-latch) · 부분(b1 과 무관하게 같은 동작) | 스캔아웃 (찢김) · 타이밍 | b1=0 일 때 "즉시 반영"인지 스펙은 말하지 않는다 — 판정은 b1=1 쪽만 가능 |
| 오버레이 / DAC 모드 스위치 | CR1A · b3-2 | 12240-12252 · §9.7 15347-15430 | 원시 저장 · 해당 없음 | 관측 불가 | 외부 P 버스 입력 |
| 블랭크 끝 확장 (HBE b7-6 · VBE b9-8) | CR1A · b5-4, b7-6 | 12228-12238 | 의도적으로 안 읽는다 — vga_blank_active vga_regs.c (TRM 은 «블랭크 카운터가 OVRW# 를 제어할 때» 용이라 하고, 실 ROM SVGA 모드(CR1B=22h · CR1A=00)를 10비트로 읽으면 화면 대부분이 블랭크된다) · 보류 | 스캔아웃 (테두리) · 타이밍 (3DA b0) | CR1B b5/b7 게이트와 한 묶음 |
| 블랭크 끝 확장 허용 | CR1B · b7 | 12311-12314 | 원시 저장 (vga_regs.c) — CR1A 확장 게이트라 같이 안 읽는다 (375-378) · 보류 | 스캔아웃 | |
| 텍스트 패스트 페이지 | CR1B · b6 | 12316-12321 | 원시 저장 · 해당 없음 | 관측 불가 | DRAM 사이클 종류 |
| 블랭킹 제어 (테두리 없음 + 확장 허용) | CR1B · b5 | 12323-12331 | **구현** — DAC 블랭크 = display enable: 화면 안 블랭크 없음 vga_blank_active (vga_regs.c, S3 CR33 b5 옆) · 테두리 검정 border_pixel (vga_device.c).  «CR1A 확장 허용» 몫은 OVRW# 전용이라 안 읽는다 (CR1A 행) | 스캔아웃 (테두리 · 화면 안 블랭크) | 앱: Win3.1-KR Cirrus v1.14 1152x864x8 — 실 ROM 모드 7Ch 는 hblank 72→55 · vblank 864→159 로 htotal/vtotal 을 넘겨, CR1B b5 를 안 보면 문자 0-55 · 줄 0-158 이 블랭크된다 — cl46res cr1b5_border |
| 오프셋 b8 | CR1B · b4 | 12346-12347 | cirrus_rowoffset cirrus_gd54xx.c, vga_regs.c (재계산) · 구현 | 스캔아웃 | |
| 시작 주소 b16 · b18-17 | CR1B · b0, b3-2 | 12349-12350, 12369-12370 | cirrus_start_latch cirrus_gd54xx.c · 구현 | 스캔아웃 | |
| 확장 주소 랩 (256K ↔ 전체) | CR1B · b1 | 12352-12367 | cirrus_display_mask cirrus_gd54xx.c · 구현 | 스캔아웃 | b1=1 + Chain-4 의 A0/A1 ← XMA16/17 규칙(12357-12359)은 CPU 쪽 — 엔진(svga_core.c)의 chain-4 디코드가 그것을 하는지는 테스트 대상 |
| GENLOCK (VSYNC/HSYNC 입력) | CR1C · b7, b6 | §8.33 12402-12415 · 부록 B9 24336-24420 | 원시 저장 · 해당 없음 | 관측 불가 | |
| 수평 총계 조정 (−3…+4 VCLK) | CR1C · b5-3 | 12430-12452 | 줄 길이 = HT × 문자 폭 + CR1C_ADJ[b5-3] 도트 (calculate_retrace_timing vga_regs.c), CR1C 쓰기마다 재계산 (3199-3200) · 구현 — cl46res cr1c_ht_p4 · cr1c_ht_m3 | 타이밍 (줄 길이) | 프레임 주기 비 (L±a)/L 로 판정 (±1.5 ‰).  스캔아웃 기하는 문자 단위라 수 도트 조정은 화면에 나오지 않는다 |
| 수평 동기 시작 조정 | CR1C · b2-0 | 12456-12459 | 원시 저장 · 해당 없음 | 관측 불가 | HSYNC 는 상태 비트에 없음 |
| 시작 주소 b19 | CR1D · b7 | §8.34 12492 | cirrus_start_latch cirrus_gd54xx.c · 구현 | 스캔아웃 | |
| 오버레이 타이밍 · 색 키 선택/태그/폭 · DAC 모드 스위치 | CR1D · b6, b5-3, b2-1 | 12494-12541 | b5-3: 비디오 창 키 방식 (vga_render_gfx.c, 라이브 읽기 — 파트 C C38-C45); b6 · b2-1 원시 저장 · 부분(b2-1 DAC 모드 스위치(C81) 없음; b6 외부 P 버스 오버레이 타이밍은 해당 없음) | 스캔아웃 (비디오 창) | GRC/GRD 와 한 묶음(§12) |
| 부품 상태 (읽기 전용) | CR25 · b7-0 | §8.35 12558-12575 (리셋 b7=0, b6=1) | 쓰기 무시(읽기 전용, vga_regs.c), 읽기는 언제나 40h (2168-2169) · 구현 — cl46rb CR25 · cl46res cr25_b7_6 통과 | 되읽기 | "factory testing" — 나머지 비트 값은 스펙 침묵 |
| 칩 ID (읽기 전용) | CR27 · b7-2 (b1-0 예약) | §8.36 12608-12613 "101110" · §9.12 16159-16160 | cirrus_chip_id cirrus_gd54xx.h → 0xB8, vga_regs.c, 쓰기 무시 2871 · 구현 | 되읽기 | b1-0 예약 = 0 — 스펙 침묵이지만 B8h 가 관용 |

### 11. 색 깊이 · 픽셀 모드 디코드 (HDR · SR7[3:0] · 클럭 2배 · 스캔아웃)

| 기능 | 레지스터 | 스펙 근거 | 우리 구현 | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| VGA 호환 (팔레트) | HDR b7=0 | §8.37 12653-12655, 12696 · 표 9-8 13369 (HDR 00h, SR7 1h) | vga_cirrus_geometry vbe_render.c (bpp 8) · 구현 | 스캔아웃 | |
| 5:5:5 Sierra (b6=0) / 5:5:5 (C0h) | HDR b7=1, b6=0 · 또는 b6=1, b3-0=0000 | 12657-12658, 12700-12702 · 9.3.2.5 13480-13500 | vbe_render.c · 구현 | 스캔아웃 | |
| 5:6:5 XGA | HDR C1h | 12704 · 9.3.2.7 13560-13568 | vbe_render.c · 구현 | 스캔아웃 | |
| 8:8:8 (24bpp) / 8:8:8:8 (32bpp) — SR7[3:1] 로 구분 | HDR C5h + SR7[3:1] = 010 / 100 | 12710 · 9.3.2.10-11 13629-13660 · SR7 표 10657-10667 | vbe_render.c (`(sr07 & 0x0e) == 0x08` → 32) · 구현 | 스캔아웃 | |
| 5:5:5 + 256색 혼합 (b15 가 팔레트/직접 선택) | HDR b4 (D0h) | 12685-12689 · 9.3.2.6 13514-13549 | flat_row vbe_render.c (mix) (HDR[4] 이고 b15=1 이면 b7-0 팔레트 색인) · 구현 — cl46scn hdr_d0_mix | 스캔아웃 | ★13499-13500 "32K Color modes now use 5:5:5 with 256-Color Mix mode" — 순정 BIOS·드라이버의 32K 모드가 이 경로.  b15=0 픽셀만 그리는 앱은 차이가 없다 |
| 8비트 그레이스케일 · 3:3:2 직접색 | HDR C8h / C9h | 12714-12716 · 9.3.2.2-3 13428-13460 | dac_to_pixel vga_render_gfx.c (11xx1000 회색 · 11xx1001 3:3:2, 팔레트 우회) · 구현 — cl46scn hdr_c8_grey · hdr_c9_332 | 스캔아웃 | 비트 확장(상위 비트 복제)은 스펙 침묵 |
| DAC 전원 끔 | HDR C6h/C7h (b3-0 = 011X) | 12712, 12727-12729 · 9.2.9 13305 (예제 "power down DAC") | vga_display_blanked vga_raster.c (`(HDR & 0xCE) == 0xC6` → 검정) · 구현 — cl46scn hdr_c6_dac_off | 스캔아웃 (검은 화면) | GRE[2]/[1] 과 같은 효과(§12) |
| 예약 조합 | HDR b7-6=11, b3-0 = 001X·0100·101X·11XX | 12706-12720 | vbe_render.c (0xF → SR07 로 결정), 그 외 bpp 8 · 부분(0xF 규칙은 86Box 계보 — 스펙은 Reserved) | 스캔아웃 | 예약 조합의 화면은 스펙 침묵 — 판정에서 제외할 행 |
| 8bpp 클럭 2배 (> ~85 MHz) | HDR 4Ah/CAh + SR7 = 07h | 12698, 12722-12725 · 표 9-8 13371 (CAh) · 9.3.2.1 13412-13419 · 9.9.1.2 15856-15858 (CAh) | vbe_render.c (SR07[3:1]=011 이고 HDR b7=0 이면 폭 ×2) · 구현 — cl46scn hdr_4a_dbl8 통과 · hdr_ca_dbl8 SILENT (CAh 는 13371/15857 이 2배, 12716-12718 이 Reserved — 스펙 모순) | 스캔아웃 · 타이밍 | ★모순: HDR 표는 b7=0, b6=1, 1010 (= 4Ah, 12698) ↔ 표 9-8 · §9.9.1.2 는 CAh(13371, 15857).  4Ah 는 b7=0 이라 같은 표의 "0 X → VGA compatibility"(12696)와도 겹친다.  실 ROM 은 4Ah 를 쓴다(주석의 regdump) — 우리 규칙은 그 실측을 따랐다 |
| 클럭킹 모드 1/2 (16bpp DCLK 양에지/2배) | HDR b5 | 12662-12670 | 해당 없음 (내부 DAC — 화면 결과 같음) · 구현 | 관측 불가 | 외부 DAC 인터페이스 의미.  되읽기는 원시 저장이라 구현으로 셈 |

### 12. 확장 GR (GRC/GRD · GRE · GR16-GR1B) · DPMS · DDC

| 기능 | 레지스터 | 스펙 근거 | 우리 구현 | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| 색 키 / 크로마 키 비교값 · 마스크 | GRC · GRD | §8.22 11736-11751 · §8.23 11782-11785 | 원시 저장/되읽기 (vga_regs.c), 비디오 창 가림에 사용 (vga_render_gfx.c) ; GRC 리셋 FFh(11722-11729) — vga_regs.c · 구현 (그래픽 오버레이 쪽은 외부 P 버스 — 해당 없음) — cl46rb GRC · GRD 통과, cl46res grc_reset SILENT (POST 뒤라 리셋 값을 못 본다) | 되읽기 · 스캔아웃 (비디오 창) | 동작 판정은 파트 C |
| GR33 쓰기 허용 | GRE · b5 | 11816-11819 | cirrus_gr33_writable vbe.c (GRE[5] 또는 GR31[7]), I/O 쓰기 vga_regs.c · MMIO 3314 · 구현 — cl46rb GR33WP · cl46blt gr33_wp | 부작용 (GR33 되읽기) | BLT 레지스터 보호라 파트 B 와 경계 |
| 시스템 수준 전원 관리 (호스트 접근·리프레시 끔) | GRE · b4 | 11821-11838 | GRE[4]: 화면 갱신 끔 vga_display_blanked vga_raster.c, A0000 창 호스트 쓰기 버림 cirrus_gd54xx.c · 읽기 0xFF 381 (창 트랩 789), BAR0 선형 창도 내린다 — vga_dispmem_on vga_device.c 이 GRE[4] 를 보고 선형 창 매핑 vbe_lfb_reeval vbe.c 이 그것을 따른다, GRE 쓰기가 창을 다시 정한다 vga_regs.c · 구현 — cl46scn gre_b4_refresh_off · gre_b4_host_off · cl46res gre_b4_read_off · cl46vap gre_b4_lfb | 부작용 (A0000/LFB 읽기) · 스캔아웃 (검은 화면) | 절차가 "3DA[0] 0→1 두 번" 을 기다린다(11830) — 3DA 는 계속 돌아야 한다(우리 OK) |
| 정적 클럭 모드 | GRE · b3 | 11853-11856 | VCLK·MCLK 정지 → 3DA 상태 비트가 그 자리에 선다 (vga_regs.c); A0000 창 쓰기 버림 · 읽기 0xFF (cirrus_gd54xx.c · 381, 창 트랩 782) · 구현 — cl46res gre_b3_static | 타이밍 (3DA 정지) · 부작용 | "memory reads and writes are not valid" — 값은 미정이라 BAR0 선형 창의 쓰기가 먹는 것도 스펙을 어기지 않는다.  화면 출력은 스펙 침묵 |
| 정적 VSYNC / HSYNC (+DAC 전원 끔) = DPMS | GRE · b2, b1 | 11858-11868 · §9.10 15923-15947 | GRE[2]/[1] → DAC 끔과 같은 검정 (vga_display_blanked vga_raster.c, TRM 12727-12729 «identical») · 구현 — cl46scn gre_b2_dac_off · gre_b1_dac_off | 스캔아웃 (검은 화면) | DPMS 대기/일시정지/끔 = 이 두 비트의 조합(§9.10).  동기 신호 자체는 관측 불가 — 화면 꺼짐으로만 판정 |
| DCLK 출력 ÷2 | GRE · b0 | 11870-11874 | 원시 저장 · 해당 없음 | 관측 불가 | 외부 DAC 클럭 모드 |
| 활성 표시 줄 되읽기 (10비트) | GR16 · b7-0, GR17 · b1-0 | §8.25 11904-11918 · §8.26 11976-11977 | cirrus_line_counter vga_regs.c (3DA 와 같은 래스터 위상), GR16 = 하위 8비트 · GR17[1:0] = 상위 (1921-1929) · 구현 — cl46rb LINE | 되읽기 · 타이밍 | ★스펙이 "MMIO 로 못 읽는다, GR17 먼저" 의 읽기 순서까지 준다 — 래스터 위치를 폴링하는 드라이버·데모가 쓰면 0x3FF 로 고정 |
| GR17 기타 (INTR# 허용 · V-Port 인터럽트 · 피처 커넥터 입력 · 프로그래머블 출력) | GR17 · b2, b4, b3, b6-5 | 11950-11974 · §9.13.1 16164-16173 | GR17 원시 저장 (vga_regs.c), 읽기 b4 = 0 (V-Port 원천 없음) · b1-0 = 줄 카운터 (1928); b2 = INTR# 허용 (vbe.c) · 구현 — cl46rb GR17 (b6-5, b3) · cl46irq pin_off_default · pin_on | 되읽기 | b2 는 인터럽트 경로(§13)와 묶임 — 인터럽트가 없으니 b2 만 따로 판정할 의미는 되읽기뿐 |
| 확장 DRAM 제어 | GR18 · b6-0 | §8.27 12005-12076 ("reset to ‘0’") | 원시 저장/되읽기 (vga_regs.c) · 구현 — cl46rb GR18 (b3; b6-4/b2-0 은 안전상 제외) | 되읽기 | 동작(DRAM 타이밍·16비트 픽셀 버스)은 해당 없음 — 남는 판정은 R/W 되읽기 |
| GPIO 포트 구성 | GR19 · b5-0 | §8.28 12101-12130 | 원시 저장/되읽기 (vga_regs.c) · 해당 없음 — cl46rb GR19 통과 | 관측 불가 | GPIO 는 CF3/CF4/CF8 로 꺼진 구성 |
| 스크래치 패드 4/5 | GR1A · GR1B | §8.29 12156-12163 (R/W, 리셋 0) | 원시 저장/되읽기 (vga_regs.c) · 구현 — cl46rb GR1A · GR1B | 되읽기 | 86Box 계보는 GR16-1F 를 예약(0xFF)으로 둔다 |

(DDC 핀 · EDID 는 §6 SR8 행에, VBE/PM BIOS 기능은 §13 에 있다.)

### 13. PCI 구성 공간 · 문맥 기능 (인터럽트 · 식별 · BIOS ROM)

| 기능 | 레지스터 | 스펙 근거 | 우리 구현 | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| 제조사 ID 1013 · 장치 ID 00B8 | PCI00 · b15-0, b31-16 | §7.1 10003-10049 · 표 9-5 13112-13114 · §9.12 16157-16158 | cirrus_pci_init cirrus_gd54xx.c · 구현 | 되읽기 | |
| I/O 응답 허용 | PCI04 · b0 | 10099-10101 | 저장 (쓰기 마스크 0x23 vga_device.c); b0=0 이면 레거시 VGA 포트 읽기 0xFF · 쓰기 버림 (vga_pci_io_on vga_device.c → vga_regs.c · 2232) · 구현 — cl46res pci04_b0_wr · pci04_b0_rd | 부작용 (b0=0 에서 3C0-3DF 무응답이어야) | 설정 공간은 언제나 응답(10101) — 게이트는 VGA 포트 진입점에만 |
| 메모리 응답 허용 (MMIO 포함) | PCI04 · b1 | 10094-10097 "Memory-mapped I/O access is controlled with this bit" | vga_pci_mem_on vga_device.c — LFB 게이트 vbe_lfb_reeval vbe.c (선형 MMIO 창 §clmmio-pciaddr 도 이 슬롯에 매인다 3606), A0000 창 vga_mem.c · 1113 · cirrus_gd54xx.c · 319 · 381 · 783, B8000 MMIO vbe.c · 3537; PCI04 쓰기마다 창 재정산 vga_device.c · 구현 — cl46res pci04_b1_wr · pci04_b1_rd · pci04_b1_mmio.  표시 메모리 창(A0000 · 선형 창)은 vga_dispmem_on(vga_device.c)으로 MISC b1 · GRE[4] 와 AND | 부작용 | |
| DAC 섀도잉 | PCI04 · b5 | 10087-10090 | 저장만 · 해당 없음 | 관측 불가 | "쓰기는 래치하되 응답 안 함" — 버스 응답 수준 |
| 예약 비트 (24:6, 4:2) | PCI04 | 10085, 10092 "must be programmed to ‘0’" | **구현** — 상위 바이트 쓰기 마스크 0 (b15-8 읽기 전용 0, vga_device.c PCI_COMMAND+1) · 하위 바이트 0x23 (b5 · b1 · b0) | 되읽기 | 리셋 값(우리 0x0003 vga_device.c)은 스펙 표에 없음 — 스펙 침묵.  예약 비트는 «0 으로 써야» 라 쓰기 결과는 스펙 밖(cl46res 가 제외).  b8(SERR#)도 TRM 이 24:6 을 예약으로 적어(10069 · 10085) 세 카드 모두 읽기 전용 0 |
| DEVSEL 타이밍 = 01 | PCI04 · b26-25 | 10065-10066, 10082-10083 | vga_device.c (상태 0x0200) · 구현 | 되읽기 | |
| 클래스 코드 030000 · 리비전 | PCI08 | §7.3 10154-10160 | vga_device.c (리비전 0) · 구현 | 되읽기 | 리비전 "X"(10140-10147) — 값은 스펙 침묵 |
| 0Ch-0Fh 예약 = 0 | PCI0C | 표 9-5 13122 | Cirrus 는 쓰기 마스크 없음 → 0 (vga_device.c 은 ViRGE 전용) · 구현 | 되읽기 | |
| BAR0 하위 비트 (메모리 · 23:1 = 0) | PCI10 · b0, b23-1 | 10183-10204 | vga_device.c (b3-0 = 0), 1195-1200 (b23-1 쓰기 불가) · 구현 — cl46rb PCI10 | 되읽기 | 86Box 는 0x08(프리페치)을 답한다.  SeaBIOS 의 LFB 배정은 어느 쪽이든 같다(vga_device.c 주석) |
| BAR0 기준 · 16 MB 디코드 | PCI10 · b31-24 | 10191-10193 (리비전 A) | vga_device.c · 구현 | 되읽기 (크기 탐침) | 리비전 B 는 32 MB(§9 행) |
| VGA/MMIO 기준 (리비전 B, 4 KB) | PCI14 · b31-12 | §7.6 10280-10292 · 9.2.1.3 12942-12945 · 9.2.3 13066-13070 · 부록 A2 21053-21057 | 없음 — 0, 쓰기 불가 · 해당 없음 (리비전 B 전용 — 판정 규칙; 리비전 A + CF3=1 의 "All ‘0’s"(10241, 12887)와 일치 — cl46rb PCI14 통과) | 되읽기 · 부작용 (메모리 공간 VGA 레지스터 + BLT MMIO) | 리비전 A + CF3=1 이면 "All ‘0’s"(10241, 12887)라 우리 값과 일치 — 리비전 해석에 따라 갈리는 행 |
| GPIO 기준 (리비전 B) | PCI18 | §7.7 10313-10338 | 0 · 해당 없음 | 되읽기 | 모순: PCI18 표 "CF8=0,CF4=1 → memory / 1,0 → I/O"(10321-10331) ↔ 표 A2-2 "0,1 → 32 bytes I/O / 1,0 → 32 bytes memory"(21102-21108) |
| 서브시스템 ID | PCI2C-2F | §7.8 10353-10379 (리비전 B, ROM 7FFC-7FFE · 픽셀 버스) · 표 9-5 13134 (리비전 A: 0) | 0 (vga_device.c 은 S3 만 채움) · 구현 | 되읽기 | 리비전 A 기준 구현.  모순: 표 A2-1 이 PCI2E 를 두 번(ROM 7FFE, 픽셀 버스) 적음(21075-21077) ↔ §7.8 픽셀 버스 = 31:24(10354, 10368) |
| 확장 ROM 기준 · 허용 | PCI30 · b31-14, b0 | §7.9 10395-10413 · 9.2.8 13292-13295 "always 32 Kbytes" | pci_register_option_rom vga_device.c — 실 GD5446 ROM 이면 32 KB, 열린 VBIOS(SeaVGABIOS clext 40 KB)면 64 KB 디코드 · 부분(열린 VBIOS 축 64 KB — 의도적 편차; b0=1 이 "display memory is disabled"(10411-10412)하는 부작용 없음) — cl46rb PCI30 | 되읽기 (크기 탐침) · 부작용 | 의도적 편차: 열린 VBIOS(SeaVGABIOS clext, vga_device.c)가 64 KB.  모순: 기준 b31-14 (16 KB 정렬, 10395/10404) ↔ "32-Kbyte memory block"(10405) |
| 인터럽트 라인 | PCI3C · b7-0 | 10457 "no direct effect" | 쓰기 마스크 0xFF (vga_device.c), 리셋 0 (1050) · 구현 | 되읽기 | |
| 인터럽트 핀 = 01 (MD62 풀다운 = CF14=0) | PCI3D · b7-0 | 10452-10455 · §9.13.1 16165-16169 | vga_device.c (INTA) · 구현 | 되읽기 | 핀을 주장하면서 인터럽트를 한 번도 안 낸다 — 아래 행 |
| VGA 프레임 끝 인터럽트 (CR11 b4/b5 · FEAT b7 · GR17 b2 · INTR#) | — | §9.13 16164-16190 · CR11 6355-6362 · GR17 11970-11974 | 래치 vbe.c · 3C2 b7 1251-1255 · 핀 1211-1237 (GR17[2] ∧ ¬CR3F[5] ∧ 래치 ∧ ¬CR11[5] → INTA) · 구현 — cl46scn irq_* · cl46irq | 부작용 (IRQ) · 되읽기 (3C2 b7) | V-Port VREF 원천(CR3F[5]=1)은 입력이 없어 요청이 안 선다(cl46irq vref_src_off 통과 · vref_src_on SILENT) — 파트 C C75 |
| 칩 식별 절차 (PCI00 · SR6 · CR27 · BIOS Inquire VGA Type = 39h) | — | §9.12 16154-16160 | PCI00/CR27 구현(위), SR6 보류(§6 — 잠김 0x0F 는 탐지가 기대는 의도적 편차), BIOS 함수는 열린 VBIOS 의 몫 · 보류 | 되읽기 | SR6 의 잠김 되읽기 0x0F(우리) ↔ FFh(스펙) 가 탐지 분기를 바꿀 수 있다 |
| VBE/PM (DPMS) BIOS 기능 | INT 10h AX=4F10h | §9.10 15929-15931 · 부록 C3 29315-29370 | **구현** — 카드 ROM(CL-GD5436/46 PCI VGA BIOS 1.25, 5446bv.vbi 0x2d64-0x2de1)을 분석해 우리 VBIOS 를 같게: clext_vbe_pm (BL=0 → BX=0710h · ES:DI≠0 이면 014F · BL=1 BH=0/1/2/4 → SR14[2:0] 저장 + GRE[2:1] = 00/01/10/11 · BL=2 → BH=SR14[2:0] · 그 밖 BL 은 AX 그대로), 모드 설정이 GRE[2:1] 을 지운다.  전에는 SeaVGABIOS 공용 4F10 이 BX=0F30 · BDA 저장만 · GRE 미연결 · cl46res / cl46res-open vbepm_* (두 펌웨어 모두 6/6) | 부작용 (BIOS 반환값) · 스캔아웃 | 스크린세이버 절전이 동작 안 함(화면 계속 켜짐) — 기능 상실이지 깨짐은 아니다 |
| VGA 레지스터 재배치 (리비전 A, CF3=0) | PCI14 + CF8/CF4/CF3 | 9.2.1.2 12874-12938 · 표 9-2/9-3 | 해당 없음 (CF3=1 구성) | 관측 불가 | |
| 프레임 버퍼 표준 창 (A0000/B8000, 32K/64K/128K) | GR6 b3-2 | 9.2.7.1 13147-13150 | cirrus_decodes cirrus_gd54xx.c, cirrus_claim_bwindow 631-637 · 구현 | 부작용 | |
| 543X/'4X 호환 창 (64K 하나 또는 32K 둘) | GR9-GRB | 9.2.7.2 13152-13157 | §9 의 뱅킹 행들 · 구현 | 부작용 | 상세 의미는 "respective controller 의 매뉴얼 참조" — 이 TRM 만으로는 판정이 §8.19-8.21 범위로 한정 |

---

### 요약

#### 상태별 행 수 (총 192 행)

| 상태 | 행 수 |
|---|---|
| 구현 | 140 |
| 부분 | 24 |
| 없음 | 0 |
| 해당 없음 | 20 |
| 보류 | 8 |

여러 비트를 한 행에 묶은 경우(CR17 · CR1D · GR17 등)는 가장 약한 비트의 상태로 셌다.  "구현" 에는 스펙 침묵 영역에서 86Box 계보 동작을 하는 행(SR7[3:1]=001 클럭 ÷2, 커서 패턴 형식 등)이 들어 있다 — 스펙을 어기지 않을 뿐 스펙이 확인해 준 것은 아니다.

#### 의도적 편차 · 리비전 해석

- **리비전 A 로 행세.**  BAR0 16 MB, PCI14/18/2C = 0 이다.  CF3=1 구성이면 스펙과 일치한다.  리비전 B(32 MB · 4K MMIO BAR · 서브시스템 ID) 전용 행은 «해당 없음» 으로 둔다.
- **ROM BAR 64 KB (열린 VBIOS 축만).**  SeaVGABIOS clext 이미지가 40 KB 라 64 KB 를 디코드한다.  실 ROM 축은 스펙대로 32 KB 다.
- **8bpp 클럭 2배를 HDR=4Ah 로 판정.**  실 ROM 실측을 따랐다.  스펙 안에서 4Ah/CAh 가 모순이다.
- **16색 플레이너의 HW 커서 패턴을 2 MB−16 KB 에서 읽음.**  Bochs 계보에 실 Win3.1 드라이버 실측을 더한 규칙이다.  스펙 본문은 "VRAM 끝" 이다.

#### 스펙 내부 모순 (txt 줄)

1. CRTC 인덱스 폭: §4.20 "[5:0]"(5381-5397) ↔ CR50-CR5E 캡처 레지스터(9227-9816).  확장 장을 채택한다.
2. GR5 b2: §4.55 "Reserved"(7074, 7125) ↔ GRB "GR5[2] Enabled: Extended Write modes 4 and 5"(11690).  확장 장을 채택한다.
3. CR4: 본문 "extended with CR1A[4]"(5741) ↔ 표 4-2 H Sync Start 확장 없음(5478).  CR1A[4] 는 HBE b6 다(12217).
4. CR8: "Byte Pan [1:0]: This 10-bit field"(5956).  2비트 필드의 오기다.
5. CR11 인터럽트 비트: 표 9-44 "Enable CR11[4] / Clear CR11[5]"(16188-16190) ↔ CR11 본문 b5 = Disable, b4 = Clear(6355-6362).
6. AR14: "Color Bits C [5:4] … drive P[7:6]"(7630).  P[5:4] 의 오기다.
7. §4.13 3C9 "Pixel Data [7:0]" 8비트 R/W(5025-5043) ↔ 장 9 "three 6-bit color values"(13409-13411).
8. SR6: 리셋 표 0Fh(10602-10609) ↔ "any other value … returns ‘FFh’"(10617-10618).  리셋 값은 12h 도 FFh 도 아니다.
9. SR7 b7-4: LFB 허용(10648-10650) ↔ GRB "SR7[4] (least-significant bit of 1-Mbyte address page)"(11652-11653).
10. SR7 LFB "requests a 16-Mbyte space"(10650) ↔ 리비전 B PCI10 "32-Mbyte"(10194-10198, 21044-21047).  리비전 차이를 SR7 이 반영하지 않는다.
11. GR9/GRA/GRB 16K 단위:
    - GR9 "bits 6:0 … A[20:14] … 4 Mbytes"(11528-11529)
    - GRB "bits [6:0] … Address bits [21:14]"(11650-11651)
    - 표 8-3 OFF[7] → XMA[21](11570-11572)
    - GRA "2 Mbytes"(11609-11610)
12. HDR b6: "selected by the values set in bits 2:0"(12660) ↔ 확장 모드 필드 b3-0(12691-12692).
13. HDR 클럭 2배:
    - HDR 표 "0 1 1 0 1 0 Palette mode > 85 MHz"(12698, = 4Ah) ↔ 같은 표 "0 X → VGA compatibility"(12696).
    - 표 9-8 "CAh"(13371) · §9.9.1.2 "‘0xCAh’"(15857) ↔ 12698.
14. SR19: b7-0 "Signature Generator Result" 와 b1-0 "Byte Select" 가 같은 비트를 둘로 적는다(11366-11377).
15. MISC 클럭원 표 "EDCLK#=0, 0X → DCLK pin (DAC only)"(4726) ↔ 표 9-38 "0 0 X 00 → DAC = VCLK0, CRTC = DCLK pin"(15787).  어느 쪽이 DCLK 를 받는지가 반대다.
16. 표 9-38 15789 행 "1 1 X 01 → VCLK1 / DCLK pin".  EDCLK=1·SR1F[6]=1 이면 15783-15785 행(MCLK)과 충돌한다.  EDCLK=0 의 오기로 보인다.
17. §9.7.6 "programming GR81[5] to ‘1’"(15698).  GR18[5](12016)의 오기다.
18. PCI18 GPIO 구성: §7.7 표 "CF8=0,CF4=1 → memory / 1,0 → I/O"(10321-10331) ↔ 표 A2-2 "0,1 → 32 bytes I/O / 1,0 → 32 bytes memory"(21102-21108).
19. 표 A2-1 이 PCI2E 를 두 번 적는다(ROM 7FFE, Pixel Bus; 21075-21077) ↔ §7.8 픽셀 버스 = 31:24 = PCI2F(10354, 10368).
20. PCI30: 기준 "31:14"(10395, 10404, 16 KB 정렬) ↔ "contiguous 32-Kbyte memory block"(10405-10406) · "always 32 Kbytes"(13295).
21. HW 커서: SR13 "top (highest addressed 16 Kbytes) of display memory"(11130, 11134) ↔ 예제의 고정 `0x200000UL - 0x4000UL; // 2 MB`(16799).  예제가 2 MB 카드를 가정한 것일 수 있어 약한 모순이다.  32×32 적재 주석 "8 bytes from plane 0, followed by 8 bytes from plane 1"(16793-16794)은 32×32 행 폭(4 바이트)과 맞지 않는다.
22. CR1A b0: "Interlaced sync in Text mode"(12274) — 텍스트도 인터레이스 동기가 된다.  우리의 "텍스트면 비트 무시"(86Box 계보)와는 상충이 아니라 스펙 침묵(화면 높이 규칙)이지만, 판정 시 주의할 행이다.

---

---

## Cirrus Logic CL-GD5446 기능 카탈로그 — Part B: BitBLT 엔진

- 판정자 = 스펙: `docs/ref/datasheets/Cirrus-CL-GD5446-TRM.txt` (CL-GD5446 Technical Reference Manual, 1996-11, pdftotext). 아래 줄 번호는 모두 이 txt 의 줄 번호다. 확장 장(5 장 BitBLT 레지스터 · 8 장 확장 레지스터 · 9.2/9.4 프로그래밍 노트)이 4 장(IBM VGA 호환 페이지)과 갈리면 확장 장을 따른다.
- 우리 구현: BitBLT 엔진은 전부 `src/guest/vga/vbe.c` 에 있다 (`cl_rop` · `cl_blit_px` · `cl_color_expand` · `cl_key_pass` (투명 비교) · `cl_pattern_copy` · `cl_normal_blit` · 시스템→화면 스트림 `g_clms`/`cl_memsys_*` · 애퍼처 · `cl_blt_latch` · `cirrus_blt_start` · `cirrus_blt_status_write` · `cirrus_blt_autostart` · MMIO 창 `cl_blt_regs_write`/`cl_blt_regs_read`). I/O 경로는 `src/guest/vga/vga_regs.c` (GR 쓰기 · GR31 → `cirrus_blt_status_write` · GR 읽기 · GR0/GR1). A0000 창 / B8000 페이지 전달은 `src/guest/vga/cirrus_gd54xx.c`. 하드웨어 커서 그리기 `src/guest/vga/vga_render_gfx.c`, 주소 `cirrus_gd54xx.c`.
- 상태 정의: **구현** = 스펙 의미를 실행하는 코드를 확인함 · **부분** = 일부만(빠진 것 한 줄) · **없음** = 코드 없음 · **해당 없음** = 스펙상 동작이 없거나 정의되지 않음(또는 우리 모델 리비전에 없는 기능).
- 검증 채널: VRAM 산출 / 되읽기(I/O 3CFh · MMIO) / 상태 비트(GR31) / 관측 불가.
- ★계보: 엔진은 86Box `tools/86box/src/src/video/vid_cl54xx.c` 의 포팅이다(코드 주석이 함수 단위로 대응을 적는다). **86Box 와의 일치는 독립 증거가 아니다.** QEMU `docs/ref/qemu-master/hw/display/cirrus_vga.c` (+ `cirrus_vga_rop.h`, `cirrus_vga_rop2.h`) 는 별 계보이지만 스펙과 다른 곳이 있다(§5 0x90/0xDA) — QEMU 일치도 정본이 아니다.

### 0. 전역 사실 (모든 행에 영향)

| # | 사실 | 근거 |
|---|---|---|
| G1 | **제어 레지스터는 이중 버퍼다 (§blt-dbuf).** 스펙(1361-1365, 13850-13862)대로 START 때 레지스터 세트를 래치하고(`cl_blt_latch`), 진행 중인 블릿(시스템 소스 스트림 포함)은 그 래치한 세트로 걷는다 — 블릿 중 레지스터 쓰기는 다음 세트가 된다. BUSY 중 AutoStart 는 대기열에 한 세트를 두고(GR31[4]), 앞 블릿이 끝나면 시작한다(§4). 86Box 는 청크마다 라이브 레지스터를 다시 래치한다 — 여기서 갈린다. | vbe.c `cl_blt_latch` · `cl_blt_complete` · `cirrus_blt_autostart` — cl46bx as_* |
| G2 | **VRAM 소스 블릿은 START 쓰기 안에서 동기 완료**한다 → GR31[0]/[1] 은 같은 쓰기 안에서 섰다가 지워진다. 시스템 소스(GR30[2])만 비동기: START 가 «무장» 만 하고 데이터가 사각형을 채울 때까지 BUSY. | vbe.c |
| G3 | **우리는 Revision A 모양이다.** BAR0 = 16 MB (`pci_set_writable` 0xFF000000 마스크, vga_device.c), PCI14 BAR 없음. Rev B 의 32 MB PCI10(13179-13183, 21044-21051)·PCI14 MMIO(10270-10292, 21053-21057)·GR31[6] Rev B 뜻(8183-8192)은 «해당 없음» 으로 둔다. Rev A 쪽 뜻(GR31[6] = BC000 창 8178-8182, 13287-13290)이 판정 기준. | vga_device.c |
| G4 | **레지스터 값에 비트 폭 마스크가 없다.** 폭·피치 13 비트(7803, 7869, 7902), 높이 11 비트(7836-7837), 주소 22 비트(7935-7936, 7968-7969)인데 `cl_blt_latch` 는 GR21/23/25/27 의 상위 비트까지 그대로 합친다(폭 16 비트, 주소 24 비트 → VRAM 마스크로만 감김). 86Box `gd543x_mmio_write` 는 0x1fff/0x7ff/0x3fffff 로 자른다. 스펙 밖 상위 비트의 효과는 스펙 침묵이라 그대로 둔다(cl46bx mask_* SILENT). | vbe.c `cl_blt_latch`; 86Box vid_cl54xx.c |
| G5 | MMIO 읽기는 0x40(GR31)만 실제 값, 나머지는 0xFF. 스펙: MMIO 는 GR31 외 write-only, 읽으면 «indeterminate» (12958-12960) → 합치. I/O(3CFh) 읽기는 저장값 그대로(12961 «ordinary I/O can still be used, including read cycles» 와 합치). | vbe.c; vga_regs.c |
| G6 | 우리 포팅이 **86Box 와 갈린 곳**: 화면→화면 색 키 투명 비교(§9) · 이중 버퍼 래치(G1) · A0000 뱅크 창 시스템 소스 스트림(§11) · BC000 aperture2(§11) · 스트림 중 애퍼처 0 읽기 = VRAM(§12) · 비트 폭 마스크 없음(G4). 이 행들에서는 86Box 대조가 «독립 증거가 아님» 이전에 «같은 코드도 아님» 이다. | 각 절 |
| G7 | 스펙에는 **BitBLT 인터럽트가 없다**: 내부 인터럽트 원천은 VGA 프레임 끝과 V-Port VREF 뿐(16175-16190). 완료 통지는 GR31 폴링(13837-13845) 또는 PCI retry(13898-13905). | — |

### 1. MMIO 레지스터 창 (SR17 · B8000 · 선형 애퍼처 끝 · PCI14)

| 기능 | 레지스터 · 비트/값 | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| MMIO 켜기 | SR17[2]=1 | §8.13 11248-11253; §9.2.2 12953; §9.4.3.4 13908-13910 | **부분** — 켜기는 SR17[2] 를 보지만 SR7[0](확장 모드)도 함께 요구한다 vbe.c | 되읽기(GR31 @0x40) · VRAM 산출 | 스펙은 모드 조건을 두지 않는다. SR7[0] 조건은 86Box `gd543x_recalc_mapping` 계보. VGA 모드에서 SR17[2]=1 이면 스펙상 B8000 이 레지스터인데 우리는 아니다 — 판정 가능 |
| B8000 배치 | SR17[6]=0 → 256 B @000B8000 | 12953-12955, 13911, 11239-11240 | **구현** — B8000-BBFFF 16 KB 를 등록하고 (cirrus_update_mmio vbe.c) 오프셋 `w & 0xFF` 로 같은 256 B 블록에 별칭, 그 위는 버림 (cirrus_blt_mmio_write/read 3519-3539); 창 콜백도 B8000-BBFFF 를 넘긴다 cirrus_gd54xx.c · 583 — cl46bx mmio_s2s · mmio_cx_pat · mmio_gr31_* · cl46res mmio_alias_rd_b8140 · mmio_alias_rd_bbf40 · mmio_alias_wr_baa40 · mmio_noalias_bc040 통과 | 되읽기 · VRAM 산출 | 스펙: «256-byte block is aliased every 256 bytes from 000B8000h–000BBF00h» (12954-12955).  86Box 는 B8000-B80FF 한 장(UPSTREAM-DEFECTS §1.29) |
| 선형 애퍼처 끝 배치 | SR17[6]=1 + 선형 → 채워진 메모리의 마지막 256 B, **각 4 MB 애퍼처마다** | 12955-12957, 13911-13915 (그림 9-17 13926-13944), 11240-11241 | **부분** — 애퍼처 0 의 마지막 페이지만 트랩 vbe.c; 애퍼처 1-3 의 끝 256 B 는 VRAM 으로 감긴다 vbe.c | 되읽기 · VRAM 산출 | «the upper 256 bytes of frame buffer is not accessible» (12957) — 애퍼처 0 에서는 합치 |
| SR17[6] 은 선형 꺼짐이면 무시 | SR17[6]=1, SR7[7:4]=0 | 11236-11238 «If memory-mapped I/O or linear addressing is not enabled, this bit is ignored» | **부분** — 우리는 SR17[6]=1 이면 B8000 을 내려놓는다 vbe.c; 선형이 꺼져 있으면 어느 쪽에도 창이 없다 | 되읽기 | 스펙상 이 경우 B8000 이 레지스터여야 한다 — 판정 가능 |
| 오프셋 표 0x00-0x1D, 0x40 | 표 9-4 | 12975-13064 | **구현** — vbe.c (0x00/01/02/03 = GR0/10/12/14, 0x04-07 = GR1/11/13/15, 0x08-0x1B, 0x1C/1D = GR34/35, 0x40 = GR31) | 되읽기(I/O 로) · VRAM 산출 | Rev A 오프셋. 0x13(GR2B)·0x19 예약 → 무시 ✓ |
| 오프셋 0x20/0x21 | 표 9-4: 0x20-0x3F Reserved | 13060 | **해당 없음** — 우리는 GR38/39 로 저장만 vbe.c; 투명 비교에서는 뺐다(cl_key_pass vbe.c) | VRAM 산출 | 5446 TRM 에 없는 GD5436/QEMU 계보 레지스터.  예약 오프셋을 써도 이제 투명 비교는 안 바뀐다 |
| 바이트/워드/더블워드 쓰기 | — | 12958, 13069 | **구현** — 바이트로 쪼개 순서대로 vbe.c | 되읽기 | |
| MMIO 읽기 | GR31 만 R/W | 12958-12960 | **구현** — 0x40 = GR31, 나머지 0xFF vbe.c | 되읽기 | G5 |
| MMIO 로만 AutoStart 가능 | — | 13909-13910 «Memory-mapped I/O must be enabled to use AutoStart» | **구현** — 자동 시작 트리거는 MMIO 0x12 에만 있다 vbe.c; I/O GR2A 쓰기는 저장만 vga_regs.c | 상태 비트 · VRAM 산출 | |
| 0x3F «대기» 쓰기 | MMIO 0x3F, 값 무관 | 13990-13991 | **해당 없음** — 무시 (cirrus_mmio_blt_write1 vbe.c 에 0x3F 갈래 없음; 대기열은 §4 AutoStart 가 소유) | 관측 불가 | 13060 은 0x3F 를 예약이라 한다(모순 목록) |
| Rev B: PCI14 + 0x100 | PCI14 | 13066-13070, 10280-10288, 21053-21057 | **해당 없음** (G3: Rev A 모델, PCI14 없음) | — | |

### 2. 파라미터 레지스터 (GR20-GR2F)

| 기능 | 레지스터 · 비트/값 | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| 폭 = 바이트 수 − 1 | GR20-21 [12:0] (MMIO 08-09) | §5.2 7803-7809; §9.4.1 13741-13758 | **구현** — W−1 의미 (루프 `<=`) vbe.c; 13 비트 위 비트는 자르지 않는다(cl_blt_latch 3034) — 스펙 침묵 (cl46bx mask_width_b13 SILENT) | VRAM 산출 | 폭은 «픽셀이 아니라 바이트» (13741) — 정확 계산 가능 |
| 높이 = 줄 수 − 1 | GR22-23 [10:0] (MMIO 0A-0B) | §5.3 7836-7842; 13759-13764 | **구현** — H−1 vbe.c; 11 비트 위 비트는 안 자른다 — 스펙 침묵 (cl46bx mask_height_b11 SILENT) | VRAM 산출 | |
| 목적 피치 | GR24-25 [12:0] (MMIO 0C-0D) | §5.4 7869-7875; 13765-13778 | **구현** — 줄마다 더함 vbe.c; 위 비트 스펙 침묵 (cl46bx mask_dpitch_b13 SILENT) | VRAM 산출 | |
| 소스 피치 | GR26-27 [12:0] (MMIO 0E-0F) | §5.5 7902-7908; 13775-13778 | **구현** — 화면→화면에서만 사용 vbe.c; 위 비트 스펙 침묵 (cl46bx mask_spitch_b13 SILENT) | VRAM 산출 | 시스템 소스·색 확장·패턴에서는 «don't care» (13775-13777) → 우리도 안 씀 ✓ |
| 목적 시작 주소 | GR28-2A [21:0] (MMIO 10-12) | §5.6 7935-7941; 13738-13740 | **구현** — VRAM 마스크로 감김 vbe.c | VRAM 산출 | 4 MB 카드에서 22 비트 = VRAM 마스크. GR2A[7:6] 은 4 MB 너머라 마스크로 사라짐 |
| 소스 시작 주소 | GR2C-2E [21:0] (MMIO 14-16) | §5.7 7968-7976; 13731-13737 | **구현** — vbe.c | VRAM 산출 | 패턴 복사 때 하위 비트 = 패턴 오프셋(§8) |
| GR2F[2:0] 목적 쓰기 마스크 (왼쪽 n 픽셀 금지) | GR2F[2:0] (MMIO 17) | §5.8 8003-8004, 8023-8027; §9.4.8 14268-14271 | **구현** — `pattern_x = (mask&7)*pw` 바이트, 색 확장·패턴에서만 vbe.c; 적용 2277-2279, 2322, 2579-2582 | VRAM 산출 | 정확 계산 가능: 매 줄 처음 n 픽셀 VRAM 불변 |
| GR2F[4:3] packed-24 확장 (5 비트 바이트 수) | GR2F[4:0] (24 bpp) | 8019-8021, 8025-8026, 14270-14271 | **구현** — 24 bpp 면 `mask & 0x1f` 바이트 vbe.c | VRAM 산출 | |
| GR2F 는 색 확장·패턴 블릿에서만 | 일반 블릿 | 8024 «for a color-expanded or pattern copy BitBLT» | **구현** — 그 밖엔 `pattern_x = 0` vbe.c | VRAM 산출 | |
| GR2F[6:5] 시스템→화면 줄 첫 바이트 위치 | GR2F[6:5] | 8013-8017; §9.4.5 14028-14035 | **구현** — 줄 첫 dword 의 앞 n 바이트는 목적지에서 클립(목적지 n 바이트 건너뜀) vbe.c — cl46bx sys_gr2f1_a0k · sys_gr2f3_a0k · sys16_gr2f2_a0k · cl46blt sys_gr2f2_a0k | VRAM 산출 | ★86Box 는 첫 유효 바이트를 GR28 주소에 쓴다(vid_cl54xx.c, UPSTREAM-DEFECTS §1.24).  QEMU 는 이 필드를 아예 안 본다(rop2.h) |
| GR2F[6:5]≠0 이면 색 확장에 GR33[0]=1 필수 | | 8016-8017, 8412-8413, 14030-14031 | **해당 없음** — GR33[0]=0 과의 조합은 스펙상 금지; 우리는 바이트 단위 경로에서 [6:5] 를 무시 vbe.c | — | |
| GR2F[7] 예약 | | 7993, 8011 | **해당 없음** | — | |

### 3. GR30 BLT Mode (MMIO 18)

| 기능 | 레지스터 · 비트/값 | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| 색 확장 켜기 | GR30[7]=1 | 8058-8065; §9.4.7 14180-14188 | **구현** — VRAM 소스 vbe.c, 패턴 2264-2268, 시스템 소스 2559-2561 | VRAM 산출 | §7 |
| 색 확장 비트 순서: 첫 소스 바이트의 MSB = 첫 픽셀 | GR30[7] | 8062-8063; 그림 9-19 14421-14440 «Higher-numbered bits within each byte … further to the left» | **구현**(VRAM 소스·패턴·바이트 단위 스트림) — `0x80 >> n` vbe.c; 바이트 단위 스트림 2554, 2643-2645 · **부분**(dword 단위 스트림, §11) | VRAM 산출 | |
| 화면 소스 색 확장: 소스 피치 무시 (바이트 연속) | GR30[7], GR30[2]=0 | 8063-8064; 13775-13777 | **구현** — 줄 끝에 남은 비트가 있으면 다음 바이트로 vbe.c | VRAM 산출 | 화면 소스는 줄마다 바이트 경계로 맞춘다(우리 2340) — 스펙은 «linear string of bytes» 만, 줄 끝 비트 처리는 시스템 소스(GR33[0])에만 명시 → 줄 끝 처리 판정은 부분적 |
| 8×8 패턴 복사 | GR30[6]=1 | 8067-8083; §9.4.8 14228-14271 | **구현** — vbe.c | VRAM 산출 | §8 |
| 색 확장 폭 | GR30[5:4] 00/01/10/11 = 8/16/24/32 bpp | 8098-8109; 표 9-12/9-13 14194-14219 | **구현** — vbe.c | VRAM 산출 | |
| 투명 켜기 | GR30[3] | 8113-8123; §9.4.9 14273-14283 | **구현** — 색 확장 투명 vbe.c; 색 키 투명은 화면→화면 2470-2492 · 패턴 2430-2432 · 시스템 소스 2762 · 2805-2819 (픽셀 전체 비교, §9) | VRAM 산출 | |
| 소스 = 시스템 메모리 | GR30[2]=1 | 8125-8132; §9.4.5 13999-14035 | **구현** — 선형 애퍼처 경로 vbe.c · 애퍼처 1-3 2964-2968 · A0000 창 cirrus_gd54xx.c → vbe.c (스트림 동안 창을 엔진이 소유 cirrus_gd54xx.c) — cl46blt sys_lfb · sys_copy_a0k · sys_status_pending | VRAM 산출 · 상태 비트 | |
| 소스 = 화면 | GR30[2]=0 | 8133-8134 | **구현** — vbe.c | VRAM 산출 | |
| GR30[1] 예약(0 이어야) | GR30[1] | 8136 | **해당 없음** — 우리는 86Box/QEMU 계보의 MEMSYSDEST(화면→시스템)로 해석해 블릿을 버린다 vbe.c | — | 5446 스펙에는 화면→시스템 블릿이 없다 |
| 방향 | GR30[0]=1 감소 | 8138-8142; §9.4.10 14285-14321 | **구현** — vbe.c | VRAM 산출 | §10 |

### 4. GR31 Start/Status (MMIO 40) · 동기화

| 기능 | 레지스터 · 비트/값 | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| START | GR31[1]=1 → 시작, 끝나면 0 | 8227-8228; §9.4.3.1 13837-13841 | **구현** — 0→1 에지에서 BUSY 세우고 실행 vbe.c; 끝나면 지움 2421-2424, 2861 | 상태 비트 · VRAM 산출 | ★에지 트리거(86Box 계보): 이미 1 인 START 를 다시 1 로 써도 안 돈다. 스펙은 «set to 1» 만 — 우리는 완료 시 지우므로 정상 순서에선 차이 없음 |
| BLT Status (RO) | GR31[0] | 8230-8231; 13843-13845 «read-only copy of GR31[1]» (버퍼 없을 때) | **구현** — VRAM 블릿은 쓰기 안에서 1→0 (G2); 스트림은 끝까지 1 vbe.c | 상태 비트 | 쓰기 값의 bit0 은 이제 저장되지 않는다(vbe.c — 아래 행) |
| GR31[0]/[4] 는 읽기 전용 | 쓰기 무시 | 8162, 8166 «(Read-only)» | **구현** — 쓰기는 BUSY · FIFOUSED 를 엔진 값으로 둔다 vbe.c — cl46blt gr31_ro_bits · gr31_idle | 되읽기 | GR31=0x11 쓰기 직후 읽기 → 스펙 0x00(유휴) — 판정 가능 |
| RESET | GR31[2]=1 | 8224-8225; 13846-13848 | **구현** — 0→1 에지에서 스트림 중단 + 상태 지움 vbe.c | 상태 비트 | RESET 비트 자체는 저장된 채 남는다(되읽기 1). 스펙 침묵 |
| 버퍼 레지스터 상태 | GR31[4] | 8218-8220; 13859-13862 | **구현** — 대기열에 세트가 있으면 1 vbe.c, 그 세트가 시작되면 0 (cl_blt_complete 2619-2629 → 2613-2616) — cl46bx as_db_st_buf · as_db_st_run · as_db_st_done | 상태 비트 | |
| AutoStart | GR31[7]=1: 엔진 유휴 + 버퍼에 파라미터 → 자동 시작 | 8173-8176; §9.4.3.2 13855-13875, 그림 9-16 13878-13896 | **구현** — MMIO 0x12(GR2A) 쓰기: 유휴면 즉시 시작, BUSY 면 대기열 → 끝나면 시작 vbe.c — cl46bx as_idle_s2s · as_db_first · as_db_second | VRAM 산출 · 상태 비트 | 대기 중인 세트가 있을 때 셋째 적재는 실기에서 PCI retry(13886-13893) — 우리는 쓰기를 멈출 수 없어 대기 세트를 새 것으로 바꾼다(`g_blt_refused_busy` 계수) |
| AutoStart 트리거 바이트 | 목적 주소 쓰기 | 13903-13904 «write the Destination Address (offset 10h) last» | **부분** — 0x12 바이트 쓰기만 트리거 vbe.c; dword @0x10 은 0x12 를 포함하므로 발화 | VRAM 산출 | 0x10 단일 바이트 쓰기로 끝내는 게스트는 시작 안 됨 — 스펙은 «offset 10h» 를 dword 묶음으로만 말한다(판정 애매) |
| AutoStart 가 GR33 쓰기 허용 | GR31[7]=1 | 8175 | **구현** — cirrus_gr33_writable vbe.c (GR31[7] 이면 GR33 쓰기 허용) | — | §6 GR33 쓰기 보호 행 |
| PCI retry (버퍼 찼을 때 레지스터 쓰기) | GR31[4]=1 중 MMIO 쓰기 | §9.4.3.3 13898-13905 | **해당 없음** — 버스 수준 거동, 버퍼 없음 | 관측 불가 | 버퍼 레지스터는 한 세트 — 대기 중 둘째 적재는 덮어쓴다(§4 AutoStart 비고) |
| Pause | GR31[5]=1: 프레임버퍼 쓰기는 일반 쓰기 | 8207-8216; 13992-13995 | **구현** — A0000 창(cirrus_memsys_take_window_byte vbe.c) · 애퍼처 1-3 (cl_aperture_write 3214) · 애퍼처 0 트랩 경로(cl_memsys_write 3148-3158 — GR31[5] = 1 이면 일반 VRAM 쓰기) 모두 Pause 를 본다; BC000(GR31[6]) 창은 표시 메모리가 아니라 그대로 소스 — cl46res pause_wr · pause_img (A0000) · cl46vap pause_lfb_wr · pause_lfb_img (선형 애퍼처 0) | VRAM 산출 | 86Box 는 선형 쓰기 전부에서 본다(vid_cl54xx.c) |
| GR31[6] System Source Location (Rev A) | GR31[6]=1 → 색 확장 스트림은 BC000-BFFFF 로 | 8178-8182; §9.2.7.5 13287-13290; 13976-13986 | **구현** — START 때 래치(색 확장일 때만 g_clms.alt, cl_memsys_arm vbe.c), 무장 동안 BC000-BFFFF 4 페이지를 트랩 cl_memsys_trap 2864-2878, A0000 창 콜백이 BC000-BFFFF 를 넘김 cirrus_gd54xx.c · 529-530 → cirrus_memsys_alt_take vbe.c; 그동안 선형 애퍼처·A0000 창 쓰기는 일반 메모리 쓰기 (3126-3129 · 3188-3191 의 `!g_clms.alt`) — cl46res bc000_a0000_wr · bc000_img | VRAM 산출 | 86Box 는 aperture2_mapping @0xbc000 (vid_cl54xx.c) 인데 이 시험(8 bpp 색 확장)에서 A0000 쓰기를 소스로 먹는다 (UPSTREAM-DEFECTS §1.32) |
| GR31[6] (Rev B) | 둘째 16 MB 창 | 8183-8192; 21048-21051 | **해당 없음** (G3) | — | |
| GR31[3] 예약 | | 8163, 8222 | **해당 없음** — 저장됨 | — | |
| 블릿 중 레지스터 재프로그램 | 이중 버퍼 | 1361-1365 | **구현** — 스트림은 시작 때 래치한 세트(`g_clms.c`)로 걷는다 vbe.c (§blt-dbuf) — cl46bx as_db_first · as_db_second | VRAM 산출 | 86Box 는 청크마다 다시 래치한다(UPSTREAM-DEFECTS §1.24) |
| GR31 I/O = MMIO 0x40 같은 구현 | GR31 (MMIO 40) | 4083, 13062 | **구현** — vga_regs.c → vbe.c | 상태 비트 | |
| BUSY 시간 | — | 스펙은 시간 보장을 주지 않는다 | **해당 없음** — VRAM 블릿은 0 시간 (G2) | 상태 비트 | 폴링 루프는 첫 읽기에 0 을 본다 — 스펙상 허용 |

### 5. GR32 ROP (MMIO 1A) — 16 개 두 피연산자 ROP

스펙: «selects one of 16 two-operand ROPs» (8258); 소스 ROP 와 패턴 ROP 가 같은 코드를 쓴다(8264-8266, 14039-14041); 표 5.11 (8268-8354, 28 행) · 표 9-10 (14045-14125) · 진리표 9-11 (14132-14168). **세 표를 기계 대조한 결과 28/28 행이 RPN ↔ Microsoft ROP3 바이트 ↔ GR32 코드 ↔ 표 9-11 진리값에서 서로 일치**한다(P=F0/S=CC/D=AA 로 평가). 우리 `cl_rop` (vbe.c) 은 16/16 코드가 스펙 진리값과 일치. 아래 «S» 는 패턴 복사 때 P.

| 기능 | 레지스터 · 비트/값 | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| 0 (BLACKNESS) | 00 | 8272, 14051, 14138 | **구현** — vbe.c | VRAM 산출 | 진리 0000 |
| ~S·~D (DSon/DPon, NOR) | 90 | 8274, 8280, 14055, 14140 | **구현** — `~(src|dst)` vbe.c | VRAM 산출 | ★QEMU 는 0x90 = `~s | ~d` (NAND) — cirrus_vga.c → **QEMU 가 스펙과 반대** |
| ~S·D (DSna/DPna) | 50 | 8276, 8282, 14059, 14142 | **구현** — vbe.c | VRAM 산출 | |
| ~S (Sn/Pn) | D0 | 8278, 8284, 14063, 14144 | **구현** — vbe.c | VRAM 산출 | |
| S·~D (SDna/PDna) | 09 | 8286, 8288, 14067, 14146 | **구현** — vbe.c | VRAM 산출 | |
| ~D (Dn, DSTINVERT) | 0B | 8290, 14071, 14148 | **구현** — vbe.c | VRAM 산출 | 색 확장·패턴과는 쓰지 말 것(8258-8259, 14042-14043) |
| S xor D (DSx/DPx) | 59 | 8292, 8296, 14075, 14150 | **구현** — vbe.c | VRAM 산출 | |
| ~S+~D (DSan/DPan, NAND) | DA | 8294, 8317, 14079, 14152 | **구현** — `~(src&dst)` vbe.c | VRAM 산출 | ★QEMU 는 0xDA = `~s & ~d` (NOR) cirrus_vga.c — 스펙과 반대 |
| S·D (DSa/DPa, SRCAND) | 05 | 8319, 8323, 14083, 14154 | **구현** — vbe.c | VRAM 산출 | |
| S xnor D (DSxn/PDxn) | 95 | 8321, 8325, 14087, 14156 | **구현** — vbe.c | VRAM 산출 | |
| D (NOP) | 06 | 8327, 14091, 14158 | **구현** — vbe.c | VRAM 산출 | |
| ~S+D (DSno/DPno, MERGEPAINT) | D6 | 8329, 8331, 14095, 14160 | **구현** — vbe.c | VRAM 산출 | |
| S (SRCCOPY/PATCOPY) | 0D | 8333, 8339, 14112, 14162 | **구현** — vbe.c | VRAM 산출 | |
| S+~D (SDno/PDno) | AD | 8335, 8341, 14116, 14164 | **구현** — vbe.c | VRAM 산출 | |
| S+D (DSo/DPo, SRCPAINT) | 6D | 8337, 8343, 14120, 14166 | **구현** — vbe.c | VRAM 산출 | |
| 1 (WHITENESS) | 0E | 8345, 14124, 14168 | **구현** — vbe.c | VRAM 산출 | |
| 나머지 240 개 코드 | 그 밖 | 표에 없음 | **해당 없음** — 우리는 SRCCOPY 로 vbe.c | — | 스펙 정의 없음 |
| 바이트 단위 비트 연산 | — | 14127-14130 | **구현** — 바이트별 `cl_rop` 호출 (모든 bpp) vbe.c | VRAM 산출 | 비트 연산이라 깊이 무관 |
| 소스 없는 ROP + 색 확장/패턴 | 0/1/D/~D | 8258-8259, 8069-8070, 14042-14043, 14184-14185, 14241-14242 | **해당 없음** — 금지 조합 | — | |

### 6. GR33 BLT Mode Extensions (MMIO 1B)

| 기능 | 레지스터 · 비트/값 | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| GR33 쓰기 보호 | GR31[7]·(CR5E[5] 또는 GRE[5]) | 8379-8380; 8175; §8.24 GRE[5] 11802, 11816-11819 | **구현** — GRE[5] 또는 GR31[7] 일 때만 저장 vga_regs.c, vbe.c · 3314 — cl46rb GR33WP · cl46blt gr33_wp | 되읽기(I/O) · VRAM 산출 | 조건식 자체가 스펙 내 모순(모순 목록) — 너그러운 쪽(GRE[5] 또는 GR31[7])을 쓴다.  cl46rb GR33 행은 SILENT |
| Solid Color Fill | GR33[2]=1 (GR30[7]=GR30[6]=1, GR30[3]=0) | 8395-8399; §9.4.11.1 14325-14331 | **구현** — 패턴 비트를 늘 1 로 vbe.c | VRAM 산출 | 정확 계산 가능: 「패턴이 전부 1 인 색 확장 패턴 복사」와 같은 결과(ROP 적용) |
| 색 확장 반전 | GR33[1]=1 | 8401-8403; 14221-14222 | **부분** — 투명 색 확장에서만 반전 vbe.c; 불투명 색 확장은 fg/bg 를 바꾸지 않는다(2660 의 색은 반전 전 비트, 2681 은 클립·투명 판정용) | VRAM 산출 | 5.12 는 «with transparency» 로 한정, 9.4.7 은 일반(1→bg, 0→fg). 확장 장끼리 모순 → 불투명 경우 판정 불가; 투명 경우 정확 판정 가능 |
| 배경 전용 클리핑 | GR33[3]=1 | 8391-8393; 8026-8027 | **구현** — 화면 소스 색 확장 vbe.c, 패턴·시스템 소스 cl_blit_px 2347 · 2354-2355 — cl46blt cx_s2s_bgclip3 · cl46bx solid_bgclip3 | VRAM 산출 | 판정 가능: 화면 소스 색 확장 + GR2F=3 + GR33[3]=1 → 처음 3 픽셀 중 전경은 써져야 함 |
| 소스 데이터 단위 | GR33[0] 0=바이트, 1=dword | 8405-8413; 14012-14019 | **구현** — vbe.c | VRAM 산출 | §11 |
| BLT 동기 화면 전환 | GR33[4]=1 + CR5E[2:0]=111 | 8386-8389; §9.4.11.4 14361-14365; 9894; (비디오 CR5E[5:4]=11 9854, 14721) | **구현** — 블릿이 끝날 때마다(cl_blt_complete vbe.c) CR5E[2:0]=111 이고 GR33[4]=1 이면 표시 버퍼를 바꾼다 (cirrus_blt_done_flip cirrus_gd54xx.c → cirrus_start_latch 856-860: 버퍼 1 = 프레임 버퍼 0, 버퍼 2 = Screen Start A) — cl46res gr33b4_flip | 스캔아웃 (디스플레이 시작 주소) | 처음에 어느 버퍼가 보이는지는 스펙 침묵.  비디오 창 쪽(CR5E[5:4]=11)은 파트 C C19 |
| GR33[7:5] 예약 | | 8371, 8384 | **해당 없음** | — | |

### 7. 색 확장 · 전경/배경 색 (GR0 · GR1 · GR10-GR15)

| 기능 | 레지스터 · 비트/값 | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| 8 bpp: FG = GR1, BG = GR0 (8 비트 전부) | GR0/GR1 (MMIO 00/04) | 7748-7766; 6879, 6914 «all eight bits»; 표 9-12/13 14198, 14213 | **구현** — GR0/GR1 8 비트 원값 저장 vga_regs.c; latch vbe.c | VRAM 산출 | GRB[2] 와 무관하게 8 비트를 쓴다 — 11691-11692(GRB[2] 가 GR0/1 을 8 비트로 확장)와의 긴장은 모순 목록 |
| 16 bpp: 하위 GR1/GR0, 상위 GR11/GR10 | GR10/11 (MMIO 01/05) | 7758-7768; 14200, 14215 | **구현** — 바이트 레인 `c >> (shift*8)` vbe.c | VRAM 산출 | 정확 계산 가능 |
| 24 bpp: FG = GR1(B)/GR11(G)/GR13(R) | GR13 (MMIO 06) | 7758-7762; 14202 | **구현** — vbe.c | VRAM 산출 | |
| 24 bpp 는 투명 필수 (배경 없음) | GR30[3]=1 | 7766-7772, 8118-8119, 14191-14192, 14217, 14277 | **해당 없음** — 불투명 24 bpp 에서 우리는 GR0/10/12 를 배경으로 쓴다 vbe.c | — | 스펙상 정의 없음 |
| 32 bpp: FG GR1/11/13/15, BG GR0/10/12/14 | GR14/15 (MMIO 03/07) | 7758-7773; 14204, 14219 | **구현** — vbe.c | VRAM 산출 | 7764 «FR Alpha» 는 FG 오기 |
| 투명 색 확장: 0 비트 = 안 씀, 1 = 전경 | GR30[7]=GR30[3]=1 | 8113-8116; 14223-14226; 14276-14277 | **구현** — vbe.c | VRAM 산출 | 모든 깊이 (14225) |
| 불투명 색 확장: 0 비트 = 배경 | GR30[3]=0 | 8117-8118 | **구현** — vbe.c | VRAM 산출 | |
| 색 확장은 증가 방향만 | GR30[0] | 8060, 8141-8142, 14303-14304 | **구현** — 색 확장이면 `dir=+1` 강제 vbe.c | VRAM 산출 | 감소 지정은 스펙상 금지 → 우리 거동은 판정 대상 아님 |
| 화면 소스 색 확장 (단색 비트맵이 VRAM 에) | GR30[7], GR30[2]=0, GR30[6]=0 | 14186; 8063-8064 | **구현** — vbe.c | VRAM 산출 | |
| 패턴 읽기 생략 최적화 | | 14330-14331 | **해당 없음** — 성능 | 관측 불가 | |

### 8. 8×8 패턴 채우기 (GR30[6])

| 기능 | 레지스터 · 비트/값 | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| 단색 패턴: 8 바이트, 줄 n = 바이트 n, MSB = 왼쪽 | GR30[7:6]=11 | 8075; 14251; 14229-14240 | **구현** — `pat_pitch=1`, `vram[srca2] & (0x80>>pixel)` vbe.c | VRAM 산출 | 정확 계산 가능 |
| 8 bpp 색 패턴 64 B | GR30[6]=1, [5:4]=00 | 8077; 14253 | **구현** — `pat_pitch = 8` vbe.c | VRAM 산출 | |
| 16 bpp 색 패턴 128 B | [5:4]=01 | 8079; 14255 | **구현** — pitch 16 | VRAM 산출 | |
| 24 bpp 색 패턴 8×(24 B + 8 B 채움) | [5:4]=10 | 8081; 14257-14259 | **구현** — pitch 32, 줄 안 `x % 24` vbe.c | VRAM 산출 | |
| 32 bpp 색 패턴 256 B | [5:4]=11 | 8083; 14261 | **구현** — pitch 32 | VRAM 산출 | |
| 패턴 정렬 경계 | 패턴 크기 경계 | 8068-8069; 표 9-14 14247-14261; 14265 | **부분** — 우리는 `src & ~7` 만 버린다 vbe.c; 정렬 어긴 주소의 비트 5:3 등은 그대로 쓴다 | VRAM 산출 | 정렬은 «must» → 어긴 경우 판정 불가. 단색 정렬은 8075 «Dword» vs 14251 «8 bytes» 모순 |
| 수직 오프셋 = GR2C[2:0] | GR2C[2:0] | 7974-7976; 14266-14267 | **구현** — `pattern_y = src & 7`, 줄마다 +1 mod 8 vbe.c | VRAM 산출 | 정확 계산 가능 |
| 수평 오프셋 = GR2F 클리핑 (패턴 열 0 = 목적 시작) | GR2F[2:0] / [4:0] | 14268-14271 | **구현** — 패턴 열은 사각형 시작부터 `x % (pw*8)`, 처음 n 픽셀은 안 씀 vbe.c | VRAM 산출 | ★스펙이 원점을 정한다: 패턴 열 0 은 GR28 주소의 픽셀 → 정확 계산 가능 |
| 같은 줄엔 같은 8 픽셀 반복 | | 14240-14241 | **구현** | VRAM 산출 | |
| 패턴 소스는 화면만 (시스템 소스 패턴 금지) | GR30[6]·GR30[2] | 8069, 14003, 14230-14239 | **해당 없음** — 금지 조합; 우리는 블릿을 버린다 vbe.c | — | |
| 패턴 + 감소 방향 금지 | | 8141-8142 | **해당 없음** — 우리는 증가 강제 vbe.c | — | |
| 다각형 패턴 채우기: 소스 주소/모드 미기록이면 이전 패턴 재사용, Y 오프셋이 연산마다 +1 mod 8 | 연속 블릿 | §9.4.11.2 14333-14343 | **구현** — 색 확장 패턴은 GR2C-2E/GR30 이 안 쓰였으면 캐시를 다시 쓰고 Y 오프셋이 연산마다 +1 mod 8 vbe.c; 무효화 vga_regs.c · vbe.c — cl46bx poly_cache · poly_yinc | VRAM 산출 | 스펙(14333)은 «with color expansion» 으로 한정 — 색 패턴은 매번 읽는다.  86Box/QEMU 에는 없다 |

### 9. 투명 (GR30[3] · GR34-GR35)

| 기능 | 레지스터 · 비트/값 | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| 색 키 (색 확장 없음) — 화면→화면 블릿 | GR30[3]=1, [7]=0, [6]=0, [2]=0 | 8120-8123; 8440-8451; 14278-14283; 1359-1360 | **구현** — 비색확장 투명은 픽셀 전체를 GR34/35 와 비교, 일치하면 안 씀 vbe.c — cl46blt key8_s2s · key16_s2s | VRAM 산출 | 86Box 에는 이 갈래가 있지만 16 bpp 를 바이트별로 비교한다(UPSTREAM-DEFECTS §1.19) |
| 색 키 — 시스템 소스 블릿 | GR30[3]=1, [2]=1, [7]=0 | 같음 | **구현** — 픽셀을 모은 뒤 cl_key_pass vbe.c — cl46blt sys_key8_a0k | VRAM 산출 | 아래 «16 비트 전부» 행 |
| 색 키 — 색 패턴 복사 | GR30[3]=1, [6]=1, [7]=0 | 같음 | **구현** — cl_key_pass vbe.c | VRAM 산출 | |
| 16 bpp: «16 비트 전부 같을 때만» 안 씀 | 16 bpp | 8122, 8447, 14280 | **구현** — 16 bpp 는 두 바이트를 합쳐 GR35:GR34 와 비교 vbe.c — cl46blt key16_s2s | VRAM 산출 | 86Box 는 바이트 레인마다 비교(계보 결함, UPSTREAM-DEFECTS §1.19).  QEMU 는 16 비트 통째 비교(rop.h) |
| 8 bpp: GR34=GR35 동일하게 | 8 bpp | 8448-8449, 14281 | **구현** — 8 bpp 는 GR34 만 비교 vbe.c | VRAM 산출 | |
| GR34 = 하위, GR35 = 상위 | 16 bpp | 8450-8451, 14281-14282 | **구현** — `trans_col` LE vbe.c | VRAM 산출 | |
| 비교 대상 = «쓰여질 픽셀» | | 8121-8122 «The pixel about to be written», 8446 | **구현** — ROP 전 소스를 비교 vbe.c — 허용된 유일한 ROP 가 SRCCOPY(14282-14283)라 «쓰여질 픽셀» 과 같다 (주석 vbe.c) | VRAM 산출 | SRCCOPY 밖 ROP 와의 조합은 금지(아래 행) — QEMU 는 ROP 결과 비교 |
| 색 키는 SRCCOPY 만 | GR32=0D | 14282-14283 | **해당 없음** — 다른 ROP 는 금지 | — | |
| 색 키는 8/16 bpp 만 | | 8122-8123, 8448, 14278 | **구현** — `pixel_width <= 2` 일 때만 vbe.c | VRAM 산출 | 24/32 bpp 는 정의 없음 |
| 투명 + 감소 방향 금지 | | 8141-8142, 14303-14304 | **해당 없음** — 우리는 증가 강제 vbe.c | — | |

### 10. 방향 · 겹침 (GR30[0])

| 기능 | 레지스터 · 비트/값 | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| 감소 방향: 오른쪽→왼쪽, 아래→위 | GR30[0]=1 | 8138-8140; 14300-14302 | **구현** — `dir=-1`, 줄마다 피치를 뺀다 vbe.c | VRAM 산출 | 정확 계산 가능 |
| 시작 주소 = 각 영역의 가장 높은 바이트 | GR28-2A, GR2C-2E | 8140-8141; 14302-14303 | **구현** — 주소에서 출발해 감소 vbe.c | VRAM 산출 | |
| 겹친 이동 (그림 9-18) | 겹침 | 14286-14321 | **구현** — 바이트 단위 순차 읽기/쓰기라 겹침이 하드웨어 순서와 같음 | VRAM 산출 | 정확 계산 가능: 증가 방향 + 목적이 소스 오른쪽/아래로 겹치면 소스가 «번진다», 감소 방향이면 정상 복사 |
| 금지 조합 (색 확장·단색 채우기·투명·패턴·시스템 소스 + 감소) | | 8141-8142; 14303-14304 | **해당 없음** — 우리는 색 확장·패턴·투명에서 증가 강제; 시스템 소스는 `dir` 을 그대로 씀 vbe.c | — | |

### 11. 시스템→화면 데이터 경로 (GR30[2]=1)

| 기능 | 레지스터 · 비트/값 | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| 데이터는 «디스플레이 메모리 주소 범위» 쓰기, 주소 무시 | GR30[2] | 8126-8127; 8213-8215; 14004-14006 | **구현**(선형 애퍼처) — 주소 무시하고 순서대로 vbe.c | VRAM 산출 | |
| 선형 애퍼처 0 로 공급 | PCI10 + 0..4 MB | 8191-8192 (Rev B 호환 문구), 8180-8182 (Rev A: «uses the linear aperture») | **구현** — 무장 시 LFB 슬롯을 내리고 트랩 vbe.c | VRAM 산출 | |
| A0000 뱅크 창으로 공급 | 뱅크 모드 | 8213-8215 (디스플레이 메모리 주소 범위) | **구현** — gd54xx_write 첫 줄이 무장된 스트림에 바이트를 넘긴다 cirrus_gd54xx.c → vbe.c; 무장 동안 창 트랩 cirrus_gd54xx.c, vbe.c — cl46blt sys_copy_a0k · sys_cx_tp_a0k · sys_key8_a0k | VRAM 산출 | 86Box `gd54xx_write` 는 돌린다(vid_cl54xx.c) (G6) |
| 애퍼처 1/2 바이트 스왑 (Rev A 16 MB = 3 스왑 창 + 비디오 창) | PCI10 + 4/8 MB | §9.2.7.3 13173-13177; 표 9-6 13184-13219 | **부분** — 스트림에서만, 그것도 **바이트 단위 색 확장일 때만** 레인 스왑(ap1 ^1, ap2 ^3) vbe.c; 일반 프레임버퍼 읽기/쓰기는 애퍼처 1/2 에서도 스왑 없음 3132-3163 | VRAM 산출 · 되읽기 | 스펙은 스왑을 «애퍼처의 성질» 로 정의(어떤 데이터든). 원시(비색확장) 스트림이나 일반 쓰기를 애퍼처 2 로 하면 스펙은 dword 스왑 — 판정 가능. 86Box 계보 |
| 애퍼처 3 = YUV12 평면 보조 비디오 창 | PCI10 + 12 MB | 13219; §9.2.7.4 13230-13276 | **구현** — §cl-vap vbe.c (파트 C C50-C53) — cl46vap yuv12_* · decim_* | VRAM 산출 | BitBLT 밖, 참고 |
| CPU 는 dword 로 써야 한다 | | 8127-8128, 8131-8132, 14005-14006 | **해당 없음** — 우리는 바이트를 모아 dword 로 vbe.c | — | 비-dword 쓰기는 스펙상 정의 없음 |
| 비색확장: 줄 끝 dword 나머지 0-3 바이트 버림 | GR30[7]=0 | 8128-8129; 14008-14011; 8411-8412 | **구현** — 줄 끝에서 청크 나머지 폐기 vbe.c | VRAM 산출 | 정확 계산 가능 |
| 24 bpp 원시 픽셀이 dword 를 넘음 | GR30[5:4]=10 | 13741 (폭 = 바이트) | **구현** — 바이트 단위 소비 vbe.c | VRAM 산출 | |
| 색 확장 + GR33[0]=0: 줄 끝 바이트 나머지 비트만 버림, 남은 바이트는 다음 줄 | GR33[0]=0 | 8409-8410; 14012-14016 | **구현** — 바이트마다 청크 vbe.c | VRAM 산출 | ★그림 9-19 (14418-14440) 이 정확한 예: 폭 150 px 8 bpp, 다섯째 dword = byte0 픽셀 128-135, byte1 136-143, byte2 상위 6 비트 144-149 + 2 비트 버림, byte3 = 다음 줄 픽셀 0-7 — 우리 경로와 일치 |
| 색 확장 + GR33[0]=1: 줄 끝 dword 나머지 버림 | GR33[0]=1 | 8405-8408; 14017-14019 | **구현** — dword 청크, 줄 끝 폐기 vbe.c | VRAM 산출 | |
| dword 단위 색 확장의 dword 안 비트 순서 | GR33[0]=1 | 8062-8063 «MSB of the first source byte … first pixel» (dword 단위 예는 없음) | **부분** — 우리는 bit31(=주소 +3 바이트의 MSB)부터 소비 vbe.c → 애퍼처 0 로 쓴 dword 의 **byte3 이 먼저** — cl46blt sys_cx_dword_order SILENT | VRAM 산출 | ★86Box 실측은 byte0 먼저(60/60 — `docs/oracle/UPSTREAM-DEFECTS.md` §1.19) — «86Box 계보 = byte3 먼저» 는 틀린 추정이었다.  우리 축 실측은 여기 적혀 있지 않다. 스펙 문장을 «주소 순 첫 바이트» 로 읽으면 byte0 먼저(QEMU 가 그렇게 한다: bltbuf 순차, `0x80` 부터 rop2.h). 우리 비색확장 경로(같은 함수)는 byte0 먼저 — 함수 안에서도 순서가 갈린다. 판별 실험 가치 큼 |
| GR2F[6:5] 줄 시작 바이트 건너뛰기 | | 8013-8017; 14028-14035 | **구현** — §2 GR2F[6:5] 행 (vbe.c) | VRAM 산출 | |
| 스트림 데이터 총량 | — | 스펙은 줄 규칙만 | **구현** — 사각형을 다 채우면 종료 vbe.c | 상태 비트 | 끝난 뒤의 쓰기는 다시 일반 프레임버퍼 쓰기(트랩 해제 2471-2475) — Rev A 에선 합치 |
| 데이터 없을 때 둘째 창 쓰기는 버림 (Rev B) | | 8187-8190 | **해당 없음** (G3) | — | |

### 12. 기타 (호스트 접근 · 바이트 보호 · 활성 줄 · 상태)

| 기능 | 레지스터 · 비트/값 | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| 블릿 중 프레임버퍼 읽기는 유효 데이터 | — | §9.4.4.1 13955-13959; 8212 «Reads are always permitted and return valid data» | **구현** — 애퍼처 1-3 은 VRAM (cl_aperture_read vbe.c-); A0000 창은 엔진 읽기 경로 cirrus_gd54xx.c · 581-; 스트림 무장 중 트랩된 애퍼처 0 읽기도 VRAM (cl_memsys_read vbe.c — BC000(GR31[6]) 창 읽기는 0: 쓰기 전용 BitBLT 데이터 창) — cl46res blt_rd_sys · blt_rd_sys_img (A0000) · cl46vap blt_rd_sys_lfb (선형 애퍼처 0) | 되읽기 | 86Box `gd54xx_readb_linear` 는 ms_is_dest 일 때만 블릿 데이터로 돌린다(vid_cl54xx.c) |
| 화면→화면 블릿 중 쓰기 | — | 13961-13965 | **해당 없음** — 동기 실행이라 겹칠 일이 없다 (G2) | 관측 불가 | |
| SR2 바이트 쓰기 보호 (GRB[2]=1) 가 BitBLT 에도 | SR2[3:0], GRB[2] | §4.17 5211-5213; §9.4.11.3 14354-14359; 표 9-46 16321-16337 | **구현** — 모든 BitBLT 저장이 cl_blt_store 한 곳을 지난다 (vbe.c; cl_blit_px 2536-2540 · cl_normal_blit 2691 · 시스템 소스 키 경로 3002): GRB[2]=1 이면 SR2[3:0] 이 바이트를 막는다 (bit 7:4 Reserved — 5211-5213), 바이트는 dword 레인 (주소 & 3) 의 비트로 — cl46res sr2_zero_blt · sr2_0f_blt (sr2_lanes SILENT) | VRAM 산출 | 32 bpp 알파 보호·크로마 복제 용.  ★8 비트를 qword 바이트 k ↔ 비트 k (주소 & 7) 로 읽으면 Reserved 4-7 이 «바이트 4-7 보호» 가 되어 Win95 Cirrus 드라이버(GR0B=24h · SR2=0Fh)의 패턴 채움이 4 바이트씩 걸러 칠해진다 — 그래서 하위 4 비트 · dword 레인이다.  네 비트의 레인 배정은 여전히 그림 없음 — 0Fh · 00h 는 어떤 배정이든 같다 |
| 활성 표시 줄 되읽기 | GR16[7:0], GR17[1:0] | §9.4.11.5 14367-14370; §8.25 11885-11918; §8.26 11929-11941 | **구현** — GR16/GR17[1:0] = 줄 카운터 vga_regs.c (cirrus_line_counter 69-78) — cl46rb LINE | 되읽기 | 파트 A §12 |
| BitBLT 인터럽트 | — | 16175-16190 (원천은 VGA·V-Port 뿐) | **해당 없음** (G7) | — | |
| 서명 발생기로 BitBLT 시험 | SR18 | 11285-11288 | **해당 없음**(Part A 경계) | 관측 불가 | |

### 13. 하드웨어 커서 (범위 경계 — 엔진 아님, 브리프 요청 행)

| 기능 | 레지스터 · 비트/값 | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| X/Y 위치 11 비트 = 데이터 [10:3] + 인덱스 [7:5] | SR10/SR11 (인덱스 x0h/x1h) | §8.7 10995-11008; §8.8 11034-11047; 예제 16602-16612 | **구현** — vga_regs.c | 화면(렌더) | |
| 하위 3 비트 되읽기 (3C4 읽기) | 3C4 | 11001-11002, 11040-11041 | **구현** — vga_regs.c (파트 A §8) — cl46res sr10_lo_rd · sr11_lo_rd (cl46rb SR10L SILENT) | 되읽기 | 스펙: 0x10 을 쓰고 3C4 를 읽으면 저장된 위치 하위 3 비트가 돌아온다 |
| 켜기 · 32/64 크기 | SR12[0], SR12[2] | 11084-11096 | **구현** — vga_regs.c | 화면 | |
| 패턴 선택 · 위치 = VRAM 맨 위 16 KB | SR13[5:0] (32×32) / [5:2] (64×64) | 11129-11136 | **부분** — packed 모드는 `memsize-16K + slot*256` ✓; 16 색 planar 에서는 `2 MB-16K` 로 고정 cirrus_gd54xx.c | 화면 | 스펙 문장은 모드 구분 없이 «top 16 KB»(9.8 15738-15740 은 planar 도 지원이라 함). 2 MB 규칙은 드라이버 실측 근거(주석 945-950) — 스펙과 갈림 |
| 패턴 형식 (평면 0/1, 32×32 = 128 B + 128 B, 64×64 = 줄마다 8 B + 8 B) | | 예제 16550-16596, 16724-16747, 16792-16810 | **구현** — vga_render_gfx.c | 화면 | |
| 픽셀 의미 (p0,p1) = (0,0) 투명 · (1,0) 반전 · (0,1) LUT x0h · (1,1) LUT xFh | SR12[1] 확장 LUT | 11087-11092; 16350-16354, 16572-16592 | **구현** — vga_render_gfx.c | 화면 | |
| Pause 로 BitBLT 중 커서 갱신 | GR31[5] | 8209-8211 | **구현** — §4 Pause 행 (애퍼처 0 트랩 경로도 본다 vbe.c) — cl46vap pause_lfb_wr · pause_lfb_img | VRAM 산출 | |

### 요약

#### 상태별 개수 (위 표의 행 기준, `**…**` 첫 토큰으로 셈)

| 상태 | 행 수 |
|---|---|
| 구현 | 104 |
| 부분 | 9 |
| 없음 | 0 |
| 해당 없음 | 25 |
| 합계 | 138 |

- 구현 행은 **ROP 16/16, 색 확장 깊이 4 종, 패턴 배치 5 종, 방향, GR2F[2:0] 클리핑, 바이트 단위 스트림** 에 몰려 있다 — 86Box 포팅이 고르게 덮은 부분.
- 부분은 **MMIO 창 배치(SR17[6] 선형 끝 · SR7[0] 조건 · B8000 내려놓기), 애퍼처 1/2 바이트 스왑, 스펙이 모호하거나 모순인 비트(AutoStart 트리거 바이트 · GR33[1] · 패턴 정렬 · dword 색 확장 순서)** 에 남아 있다.

#### 남은 갭 — 게스트 영향 순

1. **dword 단위 색 확장의 바이트 순서 (§11).** 우리 코드는 byte3 먼저로 읽히고, 스펙 문장·QEMU·86Box 실측(UPSTREAM-DEFECTS §1.19)은 byte0 먼저다. 실제 드라이버가 애퍼처 2 로 우회하므로 지금은 드러나지 않을 수 있다 — 판별 실험이 먼저(cl46blt sys_cx_dword_order SILENT).
2. 애퍼처 1/2 일반 쓰기 바이트 스왑 없음 · MMIO 켜기의 SR7 조건 · 레지스터 비트 폭 마스크(스펙 침묵) — 일반 Win9x 드라이버 영향은 낮거나 미확인.

#### 스펙만으로 정확한 기대 픽셀을 계산할 수 있는 곳

- **ROP 16 개 전부** (표 5.11 · 9-10 · 9-11 이 28/28 행 서로 일치; 진리표 S=CC/D=AA, 패턴 ROP 는 같은 코드에 P). 특히 **0x90 = NOR, 0xDA = NAND** — QEMU 와 갈리는 두 코드라 «QEMU 일치» 를 증거로 쓰면 안 된다는 것까지 보여 준다.
- 화면→화면 블릿: 폭 = 바이트−1, 높이 = 줄−1, 피치 (7803-7909, 13741-13778); 표 9-9 예제(13786-13829, 16 bpp 64×64, SRC 5096h → DST 200000h) 그대로.
- 감소 방향 + 겹침 (8138-8141, 14298-14303): 시작 주소 = 최고 바이트, 결과 = 겹침 없는 복사. 증가 방향 겹침의 «번짐» 도 바이트 순서로 계산 가능.
- 색 확장 8/16/24/32 bpp 의 fg/bg 바이트 레인 (표 5.1 7756-7773, 표 9-12/13), 투명 색 확장(0 비트 불변), Solid Fill(= 1 로만 된 패턴), GR33[1] 반전의 **투명** 경우.
- 단색·색 패턴 배치, 수직 오프셋 GR2C[2:0], 수평 원점 = 목적 시작 + GR2F 클리핑 (14264-14271) — 패턴 원점이 스펙에 정해져 있다.
- GR2F[2:0]/[4:0] 왼쪽 클리핑, GR33[3] 배경 전용 클리핑 (화면 소스 색 확장 갭이 여기서 판정됨).
- 시스템→화면: 비색확장 줄 끝 0-3 바이트 버림, 바이트 단위 색 확장 — **그림 9-19 / 표 9-15 텍스트 예제(150×25, GR30=84h)가 dword 별 픽셀 배정까지 준다**; GR2F[6:5] 의 목적지 클리핑 (14032-14035).
- 색 키 투명 8/16 bpp: «16 비트 전부 일치일 때만» (부분 일치 픽셀 0x12AB vs 키 0x34AB 가 판별 케이스), 화면 소스 포함.
- 상태: 유휴 GR31 읽기 = 0 (RO 비트 쓰기 무시), RESET 뒤 [1:0]=0; GR33 쓰기 보호(GRE[5]=0·GR31[7]=0 → 쓰기 버림 11816-11819); B8000+n·100h 별칭; SR17[6] 무시 조건; 스트림 중 프레임버퍼 읽기 = VRAM 값.
- 다각형 패턴 채우기의 패턴 캐시·Y 증가 (14336-14342) — 1 줄 블릿 두 번으로.

#### 스펙이 정확한 픽셀을 주지 않는 곳 (테스트가 스펙만으로 판정 불가)

- dword 단위(GR33[0]=1) 색 확장에서 dword 안 바이트 순서 — 8062-8063 의 «첫 소스 바이트» 만 있고 예제는 바이트 단위뿐.
- 색 확장 없는 패턴 복사에서 픽셀 형식을 무엇이 정하는가 — 8098-8099 는 GR30[5:4] 를 «color expand BitBLTs (including … pattern copy)» 폭이라 한다.
- 정렬 어긴 패턴 주소, 예약 비트(GR21[7:5] 등)의 효과, VRAM 감김, GR30[1]=1, 표에 없는 GR32 코드, 소스 없는 ROP + 색 확장/패턴, 24 bpp 불투명 색 확장, 감소 방향 금지 조합.
- 비-dword CPU 쓰기, AutoStart 트리거가 0x10/0x12 중 어느 바이트인가, RESET 비트가 스스로 지워지는가.
- 불투명 색 확장에서 GR33[1] 의 뜻(5.12 vs 9.4.7 모순).
- SR2 블릿 보호의 «qword 바이트» 레인 배정 (그림 없음).
- BUSY 시간·스루풋 (스펙은 시간 보장을 주지 않는다).

#### 스펙 내부 모순·오기 (양쪽 줄 번호)

- GR33 쓰기 허용 조건: 8379-8380 «GR31[7] **and** CR5E[5] both = 1» vs 11816-11819 «GRE[5] **or** GR31[7]» vs 8175 «GR31[7] … write-enables GR33». CR5E[5] 는 비디오 창 이중 버퍼 비트(9822, 9836)라 GRE[5] 의 오기로 보인다.
- GR33[1] 반전 범위: 8401-8403 (투명 색 확장에서만, 1 = 안 씀) vs 14221-14222 (일반: 1 → 배경, 0 → 전경).
- 단색 패턴 정렬: 8075 «Dword» vs 14251 «8 bytes».
- GR31[2] RESET: 8224-8225 «immediately resets … terminates» vs 13846-13848 «stops after the next write cycle … partial BitBLT».
- GR31[6] 뜻: 9.4.4.3 13979-13986 (BC000, 색 확장만 = Rev A) 이 Rev B 정의 8183-8192 · 21048-21051 과 같은 장 안에 구분 없이 놓여 있다.
- MMIO 블록 크기: 11250-11251 «36-byte block» vs 12953-12954 · 13911 «256 bytes».
- MMIO 0x3F: 13990 «Write to memory-mapped I/O location 3Fh» vs 표 9-4 13060 (20-3F Reserved).
- GR0/GR1 폭: 6879 · 6914 «all eight bits used for color expansion» vs GRB[2] 11691-11692 «GR0/GR1 extended from 4 to 8 bits» (GRB[2] 가 필요하다는 뜻으로 읽힘) · 11694-11695 (GRB[2] 1→0 이면 GR0/1[7:4] 클리어).
- 오기: 14189-14190 «programmed in GR31[5:4]» (→ GR30[5:4]), «Table 9-12 and Table 9-12» (→ 9-13); 7764 «FR Alpha» (→ FG); 7841 «12:0 BLT Height [10:0]» (비트 범위 표기 불일치); 표 5.11 머리 «Z» 열(8268-8270, 8313-8315)은 추출 깨짐 — 내용은 «ROP (hex)».
- Solid Fill 전제: 14327-14328 은 GR30[2]=0 도 요구, 8396-8397 은 GR30[3] 만 언급 (모순이라기보다 누락).

---

## Cirrus CL-GD5446 기능 카탈로그 — C 부: 비디오 창(오버레이) · 키잉 · 비디오 어퍼처 · V-Port 캡처 · 레거시 오버레이

- 스펙: `docs/ref/datasheets/Cirrus-CL-GD5446-TRM.txt` (CL-GD5446 Technical Reference Manual, 1996-11). 줄 번호는 이 txt 기준이다. 정본은 6 장(Video Capture and Playback Registers, 8457-9950) · 8 장 확장 레지스터(GRC/GRD · CR1A/1B/1D · HDR · GR17/18) · 9 장 프로그래밍 노트(§9.2.7.4 · §9.3.2 · §9.5-9.7)이다. 상속된 IBM-VGA 페이지(4 장 CRX «[5:0]» 등)와 갈리면 확장 장이 이긴다(CRTC 인덱스 폭 — 부 A 판정 규칙).
- 우리 구현:
  - 렌더: `src/guest/vga/vga_render_gfx.c` — 개요 주석 1511-1536 (koumei 실측 레지스터 = 회귀 벡터), `cl_ovl_yuv` 1559-1570, `cl_ovl_sample` 1580-1625, `cirrus_draw_overlay` 1628-1734.
  - 호출: `src/guest/vga/vga_device.c` 483 · 500 · 618 — 프레임(또는 래스터 줄)을 다 그린 **뒤** 창을 덮어쓰고, 그 위에 하드웨어 커서를 그린다. 패킹 SVGA · 패킹 VGA(인터리브) · 16 색 플레이너(인터리브) 세 경로가 다 부른다.
  - 레지스터: CR31-CR3F · CR50-CR5E 는 `vs.CRTC.reg[]` 에 **원시 저장·원시 되읽기** (인덱스 7 비트; CR3F 의 R/O 비트만 예외 — C73 · C74). 해석은 렌더러(CR31-CR3E · CR1D · GRC/GRD · CR3F[4] 비디오 애퍼처)와 BitBLT 완료 전환(CR5E[5:4]) · 인터럽트(CR3F[5])가 한다.
  - §edge-latch: CR30-CR3F 쓰기마다 16 바이트를 기록 (vga_regs.c) → 렌더는 «프레임 머리(vc==vtotal)» 값을 쓴다 (vga_render_gfx.c).
  - GR 읽기: GR16/17(활성 줄) · GR18 · GR1A/1B · GR1C-1F 는 TRM 대로 되읽힌다 (C46 · C75 · C85).
- 86Box 계보: 우리 창 코드는 86Box `gd54xx_overlay_draw` / `gd54xx_update_overlay` / `DECODE_*` (`tools/86box/src/src/video/vid_cl54xx.c` 396-597, 646-727, 레지스터 1356-1438)의 이식이다. 따라서 **86Box 와의 일치는 독립 증거가 아니다.** 86Box 계보의 Cr→R 계수 309(601 은 409, C22)와 RGB16 R/B 포장(C27 · C28)은 스펙대로 고쳤다 — 86Box 는 판정자가 아니다.
- 상태 판정 규칙: 그 필드의 스펙 의미를 실행하는 코드가 있을 때만 «구현» 이다. 저장만 하면 «부분 (저장만)» 이다. V-Port 캡처는 우리 기계에 입력 장치(비디오 디코더)가 없어 게스트가 관측할 수 없다 — 실기에 디코더를 안 꽂은 것과 같은 상태라 «없음» 이라도 지금 당장의 결함은 아니다 (요약 참조).

### 1. 비디오 창 활성화 · 적재 시점

| # | 기능 | 레지스터 · 비트 | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|---|
| C1 | 창 마스터 켜기/끄기 | CR3E[0] | §6.13 9129-9134 · §9.5.3 14661-14663 | vga_render_gfx.c (래치 1688-1693) · **부분** — 켜기는 프레임 머리 래치라 「next leading edge of VSYNC」(9131-9132) 와 맞는다. 끄기도 같이 래치돼 **한 프레임 늦게** 꺼진다. 스펙은 「immediately disabled」(9133) — cl46ovl enable_on · enable_off | 스캔아웃 (프레임 중간 끄기) | koumei 실측 CR3E=11h (주석 1530) |
| C2 | 창 위치·폭 이중 버퍼 | CR1A[1] | §8.31 12268-12272 | vga_regs.c · **부분** — CR30-CR3F 를 CR1A[1] 과 무관하게 언제나 프레임 머리에서 래치한다. =1 의 동작만 있고, =0 일 때의 즉시 반영(프레임 중간 변경 → 찢김)이 없다. 스펙의 이중 버퍼 대상은 CR31-CR39 뿐인데 우리는 3A-3F (주소·피치·형식)도 래치한다 | 스캔아웃 (프레임 중간 쓰기) | 3A-3F 의 적재 시점은 C19 의 「창 머리에서 버퍼 선택」(14724-14725) 외에는 **스펙 침묵** |
| C3 | 창은 하나, 직사각형 | — | §9.5 14443 · 2.7 1436-1438 | vga_render_gfx.c · **구현** | 스캔아웃 | 그래픽이 텍스트/16 색 플레이너일 때 창을 그리는지는 **스펙 침묵** (표 9-21 14765-14852 은 8/16/24/32bpp 만 다룬다). 우리는 플레이너 경로에서도 그린다 (vga_device.c). 하드웨어 커서와의 앞뒤도 침묵 (우리는 커서가 위) |

### 2. 창 위치 · 크기 (CR33-CR39 · CR5D)

| # | 기능 | 레지스터 · 비트 | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|---|
| C4 | 세로 시작 WVS (첫 주사선, 0 = 맨 위) | CR37[7:0] + CR39[1:0] | §6.7 8832-8857 · §6.9 8895-8920 · §9.5.2 14568-14573 | vga_render_gfx.c · **구현** | 스캔아웃 · 되읽기 | «주사선» 이 더블 스캔 모드에서 CRTC 줄인지 출력 줄인지는 **스펙 침묵**. 우리는 출력 서피스 행으로 쓴다 |
| C5 | 세로 끝 WVE (마지막 주사선, 포함) | CR38[7:0] + CR39[3:2] | §6.8 8863-8885 · 14571-14573 | :1653, :1662 (`rows = wve−wvs+1`) · **구현** | 스캔아웃 · 되읽기 | 「Vertical End must always be greater than Vertical Start」(14572-14573)는 게스트 의무다. 우리는 WVE==WVS 면 1 줄을 그린다 (무해) |
| C6 | 영역 1 (창 왼쪽 그래픽) 크기 | CR33 + CR36[1:0] → R1SZ (그래픽 dword 단위); 픽셀 = 32·R1SZ/GraphicsBPP + 8·R1Adjust/GraphicsBPP | §6.3 8655-8700 (식 6-3/6-4) · §9.5.2 14594-14609 (식 9-2) | vga_render_gfx.c · **구현** — 식 9-2 그대로 (R1Adjust 포함, 8/16bpp 에서만) — cl46ovl geom_base · geom_r1adj3 · geom_r1zero | 스캔아웃 | 「Region 1 can be programmed for a size of zero」(14608-14609) |
| C7 | 영역 1 바이트 보정 (0-3 바이트) | CR5D[1:0] R1Adjust | §6.26 9803-9806 · 표 9-16 14537-14543 · 14605-14607 | vga_render_gfx.c · **구현** — cl46ovl geom_r1adj3 · geom_r12adj | 스캔아웃 | 8/16bpp 에서만 (9805-9806). 24bpp 는 안 된다 (14607). 86Box 는 `r1adjust` 를 한 번도 대입하지 않는다 (vid_cl54xx.c) — 계보의 구멍 |
| C8 | 영역 2 (창) 너비 | CR34 + CR36[3:2] → R2SZ; 픽셀 = 32·R2SZ/GraphicsBPP + 8·R2Adjust/GraphicsBPP | §6.4 8705-8750 (식 6-5/6-6) · 14612-14632 (식 9-3) | vga_render_gfx.c · **구현** — 식 9-3 그대로 — cl46ovl geom_r2adj1 · geom_odd | 스캔아웃 | |
| C9 | 영역 2 바이트 보정 | CR5D[5:4] R2Adjust | §6.26 9794-9797 | vga_render_gfx.c · **구현** — cl46ovl geom_r2adj1 · geom_r12adj (86Box 는 없다) | 스캔아웃 | |
| C10 | 영역 3 = 창 오른쪽 그래픽 이어짐 | (R1SZ+R2SZ 이후) | 14656-14658 | **구현** — 프레임을 먼저 다 그리고 창 사각형만 덮는다 (vga_device.c) | 스캔아웃 | |
| C11 | 오클루전이 꺼져 있으면 창 아래 그래픽은 읽지 않는다 | — | 14633-14635 | **해당 없음** — 대역폭 사실이다. 픽셀 결과는 같다 | — | |

### 3. 소스 주소 · 피치 · 비디오 버퍼 선택 (CR3A-CR3D · CR58-CR5A · CR5D[3:2] · CR5E[5:4])

| # | 기능 | 레지스터 · 비트 | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|---|
| C12 | 비디오 버퍼 1 시작 주소 [21:2] | CR3A=[9:2] · CR3B=[17:10] · CR3C[3:0]=[21:18] | §6.10 8928-8970 · §6.11 8976-9008 · 표 9-17 14680-14688 | :1654-1655, :1675-1677 (`<<2`, `cirrus_chip_id` 로 5446 판별) · **구현** | 스캔아웃 · 되읽기 | 「The start addresses of both video buffers are defined in terms of bytes」(8962) |
| C13 | 시작 주소 [1:0] | CR5D[3:2] | §6.26 9798-9802 · 8945-8956 (표) | vga_render_gfx.c (`alo`, 5446 의 dword 주소에 붙는 바이트 비트) · **구현** — cl46ovl addr_lo2 | 스캔아웃 | 버퍼가 «표시» 버퍼일 때만 쓰인다 (9800-9802). YUV 4:2:2 는 4 바이트 묶음이라 실사용은 드물다. RGB16/LUT 창의 픽셀 단위 시작에 필요하다 |
| C14 | 줄 간격 (12 비트 바이트, 하위 3 비트 0) | CR3D[7:0]=[10:3] · CR3C[5]=[11] | §6.12 9015-9050 · 표 9-18 14690-14698 | :1656, :1678 (`step = pitch<<3`) · **구현** | 스캔아웃 · 되읽기 | ★모순 a (아래). 캡처와 공용이다 (9034) |
| C15 | 비디오 버퍼 2 시작 주소 (표시용: CR59[0]=bit 2, CR5D[3:2]=[1:0]) | CR58[3:0] · CR5A · CR59 | §6.22 9589-9628 · §6.23 9632-9672 · 표 9-17 14686-14688 | vga_render_gfx.c (CR5E[5:4]=01 이면 CR58[3:0]:CR5A:CR59, 라이브 읽기) · **구현** — cl46ovl dbuf_01_buf2 | 되읽기 · 스캔아웃 | |
| C16 | CR5E[5:4]=00 → 버퍼 1 표시 · 버퍼 2 캡처 | CR5E[5:4] | §6.27 9836-9851 · 표 9-19 14707-14721 | **구현** — 언제나 버퍼 1 이라 이 값에서만 맞는다 | 스캔아웃 | 리셋 값 = 00 이라고 볼 근거는 없다 (리셋 상태 **스펙 침묵**) |
| C17 | =01 → 버퍼 2 표시 | | 9849 · 14713 | vga_render_gfx.c · **구현** — cl46ovl dbuf_01_buf2 · dbuf_00_again | 스캔아웃 | 소프트웨어 플립(「software capture … explicitly control」 14711-14713) 경로 |
| C18 | =10 → VREF 마다 자동 전환 | | 9851 · 14715-14718 · §9.6.4 15108-15124 | **해당 없음** — V-Port 신호(VREF)가 없으니 트리거가 오지 않는다. 전환이 없는 것이 이 기계에서 정확한 결과다 | 관측 불가 | |
| C19 | =11 → BitBLT 완료 시 자동 전환 (GR33[4]=1) | | 9854 · 14720-14721 · 14724-14725 | **구현** — GR33[4] = 1 인 BitBLT 완료마다 cirrus_blt_done_flip 이 비디오 버퍼를 바꾸고 (cirrus_gd54xx.c, g_cl_vbuf2 849), 창은 cirrus_video_buf2(850-854)로 버퍼를 고른다 vga_render_gfx.c — cl46ovl dbuf_11_blt | 스캔아웃 | 처음 보이는 버퍼는 스펙 침묵(우리 버퍼 1).  전환은 «트리거» 이고, 실제 버퍼는 「just as the screen refresh reaches the top of the video window」에 고른다 (14724-14725). 우리 래치는 프레임 머리라 이 시점과도 다르다 |

### 4. 표시 형식 · 색공간 변환 (CR3E[3:1] · CR3E[5] · CR5B)

| # | 기능 | 레지스터 · 비트 | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|---|
| C20 | 000 YUV 4:2:2 — dword = U0 Y0 V0 Y1 (바이트 0-3), Cr·Cb excess-128 | CR3E[3:1]=000 | §6.13 9109-9111 · 표 9-20 14744 · §9.3.2.8 13584-13600 (그림 9-11, 13597) | :1585-1591 · **구현** (바이트 배치·excess-128) | 스캔아웃 | koumei 의 DCI54X6.DRV 가 쓰는 형식 (주석 1517-1531) |
| C21 | 4:2:2 의 빠진 색차는 보간으로 만든다 | — | 13587-13588 「the missing chrominance values are generated by interpolation」 | vga_render_gfx.c · **부분** ★스펙 침묵 — 가중치가 책에 없어 그대로 둔다 (사용자 결정) — 두 픽셀이 같은 U/V 를 그대로 쓴다 (샘플-홀드). 86Box 도 같다 — cl46ovl 보간 가중치 SILENT | 스캔아웃 (구조 검사: 홀수 픽셀의 색차가 이웃 쌍의 사이 값) | 보간 가중·위상은 **스펙 침묵** |
| C22 | YUV → RGB 색공간 변환 | — | 2.7 1440 「YUV (4:2:2 in CCIR601 encoding) data is color space converted to RGB」 · 13585-13586 · 2.3.6 1299-1300 | vga_render_gfx.c · **구현** — Cr→R 409/256 (86Box 계보의 309 는 오타). 계수는 CCIR 601 역행렬(스튜디오 범위) 다섯 항 전부. ★수치·오프셋·반올림·클램프는 **스펙 침묵** — TRM 은 CCIR 601 이라는 이름만 준다 — cl46ovl yuv_cr_plus_red · yuv_cb_plus_blue · yuv_cr_minus_cyan · yuv_neutral_grey · yuv_grey_monotonic (601 비율로 판정), yuv_csc 절대 색 SILENT | 스캔아웃 (계보가 다른 축 또는 실기 필요 — 스펙만으로는 수치 판정 불가) | ★86Box 의 «녹색 끼» 원인 둘: ① 같은 309 ② 86Box 는 `r` 을 하위 바이트에 포장한다 (`*p++ = r | g<<8 | b<<16`, vid_cl54xx.c). 86Box 버퍼는 0x00RRGGBB (`makecol32`, video.h) 이므로 YUV 경로에서 **R 과 B 가 뒤바뀐다**. 클램프는 우리가 고쳤다 (86Box 는 Y 를 uint8_t 에 담아 235 초과가 랩된다, vga_render_gfx.c) |
| C23 | 001 AccuPak — 4 픽셀 = 4 바이트: [31:27]Y3 [26:22]Y2 [21:17]Y1 [16:12]Y0 [11:6]U [5:0]V; YUV 4:2:2 로 펼친 뒤 CSC | CR3E[3:1]=001 | 9113 · 표 9-20 14746 · §9.3.2.4 13462-13478 (그림 9-6) · §9.5.10 14974-14983 | vga_render_gfx.c (그림 9-6 비트 배치, 5/6 → 8 비트는 상위 비트 복제 — 스펙 침묵) · **구현** — cl46ovl fmt_accupak (화소값 fmt_accupak_px SILENT) | 스캔아웃 | 4 픽셀 색차 보간(「This involves interpolation」 13466-13467)은 **스펙 침묵** — 우리는 묶음의 U/V 하나를 넷이 같이 쓴다.  86Box 는 이 arm 이 없어 r/g/b 가 초기화되지 않은 값으로 그려진다 |
| C24 | AccuPak 오차 확산 (잘린 Y 하위 비트에 난수) | CR3E[5] | §6.13 9084-9087 | **없음** ★스펙 침묵 — 식이 책에 없어 그대로 둔다 (사용자 결정) — CR3E[5] 를 읽지 않는다 | 스캔아웃 (구조 검사만) | 난수 생성 방식은 **스펙 침묵** → 정확한 픽셀 판정 불가. ★모순 i (「4:4:2」) |
| C25 | 010 8-bit LUT (256×18 팔레트 경유) | CR3E[3:1]=010 | 9115 · 표 9-20 14748 | :1593-1596 (`dac_to_pixel`, PEL 마스크 적용) · **구현** | 스캔아웃 | 「Graphics format must be RGB 16」(9115, 14748)는 게스트 의무다. 우리는 검사하지 않는다. PEL 마스크를 거치는지는 **스펙 침묵** |
| C26 | 011 예약 | CR3E[3:1]=011 | 9117 · 14750 | vga_render_gfx.c · **부분 (편차)** — 우리는 «YUV 2:1:1» (6 바이트/4 픽셀, U Y0 Y1 V Y2 Y3)을 디코드한다. 86Box `DECODE_YUV211` (440-487, 「Both YUV formats are untested」 439) 계보이고, 스펙에는 이런 형식이 없다 | 스캔아웃 | 예약 값에서의 하드웨어 출력은 **스펙 침묵**. 형식 이름 자체가 근거 없음 |
| C27 | 100 RGB 5:5:5 — [14:10]R [9:5]G [4:0]B | CR3E[3:1]=100 | 9119 · 표 9-20 14752-14753 · §9.3.2.5 13480-13505 (그림 9-7) | vga_render_gfx.c · **구현** — 빨강은 상위 5 비트 — cl46ovl fmt_rgb555 (하위 비트 fmt_rgb555_lo · fmt_rgb555_white SILENT) | 스캔아웃 (스펙만으로 판정됨 — 순수 빨강 0x7C00 이 빨강으로 나오는가) | 5 → 8 비트 확장(우리 `x<<3 | x>>2`)은 **스펙 침묵**. CR3F[4] 와 함께 자동 데시메이션 (C52) |
| C28 | 101 RGB 5:6:5 — [15:11]R [10:5]G [4:0]B | CR3E[3:1]=101 | 9121 · 14754 · §9.3.2.7 13562-13582 (그림 9-10) | vga_render_gfx.c · **구현** — cl46ovl fmt_rgb565 (fmt_rgb565_lo · fmt_rgb565_white SILENT) | 스캔아웃 | |
| C29 | 110 · 111 예약 | | 9123-9125 · 14756-14757 | vga_render_gfx.c · 1785 — 창을 안 그린다 · **해당 없음** | — | |
| C30 | 밝기 보정: 모든 YUV 픽셀의 Y 에 CR5B[4:0] 를 더하고 255 에서 포화 | CR5B[4:0] | §6.24 9679-9705 · §9.5.9 14969-14972 | cl_ovl_y vga_render_gfx.c (YUV 4:2:2 · AccuPak · 2:1:1 의 Y) · **구현** — cl46ovl bright_add10 | 스캔아웃 (식이 정확하다) | 「16 and 25 works well」(14971-14972). AccuPak 에도 적용되는지는 모호하다 (「when the Video Display Format … is YUV」 9701-9702) |

### 5. 확대 (CR31 · CR32 · CR3E[4] · CR35)

| # | 기능 | 레지스터 · 비트 | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|---|
| C31 | 가로 배율 = 256 / code, 0 = 1× | CR31[7:0] | §6.1 8564-8597 (식 6-1) · §9.5.7 14864-14873 (식 9-5) | vga_render_gfx.c (누산기) · **부분** ★스펙 침묵 — 보간 가중치가 책에 없어 그대로 둔다 (사용자 결정; C32 와 같다) — 평균 배율은 맞다. 스펙은 가로 확대를 「always done with interpolation」(1443-1444, 14875) 이라 한다. 우리는 최근접 복제다 — cl46ovl hzoom2_flat 통과, hzoom2_interp SILENT | 스캔아웃 | 실용 범위 64-255 (8593-8595, 14872-14873) |
| C32 | 가로 보간 — 「weighted average of the adjacent real pixels … five levels including both end cases」 | — | 14875-14877 · 1443-1444 | **없음** ★스펙 침묵 — 식이 책에 없어 그대로 둔다 (사용자 결정) — cl46ovl hzoom2_interp SILENT (가중치 스펙 침묵) | 스캔아웃 (구조 검사) | 다섯 단계는 0 · ¼ · ½ · ¾ · 1 로 읽히지만 수치·위상·반올림은 **스펙 침묵** |
| C33 | 세로 배율 = 256 / code, 0 = 1×; 화면 높이는 WVS/WVE 로 고정 | CR32[7:0] | §6.2 8608-8645 (식 6-2) | :1649, :1730-1731 · **구현** (줄 복제 기준) | 스캔아웃 | ★모순 b (비트 목록) |
| C34 | CR3E[4]=1 → 세로는 줄 복제 | CR3E[4] | §6.13 9089-9091 · 14888-14892 | :1730-1731 · **구현** (언제나 복제) | 스캔아웃 | koumei CR3E=11h → b4=1 이라 이 경로다 |
| C35 | CR3E[4]=0 → 세로 보간 (2× 이상 권장) | CR3E[4] | 9089-9091 · 1444-1446 · 14855-14856 · 14888-14890 | **없음** ★스펙 침묵 — 식이 책에 없어 그대로 둔다 (사용자 결정) — CR3E[4] 를 읽지 않고 언제나 복제한다 (vga_render_gfx.c) — cl46ovl vzoom2_interp SILENT | 스캔아웃 (구조 검사) | 보간 필터는 **스펙 침묵**. ★모순 u (보간 조건). 세로 보간은 대역폭이 두 배다 (8642-8643) |
| C36 | 소스 페치 dword 수 R2SDSZ — 모자라면 창 오른쪽 «쓰레기», 남으면 영역 3 앞 쓰레기 | CR35 + CR36[5:4] | §6.5 8754-8790 (식 6-7) · 14638-14647 (식 9-4, 올림) | **부분 (무시)** — 우리는 확대 누산기로 소스를 끝없이 읽는다 (vga_render_gfx.c). 정상 게스트(올바른 값)에서는 결과가 같다 | 스캔아웃 (오프로그램 시) | «쓰레기» 의 내용은 **스펙 침묵**. ★모순 c (필드 이름 다섯 가지) |
| C37 | code < 64 (> 4×) 도 허용, 보간 이득만 없다 | CR31/CR32 | 8595-8597 | :1648-1649 · **구현** (누산기에 상한 없음) | 스캔아웃 | |

### 6. 오클루전 · 컬러 키 · 크로마 키 (CR3E[7] · CR1D[5:3] · GRC · GRD · GR1C-GR1F)

| # | 기능 | 레지스터 · 비트 | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|---|
| C38 | 오클루전 켜기 (창 안에서 픽셀 단위 혼합) | CR3E[7] | §6.13 9079-9082 · §9.5.8 14895-14901 | vga_render_gfx.c · **구현** — 키 방식 다섯 가지(8 비트 마스크 · 16 비트 · 태그 · 크로마; 10 = 예약) — cl46ovl ckey8 · ckey8_mask01 · chroma_y40 · chroma_y60 | 스캔아웃 | 「Line replication must be selected when occlusion is enabled」(14890-14891) |
| C39 | 오클루전은 8/16bpp 그래픽만 | — | §8.22 11738-11739 · 2.2.10 3224 · 표 9-21 14846-14850 | :1693 (`bpp <= 16`) · **구현** | 스캔아웃 | 24bpp 는 「Not supported」 (14846-14847) |
| C40 | 색 키 8 비트 비교 (마스크) — GRC = 키, GRD = 마스크, 마스크 1 = 그 비트 무시 | CR1D[5]=0, [4:3]=00 | §8.22 11740-11750 · 표 9-22 14909-14915 | vga_render_gfx.c · **구현** — `((pix ^ GRC) & ~GRD) == 0`, 16bpp 는 상위 바이트 0 일 때만 — cl46ovl ckey8 · ckey8_mask01 | 스캔아웃 (식 정확: `((pix ^ GRC) & ~GRD) == 0`) | 16bpp 에서 이 모드가 어느 바이트를 비교하는지 §9.5 는 말하지 않는다(스펙 침묵). 레거시 §9.7.4.2 표 9-34 (15499-15519)는 «상위 바이트» 다.  86Box 는 마스크를 무시한다 (「Mask and chroma key ignored」 vid_cl54xx.c) |
| C41 | 색 키 16 비트 비교 — 하위 바이트 = GRC, 상위 = GRD, 마스크 없음 | CR1D[5]=0, [4:3]=01 | 11746 · 표 9-22 14917 · §8.34 12507-12512 | :1694 · **구현** | 스캔아웃 | |
| C42 | [4:3]=10 예약 | | 11747 · 14919 | 오클루전 끔 · **해당 없음** | — | |
| C43 | 태그 비교 — GRD[7] == pixel[15] (1:5:5:5 그래픽) | CR1D[5]=0, [4:3]=11 | 11748 · 표 9-22 14921-14923 · 12502-12506 | vga_render_gfx.c · **구현** | 스캔아웃 (식 정확) | |
| C44 | 색 키 일치 → 그래픽 픽셀을 비디오 픽셀로 교체, 불일치 → 그래픽 | | §9.5.8.1 14904-14907 | :1716-1724 · **구현** | 스캔아웃 | 출력 열은 언제나 전진한다. 86Box 는 가려진 픽셀에서 포인터를 안 움직여 줄이 왼쪽으로 밀린다 (우리 주석 1687-1690 — 의도적 이탈) |
| C45 | 크로마 키 («셀프 키»): 비디오 Y/U/V (또는 R/G/B) 세 성분이 모두 [min,max] (포함) 범위면 그래픽을 표시. GRC/GRD = Y(R) min/max · GR1C/1D = U(G) · GR1E/1F = V(B) | CR1D[5]=1 | §8.34 12497-12500 · §9.5.8.2 14932-14964 · 표 9-23 14945-14959 · §6.28 9905-9944 | vga_render_gfx.c (CR1D[5]=1: Y/U/V 세 성분이 GRC..GRD · GR1C..1D · GR1E..1F 안이면 그래픽) · **부분** — YUV 형식(4:2:2 · AccuPak)만 키 값을 낸다 (1621-1622, 1638-1639) — RGB/LUT 비디오에서는 크로마 키가 안 걸린다 — cl46ovl chroma_y40 · chroma_y60 | 스캔아웃 | 비교 시점: 가로 확대 «전», LUT 는 팔레트 «후», AccuPak 은 YUV 변환 «후» (14934-14936) — 스펙이 준다. RGB/LUT 비디오에서 성분 정밀도(5 비트인지 8 비트인지)는 **스펙 침묵** |
| C46 | 크로마 키 레지스터 R/W | GR1C-GR1F | §6.28 9905-9944 · 표 4043-4049 | vga_regs.c (쓰기 저장), 1930-1932 (읽기) · **구현** — cl46rb GR1C-GR1F | 되읽기 | ★모순 o (포트 표기) |
| C47 | GRC 리셋 값 FFh · GRD 리셋 값 00h | GRC · GRD | §8.22 11722-11729 · §8.23 11767-11774 | vga_regs.c — GRC 리셋 FFh, GRD 는 0 · **구현** — cl46res grc_reset SILENT (POST 뒤라 리셋 값을 못 본다) | 되읽기 (리셋 직후) | |
| C48 | 오클루전 ↔ 세로 보간은 상호 배타 | CR3E[7] · CR3E[4] | 9090-9091 · 14855 · 14890-14892 · 3225-3226 | **해당 없음** — 게스트 의무다. 둘 다 켰을 때의 출력은 **스펙 침묵** | — | |

### 7. 비디오 어퍼처 · 플레이너 어시스트 · 자동 데시메이션 (네 번째 4 MB 어퍼처 · CR3F[4] · CR3F[0])

| # | 기능 | 레지스터 · 비트 | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|---|
| C49 | 네 번째 4 MB 어퍼처 = «special video aperture» | BAR0 + 12 MB | 2.4 1348-1349 · §9.2.7.4 13234-13240 | cl_aperture_write vbe.c · **구현** — CR3F[4] = 1 이면 비디오 의미(C50-C53), 0 이면 평범한 VRAM 별칭(읽기·쓰기; cl46vap yuv12_off). 86Box 는 어퍼처 3 쓰기가 VRAM 에 닿지 않는다(cl46vap yuv12_off FAIL, UPSTREAM-DEFECTS §1.32) | 되읽기 | CR3F[4]=0 일 때 이 어퍼처가 어떻게 동작하는지는 **스펙 침묵** (13237-13238 「accesses the same actual frame buffer memory」 은 플레이너 어시스트 문맥이다) |
| C50 | YUV12 플레이너 어시스트 — 각 1 MB 안에서 0-512K = Y, 512K-768K = V, 768K-1M = U 를 YYVU 픽셀로 재배열해 저장 | CR3F[4]=1 · CR3E[3:1]=000 · 선형 주소 | §9.2.7.4 13230-13256 (표 9-7 13243-13249) · 9180-9182 · §9.14.1 16201-… · 9.4.11.3 14354-14359 | vbe.c · **구현** — 각 1 MB 구역의 Y(짝 → 바이트 3, 홀 → 2) · V(→ 1) · U(→ 0) 를 U0 V0 Y1 Y0 dword 로, 다른 레인은 건드리지 않음 — cl46vap yuv12_y · yuv12_v · yuv12_u · yuv12_off | 되읽기 (VRAM 산출) | 바이트가 VRAM 어디에 떨어지는지는 그림 9-1 (13258-13274) 뿐이고, 본문은 「slightly different from YUYV」(13252)라고만 한다 → 정확한 매핑은 그림 판독에 의존 (부분 침묵) |
| C51 | 창이 플레이너 어시스트 순서를 디코드 — dword = U0 V0 Y1 Y0 (바이트 0-3, 그림 9-12 의 [31:24]Y0 [23:16]Y1 [15:8]V0 [7:0]U0) | CR3E[3:1]=000 + CR3F[4]=1 | §9.3.2.9 13612-13625 · 표 9-20 14744 | **구현** — cl_ovl_sample 의 YUV 4:2:2 갈래가 CR3F[4] = 1 이면 U0 V0 Y1 Y0 순서로 읽는다 vga_render_gfx.c — cl46vap vap_win_order · vap_win_order_uv (Unit Tester 없으면 SILENT; YUV→RGB 식은 판정하지 않는다) | 스캔아웃 | |
| C52 | RGB 자동 데시메이션 — 비디오 어퍼처 쓰기에서 상위 워드(C/BE[3:2]) 무시, 오프셋 ÷2, 바이트 쓰기 미지원 | CR3F[4]=1 · CR3E[3:1]=100/101 | §6.14 9173-9180 · 9119-9121 · 14752-14753 · 표 9-21 주 3 14858-14859 | vbe.c · **구현** — 상위 워드(a & 2) 버림, 오프셋 ÷2 — cl46vap decim_lo · decim_hi_drop · decim_word_hi · decim_word_lo | 되읽기 | 「Program the horizontal zoom factor to two」(9179).  바이트 쓰기(«not supported»)도 같은 레인 규칙 — 결과는 스펙 침묵 |
| C53 | 데시메이션 메모리 페이지 — CR3F[0] 이 내부 A21 을 대체 | CR3F[0] | 9214-9217 | vbe.c · **구현** — cl46vap decim_a21 (VRAM < 4 MB 면 SILENT) | 되읽기 | |
| C54 | CR3F[3] 예약 — 언제나 0 | CR3F[3] | 9182 | **해당 없음** | — | |

### 8. FIFO · 대역폭 · 모드 제약

| # | 기능 | 레지스터 · 비트 | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|---|
| C55 | 창 주사선 전용 대체 FIFO 임계값 (SR16[3:0] 대신) | CR5C[4] · CR5C[3:0] | §6.25 9756-9762 · §8.12 11203-11204 · 15331-15336 | **부분 (저장만)** | 관측 불가 (FIFO 타이밍 모델이 없다) | |
| C56 | 표 9-21 제한 (DRAM 크기 · 해상도 · 최소 가로 배율 · MCLK) | — | 14765-14860 | **해당 없음** — 대역폭 사실이다. 위반 시 출력은 **스펙 침묵** | — | |
| C57 | 24bpp 그래픽: 창 위치·폭이 그래픽 4 픽셀 단위, 오클루전 없음 | — | 14846-14850 · 14607 | :1660-1661 (`32·r/24`) · **구현** — 3 dword = 4 픽셀이 식에서 나온다 | 스캔아웃 | |
| C58 | 32bpp ARGB: 「Video window not supported」 | — | 14852 | **해당 없음** — 우리는 그래도 그린다. 이 경우의 출력은 **스펙 침묵** | — | |
| C59 | 1280×1024 8bpp (> 90 MHz, VCLK×2): 비디오가 VCLK 로 돌고 클럭 더블러가 복제 → 가로 배율이 실질 ×2, 위치·폭 2 픽셀 단위, Y 보간 없음 | — | 표 9-21 14795-14807 | **보류** — 클럭 2배 8bpp 모드가 필요한데, 책이 «VCLK ×2» 를 어느 레지스터 조합으로 알아보는지 말하지 않는다(SR7[3:1] = 001 · SR1F 등 후보 중 무엇인지 침묵) — 판정 기준을 못 세운다 | 스캔아웃 | |

### 9. V-Port 비디오 캡처 (CR50-CR58 · CR5C[7:5] · CR3F[7:5,2,1] · GR17[4] · §9.6)

★공통: 레지스터는 전부 원시 저장·되읽기다 (R/W 비트는 되읽기 합격). 캡처 기능은 없고, 게스트에 비디오 입력(디코더)이 없어 관측할 수 없다.

| # | 기능 | 레지스터 · 비트 | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|---|
| C60 | 비디오 핀 구성 — 00 표준 피처 커넥터 · 10/11 캡처 (HREF 상승/하강) | CR50[1:0] | §6.15 9294-9306 · §9.6.7 15235-15257 · 표 9-31 15324-15328 | **부분 (저장만)** | 관측 불가 | ★모순 j (HREF 가 줄을 «시작» 하나 «끝» 내나) |
| C61 | 캡처 켜기 (VREF 하강 에지에서 검사, 필드 중간 시작 없음) | CR51[3] | §6.16 9333-9337 · §9.6.1 15001-15006 | **해당 없음** (V-Port 입력 장치 없음 — 디코더 칩이 없어 들어오는 영상·VREF 가 없다; 사용자 결정) | 관측 불가 | |
| C62 | 필드 선택 (매 필드 · 격 필드 · 홀/짝 · 4 필드마다) + 홀짝 감지 반전 | CR50[7] · CR50[2] · CR58[6] | 9241-9246 · 9268-9292 · 표 9-24 15009-15023 · §6.22 9610-9613 · 15270-15274 | **해당 없음** (V-Port 입력 장치 없음 — 디코더 칩이 없어 들어오는 영상·VREF 가 없다; 사용자 결정) | 관측 불가 | ★모순 k |
| C63 | 인터레이스 캡처 — 홀수 필드는 시작 + 오프셋, 줄 간격 2× 오프셋 | CR50[6] | 9249-9251 · 15081-15096 | **해당 없음** (V-Port 입력 장치 없음 — 디코더 칩이 없어 들어오는 영상·VREF 가 없다; 사용자 결정) | 관측 불가 | |
| C64 | 캡처 클럭: 반전 · 16 비트 포트 · 양 에지 | CR50[5] · [4] · [3] | 9253-9262 · 표 9-31 15313-15323 | **해당 없음** (V-Port 입력 장치 없음 — 디코더 칩이 없어 들어오는 영상·VREF 가 없다; 사용자 결정) | 관측 불가 | |
| C65 | 캡처 형식 — YUV16 · RGB16 · AccuPak · YUV→AccuPak 압축 · Y 만 | CR51[2:0] | §6.16 9340-9362 · 표 9-25 15028-15040 · 1405-1408 | **해당 없음** (V-Port 입력 장치 없음 — 디코더 칩이 없어 들어오는 영상·VREF 가 없다; 사용자 결정) | 관측 불가 | YUV→AccuPak 압축 식(Y 절단 · 4 픽셀 색차 결합)은 **스펙 침묵**. 데시메이션과 AccuPak 은 같이 못 쓴다 (1407-1408) |
| C66 | 가로/세로 데이터 축소 — n 번째마다 유지 (1/2-1/32) | CR52[2:0] · CR53[2:0] | §6.17 9370-9415 · §6.18 9420-9465 · 표 9-29 15203-15222 | **해당 없음** (V-Port 입력 장치 없음 — 디코더 칩이 없어 들어오는 영상·VREF 가 없다; 사용자 결정) | 관측 불가 | 첫 유지 픽셀/줄의 위상은 **스펙 침묵**. ★모순 l |
| C67 | 가로 지연 (왼쪽 클립 0-31 PIXCLK) | CR54[4:0] | §6.19 9470-9496 · 15292-15296 | **해당 없음** (V-Port 입력 장치 없음 — 디코더 칩이 없어 들어오는 영상·VREF 가 없다; 사용자 결정) | 관측 불가 | |
| C68 | 세로 지연 · 휘도 전용 캡처 (자막 · 텔레텍스트) | CR56[4:0] · CR5C[6:5] | §6.20 9502-9548 · §6.25 9726-9752 · §9.6.5 15126-15169 | **해당 없음** (V-Port 입력 장치 없음 — 디코더 칩이 없어 들어오는 영상·VREF 가 없다; 사용자 결정) | 관측 불가 | 「one extra offset is added to the Start address for the display」(15168-15169) |
| C69 | 최대 캡처 높이 (≤ 511 줄, 축소 뒤 줄 수) | CR57 + CR58[5] | §6.21 9553-9585 · 9617-9618 · 15276-15282 | **해당 없음** (V-Port 입력 장치 없음 — 디코더 칩이 없어 들어오는 영상·VREF 가 없다; 사용자 결정) | 관측 불가 | ★모순 m |
| C70 | 캡처 버퍼 주소 = 버퍼 2 기본 (qword 정렬, CR59[0] 무시), CR5E[5:4] 로 교대 | CR58[3:0] · CR5A · CR59[7:1] | 9662-9668 · 표 9-26 15057-15065 · 15074-15079 · 15277-15278 | **해당 없음** (V-Port 입력 장치 없음 — 디코더 칩이 없어 들어오는 영상·VREF 가 없다; 사용자 결정) | 관측 불가 | |
| C71 | 캡처 줄 간격 = CR3D (인터레이스는 ×2) · CR5C[7]=1 이면 1024 | CR3D · CR5C[7] | 9036-9045 · 9733-9736 · 15077-15079 · 15092 | **해당 없음** (V-Port 입력 장치 없음 — 디코더 칩이 없어 들어오는 영상·VREF 가 없다; 사용자 결정) | 관측 불가 | |
| C72 | 자동 이중 버퍼 — 캡처 버퍼는 즉시, 표시 버퍼는 다음 화면의 창 머리에서 바꾼다 | CR5E[5:4]=10 | §9.6.4 15108-15124 | **해당 없음** (V-Port 입력 장치 없음 — 디코더 칩이 없어 들어오는 영상·VREF 가 없다; 사용자 결정) | 관측 불가 | |
| C73 | 현재 캡처 버퍼 (R/O) | CR3F[2] | §6.14 9197-9205 | vga_regs.c — CR3F 쓰기가 b7/b6/b2 를 버려 읽기 전용 0 (V-Port 입력이 없어 상태가 서지 않는다) · **구현** — cl46res cr3f_ro (cl46rb CR3F 는 b7/b6/b2 를 판정하지 않는다) | 되읽기 | |
| C74 | VREF 상태 · 필드 ID (R/O) | CR3F[7] · CR3F[6] | 9163-9168 | **구현** — C73 과 같은 마스크 (vga_regs.c) — cl46res cr3f_ro | 되읽기 | 입력이 연결되지 않았을 때의 값은 **스펙 침묵** (우리 0) |
| C75 | V-Port 인터럽트 — 원천 선택 (VSYNC/VREF), 허용·해제, 상태 비트 | CR3F[5] · CR3F[1] · GR17[4] | 9169-9172 · 9208-9213 · §8.26 11961-11962 | CR3F[5] 원천 선택 vbe.c (=1 이면 VREF — 입력이 없어 요청 없음), GR17[4] 읽기 0 (vga_regs.c), CR3F[1] 저장 · **구현** — V-Port 입력이 없는 기계(디코더 안 꽂은 실기)의 모습 — cl46irq vref_src_off 통과 · vref_src_on SILENT | 되읽기 | ★모순 x (GR17[2] 이 CR3F[2] 를 원천으로 가리킴) |
| C76 | 멀티미디어 프로그래머블 출력 (ESYNC#, MCLK 핀) | GR17[6:5] | 11944-11958 | **해당 없음** (핀) | — | |
| C77 | 독립 캡처 FIFO — 캡처 중에도 오클루전·Y 보간 가능 | — | 1414-1415 · 3241-3243 | **해당 없음** (대역폭 사실) | — | |

### 10. 그래픽 이중 버퍼 (CR5E[2:0])

| # | 기능 | 레지스터 · 비트 | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|---|
| C78 | 표시 그래픽 버퍼 선택 — 000 VGA 호환 · 001 VSYNC 전환 · 010 버퍼 1 (VRAM 0) 강제 · 011 버퍼 2 (CRC/CRD…) 강제 · 100 A18 로 전환 · 101 A19 로 전환 · 111 BitBLT 완료 (GR33[4]=1) | CR5E[2:0] | §6.27 9868-9898 · §9.4.11.4 14361-14365 | **보류** — 000 · 010 · 011 · 111 구현: cirrus_start_latch cirrus_gd54xx.c (010 = 버퍼 1 = 프레임 버퍼 0, 011 = 버퍼 2 = Screen Start A, 111 + GR33[4] = BitBLT 끝마다 전환 cirrus_blt_done_flip 837-845 ← vbe.c); 001 · 100 · 101 은 Start A 그대로 — 무엇이 전환을 일으키는지 TRM 이 정하지 않아 사용자 판단 대기 — cl46res cr5e_buf1 · cr5e_buf2 · gr33b4_flip | 스캔아웃 | 010 · 011 · 111 은 스펙만으로 정확히 판정된다. 「A18 controls switching (0 chooses buffer 2)」의 A18 이 어느 접근(호스트 쓰기?)의 주소인지, 001 의 «VSYNC 전환» 이 무엇을 번갈아 고르는지는 **스펙 침묵** |

### 11. 레거시 오버레이 (CL-GD543X/'4X 호환) · DAC 모드 전환 · 피처 커넥터 · HDR 혼합 모드

| # | 기능 | 레지스터 · 비트 | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|---|
| C79 | SWITCH 원천 — 끔 · 타이밍 (EVIDEO# / OVRW#) · 타이밍 AND 색 키 · 색 키만 | CR1A[3:2] · CR1D[6] | §8.31 12238-12252 · §8.34 12494-12496 · §9.7.1 15349-15389 (표 9-32 15374) | **부분 (저장만)** — CR1A/CR1D 는 원시 저장 (vga_regs.c) | 관측 불가 (P 버스 입력 장치 없음) | 「The overlay logic requires that the video source be synchronous with the display」(15348-15350) |
| C80 | SWITCH 가 켜진 픽셀은 P 버스 픽셀로 교체; CR1A[3:2]≠0 이면 P 버스가 입력이 된다 | | §9.7.2 15392-15397 | **해당 없음** — 외부 소스가 없다 | — | 구동되지 않은 버스 값은 **스펙 침묵** (외부 장치가 「must always drive」, 15432-15436) |
| C81 | DAC 모드 전환 — SWITCH 참/거짓에서 HDR 모드, 그 밖은 VGA LUT | CR1D[2:1] | §8.34 12527-12538 · §9.7.3 15409-15426 (표 9-33) | **보류** (사용자 결정).  SWITCH 는 본래 외부 오버레이(P[7:0] 입력, §9.7.2 15381-15386)용이라 외부 장치 없이는 관측 불가.  내부 경로 「SR18[6] = 1 이면 SWITCH 중에도 프레임 버퍼 데이터」(15388-15390)는 SR18[7:6] = 서명 종류(§8.14 11290-11293)와 충돌 — 어느 쪽을 따를지 미정 | 스캔아웃 (색 키 SWITCH + 「SR18[6]」 이면 내부만으로 관측 가능) | ★모순 n — 내부 관측의 전제 비트가 스펙에서 모순이다 |
| C82 | 「SR18[6]=1 이면 SWITCH 중에도 프레임 버퍼 데이터 사용」 | SR18[6] | 15405-15407 ↔ §8.14 11276 · 11292-11293 | **해당 없음** — 스펙 모순이라 판정할 수 없다 | — | |
| C83 | OVRW# 창 발생기 — CR1B[5]=1 이면 블랭크 카운터가 창을 만든다 (8 픽셀 단위, 보더 없음) · CR1A[7:4] 확장 | CR1B[5] · CR1A[7:4] | §8.32 12326-12333 · §8.31 12221-12232 · §9.7.4.6 15551-15600 | **해당 없음** — OVRW# 는 핀 신호다. CR1B[5] 의 «보더 없는 블랭킹» 은 A 부 범위다 | 관측 불가 | 「Do not confuse this with the video window generator」(15545-15546) |
| C84 | 16 비트 픽셀 버스 · 클럭 더블링 + 오버레이 보간 (두 이웃 평균, 마지막 픽셀 복제) | GR18[6] · GR18[5] | §8.27 11988-12020 · §9.7.5 15644-15680 (표 9-37 15673) · §9.7.6 15696-15705 | **해당 없음** — 동작은 외부 입력이다. GR18 은 R/W 로 저장·되읽기된다 (vga_regs.c) — cl46rb GR18 | 되읽기 | 보간 식은 정확하다 (15702-15705). 다만 외부 입력이다 |
| C85 | 피처 커넥터 입력 구성 (MD54 스트랩, 출력 드라이버 끔) | GR17[3] | §8.26 11964-11968 · 3634-3635 | vga_regs.c (GR17 은 쓴 값을 되읽는다, b4/b1-0 만 실황) · **구현** — cl46rb GR17 (b3 포함) | 되읽기 | |
| C86 | 정적 오버레이 (VESA pass-through: EVIDEO# 를 늘 낮게) | — | §9.7.8 15731-15736 · 표 2-1 900 | **해당 없음** | — | |
| C87 | HDR 5:5:5 + 256 색 혼합 — 픽셀 b15=0 이면 5:5:5 RGB, b15=1 이면 b7:0 팔레트 인덱스 (b14:8 무시) | HDR[4] (HDR[7]=1) | §8.37 12685-12689 · §9.3.2.6 13514-13546 · 13499-13500 | flat_row vbe_render.c (mix) · **구현** — cl46scn hdr_d0_mix | 스캔아웃 (식이 정확하다) | ★「32K Color modes now use 5:5:5 with 256-Color Mix mode」(13499-13500), 그리고 SeaBIOS clext 는 15bpp 에 HDR=F0h 를 쓴다 (b4=1, vbe_render.c 주석). 그래서 b15=1 픽셀은 지금 RGB 로 나온다. 보통 게스트는 b15=0 으로 쓰기 때문에 영향은 b15 를 세운 픽셀에 한정된다 |
| C88 | «HDR 비트가 비디오 창을 켠다» | — | 창 켜기는 CR3E[0] 하나뿐이다 (9129 · 14661). HDR 은 그래픽 DAC 모드만 고른다 (12630-12720) | **해당 없음** — 스펙에 그런 규칙이 없다 | — | 비디오 창 경로는 HDR 과 독립이다 (그림 2-7 1302-1320: 창은 별도 «AccuPak DECODE, VIDEO PIPELINE, ZOOMING, CSC» 경로로 MUX 에 들어간다) |

### 12. TV · VAFC · VPM

| # | 기능 | 레지스터 · 비트 | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|---|
| C89 | TV 출력 · NTSC/PAL 인코더 | — | 이 TRM 에는 TV 출력이 없다. TV 관련 서술은 I²C 로 TV 튜너를 제어할 수 있다는 것 (1461-1462, 3283-3284) 과 캡처 응용 「TV-in-a-window」(1591) 뿐이다 | **해당 없음** | — | |
| C90 | VAFC (VESA Advanced Feature Connector) | — | 용어집의 「EVAFC extended VESA advanced feature」(759, 1840) 만 있다. 레지스터·동작 정의가 없다 | **해당 없음** | — | 피처 커넥터는 VESA pass-through (C86) 와 V-Port (C60) 로만 정의된다 |
| C91 | VPM (Video Port Manager) | — | 소프트웨어 API (1602, 1631, 1657) | **해당 없음** | — | |

### 13. 구현 결함 (스펙 무관)

| # | 기능 | 레지스터 · 비트 | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|---|
| C92 | 래치 배열 밖 읽기 금지 — `cr = ovl − 0x30` (ovl 은 CR30-CR3F 16 바이트) 이라 `cr[0x1D]` 는 `ovl[−19]` 가 된다 | CR1D | — | vga_render_gfx.c · **구현** — CR1D 를 래치 밖에서 라이브로 읽는다 | 관측 불가 (UB) | |

### 요약

#### 상태별 집계 (위 표의 행 기준, 92 행)

| 상태 | 행 수 | 행 |
|---|---|---|
| 구현 | 45 | C3 C4 C5 C6 C7 C8 C9 C10 C12 C13 C14 C15 C16 C17 C19 C20 C22 C23 C25 C27 C28 C30 C33 C34 C37 C38 C39 C40 C41 C43 C44 C46 C47 C49 C50 C51 C52 C53 C57 C73 C74 C75 C85 C87 C92 |
| 부분 | 10 | C1 C2 C21 (스펙 침묵, 그대로) C26 C31 (스펙 침묵, 그대로) C36 C45 C55 C60 C79 |
| 없음 | 3 | C24 C32 C35 |
| 해당 없음 | 31 | C11 C18 C29 C42 C48 C54 C56 C58 C61 C62 C63 C64 C65 C66 C67 C68 C69 C70 C71 C72 C76 C77 C80 C82 C83 C84 C86 C88 C89 C90 C91 |
| 보류 | 3 | C81 (외부 오버레이용 · SR18[6] 내부 경로가 SR18 정의와 모순 — 사용자 결정) · C59 (클럭 2배 8bpp 를 무엇으로 알아보는지 책 침묵) · C78 (010 · 011 · 111 구현, 001 · 100 · 101 의 전환 원천 미정) |
| 합계 | 92 | |

블록별로 보면 이렇다.
- 창 기하·주소·피치 · YUV 4:2:2 · AccuPak · RGB16 · LUT · 줄 복제 확대 · 픽셀 단위 보정(CR5D) · 버퍼 2 · BitBLT 완료 전환 · 밝기 · 키 방식 다섯 가지 · 비디오 어퍼처(YUV12 · 데시메이션): 구현돼 있다.  koumei 의 DCI 경로(CR3E=11h, 1:1)가 이 부분집합이다.
- 그래픽 이중 버퍼(CR5E[2:0])는 010 · 011 · 111 만 구현 — 001 · 100 · 101 은 전환 원천을 TRM 이 정하지 않아 보류(C78).
- 남은 «없음» 3 행: C24 오차 확산 · C32/C35 보간(스펙 침묵, 그대로 둔다).  V-Port C61-C72 는 해당 없음(가상 캡처 소스는 만들지 않는다).  C81 DAC 모드 전환은 보류(스펙 모순).

#### 게스트 영향 순 주요 갭 (Win3.1 DCI54X6 · Win95 Cirrus DirectDraw/DCI · Media Player · Video for Windows — 공명전 AVI)

1. 【스펙 침묵 — 그대로 둔다 (사용자 결정)】 **C31 · C32 · C21 · C35 보간 (가로 5 단계 · 4:2:2 색차 · 세로).** Media Player 의 2× 확대·전체 화면이 블록처럼 보인다. 가중치는 스펙 침묵이라 구조 검사만 가능하다. koumei 는 CR3E[4]=1 (줄 복제) 라 세로는 영향이 없다.
2. **C45 크로마 키 (RGB/LUT 비디오).** 오클루전의 나머지(C40 · C43 색 키 마스크 · 16bpp 8 비트 모드 · 태그 · C92)는 구현돼 있다 — 크로마 키가 RGB/LUT 비디오 창에서 걸리지 않는다.
3. **C1 · C2 적재 시점.** 끄기가 한 프레임 늦다. CR1A[1]=0 의 프레임 중간 반영이 없다. 픽셀 영향은 작다.

#### 스펙이 정확한 픽셀을 주는 곳 / 주지 않는 곳

**주는 것**
- 메모리 배치:
  - YUV 4:2:2: U0 Y0 V0 Y1 (그림 9-11, 13597)
  - 플레이너 어시스트: U0 V0 Y1 Y0 (그림 9-12, 13622)
  - AccuPak 비트 필드 (그림 9-6, 13471-13473)
  - RGB 5:5:5 · 5:6:5 비트 필드 (그림 9-7 · 9-10)
  - 8-bit LUT = 256×18 팔레트 (14748)
- 창 기하:
  - X = 32·R1SZ/bpp + 8·R1Adjust/bpp, W = 32·R2SZ/bpp + 8·R2Adjust/bpp (식 6-3/6-5)
  - WVS·WVE 포함, 0 = 맨 위
  - 주소 22 비트 바이트 (표 9-17), 피치 12 비트 qword (표 9-18)
- 확대: 배율 = 256/code, 0 = 1× (식 9-5). 줄 복제 모드.
- 밝기: Y' = min(255, Y + CR5B[4:0]).
- 키:
  - 8 비트 마스크 비교 `((pix^GRC)&~GRD)==0`
  - 16 비트 비교
  - 태그 GRD[7]==pix[15]
  - 크로마 포함 범위 (세 성분 AND)
  - 비교 시점 (확대 전 · LUT 후 · AccuPak 변환 후)
  - 일치 시 어느 쪽을 보이는가 (색 키 → 비디오, 크로마 → 그래픽)
- 버퍼 선택: CR5E[5:4] 00/01. 그래픽 CR5E[2:0] 010/011. 전환 트리거는 창 머리에서 적용된다.
- HDR 혼합 모드 (b15 로 팔레트/5:5:5 선택).
- 캡처 (관측 가능하다면):
  - 축소 비율
  - 지연 수
  - 최대 높이
  - qword 증가
  - 인터레이스 홀수 필드 오프셋
  - 1024 강제 오프셋

**주지 않는 것 (스펙 침묵)**
- **YUV → RGB 행렬 수치·오프셋·반올림·클램프.** 「CCIR601 encoding」(1440, 13585-13586)이라는 이름뿐이다. 601 역행렬을 쓰는 것은 표준 문서에서 온 추론이고, TRM 의 문장이 아니다.
- 4:2:2 색차 보간 가중. 가로 5 단계 보간의 가중·위상. 세로 보간 필터. 확대 DDA 의 초기 위상 (첫 소스 픽셀/줄을 몇 번 반복하는가).
- AccuPak 5/6 비트 → 8 비트 확장과 4 픽셀 색차 보간. 오차 확산 난수. YUV → AccuPak 압축.
- 창 안 RGB 5 → 8 비트 확장 방식 (복제/0 채움).
- 예약 형식 011/110/111 의 출력. R2SDSZ 를 잘못 프로그램했을 때의 «쓰레기».
- 32bpp · 텍스트 · 플레이너 그래픽 위의 창. 오클루전 + 세로 보간을 함께 켰을 때. 커서와 창의 앞뒤.
- RGB/LUT 비디오 크로마 키의 성분 정밀도. 데시메이션의 첫 유지 위상. 더블 스캔 모드에서 WVS/WVE 의 단위.
- 플레이너 어시스트 산출의 바이트 단위 매핑 (그림만 있다). CR3F[4]=0 일 때 어퍼처 3 의 의미.
- V-Port 가 연결되지 않았을 때 CR3F[7:6] 값. 리셋 시 CR31-CR3F · CR50-CR5E 값 (GRC/GRD/GR17/GR18 만 리셋 값이 있다).

⇒ 스펙만으로 정확한 픽셀을 판정할 수 있는 범위는 다음과 같다: 1:1 창의 위치·크기·주소·피치 (Adjust 포함), RGB16/LUT 창의 색, YUV 4:2:2 의 바이트 배치(색 수치는 제외), 줄 복제 확대의 «어느 줄이 몇 번» 패턴 (DDA 위상을 0 으로 가정할 때), 밝기 포화, 키 판정 다섯 가지, 버퍼 선택, HDR 혼합. YUV 색 수치와 보간 출력은 스펙 밖이다. 이 둘은 CCIR 601 표준·실기·계보가 다른 축(86Box 아님)으로 판정해야 한다.

#### 스펙 내부 모순·오기 (양쪽 줄 번호)

- a. 비디오 주소 오프셋 폭: CR3C[5] 「extends the Video Address Offset to 10 bits」(8997) ↔ CR3D 「This 12-bit value」(9036) · §9.5.4 「This is a 12-bit byte offset」(14691-14692). 표 (9046-9050 · 14696-14698) 은 12 비트다.
- b. CR32 비트 목록: 비트 1 과 비트 0 이 둘 다 「Vertical Zoom Code [0]」(8619-8620).
- c. CR35 필드 이름: R2SDZ (8759-8766) · HR2ASZ (8773) · R2ASDZ (8814, CR36) · R2DSZ (그림 9-21 14504, 표 9-16 14546) · R2SDSZ/R2SDSize (14638, 14646). 다섯 가지 이름이 같은 필드다.
- d. CR38 비트 목록: 8 비트 모두 「WVE [7]」(8868-8875). 본문은 「WVS [7:0]: The Window Vertical End」(8882) — WVE 의 오기다.
- e. CR3A/3B: 「For video capture … CR5D[1:0] has no effect for capture writes」(8962-8963). 주소 하위 비트는 CR5D[3:2] 다 (8945-8956, 9798). CR5D[1:0] 은 R1Adjust (9803) 다.
- f. CR59 비트 목록: 비트 7 「[9] / [17]」, 비트 6 「[9] / [16]」(9638). 비트 6 은 [8] 이어야 한다.
- g. 비디오 이중 버퍼 필드: §9.5.5 「CR5E[4:3] controls the selection」(14704) · 표 9-19 제목 「CR5E[4:3]」(14707) ↔ 같은 표의 열 머리 「CR5E[5:4]」(14709) · §6.27 「5:4 Video Window Double Buffer Control」(9836). [5:4] 가 맞다 (CR5E[3] 은 예약, 9858).
- h. 비트 이름: CR3F[4] 「Auto-Decimation/YUV12 Support Enable」(9152) ↔ §9.2.7.4 「CR3F must be ‘1’」(13236) 는 비트를 적지 않았다.
- i. CR3E[5]: 「AccuPak-to-YCrCb 4:4:2 conversion」(9085) — 4:2:2 의 오기다 (AccuPak 은 4:2:2 로 펼친다, 14982-14983).
- j. HREF 의미: CR50[1:0]=10 「rising edge on HREF starts line」(9302) ↔ 표 9-31 「rising edge HREF ends capture line」(15327) · §9.6.8.2 「A scanline ends with the active edge of HREF」(15298).
- k. 필드 선택 표: §6.15 (9279-9292) 는 CR58[6] 이 없고 「0 1 Capture alternate fields」(9285) · 「1 1 0 Capture odd (or alternate) fields」(9287) 가 있다 ↔ 표 9-24 (15009-15023) 는 CR58[6] 으로 홀/짝을 가르고 「CR50[7]=0, CR50[2]=1」행이 없다.
- l. CR53 절의 표 머리가 「CR52[2:0]」(9441).
- m. CR57 본문 「Video Capture Maximum Height [4:0]」(9574). 필드는 [7:0] 이다 (9558-9565).
- n. SR18[6]: §9.7.2 「If SR18[6] is programmed to ‘1’, data from the frame buffer is used even if the SWITCH signal is active」(15405-15407) ↔ §8.14 SR18[6] = 「Signature Type [0]」(11276, 11292-11293).
- o. 크로마 키 포트: 표 6-1 GR1C 「3DFh」(8547) · GR1D-1F 「3D5h」(8549-8553) ↔ §6.28 「3CFh」(9906) · 표 4043-4049 「3CFh」.
- p. 표 8-22 열 머리 「CRD」(11741) 와 §9.7.4.2 「register CRD」(15524) — GRD 의 오기다 (CRD 는 CRTC 시작 주소 하위다, 6140).
- q. 크로마 키 결과 문장: 「the pixel is replaced with the pixel of graphics source displayed if window not been enabled」(14961-14962) — 문장이 깨져 있다. 뜻(범위 안 → 그래픽)은 §8.34 12497-12500 과 함께 읽어야 정해진다.
- r. Table 9-20 의 100 행 주 「Also selects PCI bus writes」(14752) — 설명이 없다.
- s. CR35 이름: 「Region 2 Source Data Size」인데 본문은 「the number of dwords of **graphics** data that must be fetched for the video window」(8773-8774) 라고 쓴다. 식 6-7 (VideoBPP) · §9.5.2 「R2SDSZ dwords of **video** data」(14638) 가 맞다.
- t. 영역 1 픽셀 보정: CR5D[1:0] 은 「8- or 16-bpp graphics formats only」(9805-9806) ↔ §9.5.2 「except for 24-bpp graphics data」(14607). 32bpp 를 두고 서로 다르게 말한다 (단, 32bpp 는 창 미지원, 14852).
- u. 세로 보간 조건: 2.7 「Y-zooming can be done with interpolation (2× or above)」(1444-1445) ↔ 표 9-21 주 2 「Y-interpolation is disallowed by the software unless **Horizontal** Zoom is 2× or greater」(14856). 조건이 세로 배율이냐 가로 배율이냐가 다르다.
- v. AccuPak 크로마 비트 수: §9.3.2.4 「U and V … 6 bits each」(13465) 와 그림 9-6 (U0 = [11:6], V0 = [5:0]) 은 일치한다. 그런데 §9.5.10 은 패킷을 「four pixels are compressed into a 4-byte packet」(14976-14977) 이라고만 하고, §2.6 은 캡처 쪽 AccuPak 을 「YUV 4:2:2 to AccuPak」(1407) 이라 한다. 반면 표 9-20 은 「Compressed YUV 4:1:1」(14746) 이다 → 4:1:1 (색차 1 쌍/4 픽셀) 이 그림과 맞다.
- x. GR17[2] 본문: 「See CR3F[2] to the determine source of the interrupt request」(11973-11974) — CR3F[2] 는 «현재 캡처 버퍼» 다 (9197). 원천 선택은 CR3F[5] (9169) 다.
- y. 16 비트 색 키 (레거시): §9.7.4.2 는 16 비트 비교에 「SR7[2:1] = ‘11’」(15521-15522) 을 요구한다 ↔ §8.34 CR1D[3] (12507-12512) 와 §9.5.8.1 표 9-22 는 SR7 조건을 말하지 않는다.

---


## 남은 없음·부분

한 줄 = 기능 · 레지스터 · 스펙 줄 · 빠진 것.  보류 행은 각 파트 표에 있고, 여기에는 C81 만 남긴다.

### 파트 A

- 부분 · 페이지 선택 · MISC b5 · 4698-4703 · 저장만 — 홀짝 주소 디코드에 소비자 없음(효과는 스펙 모순, vgastd SILENT)
- 부분 · H/VSYNC 극성 · MISC b6-7 · 4663-4683 · 저장만(극성 자체는 관측 불가)
- 부분 · Feature Control · 3?A/3CA b3 · 4753-4775 · 되읽기만(핀 효과 관측 불가)
- 부분 · 진단 비트 · 3?A b5-4 · 4847-4863 · 패킹 SVGA 모드만 AR12 MUX 대신 토글 (모드 13h 는 MUX 를 따른다 — vgastd isr1_mux_256_*)
- 부분 · SR 인덱스 · 3C4 b7-5 · 5066-5084 · SR10/11 밖에서는 별칭 없음
- 부분 · 512 문자 · SR3 · 5307-5310 · SR4 b1=1 조건 미적용
- 부분 · DE 스큐 · CR3 b6-5 · 5662-5681 · 저장만(위치는 스펙 침묵, vgastd SILENT)
- 부분 · HSYNC 시작·끝·지연 · CR4 · CR5 b6-0 · 5740-5823 · 저장만
- 부분 · 수직 블랭크 끝 · CR16 · 6581-6585 · 테두리 기하가 7비트(블랭크-활성 · 3DA b0 는 8비트)
- 부분 · 스캔라인 HSYNC/2 · CR17 b2 · 6621-6665 · 타이밍만 ×2 — 렌더러 줄 수 미반영
- 부분 · 타이밍 활성 · CR17 b7 · 6621-6622 · 블랭크만 — 3DA 귀선 비트는 계속 돈다(3DA 쪽은 스펙 침묵)
- 부분 · 홀수 맵 → 짝수 체인 · GR6 b1 · 7196-7199 · 저장만
- 부분 · 비디오 상태 MUX · AR12 b5-4 · 7519-7530 · 패킹 SVGA 모드에서 미반영 (모드 13h 는 반영)
- 부분 · 1 MB 제한 · SR7 b0 · 10689-10691 · b0=0 일 때 첫 1 MB 제한 없음
- 부분 · MMIO 위치 · SR17 b2/b6 · 11236-11253 · 12953-12961 · 애퍼처 1-3 끝 · SR7 b0 조건(파트 B §1)
- 부분 · 시그니처 생성기 · SR18-SR1A · 11285-11409 · 서명 값(SR19/SR1A) 계산 없음 — 다항식 스펙 침묵(b0 자동 클리어는 구현)
- 부분 · SR 인덱스 > 1F · SR20-FF · 5083-5084 · 5비트 별칭 없음(판정 약함)
- 부분 · 커서 패턴 위치 · SR13 · 11130 · 16색 플레이너는 2 MB−16 KB 고정(실측 규칙 — 스펙 모순)
- 부분 · 바이트 스왑 어퍼처 · PCI10 + 4/8 MB · 13184-13219 · 직접 접근은 무스왑
- 부분 · 인터레이스 끝 · CR19 · 12189-12196 · 저장만
- 부분 · 이중 버퍼 시작 주소 · CR1A b1 · 12267-12271 · b1=0 즉시 반영 없음
- 부분 · 오버레이 타이밍 · DAC 모드 스위치 · CR1D b6 · b2-1 · 12494-12541 · b2-1(C81) 보류
- 부분 · 예약 HDR 조합 · HDR 11xx1111 · 12706-12720 · 0xF → SR07 규칙(86Box 계보, 스펙 Reserved)
- 부분 · 확장 ROM · PCI30 · 10395-10413 · 13295 · 열린 VBIOS 축 64 KB · b0 의 표시 메모리 끔 부작용 없음

### 파트 B

- 부분 · MMIO 켜기 · SR17[2] · 11248-11253 · SR7[0] 을 추가로 요구
- 부분 · 선형 애퍼처 끝 배치 · SR17[6]=1 · 12955-12957 · 애퍼처 1-3 끝 256 B 가 VRAM
- 부분 · SR17[6] 무시 조건 · SR17[6] + SR7[7:4]=0 · 11236-11238 · B8000 을 내려놓는다
- 부분 · AutoStart 트리거 바이트 · MMIO 0x10-0x12 · 13903-13904 · 0x12 바이트만(스펙 애매)
- 부분 · 색 확장 반전 · GR33[1] · 8401-8403 · 14221-14222 · 불투명에서 fg/bg 안 바꿈(스펙 모순)
- 부분 · 패턴 정렬 · 패턴 주소 · 8068-8069 · 14247-14265 · `& ~7` 만(어긴 경우 판정 불가)
- 부분 · 애퍼처 1/2 스왑 · PCI10 + 4/8 MB · 13184-13219 · 바이트 단위 색 확장 스트림만
- 부분 · dword 색 확장 비트 순서 · GR33[0]=1 · 8062-8063 · byte3 먼저(86Box 실측은 byte0 먼저 — UPSTREAM-DEFECTS §1.19; cl46blt sys_cx_dword_order SILENT)
- 부분 · 커서 패턴 위치 · SR13 · 11129-11136 · 파트 A 와 같음

### 파트 C (V-Port C61-C72 는 해당 없음)

- 부분 · C1 창 끄기 · CR3E[0] · 9133 · 래치라 한 프레임 늦게 꺼진다
- 부분 · C2 창 이중 버퍼 · CR1A[1] · 12268-12272 · =0 의 즉시 반영 없음 · CR3A-3F 도 래치
- 부분 · C21 4:2:2 색차 보간 · — · 13587-13588 · 샘플-홀드 — 스펙 침묵, 그대로 둔다 (사용자 결정)
- 없음 · C24 AccuPak 오차 확산 · CR3E[5] · 9084-9087 · CR3E[5] 안 읽음
- 부분 · C26 예약 형식 011 · CR3E[3:1]=011 · 9117 · YUV 2:1:1 로 디코드(86Box 계보 편차)
- 부분 · C31 가로 확대 · CR31 · 1443-1444 · 14875 · 최근접 복제(보간 아님) — 스펙 침묵, 그대로 둔다 (사용자 결정)
- 없음 · C32 가로 보간 · — · 14875-14877 · 없음
- 없음 · C35 세로 보간 · CR3E[4]=0 · 9089-9091 · CR3E[4] 안 읽음
- 부분 · C36 R2SDSZ · CR35 + CR36[5:4] · 14638-14647 · 무시(정상 값이면 같은 결과)
- 부분 · C45 크로마 키 · CR1D[5] · 14932-14964 · RGB/LUT 비디오에서 안 걸림
- 부분 · C55 창 FIFO 임계값 · CR5C[4:0] · 9756-9762 · 저장만(FIFO 모델 없음)
- 부분 · C60 비디오 핀 구성 · CR50[1:0] · 9294-9306 · 저장만
- 부분 · C79 SWITCH 원천 · CR1A[3:2] · CR1D[6] · 12238-12252 · 저장만(P 버스 입력 없음)
- 보류 · C81 DAC 모드 전환 · CR1D[2:1] · 12527-12538 · 외부 오버레이용, SR18[6] 내부 경로 모순 (사용자 결정)
