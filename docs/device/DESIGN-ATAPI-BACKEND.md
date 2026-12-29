# ATAPI Backend Contract

ATAPI 장치 에뮬레이션(`src/guest/disk/ata.c` 의 PACKET 디스패처)과 CD-ROM 백엔드(`cd_backend_t`)를 따로 검증한다 —
(ATAPI × CD 백엔드) N×M 대신 N + M.  HDD 쪽 같은 패턴은 [DESIGN-DISK-BACKEND.md](DESIGN-DISK-BACKEND.md).

## contract — `cd_backend_t` (`src/guest/disk/cd_backend.h`)

- `read_sectors(self, lba, count, buf)` — 2048 B 섹터
- `read_raw(self, lba, count, buf)` — 2352 B raw 프레임 (오디오), 선택
- `is_media_present(self)` — 빈 트레이 분기
- `sector_count` · `tracks[]` / `track_count` — TOC 합성용
- `kind_name` — 로그·selftest 용

구현 (생성자): `iso` (USB host_disk) · `optical` (실 드라이브) · `image` (fs_volume 의 ISO 파일) · `cue` (CUE+BIN) ·
`mds` · `ccd` · `empty` (매체 없음).  `cd_backend_create_for_file` 이 확장자로 고른다.

```
guest OUT 0x1F7/0x177 PACKET (0xA0)
  → ata.c PACKET 디스패처
    → cd_backend_t->read_sectors / is_media_present / tracks[]
      → 데이터 소스 (USB host disk / fs 파일 / CUE 짝 …)
```

디스패처는 vtable 만 부르고 백엔드 종류를 모른다.

## selftest

`disk_detect_all` 직후 `cd_backend_selftest()` (`src/guest/disk/cd_backend_selftest.c`) — `DEBUG_MODE >= 1` 에서만.

- **백엔드 contract**: RAM 합성 cd_backend (canary) + 살아 있는 백엔드에 읽기 전용 contract battery
  (2048 B 정렬 읽기 · tracks 무모순 · 매체 상태) + 종류별 케이스 (iso / image PVD, empty 메타 0).
  cue · optical 은 합성 fixture 가 비싸 대상 밖.  로그 `[CD-SELFTEST]`.
- **ATAPI 디스패처** (`atapi_selftest`, `ata.c`): 합성 백엔드에 대고 PACKET 디스패처를 VM 없이 직접 호출 —
  TUR · REQUEST SENSE · INQUIRY · READ CAPACITY · READ TOC · READ(10) 응답 꼴과 UA 수명 (latch → ERR → INQUIRY 면제 →
  REQUEST SENSE 배수, §cd-ua).  로그 `[ATAPI-SELFTEST]`.

## L2 ATAPI 테스트의 백엔드 선택

새 L2 ATAPI 테스트는 **canonical cd_backend 하나 위에서만** 돈다: `cd_backend_iso` (`secondary_master = cd testcd:/TEST.ISO`).
image · empty · cue · optical 로 ATAPI 명령 테스트를 다시 돌리지 않는다 — 백엔드 contract 와 디스패처가 각각 단독 검증되므로
canonical 위 통과가 다른 백엔드에서의 통과를 보장한다.
