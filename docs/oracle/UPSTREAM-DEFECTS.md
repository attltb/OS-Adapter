# 상류에서 발견한 결함 (86Box / SeaBIOS / …)

## 왜 이 문서가 있나

우리 축이 정본과 갈리면 **기본 가정은 "우리가 틀렸다"** 다.  아래는 반대였던 사례의 원장이다.
코드 주석이 절 번호(§1.x · §2.x · §3.x)로 인용한다.  보존하는 이유:

1. **다시 만났을 때 알아보려고.**  상류 결함은 "우리 버그"의 모습을 하고 나타난다.
   한 번 판정한 것을 기록해 두지 않으면 다음 세션이 처음부터 다시 판정한다.
2. **골든이 그 위에 앉아 있어서.**  86Box 결함을 고치면 `experiments/golden/vga/*`
   가 통째로 움직인다.  무엇을 왜 고쳤는지가 골든의 근거다.
3. **언젠가 상류에 낼 수 있어서.**  당장 PR 을 열지 않더라도, 근거와 재현이
   흩어지면 그때 다시 만들어야 한다.

## 무엇을 여기 적는가 — 분류 규칙

**"우리와 다르다"는 근거가 아니다.**  상류 결함으로 세려면 그 소프트웨어가
**실기/스펙/자기 자신과** 어긋난다는 근거가 있어야 한다.  아래 각 항목은 그
근거를 하나씩 달고 있다.

세 부류를 구분한다:

- **결함** — 상류가 하드웨어와 다르게 동작한다.  고칠 수 있고, 기여할 수 있다.
- **오라클 아티팩트** — 상류가 자기 목적엔 맞게 동작하는데 우리 용도(대조)와
  안 맞는 것.  상류의 버그가 아니다.  우리 쪽에서 흡수한다.
- **우리 버그** — 기억이 상류 탓으로 남아 있지만 기록은 우리 탓이라고 말하는 것.
  잘못 분류된 채로 남으면 다음에 상류를 의심하며 시간을 쓴다.

---

## 1. 86Box

### 1.1 Cirrus: 8bpp 를 16bpp 도트 레이트로 스캔아웃하는 모드 ★결함

- **증상**: Win3.1 Cirrus 드라이버 1152x864x256 데스크톱이 가로 2배로 늘어난 채
  실제 화면의 1/4 만 나온다.  1600x1200x8 도 같다.
- **근인**: `gd54xx_recalctimings()` 가 함수 첫 줄에서
  `linedbl = dispend * 9 / 10 >= hdisp` 를 **보정 전 hdisp** 로 계산한다.
  이 카드는 72 문자클록으로 1152 도트를 만들기 위해 **클록당 2픽셀**을 내보내는데
  (SR07 픽셀포맷 = BPP_16 + 히든 DAC 는 하이컬러 밖), 그 보정이 없으면 hdisp=576 →
  `777 >= 576` 이 참 → `svga_render_8bpp_lowres`(픽셀 배가) 선택.  폭을 되돌리는
  유일한 코드는 그 `else` 안에 있어 **영영 도달 불가**.
- **상류가 하드웨어와 다르다는 근거**: 실 CL-GD5446 VBIOS 가 프로그래밍하는 값
  (`docs/ref/vbios/cirrus-vbios-regdump.log`, 우리가 실 ROM 에서 뽑음) —

  | 모드 | SR07 | 히든 DAC |
  |---|---|---|
  | 1152x864x8 (0x7C) | 0x07 | **0x4a** |
  | 1600x1200x8 (0x7B) | 0x07 | **0x4a** |
  | 800x600x16 (0x114) | 0x07 | **0xc1** ← 배가하면 안 됨 |
  | 800x600x8 (0x103) | 0x01 | 0x00 |

  히든 DAC 비트7 이 "진짜 16bpp" 와 "8bpp, 2배 레이트" 를 가르는 유일한 신호이고,
  86Box 는 `ramdac.ctrl & 0x80` 이 꺼져 있으면 그 스위치를 통째로 건너뛴다.
- **측정**: 같은 DOS 픽스처(`tools/tests/device/clhires.c`, VESA 0x7C 세우고 정지)로
  **stock 576x864 → patched 1152x864**.  캡처 이미지의 폭 자체가 측정치다
  (86Box 는 창을 hdisp×dispend 로 잡는다).
- **패치**: `tools/86box-patches/cirrus-8bpp-double-dotrate.patch` (상류 제출 형식).
- **우리 쪽**: `cirrus_geom()` 이 같은 규칙을 갖는다 — 게이트는 SR07 **과** 히든 DAC 비트7
  둘이다 (SR07 만 보면 800x600x16 이 1600 폭으로 나온다).

### 1.2 Unit tester: 이미지 원점을 `overscan/2` 로 추정 ★결함

- 유닛 테스터가 이미지 원점을 `overscan/2`(위아래 보더가 같다는 가정)로 계산하는데,
  실제는 `svga->y_add` 다.  Cirrus 640x480 은 위 8 / 아래 0 이라 어긋난다.
- **자기 자신과 어긋난다**는 것이 근거 — 86Box 가 화면에 그리는 것과 유닛 테스터가
  보고하는 좌표가 다르다.
- 수정은 우리 86Box 트리에 들어 있다 (원 패치 `tools/86box-patches/unittester-image-origin.patch`).
  ★커밋된 골든은 **이 수정이 적용된 오라클**의 답이다.

### 1.3 Unit tester: 스냅샷 복사가 게스트 지오메트리로 고정 버퍼를 걸어 나간다 ★결함

- `unittester.c` `UT_CMD_CAPTURE_SCREEN_SNAPSHOT` 의 복사 루프가
  `snap_overscan_width/height` 를 경계로 쓰는데, 그 값은
  `mon_xsize + mon_overscan_x` — **게스트가 CRTC 로 만든 지오메트리**다.
  출발지 `m->target_buffer` 와 목적지 `unittester_screen_buffer` 는 둘 다
  `create_bitmap(2048, 2048)` **고정 할당**이다(`video.c:804`, `unittester.c:597`).
  경계 대조가 없어서, 게스트가 2048 을 넘기는 지오메트리에 도달하면 두 비트맵을
  통째로 걸어 나간다.
- **근거가 명확한 종류다** — 게스트가 에뮬레이터를 죽인다.  우리 구현과 다르다는
  얘기가 아니라 `OUT` 처리 안에서 나는 SIGSEGV 다:
  `opOUT_AL_DX → outb → unittester_write` (gdb, exit 139).
- 재현: `experiments/ini/video/vgafuzz-trio64.ini`(S3 Trio64, `s3_trio64_pci`),
  퍼즈 케이스 **07B** — 텍스트 모드 + CR09 더블스캔 + SR01 도트클럭/2 +
  CR13 pitch 0xCB.  90~250초에 죽는다.  **같은 퍼즈가 Cirrus GD5446 에서는 900초
  완주** — 두 카드가 같은 레지스터에서 다른 지오메트리를 계산하고 Trio64 쪽만
  2048 을 넘는다.  부수 증상: 죽기 직전 호스트 오디오가 1초쯤 끊긴다.
- 수정 (트리에 들어 있음, 원 패치 `unittester-snapshot-clamp.patch`) — 루프를
  `UT_SNAP_MAX`(=2048)로 클램프.  표현 불가능한 스냅샷을 자를 뿐이다(목적지가
  2048 폭이라 게스트가 무엇을 요구하든 그 이상은 담기지 않는다).
- ★이 수정이 없으면 **S3 Trio64 오라클 축 자체가 성립하지 않는다** — 퍼즈가 끝까지
  못 가서 리포트가 나오지 않는다.
  ★오라클이 죽는 퍼즈 케이스를 특정하는 법 — 시나리오의 케이스 루프에 DOS 68h
  (commit file)를 한 줄 넣어 일회용으로 빌드한다.  크래시 뒤에도 리포트가 남고,
  마지막 행 다음 케이스가 범인이다 (이 계측은 커밋하지 않는다).

### 1.4 Cirrus: HW 커서 패턴 주소가 VGA 16색 모드에서도 "VRAM 맨 위" ★결함

- **증상**: 4 MB CL-GD5446 + Win3.1 + Cirrus 정식 드라이버(CL-GD5436/46 v1.14),
  **640x480x16 데스크톱에 마우스 포인터가 없다.**  같은 드라이버를 WinMode 로
  256색으로 바꾸면 나온다.  (모드에 따라 미표시가 아니라 **속 빈 흰 블록**으로
  보이기도 한다 — 읽는 자리가 아무도 쓴 적 없는 영역이라 잔재에 따라 달라진다.)
- **근인**: `gd54xx_out()` 이 SR12/SR13 쓰기에서 커서 패턴 주소를 **무조건**
  `(vram_size - 0x4000) + SR13*256` 으로 계산한다(vid_cl54xx.c:831/841).
  표준 VGA 16색 평면 모드에서는 그 규칙이 성립하지 않는다 — 그 모드의 커서
  패턴은 **2 MB 기준** 베이스에서 인출된다.  2 MB 를 넘는 카드에서만 갈린다.
- **상류가 하드웨어와 다르다는 근거** — 두 가지:
  1. ★**벤더 자신의 드라이버가 거기에 쓴다.**  16색 데스크톱을 띄운 채 VRAM 을
     뜨면(`prun vramdump`) 32x32 패턴이 **0x1FFD00** 에 있고(SR13=0x3d →
     0x1FC000 + 0x3D00) **4 MB 맨 위 전체가 0** 이다.  드라이버는 칩이 읽는
     자리에 쓴다.
  2. **Bochs 는 그 분기를 명시적으로 갖고 있고 두 팔에 이름까지 붙여 놨다**
     (`iodev/display/svga_cirrus.cc` `draw_hardware_cursor`):

     ```c
     if (BX_CIRRUS_THIS svga_dispbpp == 4) {
       hwc_offset = 0x200000 - 16384;                     // VGA
     } else {
       hwc_offset = BX_CIRRUS_THIS memsize_mask - 16383;  // Cirrus
     }
     ```

     그리고 `svga_dispbpp = 4` 는 **SR07 비트0 clear + shift_reg 0 + 그래픽**
     일 때만 세운다(같은 파일 1681-1693) = 표준 VGA 16색 평면 그 자체.
- **측정**: Win3.1 Cirrus 16색 데스크톱을 세 축에 태우면 86Box **커서 없음** / Bochs
  **커서 정상**.  우리 축은 규칙을 넣은 뒤 포인터가 나오고 마우스를 따라 움직인다.
  Cirrus 차등 퍼즈는 이 규칙에 영향받지 않는다 (커서 오버레이만 탄다).
- **패치**: `tools/86box-patches/cirrus-hwcursor-vga4bpp-base.patch`
  — ★**제안 상태**다.  결함 자체는 stock 86Box 에서 측정했지만, 패치를 86Box
  트리에 적용해 재빌드하지는 않았다.  형태만 제시한다.
- **우리 쪽**: `cirrus_hwc_addr()` (§hwc-base).  주소를 **그릴 때** 계산한다 —
  베이스가 현재 모드에 달렸고 모드는 SR12/SR13 과 무관하게 움직이기 때문이다.
- ★우리 구현이 86Box 의 포팅이라, 86Box 와의 일치는 근거가 아니다 — 계보가 다른
  Bochs 가 판정했다.

### 1.5 모노 I/O 범위(0x3a0-0x3bf) 핸들러를 0x3C2 쓰기에서만 등록한다 ★결함

