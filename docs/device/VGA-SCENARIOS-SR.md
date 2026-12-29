# Second Reality — 검증 시나리오 (소스에서 유도)

> `tools/tests/device/srfeat.c` 의 시나리오 정본이다 — 데모 소스
> (`docs/ref/secondreality-master/`, 파트별 ASM/C) 에서 각 파트가 카드에 거는 상태를
> 뽑았다.  트레이스(`traces/*.vgtr`)는 폴딩이 값과 스캔라인을 지워서 스플릿 스크린 같은
> 효과를 재생할 수 없으므로, 재현 절차는 소스에서 가져온다.  라스터 축 연결은
> `scen_catalog.h` 의 `CAT_RASTER`, 검증기 설계는 [DESIGN-VGA-VERIFIER.md](DESIGN-VGA-VERIFIER.md).

## 파트별 사용 기능 (텍스트 시그니처 스캔)

| 파트 | mode | 특징 |
|---|---|---|
| ALKU | 13h | start addr, **pel pan AR13**, 팔레트, SR02 |
| BEG | 0Dh | CRTC, 팔레트, SR02 |
| COMAN | 13h | CRTC, 팔레트, SR02 |
| CREDITS | 13h | **line compare CR18**, start addr, 팔레트 |
| DDSTARS | 13h | **GR08 bitmask**, 팔레트 |
| DOTS / GRID / HARD | 13h | 팔레트, 3DA |
| END / ENDPIC | 13h + 0Dh | CRTC, 팔레트, SR02 |
| ENDSCRL | — | CRTC, start addr, 팔레트 |
| **GLENZ** | 13h + **12h** + 0Dh | **Mode X(chain4 off)**, SR04 memmode, start addr, pel pan, 5-모드 테이블(아래) |
| **GRAB** | 13h | SR04 memmode, **line compare CR18**, start addr, **GR04 read map** |
| JPLOGO / PAM / PANIC / START / LENS | 13h | CRTC, start addr, 팔레트, SR02 |
| MAIN | 13h + 0Dh | SR04 memmode, start addr |
| **PLZPART**(플라즈마) | — | **line compare CR18 + CR07 bit4**, start addr, **pel pan**, SR02 |
| TECHNO | 13h + 0Dh | start addr, **pel pan** |
| TWIST | 13h + **12h** + 0Dh | CRTC, 팔레트, SR02 |
| **VISU** | 13h + 0Dh + **int10 AX=2Fh** | **Mode X**, **GR05 write mode**, start addr, pel pan, **ET4000 뱅킹** |

## 재현해야 할 구체 시퀀스

### 1. 스플릿 스크린 (PLZPART `set_plzstart`, 매 프레임)
```asm
mov dx,3d4h
mov al,18h / mov ah,start_lo / out dx,ax      ; line compare 하위 8비트
mov al,07h / ah = ((start_hi<<4) & 10h) | 0fh ; overflow: LC 8번째 비트
out dx,ax
```
CR07에 `or 0fh` 를 함께 굽는 것에 주의 — vertical total/display end/retrace
start/blank 의 bit8 을 전부 1로 만든다.  즉 **라인 컴페어만 바꾸는 게 아니라
overflow 레지스터 전체를 매 프레임 덮어쓴다**.  시나리오는 이 값을 그대로 써야
한다(정본과 우리 축이 달라지면 그게 버그).

### 2. Mode X 언체인 (GLENZ `tweak320x200`, VISU `tweak640x400` 공통 골격)
```asm
int 10h (AX=0013h)  또는  int 10h (AX=002Fh)   ; 후자는 ET4000 640x400x256
3C8/3C9 팔레트 768바이트 0으로 클리어
SR04: and ~08h (chain4 off), or 04h (odd/even off)
GR05: and ~10h (odd/even off)
GR06: and ~02h (chain off)
CR14: and ~40h (doubleword off)   CR17: byte mode
CR09: 더블 스캔 제어 (320x200 → 320x400 스캔 2회)
```

### 3. 5-모드 테이블 (GLENZ `VID.ASM`)
`320x200x256`, `320x350x256`(2엔트리), `320x240x256`, `tseng640x400x256`.
각 모드마다 init / page switch / clear / pset / line / hline 루틴이 따로 있다 —
**모드마다 그리기 경로가 다르다**는 뜻이라 시나리오도 모드별로 필요하다.

### 4. ★ET4000 의존 (VISU, GLENZ 고해상도 경로)
```asm
mov dx,3d4h / mov al,33h / out dx,ax   ; ET4000 확장 CRTC (start addr 상위)
mov dx,3cdh / out dx,al                ; ET4000 세그먼트 선택 (뱅킹)
```
포트 **0x3CD** 와 CRTC **0x33** 은 표준 VGA 도 Cirrus 도 아니다 — Tseng ET4000
전용이다.  우리 카드에서는 갈 곳이 없는 쓰기이므로 시나리오는 «미지원 확장 포트에
쓴 뒤에도 화면이 정상이어야 한다» 로 둔다 (srfeat S10).
