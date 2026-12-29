/*
 * osa_snap_vga — VGA/SVGA 를 «아키텍처 레지스터 공간» 으로
 *
 * ★여기서 D1(«우리 페이로드가 스키마»)이 그대로는 성립하지 않았다.  OS Adapter
 * 의 기존 'VGA ' 페이로드는 vga_state_t 구조체 원본 덤프(~140 KB)라 — 아키텍처
 * 서술이 아니라 그쪽 C 구조체의 메모리 이미지다 — 86Box 가 만들어 낼 방법이
 * 원리적으로 없다.  그래서 포맷을 «레지스터 인덱스 공간 + DAC + VRAM» 으로
 * 다시 정의했다.  둘 다 이건 만들 수 있다: 86Box 는 svga->crtc[]/gdcreg[]/
 * seqregs[]/attrregs[]/vgapal[] 를 그대로 들고 있고, OS Adapter 는 디코드된
 * 필드를 갖고 있으니 인코드/디코드를 거치면 된다.
 * ★OS Adapter 쪽은 아직 옛 구조체 덤프다 — 같은 레이아웃으로 바꾸는 게 숙제.
 *
 * 로드 뒤에는 파생 상태(타이밍·렌더러 선택·팔레트 룩업)를 «옮기지 않고 다시
 * 유도한다»(설계 D4) — svga_recalctimings + 전체 리드로우.
 *
 * Cirrus 확장 레지스터는 대부분 이미 이 인덱스 공간 안에 있다(뱅크 = GR09/0A/0B,
 * 블리터 = GR20-3F, 확장 시퀀서 = SR07-1F).  인덱스 공간 밖인 것만 «카드 부록
 * 블록»(osa_vga_card_t)에 따로 싣는다 — 지금 실려 있는 것은 둘이다:
 *   · S3 하드웨어 커서 색   (CR4A/4B 3바이트 스택)
 *   · Cirrus hidden DAC     (3C6 매직 시퀀스 = gd54xx->ramdac.ctrl/.state)
 *   · S3 2D 엔진 레지스터 파일 (8514/A, 0x4AE8 + 0x82E8-0xE2E8) — v4 에서 추가
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include <86box/86box.h>
#include <86box/device.h>
#include <86box/video.h>
#include <86box/mem.h>
#include <86box/io.h>
#include <86box/timer.h>
#include <86box/vid_svga.h>
#include <86box/osa_snap.h>

#pragma pack(push, 1)
typedef struct {
    uint32_t vram_size;    /* 바이트 — 로드 시 현재 카드와 일치해야 한다 */
    uint8_t  misc_output;  /* 3C2 */
    uint8_t  vga_enabled;  /* 3C3 */
    uint8_t  dac_mask;     /* 3C6 pixel mask */
    uint8_t  dac_status;   /* 3C7 읽기 상태 */
    uint8_t  dac_addr;     /* 현재 팔레트 인덱스 */
    uint8_t  dac_pos;      /* 서브 인덱스 0..2 */
    uint8_t  attrff;       /* 3C0 주소/데이터 플립플롭 */
    uint8_t  attr_palette_enable;
    uint8_t  attraddr;
    uint8_t  crtcreg;      /* 3D4 인덱스 래치 */
    uint8_t  gdcaddr;      /* 3CE */
    uint8_t  seqaddr;      /* 3C4 */
    uint8_t  hidden_dac;       /* ★사장(死藏) — 항상 0.  v2 때 자리만 잡고 save/load
                                * 어느 쪽도 채운 적이 없다.  진짜 Cirrus hidden DAC 은
                                * 부록 블록의 cl_hidden_dac 이다.  헤더 크기를 고정으로
                                * 읽는 코드가 있어 필드는 남겨 둔다 */
    uint8_t  hidden_dac_state; /* ★사장 — 위와 같다 */
    /* ★vga_enabled 가 «진짜 상태» 인가 (M4-b, 2026-08-08).
     *
     * 포트 0x3C3(Video Subsystem Enable)을 86Box 에서 모델링하는 카드는
     * `vid_vga.c`(순정 IBM VGA) **하나뿐**이다 — Cirrus·S3 는 `svga->vga_enabled`
     * 를 한 번도 안 쓰므로 calloc 의 0 이 그대로 남고, 86Box 의 표시 경로도
     * 그 필드를 안 본다(`vid_svga.c` 에 참조가 없다).  즉 그 0 은 «꺼져 있다» 가
     * 아니라 «이 카드는 그 레지스터가 없다» 다.
     *
     * 그런데 OS Adapter 는 그 값을 화면 게이트로 쓴다(vga_display_off).  0 을 그대로
     * 실어 보내면 받는 쪽 화면이 통째로 꺼진다 — 실측으로 정확히 그랬다(교차 로드
     * 뒤 텍스트 렌더러가 매 프레임 skip, 표면이 720x1 로 굳음).
     *
     * ∴ 값 옆에 **유효 비트**를 따로 둔다.  0 이 합법값이라 «0 = 없음» 센티넬을
     * 못 쓰는 것은 D4d(PC 스피커 래치)와 같은 사정이다.  받는 쪽은 유효 비트가
     * 0 이면 자기 값을 유지한다. */
    uint8_t  vga_enabled_valid;
    uint8_t  reserved[1];

    uint8_t crtc[256];
    uint8_t gdc[256];
    uint8_t seq[256];
    uint8_t attr[32];
    uint8_t egapal[16];
    uint8_t pal[256 * 3];  /* DAC 팔레트 r,g,b */
} osa_vga_hdr_t;
#pragma pack(pop)

_Static_assert(sizeof(osa_vga_hdr_t) == 20 + 256 * 3 + 32 + 16 + 768,
               "VGA header layout drift");

