# ViRGE/DX 스펙 적합성 카탈로그

> 범위: 비디오 카드 세 장(ViRGE/DX · Cirrus GD5446 · Trio64)의 기능을 **스펙으로** 판정하는 게스트 테스트로
> 닫는 트랙의 ViRGE/DX 판.  ViRGE 는 S3d 3D 엔진까지 범위다.  아직 없음·부분인 것은 맨 끝 절에 모았다.

## 판정 규칙

- **판정자 = 스펙에서 계산한 기대값.**  우리 칩은 **ViRGE/DX (86C375, PCI 5333:8A01)** 이고 스펙은
  `docs/ref/datasheets/` 의 두 문서다(받는 곳: 그 폴더 README).
  - **DB019-B** (1996-08) — 원조 ViRGE(86C325, 5631) 데이터북.  기본.
  - **ViRGE/DX & GX 3D Accelerators** (Preliminary, 1997-04) — «Changes from ViRGE» 차이 문서.
    **둘이 다르면 차이 문서가 이긴다.**  부 A/B/C 는 DB019-B 로 쓰였고, 그 판정을 바꾸는 항목은
    부 DX §2 「기존 카탈로그 정정」에 있다 — **행을 읽을 때 DX §2 를 먼저 본다.**
- **86Box 는 판정자가 아니다.**  같은 테스트를 86Box 에서 돌려 «86Box ≠ 스펙» 이면
  `docs/oracle/UPSTREAM-DEFECTS.md`, «우리 ≠ 스펙» 이면 우리 결함이다.  우리 코드 일부가 86Box
  계보라 둘의 일치는 독립 증거가 아니다(예: MM81E8 비트 13-15 되읽기 소실은 86Box 에 있다 —
  부 DX §2.4).
- **스펙 침묵** 칸(래스터화 규칙·반올림·YUV 계수·필터 가중치·포그/알파 식 등)만 86Box·실기
  대조로 넘긴다.  각 부의 요약에 「스펙이 정확한 픽셀을 주는 곳 / 주지 않는 곳」 목록이 있다.
- **스펙 내부 모순**은 양쪽 줄 번호와 함께 행에 적혀 있다.  표와 본문이 갈리면 본문(장)을 따른다
  (호환 페이지는 유산이고 확장 장이 이긴다).
- 행 상태: **구현**(그 필드의 스펙 의미를 수행하는 코드를 확인함) · **부분**(빠진 것 한 줄;
  «저장만» = 되읽기는 되나 동작 없음) · **없음** · **해당 없음** · **보류**(책이 모호·모순이라 우리 선택을
  적어 둔 것 — 앱에서 문제가 나면 후보).
- **LPB 는 «해당 없음 (LPB 장치 없음)»** 으로 둔다 — LPB 건너편 칩(비디오 디코더 · MPEG 디코더)이 없는
  보드와 같은 상태다(사용자 결정).  저장·되읽기만 되는 LPB 레지스터도 같은 판정이다.
- 행의 코드 위치는 파일·함수 이름으로 적는다(줄 번호는 적지 않는다).  경로는 달리 적지 않으면 `src/guest/vga/`.

## 테스트 계획

- 수단: `.COM` 게스트 프로그램이 레지스터를 직접 다루고, 판독은 되읽기(rb) · 지오메트리(dims) ·
  화면 픽셀(READ_RECT) 채널(`DESIGN-VGA-VERIFIER.md`).  동영상·코덱 불필요.
- 기대값은 **테스트 안에서 스펙 식으로 계산**한다(ROP 256 · BitBLT 겹침 4 경우 · 패턴 · 클립 ·
  블렌드 /8 · 1차 하위 0 채움 등).  스펙이 값을 정하지 않거나 스스로 모순인 행은 **SILENT** — 관측만 적고
  판정하지 않는다.
- 한 스위트 = 카탈로그 장 하나.  행 끝의 스위트 행 이름(예: «virge2d de0_fill»)이 그 행을 판정한다.
- 3D 검증 틀은 ViRGE 전용으로 굳히지 않는다 — 삼각형 셋업 · 텍스처 · Z · 알파 판정은 칩 무관 기대값 계산기로.
- 구동: `tools/verify-vga.sh <스위트>`(양축) · `--ours`(우리 축만).  되읽기 판정표 `tools/tests/device/virgerb_tab.h`.
  소스는 `tools/tests/device/<스위트>.c`.

| 스위트 | 다루는 것 | 비고 |
|---|---|---|
| ① 되읽기 `virgerb` | 부 A 전 레지스터 + S3d · 스트림 · MPC/DMA/LPB 레지스터 되읽기 (325 레지스터) | 판정하지 않는 것: 전원 기본값(POST 가 바꾼다) · 런타임 상태 비트 · 트리거 레지스터(RONLY) · 스펙이 모순되는 행(SILENT).  레지스터 사이 관계(MM8504[31:24] = MM8508[31:24], PCI 2Ch = CR81-84, MMFF20 거울)는 표로 못 써서 이 스위트가 안 본다.  ★되읽기 통과는 «저장된다» 까지다 — 동작은 ②-⑤ 가 판정한다 |
| ② S3d 2D 정확 픽셀 `virge2d` | BitBLT · 채우기 · 선 · 폴리곤 · 투명 · DE · FDO (부 B) | 8bpp(VBE 101)만 — 16/24bpp 와 X 주축·분수 Y 주축 선(스펙 침묵)은 없다.  SILENT = 패턴 원점 · 채우기 XP/YP |
| ③ 스트림 합성 `virgestr` | 1차/2차 스트림 · 합성 모드 · 키 · 버퍼 선택 · PSFC 001 (부 C · 부 DX §2.4) | SILENT = YUV 3 형식 · 2배 확대 · 16비트 하위 비트(스펙 침묵).  KRGB-16 1차 K 비트 경로는 시험 행이 없다 |
| ④ 인터럽트·상태 `virgeirq` | 3C2 b7 · CR11 b4/b5 · CR32 b4 · MM8504/850C · PCI 3Ch/3Dh (부 A §1/§3/§6/§11/§12/§13 · 부 B §2) | SILENT = 엔진 유휴 비트 극성(스펙 모순) · «허용 꺼짐에서 래치가 서나» |
| ⑤ S3d 3D `virge3d` | 3D 삼각형 · 선 · Z · 텍스처 · DX 3D 모드 (부 B §9-§13 · 부 DX §1.6/§2.3) | 3D 엔진 = `s3d_3d.c` (86Box 포팅 + 스펙 우선, 머리 주석 D1-D11) |
| ⑥ 제어 레지스터 동작 `virgectl` | 잠금 · 선형/MMIO 창 · CR43 b7 · SR15 적재 · 3C2 프리셋 (부 A §3/§6/§7/§10/§11) | 실모드 픽스처(`virgectl-rm.img`) — 선형 창 행은 unreal 모드.  SILENT = 잠긴 레지스터의 읽기값 · 꺼진 선형 창 읽기값 · CR68 읽기의 A5 · 3C2 프리셋의 SR15 b1 조건(스펙 모순 7541 ↔ 9802) |
| ⑦ 스캔아웃 동작 `virgescn` | HW 커서(MS/X11 · CR48 적재 · 부분/화면 밖) · 활성 영역 블랭크 · CR22/24/26 · 3C0 읽기 · SR0 · CR67 01 · CR5D · CRE/CRF 확장 (부 A §3/§5/§8/§9) | 수평 블랭크 = 검정(ViRGE 만).  SILENT = CR45 b4 배치 · CR24 b7 극성 · CR26(DX 재정의) · CR67 01 2차 창 좌표 · `cr5d_b3_ehb6`(끝 비트 6 ↔ 64 DCLK 연장 모순) · `cr5d_b1_width`(2304 px 가 우리 표면 1600 px 에 안 들어간다) |
| ⑧ 잔여 항목 `virgemix` | 3C0/3C1 AFF · 3DA b5-4 · SR0 · SRA · CR66/MM8504 리셋 · MM850C b0 · 64K 선형 창(CR6A 페이지) · A000 차단 · 빅엔디안(CR53 · CR54 · CR61 · PCI04 b1) · S3d 2D 16/24 bpp | 실모드 픽스처(`virgemix-rm.img`). SILENT = CR5D b1 · SR10/11 · 리셋 효과 · 엔진 둘 다 끔 · 64K 창 위 · 작은엔디안 CR53 스왑 · 24 bpp |
| ⑨ 잔여 `virgeres` | ViRGE 고유 잔여 항목 — 뱅크·표시 시작 합성 · CR31 b0 · 디코드 게이트 · CR53 b5 · CR3F/CR23 · 8204/8588/859C · 81CC b7 · 채우기 XP/YP · 명령 DMA · RAMDAC 서명 · 클럭 계수기 · PCI 2Ch · 대체 이미지 포트 · 직렬 포트 · S3d 리셋 · CR45 b4 | 실모드 픽스처. SILENT = d28_cr26(델타 자체 모순) · clk_mclk · cdma_cddon · fifo_ovf · pat_narrow · str_narrow · img_xy00 mono_xy00(CPU 소스 방향 침묵) · 환경 조건(V86 · 3C3 b0=1 등)의 행. cr65_b2_gate 는 극성 없이 «게이트가 있다» 만. sig_frame_black 은 vCPU 가 한 프레임 놓치면 2 프레임 접힘(타이밍 행) |
| 표준 VGA `vgastd` (세 카드 공통, ViRGE 판 `vgastd-virge`) | 밑줄 · CR17 b2/b7 · CR16 · SR4 b1 · 3DA b5-4 MUX · SR3 글꼴 · MISC b1 | S3 책이 정하지 않아 SILENT = 밑줄 속성 규칙(보이면 줄만 판정) · CR3 스큐 · MISC b5 효과 · 3C3 b0 · CR16 3DA b0 |
---

## S3 ViRGE 기능 카탈로그 — 파트 A (VGA 표준 · 확장 SR · 확장 CR · Misc MMIO · PCI 구성)

- 판정 기준(정본) = **S3 DB019-B (1996-08)** `docs/ref/datasheets/S3-DB019-B-ViRGE-1996-08.txt` (아래 "txt 줄" 은 이 파일의 줄 번호).
  B-표 줄 = 부록 B 표의 항목 줄, § 줄 = 본문 상세 설명 줄.
- 대상 구현 = `video = s3_virge_dx` 판 (vga_card_is_s3() && !vga_s3_is_trio64()). 경로는 모두 `src/guest/vga/` 기준(달리 적은 것 제외).
- ★**전제 편차 (모든 행에 걸림)**: DB019-B 는 **ViRGE (86C325, PCI 5333:5631, CR2D/2E=56/31)** 데이터북이다. 우리는 **ViRGE/DX (86C375, 5333:8A01, CR2D/2E=8A/01)** 를 흉내 낸다(vga_device.c, vga_regs.c). 칩 ID·PLL R 필드 폭 등 /DX 가 다른 곳은 "의도적 편차(/DX)" 로 표시한다 — 스펙만으로는 /DX 동작을 판정할 수 없는 자리다.
- 상태: **구현** = 그 필드의 스펙 의미를 수행하는 코드를 확인함 · **부분** = 무엇이 빠졌는지 한 줄 · **없음** · **해당 없음**(핀/전기/테스트 전용 등 에뮬레이터에서 의미 없음).
  "저장만" = 되읽기는 되나 동작 의미 없음 → 부분.
- 검증 채널: 되읽기 · 스캔아웃 · 타이밍 · 부작용 · 관측 불가.
- Section 2-4 (Mechanical / Pins / Electrical, txt 506-2580): **해당 없음** — 에뮬레이터에 핀·전기 특성 없음. 아래에서도 핀 방향/트라이스테이트/패드 타이밍 비트는 "해당 없음" 으로 묶는다.

---

### 1. 일반 레지스터 (MISC · Feature · Input Status · 3C3)

| 기능 | 레지스터 (포트/인덱스 · 비트) | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| I/O 주소 선택 (3Bx/3Dx) | 3C2 W / 3CC R · b0 | B-1:17278-17293 · §16.1 7519-7521 | vga_regs.c (읽기 필터), (쓰기 필터), · 구현 | 되읽기 · 부작용 (반대편 포트 0xFF/무시) | |
| CPU 비디오 메모리 접근 허용 | 3C2/3CC · b1 | 7523-7525 | vga_regs.c 저장 — 바뀌면 EPT·선형 창 재평가, 되읽기; vga_dispmem_on vga_device.c = PCI04 b1 ∧ MISC b1 — A0000 창 vga_mem.c · EPT · 선형 창 매핑 vbe.c (레지스터(MMIO) 창은 표시 메모리가 아니라 제외) · 구현 · virgerb MISC · vgastd misc_b1_a0000 | 부작용 (b1=0 에서 A0000 · LFB 무응답) | 응답하지 않을 때의 읽기값은 스펙 침묵(우리 0xFF) |
| DCLK 선택 | 3C2/3CC · b3-2 | 7535-7542 · §9.2 3688-3695 | vga_regs.c 저장 · SR15 b1 일 때 00/01 → SR12/SR13 프리셋(61/28 · 64/5D), 11 → 적재(s3v_dclk_load) · vga_dot_clock vga_regs.c (00=25.175, 01=28.322, 11=적재된 PLL) · 구현 · virgectl misc_00_preset · misc_01_preset · misc_clk_00_01 · misc_00_b1off | 타이밍 (3DA 주기) · 되읽기 · 부작용(SR12/13 되읽기) | 10=Reserved(7538) → 우리 25.175 MHz 결정은 스펙 침묵 |
| 예약 | 3C2 · b4 | 7544 | 되읽기 0 (vga_regs.c) · 구현 | 되읽기 | |
| 상위 64K 페이지 선택 | 3C2/3CC · b5 | 7546-7548 | vga_regs.c 저장, 되읽기, 메모리 경로 미사용 · 부분(저장만: odd/even 페이지 선택 효과 없음) · virgerb MISC · vgastd misc_b5_chain · misc_b5_chain4 · misc_b5_page(SILENT — S3 책은 어느 모드·어느 주소 비트인지 안 정함) | 부작용 (홀짝 모드 메모리) | |
| HSYNC/VSYNC 극성 | 3C2/3CC · b6, b7 | 7550-7556 | vga_regs.c · 부분(저장만) · virgerb MISC | 되읽기만 (극성은 관측 불가) | |
| Feature Control VSYNC OR DE | 3?A W / 3CA R · b3 | B-1:17294-17301 · 7560-7577 | vga_regs.c (3?A 쓰기 b3 저장), (3CA 읽기) · 구현(되읽기; 핀 효과는 관측 불가) · virgerb FCR | 되읽기 | 핀 효과 자체는 관측 불가 |
| 모니터 SENSE | 3C2 R (Input Status 0) · b4 | B-1:17302-17306 · 7602-7604 · §8.5 3473-3481 | vga_regs.c (팔레트 0 의 R+G+B ≥ 0x4E → 0, 아니면 0x10) · 구현 | 되읽기 (DAC 0번 값 바꿔 가며) | 330 mV 비교기의 수치 대응은 스펙 침묵 — 임계 0x4E 는 86Box 계보 |
| 수직 귀선 인터럽트 대기 | 3C2 R · b7 | 7608-7612 · §12.7 5442-5456 | vbe.c s3v_isr0_bit7 (래치 s3v_vint_pending), vga_regs.c · 구현 · virgeirq 1a_vga_pend · 1b_vga_clr · 1c_vga_rearm | 되읽기 · 부작용(IRQ) | CR11 b4/b5 · CR32 b4 와 한 묶음 (§6 참조) |
| 디스플레이 비활성 (H/V 블랭크) | 3?A R (Input Status 1) · b0 | B-1:17320-17326 · 7628-7631 | vga_regs.c (vblank 또는 hblank 창) · 구현 | 타이밍 | hblank 창이 CR5D b2(블랭크 시작 b8)를 쓴다(calculate_retrace_timing vga_regs.c — virgescn cr5d_b2_3da).  CR5D b3 은 책 모순이라 보류(§3) |
| 예약 = 1 | 3?A R · b2 | B-1:17323 "Reserved = 1" · 7635 | vga_regs.c (S3 이면 0x04) · 구현 · virgerb ISR1 | 되읽기 | ★싸게 고칠 수 있는 되읽기 편차 |
| 수직 귀선 활성 | 3?A R · b3 | 7637-7639 | vga_regs.c (vrstart..vrend 창), calculate_retrace_timing vga_regs.c · 구현 | 타이밍 | |
| 비디오 피드백 (AR12 b5-4 MUX) | 3?A R · b5-4 | 7647-7651 · AR12 9301-9310 | vga_regs.c — 텍스트 모드(vga_text_attr_out render.c) · 표준 16 색 평면 그래픽 · 모드 13h(vga_gfx_attr_out render.c — 13h 는 AR10 b6 팔레트 우회라 출력 = 픽셀 바이트, S3 의 256 색 주사는 평평하게 센다)는 빔 위치의 속성 출력에서 AR12 b5-4 로 고른 두 비트, 향상(패킹) 모드만 읽을 때마다 토글 · 부분(향상 모드의 픽셀 출력 MUX 미반영) · virgemix isr1_vdt_mux00-11 · vgastd isr1_mux_gfx00-11 · isr1_mux_256_00-11 | 되읽기 | |
| AFF 리셋 | 3?A 읽기 부작용 | §16.5 9096-9097 | vga_regs.c · 구현 | 부작용 (다음 3C0 쓰기가 인덱스) | |
| VGA 디스플레이 활성 | 3C3 · b0 | B-1:17327-17330 · 7657-7671 | vga_regs.c 저장, 되읽기 · 부분(저장만: 0 이어도 디스플레이/디코드 안 끔) · virgerb 3C3 · vgastd p3c3_b0(SILENT — «display» 가 화면인지 칩 기능인지 책이 안 정함) | 되읽기 · 스캔아웃 | §13.1 웨이크업(5500-5502) 이 이 비트로 시작 |

### 2. 시퀀서 (SR0-SR4 · 인덱스)

| 기능 | 레지스터 | 스펙 근거 | 우리 구현 | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| SR 인덱스 | 3C4 · b4-0 (b7-5 예약) | B-1:17331-17333 · 7698-7705 | vga_regs.c (8비트 저장), 되읽기 · 구현 | 되읽기 | b7-5 되읽기 값은 스펙 침묵(R) |
| 비동기/동기 리셋 | SR0 · b0, b1 | B-1:17336-17339 · 7742-7748 "no function for ViRGE" | vga_regs.c — S3 는 SR3/charmap 지우기 없이 저장만(스펙 «no function») · 구현 · virgemix sr0_nofunc · virgescn sr0_keeps_sr3 | 되읽기 · 부작용(SR3) | |
| 8/9 도트 문자 클럭 | SR1 · b0 | 7766-7768 | vga_dots_per_clock vga_regs.c, render.c, 타이밍 vga_regs.c · 구현 | 스캔아웃 · 타이밍 | |
| 시리얼라이저 2/4 문자마다 로드 | SR1 · b2, b4 | 7772-7774, 7790-7792 | vga_regs.c 저장, planar 경로 loadevery vga_render_gfx.cbpp 경로 (b2 만) · 부분(8bpp 경로는 b4 무시, 텍스트 경로 미적용) | 스캔아웃 | |
| 내부 도트 클럭 = DCLK/2 | SR1 · b3 | 7776-7780 | vga_regs.c x_dotclockdiv2, · 구현 | 스캔아웃 · 타이밍 | |
| 화면 끔 | SR1 · b5 | 7794-7796 | vga_display_blanked vga_raster.c · 구현 | 스캔아웃 | |
| 평면 쓰기 허용 | SR2 · b3-0 | B-1:17347-17349 · 7813-7815 | vga_regs.c, vga_mem.c · 구현 | 부작용 (VRAM) | |
| 글꼴 B / 글꼴 A 선택 | SR3 · b4,1-0 / b5,3-2 | B-1:17350-17353 · 7837-7860 | vga_text_charmap_addrs vga_regs.c — S3 는 SR4 b1 = 0 이면 글꼴 선택의 셋째 비트(b4/b5)만 남겨 글꼴 0/4 만 (7837-7841) · 구현 · vgastd font_map1 · font_sr4b1 | 스캔아웃 (텍스트) | 7859 "same table as the character font select A" — B 를 A 로 잘못 적은 스펙 오타 |
| 확장 메모리 (256K) | SR4 · b1 | B-1:17354-17357 · 7887-7889 | vga_regs.c 저장, 되읽기 · 0 이면 평면당 16 KB · 홀짝 32 KB 만 디코드: vga_window_decodes vga_mem.c · svga_decode_addr svga_core.c · §uvga 빠른 쓰기 게이트 vga_mem.c · 구현(Chain-4 는 영향 없음) · vgastd sr4_b1_hi · sr4_b1_lo | 부작용 | 범위 밖 접근이 어디로 접히는지는 스펙 침묵 — 우리는 디코드 안 함 |
| 순차/홀짝 주소 | SR4 · b2 | 7891-7896 | vga_regs.c, vga_mem.c · 구현 | 부작용 (VRAM) | |
| Chain-4 | SR4 · b3 | 7898-7908 | vga_regs.c, vga_mem.c · 구현 | 부작용 · 스캔아웃 | |
| 미정의 SR05-07 | SR5-7 | (표 없음) | vga_regs.c → 0xFF · 구현 | 되읽기 | 스펙 침묵 (86Box 계보) |

### 3. CRTC 표준 + 확장 타이밍 (CR0-CR18 · CR3B · CR3C · CR42 · CR43 · CR5D · CR5E)

| 기능 | 레지스터 | 스펙 근거 | 우리 구현 | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| CRTC 인덱스 폭 | 3?4 · b7-0 | B-1:17372 "7-0" · 7941-7946 · CR39 "CR40 through CRFF" 10584 | vga_regs.c (ViRGE 0xFF, Trio64 0x7F) · 구현 | 되읽기 · 부작용(0x92→CR12 별칭 없음) | ★과제 메모의 "7비트" 는 이 데이터북과 맞지 않는다 — DB019-B 는 표준 장(7945)·확장 장(10584) 모두 8비트. Trio64 의 7비트는 다른 칩 |
| 확장 CR 저장 공간 | 3?5 · idx>0x18 | §18 10149-10153 | vga_regs.c (읽기), (쓰기, vs.s3.crtc[256]) · 구현 | 되읽기 | 0x19-0x2C 미정의 인덱스는 원시 저장 — 스펙 침묵 |
| 수평 총계 (+b8 CR5D b0) | CR0 · b7-0 | B-1:17376 · 7979-7989 · CR5D 11301 | vga_regs.c (htotal, CR5D b0), CR43 b7 2배 = 클럭 절반 · 구현 · virgectl cr5d_ht8 · cr43_hctr_x2 | 타이밍 | |
| 수평 표시 끝 (+b8 CR5D b1) | CR1 · b7-0 | 7998-8007 · 11303 | 향상 모드 폭 vbe_render.c (CR5D b1 포함), 블랭크 vga_regs.c, 레거시 폭 vga_render_gfx.c · 테두리 표시 끝 vga_regs.c (CR5D b1) · 부분(CR43 b7 폭 미적용) · virgemix cr5d_hde8(SILENT) · virgescn cr5d_b1_width(SILENT — 2304 px 가 우리 표면 1600 px 에 안 들어간다) | 스캔아웃 | |
| 수평 블랭크 시작 (+b8 CR5D b2) | CR2 · b7-0 | 8023-8032 · 11305 | 활성 영역 블랭크 vga_blank_active vga_regs.c (CR5D b2 포함), 3DA b0 · 테두리의 hbstart vga_regs.c 도 CR5D b2 · 구현 · virgescn hb_base · cr5d_b2_shb8 · cr5d_b2_3da | 타이밍 · 스캔아웃(테두리) | |
| 수평 블랭크 끝 (7비트: CR3[4:0]+CR5[7]+CR5D[3]) | CR3 · b4-0 | 8048-8053 · 5680-5682 | vga_regs.c (블랭크), (타이밍) — 6비트까지, CR5D b3 64 DCLK 연장은 Trio64 만 · 보류(ViRGE 의 CR5D b3 미적용 — 책 안에서 정의가 갈려(EHB 끝 비트 ↔ 64 DCLK 연장) 의도적으로 둔다, vga_regs.c 도 ViRGE 는 보류) · virgescn cr5d_b3_ehb6(SILENT) | 타이밍 · 스캔아웃 | 모순: CR5D 표 "End horizontal blank bit 7"(17932) · 본문 "EHB 7 … (CR3) Bit 6"(11307) · CR3 본문 "seventh bit"(8053) — 같은 비트를 bit 6/bit 7 로 달리 부른다 |
| 디스플레이 인에이블 스큐 | CR3 · b6-5 | 8055-8066 | 저장만 (CR3 b6-5 소비자 없음) · 부분(저장만) · vgastd cr3_skew1-3(SILENT — 어느 책도 그림 위치를 안 정함) | 스캔아웃 | |
| 수평 동기 시작/끝·스큐 | CR4 · b7-0, CR5 · b4-0, b6-5, CR5D b4/b5 | B-1:17386-17391 · 8083-8126 · 11309-11311 | 저장만 (HSYNC 를 아무 데서도 계산 안 함; CR35 b5 잠금만 vga_regs.c) · 부분(저장만) | 관측 불가 (상태 비트에 HSYNC 없음) — 되읽기만 | |
| 수평 블랭크 끝 b5 | CR5 · b7 | 8128-8129 | vga_regs.c · 구현 | 타이밍 | |
| 수직 총계 (11비트) | CR6 + CR7 b0/b5 + CR5E b0 | 8143-8153 · 11336 | vga_regs.c · 구현 | 타이밍 | 모순: §14 표 "bit 9 is bit 5 of CR47"(5689) vs 8144 "bit 5 of CR7" |
| CRTC 오버플로 | CR7 · b0-b7 | B-1:17394-17402 · 8162-8182 | 각 필드 리더에 분산: VT/VRS/SVB vga_regs.c, VDE 2724-2734, LC 2730-2732 · 구현 | 타이밍 · 스캔아웃 | |
| 프리셋 행 스캔 | CR8 · b4-0 | B-1:17403-17407 · 8205-8208 | vga_raster.c, vga_render_gfx.c · 구현 | 스캔아웃 | |
| 바이트 팬 | CR8 · b6-5 | 8210-8211 | cirrus_start_latch cirrus_gd54xx.c · 구현 | 스캔아웃 | |
| 최대 스캔 라인 / SVB b9 / LC b9 / 더블 스캔 | CR9 · b4-0, b5, b6, b7 | B-1:17420-17424 · 8230-8243 | vga_render_gfx.c, vga_regs.c · 구현 | 스캔아웃 | |
| 텍스트 커서 시작/끔 · 끝 · 스큐 | CRA · b4-0, b5; CRB · b4-0, b6-5 | B-1:17425-17432 · 8265-8302 | vga_device.c, render.c, 스큐 = 주소 가산 vga_regs.c · 구현 | 스캔아웃 | |
| 표시 시작 주소 (20비트) | CRC/CRD + CR69 b3-0 (+옛 CR31 b5-4 / CR51 b1-0) | 8313-8334 · 5692-5693 · 10267-10274 · 11579-11583 | cirrus_start_latch cirrus_gd54xx.c, vbe_render.c, 표시 시작 확장 = s3_bank_recompute vga_regs.c (CR69 b3-0≠0 이면 그것, 아니면 CR31 b5-4 OR (CR51 b1-0 << 2)) — CR31/CR51/CR69 쓰기마다 재계산, 세 레지스터는 쓴 값 그대로 되읽힘 · 구현 · virgeres cr69_rw · cr69_vs_cr31 · cr31_b54_rw · cr51_b10_rw | 스캔아웃 · 되읽기 | 모순: CR69 표 "4-0 Display start address bits 19-16"(18001) vs 본문 "Bits 3-0"(11579) · CR32 본문 "bits 4-0 of CR69"(10317) |
| 커서 위치 주소 (20비트) | CRE/CRF + CR69 | 8338-8359 · 5694-5695 | vga_cursor_addr vga_regs.c — S3 는 시작 주소 확장(CR69, 아니면 CR31 b5-4 · CR51 b1-0 — s3_bank_recompute 의 ma_ext)을 b19-16 으로 붙인다 (DB019-B CRE 8347 · 표 14-1 5693-5695) · 구현 · virgescn cur_ext | 스캔아웃 (텍스트 커서) | B-1 은 CRE/CRF 를 "Enhanced Mode 의 HW 커서 전경/배경색" 이라고도 적는다(17437-17441) — 본문·CR4A/4B(10870-10909) 와 모순, CR4A/4B 가 이긴다 |
| 수직 귀선 시작 (11비트) | CR10 + CR7 b2/b7 + CR5E b4 | 8379-8381 | vga_regs.c · 구현 | 타이밍 | |
| 수직 귀선 끝 | CR11 · b3-0 | 8397-8402 | vga_regs.c · 구현 | 타이밍 | |
| 수직 인터럽트 클리어/비활성 | CR11 · b4, b5 | 8404-8418 · §12.7 5446-5456 | vbe.c (CR11 b4=0 래치 지움·유지), (b5=0 허용), 쓰기 훅 vga_regs.c s3v_crtc_written · 구현 · virgeirq 1a-1d · 5b_vga_dis_mask · 5c_vga_held_mask | 부작용(IRQ) · 되읽기(3C2 b7) | |
| 리프레시 3/5 | CR11 · b6 | 8428-8433 | 저장만 · 해당 없음 | 관측 불가 | DRAM 리프레시 |
| CR0-7 쓰기 잠금 (CR7 b4 제외) | CR11 · b7 | 8435-8439 | s3v_std_crtc_lockmask vga_regs.c (CR11 b7 · CR33 b1 의 CR7 b1/b6 예외 · CR35 b4/b5), 적용 · 구현 · virgectl cr11_cr0 · cr11_cr4 · cr11_cr6 · cr11_cr7_lcm8 · cr11_cr7_vde | 부작용 (쓰기 무시) · 되읽기 | |
| 수직 표시 끝 (11비트) | CR12 + CR7 b1/b6 + CR5E b1 | 8448-8457 | vga_regs.c, vga_vdisplay_end vga_regs.c, vbe_render.c · 구현 | 스캔아웃 · 타이밍 | |
| 논리 화면 폭 (10비트) | CR13 + CR51 b5-4 (/ CR43 b2) | B-1:17453 · 8473-8487 · 10788-10790 · 10994-10996 | cirrus_rowoffset cirrus_gd54xx.c, vga_recalc_line_offset vga_regs.c, vbe_render.c · 부분(CR31 b3 "doubleword 강제"(8486-8487, 10263-10265) 가 레거시 line_offset 에 미반영 — 향상 경로는 ×8 고정이라 결과적으로 맞음) | 스캔아웃 | rowoffset=0 → 256 처리는 86Box 계보, 스펙 침묵 |
| 밑줄 위치 | CR14 · b4-0 | 8504-8505 | vga_render_text render.c — AR10 b1 일 때 속성 01h/09h 칸의 스캔라인 CR14[4:0] 을 전경으로 · 구현 · vgastd ul_ar10b1_on · ul_attr09 · ul_ar10b1_off | 스캔아웃 (흑백 속성 텍스트) | AR10 b1 과 한 묶음.  DB019-B 는 «(밑줄 스캔라인 수) - 1» 이라 적고 어느 속성이 밑줄인지 안 말한다 — 01h/09h 규칙은 VGA(GD5446 TRM 7421-7445)의 것.  vgastd 는 «밑줄이 보이면 그 줄이 CR14 인지» 만 판정 |
| 4문자마다 카운트 | CR14 · b5 | 8507-8511 | planar 그래픽 경로 dwordincr vga_render_gfx.c · 부분(텍스트·8bpp 경로 미적용) | 스캔아웃 | |
| 더블워드 모드 | CR14 · b6 | 8513-8515 | vga_scan_remap vga_render_gfx.c, vga_regs.c · 구현 | 스캔아웃 | |
| 수직 블랭크 시작 (11비트) | CR15 + CR7 b3 + CR9 b5 + CR5E b2 | 8533-8542 | vga_regs.c · 구현 | 스캔아웃 (높이 클램프) · 타이밍 | 첫 블랭크 줄 = 값 + 1 (§vblank-start 2026-12-29 · virgescn vb_start_edge · vgastd cr15_edge) |
| 수직 블랭크 끝 (8비트) | CR16 · b7-0 | 8557-8562 "least significant 8 bits … 255" | 활성 영역 블랭크 vga_blank_active vga_regs.c (8비트), 테두리 vga_regs.c (`& 0x7F`, 7비트) · 부분(테두리 경로 7비트, vga_regs.c) · virgescn cr16_8bit · vb_base · virgerb CR16 · vgastd cr16_base · cr16_b7 | 스캔아웃 (위쪽 테두리) | IBM/86Box 계보의 7비트 — 스펙과 상충.  Trio64 판은 책 모순(DB014-B 8461 «8 bits» ↔ 8465 «maximum 63 scan line units»)으로 보류로 옮겼지만, DB019-B 는 8557-8562 에서 «8 bits … maximum 255» 로 일관돼 모순이 없다 — 이 행은 보류로 옮기지 않았다 |
| CGA/HGC 뱅크 (MA13/MA14 치환) | CR17 · b0, b1 | 8585-8600 | vga_render_gfx.c · 구현 | 스캔아웃 | |
| 수직 총계 2배 (HR/2) | CR17 · b2 | 8602-8609 | calculate_retrace_timing vga_regs.c — 수직 총계·표시 끝·귀선 시작/끝을 ×2, CR17 쓰기마다 재계산 · 부분(타이밍만 — 렌더러는 프로그램된 줄을 한 번씩 그린다) · vgastd cr17b2_ratio | 타이밍 · 스캔아웃 | CR35 b5 가 잠그는 비트(10462) |
| 워드 모드 카운트 /2 | CR17 · b3 | 8611-8615 | planar 그래픽 경로 wordincr vga_render_gfx.c · 부분(텍스트·8bpp 경로 미적용) | 스캔아웃 | |
| 주소 랩 16K | CR17 · b5 | 8627-8634 | vga_render_gfx.c · 구현 | 스캔아웃 | |
| 바이트 모드 | CR17 · b6 | 8636-8640 | vga_render_gfx.c, vga_regs.c · 구현 | 스캔아웃 | |
| 귀선/동기 활성 (하드웨어 리셋) | CR17 · b7 | 8642-8646 | vga_raster.c (화면 블랭크로) · 3DA b3 귀선 펄스 정지 vga_regs.c (두 S3) · 구현 · virgescn cr17 · vgastd cr17b7_stop (cr17b7_b0 은 관측만 — b0 «retrace period» ↔ «pulses» 낱말 차이) | 스캔아웃 · 타이밍 | |
| 라인 비교 (11비트) | CR18 + CR7 b4 + CR9 b6 + CR5E b6 | 8655-8667 | vga_line_compare vga_regs.c, vga_split_display_line 255-261 · 구현 | 스캔아웃 (화면 분할) | ADVFUNC_CNTL b0 로 분할을 끄는 규칙은 86Box(Trio) 계보 — ViRGE 스펙 침묵 |
| CPU 래치 읽기 | CR22 · b7-0 (R) | B-1:17488 · 8678-8690 | vga_regs.c (GR4 b1-0 평면의 래치) · 구현 · virgescn cr22_latch_a · cr22_latch_b | 되읽기 | |
| 속성 인덱스/AFF 읽기 | CR24/CR26 · b4-0, b5, b7 | B-1:17490-17493 · 8694-8716 | vga_regs.c (b7 AFF · b5 ENV · b4-0 인덱스; CR26 은 DX 에서 재정의 — CR24 로 답함) · 구현 · virgescn cr24_idx_affidx · cr24_idx_affdata · cr24_env0 · cr24_aff_follows · cr24_aff_polarity · cr26_dx(SILENT) · virgerb CR24 | 되읽기 | 표는 "5-0 index" 로 ENV(b5)를 인덱스에 묶음(17491) — 본문 8706-8711 이 b5=ENV 로 갈라 적음 |
| FIFO 페치 시작 | CR3B (+CR5D b6, CR34 b4) | B-3:17814 · 10652-10669 | 저장만 · 해당 없음 | 관측 불가 | 모순: 10659 "Bit 9 of this value is bit 6 of CR5D" vs CR5D "SFF 8"(11313) |
| 인터레이스 귀선 시작 | CR3C | B-3:17816 · 10680-10694 | 저장만 · 부분(저장만) · virgerb CR3C | 타이밍 | |
| 인터레이스 모드 | CR42 · b5 | B-3:17826-17829 · 10759-10763 | vga_interlace vga_regs.c, vbe_render.c · 구현 | 스캔아웃 (높이 2배) | |
| 옛 논리 화면 폭 b8 | CR43 · b2 | B-3:17830-17834 · 10788-10790 | cirrus_gd54xx.c, vga_regs.c · 구현 | 스캔아웃 | CR51 b5-4≠0 이면 비활성 규칙 구현(791) |
| 수평 카운터 2배 | CR43 · b7 | 10794-10796 · 5674-5687 | vga_regs.c (타이밍: 클럭 절반) · 부분(타이밍만 — 스캔아웃 폭/블랭크 계산 vga_regs.c 에 미적용) · virgectl cr43_hctr_x2 | 타이밍 · 스캔아웃 | 고해상도 고색 모드에서 VBIOS/드라이버가 쓸 수 있음 |
| 확장 수평 오버플로 | CR5D · b0 / b1 / b2 / b3 / b4 / b5 / b6 | B-3:17928-17937 · 11291-11315 | b0 vga_regs.c 구현 · b1 vbe_render.c · vga_regs.c · 레거시 폭 vga_render_gfx.c · 테두리 vga_regs.c 구현 · b2 vga_regs.cDA 창·테두리 구현 · b3 미적용(책 모순, vga_regs.c — 보류) · b4·b5 저장만(관측 불가) · b6 해당 없음 → 행 상태: 보류(b3 만 — 책 모순) · virgectl cr5d_ht8 · virgescn cr5d_b2_shb8 · cr5d_b2_3da · cr5d_b3_ehb6(SILENT) · cr5d_b1_width(SILENT) | 타이밍 · 스캔아웃 | |
| 확장 수직 오버플로 | CR5E · b0 / b1 / b2 / b4 / b6 | B-3:17950-17958 · 11326-11350 | vga_regs.c (VT), /321 (VDE), /674 (SVB), /612 (VRS), (LC) · 구현 | 타이밍 · 스캔아웃 | 쓰기 시 재계산 vga_regs.c |

### 4. 그래픽스 컨트롤러 (GR0-GR8)