**증상.**  전원 투입 직후 MISC 는 0 이다.  비트0 = I/O Address Select 이고 0 은
**모노**를 뜻하므로, 그 순간 CRTC 는 0x3B4/0x3B5 에 있다.  실 VGA 는 거기서
디코드한다 — 그게 그 비트의 존재 이유다.  86Box 는 못 받는다: 0x3a0-0x3bf
핸들러를 **`svga_out` 의 0x3C2 쓰기 경로 안에서만** 등록하는데
(`vid_svga.c:363-367`) 전원 투입 직후엔 아직 0x3C2 쓰기가 일어나지 않았다.
그래서 그 구간 접근이 통째로 바닥에 떨어진다.  `s3_out`/`s3_in` 은 아예
0x3c0-0x3df 로만 등록된다(`vid_s3.c:2990`) — 모노 별칭을 처리하는 XOR 은 함수
안에 있지만(`addr ^= 0x60`) 함수가 불리지를 않는다.

**우리에게 어떻게 드러났나.**  S3 Trio64 VBIOS 는 첫 CRTC 언락(CR38=0x48 /
CR39=0xA5)을 그 상태에서 보낸다.  우리 장치는 받고 86Box 는 버리므로, 86Box 는
확장 파일이 **잠긴 채로** 우리가 답하는 POST 프로브를 지나간다.  이후 경로가
갈리고 정확히 두 비트에 앉는다 — 모든 모드에서 **CR40 비트5**(D1/F1)와
**CR5C 비트6**(00/40).

**증명 (A/B, 한 줄).**  우리 쪽에서 0x3B0-0x3BF 를 무조건 드롭하게 만들면 실
ROM 이 우리 기계에서 CR40=0xD1 / CR5C=0x00 을 쓴다 — 오라클의 값 그대로.
올바른 디코딩을 되돌리면 0xF1/0x40 으로 돌아온다.  두 축이 `portw c3 01` 로
같이 시작하는 POST 레지스터 트레이스(`tools/86box-patches/osa-post-trace.patch`,
`OSA_POSTTRACE=1`)에서 줄 단위 정렬로 사슬을 따라갔다.

**대응.**  맞추지 않는다 — 맞추면 지금 옳은 장치에 에뮬레이터 버그를 베끼는 것이
된다.  `vbiosreg-trio64` 에서 두 레지스터를 판정에서 빼고 `art=` 진단 열로 옮겼다
(1.5 의 오버스캔과 같은 처리).

### 1.7 Cirrus: DCI 오버레이 표면으로 가는 게스트 쓰기가 VRAM 에 안 닿는다 ★결함

- **증상**: Win3.1(kr) + CL-GD5436/46 v1.14 + DCI54X6.DRV.  매체 재생기로
  `C:\I09.AVI`(320x240 Cinepak) 재생 → 비디오 창이 **마젠타 노이즈 띠 + 통짜
  초록**으로 나온다.  같은 파일을 `[drivers] DCI=` 로 꺼서 GDI 경로로 돌리면
  양축 모두 정상 재생되므로 코덱·파일·드라이버 문제가 아니다.
- **어디가 아닌지부터**: 86Box 의 **오버레이 렌더러는 정상이다.**  86Box VRAM 을
  `86run.sh vramdump` 로 떠서 호스트에서 오프라인 디코드(0xC0000, UYVY, pitch 640,
  320x240)하면 **86Box 화면과 픽셀 그대로 같은 그림**이 나온다 — 즉 렌더러는 자기가
  가진 바이트를 옳게 그리고 있고, **그 바이트가 틀렸다**.
- **근거(판별 실험)**: 같은 게스트 이미지·같은 드라이버·**같은 펌웨어**(우리 축을
  `video_bios = real` 로 맞춰 실 GD5446 ROM 사용)로 재생 직후 VRAM 을 뜬다.

  | 축 | 오버레이 베이스(CR3A-3C=0x030000 → `<<2` = 0xC0000) 위 비영역 |
  |---|---|
  | 우리 + 실 ROM | `0xC0000..0xE6000` **152KB** (= 320x240 YUV422 한 프레임, 640 pitch) + 0x100000/0x200000/0x300000 블록 |
  | 86Box + 실 ROM | `0xC0000..0xCA000` **40KB(쓰레기)** + 같은 0x100000/0x200000/0x300000 블록 |

  오프셋 배치가 세 블록까지 일치하므로 게스트의 오프스크린 할당은 동일하다.
  다른 것은 **프레임 데이터가 VRAM 에 도달했는가** 하나뿐이다.  우리 쪽 152KB 를
  같은 식으로 디코드하면 **완전한 영상 프레임**이 나온다(색·명암 정상) — 그러니
  UYVY 바이트 순서와 BT.601 계수를 쓰는 86Box 의 디코더 가정도 맞다.
- **결론**: 86Box 의 **리니어 프레임버퍼 쓰기 경로**가 이 표면(가시 화면 뒤
  오프스크린 0xC0000+)에 대해 게스트 쓰기를 잃는다.  ~64줄분(40KB)만, 그것도
  내용이 어긋난 채 남는다.
- ★**근인은 아직 특정 못 했다.**  여기 적는 것은 판정(=86Box 결함)과 **재현·판별
  실험**까지다.  라인 단위로 좁힐 때는 우리 쪽 오버레이 렌더러(`cirrus_draw_overlay`)와
  두 축을 같은 그림으로 놓고 diff 한다.
- **재현**: Win3.1 공명전의 AVI 를 Cirrus 에서 두 축으로 재생한 직후 `vramdump` → 위 표
  (재현 ini 는 2026-11-02 정리로 지움 — git 이력).

### 1.8 DMA-2 command 레지스터(0xD0) 쓰기를 통째로 버린다 ★결함

- **증상**: 86Box 에서 DMA-2(채널 4-7)는 **영원히 disable 되지 않는다.**
  게스트가 포트 0xD0 에 command 레지스터를 써서 컨트롤러를 끄려 해도 무시된다.
- **근인**: `src/dma.c` `dma16_write()` 의 `case 8`(= 포트 0xD0)이 `return;`
  하나뿐이다 — DMA-1 쪽 `dma_write()` 의 `case 8` 은 `dma_command[0] = val;` 을
  하는데, 16비트 쪽은 그 대입이 빠졌다.
- **자기모순이라는 근거**: 같은 파일이 `dma_command[1]` 을 **읽는다** —
  `dma_channel_read()` / `dma_channel_write()` / `dma_channel_read_only()` /
  `dma_channel_readable()` 이 채널 4-7 에 대해 `dma_command[1] & 0x04`
  (controller disable)를 검사한다.  즉 쓰기 경로만 빠진 것이지 «이 칩엔 그
  레지스터가 없다» 가 아니다.  `dma_command[1]` 은 `dma_reset()` 의 0 초기화
  이후 절대 바뀌지 않으므로 그 검사는 항상 거짓이다.
- **8237A 스펙**: DMA-2 는 DMA-1 과 같은 8237A 다.  Command 레지스터 비트 2
  (Controller disable)는 두 칩 모두에 있다.
- **우리 쪽**: `src/guest/dma/dma.c` 는 0xD0 을 `s[1].command_reg` 에 정상
  저장한다 — 이쪽이 맞다.
- **스냅샷에서의 취급**: `osa_dma_load()` 는 페이로드의 값을 `dma_command[1]` 에
  그대로 써 넣는다(우리 쪽이 옳으므로).  ★그 결과 86Box 는 자기 콜드부팅으로는
  도달할 수 없는 상태가 되므로, 그 실행은 «독립 축» 이 아니다
  (DESIGN-86BOX-SNAPSHOT.md D5).

### 1.9 FDC: DSR 의 데이터 레이트 비트를 무시한다 ★결함

- **증상**: 86Box 에서 게스트가 **DSR(0x3F4 쓰기)로만** 데이터 레이트를 바꾸면
  아무 효과가 없다.  CCR(0x3F7 쓰기)로 쓴 경우에만 반영된다.  360K/720K 미디어를
  DSR 로 세팅하는 드라이버는 레이트 불일치로 읽기에 실패하게 된다.
- **근인**: `src/floppy/fdc.c` `fdc_write()` 의 `case 4`(DSR)는 소프트 리셋 엣지
  처리 후 `fdc->dsr = val;` 만 한다.  레이트를 담는 `fdc->rate` 는 `case 7`(CCR)의
  `fdc->rate = val & 0x03;` 에서만 갱신된다.  그리고 실제로 쓰이는 쪽은
  `fdc->rate` 다 — `fdc_rate()` / `fdc_update_rates()` / `fdd_readsector()` 인자가
  전부 `fdc->rate` 를 본다.  즉 `fdc->dsr` 은 저장만 되고 레이트로 이어지지 않는다.
- **82077AA 스펙**: DSR 비트 1-0 과 CCR 비트 1-0 은 **같은 DRATE SEL1/0 비트**다
  (둘 중 어느 포트로 써도 같은 레지스터를 쓴다).  DSR 은 CCR 의 상위집합으로,
  레이트에 더해 precompensation 과 파워다운을 얹은 것이다.
- **제3축(계보 다름)**: Bochs `iodev/floppy.cc` 는 레지스터를 하나(`s.DSR`)만 두고
  **두 포트가 같이 갱신**한다 — DSR 쓰기는 `s.DSR = value & 0x7f`(:781),
  CCR 쓰기는 `s.DSR &= 0xfc; s.DSR |= (value & 0x03)`(:996-997).  전송 타이밍은
  `s.DSR & 0x03` 하나에서 나온다(:2980).
- **우리 쪽**: `src/guest/disk/fdc.c` 는 두 포트 모두에서 `fdc.rate = val & 0x03`
  으로 같은 필드를 갱신한다 — 이쪽이 맞다 ([INVESTIGATION-86box-fdc-mapping.md](INVESTIGATION-86box-fdc-mapping.md) §3.5).
- **스냅샷에서의 취급**: `osa_fdc_save()` 는 86Box 가 실제로 들고 있는 `fdc->rate`
  를 그대로 싣는다 — 마샬링이 상류 결함을 감추면 그 축이 오라클 노릇을 못 한다.
  ∴ DSR 로만 레이트를 세팅한 게스트에서는 두 축의 `rate` 가 갈리고, 그 차이는
  이 결함을 가리키는 것이지 우리 결함이 아니다.

### 1.10 고컬러(5:5:5 / 5:6:5)를 RGB888 로 펼 때 전범위 스케일을 쓴다 ★결함

- **증상**: 15/16bpp 화면에서 **모든 비검정 픽셀의 색이 한두 스텝 밝게** 나온다.
  픽셀 배치·개수·색 가짓수는 우리와 완전히 같고 값만 다르다 — 즉 장치 상태가
  아니라 **표시 변환**의 차이다.  실측(`vgamset-virge` 행 17, 640x480, 프레임을
  `vga-frames.sh` 로 양축에서 떠서 채널별 1:1 대응을 뽑음):

        5비트 필드 v      5    6    7    8   10   12   14   15   16   17
        86Box           41   49   57   65   82   98  115  123  131  139
        우리            40   48   56   64   80   96  112  120  128  136

  86Box 값은 `floor(v*255/31)` 과 10/10 일치한다.  6비트(초록) 채널도 같은 형태
  (`v=57 → 230 = floor(57*255/63)`).  ★참고로 **비트 복제**(`(v<<3)|(v>>2)`)는
  세 번째 규약이고 86Box 는 그것도 아니다(v=8 에서 66 vs 65).
- **근인**: `src/video/video.c` `calc_15to32()` / `calc_16to32()` 가
  `(((double) b) / 31.0) * 255.0` 로 **전범위 스케일**한 뒤 잘라낸다.  결과는 전역
  룩업 표 `video_15to32[]` / `video_16to32[]` 로 들어가므로 **카드와 무관하게**
  모든 고컬러 출력에 걸린다(`calc_6to8()` 의 6비트 DAC 팔레트 곡선과 같은 계열).
