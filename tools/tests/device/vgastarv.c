/* tools/tests/device/vgastarv.c — vgastart.c 를 S3(ViRGE/Trio64) 확장으로.
 * 몸통은 같고 «확장 잠금 해제» 와 «확장 비트가 어느 레지스터인가» 만 다르다
 * (S3 는 CR38/CR39 로 열고 CR69[4:0] 이 시작주소 비트 16~19).
 * vgamset.c ↔ vgamsetv.c 와 같은 래퍼 규약. */
#define VGASTART_S3 1
/* §distinct 기대값은 카드마다 «오라클로 잰» 값이다.  86Box 실측(2026-08-25):
 *   Trio64(s3_trio64_pci)  order 0 / distinct 63
 *   ViRGE/DX(virge_dx_pci) order 0 / distinct 63   — 우리 축도 둘 다 같은 값
 * Cirrus 는 29 다(vgastart.c 의 기본값).  지어낸 기준을 쓰면 영구 빨강이 되고,
 * 영구 빨강은 다음 진짜 회귀를 가린다. */
#define EXPECT_DUP 63u
#define TAG "[VGASTARV] "
#include "vgastart.c"