/* ── 카드 숨은 상태 «부록» 블록 (payload v3) ──────────────────────────────
 * 인덱스 공간(CRTC/SEQ/GDC/ATTR/DAC) 어디에도 없는 카드 상태의 자리.  헤더가
 * 아니라 ★VRAM 스트림 뒤★ 에 붙인다 — 그래야 이 블록이 없는 v2 파일이 그대로
 * 읽히고(그 경우 카드 상태를 안 건드린다), 나중에 자리를 더 늘려도 앞쪽
 * 오프셋이 안 흔들린다.  존재 판정은 «TLV 에 남은 바이트 + 매직» 으로 한다.
 *
 * ★«어느 카드가 썼나» 를 값이 0 인지로 추측하지 않는다 — 0 은 S3 커서 색으로도
 *   Cirrus hidden DAC 으로도 합법값이다(콜드부팅 직후가 바로 0).  카드마다
 *   present 플래그를 따로 둔다.
 *
 * ★자리를 늘릴 때의 규약: 필드는 **끝에만 덧붙인다**, 그리고 `size` 를 키운다.
 *   블록이 TLV 맨 끝이라 옛 리더는 앞쪽 `size` 만큼만 읽으면 되고, 새 리더는
 *   짧은 블록을 읽고 못 받은 자리를 0(= present 0 = «안 실렸다»)으로 둔다. */
#define OSA_VGA_CARD_MAGIC 0x44524356u /* 'VCRD' */

#pragma pack(push, 1)
typedef struct {
    uint32_t magic;
    uint16_t size;                 /* 이 블록 전체 바이트 (= 쓴 쪽의 sizeof) */
    uint8_t  s3_present;           /* 저장 시점 카드가 S3 계열이었나 */
    uint8_t  cl_present;           /* 저장 시점 카드가 Cirrus GD54xx 였나 */

    uint32_t s3_hwc_fg_col;        /* CR4A 3바이트 스택이 쌓아 올린 값 */
    uint32_t s3_hwc_bg_col;        /* CR4B 쪽 */
    uint8_t  s3_hwc_col_stack_pos; /* 그 스택의 다음 쓰기 위치 (0..2) */

    uint8_t  cl_hidden_dac;        /* 3C6 매직 시퀀스가 여는 hidden ctrl.
                                    * bit7 이 고컬러 전체를 여닫는다 */
    uint8_t  cl_hidden_dac_state;  /* 그 시퀀스 카운터 0..4 */
    uint8_t  reserved[5];

    /* ── 여기부터 v4 (2026-08-09).  위 «끝에만 덧붙인다» 규약대로 붙였다. ──
     * S3 레거시 8514/A 그리기 엔진의 레지스터 파일.  40 개 레지스터가 통째로
     * 인덱스 공간 밖이라 재생이 못 살린다 — 지금까지 이 부록에 실린 둘보다
     * 훨씬 큰, 그리고 카드가 실제로 매 blit 마다 읽는 상태다.
     * 자세한 필드 대응은 osa_snap.h 의 osa_s3_accel_t. */
    uint8_t        s3_accel_present;  /* 저장 시점 카드가 이 엔진을 갖고 있었나 */
    osa_s3_accel_t s3_accel;

    /* ── 여기부터 v5 (2026-08-09).  ViRGE — 위 8514/A 파일과 같은 부류의
     * «인덱스 공간 밖» 이지만 **다른 유닛**이다.  ViRGE 는 0x*2E8 을 아예
     * 모델링하지 않고 MMIO 에 스트림 프로세서와 S3D 블리터를 둔다.  자세한
     * 것은 osa_snap.h §ViRGE. */
    uint8_t                s3_virge_present;    /* 스트림 + S3D 2D 를 실었나  */
    uint8_t                s3_virge_ext_valid;  /* 선/폴리곤 워커까지 실었나  */
    osa_s3_virge_streams_t s3_virge_streams;
    osa_s3_virge_s3d_t     s3_virge_s3d;
    osa_s3_virge_s3d_ext_t s3_virge_s3d_ext;
} osa_vga_card_t;
#pragma pack(pop)

_Static_assert(sizeof(osa_s3_accel_t) == OSA_S3_ACCEL_BYTES,
               "S3 accel exchange block layout drift");
_Static_assert(sizeof(osa_s3_virge_streams_t) == OSA_S3_VIRGE_STREAMS_BYTES,
               "ViRGE streams exchange block layout drift");
_Static_assert(sizeof(osa_s3_virge_s3d_t) == OSA_S3_VIRGE_S3D_BYTES,
               "ViRGE S3D exchange block layout drift");
_Static_assert(sizeof(osa_s3_virge_s3d_ext_t) == OSA_S3_VIRGE_S3D_EXT_BYTES,
               "ViRGE S3D line/poly block layout drift");
_Static_assert(sizeof(osa_vga_card_t) == 24 + 1 + OSA_S3_ACCEL_BYTES + 2 + OSA_S3_VIRGE_STREAMS_BYTES + OSA_S3_VIRGE_S3D_BYTES + OSA_S3_VIRGE_S3D_EXT_BYTES,
               "VGA card block layout drift");

/* 우리가 계측용으로 이미 쓰고 있는 접근자 (vid_svga.c). */
extern svga_t *svga_get_pri(void);

/* 카드 후보를 차례로 물어본다.  각 접근자가 «내가 그 카드인가» 를 스스로
 * 판별하므로(svga->hwcursor_draw 비교) 여기서는 카드 종류를 몰라도 된다. */
