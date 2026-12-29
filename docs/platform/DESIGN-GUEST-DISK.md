# 게스트 디스크 — 패스스루 또는 이미지 파일

게스트가 보는 하드 디스크는 **둘 중 하나**다 (2026-11-13 사용자 결정 · 동결):

1. **패스스루** — 호스트의 물리 디스크 하나를 통째로 (USB · 다른 HDD/SSD).
2. **이미지 파일** — raw `.img` 파일 하나를 통째로 (섹터 N = 파일 오프셋 N×512).

그 밖의 길은 없다.  어느 쪽이든 «디스크 하나 = 블록 장치 또는 파일 하나, 오프셋 변환 없음» 이다.

호스트 디스크 일부(파티션)를 게스트 C: 로 주는 길은 두지 않는다 — 현대 OS 는 디스크 이미지를 마운트할 수 있고, 없으면
설치 때 우리 마운트 도구를 함께 주면 된다.  게스트의 파티션 편집을 호스트 GPT 에 되비추는 복잡도(와 호스트 GPT 를 망칠
위험)를 질 이유가 없다.

## 우리 부트 디스크

★배치 전체는 [DESIGN-INSTALL-LAYOUT.md](DESIGN-INSTALL-LAYOUT.md) 가 정본이다 (2026-11-13 구현): 우리 파티션은 없다.
게스트 하드 디스크 이미지는 **설치 폴더의 공유 풀 `disks/`** (`$OSA_POOL`)
— 머신 폴더는 설치 폴더 안에 있고, 설치 폴더는 ① 호스트 볼륨(NTFS · ext4 · exFAT …)의 폴더 · ② 부팅 USB 의 exFAT 볼륨 최상위 · 하니스 축의 ext4 볼륨.

- 설치 볼륨이 든 디스크는 게스트에게 **통째로 보이지 않는다** (appliance-init 이 `OSA_INSTALL_VOLUME` 으로 알리고 VMM 이
  `is_host_disk` 로 숨긴다 — 돌고 있는 디스크 이미지를 매체로 꽂는 사고도 막는다).
- 이미지가 일반 파일이라 Linux · Windows · macOS 에서 꺼내 마운트할 수 있다.
  (FAT32 에는 두지 않는다 — 파일 하나 4 GB 제한.)

### 하드 디스크 이미지는 공유 풀에, 이동식 미디어는 어디서든 (2026-11-19)

머신은 설정만 갖고, 하드 디스크 이미지는 **설치 폴더의 공유 풀 `disks/`** 에 산다 — 정본
[DESIGN-INSTALL-LAYOUT.md](DESIGN-INSTALL-LAYOUT.md) §«머신 = 설정 · 디스크 = 공유 풀».  두 머신이 한 이미지를 동시에
열어 덮어쓰는 것은 **잠금** (flock · §pool-lock) 이 막고, 스냅샷 뒤 다른 쪽이 쓴 디스크는 스냅샷 가드
(`<image>.osaw` · `src/guest/disk/disk_pool.c`) 가 막는다.

- Setup 의 Storage ▶ Source ▶ Disk Image File 의 Picker 는 **Disk Pool** 볼륨 (`pool:/`) 에서 열린다.  다른 호스트
  볼륨의 이미지도 고를 수 있다 (`image = mbr:…/1:/경로` · `gpt:…` · 파티션 표 없이 통째로 포맷한 디스크는 `mbr:<볼륨 시리얼>/0:/경로` §whole-vol · 실물 막대 (FAT32 57 GB) 통과 12-27 — 미디어와 같은 참조 꼴 · 시작할 때 아직 안 보인 USB 위의 CD · 플로피는 그 디스크가 나타나는 때 넣는다 `disk_media_retry_missing`).  머신 폴더 (`meta:`)
  의 이미지는 거절한다.
- CD · 플로피 = 이동식 매체라 예전대로 어느 볼륨이든 꽂는다 (그 디스크가 게스트에 패스스루된 것만 아니면).

## 마운트 계약 — META 와 같다

VMM 은 마운트하지 않는다.  마운트를 마련한 쪽이 경로를 넘긴다.

| env | 뜻 |
|---|---|
| `META_MOUNT` | 머신 폴더 (DESIGN-INSTALL-LAYOUT.md) — dev-box 는 그 디렉터리 그대로 · 어플라이언스는 `/meta` 에 bind |
| `OSA_POOL`   | 디스크 풀 = 하드 디스크 이미지 디렉터리 (어플라이언스 · Manager 재실행 `<설치 폴더>/disks` · dev-box 하니스는 그 판의 `build/run/<ini>/disks` — ini 한 판 = 머신 하나라 그 판 폴더 아래) |

