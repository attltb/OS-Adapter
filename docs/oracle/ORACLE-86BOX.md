# 86Box 오라클 (실기급 대조)

## 왜 필요한가

우리·QEMU·Bochs는 성능 위주 가상화 계열이라 Cirrus/레거시 그래픽 등에서 **같은 결함을 공유**할 수 있다
(dirty-page 방식, BitBlt 타이밍 등).  이들끼리 대조하면 "셋 다 같은 착각"을 못 걸러낸다.

**86Box(및 PCem)는 사이클 단위 하드웨어 에뮬**이라 실기에 가장 가깝다 → 실기 검증을 못 하는 상황에서
사실상의 오라클이다.  어떤 증상이 86Box에서도 나면 authentic(실기에서도 났을 것), 안 나면 우리(및
QEMU/Bochs) 공유 결함이고 86Box가 정답 레퍼런스다.  ★우리 구현이 86Box의 포팅이면 그 일치는 독립 증거가
아니다 — 계보가 다른 축을 하나 더 댄다.

## 두 실행 경로

1. **소스빌드 + `tools/86run.sh` 하니스 (★1급)** — `brun.sh`(Bochs)/`qrun.sh`/`prun.sh`(우리)의 4번째 미러.
   같은 `experiments/*.ini`를 읽어 게스트 디스크를 래핑하고 고정 장치 세트를 주입한다.  소스라 정답
   write 스트림/VRAM을 계측 캡처(`vramdump`)할 수 있고, 헤드리스 + 키 주입으로 스크립트 재현이 된다.
2. **AppImage GUI (관찰용 폴백)** — 블랙박스 육안 대조.  아래 「AppImage 경로」.

## 소스빌드 하니스 (`tools/86run.sh`)

### 빌드

```bash
# 의존(sudo apt): cmake ninja-build libpng-dev libfreetype-dev libsndfile1-dev libslirp-dev libopenal-dev libfluidsynth-dev
# ★소스는 우리 repo 에 tracked 다 (tools/86box/src).  clone 하지 마라.
cmake -S tools/86box/src -B tools/86box/build -G Ninja \
  -DQT=OFF -DDYNAREC=ON -DGDBSTUB=OFF -DFLUIDSYNTH=ON
ninja -C tools/86box/build
# 산출: tools/86box/build/src/86Box
```

- `QT=OFF` = SDL 프론트(창은 뜸).  `DYNAREC=ON` = 빠른 부팅.  `GDBSTUB=ON`이면 CPU가 시작 halt → gdb continue가
  필요하니 **OFF**.
- ★`FLUIDSYNTH=ON`이 없으면 MIDI 축이 **조용히 사라진다** — 86Box가 fluidsynth 장치를 못 만들고 `midi_device`를
  cfg에서 지운 뒤 종료 시 다시 쓴다.

#### 우리가 얹은 변경

`tools/86box/src`는 `tools/bochs/`와 같이 **우리 repo에 tracked**다.  provenance(upstream URL·base commit·우리
변경 목록)는 `tools/86box/UPSTREAM`.  변경 기록은 우리 커밋 히스토리다.  `tools/86box-patches/*.patch`는 벤더링
이전의 기록이다 — ★다시 적용하지 마라 (대부분 이미 들어 있다).

트리에 들어 있는 것:

| 변경 | 성격 |
|---|---|
| `unittester-image-origin` + `unittester-snapshot-clamp` | 유닛테스터 계측 수정 — 이미지 원점을 `svga_doblit`이 `monitor_t`에 게시한 실제 원점으로 (위/아래 테두리가 같다는 가정 제거).  계측기 수정이지 에뮬레이션 수정이 아니다 |
| `cirrus-8bpp-double-dotrate` | 86Box 자체 결함 수정 ([UPSTREAM-DEFECTS.md](UPSTREAM-DEFECTS.md) §1.1) |
| `§lowres-source-width` (`vid_cl54xx.c`) | 86Box 자체 결함 수정 — 8bpp lowres 폭 (UPSTREAM-DEFECTS.md §1.33) |
| `osa-video-oracle` | `svga_dump_vram` / `geomdump` / 모니터 콘솔 완화 |
| `osa-s3-geom-probe` · `osa-cirrus-blt-probe` · `osa-post-trace` | 환경변수 게이트 진단 프로브 (아래) |
| `osa_snap*` | SNP2 호환 스냅샷 (아래) |