static void
osa_vga_card_capture(svga_t *svga, osa_vga_card_t *c)
{
    memset(c, 0, sizeof(*c));
    c->magic = OSA_VGA_CARD_MAGIC;
    c->size  = (uint16_t) sizeof(*c);

    uint32_t fg  = 0;
    uint32_t bg  = 0;
    uint8_t  pos = 0;
    if (osa_s3_hwc_col_get(svga, &fg, &bg, &pos) || osa_s3_virge_hwc_col_get(svga, &fg, &bg, &pos)) {
        c->s3_present           = 1;
        c->s3_hwc_fg_col        = fg;
        c->s3_hwc_bg_col        = bg;
        c->s3_hwc_col_stack_pos = pos;
    }

    uint8_t ctrl  = 0;
    uint8_t state = 0;
    if (osa_cl_hidden_dac_get(svga, &ctrl, &state)) {
        c->cl_present          = 1;
        c->cl_hidden_dac       = ctrl;
        c->cl_hidden_dac_state = state;
    }

    if (osa_s3_accel_get(svga, &c->s3_accel))
        c->s3_accel_present = 1;

    /* ViRGE 는 위 8514/A 파일이 아니라 자기 MMIO 두 유닛을 답한다.  선/폴리곤
     * 워커는 이 축만 모델링하므로 유효비트를 따로 세운다 — 상대 축이 그걸
     * 안 실었을 때 «0 이 정답» 인지 «못 받았다» 인지 가르는 것은 이 비트뿐이다. */
    if (osa_s3_virge_2d_get(svga, &c->s3_virge_streams, &c->s3_virge_s3d,
                            &c->s3_virge_s3d_ext)) {
        c->s3_virge_present   = 1;
        c->s3_virge_ext_valid = 1;
    }
}

static void
osa_vga_card_apply(svga_t *svga, const osa_vga_card_t *c)
{
    if (getenv("OSA_SNAP_VGA_NOCARD")) {
        pclog("[osa_snap] ★ VGA: OSA_SNAP_VGA_NOCARD=1 — 카드 숨은 상태 복원을 "
              "건너뛴다 (음성 대조용)\n");
        return;
    }

    if (c->s3_present && !osa_s3_hwc_col_set(svga, c->s3_hwc_fg_col, c->s3_hwc_bg_col, c->s3_hwc_col_stack_pos) && !osa_s3_virge_hwc_col_set(svga, c->s3_hwc_fg_col, c->s3_hwc_bg_col, c->s3_hwc_col_stack_pos))
        pclog("[osa_snap] ★ VGA: 저장은 S3 커서 색을 실었는데 지금 카드가 S3 가 "
              "아니다 — 같은 카드 설정으로 띄워라\n");

    if (c->cl_present && !osa_cl_hidden_dac_set(svga, c->cl_hidden_dac, c->cl_hidden_dac_state))
        pclog("[osa_snap] ★ VGA: 저장은 Cirrus hidden DAC 을 실었는데 지금 카드가 "
              "Cirrus 가 아니다 — 같은 카드 설정으로 띄워라\n");
    if (c->cl_present)
        (void) osa_cl_blt_from_gr(svga, svga->gdcreg);   /* 블리터 필드 = 복원된 GR (시작은 안 시킨다) */

    /* ★ViRGE 는 «앞» 이다 — Cirrus hidden DAC 과 같은 이유이고, S3 2D 파일과는
     * 반대 이유다.  s3_virge_recalctimings() 가 스트림 레지스터를 **읽어서**
     * 주사 시작 주소·hdisp·dispend·overlay 를 만든다(그 함수는 streams 도 s3d
     * 도 쓰지 않는다 — 확인함).  뒤에 두면 그 프레임의 지오메트리가 로드 전
     * 머신의 스트림으로 만들어진다. */
    if (c->s3_virge_present &&
        !osa_s3_virge_2d_set(svga, &c->s3_virge_streams, &c->s3_virge_s3d,
                             c->s3_virge_ext_valid ? &c->s3_virge_s3d_ext : NULL))
        pclog("[osa_snap] ★ VGA: 저장은 ViRGE 스트림/S3D 를 실었는데 지금 카드가 "
              "ViRGE 가 아니다 — 같은 카드 설정으로 띄워라\n");
    else if (c->s3_virge_present && !c->s3_virge_ext_valid)
        pclog("[osa_snap] VGA: ViRGE 선/폴리곤 워커는 안 실렸다 (쓴 축이 그 명령을 "
              "모델링하지 않는다) — 0 으로 철거했다\n");
}

/* 부록의 «늦은» 절반 — svga_recalctimings() **뒤**에 넣어야 하는 것.
 *
 * ★순서 규칙이 상태마다 반대라서 한 자리에 다 못 넣는다:
 *   · recalctimings 가 **읽는** 상태(Cirrus hidden DAC) → 그 앞에서 (위 함수)
 *   · recalctimings 가 **쓰는** 상태(S3 2D 레지스터)    → 그 뒤에서 (여기)
 *
 * 실측 2026-08-09: `s3_recalctimings()` 는 비-enhanced(순정 VGA) 모드에서
 * `accel.multifunc[0xd] = multifunc[0xe] = 0` 을 때린다(vid_s3.c, "In
 * non-enhanced/IBM VGA modes, reset the misc index registers").  그래서 텍스트
 * 모드에서 잡은 스냅샷은 두 레지스터를 제대로 싣고도 로드 뒤엔 0 이 됐다 —
 * s3snap 프로브가 0x8C/0xC1 을 저장하고 0/0 으로 깨어났다.
 *
 * 그 재유도는 게스트가 한 모드셋이 아니라 **로드가 만든 인공물**이다.  저장된
 * 머신은 그 사이 모드셋을 한 적이 없으니 저장된 값이 이긴다. */