| 기능 | 레지스터 | 스펙 근거 | 우리 구현 | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| GR 인덱스 | 3CE · b3-0 | B-1:17495-17497 · 8743-8750 | vga_regs.c (8비트 저장), · 구현 | 되읽기 | S3 GR09-0F 원시 저장(2408-2412) — 스펙 침묵 |
| Set/Reset · Enable S/R | GR0 · b3-0, GR1 · b3-0 | B-1:17500-17518 · 8778-8815 | vga_regs.c, vga_mem.c · 구현 | 부작용 (VRAM) · 되읽기 | |
| 색 비교 · Don't Care | GR2 · b3-0, GR7 · b3-0 | 8826-8844, 9044-9062 | vga_mem.c · 구현 | 부작용 (CPU 읽기) | |
| 회전 · 래스터 연산 | GR3 · b2-0, b4-3 | 8848-8886 | vga_mem.c · 구현 | 부작용 | |
| 읽기 평면 | GR4 · b1-0 | 8890-8910 | vga_mem.c · 구현 | 부작용 | |
| 쓰기 모드 0-3 · 읽기 모드 | GR5 · b1-0, b3 | 8932-8968 | vga_mem.c · 구현 | 부작용 | |
| 홀짝 주소 (CPU 읽기) | GR5 · b4 | 8978-8984 | vga_mem.c · 구현 | 부작용 | |
| 시프트 모드 (홀짝 / 256색) | GR5 · b5, b6 | 8986-8994 | shift_reg vga_regs.c, vga_render_gfx.c · 구현 | 스캔아웃 | CR3A b4 쓰기가 GR5 b6 을 강제로 세움(vga_regs.c) — 86Box "Horrible cheat" 계보, 스펙 침묵 |
| 텍스트/그래픽스 | GR6 · b0 | 9012-9015 | vga_alphanumeric vga_regs.c · 구현 | 스캔아웃 | |
| 홀짝 체인 (A0 치환) | GR6 · b1 | 9017-9022 | vga_regs.c 저장, 되읽기 — S3 레거시 경로(vga_mem.c)는 미사용, GR5 b4 SR4 b2 로만 결정 · 부분(저장만) | 부작용 | |
| 메모리 맵 | GR6 · b3-2 | 9032-9038 | vga_window_decodes vga_mem.c (CR31 b3 이면 64K@A0000 강제) · 구현 | 부작용 | |
| 비트 마스크 | GR8 | 9066-9083 | vga_mem.c · 구현 | 부작용 | |

### 5. 속성 컨트롤러 (AR) · RAMDAC (3C6-3C9)

| 기능 | 레지스터 | 스펙 근거 | 우리 구현 | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| AR 인덱스 · 비디오 표시 활성 (PAS) | 3C0 · b4-0, b5 | B-1:17548-17551 · 9118-9128 | vga_regs.c, 블랭크 vga_raster.c · 구현 | 스캔아웃 · 되읽기 | |
| AR 인덱스 읽기 | 3C0 R | 9100-9101 "Index register is read at 3C0H" | vga_regs.c — S3 는 AFF 와 무관하게 인덱스·PAS 반환, 읽기는 AFF 를 안 바꿈 · 구현 · virgescn ar_3c0_rd_affidx · ar_3c0_rd_affdata · ar_rd_no_toggle · virgemix ar_idx_rd_aff1 · ar_data_rd_aff1 | 되읽기 | |
| 팔레트 쓰기 보호 (PAS=1) | 3C0 b5=1 일 때 AR0-F | 9125-9126 "cannot be accessed by the CPU" | vga_regs.c — PAS=1 이고 CR67 b4=0 이면 AR0-F 쓰기 무시 · 구현 · virgectl ar_pas_ar01 | 부작용 · 되읽기 | 9128 "effective only in 8-bit PA mode (CR67_4 = 0)" |
| 팔레트 AR0-ARF | 3C1/3C0 · b5-0 | B-1:17554-17556 · 9158-9175 | vga_regs.c · 구현 | 스캔아웃 · 되읽기 | |
| 그래픽스 모드 | AR10 · b0 | 9198-9200 | vga_alphanumeric · 구현 | 스캔아웃 | |
| 흑백 속성 | AR10 · b1 | 9202-9204 | display_type 저장 vga_regs.c, 되읽기 · 밑줄 render.c (속성 01h/09h 칸, CR14 행 참조) · 구현 · vgastd ul_ar10b1_on · ul_attr09 · ul_ar10b1_off | 스캔아웃 (밑줄) | DB019-B 는 «monochrome display text attributes» 뿐 — 그 밖의 흑백 속성(반전·강조 등)의 뜻은 책이 안 적는다 |
| 라인 그래픽스 (9번째 도트) | AR10 · b2 | 9206-9212 | vga_device.c · 구현 | 스캔아웃 | |
| 깜빡임 | AR10 · b3 | 9214-9227 | vga_device.c, vga_render_gfx.c · 구현 | 스캔아웃 (시간축) | |
| 상단 팬 (분할 후 팬 0) | AR10 · b5 | 9231-9236 | vga_render_gfx.c, vga_raster.c · 구현 | 스캔아웃 | |
| 256색 모드 | AR10 · b6 | 9246-9250 | vga_render_gfx.c · 구현 | 스캔아웃 | |
| V5:4 ← AR14 | AR10 · b7, AR14 · b1-0, b3-2 | 9252-9255, 9373-9380 | render.c, vga_render_gfx.c · 구현 | 스캔아웃 | |
| 테두리 색 (8비트) | AR11 · b7-0 | B-1:17579 "7-0" · 9264-9271 | vga_regs.c (8비트 저장, CR33 b6 잠금), 되읽기, 테두리 vga_device.c · 구현 · virgerb AR11 · virgemix ar11 | 되읽기 · 스캔아웃 | CR33 b5(BDR SEL) 면 테두리 대신 검정(vga_device.c) |
| 색 평면 활성 | AR12 · b3-0 | 9288-9291 | vga_render_gfx.c · 구현 | 스캔아웃 | |
| 비디오 테스트 선택 | AR12 · b5-4 | 9301-9310 | vga_regs.c (`& 0x3F` 저장), 되읽기, 3DA b5-4 MUX 1614 · 구현 · virgerb AR12 · virgemix isr1_vdt_mux00-11 | 되읽기 · 되읽기(3DA b5-4) | |
| 수평 픽셀 팬 | AR13 · b3-0 | 9321-9347 | vga_regs.c, vga_render_gfx.c · 구현 | 스캔아웃 | 9322-9323 "not available with Enhanced mode memory mappings (CR31_3 = 1)" — 우리 향상 8bpp 경로는 팬을 적용(vga_render_gfx.c) → 스펙과 상충 가능 |
| DAC 마스크 | 3C6 | B-1:17593 · 9399-9414 · §8.2.1 3421-3427 | vga_regs.c, render.c, vbe_render.c · 구현 | 스캔아웃 · 되읽기 | |
| DAC 읽기 인덱스 · 3바이트 읽기 · 자동증가 | 3C7 W / 3C9 R | 9418-9454 | vga_regs.c · 구현 | 되읽기 | 쓰기 중 3C9 읽기 = 0x3F — 스펙은 정의 안 함(9452-9454) |
| DAC 상태 (00 쓰기 / 11 읽기) | 3C7 R · b1-0 | 9458-9476 | vga_regs.c (dac_state 0x00/0x03) · 구현 | 되읽기 | |
| DAC 쓰기 인덱스 · 3바이트 쓰기 | 3C8 / 3C9 W | 9480-9513 | vga_regs.c · 구현 | 되읽기 · 스캔아웃 | |
| DAC 6비트 LUT | 3C9 · b5-0 | 9433-9435, 9493-9494 · §8 3341-3343 "256 6-bit word" | vga_regs.c (dac_shift=2 → `& 0x3F`) · 구현 | 되읽기 · 스캔아웃 | DISPI 8비트 DAC(vbe.c)는 Bochs 경로, S3 에 대응 스펙 없음 |
| GIP 읽기 (3C8 R, CR55 b2) | 3C8 R | 9516-9519 · §12.3 | 없음 · 해당 없음 | 관측 불가 | VL-Bus 전용 |

### 6. 칩 ID · 잠금 · 호환성 (CR2D-CR3A · CR40 · SR08)