★**`cirrus-hwcursor-vga4bpp-base`만 적용돼 있지 않다** (마커 `§hwc-base` 부재).  UPSTREAM-DEFECTS.md의 Cirrus
HW 커서 항목이 그 패치를 «제안 상태»로 둔다 — **오라클의 Cirrus HW 커서는 상류 결함이 살아 있는 상태**이니 그
카드의 커서를 대조할 때 알고 봐라.  넣으면 그 카드의 골든을 다시 떠야 한다.

`experiments/golden/vga/*.txt`(커밋된 골든)는 이 계측이 들어간 오라클의 답이고, 오라클 소스와 같은 커밋에 얼어 있다.

#### 진단 프로브 — `OSA_S3GEOM`

환경변수 게이트라 안 켜면 아무것도 찍지 않는다 (골든 무영향).  프레임만 봐서는 **주소가 틀린 것**과 **그 자리의
바이트가 틀린 것**이 똑같이 보이는데, 세 프로브가 가른다:
- `[S3GEOM]` (`s3_recalctimings` 꼬리) — 해석된 지오메트리 한 줄: rowoffset · vram_display_mask · split · lowres ·
  enhanced_8bpp · vtotal/vsyncstart/vblankstart · 관련 CRTC 원본값.
- `[MA0]` (`svga_poll`의 수직귀선 래치) — 그 프레임이 실제로 스캔을 시작하는 주소 (`hblank_sub` 더하고 `<<2` 한 뒤).
  CR0C/CR0D 쓰기는 recalctimings를 트리거하지 않으므로 위 줄로는 알 수 없다.  펠 패닝 일체(`ar13`/`scrollcache`/
  `half_pixel`/`x_add`/`left_overscan`)와 `cr0c`/`cr0d`/`cr08`도 찍는다.
  ★**이 줄이 안 찍히는 것 자체가 신호다** — 그 상태에서 프레임 시작 래치가 안 돌았고 오라클 화면은 얼어붙은
  이전 프레임이다.  `vs=`(수직귀선 START 래치 자유진행 카운터, 두 프로브 모두 찍음)가 안 늘면 그 상태의 crc는
  의미가 없다 (settle 검사는 얼어붙은 화면을 무조건 통과시킨다).
- `[FETCH]` (`svga_render_indexed_gfx`) — 각 표시행 첫 페치의 주소와 바이트.  우리 쪽 대응물은 `RENDDBG=1`의 `[RENDDBG]`.

케이스 하나만 수초에 돌리며 반복하는 도구: `tools/vga-case.sh`.

#### 진단 프로브 — `OSA_CLBLT`

```bash
OSA_CLBLT=1 tools/86run.sh --config <ini> --headless   # stderr → build/86session/<name>/86box.stdout
```

**Cirrus BitBLT의 명령과 소스 스트림**을 찍는다 (게이트 규약은 위와 같다):
- `[CLBLT] ARM / fed / rst` — `gd54xx_start_blit` 진입과 `gd54xx_reset_blit`.  blt 레지스터 파일 전체 + 걷는 상태
  (`cmo` = countminusone · `x`/`xx`/`y` · `dstb`/`srcb`).  `ARM` = count 0xffffffff, `fed` = 스트림 청크마다의 재진입.
- `[CLBLT] reg %02x <- %02x` — MMIO 레지스터 창에 들어온 드라이버 프로토콜 원본.
- `[CLBLT] src ap=%d val=%02x cnt=%d adj=%d` — CPU 급전 소스 바이트 하나.  `ap` = 어느 BitBLT 어퍼처로 들어왔는가,
  `adj` = 그때의 바이트 레인 치환(`gd54xx_mem_sys_pos_adj`).
