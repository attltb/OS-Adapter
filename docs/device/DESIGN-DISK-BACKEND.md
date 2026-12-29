# Disk Backend Contract

게스트 장치 에뮬레이션(ATA HDD · FDC)의 검증 비용을 백엔드 수와 무관하게 만든다 — (장치 × 백엔드) N×M 대신
백엔드 contract 단독 검증 + 장치는 canonical 백엔드 하나 위에서만 = N + M.

CD-ROM 은 별개 contract 다 (ATAPI PACKET · 2048 B 섹터 · 매체 유무) — [DESIGN-ATAPI-BACKEND.md](DESIGN-ATAPI-BACKEND.md).

## contract — `disk_backend_t` (`src/guest/disk/backend.h`)

구체 백엔드는 구조체 맨 앞에 `disk_backend_t base;` 를 두고 다음을 채운다:

| 필드 | 뜻 |
|---|---|
| `read_sectors(self, lba, count, buf)` · `write_sectors(...)` | 섹터 단위 I/O |
| `total_sectors` · `block_size` · `is_writable` | 메타데이터 (`is_writable = FALSE` = 쓰기 보호) |
| `kind_name` | 로그·selftest 용.  이것으로 분기하지 않는다 |

장치 쪽 진입은 `src/guest/disk/disk.c` 의 `disk_read_sectors` / `disk_write_sectors`.

## 백엔드 층

```
emu_disk
  ↓
image_disk (image_disk.c — picker 매체: 볼륨 안의 파일)  또는  host_disk (host_disk_backend.c)
  ↓
호스트 파일 / 호스트 블록 장치
```

게스트 HDD 는 `host_disk` 하나로 붙는다 — 패스스루 디스크든 C: 이미지 파일(풀 `$OSA_POOL` 의 이미지)이든 디스크 통째,
오프셋 변환 없음 ([../platform/DESIGN-GUEST-DISK.md](../platform/DESIGN-GUEST-DISK.md)).

층마다 contract 를 따로 검증한다: `image_disk` = 파일 r/w 왕복 · EOF 너머 0 채움, `host_disk` = 패스스루 smoke.

## selftest

`src/guest/disk/backend_selftest.c` — `disk_detect_all` 직후 `disk_backend_selftest()` (`disk.c`).  RAM 합성 백엔드
베이스라인 + 살아 있는 백엔드 전부에 읽기 전용 contract 검사 + 종류별 케이스.  `DEBUG_MODE >= 1` 빌드에서만, 아니면 빈 stub.

## L2 장치 테스트의 백엔드 선택

새 L2 장치 테스트는 **canonical 백엔드 하나 위에서만** 돈다: C: 이미지 파일 (MBR + FAT,
`build/fixtures/installed-<name>.img` 패턴 — `[disk.c] image =`).  blank · livecd · 패스스루 · 다른 이미지 변종으로 장치 테스트를 다시 돌리지
않는다 — 다른 백엔드에서도 통과한다는 보장은 백엔드 selftest 쪽에서 온다.  장치가 백엔드마다 정말 다른 코드 경로를 타면
시나리오에 명시한다.  ini 헤더에는 «canonical backend per DESIGN-DISK-BACKEND.md» 만 적으면 된다.
