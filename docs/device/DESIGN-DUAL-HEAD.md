# 듀얼 모니터 — 보조 비디오 카드

> 상태: **구현됨** (`video2` 슬롯 · 카드 두 번 컴파일 · 호스트 둘째 출력 / SDL 둘째 창 / 핫키 전환 · Setup · 스냅샷).
> 확인 축: 한글 Win98 SE — 실 Award 와 SeaBIOS · 실 VBIOS 와 오픈 VBIOS · 주 Trio64 + 보조 Cirrus · 주 Cirrus + 보조 ViRGE/DX
> (POST · 확장 · 둘째 모니터에 창 · 재부팅 · 스냅샷 왕복).  결정 출처는 줄마다 적는다 (사용자 / 측정 / 내 판단).
> 근거 측정 = [DESIGN-DEVICE-OPTIONS.md](DESIGN-DEVICE-OPTIONS.md) §1.2 (86Box 확인).

## 1. 목표와 결정

- **당대 실기 꼴 = 카드 두 장** (사용자 11-20).  카드 한 장에 단자 둘 (G400 DualHead 1999 ~) · 온보드 + 카드는 하지 않는다.
- **보조 카드로 달 수 있는 것 = Cirrus GD5446 · S3 ViRGE/DX** (사용자 11-20).  근거: 86Box 에서 한글 Win98 SE 가
  둘을 보조로 초기화하고 바탕 화면을 넓혔다.  Trio64 는 Win98 내장 · S3 v2.11.03 드라이버 둘 다 «다중 디스플레이 미지원».
- ★**Windows XP 의 보조 카드 = Bochs Display + 우리 드라이버 (`osa-bochsvbe.iso` · bochsvid)** (2026-12-31 · 사용자 신고 «XP 에서 둘째 모니터가 안 나온다»).
  XP 내장 드라이버로는 위 둘 다 보조로 **시작하지 못한다** (코드 10 · 주 Voodoo3 · 우리 판).  S3 (`s3m.sys`) 는 찾기 함수 첫머리에서 A0000 · C0000 을
  «공유 안 함» 으로 요구한다 (고정 자원 표 · 역어셈블) — 주 카드가 쥔 자리라 실패하는 것으로 읽힌다.  Cirrus (`cirrus.sys`) 가 어디서 물러나는지는 안 봤다.  다른 오라클 대조는 못 했다
  (QEMU 에 Cirrus 둘: 화면을 못 얻음).  Bochs Display 는 옛 VGA 자원이 아예 없다 → 설정 탭에 모니터 1 · 2 · 확장 · 1024×768×32 · 다시 켜도 유지.
  메모리 16 MB · 2560×1600 까지 (2026-12-31 사용자 — 4 MB 로는 1600×1200 이 16 비트뿐이었다).  4 MB 때의 스냅샷은 크기가 달라 안 열린다.
- **XP 의 원래 동작 (결함 아님 · 2026-12-31):** 배경 그림은 주 모니터 크기로 한 번만 늘려 부 모니터 가운데에 놓는다 (남는 자리 = 바탕색).  주 모니터가
  **256 색 모드로 바뀌면** (DX-Ball · EFZ 등) 부 모니터의 배경 그림이 거의 까맣게 된다 · 바탕색과 아이콘은 그대로 · 게임을 끝내면 돌아온다 · 16 비트 게임 (DX-Ball 2) 은 멀쩡.
  같은 디스크를 QEMU (std VGA + bochs-display) 에 띄워 같은 게임을 돌리면 똑같다 (둘 다 우리 bochsvid 드라이버).
- 주 카드는 지금 고를 수 있는 카드 그대로 (std · Cirrus · Trio64 · ViRGE · 486 보드의 VLB 카드).  보조는 **PCI 보드만**
  (내 판단: Win98 의 보조 카드 = PCI/AGP · 우리 486 보드엔 PCI 없음).
- 같은 칩 두 장 (Cirrus + Cirrus 등) 도 막지 않는다 (내 판단: 인스턴스화하면 공짜 · 86Box 도 받는다 · Win98 이 그 조합을
  받는지는 확인 안 함 → §6).
- DOS 흑백 + 컬러 (MDA/Hercules) 는 이 문서 범위 밖 — 같은 «두 번째 카드» 틀을 쓰되 카드가 따로다 (PLAN §1.2 ②).