- `[CLBLT] srcvia <경로> gpa=%08x ap=%d` — 그 바이트가 어느 핸들러로 왔는지 (`linear` / `legacy` / `mmiowin` /
  `ap2win`).  주소는 `& 0x003fffff` 뒤라 어퍼처 내 오프셋이다.

★도착지를 모르겠으면 양축에 **같은 계측**을 심어라 — 가설보다 정보 수집이 빠르다.

### 템플릿과 ini 번역

**`tools/86box/template-vm/`** = known-good VM 템플릿(cfg + 초기화된 nvr/CMOS).  최소 cfg를 처음부터 만들면 86Box가
machine-init에서 행하므로 86run은 이 템플릿을 복사한 뒤 ini 유래 값을 patch한다.  **고정된 것은 섀시**: machine
`p65up5_cpknd`(i440FX/PIIX3) + Cirrus 계열 SVGA + SB16 계열이라는 뼈대이고, 그 안의 개별 장치는 ini가 정한다.

- ★**ini 키가 있는 것은 템플릿이 답하지 않는다.** 장치 슬롯(`video` · `addon3d` · `sound1`–`4` · `midi_out` · `nic1` — 86run 은 `config.py devices` 의 채운 표를 번역) · `overscan` ·
  CD/FDD 슬롯 · `priority` · `ram_mb` · `cpu_model` · `serial_enabled` · `parallel_enabled`는 86run이 ini에서 읽어
  cfg로 번역하고, 키가 없으면 **우리 제품 기본값**(`src/config/setup_cfg.c::setup_cfg_set_defaults`)으로 떨어진다.
  템플릿이 ini 키를 대신 답하면 «ini는 같은데 두 축이 다른 하드웨어를 돈다» 가 된다.
- **우리 표준에 맞춰 끄는 것**: SB16의 MPU-401 0x330 (`base401 = 0`, `OSA_86BOX_MPU401=1`로 복원).
- `OSA_86BOX_PORTS=1` = ini와 무관하게 COM/LPT 강제 on.
- 번역 불가: `soundN_adlib = off`(86Box `sb16` 카드가 0x388을 스스로 답해 AdLib만 뗄 수 없다 — 86run이 경고) · 독립 `adlib` 카드(오라클엔 안 붙인다 — 경고) ·
  `pcspk_enabled`(86Box 스피커는 머신 부속, 양측 기본 on).
- **PCI 슬롯 번호는 맞춰져 있다**: 양축 SVGA `0:09.0` · NIC `0:0A.0`, 배선표 원장 = `src/guest/pci/board_slots.inc`
  ([../platform/DESIGN-86BOX-SNAPSHOT.md](../platform/DESIGN-86BOX-SNAPSHOT.md) §D7b).
- 남는 비대칭: **우리에게만 있는 PCI 함수** `0:01.3` PIIX4 ACPI (p65up5는 PIIX3라 PM 함수가 없다) · **디스크 용량
  끝 패딩** (86Box는 C·H·S 곱으로만 크기를 잡아 86run이 C: 이미지를 실린더 단위로 0을 채워 늘린다 — 우리는 이미지 크기 그대로).

### 실행

```bash
make new-86box CONFIG=experiments/foo.ini                # 인터랙티브 GUI
tools/86run.sh --config experiments/foo.ini --headless   # 헤드리스 (관리형 Xvfb + 모니터/입력)
```

- 헤드리스는 우리가 핀한 디스플레이(`:N`)의 관리형 Xvfb 위에 뜬다 (`xvfb-run -a` 아님 — 디스플레이를 소유해야 입력
  주입 타겟이 되고 `stop`이 Xvfb까지 reap).  `SDL_VIDEODRIVER=dummy`는 렌더러 init을 막아 못 쓴다.
