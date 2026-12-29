#ifndef UI_BOOT_H
#define UI_BOOT_H

#include <efi.h>

/*
 * ui_boot.h — Vintage POST screen.
 *
 * Pre-VM 부팅 단계 (UI_MODE_BOOT) 동안 hypervisor_surface 위에 1990s
 * Award/AMI BIOS POST 화면 스타일을 그린다.  헤더 (좌상단 로고 + 벤더
 * 텍스트 + 우상단 인증 마크 conditional) / 본문 (진행 메시지 누적 영역) /
 * 하단 슬롯 (DEL 힌트 + 빌드 ID) 의 3 영역.
 *
 * 본문 라인 수 21 (line 2..22).  넘치면 뒷 라인이 silent drop — 메시지
 * 빈도/카운트는 R2f 진입 시 검토.
 *
 * 색: CGA #07 light gray (0xAAAAAA) on black.  9x16 폰트 × 80x25 그리드.
 */

/* 화면 surface 초기화 — clear + used set + 본문 cursor reset + 하단
 * 슬롯 (DEL 힌트 + 빌드 ID) 그리기.  메타파티션 의존 없음 — ui_init
 * 시점 (메타 마운트 전) 에 호출 가능. */
void ui_boot_init(void);

/* 헤더 영역 (로고 + 타이틀 텍스트 + 인증 마크 conditional) 그리기.
 * 메타파티션이 마운트된 상태에서만 호출 — 로고 · 마크
 * (Boot ▶ POST Screen ▶ Settings 의 그림) 을 읽어 surface 위에 blit.  그림이
 * (none) 이거나 파일 누락이면 해당 슬롯 silent skip.  pre-VM / guest-running
 * 어느 쪽에서든 호출 가능 — 호출자가 마운트 보장만 하면 됨. */
void ui_boot_draw_chrome(void);

/* The host's volumes are known now: a logo / mark that lives on one of them (a file picked in Setup outside the
 * machine folder) could not be read when the header was drawn — it was never shown (2026-12-19).  Read and draw it;
 * the text does not move (its column does not depend on the logo).  Nothing to add = nothing drawn.  The caller
 * keeps the present worker out, as for ui_boot_draw_chrome. */
void ui_boot_late_pictures(void);

/* 다음 빈 본문 라인에 메시지를 그리고 cursor 를 다음 라인으로 이동.
 * surface dirty mark (해당 row 의 pixel band).  serial 로도 mirror. */
void ui_boot_log(const char *msg);

/* 본문 cursor 만 다음 라인으로 advance — 빈 줄로 영역 시각 분리할 때.   */
void ui_boot_log_blank(void);

/* 직전 ui_boot_log 가 그린 라인 끝에 ".... OK" / ".... FAIL" 점선 + status
 * append.  status 우측 정렬 (BOOT_BODY_MAX_COL 안쪽).  직전 log 가 없으면
 * no-op. */
void ui_boot_log_ok(void);
void ui_boot_log_fail(void);

/* OK/FAIL 대신 임의 결과 텍스트로 라인 마무리 — Award POST 식
 * "Detecting IDE Primary Master   ... IMG: C.IMG" 패턴.  status 우측 정렬은
 * log_ok 와 동일. */
void ui_boot_log_result(const char *result);

/* "label   ... " 까지만 그리고 status 자리는 비워둔 채 다음 라인으로
 * advance.  caller 가 ui_boot_last_row 로 row 인덱스를 잡아두고, 작업이
 * 끝나는 순간 ui_boot_log_ok_at / ui_boot_log_fail_at 로 그 row 끝에
 * "OK"/"FAIL" 만 stamp.  여러 작업이 병렬로 진행되어 완료 순서와 시각적
 * 라벨 순서가 다를 때 사용 (예: "Initializing Input Layer", "Initializing
 * Virtual Device Backends", "Scanning Host Disks" 세 줄을 미리 깔고 끝나는
 * 순서대로 OK 점등). */
void ui_boot_log_pending(const char *label);

/* 임의 row 끝에 "OK"/"FAIL" stamp — ui_boot_log_pending 가 미리 깐 라인
 * 짝.  status_col 은 BOOT_DOTS_COL+4 고정 (label 이 BOOT_DOTS_COL 안에
 * 들어간다고 가정 — pending 헬퍼와 같은 정렬 컨벤션). */
void ui_boot_log_ok_at(UINT32 row);
void ui_boot_log_fail_at(UINT32 row);

/* 직전 ui_boot_log 가 그린 본문 row 인덱스.  caller 가 in-place 갱신을
 * 위해 저장해 두는 용도 (ui_boot_log_at 와 짝). */
UINT32 ui_boot_last_row(void);

/* 본문 row 'row' 의 col 0..BOOT_BODY_MAX_COL 범위 픽셀을 검정으로 지운
 * 뒤 'msg' 를 그린다.  cursor 는 advance 하지 않음 — 같은 row 를 반복
 * 갱신할 때 쓴다 (예: Memory Test 의 progressive 카운터). */
void ui_boot_log_at(UINT32 row, const char *msg);

/* fb 가 활성된 경우 동기 합성/blit 한 번 트리거.  pre-VM / pre-WC 단계
 * 에서도 호출 가능 (fb backbuf 이미 잡혀 있으니 비교적 빠름).  fb 미준비
 * 면 no-op. */
void ui_boot_present(void);

/* 부팅 화면이 처음으로 화면에 실제 출력된 시점의 raw TSC.  첫 성공
 * present (fb.initialized) 에서 1회만 latch.  Setup Timeout dwell 이
 * "최소 N초 노출" 의미를 갖도록 init 경과 시간을 측정하기 위한 기준.
 * 아직 한 번도 present 되지 않았으면 0. */
UINT64 ui_boot_first_present_tsc(void);

/* POST 화면을 닫고 게스트 화면으로 핸드오프 — 이후 compositor 가 다시
 * 게스트 레이어를 합성한다 (Linux/KVM 엔트리에서 POST 체크리스트 완료 후
 * vcpu_session 직전에 호출). */
void ui_boot_done(void);

/* POST 화면이 현재 떠 있어야 하는가 — compositor 의 ui_layer() 가 조회해
 * POST 동안 LAYER_HYPERVISOR_ONLY 를 선택한다. */
BOOLEAN ui_boot_active(void);
/* Is this run's POST screen not drawn at all? (Manager · Setup-only · not Award style ·
 * a period-BIOS machine without «With a Period BIOS = Show») — ui_boot.c. */
BOOLEAN ui_boot_hidden(void);

/* §win-follow — the POST picture's size (640x350 · 720x400), FALSE when no POST is drawn. */
BOOLEAN ui_boot_size(UINT32 *w, UINT32 *h);

#endif /* UI_BOOT_H */
