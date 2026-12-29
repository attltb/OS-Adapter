# Experiment INI — 실험 하나 = 파일 하나

실험 설정 ini (`experiments/**/*.ini`) 의 형식 (스키마 v3 · 2026-12-29).  읽는 것 = `tools/config.py` (+ `ini_v3.py`), 머신 폴더를
만드는 것 = `tools/make-machine-dir.sh`.  틀린 ini 가 듣는 말은 `tools/ini-v3-selftest.py` 가 본다.

## 원칙

1. **ini 는 게스트 PC 를 묘사한다.**  호스트는 그것이 시험 대상일 때만 적는다.
2. **자산은 이름으로 부른다.**  원본 폴더가 정본이고, 구운 디스크 이미지는 실행기가 필요할 때 만드는 산물이다.
3. **ini 를 푸는 코드는 하나다.**  실행기는 다 풀린 결과를 자기 꼴로 옮길 뿐, 경로를 스스로 짜 맞추지 않는다.
4. **없으면 그 축만 «없음» 이다.**  무엇이 없고 어떻게 구하는지 말하고, 나머지는 돈다.
5. **축마다 다른 점은 적고 보여 준다.**  조용히 다른 기계를 재지 않는다.

## 파일 꼴

```ini
[experiment]
schema      = v3
name        = full
description = Win98 SE · Trio64 · 설치 끝난 상태
picker      = w98media media        ; 실행 중 Picker 에서 고를 수 있는 자산 (선택)

[disk.c]                            ; 게스트 하드 디스크 이미지
image = experiments/masters/installed/WIN98-trio64-full.osad

[machine]                           ; 게스트 PC — 키 이름은 제품 SETUP.INI · BOOT.INI 그대로
ram_mb           = 128
priority         = 0xE0, 0x80
video            = s3_trio64
addon3d          = voodoo2
primary_master   = hdd c            ; <종류> <내용> — [disk.c]
primary_slave    = hdd doskit:      ; 자산 통째 (구운 디스크)
secondary_master = cd  w98media:/kor/ko_win98_se_oem.iso
secondary_slave  = hdd winkit:
floppy_a         = 3.5_hd           ; 빈 드라이브
floppy_b         = 5.25
```

### 슬롯 값 = 종류 + 내용

| 슬롯 | 종류 |
|---|---|
| `primary_master` · `primary_slave` · `secondary_master` · `secondary_slave` · `virtio_blk1`–`4` · `virtio_scsi1`–`4` | `hdd` · `cd` · `dvd` · `writer` (뒤의 셋 = CD 드라이브의 종류) |
| `floppy_a` · `floppy_b` | `5.25` · `3.5_hd` · `3.5_ed` (Setup 화면의 표기와 같다) |
| `usb_port1`–`8` | `storage` 등 |

줄이 없으면 그 슬롯이 없다.  종류 뒤가 내용이다:

| 내용 | 뜻 |
|---|---|
| 없음 | 빈 드라이브 |
| `c` | 이 ini 의 `[disk.c]` |
| `doskit:` | 자산을 구운 디스크 통째 (`kind = guest` 만) |
| `media:/a/b.cue` | 자산 안의 파일 하나 |
| `meta:/BOOT.IMG` | 머신 폴더 안의 파일 (`meta_seed` 로 심는다) |
| `host:<이름>` | `[host.<버스>.<이름>]` 의 디스크 통째 (패스스루) |

자산 이름은 늘 `:` 로 끝나므로 `[disk.*]` 이름과 헷갈리지 않는다.

### `[disk.<이름>]`

- `image` = 저장소 기준 경로 또는 자산 참조 (`media:/x.img`), 또는 빈 디스크 `size_mb` (+ `blank_style`).
- 저장된 상태를 가진 자산 디스크 = `[disk.winkit]` 에 `image = winkit:` + `state = <.osad>`, 슬롯은 `hdd winkit`
  (`promote-master.sh` · `make-repro.sh` 가 이렇게 쓴다).
- 어느 슬롯에도 없는 `[disk.*]` 는 거절한다.

### 적지 않는 것

- 우리 부트 디스크 — 실행기의 일이다.
- `smp = 1` · `cpu = host` · `timeout = 0` — 기본값이다.  다르면 적는다.
- 호스트 메모리 · 코어 — 어플라이언스 실행기가 정한다: 코어 4 · 메모리는 게스트 128 MB 까지 512, 512 까지 1024, 그 위는 2048.
- `[experiment] rtc_seed = 2026-05-20T00:00:00` 은 시간에 매인 시험만 (CMOS 의 첫 시각).