- `install`(빈 C: — `[disk.c] size_mb` + `blank_style`) 시나리오: 86run이 우리 쪽과 **같은** 빈 디스크
  (`tools/make-guest-image.sh` · `build/86box-blank-<size>[-<style>].img`)를 만들어 붙인다.  ★**KEEP 계약**은 `make new`와 같다 — 기본은 열 때 지우고, `KEEP=1`이면 그대로 쓴다.  86Box엔
  재부팅을 넘는 우리 스냅샷 없이 설치가 여러 번 재부팅하므로, 설치 워크플로는 첫 실행 뒤 매 실행을 `KEEP=1`로 띄운다.
- 부팅 순서는 ini의 `priority`를 따른다 (CMOS `0x3C` 하위 니블: `0xE0` → CDROM,C,A / `0x00` → A,C / 그 외 → C,A).

### I/O 트레이스로 «실 BIOS가 무엇을 만지는가» 뽑기

같은 게스트를 86Box에서 돌리며 **모든 in/out을 CS:PC와 함께** 찍으면 «무슨 장치를 무슨 순서로 건드리는가» 가
나온다.  `ENABLE_IO_LOG`를 켠 **별도 빌드**를 쓴다 (오라클 본 바이너리는 느려지면 안 된다):

```bash
make 86box-iolog          # tools/86box/build-iolog — 옵션은 오라클 빌드와 맞춰야 configure 가 통과한다
OSA_86BOX_BIN=$PWD/tools/86box/build-iolog/src/86Box tools/86run.sh --config <ini> --headless
# 로그 = build/86session/<name>/86box.stdout
```

정본 cmake 줄 (Makefile `86box-iolog`와 같다):

```bash
cd tools/86box && cmake -S src -B build-iolog -G Ninja -DQT=OFF -DGDBSTUB=OFF -DRTMIDI=OFF -DMUNT=OFF \
    -DFLUIDSYNTH=OFF -DDISCORD=OFF -DVNC=OFF -DDEV_BRANCH=OFF -DDYNAREC=ON \
    -DCMAKE_C_FLAGS=-DENABLE_IO_LOG=1 -DCMAKE_CXX_FLAGS=-DENABLE_IO_LOG=1
```

형식:
```
[F000:0000E634] (0, 1, 0003) outb(0080, C1)          ← 포트 0x80 = POST 코드
[F000:0000F654] (0, 4, 0001) outl(0CF8, 80000060)    ← PCI CONFIG_ADDRESS
[2000:0000F504] (0, 0, 0000) outb(00E1, BD)          ← (0,0,0000) = 아무 장치도 안 잡음
```
- 대괄호 = CS:PC, 괄호 셋째 필드 = 그 포트를 잡은 핸들러 수.  **0이면 86Box에서도 무주공산**이라 «우리가 구현 안 한
  장치» 와 구별된다.
- 30초 POST만 해도 ~100 MB가 나온다.  필요한 구간만 잘라 쓴다.
- 우리 쪽 대응 계측: `log pci`(형식을 위에 맞춰 뒀다) · `log dma`(포트 0x80).  `tools/io-axis-diff.py`가 두 로그를 대조한다.

### 반대 방향 — 실 BIOS를 **우리 장치 위에** 얹기

같은 ROM을 우리 하이퍼바이저에서 돌리면 두 축이 같은 ROM을 실행하므로 I/O 스트림 diff의 갈림 지점이 곧 우리 장치의
결함이다 (SeaBIOS는 fw_cfg로 장치 정보를 받아 우리 오류를 상당 부분 덮지만, 당대 실 BIOS는 포트를 직접 프로브한다).

```bash
BIOS_ROM=tools/86box/roms/machines/p65up5/NDKN0218.AWD \
  tools/prun.sh once <system_bios = real 인 ini> 150 DBG_CLASSES=IO
```

- `BIOS_ROM=`은 **빌드 스위치**다 (Makefile).  128 KB ROM을 256 KB 상반부에 0xFF로 패딩해 리셋 벡터가 이미지 오프셋
  0x3FFF0에 오게 한다.