static void
osa_vga_card_apply_late(svga_t *svga, const osa_vga_card_t *c)
{
    /* ★음성 대조는 여기도 걸려야 한다.  안 그러면 «복원을 끄는» 노브가 절반만
     * 꺼서 게이트가 실패할 수 없게 된다 — 실측으로 정확히 그랬다(2026-08-09,
     * NOCARD=1 인데 s3snap 이 PASS). */
    if (getenv("OSA_SNAP_VGA_NOCARD"))
        return;

    if (c->s3_accel_present && !osa_s3_accel_set(svga, &c->s3_accel))
        pclog("[osa_snap] ★ VGA: 저장은 S3 2D 엔진 레지스터 파일을 실었는데 지금 "
              "카드가 그 엔진이 없다 — 같은 카드 설정으로 띄워라\n");
}

/* ── ★임시 계측 (2026-08-08) ────────────────────────────────────────────
 * 「레지스터 파일은 복원되는데 그 파일에서 *_out() 이 유도해 두는 디코드
 * 섀도가 하나도 다시 유도되지 않는다」는 가설을 재기 위한 것.  save 시점과
 * load 직전/직후의 같은 값을 찍어 두면, 「save 와 다른데 load 뒤에도 안 바뀐
 * 필드」= 안 복원되는 파생 상태다.  측정이 끝나면 걷어낸다. */
static int
osa_vga_diag(svga_t *svga, const char *when)
{
    int palmiss = 0;
    for (int i = 0; i < 256; i++) {
        uint32_t want = (svga->ramdac_type == RAMDAC_8BIT)
            ? makecol32(svga->vgapal[i].r, svga->vgapal[i].g, svga->vgapal[i].b)
            : makecol32(video_6to8[svga->vgapal[i].r & 0x3f],
                        video_6to8[svga->vgapal[i].g & 0x3f],
                        video_6to8[svga->vgapal[i].b & 0x3f]);
        if (svga->pallook[i] != want)
            palmiss++;
    }
    osa_vga_card_t card;
    osa_vga_card_capture(svga, &card);

    pclog("[osa_snap] VGAdiag %-9s s3hwc=%u fg=%06x bg=%06x pos=%u | "
          "clhdac=%u ctrl=%02x state=%u\n",
          when, card.s3_present, card.s3_hwc_fg_col, card.s3_hwc_bg_col,
          card.s3_hwc_col_stack_pos, card.cl_present, card.cl_hidden_dac,
          card.cl_hidden_dac_state);

    pclog("[osa_snap] VGAdiag %-9s pallook_miss=%3d/256 bpp=%2u chain4=%02x "
          "ch2w=%u ch2r=%u wmode=%u rmode=%u bankmask=%04x wmask=%02x pmask=%02x "
          "rbank=%08x wbank=%08x fast=%u csa=%05x csb=%05x fdword=%d "
          "hwc.ena=%d hwc.addr=%06x hwc.x=%d hwc.y=%d ilace=%u rowoff=%d "
          "hdisp=%d dispend=%d malatch=%08x scrblank=%02x cmp=%02x nocare=%02x "
          "rplane=%u vclk=%d\n",
          when, palmiss, svga->bpp, svga->chain4, svga->chain2_write,
          svga->chain2_read, svga->writemode, svga->readmode, svga->banked_mask,
          svga->writemask, svga->plane_mask, svga->read_bank, svga->write_bank,
          svga->fast, svga->charseta, svga->charsetb, svga->force_dword_mode,
          svga->hwcursor.ena, svga->hwcursor.addr, svga->hwcursor.x,
          svga->hwcursor.y, svga->interlace, svga->rowoffset, svga->hdisp,
          svga->dispend, svga->memaddr_latch, svga->scrblank,
          svga->colourcompare, svga->colournocare, svga->readplane,
          svga->vidclock);

    return palmiss;   /* §replay-gate 가 읽는다 */
}

/* ── 로드: 레지스터 파일을 «게스트가 쓴 것과 같은 포트 쓰기» 로 흘려보낸다 ──
 *
 * ★2026-08-08 실측한 결함.  memcpy 로 crtc[]/seqregs[]/gdcreg[]/vgapal[] 를
 * 되돌려 놓아도, 그 레지스터에서 *_out() 이 «쓰는 순간에» 유도해 둔 디코드
 * 섀도는 하나도 안 따라온다.  svga_recalctimings() 는 타이밍과 렌더러 선택만
 * 다시 만들 뿐 그 섀도를 안 건드린다.  그래서 로드 뒤 상태는 이렇게 갈린다:
 *
 *   SR04 = 0e   (레지스터는 정확히 복원)  ↔  svga->chain4 = 0   (콜드부팅은 8)
 *   vgapal[] 복원                        ↔  svga->pallook[] 은 DOS 텍스트 팔레트
 *
 * 화면에 나오는 것이 정확히 사용자 보고다 — 색이 왜곡되고(팔레트 룩업이 옛것),
 * 게스트의 그리기가 엉뚱한 VRAM 주소로 가서(뱅킹이 옛것) 프레임이 안 나아간다.
 * 같은 부류로 svga->bpp(CR67) · s3->ma_ext · s3->bank · write/read_bank ·
 * writemode/readmode · banked_mask · plane_mask · hwcursor.* · 메모리 매핑
 * (s3_updatemapping/svga_recalcmapping) 이 전부 걸려 있다.
 *
 * ∴ 유도식을 여기에 한 벌 더 적지 않는다 — 그러면 두 벌이 조용히 갈린다.
 *   대신 «그 값을 원래 만들어 낸 코드»(카드의 out 핸들러)를 다시 태운다.
 *   카드가 Cirrus 든 Trio64 든 ViRGE 든 그대로 성립한다.
 *
 * 순서는 게스트/VBIOS 가 모드를 세우는 순서 그대로: MISC → SEQ → GDC → CRTC →
 * DAC → ATTR.  단, 재생 전에 이미 memcpy 로 «최종 레지스터 파일» 이 깔려 있어
 * 핸들러가 다른 인덱스를 교차 참조해도 옳은 값을 본다.
 *
 * ★재생 못 하는 것: CR4A/4B 는 쓰기마다 내부 포인터가 도는 3바이트 스택이라
 *   (하드웨어 커서 전/배경색) 재생이 항등이 아니다.  그래서 여기서는 건너뛰고,
 *   그 포인터(s3->hwc_col_stack_pos)와 색 자체는 인덱스 공간 밖의 숨은 상태로
 *   보아 ★카드 부록 블록(osa_vga_card_t)★ 에 값 그대로 싣는다.
 */