- **스펙**: S3 ViRGE Integrated 3D Accelerator Databook (DB019-B, 1996-08)
  §10.1.1 은 **RGB-16 (5.6.5)** 를 primary stream 입력 포맷으로 올려 두고, §10.2.1
  이 변환을 규정한다 —

  > The primary stream input RGB format is converted (if required) to RGB-24
  > (8.8.8) format.  **Each color byte is padded as required with low order zeros.**

  스트림 프로세서가 DAC 에 넘기는 값이 이미 RGB-24 라, 패딩은 DAC 이전에 확정된다.
  ∴ 실 ViRGE 에서 RGB565 흰색은 `(255,255,255)` 가 아니라 **`(248,252,248)`** 이다.
- **우리 쪽**: `src/guest/vga/vbe_render.c` `expand_555()` / `expand_565()` 가
  `<<3` / `<<2` 로 **0 을 채운다** — 정본 그대로다.  ★우리를 오라클에 맞추면
  **우리가 틀려진다**.  고치지 마라.
- **어디에 나타나는가**: `vgamset-virge` 잔여 7행 중 **5행(15·17·18·1B·1E)** 이
  전부 이것이다.  그 다섯 행은 `dims`·`regs`(CR51 포함)·`rb`·`hdr` 가 양축 동일하고
  갈리는 판정열은 `crc` 하나이며, 프레임을 뜨면 비검정 픽셀 수(18704)·색 수(85)·
  행별 분포까지 일치한다.  ∴ **우리 쪽에서 닫을 수 없는 잔여**다 — 골든이 오라클의
  값을 들고 있으므로 이 다섯 행은 설명된 채로 남는다.
- **판정 채널**: 고컬러 행에서 «표시 RGB CRC» 는 이 결함 때문에 판정자가 될 수
  없다.  살아남는 채널은 게스트가 raw VRAM 을 되읽는 `vcrc` 다
  (`tools/vga-golden-fields.py` 가 이미 그렇게 적어 두고 있다).
- **상류에 낼 때의 주의**: 위 표는 **전역**이라 한 줄 고치면 모든 카드의 고컬러
  출력이 움직인다.  ViRGE 는 정본으로 0 채움이 확정됐지만 **Cirrus GD5446 은 아직
  확인 못 했다** — 그 TRM 의 5:6:5 절(§9.3.2.7)은 「CLUT 을 쓰지 않는다」만 말하고
  패딩은 서술하지 않는다.  카드별 근거 없이 전역 표를 바꾸면 한쪽을 고치면서
  다른 쪽을 틀리게 만든다.

### 1.11 ViRGE: CR5C(General Output Port)가 쓴 값을 되읽지 않는다 ★결함 후보

- **증상**: `virgerb`(ViRGE/DX 되읽기 적합성)에서 86Box 축만 FAIL —
  `CR5C orig=01 pat=00 got=01`.  0 을 써도 비트 0 이 1 로 읽힌다.  우리 축은 PASS.
- **근인**: `src/video/vid_s3_virge.c` CRTC 읽기 `case 0x5c` 가 저장 값 중 비트 7·5 만
  돌려주고, 하위 니블은 **MISC 출력의 클럭 선택 비트**(또는 CR42)로 덮는다.  비트
  7·5 가 둘 다 1 이면 비트 6·4 를 I2C 선 상태로 바꾼다(쓰기 `case 0x5c` 의
  `i2c_gpio_set` 짝).
- **스펙**: DB019-B §18 CR5C (txt 11275-11287) — «Read/Write, Bits 7-0 GENERAL OUT
  PORT».  §12.4(5206-)는 LPB 핀으로 내보내는 4비트 출력 포트를 서술할 뿐, 읽기가 클럭
  선택이나 DDC 를 돌려준다는 문장은 없다.  ViRGE/DX 차이 문서도 CR5C 를 바꾸지 않는다.
- **결함 «후보» 인 이유**: GOP 핀은 보드가 쓰는 출력이라, 86Box 가 클럭 선택 귀환이나
  DDC 를 GOP 에 물린 **특정 보드 배선**을 흉내 냈을 수 있다.  그렇다면 칩 스펙과
  어긋나도 그 보드에선 맞는 값이다.  실기(같은 카드) 되읽기로 확정한다.
- **우리 쪽**: 저장 값 그대로 돌려준다(스펙대로).  바꾸지 않는다.

### 1.12 ViRGE S3d 2D: 투명·Draw Enable·FDO 가 스펙과 다르다 ★결함

- **증상**: `virge2d`(ViRGE/DX 2D 정확 픽셀 적합성)에서 86Box FAIL 10 —
  `tp_color_cpu`, `de0_fill`/`de0_blt`/`de0_cpu`, `img_c_fdo1/2/3`,
  `img_c_fdo2_word`, `img_m_fdo2`.  우리도 같은 10 개를 **같은 got 값**으로 틀렸다 —
  우리 엔진이 86Box 포팅이라서다(우리 쪽은 `1e715ea0` 에서 고쳤다).
- **근인**(`src/video/vid_s3_virge.c` `s3_virge_bitblt`):
  - (VRAM 소스 BitBLT 에도 `CMD_SET_TP` 투명을 거는 것은 **결함이 아니다** — 책(12352)은 IDS=1
    일 때만이라 하지만 Win98 ViRGE DirectDraw 드라이버가 색 키 BLT 를 바로 이렇게 한다.  우리도
    같게 한다: vbe.c §tp-screen-source.  그래서 FAIL 은 9.)
  - CPU 색 이미지의 투명 비교가 픽셀 폭으로 자르지 않은 `cpu_dat` 를 `src_fg_clr` 와
    비교한다 — 8bpp 에선 거의 맞지 않는다.
  - CMD_SET 비트 5(DE)를 보지 않는다 — 늘 쓴다.
  - CMD_SET 비트 13-12(FDO)를 보지 않는다.
- **스펙**: DB019-B §19 CMD_SET — TP «This bit is effective only when bit 7 (IDS) …
  is set to 1»·색 비교는 8/16bpp 만(12340-12350) · DE «the command is fully executed
  except for the possible non-drawing of the new pixel»(12301-12305) · FDO 표(12376-12380).
- **같은 스위트에서 86Box 가 맞는 것**: 2D 선·폴리곤 5 개(우리는 그때 미구현) — 우리
  구현의 스캔 규칙은 86Box 를 따랐다(스펙 침묵).

### 1.13 ViRGE 스트림: 2차 창 원점이 한 픽셀 어긋나 합성 판정을 통째로 가린다 ★결함

- **증상**: `virgestr`(ViRGE/DX 스트림 합성 적합성)에서 86Box pass 2 · fail 25.
  거의 모든 실패의 첫 불일치가 창의 왼쪽·위 가장자리(x=200·y=40 — 창 시작 레지스터 값
  201,41)에서 «1차 픽셀» 이 보이는 것이다.  `win_edges` 는 x=301·y=53 에서 한 칸 밀린
  모양 그대로다.
- **근인**: `vid_s3_virge.c` 스트림 경로가 MM81F8 의 시작 좌표를 그대로 원점으로 쓴다.
  스펙은 «위치 + 1» 을 적게 한다(DB019-B 15174-15200, §10 그림).  우리 쪽 근거는
  `src/guest/vga/vbe_render.c` `s3_draw_overlay` 주석 — 같은 게스트·같은 클립에서 우리
  ViRGE(-1/-1 보정)와 우리 Cirrus(보정 없음)와 86Box **Cirrus** 가 같은 사각형에 떨어지고
  86Box ViRGE 만 한 칸 오른쪽이다.
- **이것 말고도 갈리는 것**(원점에 가려 케이스별로 떼어 내지 못했다): 디졸브/페이드 미구현으로
  보이는 행, `p8_clut_hi`(스트림 1차의 CLUT 을 전범위 FF 로 — §10.2.1 «low order zeros» 와
  다름, §1.10 과 같은 계열), `ckp_idx`·`ckp_rgb` 가 같은 값으로 틀림, `streams_off`(스트림을
  꺼도 2차가 보임 — 우리도 `189fb431` 전엔 같았다).  원점을 고친 86Box 로 다시 돌려야
  케이스별 판정이 선다.
- **SILENT 행의 값**(YUV 3 형식·2배 확대)은 두 축이 다르다 — 스펙이 계수·알고리즘을 주지
  않아 판정하지 않는다.  우리는 YUV·확대를 아직 안 그린다.

### 1.14 ViRGE 인터럽트: VGA 식 수직 귀선 인터럽트 없음 · 2D 완료에 3D DON 없음 · MM8504 허용 배선 ★결함

- **증상**: `virgeirq`(ViRGE/DX 인터럽트 적합성)에서 86Box pass 16 · fail 6 —
  `1c_vga_rearm`·`1d_vga_irq`(CR11 b4 재무장 뒤 3C2 b7 이 안 서고 IRQ 0), `3a_3dd_st`
  (RectFill 뒤 MM8504 = F048: FIFO EMP·3DF EMP 만, 3D DON 없음)·`3c_3dd_irq`,
  `3d_3df_st_clr`(비트 6 을 써도 그대로 0048).
- **근인**(`vid_s3_virge.c`):
  - CR11 비트 5/4 · 3C2 비트 7 의 VGA 식 수직 인터럽트 경로가 없다.
  - 2D 명령 종료는 `INT_FIFO_EMP | INT_3DF_EMP` 만 세우고 `INT_S3D_DONE` 은 3D 렌더 링
    끝에서만 세운다.  스펙 3D DON = «S3d Engine completes its current task and becomes
    idle»(15664-15667) — S3d 엔진은 2D·3D 공용이다.
  - `subsys_cntl = val >> 8` 이고 IRQ 는 `stat & cntl` — 허용 비트가 상태+8 이라고 본다.
    스펙은 HDD ENB = 비트 7, CDD ENB = 비트 12, 3DF ENB = 비트 13(15604-15699)이라 셋이
    틀리게 묶인다(3DF 는 비트 14 = 리셋 필드에 물린다).
- **우리 쪽**: `573f8969`(§virge-irq) 에서 스펙대로.

### 1.15 ViRGE S3d 3D: 클립 아래 스캔라인 · MUX · 팔레트 텍스처 · 테두리색 ★결함

- **증상**: `virge3d`(ViRGE/DX 3D 적합성)에서 86Box pass 43 · fail 4 —
  `clip3d_bottom`(CLIP_B 아래를 건너뛴 뒤 행이 어긋남), `mux_zpass`(ZB MODE 01 이 색 워드에
  비트 15 를 안 세움), `texpal8_d8`(팔레트 8bpp 텍셀 A7 → 18), `tex_border`(랩 꺼짐 + 텍스처
  밖 좌표인데 테두리색 대신 텍셀).
- **근인**(`vid_s3_virge.c` 3D 코어, 우리 포팅 `src/guest/vga/s3d_3d.c` 머리말에 하나씩):
  클립이 CLIP_B 아래 스캔라인 여럿을 건너뛸 때 행 포인터를 한 줄만 옮긴다 · MUX 버퍼링을 «Z 없음»
  으로 다룬다(스펙 7022-7050) · 1555 가 아닌 텍스처 형식 다섯을 1555 로 푼다 · 테두리색을 음수
  좌표에만 쓴다(스펙 7254-7257: 범위 밖이면 테두리).
