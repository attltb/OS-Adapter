# META (머신 폴더) — 커널 마운트 위 POSIX

## 1. META = 머신 폴더

META 는 **머신 폴더** — 설치 폴더 안의 `machines/<이름>/` 디렉터리 ([DESIGN-INSTALL-LAYOUT.md](DESIGN-INSTALL-LAYOUT.md)).
우리 설정·CMOS·스냅샷·스크린샷·호스트로그가 여기 있고, 커널 FS 마운트 위에서 **순수 POSIX로** 다룬다.
호스트 서비스이므로 커널에 위임한다 (DESIGN-LINUX-KVM-PIVOT.md §2.2).
파일 배치는 `src/tools/metadata.h`, 구현은 `src/fs/meta.c`.

## 2. 마운트 계약 (불변) — 시스템이 마운트, VMM은 발견

VMM은 **능동적으로 mount하지 않는다**.  환경의 마운터가 마운트하고 경로를 넘긴다 («마운트를 마련한
쪽이 경로를 제공» — picker가 이미 마운트된 볼륨의 파일 경로를 받는 것과 같은 모델).

- 경로 전달: **`META_MOUNT` env** = 마운트포인트.  `meta_mount()`가 읽고 디렉터리인지 확인한다.
- 폴백: env가 없고 backing이 실 `/dev` 블록 디바이스면 `/proc/mounts`에서 발견
  (`fs/posix_host.c`).  이미지-파일 backing에는 `/dev` 노드가 없으므로 경로를 넘겨받는 것이 본질이다.
- 둘 다 안 되면 `meta_is_mounted()==FALSE`로 degraded 동작 (멈추지 않음).

**coherence 규칙:** 같은 바이트를 두 경로(raw 블록 + 커널 FS)로 동시에 건드리지 않는다.
- **FS 안에 있는 것은 전부 커널 경유(POSIX)** — META 자체, 그리고 게스트 디스크
  이미지도 마운트된 경로(디스크 풀 `$OSA_POOL`)의 일반 파일 I/O로.
- **통째 물리 디스크 패스스루만 raw** — 호스트가 런 중 그 디스크를 마운트하지 않으므로 단독 접근.

## 3. 누가 마운트하나

| 환경 | META 처리 |
|---|---|
| **어플라이언스 · 설치 폴더** (`make new-qemu` · USB · `make new-install` · 설치된 컴퓨터) | `appliance-init` 이 커널 명령줄 `osa.vol` 의 호스트 볼륨(NTFS · ext4 · exFAT · btrfs)을 `/host` 에 마운트하고 머신 폴더를 `/meta` 에 bind → `META_MOUNT=/meta`, `OSA_POOL=<설치 폴더>/disks` (공유 디스크 풀 · 2026-11-19), `OSA_ASSETS=<설치 폴더>/boot`.  쓰면 안 되는 볼륨(최대 절전 · dirty)은 읽기 전용 + `OSA_HOST_RO` (DESIGN-INSTALL-LAYOUT.md 단계 2). |
| **dev-box** (`make new` / `new-drm`) | META = 머신 폴더 (`build/run/<ini>/`) — 그냥 디렉터리라 마운트 없이 `tools/dev-run-vmm.sh` 가 `META_MOUNT` 로 넘기고 게스트 디스크는 그 안 `disks/` (`OSA_POOL`).  root 판은 private mount namespace(`unshare --mount`) 안에서 돌고, 덧붙인 호스트 디스크(`KVM_HOST_DISKS`)만 `losetup -fP` 로 붙여 namespace 안에 미리 마운트한다. |

dev-box 격리의 한계: 마운트 네임스페이스는 VMM의 마운트만 가린다 — loop 디바이스 자체는 전역이라
호스트 데스크톱(udisks)이 독립적으로 자동마운트할 수 있다.  `tools/99-osadapter-loop-ignore.rules`
(`make dev-udev-install`)가 우리 loop에 `UDISKS_IGNORE=1`을 붙인다.

## 4. `meta_*` API (POSIX 매핑)

모든 경로는 `$META_MOUNT/<path>`.

| meta_* | POSIX |
|---|---|
| `meta_mount(void)` | `META_MOUNT` 확인 (§2) |
| `meta_file_t` / `meta_dir_t` | `int fd` / `DIR*` 래퍼 |
| `meta_open(path,mode)` | `open(O_RDONLY` / `O_WRONLY\|O_CREAT\|O_TRUNC)` |
| `meta_read/write/seek` | `pread`/`pwrite`/`lseek` |
| `meta_prealloc/truncate` | `fallocate`/`ftruncate` |
| `meta_unlink/mkdir` | `unlink`/`mkdir` (EEXIST → OK) |
| `meta_opendir/readdir` | `opendir`/`readdir` (`.`/`..` 필터) |
| `meta_free_bytes` | `statvfs` |
| `meta_log_flush[_to]` | `pwrite` + `fsync` |
| `meta_open_mem` | RAM 버퍼 (FS 아님) |

**쓰기 내구성:** 쓰기로 연 파일은 close 때 `fsync`한다 (설정 저장·스냅샷 commit·로그 flush).
`-o sync` 마운트는 스냅샷 대용량 쓰기를 느리게 하므로 쓰지 않는다.

**순차성:** GRUB이 설치 볼륨에서 커널+initramfs를 읽고(부팅 초) → init이 RW 마운트.  순차라 충돌 없다.