/* §replay-direct — 재생은 **카드 핸들러로 바로** 간다, I/O 버스(outb)로 가지 않는다.
 *
 * 재생은 게스트의 버스 사이클이 아니라 «장치 상태 복원» 이다.  그런데 카드가 지금
 * 그 포트를 디코드하고 있는지는 그 자체가 **복원 대상 상태**이고, 그것을 되돌리는
 * 것은 다른 모듈('PCI ' 컨피그 공간)의 일이다.  그래서 재생을 버스에 태우면
 * «모듈 로드 순서» 에 의존하게 되고, 그 의존은 카드에 따라 보이기도 안 보이기도
 * 한다 — 정확히 그 함정을 밟았다.
 *
 * 실측 (2026-08-17, experiments/dosrepro-trio64.ini, 부팅 자동 로드):
 *   · PCI S3 는 `s3_reset()` → `s3_disable_handlers()` → `s3_io_remove(s3)` 로
 *     **하드 리셋 때 레거시 VGA 포트를 통째로 놓는다**.  게스트의 PCI 열거가
 *     COMMAND 를 쓸 때까지(= `s3_io_set`) 카드는 0x3C0-0x3DF 를 안 갖는다.
 *   · 부팅 자동 로드는 게스트 명령 0 개인 그 창 안에서 일어나고, 'VGA ' 모듈은
 *     스트림에서 'PCI ' 보다 **앞**이다.  ⇒ 재생의 outb() 약 600 회가 전부
 *     아무 데도 안 갔다 (탐침: `outb(0x3c4,0x1e)` 뒤 seqaddr 이 안 변함).
 *     post-replay 파생값이 calloc 0 그대로: pallook 256/256 miss · ch2w/ch2r 0 ·
 *     bankmask 0000 · wmask/pmask 00 · csa/csb 0.
 *   · Cirrus 는 `gd54xx_reset()` 이 remove 직후 **다시 sethandler** 를 불러 포트를
 *     계속 쥐고 있다.  그래서 같은 재생이 거기서는 멀쩡히 돌았고, 결함은 S3
 *     에서만 보였다.
 *
 * 덤으로: outb() 는 그 포트에 등록된 **모든** 핸들러에 뿌린다.  복원은 자기가
 * 복원하는 장치만 건드려야 한다. */
static void
osa_vga_rout(svga_t *svga, uint16_t port, uint8_t val)
{
    if (svga->video_out != NULL)
        svga->video_out(port, val, svga->priv);
    else {
        static int warned = 0;
        if (!warned) {
            warned = 1;
            pclog("[osa_snap] ★ VGA: 카드가 video_out 을 안 노출한다 — 재생을 I/O "
                  "버스로 보낸다.  그 카드가 지금 포트를 디코드하지 않으면 재생은 "
                  "조용히 아무 일도 안 한다 (§replay-direct)\n");
        }
        outb(port, val);
    }
}

