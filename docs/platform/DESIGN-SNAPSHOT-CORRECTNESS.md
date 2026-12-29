# Snapshot Correctness — 호스트 주소 분리

스냅샷은 **다른 VMM 실행(re-exec·재부팅) 사이에서도** load 되어야 한다.  VMM 이미지 베이스와
호스트 버퍼 주소는 실행마다 다르므로(ASLR · 할당 결과), 저장된 호스트 함수 포인터나 호스트
주소는 다음 실행에서 쓰레기다.  같은 실행 안의 round-trip(`snapshot_self_check`)만 통과해서는
안전하다고 볼 수 없다.

## 계약 (동결)

- **snapshot payload에 호스트 함수 포인터 / vtable / 호스트 할당 주소를 넣지 않는다.** 들어가면 버그다.
- **NULL-and-rebind가 표준 패턴이다.** 장치의 save_stream은 호스트 포인터 필드를 NULL로 비워
  내보내고(스택에 보관했다 직후 복원), load_stream은 NULL인 채 두고 들어가 호스트가 init/load
  콜백에서 현재 실행의 자료구조로 다시 바인딩한다.  예: VGA `vs.memory`/`vs.tile_updated`,
  input_router의 함수 포인터, SB16 `audio_handle`, OPL3(칩 덤프 대신 load 시 `OPL3_Reset`).
- **SMM `saved_hpa`**: `overlay_active == FALSE`면 0으로 마스킹해 저장한다.  `TRUE`(짧은 SMI 창)면
  그대로 저장 — 같은 세션 S3 경로는 안전하고, 그 창 안의 cross-run load는 알려진 한계로 load 때
  로그를 남긴다 (`src/guest/smm.c`).
- 실행마다 베이스가 다를 수 있다는 것이 전제다.  고정 베이스에 기대지 않는다.  (대안이던
  «베이스 delta fixup» 은 어느 필드가 포인터인지 추적해야 해 장치 추가마다 빠뜨릴 위험이 있어 쓰지 않는다.)

## 게스트 메모리 매핑 = page-source registry + extent record

게스트 페이지 매핑(`ept_shadow` 섹션)은 페이지마다 절대 호스트 주소를 저장하지 않고
**«GPA X부터 N페이지가 kind K 버퍼의 offset O에 매핑, perm P»** 라는 run 단위 record로 저장한다
(`src/tools/snapshot.c`).

- 호스트 버퍼 owner가 `ept_kind_register(tag, base, size)`로 현재 실행의 (base, size)를 등록한다
  (같은 tag 재등록 = 갱신).  save는 hpa → (kind, offset), load는 새 실행의 registry로
  (kind, offset) → hpa.
- 장치 TLV 스트림이 먼저 load되어 각 장치가 kind를 재등록한 뒤 extent가 적용되고, extent가 최종
  매핑의 정본이 된다 (장치별 replay가 빠뜨린 매핑도 덮어씀).

**Kind (`src/tools/snapshot.h` `EPT_KIND_*`):**

| tag | owner | base |
|---|---|---|
| `MAIN` | snapshot core (lazy) | `guest_mem_base` |
| `VGAR` | vga_device | VGA VRAM |
| `SBIO` | bios/init.c | SeaBIOS ROM 버퍼 |
| `VGSB` (`EPT_KIND_VBIOS`) | vga_device | VGA option ROM |
| `VHOL` | vga_device | VGA legacy 창의 0xFF hole 페이지 |
| `PRD0`.. (`ept_kind_pam_dram`) | i440fx | PAM DRAM 영역 |
| `UNMP` | 암묵 (등록 없음) | 매핑 없음 |

SMM은 자체 kind가 없다 — overlay가 0xA0000–0xBFFFF를 MAIN으로 remap할 뿐이다.  PAM ROM 매핑도
저장 시점 값이 MAIN/SBIO/VGSB 중 하나에 속한다.

**Record (28 byte, `ept_extent_t`):**
```
{ UINT32 page_count; UINT32 kind_tag; UINT64 gpa_start;
  UINT64 base_offset; UINT8 perm; UINT8 reserved[3]; }
```
run은 kind 변경 / perm 변경 / offset 불연속에서 끊긴다.

## `save_anchor_addr` (진단용)

헤더가 저장 시점의 anchor 함수(`validate_header`) 절대 주소를 기록한다.  load 시 현재 주소와 다르면
cross-run load라는 **serial 경고만** 남긴다 — reject 하지 않는다 (정합성은 위 registry가 보장).
0 = 필드가 없던 옛 파일 → 검사 생략.

## 관련 문서

- `../host/DESIGN-SNAPSHOT-UX.md` — UI / 사용자 흐름
- `src/tools/snapshot.h` 헤더 코멘트 — 엔진 API + on-disk layout