`OSA_POOL` 이 없으면 VMM 은 머신 폴더가 `<설치 폴더>/machines/<이름>` 일 때만 `<설치 폴더>/disks` 를 쓴다.  그 밖의
외톨이 머신 폴더는 풀이 없다 — 이미지 슬롯이 빈다.  그래서 VMM 을 직접 띄우는 실행기 (make new · prun · pivot-run · testcpu 캠페인 · 시험 스크립트) 는
모두 `OSA_POOL` 을 넘긴다.

## 슬롯 바인딩 — `/TOPOLOGY.INI`

```ini
[hdd.0]
ide   = primary_master
image = WIN95-C.IMG        ; 풀 ($OSA_POOL) 의 이름 — 파일 통째 · 다른 볼륨이면 mbr:…/1:/경로

[hdd.1]
ide = primary_slave
identity_mbr = 1234ABCD    ; 패스스루 (MBR 서명) · identity_gpt_disk = <GUID> 도 같다
```

- `image =` 가 가리키는 파일이 없으면 슬롯은 **비고** 로그에 크게 남는다 (`[IMG-HDD] … slot left EMPTY`).
  ★USB 자동 마운트도 그 자리를 채우지 않는다 — 디스크를 «이름으로» 지정한 슬롯(image · 패스스루)은 자동 마운트
  대상이 아니다.  안 그러면 C: 가 없을 때 아무 USB 디스크가 C: 로 부팅된다.
- identity 도 image 도 없는 HDD 슬롯 = **빈 슬롯** (2026-11-18 사용자 — HDD 자동 마운트 없음).  USB 디스크를 하드로 쓰려면 Source ▶ Passthrough Disk 로 고른다.  자동 마운트는
  플로피 · CD 모양 USB 만 (`disk.c` `automount_one_usb`).  ini 의 `<slot> = hdd host:<이름>` · `hdd doskit:` 은 하니스 (`config.py`
  `_hdd_identity_lines`) 가 그 디스크의 식별자 (MBR 서명 + 첫 FAT 볼륨 시리얼 · GPT 면 디스크 GUID) 로 쓴다 —
  서명이 0 인 디스크 (FreeDOS FD14LITE.img) 는 볼륨 시리얼이 식별자다 (`bind_hdd_mbr` 가 그때 시리얼 일치를 요구).
- **USB 포트의 디스크는 라이브** (§usb-live · 2026-12-26): 바꾸면 재부팅 없이 꽂히고 빠지고, 패스스루면 실물을 뽑고 꽂는 대로 따라간다 —
  [../device/DESIGN-P4-CLASS.md](../device/DESIGN-P4-CLASS.md) U8.  `Host USB Device / (auto)` 포트는 꽂힌 USB 저장장치를 저절로 받는다 (U8a — OS 가 뜨기 시작할 때 꽂힘 · BIOS · DOS 는 못 봄).  다른 슬롯 (IDE · VirtIO) 은 재부팅 항목 그대로.
- 이미지 파일은 `host/disk_blockdev.c` 로 열린다 — 패스스루와 같은 pread/pwrite 길.

## 호스트와 게스트는 한 디스크를 동시에 쓰지 않는다 (2026-11-16 사용자)

두 커널이 같은 섹터를 쓰면 깨진다.  그래서 한쪽이 쓰는 디스크는 다른 쪽에 주지 않는다 — 빼앗지 않고 거절한다.

| 방향 | «쓰는 중» 의 정의 | 막는 곳 |
|---|---|---|
| 호스트 → 게스트 (패스스루) | 파티션이 마운트됨 (데스크톱 · 사용자 · 커널 — ★우리 마운트는 빼고, 아래) · dm/LVM/RAID holder · swap (`host_disk_host_in_use`, 장치 번호로 비교) · 이 머신의 FDD/CD 미디어 이미지가 그 디스크에서 읽힘 (지금 또는 다음 부팅) · 게스트가 이미 다른 슬롯에 그 디스크를 가짐 (USB 자동 마운트 CD 등) | Setup ▶ Storage ▶ Source ▶ Passthrough 목록: 회색 `[in use]`, 고르면 이유를 담은 모달.  부팅: 마운트·holder·swap 이면 슬롯을 비우고 로그 (`[HDD] ★ … passthrough … refused`) |
| 게스트 → 호스트 (볼륨 열기) | 그 디스크가 토폴로지의 패스스루 슬롯 (`disk_host_is_passthrough` — 저장 전 Setup 편집 포함) | Picker 볼륨 목록: 회색 `[GUEST DISK]` 접두, 고르면 모달 · 처음 열 때 그 볼륨을 건너뜀.  `fs_volume_open_by_ref` 가 거절 → 부팅 미디어 · 라이브 삽입도 (`[volume] ★ … not opened`) |

