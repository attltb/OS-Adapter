# 라이브러리 디스크 — 폴더 하나가 디스크 하나, 원본은 붙여도 안 바뀐다

dev-box 실험이 쓰는 게스트 미디어(설치 원본·게임·벤치·플로피 모음)를 «라이브러리 디스크» 로 굽고
붙이는 규칙.  두 축이다 — ⓐ **만드는 규칙** (폴더 → 이미지), ⓑ **붙이는 규칙** (실행 때 원본을
바꾸지 않고 붙이기, 게스트 쓰기는 실행별 덧씌우기로).

## 만드는 규칙

### Ⓐ 자리

```
experiments/lib/                → 데이터 디스크 (make env-link — masters/ · snapshots/ 와 같이)
  <이름>/                         원본 폴더 = 디스크 내용, 그대로
    __<무엇이든>/ …                 최상위 «__» 항목은 디스크에 안 들어간다 (압축 원본 등 재료)
  <이름>.img                      생성물 — 원본 폴더 바로 옆

tools/disks/<이름>/             → 저장소 (git 추적) — 규칙이 필요한 디스크만
  disk.ini                        선언
  build.sh …                      빌드 단계 · 추적 재료 (예: freedos-dev/kernel/)
```

- **폴더 이름 = 이미지 이름 = ini 섹션 꼬리.**
- 폴더를 다른 자리에 두려면 `osa-paths.local.conf` 에 `OSA_ASSET_<이름>=<폴더>`.  자리 · 볼륨 번호 · 구하는 법의 정본 = `tools/assets.py`.
- **넣고 빼기** = `experiments/lib/<이름>/`만 만진다.  **굽는 법 바꾸기** = `tools/disks/<이름>/`만 고친다.
  규칙은 코드라 VMM 코드와 같은 커밋에서 움직이도록 저장소에 둔다.
- 예외는 **최상위 한 단계만** (`<이름>/__*`).  안쪽 경로의 `__` 이름은 그대로 들어간다.

### Ⓑ 선언 — `tools/disks/<이름>/disk.ini` (선택)

`[disk]` 섹션 (정본 = `tools/disks/build-disk.sh` 머리 주석):

| 키 | 값 |
|---|---|
| `kind` | `media` (기본) = GPT + ext4, picker 전용 · `guest` = MBR + FAT, 게스트 슬롯에 부착 · `image` = `build.sh`가 이미지를 직접 씀 |
| `fs` | `fat16` (기본, DOS·Win3.x) · `fat32` (Win95 OSR2/98) — guest만 |
| `size` | `auto` (내용 + 15 % + 64 MiB) · `<N>M` · `<N>G` |
| `label` | 볼륨 라벨 (기본 = 이름 대문자, FAT은 ≤ 11자) |
| `build` | 먼저 돌 스크립트: media/guest → `<script> <folder>` (생성물을 폴더 안에 설치) · image → `<script> <out.img>` |
| `inputs` | 바뀌면 다시 굽게 할 추가 경로 (스탬프) |
| `guid` · `signature` · `volser` | 디스크의 번호 — media 는 GPT 파티션 GUID, guest 는 MBR 서명과 볼륨 일련번호.  기본 = 이름에서 계산 (다시 구워도 같음).  스냅샷과 머신 슬롯이 guest 디스크를 이 번호로 찾으므로 doskit · winkit 은 옛 번호를 적어 고정했다 |

`[get]` 섹션 — 폴더에 있어야 할 파일과 구하는 법 (`<파일> = 주소 sha256:…` · `own ; 설명` · `build ; 명령`).  `tools/assets.py` 가 없는 것을
보여 주고, `tools/assets.py get <이름>` 이 주소가 있는 것을 받는다.  ini 가 쓰는 파일을 새로 넣으면 여기에도 적는다.

`tools/disks/<이름>/`이 없으면 `kind = media` · `size = auto` · 빌드 단계 없음.

### Ⓒ 굽기

- Makefile에 디스크 이름을 적지 않는다 — `experiments/lib/<이름>.img` 패턴 규칙 하나가
  `tools/disks/build-disk.sh`를 부른다 (`--stamp` = 내용 서명, `--list` = 굽는 디스크 목록).
- 이미지가 필요한 것은 어플라이언스 축 (`qrun` · `new-qemu`) 과 guest 디스크뿐이다 — `prun` · `make new` · 윈도우는 media 를 원본 폴더로
  붙이고 (§folder-vol), 86Box 는 그 안의 파일을 바로 연다.
- 굽기는 `<이름>.img.new` 에 하고 다 되면 바꿔 놓는다 (실패한 반쪽 이미지가 남지 않게).
- 스탬프: 추적 파일은 내용 해시 (`disk.ini` 는 `[disk]` 만), 폴더의 디렉터리는 경로만 (파일을 써 넣을 때마다 mtime이 움직이므로).
- FAT16은 2 GB를 넘으면 빌드가 거절한다 (DOS 한계).

### Ⓓ ini 문법 — `<이름>:`

```ini
[experiment]
picker = osmedia                          ; 실행 중 Picker 에서 고를 수 있다

[machine]
primary_slave    = hdd doskit:            ; 통째 (kind = guest)
secondary_master = cd osmedia:/win31kr/win/WIN31_KR.iso    ; 안의 파일 하나
```