## `[machine]` 의 키

| 그룹 | 키 (정본 = `config.py` `_V2_*_KEYS`) | 흐르는 곳 |
|---|---|---|
| **SETUP** | `ram_mb` `machine` `system_bios` `cpu_model` `cpu_mhz` `serial_enabled` `parallel_enabled` `mouse_rate` `pcspk_enabled` `pcspk_backend` `overscan` `monitor_edid` `monitor_refresh` `usb_auto_mount` `usb_auto_floppy` `usb_auto_cd` `dbgport_e9_enabled` `dbgport_402_enabled` `debug_output` `unittester` `post_dwell_sec` | 머신 폴더 `/SETUP.INI` (`src/config/setup_cfg.c`) |
| **장치 슬롯** | `video` `addon3d` `sound1`–`sound4` `midi_out` `nic1` `com1` `com2` `lpt1` = 장치 이름 · `<슬롯>_<옵션>` (예: `sound1_irq`, `video_bios`) — 정본 = `tools/devspec.py` (아래 §장치 슬롯) | 머신 폴더 `/SETUP.INI` `[devices]` (`src/config/devcfg.c`) |
| **BOOT** | `priority` `timeout` | 머신 폴더 `/BOOT.INI` |
| **COMPILE** | `smp` `cpu` | 머신 폴더를 거치지 않고 빌드의 `generated_config.h` |
| **BUILD** | `initial_state` `meta_seed` | 이미지 빌드 때 머신 폴더로 |
| **ORACLE** | `nic_net` | 우리 제품 설정엔 안 간다 — 오라클 런처가 `config.py get` 으로 직접 읽는다 |
| **드라이브 슬롯** | 위 §슬롯 값 | 머신 폴더 `/TOPOLOGY.INI` |

`machine` 과 `system_bios` 는 같은 사실의 새/옛 철자라 함께 쓰면 거절된다 (`system_bios = real` == `machine = p65up5`).

### 장치 슬롯 (2026-11-16 — [../host/DESIGN-SETUP-LAYOUT.md](../host/DESIGN-SETUP-LAYOUT.md) §2)

머신이 슬롯을 선언하고(`tools/devspec.py` `MACHINES`), 슬롯 키의 값은 장치 이름, 그 장치의 옵션은 `<슬롯>_<옵션>` 이다.
어떤 옵션이 있는지는 **그 슬롯에 꽂힌 장치**가 정한다.  이름은 86Box 를 따른다 (장치 = 86Box 내부 이름, 옵션 = `device_config_t` 이름).
키가 없으면 그 슬롯의 기본 장치 · 옵션 기본값 (`config.py devices <ini>` 가 채운 모양을 보여 준다).

슬롯·장치·옵션 목록은 `tools/devspec.py` 가 정본이다 (머신 클래스마다 다르다).

SB 계열 + `adlib` 은 한 머신에 하나, GUS 계열도 하나 (지금 실행 코드의 한도 — `group`).  옛 평평한 키
(`video_card` · `sb_*` 등) 는 거절되고 `tools/migrate-device-keys.py` 로 옮긴다.

### SETUP 노출 범위

SETUP.INI 키 중 **게스트 동작이나 축 대조 결과에 영향을 주는 것만** ini 로 노출한다.  호스트 측 취향 키
(`show_fake_cert_mark` · `stretch_mode`/`scale_cap`/`aa_enabled` · `crt_*`/`pause_dim` · `sysconfig` · `hotkeys[]`)는
팩토리 디폴트로 둔다 — 게스트 영향 0.  CMOS 는 직접 노출하지 않는다: fdd 타입은 `floppy_a/b` form-factor 가 CMOS 10h
니블로 흐르고, RTC 초기 시점은 `[experiment] rtc_seed` 가 맡는다.

`serial_enabled` / `parallel_enabled` 는 **섀시**를 정하는 키다 (연결 장치가 아니다 — 빈 포트도 게스트엔 검출된다).
[../device/DESIGN-SERIAL-LPT.md](../device/DESIGN-SERIAL-LPT.md) §4.1.

### BUILD 키