## 2. 실기·오라클에서 확인한 것 (86Box · 11-20)

| 사실 | 뜻 |
|---|---|
| Win98 이 **보조 카드의 VBIOS 를 직접 POST** 한다 (보조 화면 맨 위에 Cirrus VBIOS 1.25 배너) | 보조 카드도 옵션 ROM 을 싣고, 그동안 **레거시 VGA 자원 (3B0–3DF · A0000–BFFFF) 을 보조가 받아야** 한다 — Win98 이 PCI 명령 레지스터로 주 카드의 디코드를 끄고 보조를 켠 뒤 ROM 을 부른다 (§3.3) |
| 보조 화면에 «If you can read this message, Windows has successfully initialized this display adapter» | 보조 카드가 VGA 텍스트 모드로 자기 화면을 낸다 — 두 번째 스캔아웃이 처음부터 필요 |
| 둘째 모니터의 EDID 를 읽는다 («OS Adapter» 모니터) | DDC 도 카드마다 |
| 86Box 의 Video #2 는 앞 PCI 슬롯 → BIOS 가 그것을 주 VGA 로 POST | **우리는 `video` 슬롯 카드가 주 VGA 다** — 보조는 그 다음 슬롯 (§3.4) |

## 3. 게스트 쪽 모양

### 3.1 설정 키
- 슬롯 **`video2`** (DEVCLS_VIDEO 의 두 번째 슬롯) — 값 = `cirrus_gd5446` | `s3_virge_dx` | `bochs_display` (XP) | 비움 (devspec `only`).  옵션 키는
  `video` 와 같은 꼴 (`video2_bios` 등).  `devcfg_slot_of_class(DEVCLS_VIDEO, 0)` 자리는 주 카드.
- 게스트 모니터 연결: 주 카드 = Monitor-1 · 보조 카드 = Monitor-2 (DESIGN-SETUP-LAYOUT 의 «카드 출력마다 Monitor 행»).
- 게스트 모니터의 모델 (§mon-model · 12-06): `monitor_edid` = Monitor-1 · `monitor2_edid` = Monitor-2 (비움 = Monitor-1 과 같음) — 카드의 DDC 는
  연결된 모니터의 것.  Monitor-1 을 바꿀 때 Monitor-2 가 «같음» 이고 둘째 카드가 있으면 Monitor-2 는 전 값으로 굳힌다.

### 3.2 카드 인스턴스화 — **카드 소스를 두 번 컴파일**
- 왜 (내 판단): 상태 구조체 + 스레드 로컬 «현재 카드» 로는 파일·함수 범위 정적 변수 200 개 넘게를 하나라도 놓치면 두 카드가
  몰래 나눠 쓰고, 카드 0 의 뜨거운 경로마다 TLS 읽기가 붙는다.
- `src/guest/vga/` 의 카드 소스 (vga_fonts.c · voodoo.c 빼고 전부) 를 `-DVGA_CARD_IDX=1` 로 한 번 더 컴파일해
  `ld -r` 로 한 오브젝트로 묶고, 그 오브젝트가 정의하는 심볼을 전부 `c1_` 로 바꾼다 (vmm.mk `$(OBJDIR)/vga1.o`,
  `src/guest/vga/vga_card.h`).  정적 변수까지 저절로 둘이고 **카드 0 의 코드는 한 글자도 안 바뀐다** (성능 회귀 0).
  바깥 코드는 카드 1 을 `c1_` 이름으로 부른다.  카드끼리 달라야 하는 곳 (ini 슬롯 · PCI 위치 · 표면 · 스냅샷 모듈) 만
  `VGA_CARD_IDX` 로 가른다.
- 카드 1 이 바깥에서 가져다 쓰는 심볼 (nm -u) 중 갈라야 할 것: devcfg 슬롯 읽기 · `ept_kind_register` (VRAM·ROM·구멍) ·
  `snapshot_register` · `voodoo_scanout` · 초기화의 A0000 `vm_remap_page` · `ioport_set_*` · `mmio_register` ·
  `guest_surface`/게시 (→ `render_ctx.c` 도 카드 묶음에 넣는다).

### 3.3 레거시 VGA 자원의 주인 — **86Box 와 같은 의미** (11-20 · 내 판단: 정본을 따른다)