- ★`CMOS_BOOT=virgin`을 붙이지 마라 — 처녀 NVRAM이면 그 ROM은 «CMOS checksum error / Press F1» 에서 서고(정상
  동작), 오라클은 template nvr로 지나가므로 두 축이 다른 국면을 잰다.  `resources/nvram/`의 시드가 그걸 맞춘다.
- ★그 ini에 `system_bios = real`이 **있어야** 한다 — 빠뜨리면 장치가 제품 기계로 서서 00:01.3 유무·BMIBA·DRB·CMOS
  시드가 통째로 갈린다.  `video_bios = real`로 VBIOS까지 맞춘다.
- `DBG_CLASSES=IO` — POST 구간은 디버그 콘솔이 못 닿으므로 환경변수로 로그 클래스를 켠다.
- 진행 판정은 **포트 0x80 POST 코드**로: `grep -oE "outb\(80, [0-9a-f]+\)" <log> | uniq`.
- ★«멈췄다» 로 단정하기 전에 창을 늘려라 — 실 BIOS의 장치 부재 타임아웃은 수십 초 단위다.

### 모니터 (PnP EDID) — 기본은 우리 내장 모니터 (2026-11-08)

ini 에 `monitor_edid` 가 없으면 86run 이 **우리 앱의 내장 모니터 EDID** (`src/guest/vga/ddc_builtin.inc` → `tools/osa-edid.c` →
`build/osa-monitor.edid`) 를 86Box 에 넘긴다 — 두 축이 같은 PnP 모니터를 보여 준다.  86Box 기본 («86Box Monitor», EDID 1.4)
은 `OSA_86BOX_MONITOR=86box`.  ini 의 `monitor_edid` + `meta_seed` 는 전처럼 양축에 같은 파일을 씌운다.

### 헤드리스 세션 제어

```bash
tools/86run.sh shot [out.png]  --name foo   # 모니터 screenshot
tools/86run.sh vramdump <file> --name foo   # primary SVGA VRAM 전체 raw 덤프
tools/86run.sh geomdump        --name foo
tools/86run.sh key <keysym...> --name foo   # xdotool 키 주입 (체인지 `alt+space`, 시퀀스는 별개 토큰 `w i n Return`)
tools/86run.sh stop            --name foo   # 86Box + Xvfb 클린 종료
```

`key`는 세션의 핀 디스플레이에서 86Box 창에 X 포커스를 준 뒤 XTEST로 쏜다 (SDL은 합성 XSendEvent를 무시).
마우스는 모니터 `mmove` (헤드리스에선 `mouse_capture = 1`을 먼저 세운다 — 설계 §D12), `OSA86_MOUSELOG=1`이면 게스트가
받는 3바이트를 찍는다.

### 스냅샷 (osa_snap) — 우리 SNP2 컨테이너

**upstream 86Box엔 세이브스테이트가 없다.** 우리 트리의 86Box는 **우리 스냅샷 v2 컨테이너(`SNP2`)를 그대로** 쓴다
(512 B 헤더 / 1024 B hw_state / TLV 디바이스 스트림 / 페이지 RLE).  그래서 `tools/snap_inspect.py`가 두 축의
스냅샷을 똑같이 읽는다.  설계·규약 = [../platform/DESIGN-86BOX-SNAPSHOT.md](../platform/DESIGN-86BOX-SNAPSHOT.md).

**창에서 손으로** — 86Box 창에 포커스를 두고 **오른쪽 Ctrl**을 누른 채:

| 키 | 동작 |
|---|---|
| `RCtrl` + `S` | 현재 슬롯에 저장 |
| `RCtrl` + `L` | 현재 슬롯에서 로드 (빈 슬롯이면 거부) |
| `RCtrl` + `K` | 왕복 자기검사 (save→load→save 바이트 비교) |
| `RCtrl` + `0`..`9` | 슬롯 선택 (기본 0) |

