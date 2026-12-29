#ifndef SCREENSHOT_H
#define SCREENSHOT_H

#include <efi.h>

/*
 * screenshot.h — Layer 1 메뉴 "Screen Capture" 액션의 백엔드.  설계는
 * docs/host/DESIGN-SCREENSHOT.md 참조.
 *
 * 단일 진입점.  ui_mode 를 보고 활성 surface (게스트 vs 하이퍼바이저) 를
 * 정한 뒤 그 surface 의 used_rect 를 PNG 로 encode 해 메타파티션
 * `\SCREENSHOT\` 에 저장한다.  파일명은 `SHOT###.PNG` (8.3) — 인덱스는
 * 갤로핑·이진 탐색으로 첫 missing slot 을 찾는다.
 *
 * 동기 호출.  PNG encode 가 ms 단위라 progress UX 없음.  성공·실패 모두
 * caller (Layer 1 menu / 변동 핫키 dispatcher) 가 토스트 / fatal modal 로
 * 사용자에게 알려야 한다.
 *
 * 부분 파일 잔존 금지: encode 또는 disk write 가 실패하면 path 가 가리키는
 * 파일이 존재하는 한 즉시 삭제 후 EFI_*_ERROR 반환.
 */

/* 캡처 결과 path 를 받을 버퍼 — `\SCREENSHOT\SHOT###.PNG` (8.3) 까지
 * 항상 들어가는 크기. */
#define SCREENSHOT_PATH_MAX 32

/*
 * Capture the active surface and save as PNG to the metadata partition.
 *
 * `out_path` (≥ SCREENSHOT_PATH_MAX) 는 성공 시 저장된 파일의 메타파티션
 * 절대경로를 받는다.  실패 시 빈 문자열.
 *
 * Return codes:
 *   EFI_SUCCESS         성공
 *   EFI_NOT_READY       메타파티션 미마운트
 *   EFI_OUT_OF_RESOURCES  PNG arena 부족 / encoder 실패
 *   EFI_VOLUME_FULL     SHOT000..SHOT999 모두 사용 중
 *   EFI_DEVICE_ERROR    meta_write_file 실패 (디스크 ENOSPC 포함)
 *   EFI_INVALID_PARAMETER  active surface 가 비어있음 (used_rect == 0)
 */
EFI_STATUS screenshot_capture(char *out_path, UINTN out_cap);

#endif /* SCREENSHOT_H */