- 게스트 C: 마스터는 `[disk.c] image = …` 로 붙는다 ([DESIGN-GUEST-DISK.md](DESIGN-GUEST-DISK.md)).  형식 전체 =
  [../oracle/DESIGN-EXPERIMENT-INI.md](../oracle/DESIGN-EXPERIMENT-INI.md).
- `tools/config.py build-deps <ini>` = make가 실행 전에 굽는 이미지 목록.

## 붙이는 규칙

### Ⓐ 원본 이미지는 붙여도 바뀌지 않는다

- `kind = guest` (doskit · winkit 등) — 게스트가 디스크로 직접 쓴다.  구운 이미지는 **읽기 전용으로
  붙고** 게스트 쓰기는 실행별 copy-on-write 덧씌우기 `<libdir>/<이름>.cow.{data,map}`로 간다
  (`§lib-cow`, KVM_HOST_DISKS 꼬리표 `:cow=<ovl>`, `src/host/disk_blockdev.c`).  열 때 리셋, `KEEP=1`이면
  유지 — 단 이미지가 다시 구워졌으면 덧씌우기를 버린다.  저장된 상태가 있으면(`state = <.osad>`,
  `§master-delta`, `tools/config.py lib-states`) 덧씌우기를 그 델타로 미리 채운다.
- `kind = media` — 사본도 덧씌우기도 없이 원본 (폴더 또는 이미지) 그대로 읽기 전용으로 붙는다 (picker 전용).
- 자산 폴더 안의 디스크 이미지를 통째로 붙이는 것 (`hdd freedos:/FD14LITE.img`) 도 덧씌우기를 받는다.
- `media` 디스크를 게스트 슬롯에 통째로 (`hdd media:`) 붙이면 ini 검사가 거절한다.
- 목록은 `tools/run-lib-disks.sh <ini> <libdir> [keep]`가 만든다 (`config.py kvm-host-disks`와 같은 꼴).

### Ⓑ ini 키 `media_writes` — 디스크 단위

- `media_writes = discard` (기본) · `persist`.  `media` 디스크에만 뜻이 있다 — 다른 kind에 적으면
  ini 검사가 거절한다.
- VMM에는 KVM_HOST_DISKS 항목 꼬리표 `:discard`로 전달된다 (`config.py kvm-host-disks`가 붙인다,
  `:usb`와 같은 자리, 순서 무관) → `host_disk_t.media_discard`.  new-qemu는 virtio serial
  `OSADAPTER_DISCARD` + `readonly=on`.

### Ⓒ 마운트 — discard 디스크는 ro로만

- `dev-run-vmm.sh`가 `:discard` 디스크를 `losetup -r` · ro 마운트한다.  `disk_blockdev.c`는 O_RDWR이
  안 되면 O_RDONLY로 다시 연다.
- `fs_volume_open_ex`는 media_discard 디스크에 대한 쓰기 요청이 와도 ro로 열고 `overlay` 표시를 한다
  (`fs_volume_wants_overlay`) — 쓰기 의도는 Ⓓ가 받는다.  VMM이 어떤 경로로도 원본을 바꿀 수 없다.
- persist 디스크는 요청 시 rw로 다시 올린다.

### Ⓓ 덧씌우기 — `image_disk` 한 곳 (`§media-overlay`)

picker로 꽂힌 이미지 파일마다 `image_disk`가 정책을 든다 (`src/guest/disk/image_disk.c`).  discard면:

- 원본 파일은 **O_RDONLY**로 연다.  매체는 쓰기 가능으로 보인다 (게스트 눈에는 평범한 플로피).
- **첫 쓰기에서 그 파일 하나를** `$OSA_MEDIA_OVERLAY_DIR/<LABEL>__<경로, / → %>`로 복사하고
  (정적 64 KB 버퍼, 장치 경로에서 할당 없음) 이후 읽기·쓰기는 덧씌우기로 간다.  쓰지 않는 이미지는
  복사 자체가 없다.
- 덧씌우기는 **VMM 재실행(게스트 리셋)을 넘어 산다** — 설치기가 플로피에 쓰고 재부팅한 뒤 다시 읽는
  흐름이 깨지지 않는다.  같은 이미지를 다시 꽂으면 같은 덧씌우기를 연다.
- 자리: dev-box = `<libdir>/overlay` (`run-lib-disks.sh`가 열 때 리셋, KEEP이면 유지) ·
  어플라이언스 = `/run/osa-overlay` (`appliance-init`, RAM — 어플라이언스가 끝나면 사라짐).
- `OSA_MEDIA_OVERLAY_DIR`이 없으면 매체를 쓰기 방지로 두고 경고 한 줄.
- 로그: `[IMG] overlay: first write -> <덧씌우기>` — «원본에 썼다» 와 «덧씌우기에 썼다» 가 로그만으로 갈린다.

**스냅샷과의 관계:** 스냅샷은 어떤 디스크도 담지 않는다.  «찍을 때의 디스크 상태와 짝일 때만 유효» 라는
계약은 모든 디스크에 같고, 그 짝은 스냅샷 파일 밖에서 맞춘다 (`tools/make-repro.sh`).  덧씌우기도 같은
계약 아래에 있다.