- **SILENT 행(스펙 침묵)**: 12 행은 두 축이 글자 그대로 같다.  다른 셋은 우리가 스펙 문장을
  근거로 일부러 바꾼 곳 — 알파 모드 11 = 소스 알파(86Box 반사 경로는 소스+텍셀 알파를 더한다),
  Blend4 를 COLOR0→COLOR1 n/15 로 푼다(86Box 는 1555).

### 1.16 ViRGE 제어 레지스터: 잠금 대부분 · SR15 적재 · DCLK/2 · 3C2 프리셋 · CR43 b7 ★결함

- **증상**: `virgectl`(ViRGE/DX 제어 레지스터 동작)에서 86Box pass 33 · fail 28 —
  잠금 23(`cr39_a0_cr68` · `sr08_*` 2 · `cr33_*` 5 · `ar_pas_ar01` · `cr35v_*` 7 · `cr35h_*` 7),
  타이밍 5(`cr43_hctr_x2` · `sr15_noload` · `sr15_dclk2` · `misc_0[01]_preset`).
- **근인**(`vid_s3_virge.c` · `vid_svga.c`):
  - 잠금: CR38(CR20-3F)·CR39(CR40 이상)·CR11 b7 만 있다.  A5 는 CR36 만 지키고 CR37·CR68 은
    A0 로도 써진다(DB019-B CR39: «A5H allows … CR36, … CR37 and … CR68 to be written»).
    SR08 은 SR0D 만 지킨다(스펙: SR9-SR1C).  CR33 b1(VDE 예외)·b4(DAC 쓰기)·b6(팔레트/테두리),
    CR35 b4/b5(수직·수평 타이밍), ATR_AD b5 ENB PLT(=1 이면 AR0-ARF CPU 접근 불가)가 없다.
  - 클럭: 3C2 = 11 이면 SR12/SR13 을 바로 쓴다 — SR15 b1/b5 적재 규칙이 없다(쓰기만 해도
    바뀐다).  SR15 b4 DCLK/2 가 없다.  3C2 = 00/01 이 SR12/SR13 에 프리셋을 넣지 않는다.
  - CR43 b7(수평 카운터 2배)이 프레임 주기에 닿지 않는다(문자당 도트 수로만 쓴다).
- **86Box 가 맞고 우리가 틀렸던 것**: 선형 창 게이트(CR58 b4 / MM850C b4) · CR38/CR39 잠금 ·
  CR53 b5 B8000 창 — 우리 쪽 `686b7555`·`c2fc64ad`.
- **우리 쪽**: `686b7555`(§virge-locks · §virge-dclk · §mmio-b8000) · `c2fc64ad`(§lfb-gate).

### 1.17 ViRGE 스캔아웃: HW 커서 적재·하단 클립 · VGA 모드 커서 · CR22/CR24 ★결함

- **증상**: `virgescn`(ViRGE/DX 스캔아웃)에서 86Box pass 15 · fail 12 —
  `hwc_reg_hold`(CR48 전에 위치가 바뀐다) · `hwc_part_bottom`·`hwc_offscreen_y`(아래 가장자리에서
  커서가 잘리지 않고/화면 밖 Y 에서 보인다) · `hwc_vga_mode`(모드 12h 에서 CR45 b0 로 커서가
  그려진다 — 스펙 7322: 향상 모드에서만) · `cr22_*`(CPU 래치 대신 0) · `cr24_*` 4(AFF·ENV·인덱스
  대신 0) · 블랭크 2(`hb_base`·`vb_base` — 우리도 FAIL, 아래).
- **근인**: 커서 위치를 CR46-49 쓰기마다 갱신 · 커서 그리기가 모드를 안 본다 · CR22/CR24/CR26 은
  저장 바이트 그대로(쓴 적 없으면 0).
- **둘 다 FAIL**: 블랭크 구간이 활성 영역 안에 들어오면 그 픽셀은 검정이어야 한다(DB019-B Table
  4-6 2249-2255, CR33 b5 = 0) — 두 렌더러 모두 표시 영역 안에서는 블랭크를 그리지 않는다.
- **우리 쪽**: `d48e3a80`.

### 1.18 Cirrus GD5446 되읽기: HDR 넷째 읽기 · SR15 덮어쓰기 · GR16-1F = FF · GR33 보호 ★결함

- **증상**: `cl46rb`(CL-GD5446 되읽기)에서 86Box fail 20 —
  `HDR`(넷째 3C6 읽기가 HDR — TRM 12646-12649: 네 번 읽은 «다음» 접근), `SR15`(읽을 때마다
  VRAM 코드로 덮는다 — TRM §8.11 은 R/W 스크래치), GR16-GR1F 9 행(전부 FF — TRM §8.25-8.29 ·
  §6.28 은 라인 카운터·DRAM 제어·스크래치·크로마 키를 정의한다), `GR33WP`(GRE[5]=GR31[7]=0
  에서도 GR33 이 써진다 — 11816-11819), `SRA`·`SRF`(b2 스트랩) · `CR22L`·`CR26I`(래치/인덱스
  되읽기) · `SR6`·`PCI10`·`PCI30`(아래 «둘 다»).
- **둘 다 FAIL (판단 보류)**: `SR6` 잠김 읽기 0Fh(TRM 10617 은 FFh — 관행·옛 칩은 0Fh, 탐지
  루틴 위험이라 우리도 안 바꿨다) · `PCI10` b3 프리페치 1(TRM: 0) · `PCI30` 64K(TRM: 32K) ·
  `CR22L` odd/even 텍스트에서 래치 오프셋(86Box 와 우리 포팅이 같은 D8h — 계보).
- **우리 쪽**: `569117c4`.

### 1.19 Cirrus GD5446 BitBLT: 16bpp 색 키 바이트별 · GR31 읽기 전용 · GR33 보호 · 배경 전용 클립 ★결함

- **증상**: `cl46blt`(CL-GD5446 BitBLT)에서 86Box fail 7 — `key16_s2s`(16bpp 색 키를
  바이트마다 비교: 0x12AB 가 키 0x34AB 와 하위 바이트만으로 투명 처리 — TRM 8445-8451 «all 8 or
  16 bits») · `key8_s2s` · `gr31_ro_bits`(b4/b0 에 쓴 값이 읽힌다 — 8218-8231 읽기 전용) ·
  `gr33_wp` · `cx_s2s_bgclip3`(GR33[3] 배경 전용 클립에서 전경도 잘린다 — 8390-8392) ·
  `sys_gr2f2_a0k`(GR2F[6:5] 목적지 오프셋 — 14032-14035) · `sys_key8_a0k`.
- **86Box 가 맞고 우리가 틀렸던 것**: A0000 창으로 넣는 시스템 소스 BitBLT(packed 8bpp) — 우리
  창이 EPT 직통이라 스트림이 엔진에 안 닿았다.  지금은 무장 동안 창을 트랩한다 (cl46blt sys_copy_a0k ·
  [CONFORMANCE-GD5446.md](../device/CONFORMANCE-GD5446.md) 부 B «A0000 뱅크 창으로 공급»).
  ★`sys_cx_dword_order`(SILENT): 86Box 는 dword 입도 색 확장을 **바이트 0 먼저** 쓴다(60/60) —
  카탈로그 부 B 의 «86Box·우리는 바이트 3 먼저» 는 틀린 추정이었다.
- **우리 쪽**: `1bdbb201`.

### 1.20 표시 끝을 수직 블랭크 시작에서 자른다 · 표시 구간 안 블랭크를 그리지 않는다 ★결함

- **증상**: `virgescn` `hb_base`·`vb_base`(블랭크를 표시 구간 가운데에 둔 판)에서 86Box 는 그 구간도
  그림을 그린다.  vgafuzz-virge / -trio64 에서는 퍼저가 블랭크를 표시 구간 안에 둔 10 케이스(043 089 099
  0E1 0FF 130 178 187 1AF 1CF)가 우리와 갈린다.
- **근인**: `svga->dispend` 를 블랭크 시작으로 줄이고(S3 recalctimings `vblankstart = dispend` 와 같은
  계열), 표시 구간 안에서는 BLANK 를 출력에 걸지 않는다.  데이터시트(DB019-B Table 4-6)는 BLANK 가
  출력을 0 으로 만들고, 표시 허용과는 별개 신호라 블랭크가 끝난 줄은 다시 그림이다.
- **우리 쪽**: `9cd284ba`(수평) · `e01d6540`(표시 끝 규칙 + 수직, ViRGE·GD5446) · `790ca88d`(끝값을 total
  에서 접힌 카운터와 비교 · 수평 한 문자 지연 · Trio64 켬 — `t64scn` 에서도 86Box `hb_base`·`vb_base` FAIL).
  vgafuzz-trio64 의 새 16 행도 같은 부류(블랭크가 표시 안에 든 케이스).

### 1.21 Cirrus GD5446 스캔아웃: HDR 회색/3:3:2/DAC 끔/혼합 · VCLK 재프로그램 무반응 · GRE[4] ★결함

- **증상**: `cl46scn`(GD5446 스캔아웃·제어)에서 86Box pass 25 · fail 12 — `hdr_c8_grey`·
  `hdr_c9_332`(팔레트를 거친다) · `hdr_c6_dac_off`(DAC 끔인데 그림) · `hdr_d0_mix`(HDR[4] 혼합 없음) ·
  `hdr_c1_565`·`hdr_4a_dbl8` · `gre_b4_host_off`(GRE[4] 에도 VRAM 쓰기가 들어간다) · VCLK 다섯
  (`vclk_pair`·`vclk_d_b5`·`vclk_d_b6`·`mclk_as_vclk`·`mclk_div2` — 프레임 주기가 아예 안 변한다:
  같은 쌍을 다시 써도 주기 비율 1.000).
- **근인**(추정 · 코드 미대조): HDR 표(TRM §8.37)의 회색/3:3:2/DAC 끔/b4 를 구현하지 않음 · VCLK
  분모 0x3E 마스크(5 비트) · 실행 중 SR0B-1F 변경이 타이밍에 반영되지 않는 것으로 보인다.
- **우리 쪽**: `7937d5ae`.

### 1.22 Trio64: 잠금·DCLK 적재·CR43 b7·되읽기 — ViRGE(§1.16·§1.17)와 같은 묶음 ★결함

- **증상**: `t64rb`(Trio64 되읽기·동작)에서 86Box fail 약 40 — 잠금(CR39 A5 · SR08 · CR33 ·
  ENB PLT · CR35 b4/b5) · CR43 b7 · SR15 적재 규칙 · DCLK/2 · 3C2 프리셋 · ISR1 b2 · CRTC 인덱스 8 비트 ·
  CR22/CR24 · SR0A · CR36 · CR5C · CR6B/6C.
- **근인**: ViRGE 와 같다(DB014-B 도 같은 규칙을 정의한다).  ★SR0A · CR5C · CR6B/6C 는 86Box 도 책과
  다르다 — 실 ROM 이 되읽어 분기하므로(vbiosreg-trio64) 책대로 답하면 실 ROM 의 경로가 오라클과 갈릴 수 있다.
- **우리 쪽**: `863235cf` 이후 SR0A · CR36 · CR5C · CR6B/6C · BAR0↔CR59/5A 미러까지 스펙대로 (t64rb —
  [CONFORMANCE-TRIO64.md](../device/CONFORMANCE-TRIO64.md)).

### 1.23 Trio64 Enhanced Commands: DRAW YES · LPO · 외부 클립 · BYTE SWP · CUR · 8112 · 16bpp BASE ★결함

- **증상**: `t64blt`(Trio64 가속기 정확 픽셀) 86Box pass 57 · fail 10 — `ext_clip` · `de0_blt_across` ·
  `line_de0` · `line_lpo` · `ssv_lpo` · `img_c16_swp0` · `img_cp32` · `mm_err2` · `dstbase16` · `srcbase16`.