86Box 확인 (`OSA86_PCICMD=1` — PCI COMMAND 쓰기 + 장치 ID, `tools/86box/src/src/pci.c`; 소스 빌드는 `OSA86_GFX2=1`
이어야 Video #2 가 버스에 남는다 — SDL 프런트엔드가 지운다 · `OSA86_SDL_MON=<n>` 으로 그 모니터만 창에):
- 실 Award (p65up5) 는 **부팅 VGA 가 아닌 VGA 를 COMMAND 0 으로 끄고 다시 켜지 않는다** — 86Box 와 우리가 같다.
- Win98 은 그 꺼진 보조 카드에 BAR 를 새로 주고 (RAM 바로 위 — 128 MB 게스트에서 0x09000000), 디코드를 켰다 끄며 시험한
  뒤, 드라이버 설치 때 **두 카드의 COMMAND 를 번갈아 바꾼다** (`주 ← 0 · 보조 ← 3 · 보조 ← 0 · 주 ← 3` 반복 — 보조 ROM 을
  POST 하고 다루는 동안 주 카드를 버스에서 뺀다).  확장 뒤 보조 카드는 메모리만 (2) 켜져 LFB 로 그린다.
- 시험 중 주 카드를 끈 동안 **레거시 VGA 가 사라지는지** (I/O 3D4 = FF · 메모리 = 열린 버스) 를 본다 — 사라지지 않으면
  «하나 또는 그 이상의 그래픽 어댑터가 다중 디스플레이 기능과 호환되지 않습니다».
- 86Box 는 한 포트의 핸들러를 쌓는다 — 쓰기는 디코드 켜진 모두에게, 읽기는 AND (io.c).  위 순서 덕에 실제로 두 카드가
  동시에 디코드하는 때는 POST 직후 짧은 구간뿐이다.
- MS 하드웨어 지침 (PC 97 #44 · PC 98 #41) 은 «시스템이 VGA 자원을 동적으로 끄거나 옮길 수 있어야 한다» 까지 — 위가 그
  메커니즘 (PCI COMMAND) 이다.

우리 구현:
- 포트: 같은 포트를 두 카드가 등록하면 라우터 (vga_route.c) — 쓰기 둘 다 · 읽기 AND, 각 카드 핸들러가 자기 PCI04 b0 로 거른다.
- 메모리: 카드 영역마다 그 카드의 PCI04 b1 술어 + rank (mmio_set_decode).  **디코드하는 카드가 이기고 (둘 다면 주 카드),
  아무도 디코드 안 하면 첫 영역이 그대로 받는다** (그 카드의 게이트가 FF) — 영역을 없애면 접근이 «주인 없는 주소» 로
  떨어져 VRAM 백킹을 읽고 Win98 이 위 시험에 걸린다.  «둘 다 디코드» 를 표 순서로 고르면 카드가 영역을 다시 등록할 때마다
  주인이 바뀌므로 주 카드 우선.
- MMIO 영역 표 48 칸: 24 칸이면 두 카드에서 차서 주 Cirrus 의 BLT 원본 트랩이 등록 실패 → BLT 가 영영 BUSY.  표가 차면 한 번 크게 찍는다.
- 카드 1 은 레거시 페이지 (A0000-BFFFF) 의 EPT 사상·권한을 안 건드리고 늘 트랩 (vga_card_shim.h) — 그 페이지는 카드 0 몫.
- PCI ROM BAR·LFB BAR 는 «RAM 꼭대기 위» 면 사상한다 (SeaBIOS 창 E0000000+ 밖이어도 — Win98 은 단일 카드에서도 주 VGA ROM 을
  0x08000000 에서 읽는다).  S3 의 46E8·102 쓰기는 PCI04 b0 꺼짐에 막는다 (86Box 도 PCI I/O 꺼짐에 46E8 핸들러를 뗀다 — 보조
  Cirrus ROM POST 의 46E8 쓰기가 꺼진 Trio64 주 카드를 재웠었다).
- SeaBIOS: 주 VGA 를 고른 뒤 **나머지 VGA 클래스 장치의 I/O·메모리 디코드를 끈다** (`pciinit.c` `pci_disable_other_vga` —
  실 Award 와 같은 결과).  안 끄면 보조 카드가 디코드하는 채로 주 카드 POST 의 읽기가 AND 로 오염된다.

### 3.4 PCI · ROM
- 보조 카드는 주 카드 다음 PCI 슬롯 (0x0D).  옵션 ROM BAR (보조도 자기 VBIOS — 실 ROM · 오픈 VBIOS 둘 다 `video2_bios`).
- 주 VGA 만 POST: 실 Award = 첫 VGA 를 POST 하고 나머지는 끔 · 우리 SeaBIOS = `pci_disable_other_vga` (§3.3).

## 4. 호스트 쪽 모양

- **두 호스트 출력** (어플라이언스 듀얼 헤드): Monitor-2 의 host 선택으로 DRM 출력을 고른다 («나머지 모니터» 로
  Host Log 를 그리는 출력 하나가 게스트 모니터 2 로 넘어간다).  surface · 프레젠터 · 후처리 (stretch · CRT) 는 모니터마다.
- **호스트 출력이 하나뿐일 때** (또는 Monitor-2 에 출력을 안 줬을 때): **핫키로 전환** (사용자 11-20) — 한 화면에 게스트
  모니터 1 또는 2 하나를 꽉 채워 보이고 핫키로 바꾼다 (KVM 스위치 꼴).  화면 크기 · 후처리는 보이는 모니터의 Settings.
  분할 · PiP · «안 보임» 은 기각.
- dev-box (SDL): 둘째 창.
- Monitor-2 가 비어 있어도 (보조 카드가 신호를 안 낼 때) 게스트 동작은 같다 — 표시만 없음.

### 4.1 구현

- **카드 → 게스트 모니터** = `CARD_MON_IDX(cfg, card)` (setup_cfg.h) 한 곳: 주 카드 = `video_monitor` (Devices ▶ Display 의
  Monitor 줄), 보조 = 남은 모니터.  Video Card 2 의 Monitor 줄을 고르면 주 카드 쪽이 반대로 바뀐다
  (두 카드가 한 모니터에 꽂히는 일은 없다 — 사용자 11-21).  Manager 마법사는 기본 카드만 (보조는 머신의 Setup 에서).
- **보이는 카드** = `render/guest_view.c`.  presenter · compositor · prun shot 이 그 카드의 게시 프레임·렌더 펜스를 읽고,
  `SHOWN_MON` 은 보이는 카드의 모니터 설정 (늘이기·CRT·핫키·빠른 메뉴가 따라 바뀐다).  `SHOT_SRC=c1 prun shot` = 카드 1 프레임 · `SHOT_SRC=both` = 평소 샷 + `shot.ppm.c1`.
- **핫키** `switch_monitor` (Display 분류 · 기본 키 없음): 출력 하나일 때 보이는 카드를 바꾼다.
- **DRM 출력 둘**: `drm_spare.c` 가 Monitor-2 의 host 선택이 가리키는 출력을 Host Log 대신 카드 2 로 — CPU 최근접 축척
  (Monitor-2 의 늘이기·배율 상한), 덤 버퍼 하나 (페이지 플립 없음 → 찢김 가능 · AA·CRT 없음), 섀도 버퍼 드라이버는
  DirtyFB.  이때 핫키 전환은 꺼진다 (카드 1 게시 링의 소비자는 하나).  주 출력은 «보이는» 모니터가 아니라 카드 0 의 모니터 설정.
- **SDL**: 보조 카드가 있으면 둘째 창 (소프트웨어 렌더러 — 주 창 GL 과 안 섞임 · 호스트 모니터가 둘이면 다른 모니터 가운데).
  창을 닫거나 `DUAL_WINDOW=0` 이면 핫키 전환.  prun (dummy 드라이버) 은 창 없이 핫키 전환.
- 시험 축: `QEMU_GPU=virtio2` (run-disk-qemu — virtio-gpu 출력 2 · `-display dbus`; Virtual-2 는 SetUIInfo 로 켠다 ·
  screendump `device=osagpu head=1`) · 실험 ini 키 `monitor2_host`.  Xvfb 위 prun (`SDL_VIDEODRIVER=x11 DISPLAY=:77`).
- Guest Monitor-2 의 host 가 (auto) 거나 그 모니터가 여기 없으면 (2026-12-30 사용자) 주 출력이 안 쓰는 첫 연결 출력이 카드 2 (Host Displays 도움말 그대로).
  머신 기본값도 (auto) (2026-12-31 사용자 — 전엔 (none) 이라 보조 카드를 달아도 둘째 모니터에 로그만 나왔다).  예전에 저장된 `host = none` 은
  보조 카드가 없는 머신이면 읽을 때 (auto) 로 본다 (고른 것이 아니라 그때의 기본값) · 카드가 있으면 그대로.
- **Monitor-2 GPU postfx** (사용자 11-21): gl_postfx 가 헤드 둘 — 셰이더·VAO 공유, 헤드마다 소스 텍스처·정책·CRT
  계수.  `present_tick` 이 매 poke 에 `host_display_head2_tick` (presenting 가드 안 · 카드 0 의 «새 프레임» 게이트 밖).
  - SDL: 주 창이 GPU postfx 면 둘째 창도 같은 컨텍스트의 GL 창.
  - DRM: drm_spare 가 출력을 켜고 (모드셋 · CPU 그림) GPU 경로가 살면 present 스레드가 넘겨받는다 — 같은 EGL 컨텍스트의
    둘째 gbm 서피스에 그려 그 CRTC 로 페이지 플립 (이벤트는 user_data 0x2D2 로 구분).  넘길 때 drm_spare 가 마지막 CPU
    프레임을 끝냈다고 답할 때까지 기다린다 (카드 1 게시 링의 소비자는 늘 하나).
  - GPU 경로가 없는 기계 (CPU postfx) 에서는 CPU 최근접 축척만 — AA·CRT 없음 · 플립 없음.
  - 확인은 llvmpipe 뿐 (Xvfb + `POSTFX_GL=force` · qrun virtio2 + `POSTFX_GL=force`).

## 5. 스냅샷 · 검증

- 스냅샷: 카드 소스가 두 번 컴파일되므로 vga 모듈도 카드마다 하나 — 카드 1 = 모듈 `'VGA1'` (이름 `vga1`, 페이로드는 카드 0 과
  같은 꼴), 페이지 종류 `'VGR1'` (VRAM) · `'VGS1'` (ROM).  카드 1 은 레거시 창을 사상하지 않으므로 VHOL 없음.  옛 단일 카드
  파일엔 VGA1 이 없을 뿐이고 카드 0 의 이름·magic 은 그대로.
- 로드 끝에 스냅샷 코어가 `vbe_lfb_reeval` 에 이어 `c1_vbe_lfb_reeval` — 새 프로세스에선 바이오스가 꺼 둔 카드 1 의 BAR
  (Windows 가 준 0x09000000) 에 아무것도 사상돼 있지 않아서다 (빠뜨리면 로드 뒤 카드 1 쓰기가 사라진다).
  vga 로드 끝에 MMIO 디코드 캐시도 비운다.  자체 점검의 깜박임 카운터 마스크도 VGA1 에.
- HV 축: KVM 의 LFB 영역 슬롯은 카드마다 (`map_region` idx = 카드 · 슬롯 400-405 · vga_card_shim.h 가 `vm_map_region` 에 카드
  번호) — 하나면 두 카드의 LFB 가 서로 덮는다.  JIT 은 guest_himap 이 범위를 여럿 쥔다.
  HV_ONLY 의 Win98 은 Win98 VMM TLB 버그로 Explorer 가 안 뜬다 — HV 축 시험은 patcher9x 판.
- 검증 축: 86Box (`OSA_86BOX_GFXCARD` / `GFXCARD2` · AppImage) 와 같은 Win98 장면 — 보조 안내문 · 설정 탭의 모니터 1·2 ·
  확장 바탕 화면.  주의: 86Box 는 Video #2 를 주로 POST 하므로 같은 배치를 만들려면 오라클 쪽 카드 순서를 뒤집는다.
- 계보: 우리 Cirrus · ViRGE 는 86Box 포팅이 섞여 있다 — 86Box 일치는 연결 확인일 뿐, 실기 확인은 없음.

## 6. 미결

1. Win98 이 같은 칩 두 장을 받는지 (§1).
2. DRM 둘째 출력의 CPU 경로 (GPU postfx 없는 기계) 는 페이지 플립 · AA · CRT 없음.  GPU postfx 는 실 GPU 에서 아직 안 봤다.