static void
osa_vga_replay(svga_t *svga, const osa_vga_hdr_t *h)
{
    if (getenv("OSA_SNAP_VGA_NOREPLAY")) {
        pclog("[osa_snap] ★ VGA: OSA_SNAP_VGA_NOREPLAY=1 — 디코드 섀도 재생을 "
              "건너뛴다 (음성 대조용)\n");
        return;
    }

    /* 확장 레지스터 잠금을 임시로 연다.  잠긴 채로는 S3 의 CR20-3F/CR40+ 쓰기가
     * 핸들러 진입 전에 return 되어 부수효과(뱅크·ma_ext)가 안 산다.  게이트가
     * 읽는 것은 배열이므로 배열에 직접 넣는다 — 진짜 값은 맨 끝에 되돌린다. */
    const uint8_t real_cr11 = h->crtc[0x11];
    const uint8_t real_cr38 = h->crtc[0x38];
    const uint8_t real_cr39 = h->crtc[0x39];
    const uint8_t real_sr08 = h->seq[0x08];
    svga->crtc[0x11] = real_cr11 & 0x7f;   /* CRTC 0-7 쓰기보호 해제 */
    svga->crtc[0x38] = 0x48;               /* S3 CR20-3F 잠금 해제 */
    svga->crtc[0x39] = 0xa5;               /* S3 CR40+ / CR36 잠금 해제 */
    svga->seqregs[0x08] = 0x06;            /* S3 확장 SEQ 잠금 해제 */

    /* CRTC 는 miscout bit0 이 컬러/모노 포트 쌍을 고른다.  아직 miscout 을 안
     * 썼으므로 페이로드 값으로 고른다. */
    const uint16_t crtc_idx = (h->misc_output & 1) ? 0x3d4 : 0x3b4;
    const uint16_t crtc_dat = crtc_idx + 1;

    osa_vga_rout(svga, 0x3c2, h->misc_output);

    /* ★SEQ·GDC 는 0x0F 까지만 재생한다.  svga_out 이 인덱스를 `& 0xf` 로 접기
     * 때문에(seqregs[seqaddr & 0xf] / gdcreg[gdcaddr & 15]) 0x10 이상을 재생하면
     * 하위 16개를 **덮어쓴다** — 실측으로 GR37/GR38 값이 GR07/GR08 자리에 들어가
     * colournocare 와 fast 가 틀어졌다.  그리고 Cirrus 에서는 더 나쁘다: GR20-3F
     * 가 블리터 레지스터라 재생이 진짜 BitBLT 를 시작시킨다.
     * 0x10 이상의 확장 레지스터는 배열 memcpy 로 이미 제자리에 있고, 그로부터
     * 나오는 파생값은 클록/타이밍뿐이라 svga_recalctimings() 가 만든다. */
    for (int i = 0; i <= 0x0f; i++) {
        if (i == 0x08)
            continue;                      /* 잠금 — 맨 끝에 */
        osa_vga_rout(svga, 0x3c4, (uint8_t) i);
        osa_vga_rout(svga, 0x3c5, h->seq[i]);
    }

    for (int i = 0; i <= 0x0f; i++) {
        osa_vga_rout(svga, 0x3ce, (uint8_t) i);
        osa_vga_rout(svga, 0x3cf, h->gdc[i]);
    }

    /* CRTC 는 두 번 돈다.  한 인덱스의 부수효과가 다른 인덱스의 «지금 값» 에
     * 의존하는 자리가 있어서다 — 예로 CR46-4F(하드웨어 커서 좌표)는 CR67 이
     * 만든 svga->bpp 로 x 를 스케일하는데, 인덱스 오름차순 1회로는 CR67 이
     * 아직 옛 값이다.  2회차에는 모든 인덱스가 최종값이라 고정점이 된다. */
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i <= 0x6f; i++) {
            if (i == 0x11 || i == 0x38 || i == 0x39)
                continue;                  /* 잠금 — 맨 끝에 */
            if (i == 0x4a || i == 0x4b)
                continue;                  /* 3바이트 색 스택 — 재생 비항등 */
            osa_vga_rout(svga, crtc_idx, (uint8_t) i);
            osa_vga_rout(svga, crtc_dat, h->crtc[i]);
        }
    }

    /* DAC: 인덱스를 0 으로 놓고 768 바이트를 흘리면 vgapal[] 과 pallook[] 이
     * 같은 코드로 다시 만들어진다. */
    osa_vga_rout(svga, 0x3c6, h->dac_mask);
    osa_vga_rout(svga, 0x3c8, 0x00);
    for (int i = 0; i < 256 * 3; i++)
        osa_vga_rout(svga, 0x3c9, h->pal[i]);

    /* ATTR: 0x3C0 은 인덱스/데이터가 한 포트에서 플립플롭으로 갈린다.  재생
     * 전에 플립플롭을 인덱스 쪽으로 놓고, 마지막에 인덱스 + 팔레트 인에이블
     * 비트(0x20)를 저장 시점 값으로 돌려놓는다. */
    svga->attrff = 0;
    for (int i = 0; i <= 0x14; i++) {
        osa_vga_rout(svga, 0x3c0, (uint8_t) i);
        osa_vga_rout(svga, 0x3c0, h->attr[i]);
    }
    osa_vga_rout(svga, 0x3c0, (uint8_t) ((h->attraddr & 0x1f) | (h->attr_palette_enable & 0x20)));

    /* 잠금 레지스터를 진짜 값으로 — 이 쓰기 자체도 핸들러를 탄다. */
    osa_vga_rout(svga, crtc_idx, 0x11); osa_vga_rout(svga, crtc_dat, real_cr11);
    osa_vga_rout(svga, crtc_idx, 0x38); osa_vga_rout(svga, crtc_dat, real_cr38);
    osa_vga_rout(svga, crtc_idx, 0x39); osa_vga_rout(svga, crtc_dat, real_cr39);
    osa_vga_rout(svga, 0x3c4, 0x08);    osa_vga_rout(svga, 0x3c5, real_sr08);

    /* 핸들러가 값을 마스킹해 넣는 자리가 있다(SR08 &0x0f, SR09/0A &0x80 …).
     * 레지스터 파일 자체는 저장한 바이트와 정확히 같아야 왕복 게이트가 성립하므로
     * 재생이 끝난 뒤 배열을 다시 덮는다.  디코드 섀도는 위 재생이 이미 만들었다. */
    memcpy(svga->crtc, h->crtc, sizeof(h->crtc));
    memcpy(svga->gdcreg, h->gdc, sizeof(h->gdc));
    memcpy(svga->seqregs, h->seq, sizeof(h->seq));
    memcpy(svga->attrregs, h->attr, sizeof(h->attr));
    memcpy(svga->egapal, h->egapal, sizeof(h->egapal));

    /* 인덱스 래치·DAC 서브인덱스도 재생이 옮겨 놓았다 — 저장 시점으로. */
    svga->attrff              = h->attrff;
    svga->attraddr            = h->attraddr;
    svga->attr_palette_enable = h->attr_palette_enable;
    svga->crtcreg             = h->crtcreg;
    svga->gdcaddr             = h->gdcaddr;
    svga->seqaddr             = h->seqaddr;
    svga->dac_mask            = h->dac_mask;
    svga->dac_addr            = h->dac_addr;
    svga->dac_pos             = h->dac_pos;
    svga->dac_status          = h->dac_status;
    svga->miscout             = h->misc_output;
    svga->vga_enabled         = h->vga_enabled;
}