| 기능 | 레지스터 | 스펙 근거 | 우리 구현 | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| 장치 ID 상/하 | CR2D · CR2E (R) | B-3:17719-17722 · 10159-10183 · §13.3 5617-5625 | vga_regs.c → 0x8A 0x01 · 구현(DX 델타 2158-2159 가 56H/31H 를 대체) · virgerb CR2D · CR2E | 되읽기 | ★§13.3 의 탐지 루틴(`cmp al,31h`)은 우리 카드를 ViRGE 가 아니라고 판정한다 |
| 리비전 | CR2F (R) | 17723-17724 "initially 80H" · 10194-10205 | vga_regs.c → 0x00 · 구현(DX 델타 2160 «stepping 마다 다름») · virgerb CR2F | 되읽기 | |
| 칩 ID/Rev (CR38 잠금 뒤) | CR30 (R) | 17725-17727 · 10209-10220 | vga_regs.c → CR38 패턴이면 0xE1, 아니면 0xFF · 구현 | 되읽기 | 모순: 표 "3-0 Chip Identification - EH"(17726) vs 본문 기본값 E1H(10212, 하위 니블 1) |
| 잠금 1 (01xx10xx → CR2D-CR3F 열림) | CR38 | B-3:17788-17789 "CR30-CR3C" · 10566-10575 "CR2D through CR3F" | s3v_ext_crtc_write_ok vga_regs.c (CR2D-CR3F 쓰기 게이트), 적용 · CR30 읽기 · 구현(쓰기; 잠긴 읽기값은 스펙 침묵) · virgectl cr38_00_cr3b · cr38_00_cr3c · cr38_4c_cr3b · cr38_79_cr3b · cr38_locked_read(SILENT) | 되읽기 · 부작용 | 모순: 잠금 범위 표(CR30-CR3C) vs 본문(CR2D-CR3F) |
| 잠금 2 (101xxxxx → CR40-CRFF, A5 → CR36/37/68 쓰기) | CR39 | B-3:17790-17792 "CR40-CR4F, CR50-CR6D" · 10579-10589 "CR40 through CRFF" | s3v_ext_crtc_write_ok vga_regs.c (CR40-CRFF 는 101xxxxx, CR36 b7-2 · CR37 · CR68 은 A5), 적용 · 구현 · virgectl cr39_00_cr4e · cr39_80_cr4e · cr39_bf_cr4e · cr39_00_cr6b · cr39_a0_cr68 · cr68_a0 · cr68_a5 · cr39_locked_read(SILENT) | 부작용 · 되읽기 | 모순: 범위 표 vs 본문 |
| 확장 SR 잠금 (xxxx0110 → SR9-SR1C) | SR8 | B-2:17621-17622 · 9566-9575 · §12.2 5126-5127 | vga_regs.c (SR09-SR1C 쓰기는 SR08 하위 니블 = 0110 일 때만), SR0D 2402 · 구현(쓰기; 잠긴 읽기값은 스펙 침묵) · virgectl sr08_00_srb · sr08_07_srb · sr08_16_srb · sr08_locked_read(SILENT) | 부작용 · 되읽기 | |
| 향상 레지스터 접근 (S3D 레지스터 게이트) | CR40 · b0 | B-3:17818-17823 · 10708-10710 · B.4 18032-18033 "enabled only if bit 0 of CR40" | s3v_mmio_decodes vbe.c — CR40 b0=0 이면 S3d 레지스터 A000-BFFF 읽기·쓰기 무응답(읽기 · 쓰기) · 구현 · virgeres cr40_gate · virgerb CR40(F_NOWRITE) | 부작용 (MMIO 엔진 응답) | 기본값 30H(10701) vs 우리 ViRGE init 0 (CR40 30H 전원값은 Trio64 만 vga_regs.c) — POST 가 쓴다 |
| VL 대기 상태 · 예약=1 | CR40 · b4, b5 | 10714-10720 | 해당 없음 (b5 기본값 1 도 미반영) | 되읽기 | |
| BIOS 플래그 | CR41 · CR52 · CR6B · CR6C · CR6D · CR68 b6-4 | 10733-10743, 11009-11020, 11618-11664 | 원시 저장 (vga_regs.c ViRGE 는 원시) · 구현 | 되읽기 | 저장 자체가 스펙 의미 |
| 옛 CPU 베이스 (뱅크) b17-14 | CR35 · b3-0 | 10427-10436 | 쓰기 → s3_bank_recompute vga_regs.c, 되읽기는 쓴 값 그대로 · 구현 (§7 뱅킹 참조) · virgeres bank_cr35_if_cr6a0 | 부작용 · 되읽기 | |
| 수직/수평 타이밍 잠금 | CR35 · b4, b5 | B-3:17771-17775 · 10438-10465 · §14 5674-5718 | s3v_std_crtc_lockmask vga_regs.c (b4: CR6·CR7 b7,5,3,2,0·CR9 b5·CR10·CR11 b3-0·CR15·CR16 b5: CR0-5·CR17 b2), 적용 · 구현 · virgectl cr35v_cr06-cr16 · cr35h_cr00-cr05 · cr35h_cr17 | 부작용 (쓰기 무시) · 되읽기 | |
| VDE 쓰기 보호 해제 (CR7 b1/b6) | CR33 · b1 | 10339-10341 · 5709-5710 | vga_regs.c (CR11 b7 잠금 중 CR33 b1 이면 CR7 마스크 0xAD) · 구현 · virgectl cr33_vde_cr7 | 부작용 | |
| VCLK = 반전 DCLK | CR33 · b3 | 10345-10349 | 저장만 · 해당 없음 | 관측 불가 | |
| RAMDAC 쓰기 잠금 | CR33 · b4 | 10351-10353 · 5722 | vga_regs.c (3C6) · (3C7) · (3C8) · (3C9) — CR33 b4 이면 쓰기 무시 · 구현 · virgectl cr33_dac_data · cr33_dac_mask | 부작용 · 되읽기 | |
| BLANK 전 비활성 구간 (테두리 없음) | CR33 · b5 | 10355-10357 | vga_blank_active vga_regs.c (CR2/CR3·수직 쌍이 활성 영역을 블랭크하지 않음) · 테두리 = 검정 border_pixel vga_device.c (두 S3) · 구현 | 스캔아웃 (테두리) | ViRGE 축 판정 행 없음 — t64res cr33_b5 는 Trio64, virgeres sig_frame_black 은 이 비트를 «쓰기만» 한다 |
| 팔레트/테두리 잠금 | CR33 · b6 | 10359-10361 · 5721 | vga_regs.c (AR0-F), (AR11) — CR33 b6 이면 쓰기 무시 · 구현 · virgectl cr33_pal_ar01 · cr33_pal_ar11 | 부작용 · 되읽기 | |
| CR33 b2 되읽기 | CR33 · b2 (R 예약) | 10343 | vga_regs.c (OR 0x04) · 구현 | 되읽기 | 예약 비트 읽기값 = 스펙 침묵(정의 안 됨), 86Box 계보 |
| 인터럽트 발생 허용 | CR32 · b4 | 10299-10301 · §12.7 5442-5444 | vbe.c (`crtc[0x32] & 0x10` 가 INTA# 를 게이트), 쓰기 훅 · 구현 · virgeirq 5a_vga_cr32_mask · 5a_vga_cr32_st · 5e_enh_cr32_mask | 부작용 (IRQ) | VGA: CR11 b4/b5 · 향상: MM8504 와 결합 |
| VGA 256K 랩 | CR32 · b6 | 10312-10321 | cirrus_display_mask cirrus_gd54xx.c (스캔아웃 측) · 부분(CPU 접근 랩 쪽 없음 — 스캔아웃만; 책은 시작 주소 얘기만 하고 CPU 랩은 침묵 — virgeres 건너뜀) | 스캔아웃 · 부작용 | |
| PCI DAC 스누프 방식 / 마스터 어보트 / 재시도 | CR34 · b0, b1, b2 | 10383-10398 | 저장만 · 해당 없음 | 관측 불가 | |
| FIFO 페치 레지스터 사용 | CR34 · b4 | 10402-10404 | 저장만 · 해당 없음 | 관측 불가 | |
| 시스템 버스 (R) | CR36 · b1-0 | 10492-10496 · 10483 "read only" | init 10b=PCI (vga_regs.c), 쓰기는 b1-0 보존 vga_regs.c · 구현 · virgerb CR36 | 되읽기 | |
| 메모리 페이지 모드 · VL BIOS | CR36 · b3-2, b4 | 10498-10506 | 저장 (init 00=1-cycle EDO, b4=1) · 해당 없음 | 관측 불가 | 쓰기는 CR39=A5 게이트 (vga_regs.c) |
| 메모리 크기 | CR36 · b7-5 | 10508-10512 (000=4MB, 100=2MB) | init 000 (4MB), VRAM 4MB vga_device.c · 구현 | 되읽기 | 쓰기는 CR39=A5 게이트 (vga_regs.c) |
| CR37 스트랩 (EV · VBS · CS · RS · BIOS) | CR37 · b0, b2, b3, b4, b7-5 | B-3:17781-17787 · 10523-10555 | init 0xE5 (vga_regs.c — DX CR37_2 = 1 전원값), 쓰기는 CR39=A5 게이트 s3v_ext_crtc_write_ok vga_regs.c · b0 = DX I/O 게이트(vga_pci_io_on vga_device.c) · b2 = 서브시스템 ID 출처(s3v_subsys_sync vga_device.c, 부 DX D8/D9) · 부분(b3 CS=0 은 스펙상 "외부 DCLK/MCLK 테스트 모드"(10548)) · virgerb CR37 · virgeres d8_cr37_io_gate · d9_pci2c_rom · d9_cr8x_copy | 되읽기 | §8.4 3469 "If bit 7 of CR37 is set …" vs CR37 b7-5 "Reserved for BIOS use"(17787)/"Reserved"(10555) — 내부 모순 |
| 대체 리프레시 수 | CR3A · b1-0, b2 | 10603-10614 | 저장만 · 해당 없음 | 관측 불가 | 모순: §14 "CR3A_2-0"(5709) vs CR11 "bits 1-0 of CR3A"(8433) |
| VGA 텍스트+향상 동시 (Top of memory) | CR3A · b3 | 10624-10628 | **보류 (책이 모호 — 실제 앱에서 이 부분이 문제로 드러나면 수정 후보)** — 책이 주소 b13 → 32/64K «영역» 안의 위치·평면 배치를 안 정한다 (t64res cr3a_b3_* 도 SILENT) | 부작용 · 스캔아웃 | |
| 8/16/24·32bpp 향상 모드 (속성 시프터) | CR3A · b4 | 10630-10633 | s3_decode_mode vbe_render.c · 구현 | 스캔아웃 | |
| 고속 텍스트 글꼴 쓰기 · PCI 버스트 금지 | CR3A · b5, b7 | 10635-10648 | 저장만 · 해당 없음 | 관측 불가 | |
| 고속 텍스트 페치 · 16비트 VGA 버스 | CR31 · b6, b2 | 10252-10257, 10276-10281 | 저장만 · 해당 없음 | 관측 불가 | |

### 7. 뱅킹 · 선형 프레임버퍼/어퍼처 · MMIO 창 (CR31 · CR35 · CR51 · CR53 · CR54 · CR58-5A · CR61 · CR6A · SR9)

| 기능 | 레지스터 | 스펙 근거 | 우리 구현 | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| 베이스 오프셋(뱅크) 허용 | CR31 · b0 | B-3:17728-17735 · 10234-10240 · 11609 | s3_effective_bank vbe.c — CR31 b0=0 이면 두 S3 모두 모드 예외 없이 뱅크 오프셋 0 · 64K 선형 창의 CR6A 페이지도 CR31 b0 로 게이트(vbe.c, §law64) · 구현 · virgeres bank_cr31b0_off | 부작용 (A0000 창 내용) | 86Box 는 향상 모드에서 뱅크를 유지하고 ViRGE 파일은 이 비트를 안 본다 — 우리는 책대로 |
| 향상 모드 메모리 매핑 | CR31 · b3 | 10259-10265 | s3_enhanced_memory_mapping vga_mem.c · vga_window_decodes (64K@A0000 고정), vga_regs.c, cirrus_display_mask cirrus_gd54xx.c · 부분(CR14 b6/CR17 b3 무시 → doubleword 강제는 레거시 line_offset 에 미반영) | 부작용 · 스캔아웃 | |
| 옛 표시 시작 b17-16 / b19-18 | CR31 · b5-4, CR51 · b1-0 | 10267-10274, 10983-10986 | s3_bank_recompute vga_regs.c (CR69 b3-0=0 일 때만 CR31 b5-4 OR (CR51 b1-0 << 2)), 쓰기 ·, 되읽기는 쓴 값 그대로 · 구현 · virgeres cr31_b54_rw · cr51_b10_rw · cr69_vs_cr31 | 스캔아웃 · 되읽기 | «CR69≠0 이면 무시» 는 기능 쪽 — 레지스터는 R/W 로 남는다(17733) |
| 옛 CPU 베이스 b19-18 | CR51 · b3-2 | 10988-10992 | s3_bank_recompute vga_regs.c (CR6A=0 일 때 bank 비트 5:4), 쓰기, 되읽기는 쓴 값 그대로 · 구현 · virgeres bank_cr35_if_cr6a0 | 부작용 · 되읽기 | |
| 새 CPU 베이스 b19-14 (64K 페이지) | CR6A · b5-0 | B-3:18003-18005 · 11596-11612 | s3_bank_recompute vga_regs.c — CR6A b5-0≠0 이면 그것, 아니면 CR35 b3-0 OR (CR51 b3-2 << 4) (b7-6 은 뱅크에 안 들어감), 쓰기, 되읽기는 쓴 값 그대로, s3_update_bank vbe.c; 64K 선형 창 페이지는 `& 0x3F` (vbe.c) · 구현 · virgeres bank_cr6a_over_cr35 · bank_cr35_if_cr6a0 | 부작용 (A0000 창) · 되읽기 | |
| 선형 창 크기 | CR58 · b1-0 | B-3:17916-17920 · 11187-11191 | s3_linear_size vbe.c — 64K 이면 창 = 한 64K 페이지(vbe.c), 1/2/4MB 이면 BAR0 에 VRAM 전체(4MB) 매핑; 1/2 MB 창 자르기(vbe.c)는 Trio64 만 · 부분(ViRGE 1MB/2MB 창에서도 base+size 이상을 VRAM 으로 디코드 — 책이 BAR0 64 MB 디코드 16931-16938 · 표 15-1 16 MB 와 충돌해 virgeres 건너뜀) · virgemix law64_page3_rd · law64_page0_rd · law64_page5_wr · law64_wr_not_page0 (law64_beyond SILENT) | 부작용 (창 밖 주소 별칭) | |
| 선형 주소 허용 | CR58 · b4 | 11202-11210 "ORed with MM850C_4" | s3_linear_on vbe.c (CR58 b4 OR MM850C b4) → LFB 매핑 게이트 vbe.c, A0000 창 끔 s3_banked_window_dark vbe.c · 구현 · virgectl lfb_on_rd · lfb_on_wr · lfb_off_rd · lfb_off_wr · lfb_on_a000_wr · virgemix law64_a000_dark | 부작용 (A0000 접근 거절 · LFB 접근) | 11206-11208 64K/A000 예외 — 세 조건 모두(vbe.c) |
| 주소 래치 지연 · RAS 프리차지 | CR58 · b3, b7 | 11195-11218 | 저장만 · 해당 없음 | 관측 불가 | |
| 선형 창 위치 (= BAR0 b31-16) | CR59-5A | B-3:17924-17925 · 11229-11264 · 16936-16940 | BAR0→CR59 vga_pci_write_cb vga_device.c (디코드 무관), BAR0→CR59/5A vbe.c (디코드 유효 시), CR59/5A→BAR0 vga_s3_cr59_5a_to_bar0 vga_device.c + vga_regs.c; LFB 는 BAR0 기준, 새 MMIO 는 CR59/5A 기준(vbe.c) · 구현 (BAR0 가 디코드하는 b31-26 만 공용 — 디코드 유효 동안 CR5A 는 BAR0 값 0 으로 덮임, 판정 스위트 행은 없음: virgerb CR59/5A F_NOWRITE) | 되읽기 (PCI 10h ↔ CR59/5A) · 부작용 | 기본값 7000H(PCI, 11232) — init CR59=0x70 (vga_regs.c) 구현 |
| 64K 창 + CR6A 페이지 (옛 선형) | CR58 b1-0=00 + CR31 b0 + CR6A | 11262-11264 · §15.2.1 5871-5875 | base A000: s3_banked_window_dark vbe.c (창 유지) + 뱅크; 높은 base: vbe.c (BAR0 에 한 64K 페이지, CR31 b0 이면 CR6A b5-0) · 부분(64K 창이 BAR0 기준에만 놓임 — CR59 b1-0·CR5A(주소 b25-16) 로 정하는 64K 위치는 반영 안 됨) · virgemix law64_page3_rd · law64_page0_rd · law64_page5_wr · law64_wr_not_page0 · law64_a000_dark | 부작용 | |
| MMIO 선택 (옛 / 새 / 둘 다) | CR53 · b4-3 | B-3:17881-17887 · 11042-11048 · §15.1 5766-5806 | s3_update_mapping vbe.c (b4=옛 A0000, b3=새 base+16MB) · 구현 · virgectl cr53_00_* · cr53_01_* · cr53_10_* · cr53_11_* · cr53_new | 부작용 (MMIO 응답) | init 01b(새) vga_regs.c = PCI 기본(11044) |
| 옛 MMIO 창 위치 B8000 | CR53 · b5 | 11050-11056 · 5769-5771 | B8000 창 s3v_mmio_at_b8000 vbe.c (B000:A4D4 = MMA4D4, CR53 b5 + b4-3 = 10 또는 11) · b5 면 A0000-B7FFF 는 VGA 메모리로 남음 s3_banked_window_dark vbe.c · 구현 · virgectl cr53_b5_b8000_reg · virgeres cr53b5_10_reg · cr53b5_10_a000 · cr53b5_11_reg · cr53b5_11_a000 | 부작용 | |
| 옛 MMIO 오프셋 배치 (A0000-A7FFF 이미지, A8000+ 레지스터) | CR53 b4-3=10 | 5772-5780 · 표 15-1 5812-5833 | vbe.c (A0000 64K 를 오프셋 0 으로 등록 → A8504 = 8504) · 구현 · virgectl cr53_10_a000_reg | 부작용 | |
| 빅엔디안 바이트 스왑 (선형) · 니블 스왑 | CR53 · b2-1, b6 | 11036-11040, 11066-11068 | s3be_lin_read/write vbe.c (빅엔디안 선형 공간에서 CR53 b2-1 레인 XOR · b6 니블) · 구현 · virgemix be_lin_wr_none · be_lin_wr_word · be_lin_wr_dword · be_lin_wr_nibble · be_lin_rd_dword (le_lin_cr53_swap SILENT — 작은엔디안 공간에 걸리는지 11036 ↔ 5892 모순) | 부작용 (LFB 바이트 순서) | |
| 빅엔디안 스왑 (비선형) | CR54 · b1-0 | B-3:17888-17889 · 11083-11093 | s3be_reg_xor vbe.c → s3be_xor (11 = 바이트 인에이블별) · s3be_reg_read/write 645-668 · 구현 · virgemix cr54_be_none · cr54_be_word · cr54_be_dword | 부작용 | |
| 빅엔디안 스왑 (이미지 쓰기) | CR61 · b6-5 | B-3:17959-17962 · 11365-11369 | s3be_reg_xor vbe.c (빅엔디안 레지스터 공간의 이미지 포트 off < 8000) · 구현 · virgemix cr61_be_none · cr61_be_word · cr61_be_dword | 부작용 | |
| 빅엔디안 주소 공간 (2xx/3xx 오프셋) | 새 MMIO 창 상위 32MB | 5837-5839 | §big-endian vbe.c · 배치 726-732 (base+0x2000000 선형 = 새 MMIO + 선형 창 켜짐, base+0x3000000 레지스터 = 새 MMIO) · 선형 공간도 PCI04 b1 게이트 s3be_lin_read/write vbe.c · 구현 · virgemix be_lin_* · be_lin_pci04_off · cr54_be_* · cr61_be_* | 부작용 | |
| MMIO 전용 (PIO 금지) | SR9 · b7 | B-2:17623-17625 · 9599-9604 · 5782-5784 | vga_regs.c 저장만(`& 0x80`) — PIO 차단(쓰기 s3_accel.c · 읽기)은 Trio64 엔진 포트에만 · 부분(저장만: ViRGE 확장 SR/CR 의 PIO 를 막지 않음 — ViRGE 에 «확장 레지스터용 PIO» 가 무엇인지 책 침묵 9595-9600, virgeres 건너뜀) | 부작용 (확장 레지스터 PIO 무시) | |

### 8. 하드웨어 커서 (CR45-CR4F · CR55 b4 · §15.5)

| 기능 | 레지스터 | 스펙 근거 | 우리 구현 | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| HW 커서 활성 (향상 모드에서만) | CR45 · b0 | B-3:17835-17839 · 10810-10812 · §15.5 7322-7328 | vga_regs.c, 그리기 s3_draw_hwcursor vbe_render.c · 구현 · virgescn hwc_ms · hwc_off · hwc_vga_mode | 스캔아웃 | 7323 "bit 0 of MM8508 = 1" — MM850C 의 오타로 보임(스펙 내부) |
| 오른쪽 저장 공간 (1280 모드) | CR45 · b4 | 10816-10822 | CR45 b4 이면 커서 패턴을 시작 주소의 2 KB 줄마다 끝 512 B(8 bpp) 1 KB 줄마다 끝 256 B(4 bpp)에서 읽는다 hwc_byte vbe_render.c — 두 S3 공통(; DB019-B CR45 글 = DB014-B 10307-10313) · 구현 · virgeres hwc_1280 (virgescn hwc_1280 은 기록만 SILENT) | 스캔아웃 | 쓰기 경로는 b0 만 해석(vga_regs.c) — b4 는 그리기에서 원시값으로 읽는다 |
| 색 스택 포인터 리셋 (CR45 읽기) | CR45 R 부작용 | 10881-10884 · 7316-7317 | vga_regs.c · 구현 · virgescn hwc_stack_reset | 되읽기→부작용 | |
| 커서 X / Y (11비트) | CR46-47 · b10-0, CR48-49 · b10-0 | B-3:17840-17846 · 10835-10866 · 7332-7362 | vga_regs.c (`& 0x7FF`, CR48 쓰기에서 X·Y 등록), 그리기는 래치 값 hwcl_* (vbe_render.c) · 구현 · virgescn hwc_reg_cr48 · hwc_reg_hold · hwc_pos_odd · hwc_part_right · hwc_part_bottom · hwc_offscreen_y | 스캔아웃 | 7335-7336 "right edge or top edge" — "bottom" 의 오타 |
| 전경/배경 색 스택 (3×8비트, 공용 포인터) | CR4A · CR4B | B-3:17859-17862 · 10870-10909 · 7314-7318 | vga_regs.c (포인터 & 3) · 구현 | 스캔아웃 | 4번째 쓰기 동작은 스펙 침묵 |
| 깊이별 커서 색 해석 | CR4A/4B 값 → 8/15/16/24/32bpp | 10881-10884 "24 bits of true color" | vbe_render.c (8bpp=팔레트, 15/16=하위 워드, 24/32=24비트) · 구현 · virgescn hwc16_ms | 스캔아웃 | 깊이별 해석은 스펙 침묵, 86Box 계보 |
| 저장 시작 주소 (1KB 단위) | CR4C-4D | B-3:17863-17865 "12-0" · 10913-10926 "Bits 11-0" · 7369-7383 | vga_regs.c (`& 0xFFF` ×1024) · 구현 | 스캔아웃 | 모순: 표 12-0 vs 본문 11-0 vs §15.5 "CR4C_5-8"(7375)/"CR4C_11-8"(7381) |
| 패턴 표시 시작 X/Y 오프셋 | CR4E · b5-0, CR4F · b5-0 | 17866-17873 · 10930-10969 · 7339-7344 | vga_regs.c (Y 는 주소에 접어 넣음), vbe_render.c · 구현 · virgescn hwc_offset_5_3 | 스캔아웃 | |
| MS-Windows 진리표 (AND/XOR) | 커서 패턴 | 7303-7312 | vbe_render.c · 구현 | 스캔아웃 | 워드 안 비트 순서(바이트 a 가 상위)는 스펙 침묵 — 7369-7370 은 "word interleaved" 만 말함 |
| X11 커서 모드 | CR55 · b4 | B-3:17904-17910 · 11130-11136 · 7301-7312 | vbe_render.c (X11 진리표) · 구현 · virgescn hwc_x11 · hwc16_x11 | 스캔아웃 | |
| 커서 = 패딩 투명 | 7387-7389 | 패턴 해석 결과 | (진리표 구현으로 따라옴) · 구현 | 스캔아웃 | |

### 9. 색 모드 · RAMDAC 경로 · 스트림 모드 선택 (CR67 · CR65 · SR18 · CR6E · CR55)

| 기능 | 레지스터 | 스펙 근거 | 우리 구현 | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| RAMDAC 색 모드 0 (8bpp LUT) | CR67 · b7-4 = 0000 | B-3:17976-17981 · 11502-11509 · 표 8-1 3402-3410 | vbe_render.c default=8 · 구현 | 스캔아웃 | |
| 모드 8 (8bpp, 2 픽셀/VCLK, 클럭 2배) | CR67 · b7-4 = 0001 | 11504 · §8.2.2 3430-3445 | 렌더는 8bpp 그대로(vbe_render.c); 타이밍은 SR15 b4 의 DCLK÷2 를 SR18 b7 과 함께 면제(s3v_dclk_div vga_regs.c) · 부분(2 픽셀/VCLK 의 화면 형상 — 수평 폭 해석 — 미적용) | 스캔아웃 · 타이밍 | SR15 b4/b6 · SR18 b7 과 한 묶음 |
| 모드 9/10 (15/16bpp) | CR67 · b7-4 = 0011 / 0101 | 11505-11506 · 3408-3409 | vbe_render.c (2,3→15 · 4,5→16), 폭 절반 vbe_render.c, 클럭 ×2 s3_hicolor_clock_mul vga_regs.c · 구현 | 스캔아웃 · 타이밍 | 폭 절반·클럭 ×2 는 "1 pixel/VCLK"(3408-3409) 만 적은 스펙에서 침묵 — 86Box 계보. 0010/0100 은 스펙 "reserved"(11509) |
| 모드 13 (24비트 트루컬러) | CR67 · b7-4 = 1101 | 11507 · 3410 · §8.2.4 3473-3481 "Streams Processor must be enabled … 24 bits/pixel packed" | vbe_render.c (13→32bpp XRGB) · 구현 | 스캔아웃 | 0111→24bpp(vbe_render.c) 는 스펙 "reserved" — 86Box 계보 |
| 스트림 프로세서 모드 | CR67 · b3-2 | 11493-11500 | 11 = 스트림 s3_streams_mode vga_device.c → vbe_render.c (ViRGE 만); 01("VGA 배경 위 보조 스트림")은 배경(VGA 그림)만 — 2차 합성 없음 · 부분 · virgescn cr67_01_bg (cr67_01_sec SILENT) | 스캔아웃 | 스트림 레지스터 자체는 파트 B(B.5) |
| VCLK 위상 | CR67 · b0 | 11479-11481 | 저장만 · 해당 없음 | 관측 불가 | |
| RAMDAC MMIO 접근 | CR65 · b2 | 11394-11398 (1=허용, 기본 04H) | s3v_mmio_decodes vbe.c — MMIO 의 RAMDAC 별칭 83C6-83C9 는 CR65 b2 = 0 일 때만 응답(읽기 · 쓰기) · 구현(극성은 보류/모호 — §8.3 쪽을 골랐다) · virgeres cr65_b2_gate(극성은 판정하지 않고 «게이트가 있다» 만) | 부작용 | 모순: 표 B-3 "2-0 Reserved"(17964) vs 본문 b2=DAC MMIO · §8.3 "CR65_2 must be cleared to 0 to enable"(3486) vs 11396 "1 = enabled" — «BIOS 가 리셋 뒤 0 을 쓴다» 와 맞는 §8.3 쪽.  기본값 04H(11385) 미반영(init 0 — POST 가 0 을 쓴다) |
| BLANK 지연 | CR65 · b4-3 | 11400-11408 | 저장만 · 해당 없음 | 관측 불가 | 모순: 2비트 필드에 3비트 부호(000-111) 열거, 그림은 "DELAY BLANK 2 1 0"(11388) |
| RAMDAC 시그니처 (테스트) | SR18 · b0-4, CR6E | B-2:17691-17699 · 10051-10075 · §8.7 3489-3575 · 11669-11682 | §ramdac-sig — 화소마다 XNOR 시프트 s3v_sig_step vbe.c, SR18 b0 창 안에 통째로 스캔된 프레임의 활성 화소를 접음 s3v_sig_raster_frame vbe.c (래스터 frame_close vga_raster.c); SR18 b0 상승/하강 창 · b1 리셋 · b2/b3/b4 R/G/B 선택 vga_regs.c, CR6E = NOT Q 읽기 · 구현 · virgeres sig_reset_ff · sig_frame_black | 되읽기 (CR6E) | 스펙이 계산식을 줌(3572-3575, 3526-3532).  보류/모호: 6 비트 DAC 항목이 IN 8 비트로 어떻게 넓어지는지 책 침묵(검은 시험 화면만 정확) · CR6E «R/W» 인데 읽기 = 결과 — virgerb CR6E SILENT |
| RAMDAC 파워다운 · 1사이클 LUT 쓰기 | SR18 · b5, b6 | 10085-10093 | 저장만 · 해당 없음 | 관측 불가 | |
| 클럭 2배 모드 허용 | SR18 · b7 | 10095-10100 | vga_regs.c 저장 + s3v_dclk_div vga_regs.c (모드 8 에서 SR15 b4 반클럭 면제 조건) · 부분(클럭 2배 모드의 2 픽셀/VCLK 형상 미적용 — 모드 8 행) | 스캔아웃 | 10099 "CR67 or SRC" — SRB 의 오타 |
| X11 커서 · VCLK 트라이스테이트 · GIP | CR55 · b4 / b7 / b2 | 11109-11142 | §8 참조 해당 없음 해당 없음 | — | 이름 모순: 표 "Extended DAC Control"(17904) vs 본문 "Extended RAMDAC Control"(11099) |

### 10. 클럭 PLL (SR10-SR17 · §9)

| 기능 | 레지스터 | 스펙 근거 | 우리 구현 | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| DCLK PLL 값 (N · R · M) | SR12 · b4-0 N, b6-5 R; SR13 · b6-0 M | B-2:17649-17656 · 9796-9844 · §9.1 3599-3626 (f = (M+2)/((N+2)·2^R) · fREF) | vga_dot_clock vga_regs.c (fREF=14.318184, R = SR12[7:5] 3비트, 적재된 s3v_dclk12/13 사용) · 구현 · virgemix khz_at_14318(보고) | 타이밍 (3DA 주기) | R 3비트는 의도적 편차(/DX); 스펙 b7 예약. fREF 값은 스펙 침묵. 모순: §9 "bits 15-11 of SR10/SR12"(3605-3606) vs 본문 b4-0 · SR10 "R (1,2,4,8)"(9761) vs §9 "R = 0..3 code"(3611-3632) |
| DCLK 적재 시점 (SR15 b1 + 3C2=11, 또는 SR15 b5 토글) | SR15 · b1, b5 | 9941-9985 · 3656-3699 | §virge-dclk vga_regs.c (적재 레지스터 s3v_dclk12/13), SR 쓰기 (SR15 b5 즉시 · SR15 b1+3C2=11 추종), 3C2 쓰기 (00/01 프리셋 · 11 적재) · 구현 · virgectl sr15_noload · sr15_b1_load · sr15_b5_load · misc_00_preset · misc_01_preset · misc_clk_00_01 | 타이밍 | |
| 전원 투입 기본값 (DCLK 25.175 / MCLK 45 MHz) | SR10-SR13 | 9748-9750, 9801-9806 | SR12/13 = 61/28 (25.175 MHz 쌍, 적재됨) vga_regs.c; SR10/11 init 0 · 부분(SR10/11 MCLK 45 MHz 전원값 미적용) · virgemix sr10_11_mclk SILENT(POST 가 다시 씀) | 되읽기 | |
| MCLK PLL 값 | SR10 · SR11 | B-2:17642-17648 · 9743-9785 | 저장 vga_regs.c · 유일한 관측 효과인 클럭 시험 계수기의 MCLK 원천 s3_pll_hz · s3_clk_test_hz vga_regs.c (SR14 b3=1) · 구현 · virgeres clk_mclk(SILENT — Δt 를 정확히 못 재고 책은 «2 or 3 counts» 오차만) | 되읽기 (SR16/17 테스트 카운터만 노출) | 메모리 타이밍 효과는 관측 불가 |
| MCLK 적재 (SR15 b0 / b5) | SR15 · b0 | 9932-9939 | 없음 · 해당 없음 | 관측 불가 | |
| DCLK ÷2 | SR15 · b4 | 9971-9976 · 3732-3752 | s3v_dclk_div vga_regs.c (모드 8 + SR18 b7 예외), SR15 쓰기 재계산 · 구현 · virgectl sr15_dclk2 | 타이밍 · 스캔아웃 | 모드 8 / 4bpp 반클럭과 묶음 |
| DCLK 반전 · 2 MCLK 쓰기 · MCLK 출력 · VCLK 방향 | SR15 · b6, b7, b2, b3 | 9951-10000 | 저장만 · 해당 없음 | 관측 불가 | |
| 클럭 합성기 테스트 카운터 | SR14 · b2-4, SR16 · SR17 | B-2:17669-17690 · 9877-9889 · 10004-10037 · §9.4 3707-3725 | §clk-test vga_regs.c — SR14 b4 지움 · b2=1 동안 b3 로 고른 클럭(DCLK SR12/13 · MCLK SR10/11)을 호스트 시각 × PLL 주파수로 셈 (SR14 쓰기), SR16:SR17 읽기 = 16 비트 계수 · 구현 · virgeres clk_clr · clk_hold · clk_count · clk_frozen (clk_mclk SILENT) | 되읽기 (SR16/17 = Δt 동안 클럭 수) | 모순: SR17 표 R/W(17689) vs 본문 "Read Only"(10028) · SR14 표 "pin 146"(17675-17677) vs 본문 "pin 151"(9891-9908) |
| PLL 파워다운 · 외부 클럭 · 핀 기능 | SR14 · b0, b1, b5-7 | 9865-9918 | 저장만 · 해당 없음 | 관측 불가 | |
| 2 MCLK 쓰기 · RAS1 · PD 트라이스테이트 | SRA · b7, b6, b5 | B-2:17626-17630 · 9618-9638 | vga_regs.c (ViRGE `& 0xE0` — b7-5 저장) · 구현(되읽기 — 동작 자체는 관측 불가) · virgemix sra_b5 · sra_b6 | 되읽기 | 동작 자체는 관측 불가 |
| 피처 커넥터 (SRB · SRD b0-1 · SR1C · CR5C) | SRB · SRD · SR1C · CR5C | 9649-9732 · 10104-10133 · 11275-11287 · §12.4-12.5 | 원시 저장 (SRD 는 SR8 게이트 vga_regs.c; CR5C 원시 되읽기 vga_regs.c) · 해당 없음 (되읽기만 의미) | 되읽기 | SR1C 표 "1-0 … / 1 Reserved"(17701-17702) — 비트 1 중복 |
| DPMS HSYNC/VSYNC 제어 | SRD · b5-4, b7-6 | 9722-9732 · §12.2 5119-5129 | 저장만 (SR8=06 게이트 vga_regs.c; 화면 끔 미모델, 주석) · 부분(저장만) | 스캔아웃 (DPMS 대기 = 무신호) | |

### 11. 엔진 상태/제어 MMIO (B.7 · §22: MM8504 · MM850C · CR66)

| 기능 | 레지스터 | 스펙 근거 | 우리 구현 | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| 인터럽트 상태 8종 | MM8504 R · b0-7 | B-9:18685-18693 · 15549-15587 | 읽기 vbe.c; VSY 는 프레임마다 s3v_vsync_tick vbe.cD DON·FIFO EMP·3DF EMP 는 명령 끝 s3v_engine_done · 구현(FIFO OVF 는 동기 엔진이라 서지 않고(virgeres fifo_ovf SILENT), HD DON 은 비디오 DMA 가 없어 서지 않는다; 명령 DMA(부 C) 끝의 CD DON 은 세우지 않음 — CDD ENB 없이 래치가 서는지 책이 안 말해 보류/모호, virgeres cdma_cddon SILENT) · virgeirq 2a_vsy_st · 3a_3dd_st · 3d_3df_st_clr · 4d_no_ovf_dma | 되읽기 | VSYNC 상태(b0) 는 드라이버 vsync 대기에 쓰일 수 있음 |
| S3d FIFO 빈 슬롯 | MM8504 R · b12-8 | 15589-15594 (16 = 비었음) | vbe.c (0xF000 → 상수 0x10) · 구현 · virgeirq 4a_s3d_fifo16 | 되읽기 | 엔진 동기 실행 전제 |
| S3d 엔진 유휴 | MM8504 R · b13 | 15596-15598 | vbe.c (상수 1) · 구현 · virgeirq 4b_s3d_idle_b13 | 되읽기 | b15-14 예약이 1 로 읽힘 — 스펙 침묵(정의 안 됨) |
| 인터럽트 상태 클리어 | MM8504 W · b0-6 | B-9:18697-18704 · 15620-15654 | vbe.c (W1C) · 구현 · virgeirq 2b_vsy_clr · 3b_3dd_clr | 되읽기 | |
| 인터럽트 허용 6종 | MM8504 W · b7-13 | 15656-15683 | vbe.c 저장, 원천별 배선 s3v_enabled_status (HDD b7 · CDD b12 · 3DF b13 — status+8 아님) → INTA# · 구현 · virgeirq 2c_vsy_irq · 3c_3dd_irq · 2s_vsy_noenb_st · 5d_enh_none_mask · 5e_enh_cr32_mask | 부작용 (IRQ) | |
| S3d 소프트 리셋 | MM8504 W · b15-14 | 15693-15699 | 워드 이상 쓰기의 b15-14 = 10b → s3v_engine_reset vbe.c — 진행 중 명령을 버린다(남은 CPU 소스 이미지 데이터는 그리지 않음, FDO 대기 해제); 01b 까지 엔진을 묶지 않고, 인터럽트 상태는 두지 않는다 · 구현 · virgeres rst_8504_abort · rst_engine_runs (virgemix reset_mm8504 SILENT) | 부작용 | 책은 «reset» 만 말한다(11440 · 15693-15699) — «진행 중 명령 중단» 은 우리 해석(Trio64 GE-RST 와 같다), 그 밖에 무엇을 지우는지·01b 까지 묶이는지는 스펙 침묵.  CR66 b1 와 동치(11442) |
| 향상 기능 허용 | MM850C · b0 (R/W) | B-9:18714-18715 · 15717-15721 | 저장 s3v_advfunc vbe.c (`& 0x13`), 되읽기 · 부분(엔진 게이트 빠짐 — CR66 b0 = MM850C b0 = 0 이어도 엔진이 돈다) · virgemix enh_mm850c_only (enh_both_off SILENT) | 되읽기 · 부작용 | CR66 b0 와 OR |
| 읽기 DMA 리셋 | MM850C · b1 | 15723-15728 | vbe.c 저장·되읽기(`& 0x13` 에 b1) · 부분(저장만 — 리셋할 읽기 DMA(비디오 DMA)가 없다; 명령 DMA 는 있다) | 부작용 | |
| 선형 주소 허용 (CR58 b4 와 OR) | MM850C · b4 | 15732-15736 · 11210 | s3v_advfunc vbe.c → s3_linear_on (CR58 b4 와 OR) → vbe_lfb_reeval · 구현 · virgectl mm850c_la_cr58 · mm850c_la_rd | 되읽기 · 부작용 | |
| 명령 FIFO 상태 | MM850C R · b9-6 | 15748-15757 (8 = 8 slots free) | vbe.c (상수 8<<6) · 구현 · virgeirq 4c_cmd_fifo8 | 되읽기 | |
| 향상 기능 허용 (CR) | CR66 · b0 | B-3:17967-17975 · 11424-11428 | 원시 저장 vga_regs.c — 소비자 없음 · 부분(저장만: 엔진 게이트 빠짐) · virgemix enh_mm850c_only (enh_both_off SILENT) | 부작용 | |
| S3d 엔진 리셋 (CR) | CR66 · b1 | 11438-11442 | 원시 저장 vga_regs.c, b1 0 → 1 에서 s3v_engine_reset (ViRGE 만) · 구현 · virgeres rst_cr66_abort (virgemix reset_cr66 SILENT · reset_cr66_eq_mm8504) | 부작용 | 리셋 범위는 MM8504 행과 같은 해석(스펙 침묵) |
| PCI 끊기 · PA 트라이스테이트 | CR66 · b3, b6, b7 | 11446-11465 | 저장만 · 해당 없음 | 관측 불가 | |
| 메모리 타이밍 스트랩 | CR68 · b3-0 · CR6F · b4-3 · CR56 · CR36 b3-2 | 11513-11566 · 11686-11735 · 11146-11166 | 원시 저장 · 해당 없음 | 관측 불가 | CR68/6F 의 CR39=A5 쓰기 게이트 없음 |
| 시리얼 포트 I/O 주소 (MMFF20 → E8/E2) | CR6F · b1, b2 | 11711-11723 · §12.6 5415-5432 | MMFF20 은 MMIO(s3_ddc_read vbe.c) · 같은 레지스터를 I/O E8H(CR6F b1=1 이면 E2H)에, CR6F b2=1 이면 MMIO 전용 — s3v_ser_port vbe.c, 포트 등록 vbe_init · 구현 · virgeres ser_e8_wr · ser_e8_rd · ser_e2_wr · ser_e2_not_e8 · ser_mmio_only | 부작용 · 되읽기 | DDC/I2C 는 LPB 파트 |

### 12. PCI 구성 공간 (B.10 · §25)

| 기능 | 레지스터 | 스펙 근거 | 우리 구현 | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| 제조사 ID 5333 | 00h · b15-0 | B-12:18936-18937 · 16742-16754 | vga_device.c · 구현 | 되읽기 | |
| 장치 ID | 02h · b15-0 | 18938-18939 · 16765-16776 (5631H) | vga_device.c → 8A01 · 부분(의도적 편차(/DX)) | 되읽기 | CR2D/2E 와 같은 값이어야 함(10164) — 그 일관성은 구현(8A/01) |
| I/O 응답 허용 | 04h · b0 | 18940-18946 · 16792-16794 | 쓰기 마스크 0x27 vga_device.c, vga_pci_io_on vga_device.c → 레거시 VGA 포트 읽기 0xFF · 쓰기 무시 vga_regs.c, 직렬 포트 E8/E2 vbe.c (MMIO 의 VGA 포트 별칭 83B0-83DF 는 I/O 주기가 아니라 게이트 밖) · 구현 · virgeres pci04_io_gate | 부작용 | DX 는 CR37 b0 와 AND (부 DX D8) |
| 메모리 응답 허용 | 04h · b1 | 16796-16798 | vga_pci_mem_on vga_device.c → LFB 매핑 게이트 vbe.c · A0000 창 vga_window_decodes vga_mem.c · EPT · 옛/새 MMIO s3v_mmio_decodes vbe.c (빅엔디안 레지스터 공간도 그 경로) · 이미지 포트 벌크 · 빅엔디안 «선형» 공간 s3be_lin_read/write vbe.c (16796-16798) · 구현 · virgeres pci04_mem_a000 · pci04_mem_mmio · virgemix be_lin_pci04_off | 부작용 | |
| 버스 마스터 허용 | 04h · b2 | 16800-16802 | 마스크 0x27 vga_device.c · 명령 DMA 가 b2=1 일 때만 돈다 s3v_cmd_dma_run vbe.c, PCI04 쓰기에서 대기 중 DMA 재개 vga_device.c · 구현 · virgeres cdma_bm_off | 부작용 (DMA) | 비디오 DMA 는 없다(부 C) |
| DAC 스누프 | 04h · b5 | 16806-16809 · §8.4 3491-3511 | 저장만 · 해당 없음 | 관측 불가 (보조 DAC 없음) | |
| Command 기본값 | 04h | 16783 "0000H (PCI)" | init 0x0003 (vga_device.c) · 부분 | 되읽기 (POST 전) | b8(SERR)은 예약(표 15-6)이라 읽기 전용 0 (vga_device.c) — 남은 것은 전원값 0003 뿐 |
| 상태: DEVSEL 중간 | 06h · b10-9 | 18947-18953 · 16822-16834 (기본 0200H) | vga_device.c · 구현 | 되읽기 | |
| 상태: 타깃/마스터 어보트 수신 (W1C) | 06h · b12, b13 | 16838-16848 | 항상 0, 쓰기 불가 · 구현 | 되읽기 | 버스 마스터가 없으니 0 이 맞음 |
| 클래스 코드 030000 + 리비전 | 08h-0Bh | 18954-18955 · 16854-16865 | vga_device.c (rev 0x00) · 구현 | 되읽기 | 리비전 값은 스펙 "xx" — 침묵 |
| 지연 타이머 (b7-3) | 0Dh | 18956-18959 · 16876-16896 | 쓰기 마스크 0xF8 vga_device.c · 구현 | 되읽기 | 모순: 표가 0Dh 를 16비트로 (7-0 예약 / 10-8 / 15-11) 적음(18957-18959) vs 본문 8비트 b2-0=0, b7-3 |
| BAR0 메모리·32비트·비프리페치 | 10h · b0, b2-1, b3 | 18960-18963 · 16912-16919 | 하위 바이트 0 (vga_device.c, 쓰기 마스크) · 구현 | 되읽기 | |
| BAR0 베이스 (64MB 디코드) | 10h · b31-26 | B-12:18964-18965 "22-4 Reserved / 31-23 Base" · 16931-16940 "31-26 … 64 MByte" | 쓰기 마스크 0xFC000000 (vga_device.c) · 구현 | 되읽기 (크기 탐침) | 모순: 표 31-23(8MB) vs 본문 31-26(64MB) — 본문 채택. 기본값 7000 0000H(16903) vs 우리 E000 0000(vga_state.h) → 부분적 편차(펌웨어가 재배정) |
| BAR0 ↔ CR59/5A 공용 비트 | 10h b31-16 ↔ CR59-5A | 11254-11258 · 16938-16940 | §7 CR59-5A 행 — 양방향 (vga_device.c; vbe.c) · 구현 | 되읽기 | |
| 서브시스템 ID | 2Ch-2Fh | 16735-16736 "supports or returns 0 for the first 64 bytes" (해당 레지스터 기재 없음) | s3v_subsys_sync vga_device.c — PCI 2C-2F = CR81-84 (CR81-84·CR37 쓰기 vga_regs.c · 전원 · ROM 등록 vga_device.c 에서 다시 맞춤), CR37 b2=1 이면 ROM 40h-43h 를 CR81-84 로 복사 → 86C375 ROM 과 우리 VBIOS 둘 다 8A015333 · 구현(DX 델타 §3.9 2045-2085 가 «0» 을 대체 — 부 DX D9/D10) · virgeres d10_mirror · d10_mirror_wr · d10_cr81_rw · d9_pci2c_rom · d9_cr8x_copy | 되읽기 | Win95 PnP ID 에 들어간다.  구성 읽기 훅이 없어 «읽을 때 복사» 대신 입력이 바뀔 때마다 복사 |
| BIOS ROM 베이스 + 디코드 허용 | 30h · b0, b31-16 | 18966-18969 · 16944-16962 | pci_emu.c (64KB 마스크, 허용 비트) · 구현 | 되읽기 · 부작용 (ROM 매핑) | 기본값 000C 0000H(16947) vs 우리 0 (pci_emu.c) |
| 인터럽트 라인 | 3Ch | 18983-18984 · 16966-16978 | 쓰기 마스크 0xFF vga_device.c · 구현 · virgeirq irq_line | 되읽기 | 표 페이지 "25-3"(18983) 오기 |
| 인터럽트 핀 = INTA | 3Dh | 18985-18986 · 16989-16994 | vga_device.c · 구현 · virgeirq pci_pin_inta | 되읽기 | INTA# 를 내는 경로 s3v_irq_update vbe.c |
| 최소 그랜트 / 최대 지연 (FF04H) | 3Eh-3Fh | 18987-18989 "R/W" · 17004-17019 "Read Only … FF04H" | vga_device.c (04/FF, 읽기 전용) · 구현 | 되읽기 | 모순: 표 R/W vs 본문 Read Only — 본문 채택 |
| 40h 이후 0 | 40h-FFh | 16735-16736 | 구성 배열 기본 0 · 구현 | 되읽기 | |

### 13. 문맥 기능 (Section 7 · 12 · 13 · 14)

| 기능 | 레지스터 | 스펙 근거 | 우리 구현 | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| 프레임버퍼 2/4 MB | CR36 b7-5 | §7.1 2937-2969 | 4MB 고정 (vga_device.c) · 구현 | 되읽기 · 부작용 | 2MB 구성은 없음 |
| DRAM 타이밍·리프레시·EDO·타일링·우선순위 | CR11 b6 · CR3A · CR68 · MM8204/8224 | §7.2-7.6 2920-3331 | 해당 없음 | 관측 불가 | |
| 비디오 BIOS ROM 인터페이스 | PCI 30h | §12.1 4952-5117 | ROM BAR + 64KB VBIOS (vga_device.c) · 구현 | 부작용 | |
| 인터럽트 발생 (VGA: CR11 b4/b5 + CR32 b4; 향상: MM8504) | — | §12.7 5435-5478 | §virge-irq vbe.c — CR11 b4/b5 래치·허용, CR32 b4 게이트, MM8504 원천·허용 → PCI INTA# 레벨 · 구현 · virgeirq 1a_vga_pend · 1b_vga_clr · 1c_vga_rearm · 1d_vga_irq · 2c_vsy_irq · 3c_3dd_irq · 5a-5e | 부작용 (IRQ) · 되읽기 (3C2 b7, MM8504 b0) | |
| 칩 웨이크업 · 잠금 해제 · 탐지 · 모드 설정 시퀀스 | 3C3 · SR8 · CR38 · CR39 · CR40 · CR2E | §13 5496-5639 | 잠금(SR8 · CR38 · CR39 · CR33 · CR35) 은 강제(§virge-locks vga_regs.c); 3C3 b0 효과 없음(vga_regs.c 저장만), CR40 b0 는 S3d 레지스터 게이트(vbe.c), CR2E=01 (탐지 실패 — 의도적 편차(/DX)) · 부분 · virgectl cr38_* · cr39_* · sr08_* | 되읽기 · 부작용 | 13.2.2(5601) "bit 9 of 9AE8H" — ViRGE 에서 엔진 바쁨은 MM8504 b13; 9AE8 은 Trio/8514 잔재 (스펙 내부 불일치) |
| 표준 VGA 수정 사항 표 | CR0-CR18 · AR · 3C6-9 | §14 표 14-1 5671-5722 | CR5D/CR5E 확장 대부분 구현, CR35/CR33 잠금(vga_regs.c) · CR43 b7(타이밍만 vga_regs.c) · CR17 b2(타이밍만 vga_regs.c) · CR17 b7 · CR33 b5 구현 · CR5D b2(블랭크 · 3DA 창·테두리) · CR5D b1 레거시 폭 구현, CR5D b3 끝 비트는 스펙 모순(보류, virgescn cr5d_b3_ehb6 SILENT) — 세부는 §3 각 행 · 부분 | — | |

---

### 요약

#### 게스트 영향 순 상위 10 공백 (Win3.1/Win95 S3 ViRGE 드라이버 · VBE · DOS 게임)

게스트 영향이 큰 열 영역과 그 상태다.  번호는 테스트 머리 주석이 인용한다.

1. **인터럽트 경로** — CR11 b4/b5 · CR32 b4 · 3C2 b7 · MM8504 상태 b0-7 · 허용 b7-13 · PCI INTA.  구현 (④ `virgeirq`).  수직 귀선 IRQ(IRQ2/9)를 기다리는 DOS 게임·데모와 MM8504 VSY 를 폴링하는 드라이버가 기대는 경로다(§1, §11, §13).
2. **확장 레지스터 잠금** — CR38/CR39 · SR8 · CR35 b4/b5 · CR33 b1/b4/b6.  구현 (⑥ `virgectl`).  S3 타이밍을 걸어 잠근 뒤 표준 VGA 모드를 설정하는 프로그램(Win95 DOS 박스, TSR)과 «잠긴 동안 0xFF/무시» 를 기대하는 탐지 루틴이 걸린다.
3. **MM850C · CR66 · MM8504 리셋** — MM850C b0(향상 기능 허용)/b4(선형 주소 허용)는 CR58 b4 · CR66 b0 와 OR, CR66 b1 ≡ MM8504 b15-14 리셋.  구현 (⑥ · ⑧ `virgemix`; 리셋의 «효과» 는 진행 중 명령을 버리는 것까지 — 그 밖은 스펙 침묵, SILENT).  MM850C b0 의 엔진 게이트는 부분(맨 끝 목록).
4. **선형 창이 CR58/CR59-5A 를 따름** — 64K 창 · CR6A 페이지 · A000 차단 · 빅엔디안 CR53/CR54/CR61 · CR53 b5 B8000 창.  구현 (⑥ · ⑧).  남은 것: ViRGE 1/2 MB 창 자르기 · CR59/5A 로 정한 64K 창 위치(맨 끝 목록 §7).
5. **수평 타이밍 확장 비트** — CR5D b1(레거시 폭) · b2(블랭크 시작 b8, 3DA b0 창·테두리) 구현 (⑦ `virgescn`).  CR43 b7 은 타이밍만(폭·블랭크 효과 없음, 부분), CR5D b3 은 책 모순이라 보류.  고해상도/고색 모드의 3DA b0 와 귀선 주기에 걸린다.
6. **클럭 적재** — SR15 b1/b5 적재 게이트 · SR15 b4 DCLK÷2(모드 8 예외) · 3C2=00/01 의 SR12/13 프리셋 · SR12/13 전원값 구현 (⑥).  남은 것: SR10/11 MCLK 전원값 · 모드 8(CR67=0001)의 «VCLK 당 2 픽셀» 꼴.
7. **CR67 b3-2 = 01 (VGA 배경 위 보조 스트림)** — 배경(VGA 그림)만 판정·구현, 2차 창 좌표는 책이 모호해 보류(⑦ cr67_01_*).
8. **HW 커서** — MS 모드 · X11 진리표(CR55 b4, 7308-7312) · CR48 위치 적재 · CR45 b4(오른쪽 저장 공간, DB019-B 글 = DB014-B) 구현 (⑦ · ⑨ hwc_1280).
9. **CR22(CPU 래치) · CR24(속성 인덱스·AFF) 읽기** — 구현 (⑦).  CR26 은 DX 에서 별개 레지스터라 부 DX §2.2 · D28.
10. **표준 VGA 되읽기** — 3DA b2 «Reserved = 1» · AR11 8비트 · AR12 b5-4 저장 · 3C0 읽기(AFF=1) · 3CA b3 · PAS=1 팔레트 쓰기 차단 · SR0 무기능 · SRA b5/b6 · CR16 8비트 비교.  구현 (① · ⑥ · ⑦ · ⑧ · `vgastd`).  3DA b5-4 는 텍스트 · 16 색 평면 그래픽 · 모드 13h 만 빔 위치의 속성 출력이고 향상(패킹) 모드는 토글(부분).

#### 의도적 편차 (/DX 대 DB019-B = 86C325)

- PCI 02h 와 CR2D/2E = 8A01/8A·01 (스펙 5631/56·31). §13.3 탐지 루틴(5624 `cmp al,31h`)은 우리를 ViRGE 가 아니라고 판정한다.
- CR2F = 00 (스펙 초기값 80H).
- SR12 R 필드를 3비트(b7-5)로 읽는다(스펙 b6-5).
- PCI 2Ch 서브시스템 = 8A015333 (DB019-B 상 0) — DX 델타 §3.9 대로 CR81-84 의 거울이고, 값은 ROM 40h(86C375 ROM)·우리 VBIOS 가 넣는다.
- CR67 0111→24bpp, 0010/0100 수용(스펙은 reserved). 15/16bpp 폭 절반과 클럭 ×2 는 86Box 계보로, 스펙은 침묵한다.
- CRTC 인덱스 8비트는 스펙과 일치한다. 과제 메모의 "7비트" 는 이 데이터북에 근거가 없다. 표준 장 7945 와 CR39 범위 10584 "CR40 through CRFF" 모두 8비트이고, 7비트는 Trio64 이야기다.

#### 스펙 내부 모순 (txt 줄)

1. CR38 잠금 범위: 표 "CR30-CR3C"(17788-17789) ↔ 본문 "CR2D through CR3F"(10571-10572).
2. CR39 잠금 범위: 표 "CR40-CR4F, CR50-CR6D"(17790-17792) ↔ 본문 "CR40 through CRFF"(10584).
3. CR30: 표 "3-0 Chip Identification - EH"(17726) ↔ 본문 기본값 E1H(10212).
4. CR4C-4D 폭: 표 "12-0"(17864) ↔ 본문 "Bits 11-0"(10924) ↔ §15.5 "CR4C_5-8"(7375) / "CR4C_11-8"(7381).
5. CR69 폭: 표 "4-0 … bits 19-16"(18001) ↔ 본문 "Bits 3-0"(11579) ↔ CR32 "bits 4-0 of CR69"(10317).
6. CR5D b3: 표 "End horizontal blank bit 7"(17932) ↔ 본문 "EHB 7 … (CR3) Bit 6"(11307). CR3 본문 "seventh bit"(8053)과 합치면 0 기준 bit 6 이다.
7. CR3B: "Bit 9 of this value is bit 6 of CR5D"(10659-10660) ↔ CR5D "SFF 8"(11313), "9-bit value"(10667).
8. CR65: 표 "2-0 Reserved"(17964) ↔ 본문 b2 = DAC MMIO(11394-11396). §8.3 "CR65_2 must be cleared to 0 to enable MMIO"(3486-3487) ↔ 본문 "1 = enabled"(11396). 또 b4-3 은 2비트 필드인데 000-111 을 열거한다(11400-11408).
9. CR6 bit 9: §14 "bit 5 of CR47"(5689) ↔ 8144 "bit 5 of CR7".
10. CR11 b6 재정의: §14 "CR3A_2-0"(5709) ↔ CR11 "bits 1-0 of CR3A"(8433).
11. CRE/CRF: 표 "(& Hardware Cursor Foreground/Background Color in Enhanced Mode)"(17437-17441) ↔ HW 커서 색은 CR4A/CR4B(10870-10909, 7314-7318).
12. SR17: 표 R/W(17689) ↔ 본문 "Read Only"(10028).
13. SR14 핀: 표 "pin 146"(17675-17677) ↔ 본문 "pin 151"(9891-9908). CR37 b3 도 "pin 146"(10548).
14. SR1C: 표가 "1-0 Select …" 와 "1 Reserved" 로 비트 1 을 두 번 적는다(17701-17702). 본문은 7-2 Reserved(10133).
15. SR18 b7: "CR67 or SRC"(10099) — SRC 레지스터 없음(SRB). SR12/13 "bits 3-2 of CR2H"(9803, 9831) — 3C2H 의 오기.
16. PLL: §9 "N in bits 15-11 of SR10/SR12"(3605-3606) ↔ SR10/SR12 b4-0(9756, 9812). SR10/12 "R value (1, 2, 4, 8)"(9761, 9817) ↔ §9 "R is the code 0-3, not the divisor"(3611-3632). §9.2 "25.125 MHz"(3692) ↔ 25.175.
17. PCI BAR0: 표 "22-4 Reserved / 31-23 Base"(18964-18965) ↔ 본문 "31-26 … 64 MByte, 25-4 return 0"(16931-16938).
18. PCI 0Dh: 표가 16비트처럼 적는다(18956-18959) ↔ 본문 8비트(16881-16894).
19. PCI 3Eh: 표 R/W(18987-18989) ↔ 본문 "Read Only"(17006).
20. CR37 b7: §8.4 "If bit 7 of CR37 is set to 1, ViRGE claims all RAMDAC cycles"(3469-3471) ↔ CR37 b7-5 Reserved(17787, 10555).
21. §15.5 "bit 0 of MM8508"(7323) — MM850C 를 가리키는 듯하다. §13.2.2 "bit 9 of 9AE8H"(5601) 은 ViRGE 의 엔진 상태(MM8504 b13)와 맞지 않는다.
22. AR 데이터 포트: 표 "3C1/0"(17552) ↔ 본문 "R: 3C1H/W: 3C0H"(9143). 같은 뜻을 달리 적었을 뿐 충돌은 아니다.

---

## S3 ViRGE/DX (86C375) 기능 카탈로그 — Part B: S3d 엔진 (2D + 3D)

- 판정자 = 스펙: `docs/ref/datasheets/S3-DB019-B-ViRGE-1996-08.txt` (DB019-B, 1996-08, pdftotext -layout). 아래 줄 번호는 모두 이 txt 의 줄 번호다.
- 우리 구현: S3d **2D** 엔진은 `src/guest/vga/vbe.c` 안에 있다 (`S3D_CMD_*` · `s3d_rop_mix` · `s3d_read_px`/`s3d_write_px` · `s3d_line_poly` · `s3d_execute` · 상태/인터럽트 · `s3d_3d_written` · `s3d2_read` · `s3_mmio_read` · `§s3-srccopy8` · `s3_mmio_write_bulk` · `s3_mmio_write`). **3D** 엔진(삼각형·3D 선)은 `src/guest/vga/s3d_3d.c` (86Box 포팅 + 스펙 우선, 머리 주석 D1-D11). `src/guest/vga/s3_accel.c` 는 **Trio64 전용** 8514 계열 엔진이라(`s3_mmio_is_legacy_engine()` = `vga_s3_is_trio64()`) ViRGE 에서는 실행되지 않는다.
- 상태 정의: **구현** = 스펙 의미를 실행하는 코드를 확인함 · **부분** = 일부만(빠진 것 한 줄) · **없음** = 코드 없음 · **해당 없음** = 스펙상 동작이 없거나 정의되지 않음.
- 검증 채널: VRAM 산출 / 되읽기 / 상태 비트 / 인터럽트 / 관측 불가.  행 끝의 스위트 행 이름(예: «virge2d de0_fill») = 그 행을 판정하는 게스트 테스트.

### 0. 전역 사실 (모든 행에 영향)

| # | 사실 | 근거 |
|---|---|---|
| G1 | **S3d 레지스터 되읽기 있음.** 2D 파일은 해석한 필드에서 다시 짠다(`s3d2_read`, A4xx 보기 — A8xx/ACxx 는 접힌다), 선·폴리곤 입력 A96C-A97C/AD68-AD7C 와 3D 파일 B000-BFFF 와 색 패턴 RAM A000-A1FF 는 쓴 값을 그대로 저장해 돌려준다. 해석하지 않는 자리만 all-ones(86Box 와 같음). 스펙은 모든 S3d 레지스터를 R/W 로 적는다(B.4 표 18041-18432). 동기 엔진이라 «FIFO 가 비지 않았거나 바쁠 때의 읽기 undefined»(5925-5926)는 일어나지 않는다. | vbe.c · virgerb |
| G2 | **3D 레지스터 파일(0xB000-0xBFFF) 저장 + 실행.** 쓰기는 `s3_3d_regs` 에 저장(같은 니모닉의 B0D4-B100 ↔ B4D4-B500 거울), CMD_SET(AE=0) 또는 B17C/B57C(AE=1) 에서 `s3d_3d_execute` / `s3d_3d_execute_line` 이 돈다. | vbe.c · s3d_3d.c |
| G3 | 2D 레지스터 파일은 A4xx/A8xx/ACxx 세 별칭을 `(off-0xA400) % 0x400` 로 접는다(스펙 11760-11765 «같은 니모닉 = 같은 레지스터» 와 합치). 0x16C-0x17C(선)·0xAD68-0xAD7C(폴리곤) 파라미터는 `s3_lp_shadow` 에 따로 저장된다. | vbe.c |
| G4 | 엔진은 쓰기 안에서 **동기 실행**한다(FIFO·스레드 없음). 그래서 busy/FIFO 상태는 상수로 «idle·전부 빔» 이다. | vbe.c 주석 |
| G5 | CMD_SET 의 2D 명령 BitBLT(0000)·Rectangle Fill(0010)·Line(0011)·Polygon(0101)·NOP(1111) 이 실행된다. 예약값은 무시. | vbe.c |
| G6 | B.4 머리말: «All of these registers are enabled only if bit 0 of CR40 is set to 1» (18033-18034). ViRGE S3d 레지스터 A000-BFFF 는 CR40 b0 일 때만 디코드된다(s3v_mmio_decodes — 읽기·쓰기 모두, virgeres cr40_gate). CR66 b0 / MM850C b0 엔진 허용은 여전히 ViRGE 엔진을 막지 않는다(관측 효과 스펙 침묵, virgemix enh_both_off SILENT). | vbe.c |

### 1. MMIO 창 · 이미지 포트 · 순서 (§15.1-15.3)

| 기능 | 레지스터 (MMIO 오프셋 · 비트/값) | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| 구 MMIO 창 A0000 | CR53[4:3]=10b/11b, CR53_5=0 | §15.1.1 · 5760-5766 | **구현** — CR53 bit4(또는 ADVFUNC bit5) 로 A0000-AFFFF 64 KB 등록 vbe.c · virgectl cr53_10_a000_reg · cr53_11_a000_reg | 되읽기 (8504 등) · VRAM 산출 | ADVFUNC bit5 경로는 86Box 유래, 스펙 5760 은 CR53 만 언급 |
| 구 MMIO 창 B8000 재배치 | CR53_5=1 → B8000-BFFFF | §15.1.1 · 5763-5765 | **구현** — CR53 b5 + b4-3 = 10 또는 11 이면 B8000-BFFFF 가 레지스터 파일(오프셋 8000-FFFF, 이미지 영역 없음) s3v_mmio_at_b8000 vbe.c, 그때 A0000-B7FFF 는 VGA 메모리 s3_banked_window_dark vbe.c · virgectl cr53_b5_b8000_reg · virgeres cr53b5_10_reg · cr53b5_10_a000 · cr53b5_11_reg · cr53b5_11_a000 | 되읽기 | 스펙: 이 위치에서는 이미지 쓰기 불가(5771-5772) |
| 신 MMIO 창 | CR53[4:3]=01b/11b, base+0x1000000 64 KB | §15.1.2 · 5786-5799, 표 15-1 5813-5833 | **구현** — linear_base+0x1000000 에 0x10000 등록(ViRGE 만) vbe.c · virgectl cr53_01_new_reg · cr53_11_new_reg | 되읽기 · VRAM 산출 | |
| 빅엔디언 창 | base+0x2000000 / 0x3000000 | §15.1.2 · 5837-5839; CR53[2:1] 바이트 스왑 5891-5892 | **구현** — +0x2000000 선형(CR53 b2-1·b6), +0x3000000 MMIO(CR54 · 이미지 영역은 CR61 b6-5), 레인 XOR vbe.c · virgemix be_lin_* · cr54_be_* · cr61_be_* | 되읽기 | 작은엔디안 공간의 CR53 스왑은 스펙 모순(11036 vs 5892) — virgemix le_lin_cr53_swap SILENT |
| SR9 bit7 PIO 차단 | SR9_7 | 5782-5785 | **부분** — 저장만(vga_regs.c `& 0x80`); ViRGE 경로에 PIO 차단 없음 (소비자 s3_accel.c 는 Trio64 엔진 포트 전용) | 관측 가능(PIO 무응답) | Part A 와 겹치는 행.  ViRGE 에 «확장 레지스터용 PIO» 가 무엇인지 책 침묵(9595-9600) — virgeres 건너뜀 |
| 이미지 전송 포트 0x0000-0x7FFF | 쓰기 → S3d 소스 데이터 | 표 15-1 5815; 12326-12329 | **구현** — `off < 0x8000` → `s3d_execute(size*8, v)` vbe.c; 벌크 경로 | VRAM 산출 | 스펙: «Accesses must be to doubleword addresses» (5768-5769), «All image transfers are doublewords» (12363). 바이트·워드 쓰기는 우리가 8/16 비트 조각으로 받는다 — 스펙 침묵 |
| 대체 이미지 포트 0xD000-0xEFFF | 쓰기 → 이미지 데이터 | 12327-12328 | **구현** — 신 MMIO 창(ctx = s3_newmmio_ctx vbe.c)으로 온 100 D000-100 EFFF 쓰기를 이미지 포트로 vbe.c · virgeres altport_d000 (대조 altport_ctl) | VRAM 산출 | 표 15-1(5813-5833)에는 이 범위가 없다 → 스펙 내부 불일치(12327 vs 5813-5833).  12325-12329 가 «100 D000» 으로 적어 신 MMIO 에만 건다 |
| 쓰기 순서 (명령 FIFO vs S3d FIFO) | — | §15.3 · 5909-5920 | **해당 없음** — 동기 실행이라 모든 경로가 프로그램 순서대로 끝난다(스펙보다 강함) | 관측 불가 | 스펙은 «보장 없음» 만 말하므로 판정할 기대값이 없다 |
| 바쁠 때 S3d 레지스터 읽기 | — | 5925-5926 «undefined results» | **해당 없음** | 관측 불가 | 스펙 침묵(undefined) |
| CR40 bit0 레지스터 활성 게이트 | CR40_0 | B.4 머리말 18033-18034 | **구현** (G6) — s3v_mmio_decodes vbe.c · virgeres cr40_gate | 되읽기·VRAM 산출(CR40_0=0 에서 명령이 무시되는가) | |

### 2. 명령 FIFO · 상태 · 인터럽트 · DMA (§15.3, §15.6, §22 MM8504/850C — 범위 경계 참고)

| 기능 | 레지스터 (MMIO 오프셋 · 비트/값) | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| S3d 엔진 idle 비트 | 8504 R bit13 (1=idle) | 15596-15598 | **구현** — 항상 1 (동기 실행) vbe.c · virgeirq 4b_s3d_idle_b13 | 상태 비트 | ★스펙 내부 모순: 5866 «busy flag, bit 13 … should be verified to be 0 (not busy)» vs 15597-15598 «0 = busy, 1 = idle» |
| S3d FIFO 빈 슬롯 | 8504 R bits12-8 (0-16) | 15589-15594 | **구현** — 항상 16 (0xF000 의 bit12) vbe.c · virgeirq 4a_s3d_fifo16 | 상태 비트 | idle 엔진에 16 은 스펙 값 |
| 예약 비트 15-14 | 8504 R | 15600 «Reserved» | **해당 없음** — 우리는 1 을 읽힌다(0xF000) | 상태 비트 | 스펙: 예약 비트 읽기값 undefined (11753-11754 규약) |
| 인터럽트 상태 비트 0-7 (VSY·3D DON·FIFO OVF·FIFO EMP·HD DON·CD DON·3DF·LPB) | 8504 R bits7-0 | 15549-15587 | **부분** — VSY(프레임마다 vbe.c) · 3D DON·FIFO EMP·3DF EMP(명령 끝마다 `s3v_engine_done`) 를 세운다. FIFO OVF(동기 엔진은 넘치지 않는다 — virgeres fifo_ovf SILENT) · HD DON(비디오 DMA 없음) · CD DON(명령 DMA 는 돌지만 b5 를 안 세움 — CDD ENB 없이 래치가 서는지 책 침묵, 보류/모호 · virgeres cdma_cddon SILENT) · LPB INT(bit7, `s3_subsys_stat` 은 b6-0 만 다룬다) 는 세워지지 않음 · virgeirq 2a_vsy_st · 3a_3dd_st · 3d_3df_st_clr · 4d_no_ovf_dma | 상태 비트 · 인터럽트 | |
| 인터럽트 클리어 | 8504 W bits6-0 (W1C) | 15620-15654 | **구현** — vbe.c · virgeirq 2b_vsy_clr · 3b_3dd_clr · 3d_3df_st_clr | 상태 비트 | |
| 인터럽트 enable | 8504 W bits13-7 (+CR32_4) | 15656-15683 | **구현** — 저장 vbe.c, 원천별 허용 배선(HD=b7 · CD=b12 · 3DF=b13), CR32 b4 게이트 → PCI INTA# · virgeirq 2c_vsy_irq · 3c_3dd_irq · 2s_vsy_noenb_st | 인터럽트 | 86Box 의 `status & (val >> 8)` 배선은 셋을 잘못 잇는다(UPSTREAM-DEFECTS §1.14) |
| S3d 소프트 리셋 | 8504 W bits15-14 (01 enable / 10 reset) · CR66_1 | 15693-15699 | **구현** — b15-14 = 10b (vbe.c) · CR66 b1 상승(vga_regs.c) → s3v_engine_reset vbe.c: 진행 중 명령(w/h · data_left_count · FDO 대기)을 버린다, 01b 까지 묶지 않는다 · virgeres rst_8504_abort · rst_cr66_abort · rst_engine_runs (virgemix reset_mm8504 · reset_cr66 SILENT) | VRAM 산출(CPU 소스 BLT 절반 뒤 리셋 — 나머지 데이터가 그려지지 않는다) | 리셋이 무엇을 지우는지 스펙 침묵(11440, 15693-15699) |
| 명령 FIFO 빈 슬롯 | 850C R bits9-6 (0-8) | 15748-15757 | **구현** — 항상 8 vbe.c · virgeirq 4c_cmd_fifo8 | 상태 비트 | |
| ENB EHFC / LA ENB 되읽기 | 850C bit0 (=CR66_0 OR), bit4 (=CR58_4 OR) R/W | 15717-15736 | **부분** — b0·b1·b4 저장·되읽기 vbe.c; b4 는 선형 창을 연다(`s3_linear_on`). b0 은 엔진 허용 효과 없음(CR66 b0 도 안 본다, G6) · virgectl mm850c_la_rd · virgemix enh_mm850c_only | 되읽기 | 되읽기가 CR66/CR58 과 OR 된 값인지 스펙 침묵 — virgectl mm850c_la_cr58 SILENT |
| 명령 DMA (원형 버퍼) | 8590 base · 8594 WP(+bit16) · 8598 RP · 859C enable; 헤더 형식 | §15.6.2 · 7424-7477, 15895-16000 | **부분** — §cmd-dma s3v_cmd_dma_run vbe.c: 859C CDE + PCI04 b2 일 때 RP→WP 원형 버퍼(4K/64K, MM8590 b1)를 헤더(b15-0 개수 · b29-16 레지스터 오프셋 · b31 이미지) 단위로 실행, RP 자동 진행; WP·859C 쓰기와 PCI04 쓰기(vga_device.c)에서 동기 실행. 저장 MM8590 vbe.c · MM8594/8598/859C `s3_rb_regs` -1530. CD DON(MM8504 b5) 은 세우지 않음(보류/모호 — CDD ENB 없이 래치가 서는지 책 침묵) · virgeres cdma_en_rd · cdma_en_rd0 · cdma_reg · cdma_rp · cdma_bm_off (cdma_cddon SILENT) · virgerb MM8590 · MM8594 | VRAM 산출 · 되읽기(RP 진행) | 헤더 bits29-16 = 레지스터 오프셋[15:2] (7460-7471) |
| 비디오 DMA | 8580/8584/8588, 8220/8224 | §15.6.1 · 7408-7421 | **보류 (모순)** — 방향 비트 MM8580 b1 의 극성이 책 안에서 반대다(§15.6.1 7414-7420: 1 = 시스템→LPB 출력 FIFO, 0 = VRAM→시스템 ↔ §23 15820-15825: 0 = 시스템→LPB, 1 = VRAM→시스템) — 지금은 저장만: 8580/8584/8588/8220/8224 `s3_rb_regs` vbe.c (8588 은 쓴 값이 되읽힘). 시작 · 전송 · HD DON 없음 · virgerb MM8580 · MM8220 · virgeres vdma_en_rd0 | VRAM 산출 | S3d 엔진 바깥(참고 — 부 C §7) |

### 3. 레지스터 매핑 · 색 패턴 RAM (§19.1-19.2)

| 기능 | 레지스터 (MMIO 오프셋 · 비트/값) | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| 별칭 A4/A8/AC (같은 니모닉 = 같은 레지스터) | AxD4…AxFC, Ax00 | 11760-11765, 표 19-1 11775-11822 | **구현** — `(off-0xA400)%0x400` 쓰기 vbe.c, 되읽기 | 되읽기 · VRAM 산출 | 표 19-1 에 없는 자리(A904-A90C, A8F0, A8E8 등)도 같은 레지스터로 접힌다 — 스펙 침묵(구멍) |
| 색 패턴 8 bpp 배치 | A100-A13C, 픽셀 (x,y) = 바이트 y*8+x | 11840-11853 | **구현** — vbe.c · virge2d pat_color | VRAM 산출 (색 패턴 BitBLT) | 정확 계산 가능. 스펙 11848 «last pixel (8,8)» 오타(7,7) |
| 색 패턴 16 bpp 배치 | A100-A17C, 낮은 워드 = 짝수 픽셀 | 11844, 11855-11856 | **구현** — vbe.c · virgemix d16_pat_color | VRAM 산출 | |
| 색 패턴 24 bpp 배치 | A100-A1BC, 완전 패킹(dword 경계를 넘는다) | 11845, 11858-11861 | **구현** — 바이트별 산개 vbe.c · virgemix d24_pat_color | VRAM 산출 | 스펙 11859-11860 «red and green … low order word» 는 순서를 안 말한다; RGB888 LE(바이트 = B,G,R) 로 읽으면 우리와 같다 |
| 패턴 RAM 접근 폭 | dword | 표 B-4 18041-18046 (31-0) | **부분** — dword 만 받고 바이트/워드 쓰기는 버린다 vbe.c · virgeres pat_narrow(SILENT) | VRAM 산출 | 스펙 침묵(좁은 쓰기의 의미 없음) |
| 패턴 RAM 범위 | A100 시작 | 11835-11838 vs 표 15-1 «A000-A1FF» 5826 | **구현** — A000-A0FF 도 받아 A100 과 별칭(패턴 보기), 원시 RAM 은 따로 되읽기 vbe.c · virgerb MMA100 (MMA000 SILENT) | VRAM 산출 · 되읽기 | 표 15-1(5826)과 19-2(11843-11845) 시작 주소가 다르다 |

### 4. 2D 공통 레지스터 (§19.3)

| 기능 | 레지스터 (MMIO 오프셋 · 비트/값) | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| SRC_BASE | AxD4 bits21-3 | 11879-11902; B.4 18054 | **구현** — `& 0x7FFFF8` vbe.c 사용 · virge2d blt_base_stride · virgerb MMA4D4 | VRAM 산출 · 되읽기 | 마스크가 bit22(예약)까지 남긴다 — 예약 비트는 0 만 써야 하므로(11754) 판정 불가 |
| DEST_BASE | AxD8 bits21-3 | 11906-11935; 18058 | **구현** — vbe.c · virge2d blt_base_stride | VRAM 산출 | 위와 같음 |
| CLIP_L_R 필드 배치 | AxDC: §19 = 10-0 RIGHT, 26-16 LEFT | 11946-11960 | **구현** — `clip_l = >>16`, `clip_r = low` vbe.c · virge2d clip_left · clip_right · clip_lr_eq | VRAM 산출 | ★스펙 내부 모순: B.4 표 18063-18066(및 3D 18225-18227)은 «10-0 Left, 26-16 Right». 우리는 §19 를 따른다 |
| CLIP_T_B 필드 배치 | AxE0: 10-0 BOTTOM, 26-16 TOP | 11980-11997; 18067-18071 | **구현** — vbe.c · virge2d clip_top · clip_bottom | VRAM 산출 | 두 표가 일치 |
| 클립 의미 (포함 경계) | L/R/T/B = 처음·마지막으로 그릴 픽셀/줄 | 11954, 11960, 11989, 11995 | **구현** — `x<L || x>R || y<T || y>B` 면 그리지 않음 vbe.c · virge2d clip_outside · clip_hc0 | VRAM 산출 | 정확 계산 가능 |
| DEST_SRC_STR | AxE4: 11-0 SRC, 27-16 DEST, 각 bits2-0=000 | 12001-12032 | **구현** — `& 0xFF8` vbe.c · virge2d blt_base_stride | VRAM 산출 | bits2-0 ≠0 은 «must be 000b» → 판정 불가 |
| MONO_PAT_0/1 비트 순서 | AxE8/AxEC; 바이트 n = 줄 n, 바이트 bit7 = 가장 왼쪽 | 12036-12080 | **구현** — `mono_pattern[y*8+(7-x)]` vbe.c · virge2d pat_mono | VRAM 산출 | 정확 계산 가능. 스펙 줄 번호는 L1-L8 (12045-12071), 12071 «76» 오타 |
| PAT_BG_CLR | AxF0 (MP=1, 비트 0) | 12091-12120 | **구현** — vbe.c · virge2d pat_mono | VRAM 산출 | |
| PAT_FG_CLR | AxF4 (MP=1 비트 1; 채우기·선·폴리곤 색) | 12131-12161 | **구현** — vbe.c · virge2d fill_rop16 · line_* | VRAM 산출 | |
| SRC_BG_CLR | A4F8 (모노 소스 비트 0) | 12172-12202 | **구현** — vbe.c · virge2d mono_cpu_opaque | VRAM 산출 | |
| SRC_FG_CLR | A4FC (모노 소스 비트 1, 색 투명 비교값) | 12213-12252 | **구현** — vbe.c · virge2d tp_color_cpu | VRAM 산출 | 12243: 8 bpp 는 DATA1·DATA2 둘 다에 써야 한다 — 하나만 쓴 경우 스펙 침묵(우리는 픽셀 폭 하위만 비교) |
| RWIDTH_HEIGHT | A504: 26-16 W(0=1픽셀), 10-0 H(1=1줄) | 12442-12467 | **구현** — r_width=W-1 카운트다운, h 카운트다운 vbe.c | VRAM 산출 | 정확 계산 가능. H=0 은 스펙 침묵(우리: 아무것도 안 그림 1022) |
| RSRC_XY | A508: 26-16 X, 10-0 Y | 12471-12504 | **구현** — vbe.c | VRAM 산출 | |
| RDEST_XY | A50C: 26-16 X, 10-0 Y (사각형의 «왼쪽 위» 모서리) | 12508-12533 | **구현** — vbe.c | VRAM 산출 | XP/YP 상호작용은 §5 «방향» 행 참고 |
| 좌표 감김 | 11 비트 X/Y | 비트 폭만 (12448-12516) | **해당 없음** — 우리 X 는 `&0x7FF` 로 감기고 Y 는 안 감긴다 vbe.c | VRAM 산출 | 스펙 침묵 |
| VRAM 주소 감김 | — | 스펙 침묵 | **해당 없음** — `addr % memsize` vbe.c | VRAM 산출 | 스펙 침묵 |

### 5. CMD_SET (2D: A500/A900/AD00) — 필드·값별

| 기능 | 레지스터 (MMIO 오프셋 · 비트/값) | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| AE=0 → CMD_SET 쓰기에서 실행 | Ax00 bit0=0 | 12274-12275, §15.4.3 5996-5999 | **구현** — vbe.c | VRAM 산출 | |
| AE=1 → BitBLT·채우기: A50C 쓰기에서 실행 | bit0=1 | 12276-12284, 6205-6210 | **구현** — vbe.c · virge2d ae_repeat | VRAM 산출 | 12279 «Table 20-1» 은 오기(표 19-1) |
| AE=1 → 2D 선: A97C 쓰기에서 실행 | bit0=1 | 12282, 6718-6720 | **구현** — vbe.c · virge2d line_* | VRAM 산출 | |
| AE=1 → 폴리곤: AD7C 쓰기에서 실행 | bit0=1 | 6824-6826 | **구현** — vbe.c · virge2d poly_rect | VRAM 산출 | |
| NOP 로 AE 끄기 | bits30-27=1111, bit0=0 | 12286-12287, 12424-12427, 6723-6725 | **구현** — CMD_SET 저장 후 `op == NOP → return` vbe.c · virge2d ae_nop | VRAM 산출(다음 A50C 쓰기가 실행 안 됨) | |
| HC 하드웨어 클리핑 | bit1 | 12289-12294, 5992-5993 | **구현** — vbe.c (선·폴리곤) · virge2d clip_* | VRAM 산출 | |
| DEST FORMAT 000 = 8 bpp | bits4-2 | 12296-12297 | **구현** — vbe.c | VRAM 산출 | |
| DEST FORMAT 001 = 16 bpp | bits4-2 | 12298 | **구현** — vbe.c · virgemix d16_* | VRAM 산출 | ROP 는 비트 단위라 1555/565 구분 불필요 |
| DEST FORMAT 010 = 24 bpp | bits4-2 | 12299 | **구현** — 3 바이트 접근 vbe.c · virgemix d24_* | VRAM 산출 | |
| DEST FORMAT 기타(예약) | bits4-2 = 011-111 | 12301 | **해당 없음** — 우리는 24 bpp 로 처리(default) vbe.c | — | 스펙: reserved |
| DE 그리기 허용 | bit5 (0 = 화면 갱신 안 함, 파라미터는 똑같이 진행) | 12303-12309 | **구현** — 픽셀 쓰기만 막고 명령은 끝까지 돈다 vbe.c; 선·폴리곤, · virge2d de0_blt · de0_cpu · de0_fill | VRAM 산출 | 스펙 예제는 모두 bit5=1 (6196, 6230 …) |
| MS 모노 소스 (CPU) | bit6=1, bit7=1 | 12311-12313, 6326-6347 | **구현** — MSB 먼저 1 비트씩 vbe.c; dword/word 바이트 스왑 · virge2d img_m_byte · img_m_word · img_m_dword | VRAM 산출 | 이미지 dword 안의 비트 순서(바이트 0 bit7 = 첫 픽셀)는 **스펙 침묵** — 우리 순서는 86Box 유래 |
| MS=1, IDS=0 (화면 모노 소스) | bit6=1, bit7=0 | 6098-6107 (유효 6 가지 경우에 없음), 17057-17059 «A screen source is always color» | **해당 없음** — 우리는 색 소스로 읽는다 vbe.c | — | 스펙상 정의 안 된 조합 |
| IDS 이미지 소스 = CPU | bit7 | 12322-12329 | **구현** — CPU 공급 경로, `count` 로 계량 vbe.c · virge2d img_c_* | VRAM 산출 | |
| IDS=0 화면 소스 | bit7=0 | 12323 | **구현** — vbe.c | VRAM 산출 | |
| MP 모노 패턴 | bit8 | 12331-12338 | **구현** — vbe.c · virge2d pat_mono | VRAM 산출 | |
| MP=0 색 패턴 | bit8=0 | 12332-12336 | **구현** — pattern_8/16/24 vbe.c · virge2d pat_color | VRAM 산출 | |
| 패턴 원점(정렬) | — | 스펙 침묵 (6098-6101 은 «8x8 array» 만) | **해당 없음** — 우리는 화면 절대좌표 `(dest_y&7, dest_x&7)` vbe.c | VRAM 산출 | ★스펙 침묵: 패턴이 화면 원점에 고정인지 사각형 원점 기준인지 말하지 않는다 → 원점 ≠ 8의 배수 테스트는 판정 불가(virge2d SILENT) |
| TP 투명 — 모노 CPU 소스 | bit9=1, bit6=1, bit7=1: 비트 0 이면 갱신 안 함 | 12344-12346 | **구현** — vbe.c · virge2d mono_cpu_tp | VRAM 산출 | 정확 계산 가능 |
| TP 투명 — 색 CPU 소스 8/16 bpp | bit9=1, bit7=1, MS=0: 색 == SRC_FG 면 갱신 안 함 | 12346-12350, 12219-12222 | **구현** — 픽셀 폭으로 비교 vbe.c · virge2d tp_color_cpu · virgemix d16_tp_color_cpu | VRAM 산출 | 정확 계산 가능 |
| TP 투명 — 색 CPU 소스 24 bpp | 같음, 24 bpp | 12349-12350 «can be used for 8- and 16-bit … but not for 24-bit» | **해당 없음** — 우리는 24 bpp 에서 비교하지 않는다(`fmt != 2`) vbe.c | — | 스펙: 24 bpp 에서 동작 정의 없음 |
| TP 는 IDS=1 일 때만 유효 | bit9 with bit7=0 | 12352 «effective only when bit 7 … is set to 1» | **책과 다르게 구현** — 화면 소스 BitBLT 에도 투명 (`§tp-screen-source`). Win98 ViRGE DirectDraw 드라이버가 색 키 BLT 를 VRAM→VRAM · TP=1 · 키=SRC_FG 로 한다 (DH4PK Type V 마젠타) — 실 칩이 안 하면 그 드라이버의 모든 스프라이트가 깨졌을 것 · 86Box 도 같다 · virge2d tp_blt_screen | VRAM 산출 | 책 문장과 소비자가 어긋난 행 |
| ITA 00 바이트 정렬 | bits11-10 | 12357-12370 | **구현** — 줄 끝에서 바이트 경계까지 버림 vbe.c | VRAM 산출 | 정확 계산 가능 (dword 쓰기 전제) |
| ITA 01 워드 정렬 | bits11-10 | 12359, 12366-12368 | **구현** — 남은 위 워드는 다음 줄 시작 vbe.c · virge2d img_c_word | VRAM 산출 | |
| ITA 10 dword 정렬 | bits11-10 | 12360, 12365-12366 | **구현** — vbe.c; 고속 경로 · virge2d img_c_dword | VRAM 산출 | |
| ITA 11 | bits11-10 | 12361 Reserved | **해당 없음** — 우리는 dword 로 처리 | — | |
| FDO 첫 dword 오프셋 | bits13-12 (00/01/10/11 = 0/1/2/3 바이트 건너뜀) | 12380-12384, 6278-6283 | **구현** — CPU 소스 BitBLT 시작에 무장, 첫 데이터 쓰기에서 FDO 바이트 버림 vbe.c · virge2d img_c_fdo1 · img_c_fdo2 · img_c_fdo3 · img_c_fdo2_word · img_m_fdo2 | VRAM 산출 | |
| 256 ROP | bits24-17 | 12388-12398; 부록 A 17030-17227 | **구현** — 진리표 평가 vbe.c · virge2d blt_rop256 | VRAM 산출 | 정확 계산 가능: 부록 A 의 256 개 역폴란드 식을 P=F0/S=CC/D=AA 로 기계 평가한 결과 **256/256 이 ROP 코드와 일치** (스펙 표에 오타 없음) |
| ROP 클래스: S 없는 ROP (채우기·선·폴리곤) | bits24-17 | 12393-12398 | **구현** — 채우기 source=0 vbe.c; 선 · 폴리곤 도 S=0 | VRAM 산출 | S 를 포함한 ROP 를 채우기에 쓰면 스펙 침묵(«can only use») |
| ROP 클래스: P 포함 → 채우기에서 P = PAT_FG 강제 | bits24-17 | 12395-12398, 6540-6543 | **구현** — vbe.c (선) · virge2d fill_rop16 | VRAM 산출 | 폴리곤은 패턴 사용(§8 «폴리곤 패턴» 행의 모순) |
| ROP 클래스: D 만 (예: Dn) | | 6543-6544 | **구현** — vbe.c | VRAM 산출 | |
| XP/YP 방향 (화면→화면 BitBLT) | bit25 XP, bit26 YP | 12400-12406; 표 15-2 6131-6141 | **구현** — x_inc/y_inc vbe.c · virge2d blt_ovl1_xpyp · blt_ovl2_xnyn · blt_ovl3_xnyp · blt_ovl4_xpyn | VRAM 산출 | 겹친 사각형 네 경우(표 15-2) 정확 계산 가능 |
| XP/YP 가 CPU 소스 BitBLT·사각형 채우기에도 적용되나 | bit25/26 | 12400/12404 «(BitBLT)»; 예제 6230·6334·6412·6510·6553 은 XP=YP=0 이고 «must be specified» 목록(6232, 6556)에 방향이 없다; RDEST = 왼쪽 위(12521-12529) | **부분** — 사각형 채우기는 XP/YP 와 무관하게 RDEST = 왼쪽 위에서 오른쪽·아래로 s3d_execute vbe.c (virgeres fill_xy00 · fill_xy10 · fill_xy01; virge2d fill_xy00 은 SILENT 로 남음). CPU 소스(IDS) BitBLT 는 여전히 방향을 적용 → XP=YP=0 이면 RDEST 에서 왼쪽·위로 뻗는다 — 보류/모호: 책이 CPU 소스의 데이터 순서를 정하지 않는다(virgeres img_xy00 · mono_xy00 SILENT) | VRAM 산출 | 채우기: 12505-12530 «upper left hand corner of the filled rectangle».  CPU 소스: 예제가 XP=YP=0 이고 «must be specified» 에서 방향을 뺄 뿐 명시 문장은 없다. 실 드라이버가 XP=YP=1 을 쓰면 영향 없음 |
| 2D COMMAND 0000 BitBLT | bits30-27 | 12409 | **구현** — vbe.c | VRAM 산출 | |
| 2D COMMAND 0010 Rectangle Fill | bits30-27 | 12411, §15.4.4.2 6538-6560 | **구현** — vbe.c · virge2d fill_rop16 · de0_fill | VRAM 산출 | MP 가 0 이어도 우리는 PAT_FG 강제(스펙 12337 «must be set to 1» — MP=0 은 판정 불가) |
| 2D COMMAND 0011 Line Draw | bits30-27 | 12412, §15.4.4.3 6571-6725 | **구현** — vbe.c · virge2d line_diag45 · line_horiz_lr · line_horiz_rl · line_vert | VRAM 산출 | §7 |
| 2D COMMAND 0101 Polygon Fill | bits30-27 | 12414, §15.4.4.4 6736-6828 | **구현** — vbe.c · virge2d poly_rect | VRAM 산출 | §8 |
| 2D COMMAND 예약값 (0001,0100,0110-1110) | bits30-27 | 12410-12423 | **해당 없음** — 우리는 무시 vbe.c | — | |
| 23D 선택 | bit31 | 12429-12431 | **해당 없음** (2D 주소에서 bit31=1 은 정의 없음) — 우리는 bit31 을 보지 않는다 | — | |
| 예약 bits16-14 | | 12386 | **해당 없음** | — | |

### 6. 이미지 전송 (호스트→화면) — 6 가지 BitBLT 경우 (§15.4.4.1)

| 기능 | 레지스터 (MMIO 오프셋 · 비트/값) | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| 색 패턴 · 화면 소스 | MP=0, IDS=0 | 6098-6100, 6182-6210 | **구현** — vbe.c · virge2d pat_color | VRAM 산출 | 정확 계산 가능 (패턴 원점 제외) |
| 색 패턴 · CPU 색 소스 | MP=0, IDS=1, MS=0 | 6212-6303 | **구현** — vbe.c (FDO 1027-1036) · virge2d img_c_* | VRAM 산출 | |
| 색 패턴 · CPU 모노 소스 | MP=0, IDS=1, MS=1 | 6312-6347 | **구현** — vbe.c (FDO 1027-1036) · virge2d img_m_* | VRAM 산출 | 이미지 dword 안의 비트 순서는 스펙 침묵(86Box) |
| 모노 패턴 · 화면 소스 | MP=1, IDS=0 | 6357-6385 | **구현** — vbe.c · virge2d pat_mono · pat_mono_pdx | VRAM 산출 | 예제 6370-6371 은 두 줄 다 «MONO PATTERN 0» (둘째는 1 의 오타) |
| 모노 패턴 · CPU 색 소스 | MP=1, IDS=1, MS=0 | 6395-6481 | **구현** — vbe.c | VRAM 산출 | ★스펙 예제 6412 의 CMD_SET 하위 바이트 «0010 00S0» 는 IDS(bit7)가 0 — 색 패턴 판 6230 «1010 00S0» 과 모순(오타). 6398 «identical to Color Pattern Case 1» 도 Case 2 의 오기 |
| 모노 패턴 · CPU 모노 소스 | MP=1, IDS=1, MS=1 | 6491-6527 | **구현** — vbe.c · virge2d mono_cpu_opaque · mono_cpu_tp | VRAM 산출 | |
| 24 bpp CPU 색 픽셀이 dword 경계를 넘음 | IDS=1, fmt=24 | 12363 (dword 전송) | **구현** — `data_left` 이월 vbe.c · virgemix d24_img_color | VRAM 산출 | 픽셀 패킹 순서(LE 연속 바이트)는 스펙 침묵이지만 다른 해석이 거의 없다 |
| 전송 dword 수 = int[(W·H·bpp)+31]/32 | — | 6284-6285, 6455-6457 | **구현** (계량은 비트 카운트) vbe.c | VRAM 산출 | 이 공식은 줄 패딩이 없는 경우만 맞는다(ITA 와 같이 쓰면 줄마다 패딩) — 스펙 내부 긴장 |
| 32 KB 포트 주소 무관 | 0x0000-0x7FFF 어느 주소든 | 6286-6288 | **구현** — 오프셋을 보지 않는다 vbe.c | VRAM 산출 | |
| 명령 끝 뒤 남는 이미지 데이터 | — | 스펙 침묵 | **해당 없음** — h==0 이면 버림 vbe.c | VRAM 산출 | |

### 7. 2D 선 그리기 (§15.4.4.3 · §19.3 A96C-A97C)

| 기능 | 레지스터 (MMIO 오프셋 · 비트/값) | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| LXEND0_END1 | A96C: 15-0 END1, 31-16 END0 (상위 5 비트 부호=0) | 12544-12579; 6656-6694 | **구현** — 저장 vbe.c, 사용 · virgerb MMA96C | VRAM 산출 · 되읽기 | 6657 «MMA96C_31-0» 은 31-16 의 오타 |
| LdX | A970 S11.20 = −(ΔX<<20)/ΔY | 12590-12607; 6629-6631 | **구현** — vbe.c | VRAM 산출 | |
| LXSTART | A974 S11.20; X-major ± 반 픽셀 보정 | 12611-12635; 6633-6638 | **구현** — vbe.c | VRAM 산출 | §15 와 §19 공식 일치 (보정은 게스트가 계산) |
| LYSTART | A978 10-0 (가장 큰 y) | 12646-12664; 6640-6643 | **구현** — vbe.c | VRAM 산출 | |
| LYCNT | A97C 10-0 = abs(Δy)+1, bit31 DIR (1=왼→오) | 12668-12689; 6645-6649 | **구현** — vbe.c · virge2d line_horiz_lr · line_horiz_rl | VRAM 산출 | |
| 아래→위 그리기 | — | 6582-6589, 12571 | **구현** — 줄마다 y-- vbe.c · virge2d line_vert | VRAM 산출 | |
| 수평선 (LdX=0 → END0/END1 로 그림) | | 6692-6694 | **구현** — vbe.c · virge2d line_horiz_lr · line_horiz_rl | VRAM 산출 | 정확 판정 가능 |
| 마지막 픽셀 생략 (폴리라인) | END0/END1 ±1 | 6651-6688, 12571-12579 | **구현** — END0/END1 로 첫·끝 줄을 자른다 vbe.c | VRAM 산출 | |
| 선 색 = PAT_FG, ROP 는 S 없는 것만 | A8F4 | 6573-6577, 12137-12138 | **구현** — vbe.c | VRAM 산출 | |
| 선 클리핑 | A8DC/A8E0, HC | 11939-11997 | **구현** — vbe.c | VRAM 산출 | |
| 선 래스터화(어느 픽셀이 켜지나) | | DDA 공식만(6629-6635), 스캔라인 안의 X-major 픽셀 범위 규칙 없음 | **구현** — Y-major·수평·수직은 스펙대로; X-major 스팬 끝점은 86Box `s3_virge_bitblt` LINE 규칙 vbe.c · virge2d line_diag45 | VRAM 산출 | ★스펙 침묵: X-major 한 줄 안의 픽셀 구간 끝점(누산기 정수부 반올림/절삭) 규칙이 없다 — Y-major·수평·수직선만 정확 판정 가능 |

### 8. 2D 폴리곤 채우기 (§15.4.4.4 · §19.3 AD68-AD7C)

| 기능 | 레지스터 (MMIO 오프셋 · 비트/값) | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| PRdX | AD68 S11.20 | 12700-12717; 6759-6761 | **구현** — 저장 vbe.c, 사용, · virgerb MMAD68 | VRAM 산출 · 되읽기 | |
| PRXSTART | AD6C S11.20 | 12721-12744; 6763-6767 | **구현** — vbe.c | VRAM 산출 | ★모순: §15 6763 «+ (X DELTA/2) + (1<<19)» vs §19 12734 «− (RIGHT EDGE X DELTA/2) + (1<<19)» (부호 반대 — 게스트가 계산하는 식). 12742 «programmed in MMA970» 은 복사 오기 |
| PLdX | AD70 S11.20 | 12755-12772 | **구현** — vbe.c | VRAM 산출 | |
| PLXSTART | AD74 S11.20 | 12776-12799 | **구현** — vbe.c | VRAM 산출 | 12789 도 «−» (§15 6763 과 모순) |
| PYSTART | AD78 10-0 (가장 큰 y, 폴리곤당 1 회) | 12810-12829 | **구현** — 사다리꼴마다 이어 내려간다 vbe.c | VRAM 산출 | ★모순: 6784 «programmed in MMA978» vs 6811 «MMAD78» |
| PYCNT | AD7C 10-0 줄 수, bit28 URE, bit29 ULE | 12833-12876; 6787-6790, 6813 | **구현** — vbe.c · virge2d poly_rect | VRAM 산출 | ★모순: 6789 «programmed in MMAD78_10-0» vs 6813·12833 «MMAD7C» |
| 엣지 갱신 선택 (URE/ULE) | AD7C bits28/29 | 6746-6749, 6796-6801, 12848-12856 | **구현** — vbe.c (엣지 누산기는 사다리꼴 사이에 유지) | VRAM 산출 | |
| 폴리곤 패턴 (색/모노 패턴 사용) | MP, AC패턴 | 6740-6742 «pattern … taken from the appropriate color or mono pattern registers» | **구현** — 6740-6742 쪽을 따름: `pattern_data[(y&7)*8+(x&7)]` vbe.c | VRAM 산출 | ★모순: 6740-6742 (폴리곤은 패턴 사용) vs 12393-12398 (채우기·선·폴리곤은 PAT_FG 강제) vs 12137-12138 (PAT_FG 는 폴리곤 «regardless of any pattern») |
| 아래→위 사다리꼴 진행 | | 6792-6801 | **구현** — vbe.c | VRAM 산출 | |
| 스팬 경계 픽셀 규칙 | | 6746-6747 «Drawing of the overlapping pixels is handled automatically» | **구현** — 왼·오른 끝 둘 다 포함(86Box POLY 규칙) vbe.c · virge2d poly_rect | VRAM 산출 | ★스펙 침묵: 왼/오른 끝 포함 규칙 없음 |

### 9. 3D 공통 레지스터 (§19.4, B0xx/B4xx)

> 0xB000-0xBFFF 쓰기는 저장되고(vbe.c) 그대로 되읽힌다(1630). 같은 니모닉의 B0D4-B100 ↔ B4D4-B500 은 거울(1452-1454). 해석·실행은 `s3d_3d.c` 의 `decode_common` 482-505 와 두 실행 함수(G2). 3D 선(B0xx 열)을 판정하는 스위트 행은 없다 — virge3d 는 삼각형만 본다.

| 기능 | 레지스터 (MMIO 오프셋 · 비트/값) | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| Z_BASE | B0D4/B4D4 bits21-3 | 12891-12911; 18216 | **구현** — s3d_3d.c · virgerb MMB4D4 · virge3d zcmp*_z0000 | VRAM 산출(Z 버퍼 내용) · 되읽기 | |
| DEST_BASE (3D) | B0D8/B4D8 | 12915-12936 | **구현** — s3d_3d.c · virge3d gour_rect16 · gour_rect24 | VRAM 산출 | 12930 «for 2D drawing operations» 복사 오기 |
| CLIP_L_R (3D) | B0DC/B4DC: 10-0 R, 26-16 L | 12946-12969 | **구현** — §19 배치 s3d_3d.c · virge3d clip3d_left · clip3d_right | VRAM 산출 | ★B.4 18225-18227 은 반대 배치(2D 와 같은 모순) |
| CLIP_T_B (3D) | B0E0/B4E0 | 12973-13005 | **구현** — s3d_3d.c · virge3d clip3d_top · clip3d_bottom · clip3d_hc0 | VRAM 산출 | |
| DEST_SRC_STR (3D) | B0E4/B4E4: 11-0 = 평면 텍스처 stride(삼각형만), 27-16 dest | 13009-13032 | **구현** — dest s3d_3d.c; 평면 텍스처 줄 간격, (D6, 0 이면 2^s) | VRAM 산출 | 밉맵 텍스처의 stride/배치는 스펙 침묵(86Box: 큰 레벨부터 연속) |
| Z_STRIDE | B0E8/B4E8 bits11-3 | 13036-13063 | **구현** — s3d_3d.c | VRAM 산출 | Z 는 항상 16 bpp (13052) |
| TEX_BASE | B4EC bits21-3 | 13067-13087 | **구현** — s3d_3d.c · virge3d tex8888_d16 | VRAM 산출 | |
| TEX_BDR_CLR | B4F0 (텍스처 형식과 같은 형식) | 13091-13128, 7254-7257 | **구현** — s3d_3d.c · virge3d tex_border | VRAM 산출 | DX 모드(MMB508_31=1)에서는 무의미 → 감싸기 강제 663 (델타 2004-2007) |
| FOG_CLR | B0F4/B4F4 RGB888 | 13132-13153, 7270-7272 | **구현** — s3d_3d.c · virge3d fog_a80 SILENT | VRAM 산출 | 13134 «B0F4H (3D Triangle)» 는 B4F4 의 오기(표 19-1 11788) |
| COLOR0 / COLOR1 (Blend4 양 끝) | B4F8 / B4FC RGB888 | 13164-13208, 7220-7222 | **구현** — s3d_3d.c · virge3d blend4_lo0 SILENT | VRAM 산출 | B.4 18274 COLOR1 필드명 «Data 1-3» vs §19 «Blue/Green/Red» — 표기 차이 |

### 10. CMD_SET (3D: B100/B500) — 필드·값별

| 기능 | 레지스터 (MMIO 오프셋 · 비트/값) | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| AE (3D 선: B17C / 삼각형: B57C 에서 실행) | bit0 | 13230-13243 | **구현** — s3d_3d.c, vbe.c · virge3d tri_ae_nop · tri_ae_repeat · tri_ycnt0_ae | VRAM 산출 | |
| HC | bit1 | 13245-13250 | **구현** — s3d_3d.c · virge3d clip3d_hc0 | VRAM 산출 | |
| DEST FORMAT 000 8 bpp 팔레트 | bits4-2 | 13252-13253 | **부분** — 팔레트 텍스처(110) 의 인덱스만 쓴다 s3d_3d.c; 고러드·다른 텍스처는 색을 쓰지 않는다(86Box «Not implemented», Z 는 갱신) · virge3d texpal8_d8 · gour_rect8 SILENT | VRAM 산출 | 8 bpp 대상에 고러드 색을 어떻게 쓰는지 스펙 침묵 |
| DEST FORMAT 001 16 bpp ZRGB1555 | bits4-2 | 13254 | **구현** — s3d_3d.c · virge3d gour_rect16 · gour_rect16_g | VRAM 산출 | 2D 는 «1555 or 565»(12298), 3D 는 ZRGB1555 만 — MUX 의 bit15 플래그(7024) 때문. 디더는 86Box(스펙 침묵) |
| DEST FORMAT 010 24 bpp | bits4-2 | 13255 | **구현** — s3d_3d.c · virge3d gour_rect24 · tex8888_d24 | VRAM 산출 | |
| TEX CLR 000 ARGB8888 | bits7-5 | 13260; 7093 | **구현** — s3d_3d.c · virge3d tex8888_d16 · tex8888_d24 | VRAM 산출 | |
| TEX CLR 001 ARGB4444 | bits7-5 | 13261; 7094 | **구현** — s3d_3d.c · virge3d tex4444_d16 (하위 비트 tex4444_lsb SILENT) | VRAM 산출 | 4→8 비트 확장 규칙 스펙 침묵(86Box) |
| TEX CLR 010 ARGB1555 | bits7-5 | 13262; 7095 | **구현** — s3d_3d.c · virge3d tex1555_d16 | VRAM 산출 | 확장 규칙 스펙 침묵(86Box) |
| TEX CLR 011 Alpha4/Blend4 (8 bpp) | bits7-5 | 13263; 7216-7226 | **구현** — s3d_3d.c | VRAM 산출 | ★스펙 침묵: 어느 니블이 알파인지 없음 — 우리 선택(상위 = 알파) |
| TEX CLR 100 Blend4 하위 니블 | bits7-5 | 13264; 7215-7222 | **구현** — s3d_3d.c · virge3d blend4_lo0 SILENT | VRAM 산출 | ★스펙 침묵: 4 비트 계수의 가중치 — 우리 선택 n/15 |
| TEX CLR 101 Blend4 상위 니블 | bits7-5 | 13265 | **구현** — s3d_3d.c | VRAM 산출 | 위와 같음 |
| TEX CLR 110 8 bpp 팔레트 | bits7-5 | 13266; 7207-7210 | **구현** — s3d_3d.c · virge3d texpal8_d8 | VRAM 산출 | 1TPP/M1TPP + decal 에서만 정의(13294-13296) |
| TEX CLR 111 YU/YV | bits7-5 | 13267; 13290 | **구현** — 텍셀 2 바이트, s3d_3d.c | VRAM 산출 | YUV→RGB 계수 스펙 침묵 — 우리 선택 BT.601 |
| MIPMAP LEVEL SIZE s (2^s, s≤9) | bits11-8 | 13277-13282; 7148-7152 | **구현** — s3d_3d.c (9 로 묶음, D10), | VRAM 산출 | ★스펙 침묵: 밉맵 레벨들의 메모리 배치(86Box). ★모순: 13279 «s = log2 크기» vs 13662-13663·13806 «s is the number of mipmap levels programmed in MMB500_11-8» |
| TEX FLTR 000 M1TPP | bits14-12 | 13285; 7156, 7173 | **구현** — 레벨 D 최근접 s3d_3d.c · virge3d fltr_m1tpp SILENT | VRAM 산출 | «nearest» 의 반올림/절삭 스펙 침묵 |
| TEX FLTR 001 M2TPP | bits14-12 | 13286; 7174-7175 | **구현** — 레벨 D·D+1 사이 보간 s3d_3d.c (D4) | VRAM 산출 | 가중치 스펙 침묵(우리 선택: D 소수 상위 8 비트) |
| TEX FLTR 010 M4TPP | bits14-12 | 13287; 7175 | **구현** — 레벨 D 쌍선형 s3d_3d.c | VRAM 산출 | ★7158 «MIP_LINEAR» 이름 vs 7175 «texels 1,2,3,4 interpolated» (같은 레벨 쌍선형) — 이름과 설명이 OpenGL 명명과 엇갈린다 |
| TEX FLTR 011 M8TPP | bits14-12 | 13288; 7166-7171 | **구현** — 쌍선형 + 레벨간 보간 s3d_3d.c | VRAM 산출 | 가중치 스펙 침묵 |
| TEX FLTR 100 1TPP | bits14-12 | 13289; 7173 | **구현** — 평면 최근접 s3d_3d.c · virge3d tex8888_d16 · texpal8_d8 | VRAM 산출 | |
| TEX FLTR 101 V2TPP (YUV 전용) | bits14-12 | 13290; 7175-7176 | **구현** — /DX 정정: Fast Bilinear(델타 1975-1980, 2287) → 한 레벨 쌍선형 s3d_3d.c · virge3d fltr_fastbil SILENT | VRAM 산출 | DB019-B 의 V2TPP 는 /DX 에 없다(부 DX) |
| TEX FLTR 110 4TPP | bits14-12 | 13291; 7162 | **구현** — 평면 쌍선형 s3d_3d.c · virge3d fltr_4tpp SILENT | VRAM 산출 | |
| TEX FLTR 111 | bits14-12 | 13292 «Reserved» | **해당 없음** — 86Box 처럼 평면 쌍선형 s3d_3d.c | — | ★모순: §15 7162-7163 은 «110 = 4TPP» 와 «110 = Reserved» 를 둘 다 적는다(111 누락) |
| TB 00 Complex reflection (가산, 최대 1) | bits16-15 | 13299; 7240, 7245-7246 | **구현** — 더하고 포화 s3d_3d.c · virge3d lit_complex_ext | VRAM 산출 | 정규화 0..1 가산·포화 — 8 비트 반올림 스펙 침묵 |
| TB 01 Modulate (곱) | bits16-15 | 13300; 7248-7249 | **구현** — a·b >> 8 s3d_3d.c · virge3d lit_modulate_ext | VRAM 산출 | 곱의 반올림 스펙 침묵(86Box) |
| TB 10 Decal (텍셀로 대체) | bits16-15 | 13301; 7251-7252 | **구현** — s3d_3d.c · virge3d tex_lit_decal | VRAM 산출 | 정확 판정 가능(1TPP·FE=0·ABC=0x 에서) |
| TB 11 | bits16-15 | 13302 Reserved | **해당 없음** — 그리지 않음 s3d_3d.c | — | |
| FE 포그 | bit17 | 13304-13310; §15.4.8.4 7268-7274 | **구현** — (c·a + fog·(255−a))/255, 소스 알파 s3d_3d.c · virge3d fog_a80 SILENT | VRAM 산출 | ★스펙 침묵: 알파=0/255 가 어느 쪽(픽셀/포그색)인지와 보간식이 없다(86Box). ★모순: 13308 «not available for Gouraud shaded triangles» vs 6841-6842 «fogging … of both 3D lines and 3D triangles» — 우리는 고러드에도 적용(86Box) |
| ABC 00 / 01 = 블렌딩 없음 | bits19-18 | 13313-13314 | **구현** — bit19=0 이면 블렌드 생략 s3d_3d.c | VRAM 산출 | |
| ABC 10 텍스처 알파 | bits19-18 | 13315; 7280-7282 | **구현** — s3d_3d.c · virge3d alpha_tex80 SILENT | VRAM 산출 | ★스펙 침묵: 블렌드 식(a·S+(1−a)·D?)·반올림. 7285 «smaller alpha → destination dominates» 만 — 우리는 86Box 식 |
| ABC 11 소스 알파 | bits19-18 | 13316; 7282-7283 | **구현** — 모든 조명 모드에서 텍스처 전 알파 s3d_3d.c (D7), · virge3d alpha_src80 SILENT | VRAM 산출 | FE=1 과 동시 금지(7273-7274) — 우리는 막지 않는다(게스트 제약) |
| ZB COMP 000 never | bits22-20 | 13319; 6986 | **구현** — «never passes» s3d_3d.c (D1) · virge3d zcmp0_z0000 SILENT | VRAM 산출 · Z 버퍼 | ★모순: 6986/13319 «never passes» vs 6979-6980 «Z 활성 조건 = 22-20 ≠ 000» · 7002-7003 «never pass → z-buffering effectively disabled» |
| ZB COMP 001 Zs > Zzb | bits22-20 | 13320; 6987 | **구현** — s3d_3d.c · virge3d zcmp1_z0000 · zcmp1_zFFFF | VRAM 산출 | |
| ZB COMP 010 Zs = Zzb | bits22-20 | 13321; 6988 | **구현** — s3d_3d.c · virge3d zcmp2_* | VRAM 산출 | |
| ZB COMP 011 Zs ≥ Zzb | bits22-20 | 13322; 6989 | **구현** — s3d_3d.c · virge3d zcmp3_* | VRAM 산출 | |
| ZB COMP 100 Zs < Zzb | bits22-20 | 13323; 6990 | **구현** — s3d_3d.c · virge3d zcmp4_* | VRAM 산출 | |
| ZB COMP 101 Zs ≠ Zzb | bits22-20 | 13324; 6991 | **구현** — s3d_3d.c · virge3d zcmp5_* | VRAM 산출 | |
| ZB COMP 110 Zs ≤ Zzb | bits22-20 | 13325; 6992 | **구현** — s3d_3d.c · virge3d zcmp6_* | VRAM 산출 | ★모순: 6995-6996 «110 means … only if its source z value is less than» (<) vs 표 «≤» — Zs ≠ Zzb 에서는 같은 답 |
| ZB COMP 111 always | bits22-20 | 13326; 6993 | **구현** — s3d_3d.c · virge3d zcmp7_* | VRAM 산출 | |
| ZUP Z 갱신 | bit23 | 13336-13338; 6997-6999 | **구현** — s3d_3d.c · virge3d zup0_always · zup0_cmp4 | VRAM 산출(Z 버퍼 되읽기) | S16.15 → 16 비트 저장값은 스펙 침묵(z_store SILENT) |
| Z 비교가 색 연산보다 먼저 | — | 7001-7003 | **구현** — Z 실패면 색 계산 전에 돌아간다 s3d_3d.c | VRAM 산출 | |
| ZB MODE 00 정상 | bits25-24 | 13341; 6978-6984 | **구현** — s3d_3d.c | VRAM 산출 | |
| ZB MODE 01 MUX Z 패스 | bits25-24 | 13342; 7034-7042 | **구현** — s3d_3d.c bpp 아니면 «Z 없음» (D2) · virge3d mux_zpass | VRAM 산출 | dest 16 bpp·ABC=0x 전용(7022-7025), bit15 = Z 표지. 15 비트 Z = Zs 상위 15 비트(우리 선택) |
| ZB MODE 10 MUX 그리기 패스 | bits25-24 | 13343; 7044-7050 | **구현** — s3d_3d.c · virge3d mux_draw | VRAM 산출 | «If they are equal» (7047) — 정확 판정 가능 |
| ZB MODE 11 Z 없음 | bits25-24 | 13344 | **구현** — Z 비교·쓰기 둘 다 생략 s3d_3d.c · virge3d zmode11_off (zmode11_zbuf SILENT) | VRAM 산출 | |
| TWE 텍스처 감싸기 | bit26 | 13346-13350; 7254-7257 | **구현** — 감싸기 = 2^level 주기, 끄면 [0,1) 밖 모두 테두리색 s3d_3d.c (D5) · virge3d tex_border | VRAM 산출 | ★스펙 침묵: 감싸기 주기(2^s?) 와 «텍스처 밖» 판정 경계 |
| 3D CMD 0000 Gouraud 삼각형 | bits30-27 | 13353 | **구현** — s3d_3d.c · virge3d gour_rect16 · gour_rtri16 · gour_split16 | VRAM 산출 | |
| 3D CMD 0001 Lit 텍스처 삼각형 | bits30-27 | 13354 | **구현** — s3d_3d.c · virge3d tex_lit_decal · lit_modulate_ext · lit_complex_ext | VRAM 산출 | /DX 모드(MMB508_31=1) 에서는 예약 → 무그림 647-648 (델타) |
| 3D CMD 0010 Unlit 텍스처 삼각형 | bits30-27 | 13355 | **구현** — s3d_3d.c · virge3d tex8888_d16 · tex1555_d16 · tex4444_d16 | VRAM 산출 | /DX 모드에서는 예약(위와 같음) |
| 3D CMD 0101 Lit + 원근 | bits30-27 | 13358; 6969-6973 | **구현** — s3d_3d.c | VRAM 산출 | 이 명령만 따로 보는 스위트 행은 없다(원근은 0110 으로 판정) |
| 3D CMD 0110 Unlit + 원근 | bits30-27 | 13359 | **구현** — s3d_3d.c · virge3d tex_persp · dx_tex_persp | VRAM 산출 | |
| 3D CMD 1000 3D 선 | bits30-27 | 13361; §15.4.5.1 6848-6859 | **구현** — s3d_3d.c, 트리거 vbe.c | VRAM 산출 | 86Box 에 없는 기능 — 스팬은 2D 선 규칙, 속성은 화소마다 한 번(우리 선택). 스위트 행 없음 |
| 3D CMD 1111 NOP | bits30-27 | 13368-13371 | **구현** — s3d_3d.c · virge3d tri_nop · tri_ae_nop | VRAM 산출 | |
| 3D CMD 예약 (0011,0100,0111,1001-1110) | bits30-27 | 13356-13367 | **해당 없음** — 무시 s3d_3d.c | — | |
| 23D = 1 | bit31 | 13373-13375 | **해당 없음** — bit31 을 보지 않는다; 3D 주소에서 23D=0 의 동작은 정의 없음(2D 표 «23D 선택» 행과 같다) | — | |

### 11. 3D 선 파라미터 (B144-B17C)

> 스위트 행 없음 — virge3d 는 삼각형만 판정한다.

| 기능 | 레지스터 (MMIO 오프셋 · 비트/값) | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| 3dGdY_dBdY | B144 B/G 델타 S8.7 | 13386-13403; 18308 | **구현** — s3d_3d.c | VRAM 산출 | |
| 3dAdY_dRdY | B148 R/A 델타 S8.7 | 13407-13424 | **구현** — s3d_3d.c | VRAM 산출 | |
| 3GS_BS | B14C B/G 시작 S8.7 (S=0) | 13435-13454 | **구현** — s3d_3d.c | VRAM 산출 | |
| 3AS_RS | B150 R/A 시작 | 13458-13477 | **구현** — s3d_3d.c | VRAM 산출 | |
| 3dZ | B158 Z 델타 S16.15 | 13488-13501 | **구현** — s3d_3d.c | VRAM 산출 | 7475-7476: B150 과 B158 사이에 한 dword 구멍 |
| 3ZSTART | B15C Z 시작 S16.15 | 13505-13519 | **구현** — s3d_3d.c | VRAM 산출 | ★스펙 침묵: S16.15 → 16 비트 Z 버퍼 값 변환 — 86Box 처럼 bits 30-15 |
| 3XEND0_END1 | B16C | 13530-13551 | **구현** — s3d_3d.c | VRAM 산출 | |
| 3dX | B170 S11.20 | 13555-13568 | **구현** — s3d_3d.c | VRAM 산출 | |
| 3XSTART | B174 S11.20 | 13579-13593 | **구현** — s3d_3d.c | VRAM 산출 | |
| 3YSTART | B178 10-0 | 13597-13615 | **구현** — s3d_3d.c | VRAM 산출 | |
| 3YCNT | B17C 10-0, bit31 DIR | 13626-13645 | **구현** — s3d_3d.c, 트리거 | VRAM 산출 | 13628 «Offset: AB1CH» 오기(B17C) |
| 3D 선 색 누산 (S8.7 → 8 비트) | | 6856-6859 | **구현** — >> 7 · 0-255 포화 s3d_3d.c | VRAM 산출 | ★스펙 침묵: 정수부 절삭/반올림(86Box) |

### 12. 3D 삼각형 셋업 · 고러드 · 텍스처 좌표 (B504-B57C, §15.4.5.2)

| 기능 | 레지스터 (MMIO 오프셋 · 비트/값) | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| TBV | B504 19-0, (4+s).(16−s) | 13649-13667 | **구현** — s3d_3d.c | VRAM 산출 | U/V 공통 오프셋(6966-6967). B504_31-22 는 /DX L0 (646) |
| TBU | B508 19-0 | 13678-13696 | **구현** — s3d_3d.c | VRAM 산출 | B508_31-29 는 /DX 모드·logD (644-645) |
| TdWdX | B50C S12.19 | 13700-13716 | **구현** — s3d_3d.c | VRAM 산출 | |
| TdWdY | B510 S12.19 | 13727-13743 | **구현** — s3d_3d.c | VRAM 산출 | |
| TWS | B514 S12.19 | 13747-13763 | **구현** — s3d_3d.c · virge3d tex_persp | VRAM 산출 | ★스펙 침묵: 원근 보정 식(U/W 나눗셈의 정밀도) — 86Box |
| TdDdX | B518 S4.27 | 13774-13788 | **구현** — s3d_3d.c | VRAM 산출 | |
| TdVdX | B51C 원근: S(4+s).(27−s), 비원근: S12.8.11 | 13792-13809 | **구현** — s3d_3d.c | VRAM 산출 | «8 filter bits» = 쌍선형 가중치 비트 수(가중식은 침묵) |
| TdUdX | B520 | 13820-13837 | **구현** — s3d_3d.c | VRAM 산출 | |
| TdDdY | B524 S4.27 | 13841-13855 | **구현** — s3d_3d.c | VRAM 산출 | |
| TdVdY | B528 | 13866-13883 | **구현** — s3d_3d.c | VRAM 산출 | |
| TdUdY | B52C | 13887-13904 | **구현** — s3d_3d.c | VRAM 산출 | |
| TDS | B530 S4.27 (정수부 = 밉맵 레벨, 소수부 = 레벨간 보간) | 13915-13928; 7150-7152 | **구현** — s3d_3d.c | VRAM 산출 | |
| TVS | B534 | 13932-13951 | **구현** — s3d_3d.c | VRAM 산출 | |
| TUS | B538 | 13962-13981 | **구현** — s3d_3d.c | VRAM 산출 | |
| TdGdX_dBdX | B53C S8.7 | 13986-14005 | **구현** — s3d_3d.c | VRAM 산출 | |
| TdAdX_dRdX | B540 S8.7 | 14016-14035 | **구현** — s3d_3d.c | VRAM 산출 | |
| TdGdY_dBdY | B544 S8.7 | 14039-14058 | **구현** — s3d_3d.c | VRAM 산출 | |
| TdAdY_dRdY | B548 S8.7 | 14069-14088 | **구현** — s3d_3d.c | VRAM 산출 | |
| TGS_BS | B54C S8.7 | 14092-14111 | **구현** — s3d_3d.c · virge3d gour_rect16_g | VRAM 산출 | |
| TAS_RS | B550 S8.7 | 14122-14141 | **구현** — s3d_3d.c · virge3d gour_rect16 | VRAM 산출 | |
| TdZdX | B554 S16.15 | 14145-14159 | **구현** — s3d_3d.c | VRAM 산출 | |
| TdZdY | B558 S16.15 | 14170-14184 | **구현** — s3d_3d.c | VRAM 산출 | |
| TZS | B55C S16.15 | 14188-14204 | **구현** — s3d_3d.c · virge3d zcmp*_* | VRAM 산출 | |
| TdXdY12 | B560 S11.20 | 14215-14231 | **구현** — s3d_3d.c | VRAM 산출 | |
| TXEND12 | B564 S11.20 | 14235-14251 | **구현** — s3d_3d.c | VRAM 산출 | |
| TdXdY01 | B568 S11.20 | 14262-14278 | **구현** — s3d_3d.c | VRAM 산출 | |
| TXEND01 | B56C S11.20 | 14282-14298 | **구현** — s3d_3d.c | VRAM 산출 | |
| TdXdY02 | B570 S11.20 | 14309-14325 | **구현** — s3d_3d.c | VRAM 산출 | |
| TXS | B574 S11.20 | 14329-14343 | **구현** — s3d_3d.c | VRAM 산출 | |
| TYS | B578 10-0 | 14354-14367 | **구현** — s3d_3d.c | VRAM 산출 | |
| TY01_Y12 | B57C: 10-0 cnt12, 26-16 cnt01, bit31 L/R (1=왼→오) | 14371-14416; 6869-6876 | **구현** — s3d_3d.c (bit31 = 1 왼→오, 14411) · virge3d gour_split16 · gour_rtri16 | VRAM 산출 | ★모순: B.4 18437 필드명 «Render the triangle from right to left» vs 14411-14412 «1 = left to right». 6874/6876 «MMB517C»/«MMB51C» 는 B57C 의 오기 |
| 둘 다 0 이면 그리지 않음 | B57C cnt12=cnt01=0 | 14386-14388, 14396-14398 | **구현** — 두 사다리꼴 모두 0 줄 s3d_3d.c · virge3d tri_ycnt0 · tri_ycnt0_ae | VRAM 산출 | 정확 판정 가능(VRAM 불변) |
| 삼각형 스캔 범위 | | 6869-6871 «first scan line at or above the starting vertex … last at or below the ending vertex» | **구현** — Y 는 TYS 부터 cnt01+cnt12 줄 아래로 s3d_3d.c; X 스팬 포함 규칙은 86Box 559-570 · virge3d gour_rect16 (코어만 판정) | VRAM 산출 | Y 범위는 문장이 있으나 Y 시작은 정수(14365) — X 스팬 포함 규칙은 ★스펙 침묵 |
| 고러드 보간 (S8.7 누산 → 출력색) | | 6856-6859, 13399 | **구현** — 화소 전 단계, >>7 포화, 16 bpp 디더 (전부 86Box) · virge3d gour_grad SILENT | VRAM 산출 | ★스펙 침묵: 픽셀 중심 샘플 위치·절삭·dest 형식으로의 디더/절삭 |
| 화면 원점·축 | | 6864-6867 | **구현** — 주소 = base + y·stride + x·bpp, y 감소 s3d_3d.c | VRAM 산출 | |

### 13. 3D 픽셀 색 생성 파이프라인 (§15.4.8)

| 기능 | 레지스터 (MMIO 오프셋 · 비트/값) | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| 단계 순서 Filter→Generate→Light→Fog→Alpha | CMD_SET | 7053-7082, 그림 15-7 7102-7139 | **구현** — `plot`: Z → `pixel_colour`(필터·생성 → 조명) → 포그 → 알파 → 쓰기 (s3d_3d.c) | VRAM 산출 | |
| 텍셀 주소 = 정수 U/V | TEX_BASE, 평면 stride(B4E4 11-0) | 7087-7090, 13020-13023 | **구현** — s3d_3d.c (D6) | VRAM 산출 | 평면(비밉맵)·1TPP·decal 이면 주소 계산이 거의 정확(«nearest» 반올림만 침묵). virge3d 는 균일 텍스처라 주소를 판정하지 않는다 |
| Blend4 생성 (COLOR0↔COLOR1 보간) | B4F8/B4FC | 7213-7231 | **구현** — 필터 뒤 생성 s3d_3d.c (D3) · virge3d blend4_lo0 SILENT | VRAM 산출 | 가중치 스펙 침묵. 계수 0 / 15 에서의 끝값(COLOR0/COLOR1)조차 어느 쪽이 0 인지 침묵 — 우리 선택 n=0 → COLOR0 |
| 텍스처 테두리색 (감싸기 끔) | B4F0, bit26=0 | 7254-7257, 13096-13098 | **구현** — s3d_3d.c (D5) · virge3d tex_border | VRAM 산출 | |
| 팔레트 텍스처 제약 | 110 + M1TPP/1TPP + decal | 7207-7210, 13294-13296 | **구현** — 팔레트면 포그·알파 생략, 8 bpp 대상에 인덱스 s3d_3d.c · virge3d texpal8_d8 | VRAM 산출 | 다른 필터/조명과의 조합은 게스트 제약 — 우리는 막지 않는다(동작 스펙 침묵) |

### 요약

남은 **부분** 7 행 · **보류** 1 행: SR9 b7(저장만) · MM8504 상태 비트(FIFO OVF · HD/CD DON · LPB) · MM850C b0(엔진 허용 효과) · 명령 DMA(CD DON 안 세움 — 보류/모호) · 패턴 RAM 좁은 쓰기 · XP/YP 를 CPU 소스 블릿에 적용(보류/모호) · 3D DEST FORMAT 8 bpp(팔레트만) · 비디오 DMA(보류 — MM8580 b1 극성이 7414-7420 ↔ 15820-15825 에서 반대).

#### 남은 갭

1. **3D 의 스펙 침묵 칸** — 래스터화 · 필터 가중치 · 포그/알파 식 등은 86Box 계보 또는 우리 선택이다(`s3d_3d.c` 머리 주석).  3D 선은 스위트 행이 없다.
2. **XP/YP 를 CPU 소스 블릿에 적용** (부분, 보류/모호).  채우기는 RDEST = 채울 사각형의 왼쪽 위(12505-12530, virgeres fill_xy*)로 구현.  CPU 소스 BitBLT 의 데이터 순서는 책이 정하지 않는다(virgeres img_xy00 · mono_xy00 SILENT).  실제 S3 드라이버가 1 을 쓰면 영향 없음.
3. **인터럽트 원천** — VSY · 3D DON · FIFO EMP · 3DF EMP 와 enable · INTA# 는 구현.  HD DON · LPB 는 그 원천(비디오 DMA · LPB)이 없어 세워지지 않는다.  CD DON 은 명령 DMA 가 돌지만 세우지 않는다 — CDD ENB 없이 래치가 서는지 책 침묵(보류/모호, virgeres cdma_cddon SILENT).
4. **소프트 리셋 효과** — MM8504 b15-14 = 10b / CR66 b1 은 진행 중 명령을 버린다.  그 밖의 리셋 효과는 스펙 침묵.

#### 스펙만으로 정확한 기대 픽셀을 계산할 수 있는 곳

- 256 ROP 전부 (부록 A — RPN 256 개를 기계 평가해 코드값과 256/256 일치 확인; 진리표 P=F0/S=CC/D=AA).
- BitBLT 화면→화면: 좌표·W−1/H 의미(12457, 12465), 네 방향 겹침(표 15-2 6131-6141), SRC/DEST base·stride 주소(11892-12022), 8/16/24 bpp.
- 색 패턴 RAM 배치 8/16/24 bpp (11847-11861), 모노 패턴 비트 배치(12045-12080) — 단 **패턴 원점은 제외**.
- 모노/색 CPU 소스의 SRC_FG/BG 선택과 TP 투명(8/16 bpp) (12177-12222, 12340-12355).
- ITA 00/01/10 줄 시작 규칙 (12363-12370), FDO 00-11 첫 바이트 무시 (12380-12384).
- HC 클리핑 포함 경계 (11954-11995) — 단 L/R 필드 배치는 §19 를 택해야 한다(B.4 와 모순).
- 사각형 채우기 = PAT_FG + S 없는 ROP (6540-6544, 12395-12398); DE=0 → VRAM 불변 (12303-12309); NOP → 무실행 (12286-12287).
- 2D 선: 수평선(LdX=0, END0/END1 6692-6694), 수직선·Y-major 선(LXSTART=x<<20, 줄당 1 픽셀 12630-12631), 마지막 픽셀 생략.
- 3D: 삼각형 두 줄 수 0 → 무그림 (14386-14398); Z 비교 8 함수는 **극단값**(Z 버퍼 0x0000/0xFFFF 대 상수 Z)에서 통과/불통과만 판정 가능; ZUP 로 Z 버퍼 갱신 여부; MUX 그리기 패스의 «equal» 판정; decal + 1TPP/M1TPP + 평면 텍스처 + 블렌딩/포그 끔 + 텍셀 정수 좌표 = 텍셀 그대로(형식 변환이 무손실인 ARGB8888→24 bpp 또는 팔레트 8→8 에서).
- 상태: 8504 bit13 idle·bits12-8 = 16, 850C bits9-6 = 8 (idle 엔진).

#### 스펙이 정확한 픽셀을 주지 않는 곳 (테스트가 스펙만으로 판정 불가)

- 패턴 원점(화면 고정 vs 사각형 기준) — 침묵.
- 모노 이미지 dword 안의 비트/바이트 순서 — 침묵.
- 바이트·워드 폭 이미지/패턴 쓰기, 명령 뒤 남는 이미지 데이터, 좌표/VRAM 감김 — 침묵.
- 24 bpp 색 투명 (12349-12350 «not for 24-bit»), MS=1·IDS=0, 예약 DEST FORMAT/ITA/명령값 — 정의 없음.
- 2D 선 X-major 스팬 끝점, 폴리곤 스팬 포함 규칙(6746-6747 «handled automatically») — 침묵; PRXSTART/PLXSTART 공식은 §15/§19 부호 모순.
- 3D 래스터화: X 스팬 포함 규칙, 픽셀 중심, 고러드 S8.7 → 8 비트 → dest 형식 변환(절삭/반올림/디더).
- Z: S16.15 → 16 비트 저장 변환; ZB COMP 000 의 의미(never vs disabled 모순).
- 텍스처: «nearest» 반올림, 쌍선형/삼선형 가중치(«8 filter bits» 만), ARGB4444/1555 → 8 비트 확장, Alpha4/Blend4 니블 배정, Blend4 가중치, YUV 계수, 밉맵 메모리 배치, 감싸기 주기, 원근 보정 정밀도.
- 라이팅 complex reflection/modulate 의 반올림, 포그 보간 방향·식, 알파 블렌드 식 — 방향성 문장(7245-7249, 7285)만 있다.
- 바쁜 상태 레지스터 읽기 (5925-5926 «undefined»), 예약 비트 읽기값(11753-11754).

#### 스펙 내부 모순·오기 (양쪽 줄 번호)

- CLIP_L_R 필드: B.4 18063-18066/18225-18227 (10-0 Left) vs §19 11947-11960/12954-12967 (10-0 Right).
- 엔진 busy 비트 극성: 5866 («bit 13 … 0 (not busy)») vs 15597-15598 (0 = busy).
- 대체 이미지 포트 D000-EFFF: 12327-12328 에만 있고 표 15-1 5813-5833 에 없다.
- 패턴 RAM 시작: 표 15-1 5826 (A000) vs 표 19-2 11843 (A100).
- 모노 패턴 Case 2 CMD_SET 예제 6412 (bit7=0) vs 색 패턴 Case 2 6230 (bit7=1); 6398 «Case 1» 오기; 6370-6371 «MONO PATTERN 0» 두 번.
- 폴리곤: X START 부호 6763 (+ΔX/2) vs 12734/12789 (−ΔX/2); PYSTART 6784 (MMA978) vs 6811/12810 (AD78); PYCNT 6789 (MMAD78) vs 6813/12833 (AD7C); 폴리곤 패턴 사용 6740-6742 vs 12137-12138/12393-12398 (PAT_FG 강제).
- 텍스처 필터 7162-7163 (110 두 번) vs 13291-13292 (111 = Reserved).
- Z: 6986/13319 (000 = never passes) vs 6979-6980·7002-7003 (000 → Z 끔); 6995-6996 («110 … less than») vs 6992/13325 (≤).
- 포그: 13308 (Gouraud 삼각형에서 불가) vs 6841-6842 (3D 선·삼각형 모두 포그 지원).
- MIPMAP s 의 뜻: 13279 (log2 크기) vs 13662-13663, 13806, 13834, 13880, 13901, 13946, 13976 («number of mipmap levels»).
- 삼각형 방향: B.4 18437 («Render … from right to left» 필드명) vs 14411-14412 (1 = left to right); 6874 «MMB517C» · 6876 «MMB51C» 는 B57C 오기.
- 오프셋 오기: 13134 FOG_CLR «B0F4H (3D Triangle)» (→ B4F4), 13628 3YCNT «AB1CH» (→ B17C), 12279/13235 «Table 20-1» (→ 19-1), 6657 «MMA96C_31-0» (→ 31-16), 11848 «(8,8)» (→ (7,7)), 12742/12797 폴리곤 «programmed in MMA970» (→ AD68/AD70).
- 부록 A 17040-17042: «bits 7-0 of D2E8H … ROPBLT command» — 옛 8514 계열 문구; ViRGE 의 ROP 은 CMD_SET bits24-17 (12388).
- 전송 dword 수 공식 6284-6285/6455-6457 은 줄 패딩(ITA)을 고려하지 않는다.

---

## S3 ViRGE/DX 기능 카탈로그 — C 부: 스트림 프로세서 · MPC · DMA · LPB

- 스펙: `docs/ref/datasheets/S3-DB019-B-ViRGE-1996-08.txt` (DB019-B, 1996-08). 줄 번호는 이 txt 기준이다. §10 · §11 은 두 단 조판이라 한 줄 범위에 양쪽 단이 섞여 있다. 그래서 범위는 해당 문장이 걸친 줄로 적었다.
- 우리 구현: `src/guest/vga/vbe.c` (MMIO 디코드: `s3_streams_write`, 되읽기 그림자 `s3_rb_regs` · `s3_cmd_dma_base`/`s3_ddc_ctl` · `s3_ddc_read`, 명령 DMA `s3v_cmd_dma_run`, `s3_mmio_read` · `s3_mmio_write`), `src/guest/vga/vbe_render.c` (`s3_decode_mode` 의 스트림 분기, `expand_555/565`, `s3_str_clut8/rgb`, `s3_rgb_key_match`, `s3_sec_pixel`, `s3_draw_overlay`, `vga_render_s3` 의 1차 형식 갈래 · 오버레이 · 커서, 래스터 경로의 오버레이 · 커서), `src/guest/vga/vga_device.c` `s3_streams_mode` (= CR67[3:2]==11, ViRGE 만).
- 판정 스위트: `tools/tests/device/virgestr.c`(행 id 를 각 행에 적었다) · `virgerb`(되읽기) · `virgescn` cr67_01_*.
- 상태 판정 규칙: 그 필드의 스펙 의미를 실행하는 코드가 있을 때만 «구현»이다. 레지스터를 저장만 하고 아무것도 해석하지 않으면 «부분 (저장만)»이다.
- MMIO 기본 동작 (`s3_mmio_read` 끝): 디코드하지 않는 오프셋은 **읽으면 전부 1(0xFFFFFFFF)이 오고, 쓰기는 버려진다**. MPC 8200/8208/820C · 8220/8224 · 비디오/명령 DMA 8580/8584/8590/8594/8598 · LPB FF00/FF08-FF14/FF1C/FF24-FF2C/FF34 는 **저장되고 되읽힌다** (스펙 전원 값으로 시작, vbe.c — 동작은 없다 = «저장만»). FF20 은 DDC 핀 모델(vbe.c). 8204 · 8588 · 859C 도 저장·되읽기(vbe.c), 859C 는 명령 DMA 를 돌린다(§7). 여전히 FFFFFFFF/버림: FF04 · FF18 · FF30 · FF40-FF5C (트리거·런타임 상태는 일부러 저장 안 함, vbe.c).
- 스트림 레지스터 쓰기는 `s3_streams_write(off, …)`가 **dword 정렬 오프셋으로만** 매칭한다 (vbe.c). 그래서 0x8181 같은 바이트·워드 쓰기는 조용히 버려진다(그림자 레지스터 쪽은 좁은 쓰기를 병합한다, vbe.c). 읽기는 바이트·워드 추출을 지원한다 (vbe.c).

### 1. 스트림 프로세서 활성화 · 모드

| 기능 | 레지스터 (MMIO 오프셋 · 비트/값) | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| 스트림 프로세서 끔 | CR67[3:2]=00 | §10.1 3841-3849 | vbe_render.c (`s3_streams_mode` 가 아니면 합성 안 함, vga_device.c) · **구현** · virgestr streams_off | 스캔아웃 | 스펙: 00b = 「Streams Processor operation is disabled」 |
| VGA 모드 1차 + 스트림 | CR67[3:2]=01 (VGA 모드 D·E·10·12·13 만) | §10.1 3836-3849 | **보류 (책이 모호 — 실제 앱에서 이 부분이 문제로 드러나면 수정 후보)** — 01 은 streams 로 인식하지 않는다 (`s3_streams_mode` 는 =11 만). VGA 렌더러는 오버레이를 그리지 않는다. virgescn cr67_01_bg(2차를 화면 밖에 둔 배경 = VGA 그림) 통과 · cr67_01_sec SILENT(기록만) | 스캔아웃 | 지원 모드 밖(클럭 2배 8bpp·인터레이스·그 외 VGA 모드)에서는 스트림을 쓸 수 없다 (3836-3839) → 게스트 의무, 해당 없음 |
| Enhanced 1차 + 2차 스트림 | CR67[3:2]=11 | §10.1 3846-3849 | vbe_render.c · **구현** (1차 기하를 스트림 레지스터에서 가져온다) | 스캔아웃 | |
| 출력 = RGB-24 합성 | — | §10 3779-3781 | 렌더러가 XRGB8888 서피스로 출력 · **구현** | 스캔아웃 | |
| 끄기 절차 | MM8200 ← 0x0000C000, 그다음 CR67[3:2]=00 | §10.1.3 3916-3922 | **부분** — MM8200 은 저장만 (vbe.c, FIFO 모델 없음). CR67 단계는 구현 (첫 행) · virgestr streams_off | 관측 불가 | 0x0000C000 = 1차 임계값 12, 경계 0 |
| 패킹 트루컬러 예제 레지스터 집합 | 8180=06000000 · 8190=03000000 · 81A0=01000000 · 81C8=780 · 81D8=1 · 81DC=40000000 · 81F0=00010001 · 81F4=027F01E0 · 81F8=07FF07FF · 81FC=00010001 · 8200=6088 | §10.1.3 3855-3914 | 1차 24bpp 경로 **구현** (vbe_render.c). 81A0=001(1차가 위)이면 오버레이를 건너뛴다 | 스캔아웃 | 좋은 적합성 시험 벡터다. 2차 창을 07FF,07FF(화면 밖)에 두어 1×1 로 숨기는 관용 |

### 2. 1차 스트림 (MM8180 · 81C0-81C8 · 81F0 · 81F4)

| 기능 | 레지스터 (MMIO 오프셋 · 비트/값) | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| PSIDF 000 RGB-8 (CLUT) | 8180[26:24]=000 | §20 14458-14459 · §10.1.1 3860-3865 | vbe_render.c (`s3_str_clut_rgb` — 6 비트 CLUT 를 하위 0 채움, 63 → FC) · **구현** · virgestr p8_clut_lo · p8_clut_hi | 스캔아웃 | CLUT 를 거친 뒤 스트림 프로세서로 들어간다 |
| PSIDF 011 KRGB-16 1.5.5.5 | 8180[26:24]=011 | 14462 · 3866-3867 | vbe_render.c (`expand_555`) · **구현** (표시). 1차 K 비트 키(모드 101 · KC=0)는 §5 KC=0 행 (시험 행은 없다) | 스캔아웃 | |
| PSIDF 101 RGB-16 5.6.5 | =101 | 14464 · 3868 | vbe_render.c · **구현** | 스캔아웃 | |
| PSIDF 110 RGB-24 8.8.8 | =110 | 14465 · 3869 | vbe_render.c · **구현** | 스캔아웃 | 메모리 바이트 순서(B,G,R)는 스펙이 말하지 않는다 (**스펙 침묵**). 우리는 byte0=B 를 쓴다 |
| PSIDF 111 XRGB-32 | =111 | 14466 · 3871-3872 | vbe_render.c · **구현** (X 바이트는 무시한다) | 스캔아웃 | 바이트 순서는 **스펙 침묵** |
| PSIDF 예약값 001·010·100 | | 14460-14463 | `default` → 8bpp 로 처리한다 | — | 해당 없음 (예약) |
| RGB-24 변환 시 하위 0 채움 | 15/16bpp → 8.8.8 | §10.2.1 4027-4029 「Each color byte is padded as required with low order zeros」 | vbe_render.c `expand_555/565` (<<3 · <<2) · **구현** | 스캔아웃 | ★86Box 는 전범위로 늘린다(v/31·255). 상류 결함으로 기록돼 있다 (docs/oracle/UPSTREAM-DEFECTS.md §1.10). 565 흰색 = (248,252,248) |
| PSFC 000 통과 | 8180[30:28]=000 | §20 14470-14471 | 암묵적 1:1 · **구현** | 스캔아웃 | B-7(18454)의 이름은 PSHFC, §20 의 이름은 PSFC — 이름만 다르다 |
| PSFC 001 가로 2배 (복제) | =001 | 14472 · §10.2.1 4031-4034 | s3_decode_mode vbe_render.c (`rep`) — 화면 (x, y) = 원본 (x/2, y/2), 프레임 경로 · 래스터 경로 - · **구현** · virgestr psfc_001_rep · psfc_001_stripes | 스캔아웃 | 세로는 「automatic and uses line replication」 (4035, 4011).  창 크기 MM81F4 는 «표시되는» 크기(15151-15158) |
| PSFC 010 가로 2배 (보간) | =010 | 14473 · 4033-4035 | **없음** ★스펙 침묵 — 식이 책에 없어 그대로 둔다 | 스캔아웃 | 보간 공식이 없다 → **스펙 침묵** (탭·반올림) |
| 1차 FB 주소 0 | 81C0[21:0] | §20 14701-14718 · 표 10-1 3933-3934 | vbe.c (`& memsize-1`), vbe_render.c · **구현** | 스캔아웃 · 되읽기 | 쿼드워드 정렬은 게스트 의무다 (14716). 마스크는 22 비트가 아니라 VRAM 크기다 (4 MB 에서 같은 값) |
| 1차 FB 주소 1 | 81C4[21:0] | 14722-14740 | vbe.c · **구현** (PBS=1 이면 선택) · virgestr dbuf_pbs1 | 스캔아웃 · 되읽기 | |
| 1차 스트라이드 | 81C8[11:0] | 14751-14768 · 3937-3939 | vbe.c (`& 0xfff`), vbe_render.c · **구현** | 스캔아웃 · 되읽기 | |
| 1차 창 시작 X/Y (+1 인코딩) | 81F0[26:16]=X+1, [10:0]=Y+1 | 15117-15138 | vbe.c · **부분 (저장만)** — 렌더러가 읽지 않는다. 1차는 언제나 화면 (0,0)에서 시작한다고 가정한다 | 스캔아웃 | 예제 값 00010001 = (0,0) (3906). 오버레이 정지 계산의 X0 이다 |
| 1차 창 너비 (−1 인코딩) | 81F4[26:16] = 픽셀 수−1 | 15159-15161 | vbe.c, vbe_render.c (`+1`) · **구현** | 스캔아웃 | 예제 027F → 640 (3907) |
| 1차 창 높이 (그대로) | 81F4[10:0] = 줄 수 | 15153-15155 | vbe.c, vbe_render.c · **구현** | 스캔아웃 | 높이에는 −1 이 없다. 01E0 → 480 |
| 1차 창 크기 = 화면 해상도로 간주 | 81F4 | §10.3.4 4238-4244 | vbe_render.c — 1차 창 크기를 **출력 해상도로** 쓴다 · **부분** (1차 창 < 화면 · 1차 창 원점 81F0 미반영) | 스캔아웃 | 스펙은 1차 창이 화면보다 작을 수 있다고 본다 (그림 10-2). 화면 크기는 CRTC 의 몫이다. 1차 창 밖 영역에 무엇을 표시하는지는 **스펙 침묵** |

### 3. 2차 스트림 입력 형식 (SDIF, MM8190[26:24])

| 기능 | 레지스터 (MMIO 오프셋 · 비트/값) | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| SDIF 000 | =000 예약 | 14554 | 거부 (vbe_render.c) | — | 해당 없음 |
| SDIF 001 YCbCr-16 4:2:2 (16-240) | =001 | 14555 · 3836 | vbe_render.c (Y0 U Y1 V, BT.601 스튜디오 범위) · **구현** (계수·배치는 스펙 침묵 — 4:2:2 배치는 LPB 그림 11-13 4782-4792) · virgestr yuv_ycbcr422 SILENT | 스캔아웃 | 변환 계수·반올림·클램프가 없다 → **스펙 침묵**. 4:2:2 의 메모리 바이트 배치(Y0 U Y1 V?)도 §10/§20 에 없다. 유일한 단서는 LPB CBS (16082-16084): 「U01,Y0,V01,Y1 → byte swapping enabled」 / 「Y0,U01,Y1,V01 no swap」. 이를 보면 메모리 배치는 Y0 U Y1 V(YUY2)로 **추정**되지만, 명시는 아니다 |
| SDIF 010 YUV-16 4:2:2 (−128..127) | =010 | 14556 · 3837 | vbe_render.c (부호 있는 색차) · **구현** (계수 스펙 침묵) · virgestr yuv_yuv422 SILENT | 스캔아웃 | 위와 같다. 부호 있는 U/V 의 해석과 계수 모두 **스펙 침묵** |
| SDIF 011 KRGB-16 1.5.5.5 | =011 | 14557 · 3839-3840 | vbe_render.c (`expand_555`, K 비트 추출) · **구현** (표시 · 모드 110 KC=0 의 K 비트 키 :) · virgestr fmt_krgb16 · cks_krgb (fmt_krgb16_lo SILENT) | 스캔아웃 | 2차 스트림의 0 채움은 §10.2.2 (4016-4021)에 「converted to RGB-24」라고만 나온다. 0 채움 문장은 1차(§10.2.1)에만 있다 → 2차는 **스펙 침묵**. 우리는 같은 0 채움을 쓴다 |
| SDIF 100 YUV 2:1:1 | =100 | 14558 · 3841 | vbe_render.c (U Y0 Y1 V Y2 Y3 — 86Box 배치, Cr→빨강) · **구현** (배치·식 스펙 침묵) · virgestr yuv_yuv211 SILENT | 스캔아웃 | 2:1:1 의 패킹 자체가 스펙에 정의되지 않았다 → **스펙 침묵** |
| SDIF 101 RGB-16 5.6.5 | =101 | 14559 | vbe_render.c · **구현** · virgestr fmt_rgb16 (fmt_rgb16_lo SILENT) | 스캔아웃 | 0 채움은 2차에 대해 **스펙 침묵** |
| SDIF 110 RGB-24 | =110 | 14560 | vbe_render.c (B,G,R) · **구현** · virgestr fmt_rgb24 | 스캔아웃 | 바이트 순서는 **스펙 침묵** |
| SDIF 111 XRGB-32 | =111 | 14561 | vbe_render.c · **구현** · virgestr fmt_xrgb32 | 스캔아웃 | 위와 같다 |
| SDIF·SFC·DDA 는 다음 VSYNC 에 반영 | 8190 | 14549, 14563, 14574 | 렌더 시점에 레지스터를 그대로 읽는다 (프레임 단위). 명시적 VSYNC 래치는 없다 · **부분** | 스캔아웃 (프레임 중간 쓰기) | 같은 규칙: 8198 (14626, 14636), 81A0 Ks/Kp/모드 (14665, 14673, 14688), 81E0-81E8 (15006, 15033, 15054) |
| YUV→RGB 색공간 변환 | — | §10.1.2 3850-3852 · §10.2.2 4019-4022 | vbe_render.c · **구현** (식은 스펙 침묵 — BT.601 을 골랐다) · virgestr yuv_* SILENT | 스캔아웃 | ★스펙에는 **계수·식이 전혀 없다**. 범위(16-240 / −128..127)만 있다 → **스펙 침묵** |

### 4. 2차 스트림 기하 · 스케일링

| 기능 | 레지스터 (MMIO 오프셋 · 비트/값) | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| 2차 FB 주소 0 | 81D0[21:0] | 14849-14866 · 3987-3988 | vbe.c, vbe_render.c · **구현** (SBS/LIS 규칙) · virgestr dbuf_sbs00 · dbuf_sbs10_lis0 · dbuf_sbs11_lis1 | 스캔아웃 · 되읽기 | 쿼드워드 정렬은 게스트 의무 |
| 2차 FB 주소 1 | 81D4[21:0] | 14870-14888 | vbe.c, vbe_render.c · **구현** · virgestr dbuf_sbs01 · dbuf_sbs10_lis1 · dbuf_sbs11_lis0 | 스캔아웃 · 되읽기 | |
| 2차 스트라이드 | 81D8[11:0] | 14899-14916 | vbe.c — b11-0 만 저장 (`& 0xFFF`, b31-12 예약) · vbe_render.c · **구현** | 스캔아웃 · 되읽기 | 예약 비트의 읽기값은 undefined (14433) — 우리 0 |
| 2차 창 시작 X/Y (+1) | 81F8[26:16]=X+1, [10:0]=Y+1 | 15174-15195 | vbe.c, vbe_render.c (`−1`) · **구현** · virgestr win_edges | 스캔아웃 | 화면 기준 좌표다 (그림 10-2). 우리는 1차 원점을 (0,0)으로 둔다 |
| 2차 창 너비 W1 (−1) | 81FC[26:16] = 픽셀 수−1 | 15216-15218 | vbe_render.c (`+1`, 출력 표본 수) · **구현** · virgestr win_edges | 스캔아웃 | ★스펙 내부 오류: 15218 이 「in the **primary** stream window」라고 쓴다 (복붙. 15161 과 같은 문장). W1 은 **스케일 후** 너비다 (그림 10-2 4070-4071) |
| 2차 창 높이 H1 | 81FC[10:0] = 줄 수 | 15210-15212 | vbe_render.c (출력 줄 수) · **구현** · virgestr win_edges | 스캔아웃 | 스케일 후 높이다 (4113-4115) |
| 오버레이 VRAM 읽기 경계 (구현 결함, 스펙 무관) | — | — | vbe_render.c · `s3_sec_pixel` — 1차·2차 읽기를 모두 `& memmask` · **구현** | 관측 불가 (호스트 OOB 읽기 위험) | 1차 렌더는 §display-wrap 마스크를 쓴다 (vbe_render.c). 오버레이만 빠져 있다 |
| 소스 크기 = 창 크기로 간주 | 81FC vs K1 | 그림 10-2 · 표 10-2 4089-4118 | vbe_render.c — 출력 W1×H1 표본마다 DDA 로 소스 열·줄을 고른다 (소스 크기는 K1/K2 가 정한다) · **구현** (걸음 규칙은 스펙 침묵 — 86Box) · virgestr scale_h2x SILENT | 스캔아웃 | |
| DDA 가로 누산기 초기값 | 8190[11:0] = 2(W0−1)−(W1−1), 부호 있음 | §20 14544-14549 · 표 10-2 4099-4101 | vbe.c, vbe_render.c (12 비트 부호, 줄마다 초기값), · **구현** (걸음 규칙 스펙 침묵) · virgestr scale_h2x SILENT | 스캔아웃 | 예: 10→25 ⇒ −6 (4122-4124). 스텝 알고리즘(누산기를 K1/K2 로 어떻게 갱신하고 어느 소스 픽셀을 고르는지)은 **스펙 침묵** — 프로그래밍 식만 있다 |
| K1 가로 | 8198[10:0] = W0−1 | 14621-14626 · 4102-4103 · B-7 18481 | vbe.c (원시), vbe_render.c (10-0, 11 비트 부호) · **구현** · virgestr scale_h2x SILENT | 스캔아웃 | ★스펙 내부 모순: §20 비트 그림 (14616/14618)은 **K2 를 아래 반쪽, K1 을 위 반쪽**에 둔다. 본문 (14621, 14630)과 B-7 (18481-18483)은 K1=10-0, K2=26-16 이다. 표 10-2 (4102)는 K1 이 「signed」라고, §20 (14623)은 부호를 말하지 않는다 |
| K2 가로 | 8198[26:16] = W0−W1 (언제나 음수) | 14630-14636 · 4104-4105 | vbe_render.c (26-16, 11 비트 부호), · **구현** · virgestr scale_h2x SILENT | 스캔아웃 | 예: 10−25 = −15 (4124-4125) |
| K1 세로 | 81E0[10:0] = H0−1 | 15002-15006 · 4106-4108 | vbe.c, vbe_render.c · **구현** (세로 DDA). 예약 비트 11 을 부호로 해석한다 (주석 vbe.c 은 「No datasheet on hand」라고 썼다. 필드는 10-0 이다) | 스캔아웃 · 되읽기 | 비트 10-0 은 왕복한다. 읽을 때는 부호 확장된 값이 나온다 (vbe.c). 예약 비트의 읽기 값은 undefined (14433)라 스펙 위반은 아니다 |
| K2 세로 | 81E4[10:0] = H0−H1 | 15028-15033 · 4109-4115 | vbe.c (11 비트 부호), vbe_render.c · **구현** | 스캔아웃 · 되읽기 | 표 10-2 문구 「2's complement of [H0]−[H1] … 2's complement of (H1−H0)」(4109-4115)는 혼란스럽지만 값은 H0−H1 로 같다 |
| DDA 세로 누산기 초기값 | 81E8[11:0] | 15050-15054 · 4116-4118 | vbe.c, vbe_render.c · **구현** (값은 게스트가 준다 — virgestr/virgescn 은 −(H1−1) 로 프로그래밍) | 스캔아웃 | ★모호: 「2's complement of [height after scaling] − 1」은 −H1−1 로도 −(H1−1)로도 읽힌다 → **스펙 침묵/모호** |
| 세로 확대 = 줄 복제 | K1v/K2v/DDAv | §10.2.2 4024-4026 | vbe_render.c (DDA 가 줄을 안 넘기면 같은 소스 줄 반복) · **구현** (반올림 스펙 침묵) | 스캔아웃 | 어느 줄을 복제하는지(DDA 반올림)는 **스펙 침묵** |
| 축소 | — | §10.1.2 3848-3849 「scaled up」, §10.2.2 4022-4023 | 해당 없음 — 스펙은 **확대만** 말한다 | — | K2 가로 「will always be negative」(14633-14634)와 맞는다 |
| SFC 000 통과 | 8190[30:28]=000 | 14567-14568 · 4093 | 1:1 표시 · **구현** (스케일이 없을 때만 의미 있다) | 스캔아웃 | |
| SFC 001 고정 가중 0-2-4-2-0 | =001 | 14569 · 4094 | **없음** ★스펙 침묵 — 식이 책에 없어 그대로 둔다 | 스캔아웃 | 탭 이름만 있다. 정규화 (÷8?)·위상·경계 처리 → **스펙 침묵**. 표 10-2 는 「linear … for X stretch」, §20 은 「up to 2X」라고 쓴다 |
| SFC 010 보간 (2X-4X) | =010 | 14570 · 4095 | **없음** ★스펙 침묵 — 식이 책에 없어 그대로 둔다 | 스캔아웃 | 보간 식이 없다 → **스펙 침묵**. 표 10-2 의 이름은 「bi-linear」(가로 전용, 4098) |
| SFC 011 고정 가중 1-2-2-2-1 | =011 | 14571 · 4096 | **없음** ★스펙 침묵 — 식이 책에 없어 그대로 둔다 | 스캔아웃 | 탭 합 = 8 (0-2-4-2-0 도 8). 적용 방식은 **스펙 침묵** |
| SFC 는 어떤 배율에도 유효 | | 14575-14576 | 해당 없음 | — | 괄호 안의 배율은 권고일 뿐이다 |

### 5. 합성 (MM81A0 · MM8184 · MM8194)

| 기능 | 레지스터 (MMIO 오프셋 · 비트/값) | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| 모드 000 2차가 1차 위 불투명 사각형 | 81A0[26:24]=000 | 14678 · §10.3 4137-4145 | vbe_render.c · **구현** — 1차 형식 무관 (1차는 이미 RGB-24 로 넓혀져 있다 §10.2.1 4027-4029). 키는 걸지 않는다 · virgestr fmt_* · p16_sopq | 스캔아웃 | 기본 모드다 |
| 모드 001 1차가 2차 위 불투명 | =001 | 14679 · 4131-4137 | vbe_render.c (2차를 숨긴다) · **구현** (1차 창 = 화면이라 1차 밖 2차 노출은 생길 자리가 없다 — §2 마지막 행) · virgestr cmp_ptop | 스캔아웃 | 1차 창이 2차보다 작아야 의미가 있다 (81F0/81F4) |
| 모드 010 디졸브 | =010; Kp=81A0[12:10] | 14680 · §10.3.2 4192-4223 | vbe_render.c (채널별, /8 절단) · **구현** — 1차 형식 무관 · virgestr dis_k3 · dis_k0 · dis_k7 · p16_dis_k3 | 스캔아웃 | 식이 있다: **[Pp×Kp + Ps×(8−Kp)]/8**, Ks 는 무시한다. /8 의 반올림·절단은 **스펙 침묵** (정수 3 비트 가중이라 절단이 자연스럽지만 명시는 없다) |
| 모드 011 페이드 | =011; Ks=81A0[4:2] | 14681 · 4226-4237 | vbe_render.c (/8 절단, 255 포화) · **구현** — 1차 형식 무관 · virgestr fade_k2s5 · fade_k0s0 | 스캔아웃 | 식: **[Pp×Kp + Ps×Ks]/8**, Kp+Ks ≤ 8. 기본값 Kp=Ks=0 → 검정 (4234-4235). Kp+Ks>8 일 때의 동작(포화?)은 **스펙 침묵** |
| 블렌드 입력 = 1차 보간기 · 2차 CSC 출력 (8.8.8) | | 4179-4182 | vbe_render.c — 렌더된 1차 RGB(`pp`) · 2차 변환 RGB(`ps`) · **구현** | — | 블렌드 중에는 위/아래 개념이 없다 (4184-4186) |
| 모드 101 1차 위 컬러 키 (2차가 1차 위) | =101 | 14683 · 4157-4163, 4250-4254 | vbe_render.c · **구현** — 1차 형식별 키: 8bpp 1차 = MM8184 비트 29 = 1 인덱스 비교, 0 = CLUT 출력 RGB 를 CC 정밀도로 비교 (DX 차이 1892-1899); 그 밖의 1차 = KC = 1 이면 1차 RGB-24 를 CC 정밀도로 색 키 비교, KC = 0 의 KRGB-16 1차는 K 비트 (§5 KC=0 행) · virgestr ckp_idx · ckp_rgb · ckp_rgb_cc0 · ckp_rgb_cc4 · p16_ckp_rgb | 스캔아웃 | 일치하면 2차를 표시한다 (4252-4254). 8bpp 키의 인덱스/RGB 갈림은 DX 비트 29 가 정한다 (D35) |
| 모드 110 2차 위 컬러/크로마 키 (1차가 2차 위) | =110 | 14684-14685 · 4164-4170, 4254-4258 | vbe_render.c (KC=1 2차 RGB 를 CC 로 비교, KC=0 KRGB K 비트) · **부분** — 1차 형식 무관; YUV 2차의 크로마 범위(8194) 비교 없음 · virgestr cks_rgb · cks_krgb | 스캔아웃 | 일치하면 1차를 표시한다 |
| 모드 100 · 111 | 예약 | 14682, 14686 | 건너뛴다 | — | 해당 없음 |
| 키 값 R/Y · G/U/Cb · B/V/Cr (하한) | 8184[23:16] · [15:8] · [7:0] | 14498-14502 | vbe_render.c (24 비트 전부 · 인덱스 비교만 [7:0]) · **구현** · virgestr ckp_rgb_cc4 · cks_rgb | 스캔아웃 · 되읽기 | |
| RGB 비교 정밀도 (CC) | 8184[26:24]: 000=비트 7 … 111=비트 7-0 | 14504-14512 | vbe_render.c (채널별 상위 CC+1 비트) · **구현** · virgestr ckp_rgb_cc0 · ckp_rgb_cc4 | 스캔아웃 | 시프트 식 자체(상위 CC+1 비트 비교)는 스펙과 맞는다 |
| KC=1 컬러/크로마 키 사용 | 8184[28]=1 | 14516-14520 | vbe_render.c (모드 101 · 110 에서만) · **구현** · virgestr ckp_* · cks_rgb | 스캔아웃 | |
| KC=0 KRGB K 비트 키 | 8184[28]=0 + 형식 011 | 14517-14519 · 4260-4261, 4210-4213 | vbe_render.c · **구현** — 2차 KRGB 의 K 비트 (모드 110) · 1차 KRGB 의 K 비트 (모드 101 KC=0 — K = 0 이면 2차를 보인다 14512-14516) · virgestr cks_krgb (★1차 K 비트 경로는 시험 행이 없다) | 스캔아웃 | K=0 → 다른 스트림이 보인다 (투명), K=1 → 이 스트림 (불투명). KC=0 인데 형식이 KRGB 가 아닐 때의 동작은 **스펙 침묵** |
| 크로마 키 범위 (YUV/YCbCr 2차) | 하한 8184[23:0] · 상한 8194[23:0], 양끝 포함 | 14589-14606 · 4225-4235 | 8194: vbe.c · **부분 (저장만)**. 범위 비교는 없음 (렌더러가 8194 를 안 읽는다 — YUV 2차도 모드 110 에서 8184 값 일치 비교만) | 스캔아웃 · 되읽기 | 범위 안이면 1차를 표시한다. 컬러 키(일치 → 다른 스트림)와 의미 방향이 같다. 비교를 변환 «전» YUV 값으로 하는지는 문맥상 그렇게 읽히지만 명시는 없다 |
| Kp/Ks/모드는 다음 VSYNC 에 반영 | 81A0 | 14665, 14673, 14688 · 4220-4223, 4236-4237 | 렌더 시점에 읽는다 · **부분** | 스캔아웃 | |
| 하드웨어 커서는 스트림 이미지 위에 | — | §10.1.4 3893-3897 | vbe_render.c (오버레이 다음에 커서) · **구현** | 스캔아웃 | |

### 6. 버퍼 선택 · 더블 버퍼 · 불투명 오버레이 제어 · FIFO (MM81CC · 81DC · 81EC · 8200-820C)

| 기능 | 레지스터 (MMIO 오프셋 · 비트/값) | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| PBS 1차 버퍼 선택 | 81CC[0] | 14783-14787 · 3940-3944 | vbe_render.c · **구현** · virgestr dbuf_pbs1 | 스캔아웃 | 반영 시점은 **스펙 침묵** (VSYNC 언급 없음) |
| SBS 00 / 01 | 81CC[2:1]=00 → 2차 fb0, 01 → fb1 | 14797-14801 · 3956-3959 | vbe_render.c · **구현** · virgestr dbuf_sbs00 · dbuf_sbs01 | 스캔아웃 | |
| SBS 10 / 11 (LPB 연동) | 81CC[2:1]=1x, LIS 에 따라 | 14802-14815 · 3960-3974 | vbe_render.c — 2차 fb1 = 「SBS=10 & LIS=1」 또는 「SBS=11 & LIS=0」 · **구현** · virgestr dbuf_sbs10_lis0 · dbuf_sbs10_lis1 · dbuf_sbs11_lis0 · dbuf_sbs11_lis1 | 스캔아웃 | ★스펙 내부 모순: 표 10-1 의 SBS=11 행 (3968-3969)은 「LPB frame buffer starting address 1 (**MMFF0C**_21-0)」, §20 (14810)은 MMFF10 이다. 또 표 10-1 에서 LST 행이 두 번 나온다 (3983-3986, 4000-4003) |
| LIS LPB 입력 버퍼 선택 | 81CC[4] | 14819-14826 · 3975-3977 | vbe.c · **부분 (저장만)** — SBS 1x 의 2차 선택에는 쓰인다 (vbe_render.c). LPB 쓰기 쪽 효과는 없다 | VRAM 산출 | LPB 가 없으므로 효과도 없다 |
| LSL 즉시/프레임 끝 반영 | 81CC[5] | 14828-14831 · 3978-3982 | **해당 없음** (LPB 장치 없음 — 건너편 칩이 없어 관측할 동작이 없다) | VRAM 산출 | LPB 입력 버퍼 쪽 비트다 |
| LST 프레임 끝 토글 | 81CC[6] | 14833-14836 · 3983-3986 | **해당 없음** (장치 없음) — LPB 입력 버퍼가 프레임 끝마다 토글하는 표시라 LPB 입력 원천(디지타이저·Scenic/MX2) 없이는 사건 자체가 없다 (vbe.c 은 저장만) | 관측 불가 (입력 없음) | B-7 18521 의 R/W 표기가 「R//w」다 |
| 81CC 기본값 | xxxxxx00 | 14775 | **미확인** — 명시적 리셋 코드가 없다 (vbe.c 만 쓴다; 정적 0 초기화에 기댄다). 스펙에서 정의된 것은 비트 1-0 = 00 뿐이다 | 되읽기 | |
| OOC 불투명 오버레이 제어 활성 | 81DC[31] | 14985-14987 · 4174-4177 | vbe.c · **부분 (저장만)** | 관측 불가 (올바르게 프로그래밍하면 대역폭 절감뿐이다) | ★이름 모순: B-7 (18545)은 81DC 를 「**Blend Control**」(81A0 과 같은 이름), §20 (14920)은 「Opaque Overlay Control」이라 부른다 |
| TSS 위 스트림 선택 | 81DC[30] | 14981-14983 · 4177-4183 | vbe.c · **부분 (저장만)** | 관측 불가 | 모드 000 ↔ TSS=0, 001 ↔ TSS=1 이어야 한다 (게스트 의무) |
| 픽셀 정지 페치 | 81DC[12:3] | 14940-14962 · §10.3.1 4193-4201 | vbe.c · **부분 (저장만)** | 관측 불가 (잘못 프로그래밍했을 때 숨은 배경 영역에 무엇이 보이는지는 **스펙 침묵**) | ★공식 모순: §10.3.1 은 ⌈(X1−X0)·bpp/8⌉ (+1 없음, 4199-4201), §20 은 ⌈(X1−X0)·bpp/8⌉ **+1** (14949-14957)이다. 또 §10.3.1 4195 「MM**8158**_26-16」은 MM81F8 의 오식이다 |
| 픽셀 재개 페치 | 81DC[28:19] | 14966-14977 · 4155-4166 | vbe.c · **부분 (저장만)** | 관측 불가 | §10: ⌊((X1−X0)+W1)·bpp/8⌋ 「(minus 1)」 (4160-4163). §20: [W+O]−1, 여기서 O = 정지 필드 값 (+1 포함), W = ⌊P·bpp/8⌋ (14972-14977). 두 식이 일치하지 않는다 |
| OOC 와 키/블렌드는 함께 쓰지 않는다 | | 4168-4170 | 해당 없음 | — | 게스트 의무 |
| 스트림 FIFO 제어 EWS/TSM/MAR/PDD | 81EC[18]·[19]·[20]·[21] | 15067-15106 | vbe.c · **부분 (저장만)** | 관측 불가 (메모리 타이밍) | ★기본값 모순: 전원 기본값 00003000H (15070) 은 비트 12·13 을 세우는데, 15078 은 비트 17-0 이 예약이라고 한다. B-7 (18563-18567) 의 이름은 「Specify memory size for LPB memory cycles」, §20 은 「EDO wait state」 |
| FIFO P/S 경계 | 8200[4:0] = 00000/01000/01100/10000/11000 | §21 15262-15270 · §10.4 4249-4256 | vbe.c (전원 값 00010400) · **부분 (저장만)** — FIFO 모델 없음 · virgerb MM8200 | 되읽기 | 슬롯 = 1 쿼드워드, 총 24 |
| FIFO 2차/1차 임계값 | 8200[10:6] · [16:12] | 15274-15290 · 4270-4280 | vbe.c · **부분 (저장만)** · virgerb MM8200 | 되읽기 | ★기본값 모순: 전원 기본값 00010400H (15254) → 경계 00000(2차 0 슬롯)인데 2차 임계값이 16 이다. 「must be ≤ the secondary stream FIFO size」(15279-15280)를 기본값 스스로 어긴다 |
| MIU 제어 RI/RP/RL/COA/WED/LPR/DRR | 8204[0,1,2,7,8,9,10] | 15303-15346 | vbe.c (`s3_rb_regs`, 전원 값 0) · 읽기는 DX b30 = 1 을 OR vbe.c · **부분 (저장만)** — DRAM 타이밍·중재 동작 없음(관측 불가) · virgeres mm8204_rw · mm8204_b30 · virgerb MM8204 (F_NOWRITE) | 되읽기 (그 외 관측 불가) | 기본값 0 |
| 스트림 타임아웃 · 동점 우선 | 8208[7:0] · [15:8] · [16] | 15357-15385 | vbe.c (전원 값 00000808) · **부분 (저장만)** — 중재 동작 없음 (관측 불가) · virgerb MM8208 | 되읽기 | 스펙 기본값 00000808H. 86Box 는 FFFFFFFF |
| 기타 타임아웃 CPU/S3D/LPB/EXT | 820C[7:0]…[31:24] | 15396-15425 | vbe.c (전원 값 08080810) · **부분 (저장만)** · virgerb MM820C | 되읽기 | 기본값 08080810H |

### 7. MPC DMA 읽기 창 (MM8220 · 8224) · 비디오/명령 DMA (MM8580-859C)

| 기능 | 레지스터 (MMIO 오프셋 · 비트/값) | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| DMA 읽기 기준 주소 | 8220[22:3] | 15436-15457 | vbe.c · **부분 (저장만)** — DMA 없음 · virgerb MM8220 | 되읽기 · 시스템 메모리 산출 | VRAM → 시스템 메모리 (8580[1]=1, 8588[0]=1) |
| 주소 타일링 ATC | 8224[1:0] (00/11 선형, 01·10 재배열) | 15475-15483 | vbe.c · **부분 (저장만)** — 재배열 없음 (DX 에선 ATC 예약, virgerb MM8224 마스크가 b1-0 을 뺀다) | 시스템 메모리 산출 | 「CPU address lines」를 재배열한다 — 이 레지스터가 CPU 선형 접근에도 영향을 주는지, DMA 읽기에만 주는지는 **스펙 침묵** |
| DMA 읽기 스트라이드 / 너비 | 8224[11:3] 쿼드워드 · [27:19] = 쿼드워드−1 | 15494-15510 | vbe.c · **부분 (저장만)** · virgerb MM8224 | 시스템 메모리 산출 | ★오식: 15467 「bit 0 of **MM8480**」 → MM8588 (15442 는 맞다) |
| 비디오 DMA 방향 | 8580[1]: 0 = 시스템→LPB 출력 FIFO, 1 = VRAM→시스템 | §23 15820-15825 | vbe.c · **보류 (모순)** — 극성이 책 안에서 반대다: §15.6.1 7414-7420 «If MM8580_1 = 1, data is transferred from system memory to the LPB output FIFO … If MM8580_1 = 0, … from video memory to system memory» ↔ §23 15820-15825 «0 = Video DMA write (system memory to the LPB output FIFO) 1 = Video DMA read (video memory to system memory)» — 지금은 저장만 · virgerb MM8580 | VRAM 산출 / 시스템 메모리 산출 | ★B-10 (18738-18740)은 비트 1 을 「Video DMA write」라고만 적고 극성은 말하지 않는다. 8580 행에는 레지스터 이름이 비어 있다 |
| 비디오 DMA 시작 주소 | 8580[31:2] | 15827-15830 | vbe.c · **보류 (모순)** — 주소가 시스템 메모리 출발지인지 목적지인지가 방향 비트 극성에 매인다(위 행) — 저장만 · virgerb MM8580 | 〃 | |
| 비디오 DMA 길이 | 8584[23:2] = dword 수−1 | 15841-15858 | vbe.c · **보류 (모순)** — 방향 행과 같다 — 저장만 · virgerb MM8584 | 〃 | |
| 비디오 DMA 활성 (완료 시 자동 0) | 8588[0] | 15862-15878 | vbe.c (`s3_rb_regs` — 쓴 값이 되읽힘) · **보류 (모순)** — 방향 비트 극성이 정해지지 않아 전송을 구현하지 않는다(방향 행) — 비디오 DMA 가 없어 시작·완료 시 자동 0 · HD DON 없음 · virgeres vdma_en_rd0 · virgerb MM8588 (F_NOWRITE) | 되읽기 · 상태/인터럽트 (8504[4] HD DON) | ★B-10 (18745)은 8588 을 「Video DMA **Transfer Length**」라 부른다 (8584 와 같은 이름). §23 은 「Transfer Enable」이다 |
| 명령 DMA 기준 주소 · 크기 | 8590[31:12] · [1] 4K/64K | 15895-15918 | 저장 vbe.c · §cmd-dma s3v_cmd_dma_run vbe.c (b1 로 4K/64K, 기준 = b31-12 b31-16) · **구현** · virgeres cdma_reg · virgerb MM8590 | 상태 (명령 실행 결과 VRAM) | 64K 이면 비트 15-12=0 |
| 명령 DMA 쓰기 포인터 · WPU | 8594[15:2] · [16] | 15929-15951 | vbe.c (`s3_rb_regs`), 쓰기마다 s3v_cmd_dma_run vbe.c — RP 가 WP 에 닿을 때까지 실행 · **구현** · virgeres cdma_reg · cdma_rp · virgerb MM8594 | 〃 | WPU(b16) 는 저장만 — 그 뜻(쓰기 포인터 갱신 표시)은 동기 실행이라 관측 차이 없음 |
| 명령 DMA 읽기 포인터 (자동 갱신) | 8598[15:2] | 15955-15977 | vbe.c (`s3_rb_regs`) · dword 마다 자동 진행 s3v_cmd_dma_run vbe.c · **구현** · virgeres cdma_rp · virgerb MM8598 | 되읽기 | 주소 = base[31:12]‖rp[11:2]‖00 (4K) / base[31:16]‖rp[15:2]‖00 (64K) (15972-15973). B-10 의 이름은 「DMA Read Pointer」 (18758) |
| 명령 DMA 활성 | 859C[0] | 15988-16003 | vbe.c (`s3_rb_regs` — 쓴 값이 되읽힘) · CDE = 1 + PCI04 b2 이면 실행 s3v_cmd_dma_run vbe.cC 쓰기에서 · **구현** — CD DON(8504[5])은 세우지 않음(보류/모호: CDD ENB 없이 래치가 서는지 책 침묵) · virgeres cdma_en_rd · cdma_en_rd0 · cdma_reg · cdma_bm_off (cdma_cddon SILENT) · virgerb MM859C (F_NOWRITE) | 상태/인터럽트 (8504[5] CD DON) | |

### 8. LPB (MMFF00-FF5C)

| 기능 | 레지스터 (MMIO 오프셋 · 비트/값) | 스펙 근거 (§ · txt 줄) | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|
| LPB 활성 · 리셋 | FF00[0] · [4] | 16044-16068 · §11 4296-4298 | vbe.c (전원 값 0) · **해당 없음** (LPB 장치 없음 — 건너편 칩이 없어 관측할 동작이 없다) · virgerb MMFF00 (F_NOWRITE) | 되읽기 | |
| LPB 모드 000 Scenic/MX2 | FF00[3:1]=000 | 16051-16052 · §11.1 4351-4609 | vbe.c · **해당 없음** (LPB 장치 없음 — 건너편 칩이 없어 관측할 동작이 없다) | 관측 불가 (외부 칩 없음) — 상태 비트는 되읽기 가능 | 외부 MPEG 디코더 버스 프로토콜이다. 에뮬에 붙일 장치가 없다 |
| LPB 모드 001 Video 16 (PCI) | =001 | 16053-16055 · 4717-4721 | vbe.c · **해당 없음** (LPB 장치 없음 — 건너편 칩이 없어 관측할 동작이 없다) | 관측 불가 (디지타이저 없음) | |
| LPB 모드 010 Video 8 In | =010 | 16056-16057 · §11.2 4734-4868 | vbe.c · **해당 없음** (LPB 장치 없음 — 건너편 칩이 없어 관측할 동작이 없다) | 관측 불가 | |
| LPB 모드 100 호스트 통과 | =100 | 16058-16060 · §11.3 4871-4897 | vbe.c · **해당 없음** (LPB 장치 없음 — 건너편 칩이 없어 관측할 동작이 없다) | **VRAM 산출** (CPU 가 FF40 에 쓴 dword → 데시메이션 → VRAM) | ★외부 장치 없이 게스트가 시험할 수 있는 유일한 LPB 경로다. 「at least 5 clocks」 대기 (4888-4890), big-endian 미지원 (4896-4897) |
| SF 프레임 건너뛰기 | FF00[5] | 16070-16072 · 4866-4868 | vbe.c · **해당 없음** (LPB 장치 없음 — 건너편 칩이 없어 관측할 동작이 없다) | VRAM 산출 (캡처) | |
| CBS 색 바이트 스왑 | FF00[6] | 16082-16084 · 4809-4810 | vbe.c · **해당 없음** (LPB 장치 없음 — 건너편 칩이 없어 관측할 동작이 없다) | VRAM 산출 | 0: U01,Y0,V01,Y1 입력 → 스왑, 1: Y0,U01,Y1,V01 → 스왑 없음 |
| LVS/LHS 동기 극성 | FF00[9] · [10] | 16088-16094 | vbe.c · **해당 없음** (LPB 장치 없음 — 건너편 칩이 없어 관측할 동작이 없다) | 관측 불가 | |
| CVS/CHS CPU VSYNC/HSYNC (W) | FF00[11] · [12] | 16096-16105 · 4885-4890 | **해당 없음** (LPB 장치 없음 — 건너편 칩이 없어 관측할 동작이 없다) | VRAM 산출 (통과 모드: 데시메이션 재적재·줄 진행) | CVS 는 「values programmed in certain registers only take effect at the next VSYNC」도 일으킨다 (16099-16100) → 스트림 VSYNC 래치에도 닿는다 |
| LBA 기준 주소 적재 (W) | FF00[13] | 16107-16109 | **해당 없음** (LPB 장치 없음 — 건너편 칩이 없어 관측할 동작이 없다) | VRAM 산출 | |
| MBS 최대 버스트 | FF00[17:16] | 16113-16122 · 4512-4536 | vbe.c · **해당 없음** (LPB 장치 없음 — 건너편 칩이 없어 관측할 동작이 없다) | 관측 불가 | |
| VFT 비디오 FIFO 임계값 | FF00[22:21] | 16126-16134 | vbe.c · **해당 없음** (LPB 장치 없음 — 건너편 칩이 없어 관측할 동작이 없다) | 관측 불가 | |
| CS 클럭 소스 · ILC LCLK 반전 · SNO | FF00[24] · [26] · [25] | 16145-16164 · 4892-4894 | vbe.c · **해당 없음** (LPB 장치 없음 — 건너편 칩이 없어 관측할 동작이 없다) | 관측 불가 (SNO 는 VRAM 산출: 첫 HSYNC 뒤 스트라이드를 더하지 않는다) | §11 (4296-4298)은 「bit 24 of MMFF00 to 1」로 LCLK 를 켜야 한다고 한다. 통과 모드에서는 SCLK 도 쓸 수 있다 (4892-4894) |
| CFLEVEL 상태 | FF00[31] (R) | B-11 18802 · §24 그림 16041 「CFL」 | **해당 없음** (LPB 장치 없음 — 건너편 칩이 없어 관측할 동작이 없다) | 되읽기 | ★모순: §24 본문은 「Bits 31-27 Reserved」(16166)이고 CFL 을 설명하지 않는다 |
| LPB 출력 FIFO 상태 | FF04[3:0] 빈 슬롯 0-8, [11] 꽉 참, [12] 빔, [13] 거의 빔 | 16177-16213 | **해당 없음** (LPB 장치 없음 — 건너편 칩이 없어 관측할 동작이 없다) · virgerb MMFF04 (런타임, 마스크 0) | 되읽기 | ★기본값 모순: 전원 기본값 00000008H (16180) 은 빈 슬롯 8 인데 OFE (비트 12) 가 0 이다. 비어 있다면 0x1008 이어야 한다. 「Software must never transfer more … than there is room」 (16713-16714) |
| 비디오 FIFO 0/1 상태 | FF04[20:22] · [29:31] | 16217-16248 | **해당 없음** (LPB 장치 없음 — 건너편 칩이 없어 관측할 동작이 없다) | 되읽기 | |
| LPB 인터럽트 상태 FEI/ELI/EFI/SPS (W1C) | FF08[0:3] | 16252-16287 | **해당 없음** (LPB 장치 없음 — 건너편 칩이 없어 관측할 동작이 없다) | 상태/인터럽트 (8504[7] LPB INT) | ★모순: §11.1.2 (4606-4608)는 「output FIFO empty interrupt … MMFF08_**17** … status … **bit 1**」, §24 는 FEM=비트 16, FEI=비트 0 이다 (16263, 16297). 핀 번호도 갈린다: FF08 은 HSYNC=핀 202, VSYNC=핀 203 (16271, 16277), 표 11-1 은 203=HS, 204=VS (4936-4937), FF00 mode 001 은 「Pins 203 and 204 act as HS and VS」(16053) |
| LPB 인터럽트 마스크 FEM/ELM/EFM/SPM · SPW | FF08[16:19] · [24] | 16297-16320 | vbe.c · **해당 없음** (LPB 장치 없음 — 건너편 칩이 없어 관측할 동작이 없다) · virgerb MMFF08 | 상태/인터럽트 | |
| LPB FB 주소 0 / 1 | FF0C[21:0] · FF10[21:0] (8 바이트 정렬) | 16333-16376 | vbe.c · **해당 없음** (LPB 장치 없음 — 건너편 칩이 없어 관측할 동작이 없다) · virgerb MMFF0C · MMFF10 | VRAM 산출 · 되읽기 | 보통 2차 FB 0/1 과 같다 (3922-3928). FF0C 기본값은 0, FF10 은 undefined |
| 직접 R/W 주소 · TT | FF14[20:0] · [23:21] 000/001/110 | 16387-16408 · 4373-4385 | vbe.c · **해당 없음** (LPB 장치 없음 — 건너편 칩이 없어 관측할 동작이 없다) · virgerb MMFF14 | 관측 불가 (Scenic/MX2 없음) | B-11 은 「MPEG decoder transaction type」이라 쓴다 |
| 직접 R/W 데이터 | FF18 | 16412-16426 | **해당 없음** (장치 없음) — Scenic/MX2 디코더와의 직접 읽기/쓰기 시퀀스 트리거라 상대 장치 없이는 의미가 없다 (저장 안 함 · virgerb MMFF18 F_NOWRITE) | 관측 불가 | 쓰면 시퀀스가 시작된다 |
| GPIO 출력/입력 | FF1C[3:0] · [7:4] (R) | 16437-16462 | vbe.c · **해당 없음** (LPB 장치 없음 — 건너편 칩이 없어 관측할 동작이 없다) · virgerb MMFF1C | 되읽기 (입력 = 외부 배선) | CR5C 를 쓸 때 STWR 과 함께 구동된다. vga_regs.c 의 CR5C 는 보관만 한다 (C 부 범위 밖) |
| 직렬 포트 (DDC/I²C) | FF20[0:4] · 미러 [8:12] (E2H/E8H 와 별칭) | 16473-16544 · §11 4304-4307 | vbe.c — SPE·SDW·SCW 저장, 읽기 b3/b2 = 핀 레벨 (모니터 EDID ddc.c 와 wired-AND), b12-8 = b4-0 거울 · **구현** · virgerb MMFF20 | 되읽기 | B-11 18872-18882 의 비트 0/1 설명 「0 = Serial clock write …, 1 = tri-state」는 §24 와 같다 |
| 비디오 입력 창 크기 | FF24[11:0] (Video 8: 2·px−2, Video 16: px−2, 4 의 배수) · [24:16] 줄 수−1 | 16548-16579 | vbe.c · **해당 없음** (LPB 장치 없음 — 건너편 칩이 없어 관측할 동작이 없다) · virgerb MMFF24 | VRAM 산출 (캡처 전용) | |
| 비디오 데이터 오프셋 | FF28[11:0] LCLK−2 · [24:16] HSYNC 수 | 16590-16613 | vbe.c · **해당 없음** (LPB 장치 없음 — 건너편 칩이 없어 관측할 동작이 없다) · virgerb MMFF28 | VRAM 산출 (캡처 전용) | |
| 가로 데시메이션 (바이트 마스크) | FF2C[31:0]: **1 = 버림** (Video 16 은 비트당 2 B, 통과 모드는 4 B) | 16624-16642 | vbe.c · **해당 없음** (LPB 장치 없음 — 건너편 칩이 없어 관측할 동작이 없다) · virgerb MMFF2C | VRAM 산출 (통과 모드) | 극성이 FF30 과 **반대**다 |
| 세로 데시메이션 (줄 마스크) | FF30[31:0]: **0 = 버림** | 16646-16663 | **해당 없음** (LPB 장치 없음 — 건너편 칩이 없어 관측할 동작이 없다) · virgerb MMFF30 SILENT (R 7-0 ↔ R/W 31-0 모순) | VRAM 산출 | ★모순: B-11 (18897-18899)은 「7-0 R Video data line mask」, §24 는 31-0 R/W 다. 세로 오프셋이 있으면 VSYNC 기준으로 정렬하고 오프셋은 따르지 않는다 (16661-16663) |
| LPB 줄 스트라이드 | FF34[11:0] (8 바이트 정렬) | 16674-16690 · 4724-4731 | vbe.c · **해당 없음** (LPB 장치 없음 — 건너편 칩이 없어 관측할 동작이 없다) · virgerb MMFF34 | VRAM 산출 | ★필드 폭 모순: §11 (4609, 4725, 4852)은 「MMFF34_10-0」, §24/B-11 은 11-0 이다. HSYNC 가 없으면 연속으로 쓴다 (4730-4731) |
| LPB 출력 FIFO 쓰기 | FF40-FF5C (dword 8 개 별칭) | 16696-16714 · 4537-4545 | **해당 없음** (LPB 장치 없음 — 건너편 칩이 없어 관측할 동작이 없다) · virgerb MMFF40 SILENT | VRAM 산출 (통과 모드) | 16701 은 「transferred to the LPB **input** FIFO」라고 쓴다. 레지스터 이름과 그림 11-1 은 output FIFO 다 (용어 모순) |

### 요약

#### 블록별 상태

- 스트림 1차: 거의 구현.  PSFC 001 2× 복제 구현.  PSFC 010 보간(식 없음)과 창 시작(81F0) · 1차 창 < 화면이 빠졌다.
- 스트림 2차·합성: RGB 4 형식 · YUV 3 형식(계수 스펙 침묵) · DDA 확대 · 모드 000/001/010/011/101/110 · SBS/LIS · 비트 29/CC/KC/K 키 · 8bpp 아닌 1차 위 합성까지 구현(virgestr).  KRGB-16 1차 K 비트는 시험 행이 없다.  남은 것: SFC 필터 3 종, 크로마 범위(8194), VSYNC 래치.
- MPC · DMA · LPB: R/W 레지스터는 저장·되읽기(virgerb · virgeres), 동작은 명령 DMA 만(859C CDE + PCI04 b2 → RP→WP 헤더 실행).  8204 · 8588 은 저장만.  비디오 DMA 넷은 «보류 (모순)».  LPB 는 «해당 없음 (LPB 장치 없음)» — 트리거 · 상태(FF04 · FF08 상태 · FF18 · FF40)와 FF30 은 FFFFFFFF/버림.  FF20 DDC 는 모니터 EDID(ddc.c)에 연결(I/O E8/E2 별칭 포함).
- 미확인 1 행: 81CC 리셋값(명시 리셋 코드 없음, 0 초기화에 기댐).

#### 게스트 영향 순 주요 갭

1. **SFC 필터 (001/010/011) · PSFC 2× 보간 (010)**: 확대는 DDA 로 되지만 필터 없이 복제만 한다.  필터 가중 · 보간 식은 스펙 침묵.
2. **크로마 키 범위 (8194)**: YUV 2차를 모드 110 으로 키하면 하한 값 일치 비교만 한다.
3. **비디오 DMA (8580-8588)** — 보류 (모순, MM8580 b1 극성 7414-7420 ↔ 15820-15825): 레지스터는 되읽히지만 DMA 는 없다.  명령 DMA (8590-859C) 는 구현 — 남은 것은 CD DON 래치(보류/모호, virgeres cdma_cddon SILENT).
4. **VSYNC 래치 (8190 · 8198 · 81A0 · 81E0-81E8)**: 프레임 중간 쓰기가 그 프레임에 바로 보인다.
5. **CR67=01 (VGA 모드 위 2차 스트림)**: 보류.  virgescn 은 배경만 판정한다.

#### 스펙이 주는 식과 주지 않는 것

**주는 것**
- 블렌드 디졸브: `[Pp×Kp + Ps×(8−Kp)]/8`, Ks 는 무시한다 (14680, 4194). 페이드: `[Pp×Kp + Ps×Ks]/8`, Kp+Ks ≤ 8 (14681, 4228). 둘 다 채널별로 적용하고, 입력은 RGB 8.8.8 이다 (4179-4182, 4200-4202).
- 1차 RGB → RGB-24: 각 색 바이트를 **하위 0 으로 채운다** (4027-4029). 그래서 555 → `c<<3`, 565 → R/B `<<3`, G `<<2` 다.
- 스케일 프로그래밍 식 (값만 있다):
  - DDA_h = 2(W0−1) − (W1−1) (부호 있음)
  - K1_h = W0−1
  - K2_h = W0−W1 (언제나 음수)
  - K1_v = H0−1
  - K2_v = H0−H1
  - DDA_v = 「2's complement of H1 − 1」 (모호)
  - 예: 10 → 25 픽셀이면 DDA=−6, K1=9, K2=−15 (4099-4118, 4122-4127, 14544-15054)
- 컬러 키 비교: 상위 (CC+1) 비트를 채널별로 비교한다 (14504-14512). 일치하면 «다른» 스트림을 표시한다 (4250-4258). 크로마 키: 하한 ≤ v ≤ 상한이면 1차를 표시한다 (4229-4235). KRGB: K=0 이면 다른 스트림이다 (14518-14519).
- 창 인코딩: 시작 = 화소/줄 번호 +1, 너비 = 화소 −1, 높이 = 줄 수 그대로 (15130-15218).
- 불투명 오버레이 페치 위치: 두 식이 서로 모순이다 (§6 표).

**주지 않는 것 (스펙 침묵)**
- **YUV/YCbCr → RGB 색공간 변환 계수·오프셋·반올림·클램프: 전혀 없다.** 입력 범위 「16 to 240」 · 「−128 to 127」만 있다 (14555-14556).
- YUV 4:2:2 와 2:1:1 의 메모리 바이트 배치. LPB CBS (16082-16084)에서 간접적으로 추정할 수 있을 뿐이다.
- DDA 스텝 알고리즘: 누산기 갱신 규칙, 소스 픽셀·줄 선택, 반올림.
- SFC 필터 탭 0-2-4-2-0 · 1-2-2-2-1 의 정규화·위상·경계 처리, 「interpolated/bi-linear」(SFC 010)와 1차 2× 보간(PSFC 010)의 식.
- 블렌드 /8 의 절단·반올림, Kp+Ks > 8 일 때의 동작.
- RGB-24/XRGB-32 의 메모리 바이트 순서 (B,G,R 은 우리·86Box 의 관례다).
- 2차 스트림 15/16bpp 의 0 채움 (1차에만 명시돼 있다).

⇒ 정확한 픽셀까지 스펙이 판정할 수 있는 것은 RGB 형식 1:1 표시, 0 채움, 창 위치·크기, 키 선택, 블렌드(절단을 가정할 때), 버퍼 선택까지다. YUV 변환과 스케일링 필터 출력은 스펙만으로는 판정할 수 없다. 이 둘은 «구조적» 검사(색상 단조성, 확대 후 크기, 줄 복제 패턴)나 실기로 판정해야 한다.

---

## S3 ViRGE/DX 기능 카탈로그 — DX 부: 델타 데이터북 반영 (DB019-B → ViRGE/DX)

- 델타 정본: `docs/ref/datasheets/S3-ViRGE-DX-GX-1997-04-delta.txt` ("ViRGE/DX & GX 3D Accelerators", Preliminary 1997-04, 3579 줄). 아래 **"델타 줄"** 은 이 txt 의 줄 번호다. **"DB 줄"** 은 `S3-DB019-B-ViRGE-1996-08.txt` 의 줄 번호다.
- 판정 규칙: 판정 스펙 = **DB019-B 를 델타가 고친 것**이다. 두 문서가 갈리면 우리 칩(/DX)에는 델타를 쓴다. 델타 §1.10 (420-425) 은 이 책이 "describes how ViRGE/DX & GX differ from ViRGE" 라고 하고, 나머지는 ViRGE 데이터북을 보라고 한다. 그래서 델타가 말하지 않는 것은 DB019-B 가 그대로 유효하다. GX 전용 항목(SGRAM/SDRAM, CR6F_0=1 핀 배치)은 /DX 에서 **해당 없음**이다.
- 상태: **구현** = DX 의미를 수행하는 코드를 확인함 · **부분** = 빠진 것을 한 줄로 적음 ("저장만" = 되읽기만 됨) · **없음** · **해당 없음** (핀·전기·아날로그 레벨·대역폭·GX 전용·게스트 의무).
- 코드 경로는 `src/guest/vga/` 기준이고, 다르면 따로 적었다.
- 읽지 않은 범위: Section 2 Pins (436-1635), Section 5 Electrical (2994-3469), Section 6 Mechanical (3470-3579) 은 훑기만 했다. 기능에 닿는 것은 세 가지뿐이고 표에 넣었다. ① Table 5-7 의 DCLK 한계 (3142-3164) ② Table 5-6 주 3 "BLANK pedestal is active when SR1A_5 = 1" (3114) ③ 핀 설명의 PD10/PD11 스트랩. PD10 은 §3.9 2097-2098 에서 CR37_2 를 정한다.

### 1. 델타 변경 전수 표

#### 1.1 칩 정체성 · PCI · 스트랩 (Part A 범위)

| # | 변경 | 레지스터·비트 | 델타 근거 (§ · txt 줄) | 영향받는 카탈로그 행 | 우리 구현 (file:line · 상태) | 검증 채널 | 비고 |
|---|---|---|---|---|---|---|---|
| D1 | 장치 ID 상/하 = 8A/01 | CR2D · CR2E | §4.1 2158-2159 | A §6 «장치 ID 상/하» (A:148) | vga_regs.c → 0x8A 0x01 · **구현** (virgerb CR2D · CR2E) | 되읽기 | DB 56H/31H (10159-10183) 는 /DX 에 해당하지 않는다 |
| D2 | PCI 장치 ID = 8A01H | PCI 02h b15-0 | §4.1 2427 | A §12 «장치 ID» (A:277) | vga_device.c → 0x8a01 · **구현** (virgerb PCI00) | 되읽기 | CR2D/2E 와 값이 같다 |
| D3 | 리비전 = xxH (스테핑마다 다름) | CR2F · PCI 08h | §4.1 2160, 2430 | A §6 «리비전» (A:149), A §12 «클래스 코드 + 리비전» (A:285) | vga_regs.c → 0x00. PCI 08h 는 쓰지 않아 0 이다 (vga_device.c s3_pci_init 에 리비전 쓰기 없음) · **구현** (virgerb PCI08) | 되읽기 | 값은 스펙이 정하지 않는다. DB 의 "initially 80H" (17723-17724) 는 /DX 에서 대체됐다. 두 사본(CR2F·PCI 08h)이 일치한다 |
| D4 | CR36 b1-0 = 예약, PCI 부팅으로 하드와이어 | CR36 b1-0 | §4.1 2161 | A §6 «시스템 버스 (R)» (A:169) | init 10b (vga_regs.c). 쓰기는 b1-0 을 보존한다 — A5 잠금이면 b7-2 만, 아니면 전부 무시 (vga_regs.c s3v_ext_crtc_write_ok) · **구현** (virgerb CR36 ro 10b · virgectl) | 되읽기 | |
| D5 | CR36 b3-2 = 00 1-cycle EDO / 01 SGRAM·SDRAM(GX) / 1x 예약 | CR36 b3-2 | §4.1 2162-2165 · §3.1 1640-1644 | A §6 «메모리 페이지 모드 · VL BIOS» (A:170) | init 00 (vga_regs.c) · **해당 없음** (메모리 타이밍) | 관측 불가 | 값 00 은 /DX 에서 유일하게 유효한 값이다 |
| D6 | CR36 b4 = 예약 (VL-Bus 없음) | CR36 b4 | §4.1 2166 | A §6 (A:170) | init 1 (vga_regs.c) · **해당 없음** | 되읽기 | 예약 비트의 읽기 값은 스펙이 정하지 않는다 |
| D7 | 1 MB 프레임버퍼 지원 (CR36 b7-5 = 110) | CR36 b7-5 | §1.9 405 · §4.1 2167 · §1.6 343-363 (해상도 표) | A §6 «메모리 크기» (A:171), A §13 «프레임버퍼 2/4 MB» (A:301) | 4 MB 고정, init 000 (vga_regs.c) · **해당 없음** (보드 구성 선택. 4 MB 구성은 계속 유효하다) | 되읽기 | |
| D8 | I/O 접근 제어 = CR37_0 AND PCI04_0 | CR37 b0 · PCI 04h b0 | §4.1 2168-2170, 2428-2429 | A §6 «CR37 스트랩» (A:172), A §12 «I/O 응답 허용» (A:278) | CR37 init b0=1 (vga_regs.c). vga_pci_io_on vga_device.c — ViRGE 는 CR37 b0 = 0 이면 I/O 꺼짐, 아니면 PCI04 b0; 레거시 VGA 포트 읽기 0xFF · 쓰기 무시 vga_regs.c, 직렬 포트 E8/E2 vbe.c. MMIO 의 VGA 포트 별칭(83B0-83DF)은 I/O 주기가 아니라 게이트 밖 (vga_port_read/write, 83D4/83D5 로 CR37 을 되살린다) · **구현** · virgeres d8_cr37_io_gate · pci04_io_gate (virgerb CR37 은 b0 을 안전상 뺀다) | 부작용 (b0=0 뒤 3C4/3D4 응답) | |
| D9 | 서브시스템 ID 출처 | CR37 b2 (0 = 칩 레지스터, 1 = BIOS ROM C0040-C0043) | §3.9 2063-2104 · §4.1 2171-2173 | A §6 «CR37 스트랩» (A:172), A §12 «서브시스템 ID» (A:290) | CR37 init 0xE5 → b2=1 (vga_regs.c, 애드인 카드 전원값). b2=1 이면 s3v_subsys_sync vga_device.c 가 ROM 40h-43h 를 CR81-84 로 복사해 PCI 2Ch 에 건다 — 구성 읽기 훅이 없어 «읽을 때» 대신 입력이 바뀔 때마다(CR37·CR81-84 쓰기 vga_regs.c · 전원 · ROM 등록 vga_device.c) · **구현** · virgeres d9_pci2c_rom · d9_cr8x_copy | 되읽기 (CR37, PCI 2Ch) | 애드인 카드는 전원을 켜면 b2=1 (2068-2075)이다. 마더보드 설계는 PD10 스트랩으로 0 (2097-2098)이다. VBIOS 가 실행되면 0 으로 되돌린다 (2084-2085) — 우리 open VBIOS 도 s3virge_setup 에서 CR81-84 = 33 53 01 8A 를 쓰고 b2 를 끈다(우리 ROM 의 40h-43h 는 코드라서) |
| D10 | PCI 2Ch-2Fh = CR81-CR84 의 읽기 전용 사본, 전원 기본값 0 | PCI 2Ch · CR81 · CR82 · CR83 · CR84 | §3.9 2049-2061 · §4.2 2597-2662, 2962-2985 | A §12 «서브시스템 ID» (A:290) · **새 행** CR81-84 | PCI 2C-2F = CR81-84 (s3v_subsys_sync vga_device.c — CR81-84 쓰기마다 vga_regs.c, 읽기 전용), CR81-84 는 R/W · **구현** · virgeres d10_mirror · d10_mirror_wr · d10_cr81_rw (virgerb CR81-84) | 되읽기 (CR81-84 ↔ PCI 2Ch) | ★값 자체는 스펙과 맞는다. 86C375 정품 ROM 의 0x40-0x43 은 `33 53 01 8A` 다 (tools/86box/roms/video/s3virge/86c375_1.bin · 86c375_4.bin 직접 확인). 그래서 ROM 적재 결과는 서브벤더 5333 · 서브ID 8A01 = 우리 값이다. 반대로 **우리 open VBIOS** 의 0x40-0x43 은 `40 00 00 FE` 다 (build/s3vbios.inc). 델타의 메커니즘을 글자 그대로 구현하면 우리 ROM 에서는 FE000040 이 나온다. 그래서 open VBIOS 가 CR81-84 = 33 53 01 8A 를 직접 쓰고 CR37 b2 를 끈다 — 정품 ROM 과 우리 VBIOS 둘 다 POST 뒤 8A015333 |
| D11 | CR37 b4 · CR40 b4 · CR52 b2 · CR53 b4-3 의 VL 기본값 · CR58 b3 · SR1C b1-0 · SRD b1 = VL-Bus·VAFC 제거로 예약 | 각 비트 | §1.9 411-418 · §4.1 2154, 2157, 2174, 2178-2180, 2190 | A §6 (A:155, 172), A §7 (A:190, 193), A §10 «피처 커넥터» (A:249) | 원시 저장 · **해당 없음** | — | "Trio64-compatible mode" 제거 (416) 는 핀 호환 구성을 말한다. DB 의 MMFF00_24 CS 설명 (16148-16151) 에만 남아 있다 |
| D12 | DX/GX 모드·핀 배치 표시 | CR6F b0 (0 = DX) | §4.1 2200-2201 | A §11 «메모리 타이밍 스트랩» (A:269) | CR6F 를 init 하지 않아 0 이다 (vga_regs.c init 블록에 없음). 원시 저장 · **구현** (되읽기 0 = DX. virgerb CR6F 는 b0 을 안전상 뺀다) | 되읽기 | 쓰기 가능하다는 점은 DB 의 CR6F 와 같다 |
| D13 | 공정 ID (읽기 전용, xxH) | CR3F (새 레지스터) | §4.2 2546-2559 | **새 행** | 기본값 0, ViRGE 는 CR3F 쓰기를 버린다 vga_regs.c · **구현** · virgeres d13_cr3f_ro (virgerb CR3F 는 값 미판정) | 되읽기 | 값은 스펙이 정하지 않는다 |

#### 1.2 시퀀서 · 클럭 · RAMDAC (Part A 범위)

| # | 변경 | 레지스터·비트 | 델타 근거 | 영향받는 카탈로그 행 | 우리 구현 · 상태 | 검증 채널 | 비고 |
|---|---|---|---|---|---|---|---|
| D14 | 화면 끔이 적용되기까지 최대 3 HSYNC 가 걸릴 수 있음 | SR1 b5 | §4.1 2150-2153 | A §2 «화면 끔» (A:43) | 즉시 적용 (vga_raster.c) · **구현** (즉시 적용은 "up to 3" 안에 든다. virgemix 가 이 규약으로 CR40/CR66 을 쓴다) | 스캔아웃 | |
| D15 | CR40_0 · CR66_0 은 화면 끔이나 수직 귀선 중에만 프로그래밍한다 | CR40 b0 · CR66 b0 | §4.1 2175-2177, 2191-2193 | A §6 (A:154), A §11 (A:266) | — · **해당 없음** (게스트 의무) | — | |
| D16 | DCLK PLL R 필드 3 비트 (SR12_7 추가), 100b = ÷16 | SR12 b7-5 | §3.7 2024-2027 · §4.1 2155-2156 | A §10 «DCLK PLL 값» (A:239), A 요약 «의도적 편차» (A:353) | vga_regs.c `r = SR12[7:5]`, `f >> r` → 100b = ÷16 (적재된 PLL s3v_dclk12/13 기준) · **구현** (virgectl SR15 적재 행) | 타이밍 (3DA 주기) | 101b-111b 는 델타가 정의하지 않는다 (우리는 ÷32/64/128) |
| D17 | DCLK PLL 최대 340 MHz | SR12/SR13 | §3.7 2026 | A §10 (A:239) | vga_regs.c — ViRGE/DX 는 `f <= 340000000u` 까지 PLL 값을 쓴다(Trio64 는 300 MHz 그대로) · **구현** | 타이밍 | 영향은 R=0 이면서 300-340 MHz 인 경우뿐이다. RAMDAC 상한은 170 MHz (주 2, 3161-3164)라 실사용 모드는 그 범위에 들지 않는다 |
| D18 | 170 MHz RAMDAC · DCLK 상한 (스트림 켬 80 MHz, 끔 95 MHz, 클럭 2배 170 MHz) | — | §1.2 301 · 204 · Table 5-7 3142-3164 | A §9 «모드 8» (A:223) | — · **해당 없음** (전기) | 관측 불가 | DB 135 MHz (363) 를 대체한다. 클럭 2배는 "two 8-bit pixels" (3163-3164) 로만 적혀 있어서 15/16bpp ×2 를 정당화하지 않는다 (§2 참조) |
| D19 | BLANK 페디스털 | SR1A b5 (새 레지스터) | §3.5 2010-2015 · §4.2 2443-2485 · Table 5-6 3081-3114 | **새 행** | SR1A 는 저장·되읽기 (virgerb SR1A) · **해당 없음** (아날로그 레벨, 검정 +1.45 mA) | 관측 불가 | |
| D20 | MCLK/DCLK PLL 조정 · 필터 커패시터 테스트 끔 | SR1A b1-0, b3-2, b4 | §4.2 2453-2481 | **새 행** | 저장만 · **해당 없음** (S3 테스트용) | 되읽기 | "This bit must be set to 1 by the BIOS upon reset" (2480-2481) 는 펌웨어 의무다. 우리 open VBIOS(third_party/seabios/vgasrc/s3virge.c)는 SR1A 를 쓰지 않는다 |
| D21 | RAMDAC 출력 전류 | SR1B b2-0 (새 레지스터) | §4.2 2487-2504 | **새 행** | 저장만 · **해당 없음** | 되읽기 | |
| D22 | DAC 절전 · 켜는 시점 | CR86 (새 레지스터) | §4.2 2691-2718 | **새 행** | 원시 저장 · **해당 없음** (아날로그) | 관측 불가 | |
| D23 | 메모리 출력 구동 전류 | CR80 b2-4 (새 레지스터) | §3.8 2029-2040 · §4.2 2561-2595 | **새 행** | 원시 저장 · **해당 없음** | — | |
| D24 | DRAM 속도 (1-cycle EDO 66 MHz) | — | §3.1.2 1764-1766 | — | — · **해당 없음** | — | |
| D25 | SGRAM/SDRAM 모드 레지스터 (GX) | MM8204 b27-29, b31 · CR36 b3-2=01 | §3.1.1 1646-1676 · §4.1 2258-2281 | C §6 «MIU 제어» (C:122) | — · **해당 없음** (GX 전용) | — | |
| D26 | MM8204 b30 = 예약 1, 바꾸지 말 것 | MM8204 b30 | §4.1 2273-2275 | C §6 «MIU 제어» (C:122) | 8204 는 §rb-shadow 저장·되읽기 (vbe.c, 전원 값 0), 읽기는 b30 = 1 을 OR (vbe.c) · **구현** (b10-0 은 쓴 값이 되읽힘 — DRAM 타이밍 효과는 C §6 행) · virgeres mm8204_b30 · mm8204_rw (virgerb MM8204 는 F_NOWRITE) | 되읽기 | ★DB 기본값 00000000H (15306) · "Bits 31-11 Reserved" (15346) 와 충돌하고, /DX 에는 델타가 우선한다 |

#### 1.3 CRTC 동기화 · 레지스터 적재 · 엔진/MMIO 기타 (Part A 범위)

| # | 변경 | 레지스터·비트 | 델타 근거 | 영향받는 카탈로그 행 | 우리 구현 · 상태 | 검증 채널 | 비고 |
|---|---|---|---|---|---|---|---|
| D27 | Synchronization 1 (CR26 을 쓰기 전에 00H 여야 함, CR39=A5 필요) | CR23 (새 레지스터) | §3.2.2 1796-1798 · §4.2 2506-2520 | **새 행** | 원시 저장·되읽기, ViRGE 는 CR39 ≠ A5 이면 쓰기를 버린다 vga_regs.c · **구현** (Synchronization 의 동작 — CR26 앞 순서 — 은 수직 필터가 없어 효과 없음, D36) · virgeres d27_cr23_rw · d27_cr23_a5_gate (virgerb CR23 은 값 미판정) | 되읽기 | |
| D28 | Synchronization 2 (읽기 전용, 예약. BIOS 가 모드 설정마다 00H 를 쓴다. 수직 보간 전 드라이버도 쓴다) | CR26 (새 레지스터) | §3.2.2 1796-1798 · §4.2 2522-2545 | A §3 «속성 인덱스/AFF 읽기 CR24/CR26» (A:92) | 읽기는 CR24 와 같은 AFF·ENV·인덱스를 돌려준다 (vga_regs.c), 쓰기는 원시 저장 · **부분** (DX 의 «예약·읽기 전용» 대신 DB 의 CR24 별칭. virgescn cr26_dx · virgeres d28_cr26 SILENT) | 되읽기 | ★DB 에서 인덱스 26H 는 CR24 의 별칭(ATC 인덱스/AFF 읽기, 8694-8699)이다. 델타는 이것을 "NEW REGISTERS" 에 별개 레지스터로 둔다 (§3 모순 참조) |
| D29 | 레지스터 적재 제어: CR66_5=1 이면 섀도 → 작업 레지스터 적재가 MM81CC_7=1 과 VSYNC 를 기다린다 | CR66 b5 · MM81CC b7 (자동 0) | §3.6 2017-2022 · §4.1 2194-2199, 2209-2213 | A §11 «CR66» (A:266-268), C §6 81CC 행들 (C:111-113) · C §3 «다음 VSYNC 에 반영» (C:54) | CR66 원시 저장 (vga_regs.c). 81CC 원시 저장, b7 은 다음 VSYNC 에서 자동 0 s3v_vsync_tick vbe.c. 섀도/VSYNC 래치는 없다 — 스트림 레지스터는 렌더 시점에 그대로 읽힌다 · **부분** (섀도 → 작업 레지스터 적재 없음. virgeres mm81cc_b7_clr · virgestr 는 CR66 b5 를 지우고 돈다) | 스캔아웃 (프레임 중간 쓰기) · 되읽기 (81CC b7 → 0) | DB 에서 CR66 b5-4 (11454) · 81CC b31-7 (14838) 은 예약이었다 |
| D30 | MM8504 읽기 b31-24 = MM8508_31-24 스크래치 | MM8504 R b31-24 | §4.1 2283-2284 | A §11 MM8504 행들 (A:256-261) · **새 행** | dword 읽기가 MM8508[31:24] 를 b31-24 에 OR 한다 (vbe.c) · **구현** (virgerb MM8504 는 관계를 판정하지 않는다) | 되읽기 | DB 에서는 b31-14 예약 (15600) |
| D31 | 소프트웨어 스크래치 b31-24 ("used by S3 software") | MM8508 (새 레지스터) | §4.2 2917-2939 | **새 행** · A 모순 21 (A:380) | §rb-shadow 저장·되읽기 (vbe.c, 기본값 0) · **구현** (virgerb MM8508 b31-24) | 되읽기 | S3 드라이버가 상태를 여기 보관하면 되읽기가 틀린다 — 드라이버가 쓰는지는 미확인 |
| D32 | 웨이크업 (3C3_0 과 OR) | MM8510 b0 (새 레지스터) | §4.2 2941-2960 | A §1 «VGA 디스플레이 활성 3C3 b0» (A:32) · **새 행** | §rb-shadow 저장·되읽기 (vbe.c) · **부분** (저장만: 3C3 b0 와 OR 한 웨이크업 효과 없음 — 3C3 b0 자체도 저장만. virgeres mm8510_rw · mm8510_or(3C3 b0 = 1 이면 SILENT) · virgerb MM8510 · 3C3) | 되읽기 · 부작용 | |
| D33 | MM8224 b1-0 = 예약 | MM8224 b1-0 | §4.1 2282 | C §7 «주소 타일링 ATC» (C:131) | — · **해당 없음** | — | DB 의 ATC (15475-15483) 는 /DX 에 없다 |
| D34 | 명령 DMA 를 끄기 전에 쓰기 포인터 = 읽기 포인터를 확인하라 | MM8594 b15-2 | §4.1 2285-2286 | C §7 «명령 DMA 쓰기 포인터» (C:138) | 명령 DMA 는 동기 실행이라 끄는 순간 RP = WP 다 (vbe.c) · **해당 없음** (게스트 의무) | — | |

#### 1.4 스트림 프로세서 · FIFO (Part C 범위)

| # | 변경 | 레지스터·비트 | 델타 근거 | 영향받는 카탈로그 행 | 우리 구현 · 상태 | 검증 채널 | 비고 |
|---|---|---|---|---|---|---|---|
| D35 | **8bpp/VGA 컬러 키: 색값 비교 / 인덱스 비교 선택** | MM8184 b29 (0 = 색값, 1 = 인덱스 vs MM8184_7-0) | §1.9 401 · §3.2.6 1892-1899 · §4.1 2202-2205 | C §5 «모드 101 컬러 키» (C:92), «키 값» (C:95), «CC» (C:96), C 요약 갭 6 | b29 저장·되읽기 (vbe.c). 렌더러가 b29 로 가른다 (vbe_render.c): 1 = PEL 마스크 뒤 인덱스 vs [7:0] (CC 정밀도), 0 = CLUT RGB (s3_str_clut_rgb) vs [23:0] (s3_rgb_key_match) — vbe_render.c · **구현** (virgestr ckp_idx · ckp_rgb · ckp_rgb_cc0 · ckp_rgb_cc4) | 스캔아웃 | 전원 기본값 b29=0 (DB 14490 "00000000H") → 기본은 색값 비교다. §2 의 판정 참조. ★우리가 고정해 둔 86Box 트리는 이 분기를 구현한다 (tools/86box/src/src/video/vid_s3_virge.c 인덱스 분기, 5189-5244 CLUT RGB 분기) |
| D36 | 수직 필터링 (보간) | MM81E8 b15 (+ CR23=00 → CR26=00 순서) | §1.9 398 · §3.2.2 1794-1801 · §4.1 2225-2227 | C §4 «세로 확대 = 줄 복제» (C:75), «DDA 세로 누산기» (C:74) | 81E8 b15-13 은 따로 보관해 되읽힌다 (vbe.c `s3_81e8_dx`). 렌더러의 세로 DDA 는 줄 복제뿐이고 b15 를 안 본다 (vbe_render.c) · **부분** (저장만: 보간 없음. virgerb MM81E8) | 스캔아웃 · 되읽기 | ★86Box 도 81E8 을 똑같이 디코드한다 (vid_s3_virge.c). 같은 계보라 오라클 diff 로는 이 손실이 안 잡힌다 |
| D37 | 대역폭 절감 모드 2 (수직 필터 켬) | MM81E8 b14 | §3.2.2 1804-1806 · §4.1 2220-2224 | C §4 (C:74) | 저장·되읽기 (vbe.c) · **구현** (대역폭 효과는 관측 불가. virgerb MM81E8) | 되읽기 | |
| D38 | 대역폭 절감 모드 1 (수직 필터 끔, 줄 ≤ 720 B) | MM81E8 b13 | §3.2.2 1808-1809 · §4.1 2214-2219 | C §4 (C:74) | 위와 같다 (vbe.c) · **구현** (대역폭 효과는 관측 불가. virgerb MM81E8) | 되읽기 | |
| D39 | UV/CbCr 버림 (수직 필터 + 모드 2 일 때) | CR87 b0 (새 레지스터) | §3.2.2 1806-1808 · §4.2 2720-2745 | **새 행** | 원시 저장 (vga_regs.c) · **부분** (저장만: 수직 필터가 없어 UV 버림 효과 없음. virgerb CR87) | 스캔아웃 (줄 버퍼 색) | |
| D40 | 루마만 보간 | MM8190 b31 | §4.1 2206-2208 | C §3 SDIF 행들 (C:47-48) | 8190 원시 저장 (vbe.c) · **부분** (저장만: 루마 보간 없음. virgerb MM8190) | 스캔아웃 · 되읽기 | DB 에서 b31 은 예약 (14578) |
| D41 | **색 조정**: 밝기 (S×2, −256..254) · 대비 (C.CCCC 0-1.9375) · 색조/채도 (SAT·cos A, SAT·sin A) · 각 활성 비트. YUV 2차 전용 | MM819C (새 레지스터) b7-0, b12-8, b15, b20-16, b28-24, b31 | §1.9 400 · §3.3 1901-1957 · §4.2 2844-2915 | **새 행** · C §3 «YUV→RGB 색공간 변환» (C:55) | §rb-shadow 저장·되읽기 (vbe.c). 2차 YUV 경로(vbe_render.c s3_sec_pixel)는 있으나 819C 를 안 본다 · **부분** (저장만: 밝기·대비·색조/채도 미적용. virgerb MM819C, virgestr 는 819C=0 으로 돈다) | 스캔아웃 · 되읽기 | RGB 2차에서는 반드시 꺼야 한다 (1903-1905). 우리는 YUV 2차가 없어서 지금 픽셀 효과가 0 이다. 식은 계수 표기만 있고 적용 순서·클램프는 스펙이 말하지 않는다 |
| D42 | 스트림 FIFO 크기: 64 슬롯 (8 가지 분할) / 90 슬롯 2차 (수직 필터 끔, 00010) · 임계값은 2 또는 4 슬롯 단위 | MM8200 b4-0, b10-6, b16-12 | §4.1 2228-2257 | C §6 «FIFO P/S 경계» (C:120), «FIFO 2차/1차 임계값» (C:121) | §rb-shadow 저장·되읽기, 기본값 00010400H (vbe.c) · **구현** (FIFO 분할 효과는 대역폭 — 관측 불가. virgerb MM8200) | 되읽기 | DB 의 "24 8-byte slots" (4249-4256, 15262-15270) 는 /DX 에서 대체됐다 |
| D43 | 전체 스트림 모드의 FIFO 가져오기 시작을 블랭킹 뒤로 자동화 + 지연 | CR85 b2-0 (새 레지스터) | §3.2.5 1877-1883 · §4.2 2664-2690 | **새 행** | 원시 저장 · **해당 없음** (메모리 대역폭) | 관측 불가 | 다른 스트림 모드는 Trio64V+ 처럼 CR3B 를 쓴다 (1882-1883) |
| D44 | 2차 스트림 N 값 | CR72 b7-0 | §3.2.5 1885-1887 | **새 행** | 원시 저장 · **해당 없음** (대역폭) | 관측 불가 | §4.2 에 레지스터 정의가 없다 (§3 모순 g) |
| D45 | 1차/2차 FIFO 가져오기 길이 L1/L2 (11 비트, 활성 비트) | CR90-CR93 (새 레지스터) | §3.2.5 1889-1891 · §4.2 2748-2843 | **새 행** | 원시 저장 · **해당 없음** (대역폭) | 관측 불가 | |

#### 1.5 LPB (Part C 범위) — 우리 LPB 동작은 통째로 없다 (FF00 · FF08-FF14 · FF1C · FF24-FF2C · FF34 는 §rb-shadow 저장·되읽기 vbe.c, FF20 은 DDC, FF04 상태·FF18·FF40 은 FFFFFFFF)

| # | 변경 | 레지스터·비트 | 델타 근거 | 영향받는 카탈로그 행 | 우리 구현 · 상태 | 검증 채널 | 비고 |
|---|---|---|---|---|---|---|---|
| D46 | 새 가로 데시메이션 (YUV 4:2:2 전용, 비트당 Y 하나, 1 = 버림, 상·하 워드마다 0 의 개수가 짝수) | MMFF00 b7 · MMFF2C | §1.9 399-401 · §3.2.1 1772-1792 · §4.1 2322-2324, 2426 | C §8 «가로 데시메이션» (C:171) · **새 행** FF00_7 | FF00 · FF2C 저장·되읽기 (vbe.c) · **해당 없음** (LPB 장치 없음 — 건너편 칩이 없어 관측할 동작이 없다) | VRAM 산출 (통과 모드) | FF00_7=0 이면 DB 방식 그대로다 |
| D47 | 통과 모드의 자동 HSYNC/VSYNC 생성 | MMFF00 b14 · MMFF28 b11-0 (px/2) · b24-16 | §3.2.3 1819-1829 · §4.1 2325-2333, 2404-2425 | C §8 «LPB 모드 100 호스트 통과» (C:150), «비디오 데이터 오프셋» (C:170) | FF00 · FF28 저장·되읽기 (vbe.c) · **해당 없음** (LPB 장치 없음 — 건너편 칩이 없어 관측할 동작이 없다) | VRAM 산출 (통과 모드 — 외부 장치 없이 시험할 수 있다) | Video 8/16 모드에서는 FF28 원래 정의가 유효하다 (2408-2410, 2423-2425) |
| D48 | Video HSYNC (HS 입력으로 줄 리셋) | MMFF00 b20 | §4.1 2334-2341 | **새 행** | — · **해당 없음** (외부 비디오 입력 없음) | 관측 불가 | |
| D49 | 비디오 FIFO 임계값 3 비트 (1/2/4/6/8/10/12/14 슬롯) | MMFF00 b23-21 | §4.1 2342-2363 | C §8 «VFT» (C:157) | FF00 저장·되읽기 (vbe.c) · **구현** (동작 효과는 대역폭뿐 — 관측 불가. virgerb MMFF00 은 F_NOWRITE 라 판정 안 함) | 되읽기 | DB 의 b22-21 (16126-16134) 을 넓힌 것이다. 000-011 의 뜻은 같다 |
| D50 | 홀/짝 필드 검출 (SAA7110 규약) · 표시 (R) · 반전 | MMFF00 b28 (R) · b29 · b30 | §1.9 410 · §3.2.4 1831-1863 · §4.1 2364-2379 | **새 행** | FF00 저장·되읽기 (vbe.c) · **해당 없음** (LPB 장치 없음 — 건너편 칩이 없어 관측할 동작이 없다) | 되읽기 (b29/b30). b28 은 관측 불가 (입력 없음) | |
| D51 | LPB/비디오 FIFO 포인터 · 플러시 · 프레임 버림 상태 | MMFF04 b4, b7-5, b10-8, b18-14, b27-23, b28 | §4.1 2380-2403 | C §8 «LPB 출력 FIFO 상태» (C:160), «비디오 FIFO 0/1» (C:161) | **해당 없음** (LPB 장치 없음 — 건너편 칩이 없어 관측할 동작이 없다) | 되읽기 | 대부분 "test purposes only" 다. DB 의 예약 칸 (10-4, 19-14, 28-23; 16174-16250)을 채운 것이라 충돌은 없다 |
| D52 | Video 16 YUV 핀 연결 (SAA7110) | — | §3.10 2106-2140 | — | — · **해당 없음** (핀) | — | |

#### 1.6 S3d 3D 엔진 (Part B 범위) — 3D 레지스터 파일(B000-BFFF, vbe.c)과 3D 엔진(s3d_3d.c)이 있다

| # | 변경 | 레지스터·비트 | 델타 근거 | 영향받는 카탈로그 행 | 우리 구현 · 상태 | 검증 채널 | 비고 |
|---|---|---|---|---|---|---|---|
| D53 | **ViRGE/DX 모드 선택**과 logD 계산: 0xx = ViRGE 호환 (전원 기본값), 100-111 = DX 모드 (D 변경 없음 / L0−fastlog2 D ×1, ×2, ×1.5) | MMB508 b31-29 | §3.4 1990-2002 · §4.1 2309-2313 | B §12 «TBU B508» (B:271), B §10 «MIPMAP LEVEL SIZE» (B:207) | s3d_3d.c (B508_31 = DX 모드, b31-29 = logD 방식), tex_lod (100 = D 그대로, 101/110/111 = L0 − k·fastlog2 D) · **구현** (fastlog2·D·L0 고정소수점은 스펙 침묵 — 우리 추정, s3d_3d.c. virge3d dx_gour_rect16 · dx_tex_persp · dx_zcmp4_zFFFF) | VRAM 산출 | 전원을 켜면 호환 모드다 (2002-2003). 그래서 DB019-B 기준 B 부 행은 B508_31=0 에서 그대로 판정 기준이다 |
| D54 | logD 의 L0 상수 | MMB504 b31-22 | §3.4 1998-2000 · §4.1 2294-2295 | B §12 «TBV B504» (B:270) | s3d_3d.c `l0 = B504[31:22]` → tex_lod · **구현** (L0 형식 U4.6 은 스펙 침묵 — 추정) | VRAM 산출 | §3 모순 a (31-21 vs 31-22) |
| D55 | Fast Bilinear 필터 (옛 V2TPP 자리) | MMB500 b14-12 = 101 | §1.9 418 · §3.4 1965-1980 · §4.1 2287 | B §10 «TEX FLTR 101 V2TPP» (B:213) | s3d_3d.c (filter ≥ 5 → 쌍선형, 두 모드 모두) · **구현** (가중치는 스펙 침묵. virge3d fltr_fastbil SILENT) | VRAM 산출 | 이 재정의에는 B508_31 조건이 없다 → 호환 모드에서도 101 = Fast Bilinear 로 읽힌다 |
| D56 | DX 모드 제약: 원근 없는 텍스처 삼각형 (CMD 0001 · 0010) 예약, 감싸기 끔 (B500_26=0) 미지원, 테두리색 B4F0 무의미 | MMB500 b30-27, b26 · MMB4F0 | §3.4 2004-2007 · §4.1 2288-2290 | B §10 «3D CMD 0001/0010» (B:240-241), «TWE» (B:238), B §9 «TEX_BDR_CLR» (B:186), B §13 «텍스처 테두리색» (B:313) | **§dx-nonpersp: DX 모드 CMD 0001/0010 도 그린다** — 제조사 Direct3D HAL 이 DX 모드에서 이 명령으로 그린다 (DH4PK 항해 화면 풍향·키 상자, B508=80003f00). 책보다 앱 · 86Box 도 그린다. U/V 는 호환 형식 그대로 (HAL 이 두 모드에서 같은 값을 씀 — 트레이스), TBU/TBV 는 무시 (HAL 이 다시 안 써서 앞 원근 삼각형의 값이 남음 — 우리 선택), (DX 모드는 늘 감싸기 → 테두리색 이 안 쓰인다) · **구현** (virge3d dx_tex_persp · 호환 모드 tex_border) | VRAM 산출 | 호환 모드에서는 DB 의 뜻 그대로다 |
| D57 | DX 모드 형식 변경: B504/B508 b19-0 (상위 4 비트 0, 소수 0) · B51C/B520/B528/B52C = S23.8 · B534/B538 = U23.8 | MMB504 · MMB508 · MMB51C · MMB520 · MMB528 · MMB52C · MMB534 · MMB538 | §3.4 2007-2008 · §4.1 2291-2293, 2306-2308, 2314-2321 | B §12 «TBV · TBU · TdVdX · TdUdX · TdVdY · TdUdY · TVS · TUS» (B:270-283) | 원근 나눗셈 시프트만 DX 형식으로 갈린다 (s3d_3d.c `dx_mode ? 8 : 12`, 86Box _375 계보). TBU/TBV b19-0 은 두 모드 같은 `<< 11` · **부분** (B504/B508 b19-0 DX 형식 «상위 4 비트 0, 소수 0» 의 별도 해석 없음. virge3d dx_tex_persp 는 TBU/TBV b19-0 = 0 만 판정) | VRAM 산출 | §3.4 는 MMB50C 도 바뀐다고 적지만 §4.1 에는 MMB50C 가 없다 (§3 모순 b) |
| D58 | 성능 향상 (원근 보정 점 샘플 ~4×, 쌍선형 ~2×, UV 2 클럭마다 1 세트, logD 를 선형 보간 뒤에, UV 범위 2048) | — | §1.3 309-315 · §1.9 397 · §3.4 1959-1973 | — | — · **해당 없음** (성능). "UV 범위 2048" 과 "logD after interpolation" 의 의미 변화는 D53/D57 형식에 들어 있다 | — | "completely ViRGE software compatible" (1961-1962) |

### 2. 기존 카탈로그 정정

#### 2.1 Part A 가 «의도적 편차(/DX)» 로 표시한 항목

| A 행 | 이전 판정 | 델타 근거 | 새 판정 |
|---|---|---|---|
| CR2D · CR2E = 8A/01 (A:148, A:351) · PCI 02h = 8A01 (A:277) | 부분 (의도적 편차) | 2158-2159, 2427 | **스펙 정합 → 구현.** DB §13.3 의 탐지 루틴 (`cmp al,31h`, 5624) 은 86C325 전용이다. A:305 의 "CR2E=01 (탐지 실패)" 는 /DX 에는 해당하지 않는다 |
| CR2F = 00 (A:149, A:352) | 부분 (의도적 편차, 스펙 80H) | 2160, 2430 "xxH (varies with stepping)" | **값을 스펙이 정하지 않음 → 구현.** CR2F 와 PCI 08h 가 일치한다 |
| SR12 R 필드 3 비트 (A:239, A:353) | 의도적 편차 (스펙 b7 예약) | 2026-2027, 2155-2156 | **스펙 정합 → 구현.** 101b-111b 는 델타가 말하지 않는다. PLL 상한 340 MHz (2026) — D17 구현 |
| PCI 2Ch = 8A015333 (A:290, A:354) | 부분 (스펙상 0, 86Box 계보 편차) | 2049-2104, 2962-2985 | **구현** (D9 · D10: 2Ch = CR81-84 거울 · CR37_2 ROM 40h 복사 · 우리 VBIOS 가 CR81-84 를 씀). DB 의 "0" 은 대체됐다. /DX 의 2Ch 는 CR81-84 의 사본이고, 정품 86C375 ROM 이 C0040-43 (=33 53 01 8A) 에서 채운다 |
| CR67 0111 → 24bpp, 0010/0100 수용 (A:225, A:355) | 의도적 편차 (스펙 reserved) | 델타에 CR67 항목 없음 (§4.1 2147-2430 전체) | **델타가 말하지 않음 → 여전히 편차** (86Box 계보) |
| 15/16bpp 폭 절반 + 클럭 ×2 (A:224, A:355) | 스펙 침묵, 86Box 계보 | 델타에 없음. Table 5-7 주 2 (3161-3164) 의 클럭 2배는 "two 8-bit pixels" 뿐이다 | **델타가 말하지 않음 → 여전히 계보 의존.** 델타의 유일한 문장은 8bpp 클럭 2배 (모드 8) 를 말하고, 15/16bpp ×2 를 뒷받침하지 않는다 |
| CRTC 인덱스 8 비트 (A:356) | 스펙 일치 | 델타는 CR72 · CR80-87 · CR90-93 을 새로 정의한다 (≥ 0x80) | **확인 강화** — /DX 는 0x80 이상 인덱스를 실제로 쓴다. 7 비트 마스크였다면 CR80-93 이 CR00-13 으로 별칭됐을 것이다 |

#### 2.2 그 밖의 Part A 행

- **A:92 CR24/CR26 (속성 인덱스 읽기)**: /DX 에서 인덱스 26H 는 Synchronization 2 (2522-2545) 다. 행을 둘로 나눈다. CR24 는 DB 대로 ATC 인덱스/AFF 를 읽는 레지스터로 남고 **구현**이다 (vga_regs.c, virgescn cr24_idx_affidx). CR26 은 델타의 예약 레지스터이고 지금 CR24 와 같은 값으로 읽힌다 = **부분** (virgescn cr26_dx SILENT).
- **A:172 CR37**: b0 = I/O 접근 제어 (PCI04_0 과 AND) 이고 b2 = 서브시스템 ID 출처다 (2168-2173). 두 비트 모두 구현 (D8 · D9, virgeres d8_cr37_io_gate · d9_*). A 가 지적한 b7 모순 (A:379) 은 델타가 말하지 않는다.
- **A:278 PCI 04h b0**: CR37_0 과 AND 한다 (2428-2429). 레거시 포트 게이트가 있다(vga_pci_io_on) — A §12 행 **구현**.
- **A:169 CR36 b1-0**: "Reserved - Hardwired" (2161) 다. 쓰기 가능하므로 부분으로 남는다. **A:171 CR36 b7-5**: 110 = 1 MB 값이 추가됐다. 4 MB 는 그대로 유효하다.
- **A:256-261 MM8504**: 새 행 «읽기 b31-24 = MM8508 스크래치» 를 추가한다 — **구현** (vbe.c, D30).
- **A:266-268 CR66**: 새 행 b5 «레지스터 적재 제어» 를 **부분** 으로 추가한다 (D29 — 81CC b7 자동 0 은 구현, 섀도 적재는 없음).
- **A:269 CR6F**: b0 = DX/GX 표시 (D12) 이고 되읽기 0 이라 **구현**이다.
- **A:32 3C3 b0**: MM8510_0 과 OR 된다 (D32). 둘 다 저장·되읽기만 되고 효과가 없다.
- **A:380 모순 21 ("bit 0 of MM8508", DB 7323)**: /DX 의 MM8508 은 "Software Scratch" 이고 b23-0 은 예약이다 (2917-2932). 그러니 7323 의 MM8508 은 /DX 에서도 향상 모드 비트가 될 수 없다. MM850C 의 오기라는 A 의 판단이 강해진다.
- **A:223 모드 8 (클럭 2배 8bpp)**: /DX 의 클럭 2배 상한은 170 MHz (85 MHz × 2 픽셀, 3163-3164) 다. 1600×1200×8 (§1.6 362-363) 에 필요한 경로라 이 공백의 무게가 커진다.

#### 2.3 Part B

- **B:213 TEX FLTR 101**: V2TPP 가 아니라 **Fast Bilinear** 다 (1975-1980, 2287). V2TPP 는 지원하지 않는다 (418). **구현** (s3d_3d.c, 가중치 스펙 침묵 — D55).
- **B:240-241 3D CMD 0001/0010 · B:238 TWE · B:186 / B:313 TEX_BDR_CLR**: 판정은 B508_31 에 따라 갈린다. =0 (전원 기본) 이면 DB 의 뜻이고, =1 이면 예약/무의미하다 (2004-2007, 2288-2290). 두 모드 모두 **구현** (s3d_3d.c — D56).
- **B:270-283 (TBV · TBU · TdVdX · TdUdX · TdVdY · TdUdY · TVS · TUS)**: 각 행에 «DX 모드 형식» 열을 더한다 (D57). TBV 는 b31-22 L0, TBU 는 b31-29 모드다. **B:272 TdWdX (B50C)** 는 §3.4 와 §4.1 이 갈린다 (§3 모순 b).
- **B:207 MIPMAP**: DX 모드에서는 logD = L0 − k·fastlog2 D 다 (1990-2000). 밉맵 레벨 선택 식이 바뀐다.
- 3D 엔진 s3d_3d.c 가 두 형식을 B508_31 로 가른다 (머리 주석 D9). 남은 것은 D57 의 TBU/TBV b19-0 DX 형식이다. /DX 드라이버의 Direct3D HAL 은 B508_31=1 을 켠다 (DH4PK 트레이스 B508 = 80003f00).

#### 2.4 Part C

- **C:92 / C:95 / C:96 / C 요약 갭 6 — 8bpp 컬러 키 «인덱스 vs CLUT RGB» 미결 문제: 델타가 해결한다.**
  - 델타 §3.2.6 (1892-1899):
    > "The following register bit adds flexibility to the color keying capability for VGA and 8-bit enhanced modes.
    > MM8184_29
    > 0 = Color keying based on color value for VGA and 8-bit enhanced modes
    > 1 = Color keying based on comparison of color index value with the value specified in MM8184_7-0"
  - §4.1 (2202-2205): "MM8184 29 Color Keying on Index — 0 = Color keying based on color value / 1 = Color keying based on comparison of color index value with value specified in MM8184_7-0".
  - §1.9 (401): "Color keying can be based on the index or color value for 8 bpp modes".
  - **판정**: 두 해석이 다 맞고, 어느 쪽인지는 **b29 가 고른다**. b29=0 (전원 기본값, DB 14490 "Power-on Default: 00000000H") 이면 색값 비교다. 이것은 DB 3860-3865 (RGB-8 은 CLUT 를 거친 뒤 스트림 프로세서로 감) 와 4217-4219 ("MM8184_23-0 with a specific RGB 8.8.8 color value") 의 읽기와 같다. 그래서 /DX 에서도 **기본은 CLUT 출력 RGB 비교**다. 인덱스 비교는 게스트가 b29=1 을 켰을 때만이고, 비교 대상은 MM8184_7-0 이다.
  - **우리 코드**: b29=1 인덱스 비교, b29=0 CLUT RGB 비교 (vbe_render.c `by_idx`). D35 는 **구현** (virgestr ckp_idx · ckp_rgb · ckp_rgb_cc0 · ckp_rgb_cc4).
  - 86Box (tools/86box 의 vid_s3_virge.c `s3_virge_colorkey`) 도 /DX 에서 b29 로 가른다 — b29 면 인덱스 비교, 아니면 `vgapal[index] << 2` 로 RGB 를 만들어 3 채널 비교.  델타와 86Box 가 같은 답이다(계보 독립 여부는 따로).
  - 델타가 말하지 않는 것: 인덱스 비교에 CC 정밀도 (8184[26:24]) 를 적용하는지 (86Box 는 적용한다: 5188 `>> shift`). 색값 비교에서 6 비트 DAC 를 8 비트로 늘리는 방법 (86Box 는 `<< 2`). 3C6 PEL 마스크를 비교 전에 적용하는지 (우리는 적용한다: vbe_render.c).
- **C:74 DDA 세로 81E8**: b13-15 가 새로 생겼다 (D36-D38). 따로 보관해 되읽힌다 (vbe.c, virgerb MM81E8). 86Box 는 여전히 잃는다. 보간 동작(b15)은 없다.
- **C:75 세로 확대 = 줄 복제**: /DX 에서는 81E8_15=0 일 때만 맞는 설명이다. =1 이면 보간이다 (1800-1802). 보간 식은 스펙이 말하지 않는다.
- **C:47-48 · C:55 YUV**: 8190_31 (루마만 보간) 과 MM819C (색 조정) 를 YUV 경로의 일부로 더한다. YUV 2차 경로는 있지만 (vbe_render.c) 둘 다 저장만이라 효과 0 이다.
- **C:120-121 FIFO 8200**: "24 슬롯" 은 /DX 에서 틀린 설명이다. 64 슬롯 (+ 90 슬롯 2차) 이고 인코딩 표가 다르다 (2228-2248). 예: DB 01000 = 16/8 이지만 /DX 01000 = 40/24 다. C:121 이 지적한 기본값 모순 (00010400H, DB 15254) 은 /DX 에서 다시 계산해도 남는다: b4-0=00000 → 2차 슬롯 0, b10-6=0x10 → 2차 임계값 32 슬롯. 델타는 새 기본값을 주지 않는다.
- **C:122 MIU 8204**: "기본값 0" 은 /DX 에서 b30=1 이다 (D26). b27-29 · b31 은 GX 전용이다.
- **C:111-113 81CC**: b7 «Enable Register Load» 를 새 행으로 둔다 (D29).
- **C:131 8224 ATC**: /DX 에서 예약이다 (2282) → **해당 없음**.
- **C:157 VFT**: FF00[23:21] 로 넓어졌다 (D49). **C:171 FF2C**: FF00_7 에 따라 두 방식이다 (D46). **C:170 FF28 · C:150 통과 모드**: 자동 동기 (D47). **C:160-161 FF04**: 새 상태 비트들 (D51).
- **C:14 CR67=01 (VGA 1차 + 스트림)**: §3.2.6 는 b29 를 "VGA and 8-bit enhanced modes" 에 적용한다. 그래서 이 모드의 키 판정도 D35 를 따른다.

### 3. 요약

#### 3.1 상태별 행 (§1 표, D1-D58 = 58 행 — 행마다 상태 하나)

| 상태 | 행 |
|---|---|
| 구현 (25) | D1 D2 D3 D4 D8 D9 D10 D12 D13 D14 D16 D17 D26 D27 D30 D31 D35 D37 D38 D42 D49 D53 D54 D55 D56 |
| 부분 (8) | D28 D29 D32 D36 D39 D40 D41 D57 |
| 없음 (0) | — |
| 해당 없음 (25) | D5 D6 D7 D11 D15 D18 D19 D20 D21 D22 D23 D24 D25 D33 D34 D43 D44 D45 D46 D47 D48 D50 D51 D52 D58 |

- «부분» 중 «저장만» 7 행: D28 D32 D36 D39 D40 D41, 그리고 D29 (81CC b7 자동 0 은 구현, 섀도 적재 없음).  나머지 D57 (TBU/TBV b19-0 DX 형식).
- D46 · D47 · D50 · D51 은 «해당 없음 (LPB 장치 없음)».
- /DX 기능 중 의미까지 구현된 것: MM8184 b29 키 선택(D35) · DX 3D 모드(D53-D56) · CR37 I/O 게이트·서브시스템 ID(D8-D10) · 대역폭 비트 되읽기.  없는 기능: 수직 필터 보간 · 색 조정 · 루마 보간 · 적재 섀도.

#### 3.2 게스트 영향 순 상위 공백 (Win95 ViRGE/DX 드라이버 4.10.01.2122 · DirectDraw/DCI 오버레이 · Direct3D)

1. **D57 DX 모드 텍스처 형식** — TBU/TBV b19-0 은 두 모드 같은 `<<11` 이다(원근 나눗셈 시프트만 모드별).  /DX 드라이버의 D3D HAL 은 B508_31=1 을 켠다 (DH4PK).
2. **D36-D41 수직 필터 · 색 조정 · 루마 보간** — 되읽기(81E8 b13-15 · 819C)는 되고 동작(보간 · 색 조정)은 없다.  YUV 오버레이를 쓰면 바로 걸리는 /DX 항목들이다.
3. **D29 CR66_5 + MM81CC_7** — 더블 버퍼 플립의 적재 시점.  81CC b7 은 다음 VSYNC 에서 0 으로 돌아온다(virgeres mm81cc_b7_clr) — «b7 이 0 으로 돌아오는가» 를 폴링하는 드라이버는 멈추지 않는다.  섀도 → 작업 레지스터 적재 시점은 없다(늘 즉시 적용).

#### 3.3 모순

**델타 내부**

- a. L0 필드 폭: "MMB504_31-22" (1998, 2294) ↔ "the new MMB504_31-21 bits" (2004).
- b. 형식이 바뀌는 레지스터 목록: §3.4 "MMB504, MMB50C, MMB51C, …" (2007-2008) ↔ §4.1 은 MMB504 · **MMB508** b19-0 (2306-2308) 을 적고 MMB50C 는 없다.
- c. 채도 범위: "−2 to 1.875" (1941, 1949) ↔ "−2 to 1.85" (2885, 2903). SF.FFF 5 비트 2 의 보수라면 1.875 가 맞다.
- d. 대비: "can vary from 0 to 1.9375" 인데 "The value is in 2's complement format" (1921-1922 · 2866-2869). 부호 없는 범위와 2 의 보수 표기가 함께 있다.
- e. MM8508: "A read of this register yields the same data in bits 13-0 as a read of MM8504" (2922) ↔ 비트 그림·"Bits 23-0 Reserved" (2930). 방향은 MM8504 행 "bits 31-24 display the scratch field values in MM8508_31-24" (2283-2284) 과 반대다.
- f. CR26: "Read Only" (2524) ↔ "The BIOS must write 00H to this register … Drivers should write 00H" (2527-2529).
- g. CR72: §3.2.5 (1885-1887) 에만 있다. §4.2 New Registers 에는 정의·기본값이 없다.
- h. CR92: "See the description of the **primary** stream L2 parameter in the description for CR93" (2806-2807) — secondary 의 오기다.
- i. MM8200: 90 슬롯 FIFO 는 표에서 2차에만 배정된다 ("00010 = Primary Stream = 64 slots; Secondary Stream = 90 slots", 2245-2246). 그런데 b16-12 는 "F = … 4 if [the primary stream] is using the 90-slot FIFO" (2254-2256) 라고 한다.
- j. 그림 번호: "This is shown in Figure 3-2" (1844) → 실제는 Figure 3-3 (1857). "shown in Figure 3-3" (2109) → 실제는 Figure 3-4 (2131).
- k. Video 16 배선 "UV[7:0] → LD[15:7]" (2117) 은 LD[7:0] 과 비트 7 이 겹친다 (LD[15:8] 의 오기).
- l. DCLK 상한: Table 5-7 "DCLK Cycle Time (Enhanced Mode) min 12.5 ns" (=80 MHz) ↔ 주 2 "With the Streams Processor disabled and single clocking, the maximum DCLK is 95 MHz" (3161-3163).
- m. (표기) MMB508 모드 이름 "ViRGE/xX" (1993-1996) ↔ "ViRGE/DX or GX" (2310-2313). §1.9 "V2tpp mode (MMB500_14-12 = 101b" (418) 은 괄호가 닫히지 않았다.

**델타 ↔ DB019-B** (모두 /DX 에는 델타가 우선한다. 의미가 충돌하는 것만 적는다. 예약 칸을 채운 것은 뺐다)

- CR26: DB 는 인덱스 24H/26H 를 ATC 인덱스 읽기의 별칭으로 둔다 (8694-8699) ↔ 델타는 26H 를 별개의 "NEW" Synchronization 2 로 둔다 (2522-2545).
- MM8204 기본값: DB 00000000H (15306) · b31-11 예약 (15346) ↔ 델타 b30 = 예약 1 (2273-2275).
- MM8200 FIFO: DB 24 슬롯 · 5 가지 인코딩 (4249-4256, 15262-15270) ↔ 델타 64/90 슬롯 · 9 가지 (2228-2248). 같은 인코딩이 다른 분할을 뜻한다 (01000: 16/8 ↔ 40/24).
- MMB500_14-12=101: DB V2TPP (13290) ↔ 델타 Fast Bilinear (2287).
- MM8224_1-0: DB 주소 타일링 ATC (15475-15483) ↔ 델타 예약 (2282).
- PCI 2Ch: DB 는 레지스터가 없다 ("returns 0 for the first 64 bytes" 범위, 16735-16736) ↔ 델타 서브시스템 사본 (2962-2985).
- SR12_7: DB 예약 (9822) ↔ 델타 R 의 3 번째 비트 (2155-2156).
- CR2D/2E/2F · PCI 02h/08h: DB 56/31/80H · 5631 ↔ 델타 8A/01/xx · 8A01.
- CR36 b1-0: DB 읽기 전용 버스 표시 (10492-10496) ↔ 델타 예약·PCI 고정 (2161).
- MM8508: DB §15.5 "bit 0 of MM8508" 을 향상 모드 비트로 쓴다 (7323) ↔ 델타의 MM8508 은 스크래치이고 b23-0 은 예약이다 (2917-2932).
- RAMDAC: DB 135 MHz (363) ↔ 델타 170 MHz (204, 301).
- 컬러 키: DB 는 RGB-8 1차의 키를 RGB 8.8.8 비교로만 적는다 (4217-4219) ↔ 델타는 b29 로 인덱스 비교를 더한다 (1892-1899). 기본값 b29=0 에서는 두 문서가 일치하므로 충돌이 아니라 확장이다.

---

## 남은 없음·부분 (잔여 항목)

한 줄 = 기능 · 레지스터 · 스펙 줄 · 빠진 것.  상세·file:line 은 각 행에.  «보류/모호» = 책이 정하지 않거나
스스로 모순이라 우리 선택을 적어 둔 것.

### 부 A — 없음 (0) · 보류 (3)

- §6 메모리 상단 (텍스트+향상) · CR3A b3 · 10624 · 보류 (모호 — 주소 b13 → 영역 안 위치·평면 배치 침묵)
- §3 수평 블랭크 끝 bit 7 · CR3 / CR5D b3 · 8048 · 보류 (책 모순 «EHB 끝 비트» ↔ «64 DCLK 연장», virgescn cr5d_b3_ehb6 SILENT)
- §3 확장 수평 오버플로 · CR5D · 11291 · 보류 (b3 만 — 위 행과 같은 모순; b1/b2 는 구현)

### 부 A — 부분 (34)

- §1 상위 64K 페이지 선택 · 3C2 b5 · 7546 · 저장만 (vgastd misc_b5_* SILENT)
- §1 HSYNC/VSYNC 극성 · 3C2 b6/b7 · 7550 · 저장만 (관측 불가)
- §1 비디오 피드백 MUX · 3?A b5-4 · 7647 · 향상 모드만 토글 (텍스트·16 색 평면 그래픽·모드 13h 는 빔 위치)
- §1 VGA 디스플레이 활성 · 3C3 b0 · 7657 · 저장만 (vgastd p3c3_b0 SILENT)
- §2 시리얼라이저 2/4 로드 · SR1 b2/b4 · 7772 · 7790 · 8bpp 경로 b4 무시, 텍스트 경로 미적용
- §3 수평 표시 끝 · CR1 (+CR5D b1) · 7998 · CR43 b7 폭 미반영 (CR5D b1 레거시 폭은 구현 — virgescn cr5d_b1_width SILENT, 2304 px > 1600 px)
- §3 디스플레이 인에이블 스큐 · CR3 b6-5 · 8055 · 저장만 (vgastd cr3_skew* SILENT)
- §3 수평 동기 시작/끝·스큐 · CR4/CR5 · 8083 · 저장만
- §3 논리 화면 폭 · CR13 / CR31 b3 · 8486 · doubleword 강제가 레거시 line_offset 에 없음
- §3 4문자마다 카운트 · CR14 b5 · 8507 · 평면 그래픽만, 텍스트·8bpp 미적용
- §3 수직 블랭크 끝 · CR16 · 8557 · 테두리 경로 7 비트 (활성 영역 블랭크는 8 비트)
- §3 수직 총계 2배 · CR17 b2 · 8602 · 타이밍만 ×2, 렌더러 줄 수는 그대로
- §3 워드 모드 /2 · CR17 b3 · 8611 · 평면 그래픽만, 텍스트·8bpp 미적용
- §3 인터레이스 귀선 시작 · CR3C · 10680 · 저장만
- §3 수평 카운터 2배 · CR43 b7 · 10794 · 타이밍만, 폭·블랭크 효과 없음
- §4 홀짝 체인 · GR6 b1 · 9017 · 저장만
- §6 VGA 256K 랩 · CR32 b6 · 10312 · 스캔아웃만, CPU 랩 없음 (CPU 랩은 책 침묵)
- §6 스트랩 비트 · CR37 · 10548 · 전원값 b3=0 이 스펙의 외부 클럭 테스트 모드
- §7 향상 모드 메모리 매핑 · CR31 b3 · 10259-10265 · doubleword 강제가 레거시 line_offset 에 없음
- §7 선형 창 크기 · CR58 b1-0 · 11187-11191 · ViRGE 1/2 MB 창이 4 MB 전체를 디코드 (64K 는 구현, 1/2 MB 자르기는 Trio64 만)
- §7 64K 창 + CR6A 페이지 · CR58=00 · 11262-11264 · 5871-5875 · CR59 b1-0/CR5A 로 정한 위치 미사용
- §7 MMIO 전용 · SR9 b7 · 9599-9604 · 저장만 (PIO 차단은 Trio64 엔진 포트만; ViRGE «확장 레지스터용 PIO» 책 침묵)
- §9 모드 8 · CR67=0001 · 11504 · 3430-3445 · DCLK÷2 면제만, VCLK 당 2 픽셀 꼴 없음
- §9 스트림 모드 01 · CR67 b3-2 · 11493-11500 · 배경만, 2차 합성 없음 (cr67_01_sec SILENT)
- §9 클럭 2배 허용 · SR18 b7 · 10095-10100 · ÷2 면제 조건으로만
- §10 전원 기본값 · SR10/11 · 9748-9750 · MCLK 45 MHz 전원값 없음
- §10 DPMS · SRD b7-4 · 9722-9732 · 저장만
- §11 향상 기능 허용 · MM850C b0 · 15717-15721 · 되읽기만, 엔진 게이트 없음
- §11 읽기 DMA 리셋 · MM850C b1 · 15723-15728 · 저장만 (비디오 DMA 없음)
- §11 향상 기능 허용 (CR) · CR66 b0 · 11424-11428 · 저장만
- §12 장치 ID · PCI 02h · 16765-16776 · 의도적 편차(/DX 8A01)
- §12 Command 기본값 · PCI 04h · 16783 · init 0003 (스펙 0000) (SERR 는 구현)
- §13 웨이크업·탐지 시퀀스 · 3C3 / CR40 / CR2E · 5496-5639 · 3C3 b0 무동작 · CR2E=01 이 탐지 루틴 실패
- §13 표준 VGA 수정 표 · §14 · 5671-5722 · CR43 b7 · CR17 b2 타이밍만 · CR5D b3 모순(보류) (§3 행 참조)

### 부 B — 없음 (0)

- 없음.

### 부 B — 부분 (7) · 보류 (1)

- §1 PIO 차단 · SR9 b7 · 5782-5785 · 저장만 (책 침묵)
- §2 인터럽트 상태 비트 · MM8504 b7-0 · 15549-15587 · FIFO OVF · HD DON · CD DON · LPB INT 를 안 세움 (CD DON 은 보류/모호)
- §2 ENB EHFC / LA ENB · MM850C b0/b4 · 15717-15736 · b0 엔진 허용 효과 없음
- §2 명령 DMA · MM8590-859C · 7424-7477 · 15895-16000 · 실행·RP 진행은 구현, CD DON 안 세움 (보류/모호 — CDD ENB 없이 래치가 서는지 책 침묵)
- 보류 (모순) · §2 비디오 DMA · MM8580-8588 · 8220/8224 · 7408-7421 · MM8580 b1 극성이 7414-7420 ↔ 15820-15825 에서 반대 — 저장만, 시작·전송·HD DON 없음
- §3 패턴 RAM 접근 폭 · A100-A1BC · 18041-18046 · 바이트/워드 쓰기 버림 (스펙 침묵, virgeres pat_narrow SILENT)
- §5 CPU 소스 BitBLT 의 XP/YP · CMD_SET b25/26 · 12400-12406 · 6553 · 방향을 적용 (보류/모호 — virgeres img_xy00 · mono_xy00 SILENT; 채우기는 구현)
- §10 3D 목적지 8 bpp · B500 b4-2=000 · 13252-13253 · 팔레트 텍스처 인덱스만, 고러드 등은 색 안 씀 (gour_rect8 SILENT)

### 부 C — 없음 (4, 전부 스펙 침묵) · 보류 (5)

- 보류 (창 좌표 책 모호) · §1 VGA 모드 1차 + 스트림 · CR67[3:2]=01 · 3836-3849 · 모드 11 만 받음
- §2 PSFC 010 가로 2배 보간 · 8180[30:28] · 14473 · 001 만 읽음 (보간 식 스펙 침묵; 001 은 구현)
- §4 SFC 001 필터 0-2-4-2-0 · 8190[30:28] · 14569 · 필터 없음
- §4 SFC 010 보간 · 8190[30:28] · 14570 · 필터 없음
- §4 SFC 011 필터 1-2-2-2-1 · 8190[30:28] · 14571 · 필터 없음

### 부 C — 부분 (21)

- §1 종료 절차 · MM8200 · 3916 · 저장만
- §2 1차 창 시작 · 81F0 · 15117 · 저장만
- §2 1차 창 = 화면 · 81F4 · 4238 · 화면보다 작은 1차 창·원점 무시
- §3 VSYNC 래치 · 8190 · 14549 · 렌더 시점에 읽음
- §5 모드 110 · 81A0[26:24] · 14684 · 크로마 범위 없음
- §5 크로마 키 범위 · 8194 · 14589 · 저장만
- §5 Kp/Ks VSYNC 래치 · 81A0 · 14665 · 렌더 시점에 읽음
- §6 LIS · 81CC[4] · 14819 · SBS 용으로만, 래치 없음
- §6 OOC · 81DC · 14920 · 저장만
- §6 TSS · 81DC · 14940 · 저장만
- §6 픽셀 멈춤 · 81DC · 14960 · 저장만
- §6 픽셀 재개 · 81DC · 14987 · 저장만
- §6 FIFO 제어 · 81EC · 15067 · 저장만
- §6 경계 · 8200 · 15262 · 저장만
- §6 임계값 · 8200 · 15274 · 저장만
- §6 MIU 제어 · 8204 · 15303 · 저장만 (DX b30 = 1 은 구현)
- §6 · 8208 · 15357 · 저장만
- §6 · 820C · 15396 · 저장만
- §7 MPC 읽기 창 · 8220 · 15436 · 저장만, DMA 없음
- §7 ATC · 8224 · 15475 · 저장만
- §7 스트라이드/폭 · 8224 · 15494 · 저장만

(부 C 부분 행 수 21 은 표 기준이고, 위 줄은 같은 꼴 행을 몇 개 묶었다 — 정확한 행별 목록은 C 부 표.  미확인 1 행 = 81CC 리셋값.)

### 부 DX — 없음 (0)

- 없음.

### 부 DX — 부분 (8)

- D28 Synchronization 2 · CR26 · 델타 2522-2545 · CR24 별칭으로 읽힘 — DX 예약 읽기 전용 아님 (cr26_dx · virgeres d28_cr26 SILENT)
- D29 레지스터 적재 제어 · CR66 b5 + MM81CC b7 · 델타 2017-2022 · 2194-2199 · 섀도/VSYNC 래치 없음 (b7 자동 0 은 구현)
- D32 웨이크업 · MM8510 b0 · 델타 2941-2960 · 저장만 (3C3 b0 와 OR 해도 효과 없음)
- D36 수직 필터 보간 · MM81E8 b15 · 델타 2225-2227 · 되읽기만, 보간 없음
- D39 UV 버림 · CR87 b0 · 델타 2720-2745 · 저장만
- D40 루마만 보간 · MM8190 b31 · 델타 2206-2208 · 저장만
- D41 색 조정 · MM819C · 델타 2844-2915 · 되읽기만, 밝기·대비·색상/채도 미적용
- D57 DX 모드 텍스처 형식 · B504/B508 b19-0 · 델타 2007-2008 · 2291-2321 · 원근 나눗셈 시프트만 모드별, TBU/TBV b19-0 은 두 모드 같은 `<<11` (virge3d 는 b19-0=0 만)