(`Ctrl+Alt+…`는 호스트 창 관리자/VT 전환이 먼저 먹는다.)  결과는 창 제목과 stdout `[osa_snap]` 줄에.  슬롯 파일 =
`<vmpath>/snapshots/SNAP<N>.BIN` (세션마다 따로).

**스크립트에서:**
```bash
tools/86run.sh snapsave <file> --name foo   # 큐에 걸림 — 완료는 파일 크기 안정으로 확인
tools/86run.sh snapload <file> --name foo
tools/86run.sh snapcheck [dir]  --name foo  # 왕복 게이트, 결과는 [osa_snap] 줄
tools/86run.sh snapreplay ...               # 재생 게이트
OSA_SNAP_LOAD=<file> tools/86run.sh …       # 부팅 자동 로드 (우리 SNAPINIT.BIN 대칭)
```

- ★저장/로드는 요청 시점이 아니라 `pc_run()` 세이프포인트에서 일어난다 — 명령이 돌아온 것은 «큐에 넣었다» 다.
- **ini의 `initial_state`가 이 축에서도 시작점이다** — 86run이 읽어 `OSA_SNAP_LOAD`로 넘긴다.  경로는 ini 파일
  디렉터리 기준 상대, 없는 파일은 fatal.  `OSA_86BOX_COLD=1` = 무시하고 콜드 부팅 (독립 축).
- ★로드마다 축을 고지한다 — 우리가 쓴 파일을 여기서 재개하면 **이식(graft)** 이지 오라클의 독립 증언이 아니다
  (설계 §D5).
- 부팅 자동 로드는 **두 번째 세이프포인트부터** (설계 §D8, `OSA_SNAP_LOAD_AT=<n>`).

### 86Box가 만든 디스크만 가져오기 — `import-86box-disk.sh`

질문이 «머신의 상태» 가 아니라 «디스크» 일 때.  섹터만 넘어오므로 **graft가 아니다** — 우리 축에서 콜드 부팅한다.

```bash
tools/import-86box-disk.sh --session N --from <base.ini> --name foo   # 또는 --disk IMG
tools/prun.sh start experiments/foo.ini
```

쓰임 = **«설치가 잘못됐나, 실행이 잘못됐나」를 가른다.** 오라클에 설치시키고(재부팅마다 `KEEP=1`) 그 결과를 우리가
부팅한다: 여기서 정상이면 설치 경로가, 여기서도 깨지면 실행 경로가 용의자다.  게스트가 보는 MBR이 원본과 바이트
동일함을 생성 시 확인하고, 아니면 거절한다.

### 86Box 스냅샷에서 재현 환경 뽑기 — `make-repro-86box.sh`

`tools/make-repro.sh`의 거울 — 86Box가 저장한 스냅샷에서 우리 앱이 출발할 자산을 만든다.

```bash
tools/86run.sh --config <base.ini> --headless --name N     # 오라클에서 A·B 단계를 몬다
tools/86run.sh snapsave "$PWD/build/foo.bin" --name N
tools/make-repro-86box.sh --snap build/foo.bin --from <base.ini> --name foo
tools/prun.sh start experiments/foo.ini                    # 우리 앱이 그 지점에서 재개
```

- **쓰임 = 변인 통제** (설계 §D9): 「A를 한 다음 B 앱의 C 기능을 쓰면 깨진다」 류에서 A·B를 오라클이 밟는다.  대가는
  D5 (graft) — 생성된 ini 헤더가 그 말을 달고 나온다.
- 동작: ① `backend_id == 4` 확인 ② `guest_ram_mb`를 base ini와 대조 (교차축에서도 살아 있는 하드 게이트) ③ 86Box가
  쓰던 디스크의 C: 구간을 C: 마스터로 되감는다 (`experiments/masters/repro/<이름>.img` · 디스크가 C: 보다 작으면 거절).  게스트가
  읽기만 했다면 `--no-disk`.
- ⚠**디스크는 수명이 짧다** — 86run은 매 start마다 마스터에서 그 디스크를 다시 만든다.  snapsave 직후에 뽑아라.