- **근인**(vid_s3.c): 선 명령이 DRAW YES/LPO 를 안 본다 · 외부 클립 조건이 항상 거짓 · 색 데이터에
  BYTE SWP 없음 · CPU 입력 사각형 뒤 CUR 미갱신 · 패킹 8112 → 92EE · 16bpp 베이스(86Box 쪽은 미대조).
- **우리 쪽**: 우리 포팅이 같은 10 행을 물려받았다 → `fe12f3b8` 로 전부 스펙대로.

### 1.24 Cirrus GD5446 BitBLT: 이중 버퍼 없음 · GR2F[6:5] 목적지 클립 없음 · 패턴 캐시 없음 ★결함

- **증상**: `cl46bx`(BitBLT 엔진 확장) 86Box pass 24 · fail 8 — `poly_yinc` · `poly_cache` ·
  `as_db_st_buf` · `as_db_first` · `as_db_second` · `sys_gr2f1_a0k` · `sys_gr2f3_a0k` · `sys16_gr2f2_a0k`.
- **근인**(vid_cl54xx.c): ① 제어 레지스터가 한 벌 — 스트림 청크마다 `gd54xx_start_blit` 가 살아 있는
  레지스터를 다시 latch 하고, BUSY 중 AutoStart 를 대기열에 넣지 않는다 (TRM 1361-1365, 13855-13875) ·
  ② GR2F[6:5] 로 건너뛴 앞 바이트를 버리고 첫 유효 바이트를 시작 주소에 쓴다 — 스펙은 그 자리를 클립
  (14032-14035) · ③ 색 확장 패턴 polygon fill 의 패턴 재사용·Y +1 없음 (14333-14343).
- **우리 쪽**: 같은 세 결함을 물려받았다 → `de28cc4a` 로 스펙대로 (우리 축 32/0).
- 정보(SILENT): `mask_*_b13/b11` — 스펙 밖 상위 비트를 86Box 는 자르고 우리는 안 자른다.

### 1.25 ViRGE 잔여: 3DA b5-4 · 64K 선형 창 · A000 차단 · 빅엔디안 공간 · 16bpp 투명 CPU 이미지 ★결함

- **증상**: `virgemix` 86Box pass 18 · fail 20 — `isr1_vdt_mux*` 4 · `law64_*` 4 · `be_lin_*` 5 ·
  `cr54_be_*` 3 · `cr61_be_*` 3 · `d16_tp_color_cpu`.
- **근인**(vid_s3_virge.c / vid_svga.c): 3DA b5-4 는 읽을 때마다 토글(AR12 무시, 9300-9310) · 64K 창 크기와
  CR6A 페이지 없음 · A000 차단 조건이 «A000 기준 또는 64K» (스펙은 CR31 b0 ∧ 64K ∧ A000, 11206-11208) ·
  BAR0+32MB 빅엔디안 공간을 디코드하지 않음 (5837-5839) · 16bpp CPU 컬러 이미지의 투명 비교 1 픽셀.
- **우리 쪽**: `d16_tp_color_cpu` 는 원래 PASS, 나머지는 물려받았다 → `5d9abcd7` 로 스펙대로
  (3DA 는 텍스트 모드만; 그래픽 모드는 `321739d3` 에서 AR12 다중화로 — §1.28).

### 1.26 Trio64 엔진 확장: 사다리꼴 없음 · PAT_X/PAT_Y 없음 · 둘째 모서리 되읽기 없음 ★결함

- **증상**: `t64eng` 86Box pass 42 · fail 16 — `rb_*` 8 (82EA · 86EA · 8AEA · 8EEA · 92EA · 96EA · EAE8 · EAEA) ·
  `poly_pat*`·`mm_pat` 3 · `trap4_*`·`trapb_*`·`mm_trapb` 5.
- **근인**(vid_s3.c): 4 점·Bresenham 사다리꼴 명령(0100/0101/1100/1101, DB014-B 6489-6700) 이 없다 ·
  EAE8/EAEA 를 Vision868 전용으로 보고 Trio64 에서 디코드하지 않는다 (스펙은 Trio64 의 PAT_Y/PAT_X, 12597-12640)
  · 패턴 폴리곤이 마지막 PatBLT 원점에서 타일한다 · 둘째 모서리 레지스터 되읽기가 없다 (R/W, 11453-11734).
- **우리 쪽**: 같은 결함을 물려받았다(우리는 92EA 만 읽혔다) → `b3120f16` 로 스펙대로.
  `gp_ae_*` 는 86Box PASS — AE 결함(폴리곤·사다리꼴 뒤 AE 0)은 우리 포팅에만 있었다.

### 1.27 Trio64 · GD5446 인터럽트 핀 · Trio64 64K 선형 창 ★결함

- **t64irq** 86Box pass 13 · fail 6 — `v_pend` · `v_pin_on` · `v_level` · `e_vsy_irq` · `e_level` · `e_emp_irq`:
  Trio64 에 수직 귀선 래치(3C2 b7)도 INTA# 도 없다 (DB014-B §10.7 4628-4659).
- **cl46irq** 86Box fail 1 — `vref_src_off`: CR3F[5] = 1 (요청원 = V-Port VREF) 에서도 VSYNC 가 핀을 친다
  (TRM 6.14 9169-9171).  GR17 은 FF 로 읽힌다(§1.18 계열).
- **t64lfb** 86Box pass 8 · fail 4 — `law64_*`: 64K 창 크기와 CR6A 페이지가 없다 (DB014-B 5206-5210, 10856-10858).
  선형 창 게이트(CR58 b4 / 4AE8 b4) 자체는 86Box 가 맞다 — 우리가 늘 매핑하던 쪽이 틀렸다.
- **우리 쪽**: `ee0e60ff` 로 셋 다 스펙대로 (우리 축 19/0 · 9/0 · 12/0).

### 1.28 VGA 공통(세 카드): 밑줄 · CR16 수직 블랭크 · CR17 b7 · SR4 b1 · 3DA b5-4 그래픽 ★결함

- **증상** (`vgastd` · `vgastd-trio64` · `vgastd-virge`): 86Box fail 9 · 7 · 7 — 우리 축 0 · 0 · 0.
  - `ul_ar10b1_on` · `ul_attr09` (Cirrus 만): 모노 호환(AR10 b1) 밑줄이 CR14 줄에 안 그려진다 (TRM 7421-7445).
  - `cr16_base` (세 카드) · `cr16_b7_3da` (Cirrus): 수직 블랭크 끝(CR16)을 안 본다 — 블랭크 줄이 화면에 남지 않는다.
  - `cr17b7_stop` (S3 둘): CR17 b7 = 0 에서도 3DA b3 귀선 펄스가 계속 선다 (DB014-B 8539-8543 · DB019-B 8642-8645).
  - `sr4_b1_hi` (세 카드): SR4 b1 = 0 (확장 메모리 없음) 에서도 16/32/64K 밖 오프셋 쓰기가 들어간다.
  - `isr1_mux_gfx*` 4 (세 카드): 그래픽 모드 3DA b5-4 가 AR12 선택을 안 따르고 읽을 때마다 토글한다.
- **우리 쪽**: `321739d3` 로 스펙대로.  §1.25 의 3DA 텍스트 모드 건과 같은 뿌리.

### 1.29 GD5446 잔여 (`cl46res`): 쓰기 전용 · 읽기 전용 · 이중 버퍼 · SR2 보호 · MMIO 별칭 · CR1C · 인터레이스 IRQ · GRE ★결함

- **증상**: 86Box pass 16 · fail 14 — 우리 축 30/0.
  - `cr3b7_cr10_rd`/`_cr11_rd`: CR3[7] = 0 에서 CR10/11 이 쓴 값으로 읽힌다 (쓰기 전용, 5659-5660).
  - `cr25_b7_6`: CR25 가 00 (읽기 전용 b6 = 1, 12558-12566).
  - `cr5e_buf1` · `gr33b4_flip`: CR5E[2:0] 버퍼 강제 · BitBLT 끝 버퍼 전환이 없다 (9884, 8386-8389).
  - `sr2_zero_blt`: SR2 바이트 보호가 BitBLT 쓰기에 안 걸린다.
  - `mmio_alias_*` 3: B8000-BBFFF MMIO 별칭이 없다 (12953-12955).
  - `cr1c_ht_*` 2: CR1C 수평 총합 조정을 안 본다 (타이밍 비율 행이지만 m3 는 방향까지 틀림 — 부하 흔들림이 아니다).
  - `cr1a_ilace_irq`: 인터레이스에서 매 필드 IRQ (홀수 필드 끝만, 12275-12276).
  - `gre_b4_read_off` · `gre_b3_static`: GRE[4] 표시 메모리 읽기 끔 · GRE[3] VCLK 정지가 없다 (§1.21 GRE[4] 와 같은 계열).
- **우리 쪽**: `ab773db1` 로 스펙대로.

### 1.30 Trio64 잔여 (`t64res`): 46E8/3C3 · CR6A 뱅크 · EXT CLIP · PIX_CNTL 11 · HDW BSY · GE-RST · SR9 · 니블 스왑 · 선형 창 · PLL · CMR32B ★결함

- **증상**: 86Box pass 7 · fail 20 — 우리 축 27/0 (타이밍 행 제외).
  - `se46e8_*` 3 · `cr65_3c3_off`: 46E8 / 3C3(CR65 b2) b3 디코더 끄기가 없다 (DB014-B 9355-9406).
  - `cr6a_*` 3: 뱅크 = 마지막 쓰기를 합친 래치 — 스펙은 «CR6A ≠ 0 이면 CR6A, 아니면 CR35|CR51» (아래 §1.31 의 CR69 와 같은 규칙).
  - `extclip_line`/`_blt`: 외부 클립이 직선·BLT 에 안 걸린다 · `pixcntl11_*`: PIX_CNTL 11 (CPU 데이터 마스크) 없음.
  - `hdwbsy_wait` · `gerst_idle`: 9AE8 HDW BSY 가 안 서고, GE 리셋 뒤 상태가 그대로.
  - `sr9_port_rd`: SR9 b7 (MMIO 전용) 에서도 포트 읽기가 응답한다 (7267-7270).
  - `nbl_wr`/`_rd`: CR53 니블 스왑 창이 없다 · `law1m_out` · `law2m_in`: 1M/2M 선형 창 크기를 안 본다.
  - `pll_m_b7`: SR13 b7 을 M 에 포함한다 (M 은 7 비트) · `cmr32b_mmio`: MMIO 쓰기에서 CMR32B(9AE8 b9) 가 결과를 바꾼다.
- **우리 쪽**: `970de07b` · `90d3011d` 로 스펙대로.

### 1.31 ViRGE/DX 잔여 (`virgeres`): 디코드 게이트 · 되읽기 · 서브시스템 ID · 뱅크/표시 시작 합성 · 서명 · DMA · 직렬 포트 ★결함