| 키 | 의미 |
|---|---|
| `initial_state` | 스냅샷 파일 경로 (ini 디렉터리 기준 상대).  `make-machine-dir.sh` 가 머신 폴더의 `SNAPSHOT/SNAPINIT.BIN` 으로 놓고, 부팅 때 hibernate 슬롯 다음·slot 0 보다 먼저 로드한다.  **하드 reject 게이트는 게스트 가상 HW 구성뿐** (`guest_ram_mb` / `vga_vram_mb` / `pci_inventory_hash` / `disk_topology_hash`).  ★reject 는 **fatal** (`exit 1`) — 이 키를 쓴 ini 는 «여기서 시작한다» 를 선언했으므로 콜드 부팅으로 이어지면 실험이 다른 순간을 답한다.  build_hash 불일치는 경고만 (장치 페이로드는 논리 상태만 담으므로 재빌드 뒤에도 로드된다).  86Box 축도 같은 키를 시작점으로 쓴다 (ORACLE-86BOX.md) |
| `meta_seed` | 공백 구분 프로젝트 루트 상대 경로들.  각각 머신 폴더 `/<대문자 BASENAME>` 으로 복사된다 — 슬롯의 `meta:/<NAME>` 이 이것을 가리킨다 |

스냅샷 시작점 만들기: 실행 중 콘솔 `snap` 또는 `tools/make-repro.sh` (오라클 축은 `tools/make-repro-86box.sh`).

## 호스트 장면 — `[host]`

호스트 배선 자체가 시험 대상일 때만 쓴다: USB 자동 마운트, 여러 파일 시스템의 볼륨 열기, 패스스루.

```ini
[host.usb.installer]                ; 호스트의 USB 에 이 디스크가 꽂혀 있다
image = freedos:/FD14LGCY.iso

[host.sata.ntfs]
image = ntfstest:                   ; 자산을 구운 디스크
```

- `[host]` 에는 `ram_mb` · `smp` 만 적을 수 있다 (어플라이언스 전용 · 이것만 있으면 장면이 아니다).
- `[host.<버스>.<이름>]` 의 디스크는 게스트 슬롯에 저절로 안 묶인다.  호스트에서 보이는 것까지가 ini 의 말이고, 나머지는 우리
  앱의 동작 (= 시험 대상) 이다.  통째 패스스루는 슬롯에 `hdd host:installer` 로 적는다.
- **게스트 관점만 아는 실행기 (86Box · QEMU · Bochs · DOSBox) 와 박스 러너는 `[host.*]` 가 있는 ini 를 거절한다** — 번역해서
  비슷하게 돌리지 않는다.

## 자동 마운트 — 호스트 디스크가 빈 슬롯에 들어가는 규칙

`[host.*]` 의 디스크가 우리 앱에서 게스트의 어느 슬롯에 들어가나 (`src/guest/disk/disk.c`).  대조 축은 `[host.*]` 가 있는 ini 를 거절하므로
이 정책은 우리 앱에만 있다.

**모델:** 호스트 디스크는 장치가 아니라 **게스트 슬롯에 삽입될 미디어**다.  슬롯은 인스턴스의 토폴로지 키로 존재한다.

1. **명시 binding 우선** — 어느 슬롯이 `host:<이름>` 으로 가리키면 그 슬롯.
2. **Content-type probe** — 첫 바이트들로 매체 종류 판정:
   - 오프셋 32769 에 `"CD001"` → ISO 9660 = **CD**
   - 오프셋 0..511 가 FAT BPB (`EB xx 90` 또는 `E9 xx xx` + `55 AA`) + 파일 크기가 표준 floppy 크기 (360K/720K/1.2M/
     1.44M/2.88M) → **floppy**
   - 그 외 → **HDD**
3. **CD/FDD 만 auto-mount 후보:**
   - CD: `usb_auto_mount` AND `usb_auto_cd` 면 `primary_slave → secondary_master → secondary_slave` 순서로 값 = `cd` 이면서
     비어 있는 첫 슬롯.
   - floppy: `usb_auto_mount` AND `usb_auto_floppy` 면 `floppy_a → floppy_b` 순서로 비어 있는 첫 슬롯.
   - HDD: auto-mount 대상 아님 (`host:<이름>` 으로만).  Setup UI 가 후보로 노출한다.  서브 토글이 꺼진 CD/floppy 콘텐츠는
     HDD 로 떨어진다.
4. 매칭 실패 = 게스트가 못 본다.  정상적으로 일어날 수 있다 (CD 슬롯이 다 찬 상태 등).

## `[install]` — 이 ini 가 도는 설치 폴더 (2026-11-18)

하니스는 ini 하나를 «설치 폴더 하나» 로 띄운다 ([../platform/DESIGN-INSTALL-LAYOUT.md](../platform/DESIGN-INSTALL-LAYOUT.md)).
기본은 이 ini 의 머신 하나가 들어가고 그 머신이 부팅한다.  `[install]` 이 그 모양을 바꾼다:

```ini
[install]
boot     = manager    ; machine (기본) | manager — 뜨는 것이 OS Adapter Manager (GRUB 첫 항목)
machines = experiments/ini/msdoskr/cirrus/full.ini   ; 더 넣을 머신 (저장소 기준 경로 · 공백 구분 · 이름 = 파일 이름)
```

- `[machine]` 이 없으면 이 ini 의 머신은 없다 (`boot = manager` 여야 한다 · 첫 설치 상태).
- 잘못된 값은 make 가 멈춘다
  (`tools/config.py` `_install_validate` · Makefile 의 `$(error)` — 대체값으로 다른 판을 돌리지 않는다).
- 축별: **어플라이언스** (`make new-qemu` · `qrun` · `make new-install`) 는 GRUB 기본 항목을 Manager 로 둔다
  (`make-install-dir --default` 를 안 줌).  **dev-box** (`make new` · `new-drm` · `prun`) 는 `build/run*/<ini>.install/`
  (커널 없는 설치 폴더 — `make run-install-dir`) 에서 VMM 을 Manager 판으로 띄운다 (`dev-run-vmm.sh` · `osa_run_env`:
  `machines/` 가 있는 폴더 = 설치 폴더).  열 때 리셋, KEEP=1 이면 Manager 가 만든 머신도 남는다.
- `machines =` 로 넣은 머신의 자산 디스크는 dev-box 에서 붙지 않는다 (RUN_LIB_PREP 는 이 ini 몫만).
- 예: `experiments/ini/manager/fresh.ini` (머신 0 개) · `experiments/ini/manager/with-msdos.ini` (MS-DOS 하나).

## 축마다 다른 점 — `[axis.<이름>]`

대조군이 그 장치를 못 가질 때 (QEMU 에 Trio64 없음), 또는 그 하드웨어로 따로 설치한 디스크가 필요할 때만 쓴다:

```ini
[axis.qemu]
video  = std                        ; QEMU 에 Trio64 가 없다
disk.c = build/w95bench/w95-master-qemu.img
```

- `[machine]` 의 키를 덮는다.  벤치 결과의 머리에 «ini 와 다른 점» 으로 그대로 찍힌다.
- 그 장치가 없는데 `[axis.*]` 도 없으면 실행기는 멈춘다 — 비슷한 카드로 바꾸지 않는다.
- 실행기의 조율 값 (`kernel_irqchip=split` · 디스크 캐시 방식) 은 기계의 모습이 아니므로 ini 가 아니라 실행기에 둔다.

- 축이 장치를 다른 것으로 바꾸면 그 장치의 옵션 (`video_bios` 등) 도 같이 빠진다.
- `[axis.qemu]` 의 `cpu_model` · `onboard_audio` 는 QEMU 의 이름이다 (`coreduo` · `ac97`).
- `config.py runs-on <축> <ini>` = 그 축이 못 돌면 까닭, 돌면 ini 와 다른 점.
- 대조군의 게스트 PC 는 `tools/ini_axes.py` 하나가 만든다.  C: 는 마스터를 `build/osad-cache` 에 펼친 것 · 빈 디스크는
  `build/native-blank-*` (`config.py img-prep`), 쓰기는 버린다.  고정 세트 장치 (PIT · PIC · RTC …) 를 바꿀 때 같이 고칠 곳은 `tools/86run.sh` 머리 주석.

## 자산

자산 하나 = 이름 하나 = 원본 폴더 하나.  규칙은 `tools/disks/<이름>/disk.ini` 에 있다
([DESIGN-MEDIA-LIBRARY.md](../platform/DESIGN-MEDIA-LIBRARY.md)).

**자리** — 앞의 것이 이긴다: ① `osa-paths.local.conf` 의 `OSA_ASSET_<이름>=<폴더>` ② `experiments/lib/<이름>/`.

**구하는 법** — `disk.ini` 의 `[get]`.  받을 수 있으면 주소와 SHA-256, 받을 수 없으면 (상용 OS · 게임) 무엇을 어디에 두면 되는지:

```ini
[get]
FD14LGCY.iso          = https://…/FD14-LegacyCD.zip  sha256:e25002b7…
ko_win98_se_oem.iso   = own   ; 한글 Windows 98 SE OEM CD — 가진 CD 에서 만든다
```