### 스냅샷 없이 창 드래그를 결정적으로 재현

86Box PS/2 마우스는 상대델타만 받고 Win3.1 포인터 가속이 걸려 마우스로 타이틀바에 정확히 올리기가 비결정적이다.
창 이동 손상은 *창 이동 연산*(드라이버의 screen-to-screen blit)의 속성이라 **키보드 창 이동도 같은 경로를 탄다**:

```bash
tools/86run.sh key w i n Return --name o1                 # Windows 실행
tools/86run.sh vramdump pre.bin --name o1
tools/86run.sh key alt+minus m --name o1                  # 활성 창 시스템메뉴 → Move (top-level 은 alt+space)
tools/86run.sh key Down Down Down Down Right Right Return --name o1
tools/86run.sh vramdump post.bin --name o1                # pre/post diff = 86Box 의 올바른 write 풋프린트
```

## 구성 (`tools/86box/`)

```
tools/86box/src/             # 86Box 소스 — 우리 repo 에 tracked.  provenance = tools/86box/UPSTREAM
tools/86box/build/src/86Box  # 빌드 산출
tools/86box/build-iolog/     # ENABLE_IO_LOG 빌드 (make 86box-iolog)
tools/86box/template-vm/     # known-good VM 템플릿 (cfg + nvr)
tools/86box/roms/            # 86box/roms 클론 — 머신 BIOS + 카드 VGABIOS (git 밖)
tools/86box/86Box.AppImage   # GUI 폴백 (git 밖)
```

- **ROM은 절대 우리 git에 커밋하지 않는다** (OEM BIOS 저작권).
- 재취득:
  ```bash
  git clone --depth 1 https://github.com/86box/roms.git tools/86box/roms
  curl -sL -o tools/86box/86Box.AppImage \
    https://github.com/86Box/86Box/releases/download/v6.0/86Box-Linux-x86_64-b9001.AppImage
  chmod +x tools/86box/86Box.AppImage
  ```

## 게스트 디스크 만들기

우리 게스트 C:는 이미지 파일 통째다 (MBR부터 시작하는 평평한 디스크 —
[../platform/DESIGN-GUEST-DISK.md](../platform/DESIGN-GUEST-DISK.md)).  86Box에 그대로 붙이고 실린더 단위로 0만 채운다
(86run이 자동으로 한다):

```bash
tools/build-86box-disk.sh <C: 이미지> [out.img]   # → build/86box-<이름>.img  +  C/H/S 출력
```

- 바이트를 **그대로 복사**한다 — 게스트가 쓴 MBR·부트코드까지 하나의 원장 (설계 §D9).
- 지오메트리는 첫 파티션 BPB에서 읽은 값(보통 16H/63S, 포맷된 파티션이 없으면 63/16) — 안 맞으면 DOS의 CHS 계산이 깨진다.

## AppImage 경로 (관찰용 폴백)

소스빌드 하니스는 설정을 `template-vm/`에 담아 자동 주입한다.  AppImage로 손으로 맞출 때는 template-vm과 같게:
machine `p65up5_cpknd`(i440FX/PIIX3) · Pentium Pro 계열 CPU · Cirrus GD5446 PCI 4 MB · `build/86box-*.img`를 IDE로
(위 C/H/S) · roms 디렉터리 = `tools/86box/roms`.  (`--appimage-extract-and-run` = FUSE 없을 때.)

## 판정

- **86Box에서도 재현** → 실기급에서도 나는 것 = authentic 드라이버/하드웨어 동작.
- **86Box에서 안 남** → 우리·QEMU·Bochs 공유 에뮬 결함.  86Box의 해당 동작이 정답 레퍼런스.
- 한 번의 관찰로 단정하지 않는다.  flaky한 조작은 여러 번, 같은 조작으로.
- 86Box 자신의 결함은 [UPSTREAM-DEFECTS.md](UPSTREAM-DEFECTS.md)에 원장으로 남긴다.