static int
osa_vga_save_stream(FILE *f)
{
    svga_t *svga = svga_get_pri();
    if (!svga || !svga->vram) {
        pclog("[osa_snap] ★ VGA: primary SVGA 가 없다 — 건너뛴다\n");
        return 0;
    }

    osa_vga_hdr_t h;
    memset(&h, 0, sizeof(h));

    h.vram_size           = svga->vram_max;
    h.misc_output         = svga->miscout;
    h.vga_enabled         = (uint8_t) (svga->vga_enabled != 0);
    /* 이 오라클의 고정 세트(Cirrus GD5446 · S3 ViRGE/Trio64) 는 0x3C3 을 모델링하지
     * 않는다 — `vid_vga.c` 만 그 필드를 쓴다.  그래서 여기서 유효를 못 세운다.
     * 순정 VGA 카드를 싣는 실험이 생기면 그 카드가 세우게 하면 된다(카드 파일이
     * 스스로 답하는 VCRD 접근자와 같은 형태). */
    h.vga_enabled_valid   = 0;
    h.dac_mask            = svga->dac_mask;
    h.dac_status          = svga->dac_status;
    h.dac_addr            = (uint8_t) svga->dac_addr;
    h.dac_pos             = (uint8_t) svga->dac_pos;
    h.attrff              = svga->attrff;
    h.attr_palette_enable = svga->attr_palette_enable;
    h.attraddr            = svga->attraddr;
    h.crtcreg             = svga->crtcreg;
    h.gdcaddr             = svga->gdcaddr;
    h.seqaddr             = svga->seqaddr;

    memcpy(h.crtc, svga->crtc, sizeof(h.crtc));
    memcpy(h.gdc, svga->gdcreg, sizeof(h.gdc));
    (void) osa_cl_blt_to_gr(svga, h.gdc);                /* MMIO 로 쓴 블리터 값은 gdcreg 에 안 남는다 */
    memcpy(h.seq, svga->seqregs, sizeof(h.seq));
    memcpy(h.attr, svga->attrregs, sizeof(h.attr));
    memcpy(h.egapal, svga->egapal, sizeof(h.egapal));
    for (int i = 0; i < 256; i++) {
        h.pal[i * 3 + 0] = svga->vgapal[i].r;
        h.pal[i * 3 + 1] = svga->vgapal[i].g;
        h.pal[i * 3 + 2] = svga->vgapal[i].b;
    }

    osa_vga_diag(svga, "save");

    if (fwrite(&h, 1, sizeof(h), f) != sizeof(h))
        return -1;

    /* VRAM 은 게스트 RAM 과 같은 페이지 RLE.  대부분 0 이라 디스크에서 접힌다. */
    uint64_t n = svga->vram_max & ~(uint64_t) (OSA_SNAP_PAGE_SIZE - 1);
    if (osa_snap_write_pages_rle(f, svga->vram, n) != 0)
        return -1;

    /* 부록: 인덱스 공간 밖의 카드 상태. */
    osa_vga_card_t card;
    osa_vga_card_capture(svga, &card);
    if (fwrite(&card, 1, sizeof(card), f) != sizeof(card))
        return -1;
    return 0;
}