공개본에는 상용 자산이 없다.  그래서 이 표가 «이 실험은 무엇이 있어야 도나» 의 답이다.

**볼륨 번호** — 구운 이미지의 GPT 파티션 GUID 를 자산 이름에서 계산해 (UUIDv5) 굽는다.  그러면 원본 폴더로 붙이는 실행기는
이미지를 구울 필요가 없고, 스냅샷 안의 참조는 다시 구워도 유효하다.  게스트 디스크 (doskit · winkit)
의 MBR 서명은 스냅샷의 디스크 확인 (`topology_hash`) 에 들어서 `disk.ini` 에 적어 고정했다.

### 실행기가 자산을 붙이는 법

| 실행기 | 자산 안의 파일 | 자산 통째 (`doskit:`) | `picker` |
|---|---|---|---|
| 박스 러너 · `make new` · `prun` | 원본 폴더 볼륨 | 구운 이미지 + 덧씌우기 | 원본 폴더 볼륨 |
| 어플라이언스 (`qrun` · `new-qemu`) | 구워서 SATA 디스크로 꽂음 | 구워서 USB 디스크로 꽂음 | 구워서 SATA 로 꽂음 |
| 86Box · QEMU · Bochs | 원본 파일을 바로 엶 | 구운 이미지 (사본) | 없음 |
| DOSBox 계열 | 원본 파일을 바로 엶 | 폴더 또는 이미지 | 없음 |

`make new` 의 sudo 는 이미지 디스크를 마운트하는 몫이다.  구운 이미지를
우리 볼륨 코드로 읽는 길은 어플라이언스 축이 계속 시험한다.

## 푸는 코드 하나 — `config.py resolve`

`tools/config.py resolve <ini>` 가 기본값을 채우고 참조를 이 컴퓨터의 실제 파일로 푼 결과를 JSON 으로 낸다.
`topology-ini` · `qemu-devices` · `86box-devices` · `bochs-devices` 가 그것을 각자의 꼴로 옮긴다 (명령 목록 = `config.py` 머리말).

`config.py` 안에서는 옛 이름으로 다룬다 — `[machine]` = `NVME.boot.main` · `[disk.c]` = `IMG.c` · 자산 = `AHCI.<이름>` · `USB.<이름>`
(표 = `tools/ini_v3.py` 머리말).  `config.py get <ini> <키>` 의 키도 이 이름이다: `get x.ini IMG.c.image`.  스크립트는 ini 의 글자를 직접
찾지 말고 `config.py` 에 묻는다 (`c-image-source` · `get`).

`tools/config.py check <ini>` = 어느 축이 지금 돌 수 있고, 무엇이 왜 없나:

```
machine   ok
assets    w98media: ★없음 — ko_win98_se_oem.iso (가진 CD 에서 만든다) → experiments/lib/w98media/kor/
ours 돌 수 없음 (자산) · qemu 돌 수 없음 (자산) · dosbox-x 도구 없음 (OSA_DOSBOX_X · snap install dosbox-x)
```

## 정한 것과 내력

v2 (2026-05 ~ 12-29) 의 ini 는 «우리 앱이 도는 호스트» 를 묘사하고 게스트 PC 를 그 부트 디스크에 딸린 설정으로 적었다.  호스트에서 바로
도는 실행기 (박스 러너 · 86Box · QEMU · DOSBox) 는 매번 그것을 거꾸로 풀어야 했다.  12-29 에 613 개를 한 번에 바꾸고 v2 읽기를 없앴다.

사용자 결정 (2026-12-29):

1. `freedos/default.ini` 의 CD 는 드라이브에 바로 넣고, 자동 마운트는 `usb/auto-cd.ini` · `usb/auto-floppy.ini` 가 따로 시험한다.
2. 호스트 장면은 박스 러너에서 거절한다 — 박스에서 USB 를 시험할 때는 실물을 꽂는다.
3. `base = <다른 ini>` (물려받기) 는 넣지 않는다 — 파일 하나가 혼자 읽히는 쪽이 낫다.
4. 변환 때 슬롯에 안 묶여 있던 디스크: Picker 에서 고르던 것은 `picker` 로, 쓰지 않던 doskit · winkit 은 뺐고, USB 에 꽂혀 자동으로
   들어오던 FreeDOS CD · 시험 CD 는 드라이브에 바로 넣었다.  `freedos/default-dev.ini` 는 호스트 장면으로 남겼다.

바깥 도구의 자리 = `tools/tools.conf` · `tools/osa-tool.sh` (인자 없이 부르면 표).