★**우리 마운트는 «쓰는 중» 이 아니다** (§own-mount, 2026-11-18 사용자).  `tools/dev-run-vmm.sh` 가 Picker 용으로
걸어 두는 `/tmp/osa-hostdisk/…` 와 VMM 의 즉석 마운트 `/tmp/osa-mnt/…` 는 «안을 볼 수 있게» 연 것일 뿐이다 —
충돌은 호스트가 그 볼륨을 실제로 읽고 쓸 때 (그 안의 이미지를 다른 슬롯에 꽂는 등) 생기고, 그건 둘째 줄 (게스트
→ 호스트) 이 막는다.
식별자 비교는 `bind_hdd_mbr` 과 같다 (서명 0 이면 볼륨 시리얼이 식별자 — `disk_host_is_passthrough` 도).

우리 부트 디스크 · 설치 볼륨 디스크 (`is_host_disk`) 는 처음부터 게스트 목록에 없다.

## 장치 쪽 — 디스크 얼굴

이미 설치된 게스트(Win9x 가 디스크 모델·CHS 를 기억한다)가 «새 디스크» 를 보지 않도록:

- IDENTIFY 모델·일련번호·펌웨어 문자열은 그대로 (`ata.c` — 모든 HDD 공통).
- CHS: LBA 0 의 MBR → 첫 파티션 VBR 의 BPB (SecPerTrk/NumHeads) → `ata_settle_geometry`.
  MBR 이 없으면 LBA 0 의 BPB (슈퍼플로피), 그것도 없으면 16/63.
- 용량 = 파일 크기 / 512.

## 실험 ini — `[disk.<이름>]`

```ini
[disk.c]
image = experiments/masters/installed/WIN98-trio64-installed-kor.osad   ; 마스터 (osad 또는 .img)
; 또는 빈 디스크:
; size_mb     = 4096
; blank_style = raw         ; raw = 전부 0 · partitioned(기본) = MBR 부트스트랩 + LBA 63 FAT 하나 (빈 포맷)

[machine]
primary_master = hdd c
```

- 실행 사본 = `$OSA_POOL/<이름 대문자>.IMG` (하니스 판의 풀 = 그 판 폴더의 `disks/` · 설치 폴더로 갈 때 `<머신>-<파일>`) — 머신 폴더를 만드는 `tools/make-machine-dir.sh` 가 `tools/run-guest-images.sh` 로
  마스터를 펼치거나(`osad.py copy-out`) 빈 이미지를 만든다 (`tools/make-guest-image.sh`).  머신 폴더와 같이 «열 때
  리셋», `KEEP=1` 이면 그대로 (원본이 바뀌었으면 다시 만든다).  원본은 안 바뀐다.
- 실행 뒤 게스트 파일을 읽을 때: `make print-c-img CONFIG=<ini>` 가 그 사본 경로.  첫 파티션 오프셋 = `sfdisk -d` 의 첫 `start=` × 512.
- 복사 대신 COW (`RUN_GUEST_COW=1` · 기본 0 = 사본): 마스터 (읽기 전용) + `<사본>.cow.data/.map` 덮개 · `RUN_GUEST_COW_MIN_MB=n` 보다 작은 원본은 사본.
  유지 (`KEEP` · `--keep`) 는 사본 ↔ COW 를 같은 것으로 본다 — 만들어진 그대로 남는다.
- `tools/make-install-dir.sh` 가 머신을 `--keep` 없이 다시 만들면 그 머신의 풀 파일 (`disks/<이름>-*`) 을 지운다 (옛 덮개를 새 디스크가 줍지 않게).
  이름이 `<이름>-` 로 시작하는 다른 머신의 파일은 건너뛴다 (`pool_rm` · 12-19 — 전엔 `a` 를 다시 만들면 `a-b-C.IMG` 도 지웠다).  주인은 옆의
  머신 폴더로 가리므로 폴더 없이 디스크만 남은 `a-b` 는 가리지 못한다.  리눅스에서 시험함 (`--machine` · `--machine-dir` · prun · COW 부팅) · 윈도우 `wbox` 는 안 돌려 봄.