- **증상**: 86Box pass 20 · fail 31 — 우리 축 51/0.
  - 디코드 게이트: `cr40_gate` (CR40 b0) · `cr65_b2_gate` (CR65 b2 = MMIO RAMDAC) · `d8_cr37_io_gate` (CR37 b0 ∧ PCI04 b0) ·
    `cr53b5_10/11_a000` (CR53 b5 B8000 창일 때 A0000 = VGA 메모리).
  - 되읽기·래치: `cr69_vs_cr31` · `cr31_b54_rw` · `cr51_b10_rw` · `bank_cr6a_over_cr35` — 86Box 는 CR31/CR51/CR69 와
    CR35/CR51/CR6A 를 «마지막 쓰기를 합친 래치» 로 읽히고 그것으로 주소를 낸다.  책: 레지스터는 R/W 이고
    «CR69 ≠ 0 이면 CR31 b5-4 · CR51 b1-0 은 무시» (DB019-B 11579-11583; CR6A 11605-11609 도 같은 꼴).  **vgafuzz-virge
    골든의 crc 차이 28 행(`970de07b` 부터)과 p= 열 차이는 이 한 규칙**이다 (HEAD 와 미커밋 판 동일 확인).
    `bank_cr31b0_off`: CR31 b0 = 0 에서 뱅크 오프셋을 끄지 않는다 (10234-10240).
  - `d13_cr3f_ro` · `d27_cr23_a5_gate`: CR3F 읽기 전용 · CR23 의 CR39 = A5 게이트가 없다.
  - `d9_cr8x_copy` · `d10_mirror*`: PCI 2C-2F 가 고정 8A015333 — CR81-84 반영 · CR37_2 의 ROM 40h 복사가 없다 (DX delta §3.9).
  - `clk_count` · `sig_reset_ff` · `sig_frame_black`: SR14/16/17 클럭 시험 계수기 · SR18/CR6E 서명이 없다 (§9.4, §8.7).
  - `fill_xy*` 3: 채우기가 XP/YP 방향을 따른다 (채우기는 무시).  `altport_d000`: 새 MMIO 의 D000-EFFF 이미지 포트 없음.
  - `mm8510_rw` · `mm8204_rw` · `vdma_en_rd0` · `cdma_en_rd`: 레지스터가 FFFFFFFF/0 으로 읽힌다 · `mm81cc_b7_clr`: 81CC b7 자기 해제 없음.
  - `cdma_bm_off`: 명령 DMA 가 PCI04 b2(버스 마스터) 꺼짐에도 돈다 — 명령 DMA 자체(`cdma_reg`·`cdma_rp`)는 86Box 가 맞다.
  - `ser_e8_*` · `ser_e2_wr`: I/O E8/E2 직렬 포트가 없다 (CR6F, 11709-11721).
- **우리 쪽**: `167e0a6c` · `970de07b` · `bda616fe` 로 스펙대로.

### 1.32 세 카드 잔여 2 차: 102H · S3d 리셋 · CR45 b4 · PSFC 001 · SR18 · GR31[6] · CR5E[5:4]=11 · 비디오 애퍼처 ★결함

- **t64res** `slp102_off` — 102H SLP MODE b0 = 0 에도 칩이 응답한다 (DB014-B 9343-9365).  rd/on/ign 은 86Box 도 PASS.
- **virgeres** `rst_8504_abort` · `rst_cr66_abort` — MM8504 b15-14 = 10b / CR66 b1 에서 진행 중 CPU 소스 BitBLT 가
  그대로 이어진다 · `hwc_1280` — ViRGE 의 CR45 b4 오른쪽 저장이 없다.
- **virgestr** `psfc_001_*` — 1 차 PSFC 001 복제가 없다 (14472, 4031-4036).
- **cl46res** `sg_one_frame` — SR18[0] 이 늘 0 (시작 · 자기 해제 없음, 11339-11342) · `bc000_*` — GR31[6] 의
  BC000 시스템 소스 창이 이 시험(8 bpp 색 확장)에서 받지 않고 A0000 쓰기를 소스로 먹는다.  SR8 DDC 두 행은 86Box PASS.
- **cl46ovl** `dbuf_11_blt` — 86Box 는 비디오 창을 거의 그리지 않아 분류 불가(§1.21 쪽 기존 관찰과 같다).
- **cl46vap** (새 스위트) — 넷째 애퍼처 쓰기가 VRAM 에 닿지 않는다(`yuv12_off` 의 평이한 별칭까지 FAIL):
  yuv12_* 4 · decim_lo/a21/word_lo FAIL, decim_hi_drop/word_hi 는 «아무것도 안 닿음» 이라 우연 PASS, 창 두 행 SILENT.
- **우리 쪽**: `cff2faef` · `c85531c6` · `9e3c2043` · `a5a9af91` · `99efcfc7` · `949874de` 로 스펙대로.

### 1.33 Cirrus: 8bpp lowres 가 CR01 이 센 픽셀의 절반만 그린다 ★결함

- **증상**: Sonic & Knuckles Collection(Win98, DirectDraw 전체 화면) 의 320x240 모드가
  **왼쪽 절반만 가로 2배**로 나온다 (우리 축 · 86Box 둘 다).
- **모드**: SR07=0xa1 (확장 8bpp) · CR01=0x27 (40 문자 = 320 dot) · CR13=0x28 (줄 320 B) ·
  CR09=0x41 (두 줄씩) · CR00=0x2d (400 dot) · VCLK 3 = 12.6 MHz (SR0E=1e · SR1E=23).
- **근인**: `linedbl = dispend*9/10 >= hdisp` (432 >= 320) → `svga_render_8bpp_lowres`.
  lowres 는 원본 픽셀 하나를 2 dot 로 내므로 **hdisp dot 에 hdisp/2 픽셀** — 한 줄의 반.
- **하드웨어와 다르다는 근거**: VRAM 에 320x240 프레임이 통째로 있다 (줄 320 B) ·
  12.6 MHz / 400 dot = 31.5 kHz → dot 하나 = 픽셀 하나 · QEMU `cirrus_get_resolution` 은
  (CR01+1)*8 픽셀 그대로, Bochs `svga_cirrus.cc` 는 «두 줄씩 + 세로 > 가로» 면 출력 폭만 ×2
  (원본 전부) — 계보가 다른 두 축이 다 «전부 보인다».
- **수정** (`vid_cl54xx.c` §lowres-source-width): lowres 를 고른 때 hdisp·dots_per_clock ×2 —
  2*hdisp dot 에 CR01 이 센 픽셀 전부.  우리 `cirrus_geom()` 도 같이 (`w <<= 1`).
- **검증 안 한 것**: 86Box 쪽 수정 후 화면 (그 스냅샷은 86Box PII 에서 FXSR 없음으로 죽는다 —
  86Box 에 직접 설치해 봐야 한다) · lowres 를 타는 다른 확장 8bpp 모드의 회귀.

### 1.34 Cirrus: 16bpp lowres 가 한 줄에 원본 두 줄치를 그린다 (우리 쪽은 고침 · 86Box 는 미수정) ★결함

- **증상**: Pandemonium(Win98, DirectDraw «320x240, Thousands of Colors») — 86Box 콜드 부팅 화면이
  **320 픽셀 그림이 가로로 두 번 이어 붙은 640 dot** 로 나온다.
- **모드**: SR07=0xa3 (16bpp) · CR01=0x27 (320 dot) · CR13=0x50 (줄 640 B = 320 픽셀) · CR09=0x41 ·
  SR0E=1e · SR1E=23 · 숨은 DAC 0.
- **근인 (86Box)**: `svga_render_16bpp_lowres` 가 고르는 갈래는 맞는데 원본을 640 픽셀치 읽는다 (화면에 다음
  줄이 이어 보인다) — 정확한 hdisp 유도는 미조사.  **우리 쪽**: 15/16/24bpp 평평한 루프에 lowres 처리가
  아예 없었다 → §lowres-source-width-hicolor (출력 폭 ×2 · 원본 gx>>1).
- **하드웨어 근거**: §1.33 과 같다 (QEMU · Bochs 는 CR01 이 센 픽셀 전부를 4:3 으로).
- **검증 안 한 것**: 86Box 수정 · 다른 lowres 15/24bpp 모드.

### 1.35 ViRGE/DX: DX 모드 비원근 텍스처 삼각형에 앞 삼각형의 TBU/TBV 가 남아 그림이 찢어진다 ★결함 (판정은 우리 선택)

- **증상**: 대항해시대 4 PK (Win98, 3D 에뮬레이션 모드 꺼짐 · 제조사 Direct3D HAL) 항해 화면의 오른쪽 두 상자
  (풍향·배 · 키) 가 86Box 콜드 부팅에서 **조각난 그림** 으로 나온다.
  같은 장면에서 3D 에뮬레이션을 켜면 (소프트웨어 렌더) 상자가 온전하다.
- **트레이스 (우리 축, DBG_CLASSES=S3D)**: HAL 은 B508_31=1 (DX 모드) 인 채 CMD 0001 (lit · 비원근) 로 상자를
  그린다.  U/V 는 호환 모드 프레임과 같은 값을 쓰고, B504/B508 b19-0 (TBV/TBU) 은 다시 쓰지 않아 바로 앞 원근
  삼각형 (바다) 의 f300 / 3f00 이 남아 있다.
- **근인 (86Box)**: `tex_sample_normal` 이 모드와 무관하게 `state->tbu/tbv` 를 더한다 → 텍셀 (31.5, 121.5) 쯤
  밀린 채 감싸기.  우리 축이 그 값을 적용했던 중간 판도 똑같은 그림이었다.
- **하드웨어 근거**: 없음.  DX 델타 (2004-2005) 는 DX 모드의 0001/0010 을 «예약» 이라고만 적는다.  우리 쪽 `2236d6d1`
  §dx-nonpersp 는 «DX 모드 비원근 삼각형은 TBU/TBV 를 쓰지 않는다» 로 정했다 — HAL 이 쓰는 방식과 맞는 유일한
  해석이라는 판단이다 (실기 대조 없음).
- **검증 안 한 것**: 실기 ViRGE/DX · 다른 DX HAL 사용 게임.

### 1.6 (오라클 아티팩트 — 결함 아님)

- **`changedvram || fullchange` 일 때만 그린다**: 레지스터만 만지는 스텝은 둘 다
  안 세우므로 **직전 스텝의 그림**을 해싱한다.  우리는 매 프레임 그리니 차이가
  우리 결함처럼 보인다.  86Box 입장에선 정당한 최적화 → 우리 쪽에서 강제
  리페인트로 흡수(`b0dcda5`).
- **오버스캔을 계산만 하고 안 그린다**: `enable_overscan` 기본 0.  유닛 테스터는
  그 숫자를 보고하지만 화면엔 없다 → 판정에서 제외, 진단으로만(`eb039ef`).

---

## 2. QEMU · Bochs

### 2.1 SB16: DSP write-buffer status 가 항상 ready ★결함

- **증상**: Prince of Persia 에서 왕자가 낙사할 때, 바닥에 닿는 순간 비명이 끊기고
  데스 사운드가 나와야 하는데 **비명이 끝까지 재생되고** 그 재생이 자연 완료된
  뒤에야 다음 프레임이 나온다.
- **메커니즘**: 게임의 죽음/문 사운드 루틴은 `0x2x0C`(DSP write-buffer status)를
  폴링해 bit7(busy)로 진행 중인 DMA 를 감지하고, busy 면 `OUT 0x2xC,0xD0`
  (8비트 DMA 일시정지)로 재생 중인 샘플을 **즉시 끊는다**.  status 가 항상
  ready(0x7F)면 그 분기가 발동하지 않아 게임은 샘플의 자연 완료를 기다리며
  ~60k 회 스핀한다 → 프레임 정지.
- **근거**: **DOSBox-staging 은 맞게 한다** — `write_buffer_at_capacity()`
  (soundblaster.cpp)가 활성 DMA 에 남은 데이터가 있으면 busy 를 보고한다.
- **QEMU 에서 재현**: `make new-dos` 로 QEMU 를 띄워 PoP 에서 왕자를 낙사시키면 이 증상이 나온다.
- **우리 쪽**: DOSBox 를 미러 — 활성 DMA 에 남은 데이터가 있으면 busy.

