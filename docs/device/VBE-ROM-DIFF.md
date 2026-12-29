# VBE 정보 — 우리 SeaVGABIOS ↔ 실 카드 ROM

우리 VGA BIOS (`third_party/seabios/vgasrc/`) 가 VBE 호출에 무엇을 약속하는지, 그 기준이 무엇인지.
원칙: **세 기간 카드의 VBIOS 는 실 카드 ROM 을 따른다** (Cirrus GD5446 · S3 Trio64 86c764x1 · S3 ViRGE 86c375_1).

## VBE 판

- **세 기간 카드 = VBE 1.2 · LFB 광고 없음** (실 ROM 과 같다): 4F00 판 0x0102 · 4F01 ModeAttributes 비트 7 = 0 ·
  PhysBasePtr = 0.  DISPI 포트(0x1CE/0x1CF) 도 디코드하지 않는다.
- **4F02 비트 14 (LFB 요청)**: 세 카드 모두 모든 모드 번호에서 AX=014F 로 거절하고 현재 모드를 그대로 둔다 (세 실 ROM 과 같다).
- **VBE 3.0 + LFB 는 기본 카드만** (`video = std` — Bochs std-VGA 1234:1111 · DISPI · `.config-vga-bochs`).
  ini 에 `video` 가 없으면 이 카드다 (제품 기본값).  실 ROM 이 없어 대조 짝이 없다 — `vbeinfo-std.ini` 로 본다.

(카드가 선형 창을 하드웨어로 디코드하는 것은 별개다 — [DESIGN-VBE-LFB.md](DESIGN-VBE-LFB.md).)

## ROM 에 맞춘 필드

- NumberOfImagePages — 64 KB 올림 없음 · 한 장이면 0 · Trio64 평면 모드는 평면당 256 KB.
- 4F06 최대 줄 수 — 평면 모드는 메모리 ÷ 4.
- ModeAttributes 비트 5 (VGA 비호환) = 0.
- ModeAttributes 비트 2 (TTY) — Cirrus 4/8 bpp 는 너비 ≤ 1152 에서 1 · S3 는 평면 800x600 에서 1.
- Cirrus 15 bpp RsvdMaskSize/Position = 0/0 · DirectColorModeInfo = 0.
- S3 창 B 세그먼트 = 창 A 와 같은 세그먼트.
- **YCharSize (800x600 계열)** — S3 800x600 · 320x200 계열은 8 (모드 표, `tools/gen-s3-modes.py`).
- S3 텍스트 모드 0109/010A — 창 32 KB · 평면 4.

## 리프레시 (S3 Trio64 · §refresh, 2026-11-08)

- **선택 규칙은 ROM 과 같다**: 모드셋 때 CR41/CR52 에서 해상도별 3 비트 번호를 읽어 (640 = CR52[6:4] ·
  800 = CR52[7]+CR41[1:0] · 1024 = CR41[4:2] · 1280 = CR41[7:5]) 그 번호 이하의 가장 높은 타이밍을 고른다
  (86c764x1 c000:10c9).  변형 타이밍은 실 ROM 에서 번호별로 뜬 덤프 (`s3vdump` rset 패스) 에서 생성 —
  우리 VBIOS 와 실 ROM 의 rset 덤프 210 블록 (30 모드 × k 0-6) 이 타이밍 레지스터까지 같다.
  표는 CR41/CR52 를 쓰지 않는다 (입력이다 — Win3.1 드라이버의 `refresh=` 가 여기로 들어온다).
- **의도된 차이 하나**: 실 ROM 의 POST 는 CR41=CR52=0 을 쓴다 (c000:0e9d — 1024x768·1280x1024 가 87 Hz
  인터레이스).  우리 VBIOS 는 지우지 않고, 장치가 전원 투입 때 ini `monitor_refresh` (기본 60) 값을 넣어 둔다
  (vga_regs.c §refresh) — «리프레시 유틸리티를 돌려 둔 카드».  `monitor_refresh = bios` 면 ROM 과 같다.

## 알려진 남은 차이 (결정 안 함)

OemSoftwareRev · 모드 목록 (Cirrus ROM 만 007D 광고 — ROM 자신도 4F02 실패 · S3 02xx 확장 번호는 우리만) ·
Cirrus 0118 BytesPerScanLine (우리 0xC00 · ROM 0x1000 — 모드 표 CRTC 피치) · S3 텍스트 모드 NumberOfImagePages
(ROM 122/112, 규칙 미상) 과 4F06 (ROM 자신도 4F01 과 어긋난다) · 4F03 이 돌려주는 비트 15.

## 대조 도구

탐침 `tools/tests/device/vbeinfo.c` (게스트, 0xE9 로 덤프) + 비교기 `tools/vbeinfo-diff.py` (필드 단위).
축은 **같은 기계에서 VGA BIOS 만 바꾼다** — `experiments/ini/video/vbeinfo-<card>.ini` (우리) ·
`vbeinfo-<card>-real.ini` (`video_bios = real`).  하드웨어가 같으므로 모든 차이는 BIOS 의 약속 차이이고 실 ROM 이 기준이다.

```
tools/prun.sh once experiments/ini/video/vbeinfo-cirrus.ini 60       # → 로그 A
tools/prun.sh once experiments/ini/video/vbeinfo-cirrus-real.ini 60  # → 로그 B
tools/vbeinfo-diff.py A B --card=cirrus                              # trio64 · virge 도 같다
```

탐침이 뽑는 것: 4F00 512 B · 광고 모드 전부와 VESA 100h–11Bh 의 4F01 256 B · 광고 모드마다 4F02 뒤 4F03 · 4F06 · 4F05 ·
Cirrus GR0B/GR09.  비교기는 원래 다를 수밖에 없는 것을 세지 않는다: `[ptr]` ROM 주소 · `[ver]` ROM 판보다 새 판에서만 정의된 필드 ·
`[ours+]` ROM 은 실패로 답하고 우리는 답하는 호출.  축마다 자기 정합(WinGranularity ↔ 4F02 뒤 실제 뱅크 단위 ·
4F01 BytesPerScanLine ↔ 4F06)도 따로 본다.