- `[disk.*]` 는 `KVM_HOST_DISKS` 로 가지 않는다 — VMM 이 TOPOLOGY 의 `image =` 로 직접 연다 (어플라이언스와 같은 길).

## 어플라이언스

어플라이언스 이미지 (Makefile `BUILD_APPLIANCE` — new-qemu · qrun · usb) 는 ESP + 설치 폴더 볼륨 하나이고, 머신 폴더가
`disks/` 째 그 볼륨 안에 들어간다 (하니스 축 ext4 = `mkfs.ext4 -d` · USB exFAT = `tools/vm-fill-volume.sh`, 둘 다 root 없이).
`KEEP=1` 이면 기존 이미지(와 게스트의 쓰기)를 그대로 쓴다.

## 마스터

- `<이름>.osad` (또는 `.img`) = **C: 이미지 그 자체** (델타 · 부모 = 다른 마스터).
- `<이름>.nvram/` (선택) = 그 기계의 머신 폴더 상태 중 실행마다 다시 만들지 않는 것 — `CMOS.BIN` · `CMOSREAL.BIN`.
  실행 때 머신 폴더에 그대로 복사된다 (`tools/make-machine-dir.sh`).  나머지 (TOPOLOGY · SETUP · BOOT)는 ini 에서 다시 굽는다.

## 스냅샷

스냅샷은 디스크를 담지 않는다 (DESIGN-MEDIA-LIBRARY.md §스냅샷과의 관계).

## 패스스루 경고 (§pass-warn · 2026-11-24 사용자)

- 기준은 머신 시대가 아니라 **고른 디스크**: 머신 클래스 (tools/devspec.py CLASSES) 가 그 OS 들이 다루는 디스크를 적는다
  (`disk_gpt` — GPT 를 읽나 · `disk_max_mb` — 안전한 최대 크기).  지금 세 클래스 (486 · PII · P4) 모두 MBR 만 · 128 GiB (28 비트 LBA — Win9x 는
  그 너머에 쓰며 데이터를 망가뜨린다).  옛 작은 MBR 디스크 (USB 어댑터의 IDE 하드) 는 바로 패스스루의 쓰임새라 경고하지 않는다.
- ★크기 한도는 **게스트 IDE 드라이버의 것**이라 USB 포트 (Storage) 에 고를 때는 묻지 않는다 — GPT 만 묻는다 (2026-12-27 사용자).
  근거 (300 GB 가짜 디스크 · 200 GB 자리의 파일에 덧붙이기 · 이미지에서 확인): USB = Win98 SE (추가 저장장치 드라이버) · XP SP3 · FreeDOS (BIOS 경로) 모두 제자리,
  IDE = Win98 SE 는 엉뚱한 자리에 씀 (2^28 섹터 = 128 GiB **부터** — 그 앞은 디스크가
  300 GB 여도 제자리: 48 · 128 GB 직전 · 32 GB 이미지의 끝에서 확인).  원인 = 게스트 드라이버: `ESDI_506.PDR` 가 `test eax,0xF0000000`
  이면 LBA 를 버리고 CHS 로 나누는데 실린더 레지스터가 16 비트라 되돌아간다 — 우리 IDE 는 받은 주소 그대로 쓴다.
  (auto) 로 넘길 때 크기 경고가 없는 것도 그래서 맞다 (GPT · exFAT 는 토스트가 말한다).
- **새 이미지 크기**도 같은 한도로 묻는다 (`image_size_warn` · 2026-12-27 사용자) — 목록의 크기는 모두 한도 안이고, «Other size...» 로 넘길 수 있다:
  New Machine = 한 번 더 Enter · Setup = 예/아니오 · USB 포트의 이미지는 묻지 않는다.
- **실 Award BIOS 보드의 한도** (Setup ▶ Board 도움말이 말한다 · 실측 2026-12-27): P65UP5 = 65,536 실린더 (31.5 GB) 부터 «Detecting HDD» 에서
  멈춤 (86Box 도 32 GB · 60 GB 에서 같다) · VL/I-486SV2G = 실린더를 4096 으로 나눈 나머지만 봄 (2,048 MB → 33 MB · 우리 판만 쟀다).  SeaBIOS 보드는 해당 없음.
- GPT 이거나 한도보다 크면: Setup = 고른 뒤 Yes/No 확인 (이유 문장) · Manager New Machine = 목록 줄에 «GPT / over 128 GB -
  not advised», 첫 Enter 에 이유 (빨강), 같은 디스크에 두 번째 Enter 로 그대로 쓴다.  규칙 한 곳 = `src/ui/pass_warn.h`.