### 2.2 PIT: control word 쓰기의 강제 엣지가 없다 ★결함

- **증상**: Tyrian 의 타이틀 등 특정 국면에서 음악이 **엄청나게 느리게** 재생된다.
  음악만이 아니라 프레임 페이싱 전체가 ~25배 슬로모션(종료 모달 펄스 0.4 step/s,
  마우스 ~1fps).
- **메커니즘**: 8254 는 control word 를 쓰면 OUT 을 새 모드의 초기 상태로 **즉시
  강제**한다(mode 0 은 low, 그 외 high).  ch0 의 OUT 은 PIC IR0 에 직결이므로
  low→high 강제는 **IRR 을 래치하는 상승 엣지**다.
  Tyrian 은 매 vretrace 마다 ch0 을 풀 재프로그램(`0x4300` = 14.376ms)해서 69.57Hz
  타이머를 vsync 에 위상 고정하는데, 그 쓰기가 주기의 ~99% 지점(mode 3 의 low half,
  즉 **이전 주기의 절반이 지난 뒤**)에 떨어진다.  실 HW 는 그래서 프레임당 정확히
  1 IRQ0 엣지를 얻는다.  강제 엣지가 없으면 카운터가 터미널에 도달하지 못하고
  (재프로그램이 만료 91µs 전에 영구히 선행) **IRQ0 기근**이 된다.
- **근거**: Bochs 는 맞게 한다 — `program command → set_OUT(1) → DEV_pic_raise_irq(0)`.
  Intel 82C54 의 control-word 동작 그대로다.
- **QEMU 에서 재현**: QEMU userspace PIT 도 같은 엣지를 잃어 같은 증상 (Tyrian).
- **우리 쪽**: ch0 OUT 핀 모델 — TSC-lazy OUT 파생 + 포트 쓰기 시점 동기 계산으로 강제 엣지를 만든다.

### 2.3 Cirrus 256색: Win3.1 데스크톱이 가로 띠로 갈라진다 ★결함 (QEMU; Bochs 는 과거 관찰)

- **증상**: Win3.1 + Cirrus 256색 데스크톱이 **가로 띠로 쪼개진다** — 넓은 흰 띠와
  정상 내용이 번갈아 나오고, Program Manager 타이틀바가 화면에 **두 번** 보인다.
  즉 그림의 일부 밴드가 엉뚱한 행에 그려지고 나머지는 갱신되지 않는다.
- **재현**: QEMU 에서 난다.  86Box 에서는 나지 않는다.  Bochs 는 현재 재현되지 않는다
  (예전 관찰과의 차이는 미규명).
- **우리 쪽 근인 (해결)**: Cirrus 쓰기 파이프라인 — write mode 0-3 의 map_mask/
  set_reset, 확장 write mode 4/5 color-expand (SVGA256.DRV 가 wm4 로 크롬을 그린다).
  우리 Cirrus 코어는 86Box `svga_write_common` 계보다.
- ★**QEMU·Bochs 의 근인은 아직 규명 안 됨.**  QEMU 의 `hw/display/cirrus_vga.c` 는
  뱅킹(GR09/GR0B)과 GR05 write mode 를 구현하고 있으므로 **우리와 같은 근인이 아니다.**
  같은 증상이 같은 원인을 뜻하지 않는다 — 확정된 것은 "실기에 가장 가까운 축과
  갈린다"까지다.

### 2.4 Cirrus: 4의 배수 창 이동이 어긋나게 적용된다 ★결함 (QEMU + Bochs)

- **증상**: Win3.1 **기본 256색 드라이버**(SVGA256.DRV)에서 창을 옮기면 프레임은
  새 위치로 가는데 **내용이 프레임을 따라가지 않는다** — 조각들이 서로 다른 양만큼
  이동한다.
- **메커니즘**: 변위가 4의 배수일 때 드라이버는 창을
  **바이트가 아니라 4바이트 단위로** 옮긴다 — Cirrus 스케일 주소지정을 켜서
  (SEQ4 chain-4 off = ×4, GR0B ADDR_BY8 = ×8, ADDR_BY16 = ×16) 한 단위가 4/8/16
  바이트가 되게 한다.  그러면 **영역과 변위를 그 배수만큼 확대해서** 바이트 주소로
  풀어야 한다 (실 Cirrus / 86Box `svga_write_common`: `addr <<= k`).
  **그 확대 없이 숫자를 그대로 바이트로 적용하면** 복사가 의도한 1/2^k 넓이를,
  의도한 1/2^k 거리만큼만 옮긴다.
- **★조건 두 가지 — 안 지키면 안 나온다**:
  1. **기본 256색 드라이버**여야 한다.  Cirrus 네이티브 드라이버는 이 경로를 안 쓴다.
  2. 변위가 **4의 배수**여야 한다.  3픽셀 이동은 멀쩡하다.
- **재현**: QEMU · Bochs 모두.  이동 뒤 프레임과 내부가 다른 양만큼 옮겨진다 (메뉴 글자·
  아이콘 라벨이 잘리고 옛 픽셀이 남는다).  QEMU 에서는 §2.3 의 띠 위에 겹쳐 나오므로
  **이동 전후 두 장을 놓고 무엇이 변했는지**로 가른다.  86Box 는 맞다.
- **우리 쪽**: 스케일 모드에서 0xA0000 을 트랩해 ×2^ashift 래치 블록복사를 에뮬레이션한다
  (빠른 ×1 경로는 직매핑).
- ★위 조건 두 가지 때문에 화면을 쳐다보는 것으로는 안 잡힌다 — Windows 를 켤 때마다 창을
  4 픽셀 단위로 옮겨 본다.

### 2.5 UART: IIR 읽기가 THRE 인터럽트를 **무조건** 지운다 ★결함 (Bochs)

- **증상**: `comport` 테스트의 `prio.thre` 한 줄만 갈린다 (COM1·COM2 각 1건).  우리·86Box 는 `0x02`(THRE), Bochs 는 `0x01`(대기 인터럽트 없음).
- **재현**: 루프백에서 IER=0x03(RDA+THRE) 로 두고 THR 에 한 바이트 → IIR 이
  RDA(`0x04`) 를 보고 → RBR 을 읽어 수신을 비움 → **IIR 재독**.  THRE 조건은 그
  사이 아무도 소비하지 않았으므로 남아 있어야 한다.
  `tools/tests/device/comport.c` + `experiments/ini/ports/comport.ini`.
- **근인**: `docs/ref/bochs-master/iodev/serial.cc` 의 `BX_SER_IIR` 읽기가 어느 소스를
  보고했는지와 무관하게 마지막에 `s[port].tx_interrupt = false;` 를 실행한다.
  ∴ **다른 이유로** IIR 을 한 번 읽으면 계류 중이던 THRE 가 조용히 사라진다.
- **상류가 스펙과 다르다는 근거**: PC16550D 데이터시트의 Interrupt Control
  Functions 표에서 THRE 의 Interrupt Reset Control 은
  *"Reading the IIR Register **(if source of interrupt)** or Writing into the
  Transmitter Holding Register"* 다.  괄호가 명시적이다 — THRE 가 **보고된
  소스일 때만** 지워진다.  86Box 는 그렇게 구현한다 (`device/serial.c`
  `serial_read` case 2: `if ((ret & 0xe) == 2)` 안에서만 `SERIAL_INT_TRANSMIT`
  를 내린다).  우리 `src/guest/port/com.c` 도 같다.
- **왜 실제로 문제인가**: 인터럽트 구동 드라이버는 하나의 ISR 에서 IIR 을 읽어
  분기한다.  수신 인터럽트를 처리하려고 읽은 그 한 번이 송신 인터럽트를 먹으면,
  드라이버는 THR 이 빈 것을 영영 통보받지 못하고 송신이 멈춘다.
- **판정**: 우리 축이 맞다.  테스트는 데이터시트 쪽 기대값을 유지하고, Bochs
  축의 이 한 줄은 **알려진 상류 결함으로 기대된 불일치**다.

### 2.6 LPT: Bochs 의 패러럴 포트엔 **가상 프린터가 항상 붙어 있다** (오라클 아티팩트 — 결함 아님)

- **증상**: `lptport` 테스트에서 **스트로브 엣지 뒤** 상태 레지스터가 갈린다.
  우리 `0xD8`(유휴), Bochs `0x58`(nBUSY=0).
- **근인**: `docs/ref/bochs-master/iodev/parallel.cc` 의 `virtual_printer()` 가
  스트로브마다 `STATUS.ack = 0; STATUS.busy = 1;` 을 세운다.  이 프린터는 옵션이
  아니라 포트에 **영구 결선**돼 있다(`file` 파라미터가 비어 있어도 상태 로직은 돈다).
- **왜 결함이 아닌가**: Bochs 는 자기 목적(호스트 파일로 프린트)에 맞게 동작한다.
  갈리는 이유는 **연결 장치의 유무**지 포트 모델의 오류가 아니다 — 우리 LPT 에는
  아무것도 안 꽂혀 있다 ([../device/DESIGN-SERIAL-LPT.md](../device/DESIGN-SERIAL-LPT.md) §1).
  ∴ 스트로브 뒤 상태를 대조하면 **빈 포트 대 프린터 꽂힌 포트**를 비교하는 것이다.
- **우리 쪽 흡수**: `tools/tests/device/lptport.c` 가 **모든 상태 판정을 스트로브
  이전에** 몰아 두고, 그 경계에 이유를 적어 뒀다.  나중에 우리가 프린터를 3층으로
  붙이면 그때는 스트로브 뒤도 비교 대상이 된다.
- 증상만 보면 「Bochs 가 read-only 상태 포트 쓰기에 반응한다」로 읽히지만, Bochs 는
  `base+1` 에 쓰기 핸들러를 등록하지 않는다 (`parallel.cc` — `base+0` 과 `base+2` 뿐).
  원인은 그 직전의 스트로브다.

### 2.7 ES1370: 바이트 · 워드 레지스터 접근이 통째로 틀린다 ★결함 (QEMU 11.1.4 · 2026-12-13)

- **증상**: XP (내장 드라이버 `wdma_ens.inf` · «Creative AudioPCI (ES1370)») 가 장치를 잡지만
  **소리가 한 번도 안 나고** (로그온 소리 없음) **로그오프에서 영영 멈춘다** («로그오프 중…» · vCPU 는 HLT).
  그동안 DAC1 만 5512 Hz 로 220 프레임 고리를 돌아 0.75 초 간격의 같은 높이 짧은 소리가 되풀이된다.
  KVM · split irqchip · CT5880 이 깔린 마스터 · 깔리지 않은 마스터 모두 같다.
  상류 이슈 #2243 «ES1370 sound card can crash the Windows 2000 and Windows XP guest» (열림 · 원인 없음) 이 이것으로 보인다.
- **근인**: `es1370_io_ops` 가 `.impl.min_access_size = 4` 인데, 메모리 코어의
  `access_with_adjusted_size()` (`system/memory.c` · `/* FIXME: support unaligned access? */`) 는
  바이트 읽기 `C005h` 를 **주소 5 · 크기 4 그대로** 장치에 넘긴다.  `es1370_read` 의 switch 에 5 는 없으니
  `default: val = ~0U`.  쓰기도 같아서 `C001h` · `C002h` · `C021h` (CONTROL · SERIAL_CONTROL 의 위쪽 바이트 —
  `P1/P2INTEN` 등) 쓰기가 **버려진다**.
  드라이버는 코덱 바쁨 (`STAT_CSTAT` = STATUS 바이트 1 bit 2) 을 `C005h` 바이트로 폴링하므로 늘 «바쁨» 을 보고
  타임아웃까지 돈다 — 한 판 (≈5 분) 에 `C005h` 읽기 15 466 496 번 · 전부 `0xffffffff`.
  인터럽트 허용이 안 들어가니 IRQ 5 (이 장치) 에는 인터럽트가 한 번도 안 온다 (`info irq`).