static int
osa_vga_load_stream(FILE *f, uint32_t size)
{
    svga_t *svga = svga_get_pri();
    if (!svga || !svga->vram) {
        pclog("[osa_snap] ★ VGA: primary SVGA 가 없다 — 로드를 건너뛴다\n");
        return 0;
    }
    if (size < sizeof(osa_vga_hdr_t) + 8u)
        return -1;

    osa_vga_diag(svga, "load-pre");

    const long p0 = ftell(f);

    osa_vga_hdr_t h;
    if (fread(&h, 1, sizeof(h), f) != sizeof(h))
        return -1;

    if (h.vram_size != svga->vram_max) {
        pclog("[osa_snap] ★ VGA: VRAM %u != %u — 같은 카드 설정으로 띄워라\n",
              h.vram_size, svga->vram_max);
        return -1;
    }

    svga->miscout             = h.misc_output;
    if (h.vga_enabled_valid)
        svga->vga_enabled = h.vga_enabled;   /* 유효할 때만 — 위 필드 주석 참조 */
    svga->dac_mask            = h.dac_mask;
    svga->dac_status          = h.dac_status;
    svga->dac_addr            = h.dac_addr;
    svga->dac_pos             = h.dac_pos;
    svga->attrff              = h.attrff;
    svga->attr_palette_enable = h.attr_palette_enable;
    svga->attraddr            = h.attraddr;
    svga->crtcreg             = h.crtcreg;
    svga->gdcaddr             = h.gdcaddr;
    svga->seqaddr             = h.seqaddr;

    memcpy(svga->crtc, h.crtc, sizeof(h.crtc));
    memcpy(svga->gdcreg, h.gdc, sizeof(h.gdc));
    memcpy(svga->seqregs, h.seq, sizeof(h.seq));
    memcpy(svga->attrregs, h.attr, sizeof(h.attr));
    memcpy(svga->egapal, h.egapal, sizeof(h.egapal));
    for (int i = 0; i < 256; i++) {
        svga->vgapal[i].r = h.pal[i * 3 + 0];
        svga->vgapal[i].g = h.pal[i * 3 + 1];
        svga->vgapal[i].b = h.pal[i * 3 + 2];
    }

    uint64_t n = svga->vram_max & ~(uint64_t) (OSA_SNAP_PAGE_SIZE - 1);
    if (osa_snap_read_pages_rle(f, svga->vram, n) != 0)
        return -1;

    /* 부록 블록.  v2 파일에는 없다 — 남은 바이트로 판정한다.  블록이 우리보다
     * 짧을 수도 있다(우리가 자리를 늘린 뒤에 뜬 옛 v3 파일) — 받은 만큼만 읽고
     * 나머지는 0 으로 둔다.  0 = present 0 = «그 카드는 안 실렸다». */
    osa_vga_card_t card;
    int            have_card = 0;
    memset(&card, 0, sizeof(card));
    {
        const long p1   = ftell(f);
        const long left = (long) size - (p1 - p0);
        if ((p0 >= 0) && (p1 >= 0) && (left >= 8)) {
            size_t want = (left < (long) sizeof(card)) ? (size_t) left : sizeof(card);
            if ((fread(&card, 1, want, f) == want) && (card.magic == OSA_VGA_CARD_MAGIC) && (card.size >= 8u))
                have_card = 1;
            else
                memset(&card, 0, sizeof(card));
        }
    }
    if (!have_card)
        pclog("[osa_snap] ★ VGA: 카드 부록 블록이 없다(payload v2) — 하드웨어 "
              "커서 색·hidden DAC 등 숨은 상태는 로드 전 머신 것이 그대로 남는다\n");
    else if (card.size < sizeof(card))
        pclog("[osa_snap] VGA: 카드 부록 블록이 %u B (지금은 %zu B) — 뒤쪽 자리는 "
              "안 실린 것으로 본다\n", card.size, sizeof(card));

    /* ★파생 상태는 «다시 유도한다»(D4) — 그런데 svga_recalctimings() 하나로는
     * 타이밍과 렌더러 선택밖에 안 나온다.  레지스터 파일에서 파생되는 나머지
     * 절반(디코드 섀도)은 *_out() 핸들러 안에만 있다.  그래서 복원한 값을
     * 게스트가 썼던 것과 같은 포트 쓰기로 한 번 흘려보낸다. */
    osa_vga_replay(svga, &h);

    /* OS-Adapter 진단: 재생 «직후» 의 파생값.  load-post 와 나란히 놓으면
     * 「재생이 안 먹었다」와 「재생 뒤 recalctimings 가 뭉갰다」가 갈린다.
     * 실측 2026-08-17: S3 두 카드에서 load-post 의 pallook/bankmask/ch2w/csa 가
     * 전부 0 인데 기하(rowoff/hdisp/dispend)만 서 있었다. */
    {
        const int palmiss = osa_vga_diag(svga, "post-replay");

        /* §replay-gate — pallook 은 vgapal 의 **순함수**다(색당 makecol32 하나).
         * 재생 뒤에도 256/256 이 어긋나 있다면 그건 «팔레트가 이상하다» 가
         * 아니라 **DAC 재생이 카드에 닿지 않았다** 는 뜻이고, 그러면 나머지
         * 파생 섀도도 하나도 안 만들어졌다고 봐야 한다.  유도식을 여기 다시
         * 적지 않으면서 «재생이 돌았나» 를 절대적으로 묻는 유일한 값이라
         * 이걸로 문지른다 (§replay-direct 의 실측이 정확히 256/256 이었다). */
        if (palmiss == 256)
            pclog("[osa_snap] ★ VGA 재생이 카드에 닿지 않았다 (pallook 256/256) — "
                  "파생 섀도가 하나도 안 만들어졌다.  화면이 검게 나온다\n");
    }
    /* 레지스터 파일이 «써졌는가» 를 페이로드와 직접 대조 — 파생값이 0 인 것이
     * (a) 쓰기가 거부돼서인지 (b) 써졌는데 파생만 안 됐는지 가른다. */
    pclog("[osa_snap] VGAdiag regfile  SR04 %02x/%02x  SR02 %02x/%02x  "
          "GR06 %02x/%02x  GR05 %02x/%02x  CR13 %02x/%02x  CR09 %02x/%02x (live/payload)\n",
          svga->seqregs[4], h.seq[4], svga->seqregs[2], h.seq[2],
          svga->gdcreg[6], h.gdc[6], svga->gdcreg[5], h.gdc[5],
          svga->crtc[0x13], h.crtc[0x13], svga->crtc[0x09], h.crtc[0x09]);

    /* ★재생 «뒤» 에 넣는다.  재생은 이 셋을 아예 안 건드리지만(CR4A/4B 를 건너
     * 뛰고, 포인터를 미는 건 CR45 «읽기» 지 쓰기가 아니다), 순서를 이렇게 못
     * 박아 둬야 나중에 재생이 늘어나도 카드 상태가 마지막 말을 한다. */
    if (have_card)
        osa_vga_card_apply(svga, &card);

    /* 파생 상태는 다시 유도한다 (D4): 타이밍/렌더러 선택/팔레트 룩업 +
     * 화면 전체를 다시 그리게 한다.  안 그러면 로드 직후 화면이 «저장 이전»
     * 프레임에 얼어붙은 채로 남는다 — 정확히 지금 고치려는 증상이다. */
    svga_recalctimings(svga);

    /* 재유도가 도로 뭉개는 카드 상태는 여기서 다시 넣는다 — 왜 갈라 넣는지는
     * osa_vga_card_apply_late() 의 주석. */
    if (have_card)
        osa_vga_card_apply_late(svga, &card);
    memset(svga->changedvram, 1, svga->vram_max >> 12);
    svga->fullchange = svga->monitor->mon_changeframecount;

    osa_vga_diag(svga, "load-post");
    return 0;
}

static osa_snap_ops_t osa_vga_ops = {
    .name        = "vga",
    .magic       = 0x20414756u, /* 'VGA ' */
    .version     = 7,           /* OS Adapter vga_snap_ops v7 과 맞춤 — 공통 코어는
                                 * 이 파일의 osa_vga_hdr_t 와 바이트 동일하고, 우리가
                                 * 안 읽는 뒤쪽 부록(VOSA)은 그쪽 전용이다.
                                 * ★2026-08-09 에 부록이 24 B → 200 B 로 커졌지만
                                 * 버전은 그대로다: 버전이 서술하는 것은 **코어
                                 * 레이아웃**이고 그건 안 바뀌었다.  부록은 «매직 +
                                 * 블록 자신의 size + 카드별 present 플래그» 로 읽히니
                                 * 짧은 블록도 옳게 읽히고 «안 실렸다» 로 보고된다.
                                 * 올렸다면 오히려 손해였다 — 이 트리에서 현실적인
                                 * 스큐는 **낡은 86Box**(별도 cmake 라 곧잘 뒤처진다)가
                                 * 쓴 24 B 블록인데, 그건 잘 읽히는 페이로드다. */
    .save_stream = osa_vga_save_stream,
    .load_stream = osa_vga_load_stream,
};

void
osa_snap_vga_register(void)
{
    osa_snap_register(&osa_vga_ops);
}