- **근거 (자기 자신 · 스펙)**: ES1370 레지스터는 바이트 · 워드로 접근할 수 있다 (`.valid.min_access_size = 1` 을
  QEMU 스스로 선언).  고친 길로 증상이 사라진다 — 읽기는 `addr & ~3` 에서 읽어 `(addr & 3) * 8` 만큼 밀고,
  쓰기는 같은 dword 를 읽어 그 바이트들만 바꿔 넣는다 (`.impl.min_access_size = 1`) → 같은 마스터 · 같은 판에서
  로그온 · 종료 소리가 나고 XP 가 스스로 전원을 끈다 (`verdict=OFF` 139.7 s · 우리 축과 같음).
  시험 패치 = `bench-results/20261213-xpsnd/patch/es1370-subdword.patch` (커밋 안 함 · 대조군 바이너리는 순정으로 되돌림).
- **재현**: `tools/winbench/osab/osab-run.sh qkvm xp …/scen/probe/xp-settle.txt` (QEMU 축 `-device ES1370`) ·
  레지스터 접근은 `-trace memory_region_ops_read -trace memory_region_ops_write` 에서 `name 'es1370'` 만 거른다.
- **우리 쪽**: 우리 CT5880 (`src/guest/sound/`) 은 같은 드라이버 계열로 로그온 · 종료 소리를 내고 정상 종료한다.

### 2.8 PIT (KVM): 61h 쓰기마다 커널 8254 의 모든 카운터가 처음부터 다시 센다 ★결함 (QEMU 11.1.4 + KVM · 2026-12-16)

- **증상**: WinBench 96 이 Win95 에서 시작하자마자 «Wb96 프로그램에서 오류» — 상세는 `WB96.EXE` 04x!:3CAD 의 나누기 오류.
  `-cpu host` · `pentium2` 모두 같다.  TCG 와 `-machine pc,kernel_irqchip=split` (PIT = QEMU 것) 에선 끝까지 돈다.
- **근인**: 커널 PIT 일 때 61h 는 `pcspk.c` 가 받아 `pit_set_gate` → `kvm_pit_set_gate` (`hw/i386/kvm/i8254.c`) 가 상태를 읽어
  GATE 만 바꾸고 `KVM_SET_PIT2` 로 통째로 되쓴다.  커널의 `kvm_vm_ioctl_set_pit2` 는 세 카운터 모두 `kvm_pit_load_count` —
  `count_load_time = ktime_get()` (카운터 0 은 타이머도 다시 건다).  실 8254 는 GATE 가 내려가면 카운터 2 가 그 자리에 설 뿐이고
  다른 카운터와는 무관하다.
- **게스트가 한 일**: 카운터 2 (모드 2) 로 DIV 루프를 재고 61h 로 GATE 를 내린 다음 센 값을 읽는다 → 늘 «방금 다시 시작한» 3–4 틱.
  WB96 은 긴 루프 − 짧은 루프로 나누는데 둘 다 4 → 0 (실패한 판의 게스트 메모리에서 확인).
- **재현**: `tools/winbench/osab/w95/pit61/pit61.asm` (부트 섹터).  긴 / 짧은 루프 틱 = 커널 PIT 3 / 3 ↔ 61h 를 안 쓰고 읽으면 36–43 / 4–5 ·
  split 45–51 / 13.
- **벤치**: Win95 의 QEMU-KVM 축은 split 이 기본이다 (`osab-run.sh`).

---

## 3. SeaBIOS (`vgasrc/clext.c`) — Cirrus VGABIOS

상류 SeaVGABIOS `clext.c` 의 모드 테이블은 **QEMU 의 Cirrus 모델을 상대로** 쓰였다.
아래는 전부 **실 GD5446 ROM 과 대조해** 확인한 것이고, 실 ROM 이 하는 일이 근거다.

| 항목 | 커밋 | 근거 |
|---|---|---|
| 표시 시작주소 상위비트를 CRTC 8-11 로 인코딩 (16-19 여야 함) | `2cd1f92` | 커밋 본문이 **"upstream SeaBIOS 도 같은 버그"** 라고 명시.  256KB 넘는 시작주소(640x480+ 페이지 플립 전부)가 깨진다 — Duke3D VESA |
| 레거시 VGA 모드 번호가 VBE 모드 리스트에 샌다 | `e8b6e19` | 실 GD5446 VBIOS 는 0x100 미만을 하나도 안 올린다.  Duke3D 가 목록에서 320x200 을 골라 LFB 에 그리고 깨졌다 |
| 24bpp 행 오프셋이 tight (1024 배수 패딩 아님) | `7553783` | 실 ROM 은 패딩한다 — Win3.1 16M 드라이버가 3072 간격으로 그리는데 우리는 2400 으로 스캔 |
| SR07 상위 니블(리니어 어퍼처)을 모든 SVGA 표에 세움 | `0b4f942` | 그 니블은 "0xA0000 창은 디코드 안 됨" 선언인데 SVGA256.DRV 는 그 창으로 뱅킹한다 |
| SR01 비트5(화면 끄기)를 세운 채 모드셋 종료 | `c1dbaa7` | 실 ROM 은 0x01 로 끝낸다.  86Box 는 이 비트를 그대로 읽어 `svga_render_blank` 선택 |
| 어트리뷰트 파일·MISC·VCLK 미프로그램 | `6bdc531` | AR10 은 직전 모드 값이 남고 AR13 은 **한 번도 안 쓰인다**; MISC 는 아예 안 쓴다; VCLK 넘버레이터 넷을 한 값으로 덮는다 |
| **MCLK(SR1F)을 한 번도 안 쓴다 → 0 으로 읽힌다** | §3.1 | 실 ROM 은 22개 모드 **전부**에서 SR1F=0x2d (`docs/ref/vbios/cirrus-vbios-regdump.log`).  메모리 클록을 물어보고 그 답으로 나누는 드라이버는 **#DE** 를 맞는다 — Win3.1 + DCI54X6.DRV 가 .avi 를 여는 즉시 「0으로 나뉘어졌거나 숫자가 너무 큼」 |

우리 대응은 개별 수정을 쌓는 대신 **모드 테이블을 실 ROM 덤프에서 생성**하도록
바꾼 것이다(`6bdc531`).  그래서 상류에 낼 때는 **개별 수정으로 다시 분해**해야 한다.

### 3.1 ★POST 시점 보드 상수 — 모드 테이블 생성이 원리상 못 덮는 구멍

마지막 행(SR1F)은 앞의 것들과 **성격이 다르고**, 그래서 따로 적는다.

모드 테이블을 실 ROM 덤프에서 생성하는 대응(`6bdc531`)은 **모드마다 달라지는**
레지스터만 옮긴다.  실 ROM 이 POST 에서 한 번 쓰고 모드가 바뀌어도 그대로 두는
**보드 상수**는 어느 모드 테이블에도 안 들어가므로 그 방식으로는 영원히 안 옮겨진다.
`docs/ref/vbios/cirrus-vbios-regdump.log` 안에서 22개 모드 전부 같은 값인 것들이 정확히 그것:

| 레지스터 | 실 ROM | 우리 | 상태 |
|---|---|---|---|
| SR1F (MCLK) | `2d` | `00` | ★**고쳤다** — divide overflow 의 실제 분모 |
| SR09 | `44` | `00` | 남겨 둠 — 측정된 소비자 없음 |
| SR0A | `40` | `18` | 남겨 둠 — 상류가 `SR0F & 0x18` 을 쓴다 |
| SR14 | `08` | `00` | 남겨 둠 |
| SR17 | `21` | `20` | 남겨 둠 (비트0만 차이) |

넷을 안 고친 이유는 **측정된 소비자가 없어서**다 (근거 없이 넣은 규칙은 반례 하나에
지워진다).  대신 안 보이게 두지는 않는다 —
`tools/tests/device/clregs.c`(시나리오 `clregs`)가 매 실행마다 SR/GR/CR 전 공간을
찍으므로 다섯 개 전부 행으로 남는다.

★이 부류는 `vbiosreg`(두 펌웨어의 모드셋 후 레지스터 대조)를 통과한다.  그 채널
(`vga_regsch.h` 12개 + CRTC 타이밍 + AR + MISC)이 "그림을 결정하는 것"으로 골라져
있어서, 아무것도 그리지 않는 스크래치/클록 레지스터가 통째로 빠져 있었기 때문이다.
**소비자가 드라이버뿐인 상태는 프레임을 비교해서는 절대 안 잡힌다.**

---

## 4. virglrenderer

### 4.1 `virgl_renderer_reset()` 뒤 펜스 스레드가 없다 — 알림 fd 는 열린 채 ★결함 (1.0.0 · 본선 2026-12-16)

- **증상**: `VIRGL_RENDERER_THREAD_SYNC` 로 열고 리셋하면 `virgl_renderer_get_poll_fd()` 의 fd 가 다시는 안 울린다.  그 fd 를 기다리는 VMM 은
  제 제한 시간까지 펜스를 못 거둔다 (우리 100 ms → glmark2 화면 밖 11 fps).
- **근인**: `vrend_renderer_prepare_reset` 이 `vrend_free_sync_thread` 로 스레드를 끝내고, `vrend_renderer_reset` 은 되살리지 않는다 (1.0.0 주석
  «TODO respawn sync thread»).  1.2.0 · 1.3.0 · 본선은 `use_async_fence_cb` 일 때만 되살린다.  `eventfd` 는 안 닫고 −1 로도 안 바꾼다 —
  헤더는 이 fd 로 «기능이 켜졌는지» 알라고 한다 (`virglrenderer.h` THREAD_SYNC 설명).
- **확인**: 리셋 뒤 프로세스에 `vrend-sync` 스레드가 없음 (`/proc/<pid>/task/*/comm`) · 리셋을 건너뛰면 있고 1 500 fps.
- **우리 쪽**: `host/virgl.c` §v3-sync-thread 가 피한다.

## 5. 상류에 낼 때 필요한 것

- **86Box**: `tools/86box-patches/` 의 패치들은 제출 형식(제목 + 근거 + 측정)이다.  다만 재현이
  우리 하니스에 묶여 있다 — `clhires.c` 는 우리 fixture 빌드를 쓰므로, 상류용으로는
  **자립 실행 파일이나 글로 쓴 재현 절차**로 바꿔야 한다.  1.1 은 실 ROM 레지스터
  표가 근거의 핵심이라 그 표를 같이 내는 것이 좋다.
- **SeaBIOS**: 위 표의 항목별로 분해.  우리 트리는 생성 테이블로 갈아탔으므로
  그대로는 못 낸다.  `2cd1f92`(시작주소 인코딩)가 가장 독립적이고 근거가 분명해
  첫 후보다.

## 6. 규칙

- 상류를 고치면 **양쪽을 같이 고쳐 맞춘다**.  갈라진 채 두면 골든이 무엇의
  답인지 알 수 없게 된다.
- 86Box 를 고치면 [ORACLE-86BOX.md](ORACLE-86BOX.md) 의 «우리가 얹은 변경» 표와
  `experiments/golden/vga/*` 재동결이 함께 따라온다.
- 새 항목을 추가할 때는 §분류 규칙을 통과시킨다.  근거를 못 갖춘 후보는 여기 적지 않는다 —
  기록에 근거가 없으면 먼저 그 축을 돌려 본다 (`make new-dos` / `new-bochs` / `86run.sh`).
