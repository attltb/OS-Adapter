/*
 * osa_snap — OS Adapter 호환 스냅샷 (86Box 측)
 *
 * 86Box 에는 upstream 세이브스테이트가 없다.  이 모듈은 OS Adapter 의 스냅샷
 * v2 컨테이너(`SNP2`)를 그대로 읽고 쓴다 — 같은 512 B 헤더, 같은 1024 B
 * hw_state, 같은 TLV 디바이스 스트림, 같은 페이지 RLE 메모리 인코딩.
 *
 * 왜 «우리 포맷» 인가: 두 축의 스냅샷이 같은 포맷이면 (1) 오라클도 관심
 * 지점에서 반복 재개하며 계측을 바꿔 넣을 수 있고 (2) 같은 게스트 지점의
 * 상태를 바이트로 비교할 수 있다.  86Box 가 들고 있는데 우리 페이로드에
 * 담을 자리가 없는 필드는 포맷 문제가 아니라 OS Adapter 쪽 장치 구현의
 * 갭이다 — 그쪽을 넓힌다.  설계 = OS-Adapter/docs/platform/DESIGN-86BOX-SNAPSHOT.md.
 *
 * 이 파일은 86Box 트리에 OS Adapter 가 얹은 것이다 (osa_ 접두사).
 */
#ifndef EMU_OSA_SNAP_H
#define EMU_OSA_SNAP_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- 컨테이너 상수 (OS-Adapter/src/tools/snapshot.c 와 일치) ---------- */
#define OSA_SNAP_MAGIC       0x32504E53u /* 'SNP2' LE */
#define OSA_SNAP_VERSION     5u          /* v5 = hw_state 1024 B (fxsave 포함) */
#define OSA_SNAP_HEADER_SIZE 512u
#define OSA_SNAP_HW_SIZE     1024u
#define OSA_SNAP_PAGE_SIZE   4096u

/* backend_id — OS Adapter 는 1=SVM 2=VMX 3=KVM 을 쓴다.  86Box 가 4번. */
#define OSA_SNAP_BACKEND_86BOX 4u

/* ---- 디바이스 모듈 레지스트리 -----------------------------------------
 * OS Adapter 의 snapshot_device_ops_t 미러.  각 장치가 init 에서 자기
 * ops 를 등록하고, 엔진이 TLV 섹션 하나씩으로 직렬화한다.  payload
 * 레이아웃은 «OS Adapter 쪽 장치의 것» 을 따른다 — 그게 교환 스키마다. */
typedef struct osa_snap_ops {
    const char *name;    /* 로그용 짧은 이름 */
    uint32_t    magic;   /* 4바이트 모듈 식별자 ('PIC ', 'PIT ' ...) */
    uint32_t    version; /* payload 포맷 버전 */

    uint32_t (*size)(void);        /* 직렬화 크기 (바이트) */
    uint32_t (*fingerprint)(void); /* 장치 CONFIG 해시 — 런타임 상태 제외.
                                      NULL 이면 0 으로 기록 */
    void (*save)(void *buf);       /* size() 바이트를 buf 에 */
    int  (*load)(const void *buf, uint32_t size); /* 0 = 성공 */

    /* ---- 스트리밍 경로 (버퍼 경로와 배타) ----------------------------
     * VRAM 처럼 페이로드가 큰 장치용.  엔진이 TLV 헤더를 쓰고 파일 포인터를
     * 넘긴다; 실제로 쓴 바이트 수를 재서 TLV.size 를 나중에 덮으므로 모듈은
     * 가변 인코딩(페이지 RLE)을 써도 된다.  load_stream 은 정확히 size
     * 바이트를 소비해야 한다. */
    int (*save_stream)(FILE *f);
    int (*load_stream)(FILE *f, uint32_t size);

    struct osa_snap_ops *next; /* 엔진 소유 — 밖에서 건드리지 마라 */
} osa_snap_ops_t;

extern void osa_snap_register(osa_snap_ops_t *ops);

/* 장치 모듈 일괄 등록 (osa_snap_devices.c).  엔진이 첫 save/load 때 한 번 부른다. */
extern void osa_snap_devices_register(void);

/* 이번 로드에서 엔진이 타이머 목록을 리베이스했는가.
 * 1 이면 «같은 부팅 안» 이라 모든 pc_timer_t 위상이 이미 정확하다 — 장치 모듈은
 * 자기 타이머를 다시 세우면 안 된다(아키텍처 카운트에서 되유도하면 sub-tick
 * 반올림만큼 오히려 나빠진다).  0 이면 시간축이 남의 것이라 되유도해야 한다. */
extern int osa_snap_timers_rebased(void);

/* 페이지 RLE — 우리 컨테이너의 메모리 인코딩.  스트리밍 모듈이 큰 버퍼를
 * 담을 때 쓴다.  { u32 zero_pages; u32 data_pages; data[] } 반복.
 * total_bytes 는 4 KB 배수여야 한다.  0 = 성공. */
extern int osa_snap_write_pages_rle(FILE *f, const uint8_t *src, uint64_t total_bytes);
extern int osa_snap_read_pages_rle(FILE *f, uint8_t *dst, uint64_t total_bytes);

/* §owned-ranges — 「이 GPA 의 내용은 메모리 섹션이 아니라 내가 소유한다」.
 * 로드 중(자기 load/load_stream 안)에 부르면 엔진이 메모리 섹션을 그 위에 덮지
 * 않는다.  보내는 쪽 MOWN 모듈과 같은 표에 덧붙는다 — 그 선언이 없던 시절의
 * 스냅샷도 살리려면 받는 쪽에서 부르는 편이 맞다. */
extern void osa_snap_declare_owned(uint64_t gpa, uint64_t size);

/* ---- 메인 스레드 진입점 ------------------------------------------------
 * ★ pc_run() 세이프포인트에서만 부를 것.  명령 블록 경계이자 타이머가
 * 정합한 유일한 지점이다.  0 = 성공. */
extern int osa_snap_save(const char *path);
extern int osa_snap_load(const char *path);

/* 왕복 자기검사: save A → load A → save B → 바이트 비교.
 * 게스트가 그 사이 한 명령도 못 돌게 한 세이프포인트 안에서 끝내므로, A 와 B 가
 * 다르면 그건 «저장이 안 되는 상태» 가 있다는 뜻이다 — 새 장치 모듈의 합격선.
 * dir 이 NULL 이면 /tmp.  0 = 통과. */
extern int osa_snap_selfcheck(const char *dir);

/* 재생 게이트: A 저장 → N 프레임 → B 저장 → A 로드 → N 프레임 → C 저장 → B vs C.
 * ★왕복(selfcheck)이 못 잡는 것을 잡는다 — 우리 페이로드에 안 담긴 86Box 필드는
 * 로드가 뭉개도 왕복 비교엔 안 나타나고, 앞으로 실행해 봐야 드러난다.
 * 프레임 경계를 넘어가는 상태 기계라 요청만 걸고 poll 이 진행한다.
 * ★실행 중 키/마우스를 넣지 마라 — 두 실행을 다르게 만드는 진짜 입력이다. */
extern void osa_snap_request_replay(const char *dir, int frames);

/* ---- 다른 스레드에서의 요청 -------------------------------------------
 * 모니터 콘솔은 별도 스레드다.  요청만 걸어두고 실제 수행은 메인 스레드가
 * osa_snap_poll() 에서 한다. */
extern void osa_snap_request_save(const char *path);
extern void osa_snap_request_load(const char *path);
extern void osa_snap_request_selfcheck(const char *dir);
extern void osa_snap_request_replay_q(const char *dir, int frames);
extern void osa_snap_poll(void); /* pc_run() 진입부에서 호출 */

/* ---- 수동 트리거 (인터랙티브 창에서 키로) -----------------------------
 * 86Box 창에 포커스가 있을 때 ★오른쪽 Ctrl★ 을 누른 채로:
 *
 *   RCtrl + S      현재 슬롯에 저장
 *   RCtrl + L      현재 슬롯에서 로드
 *   RCtrl + K      왕복 자기검사 (snapcheck)
 *   RCtrl + 0..9   슬롯 선택 (기본 0)
 *
 * 오른쪽 Ctrl 을 lead 키로 쓰는 건 86Box 자신의 OSD(RCtrl+F11) 관례를 따른 것이다.
 * Ctrl+Alt+… 는 호스트 창 관리자가 먼저 먹고(작업공간 전환 등), Ctrl+Alt+F1 은
 * X 에서 VT 전환이라 게스트까지 오지도 않는다.
 *
 * 파일 = <usr_path>/snapshots/SNAP<N>.BIN — VM 디렉터리 안이라 시나리오마다 따로다.
 * 실제 저장/로드는 여기서가 아니라 pc_run() 세이프포인트에서 일어난다.
 *
 * 반환 1 = 이 키를 우리가 먹었으니 게스트로 넘기지 마라. */
extern int osa_snap_hotkey(int scancode_is_digit, int digit, int letter);

/* 슬롯 파일 경로를 out 에 만든다 (usr_path/snapshots/SNAPn.BIN). */
extern void osa_snap_slot_path(char *out, size_t cap, int slot);

/* 창 제목을 잠시 붙잡아 둘지 — pc_run 의 주기적 제목 갱신이 스냅샷 메시지를
 * 곧바로 덮어쓰지 않게 한다.  1 이면 이번 갱신을 건너뛰어라. */
extern int osa_snap_title_held(void);

/* ---- 카드 숨은 상태 접근자 (video/vid_*.c) ----------------------------
 * VGA 페이로드는 «아키텍처 레지스터 인덱스 공간» 이라, 그 공간 밖에만 있는
 * 카드 상태는 자리를 따로 내줘야 한다.  각 카드 파일이 자기 상태를 넣고 빼는
 * 쌍을 내놓고, 자기가 그 카드인지는 svga->hwcursor_draw 로 스스로 판별한다
 * (0 = 이 카드가 아니다).  osa_snap_vga.c 는 후보를 차례로 물어본다.
 *
 * S3 CR4A/4B = 쓰기마다 내부 포인터가 도는 3바이트 색 스택이라 «레지스터를
 * 다시 쓰는» 재생이 항등이 아니다 — 값을 그대로 실어야 한다. */
struct svga_t;
extern int osa_s3_hwc_col_get(struct svga_t *svga, uint32_t *fg, uint32_t *bg, uint8_t *stack_pos);
extern int osa_s3_hwc_col_set(struct svga_t *svga, uint32_t fg, uint32_t bg, uint8_t stack_pos);
extern int osa_s3_virge_hwc_col_get(struct svga_t *svga, uint32_t *fg, uint32_t *bg, uint8_t *stack_pos);
extern int osa_s3_virge_hwc_col_set(struct svga_t *svga, uint32_t fg, uint32_t bg, uint8_t stack_pos);

/* Cirrus GD54xx hidden DAC = 3C6 «연속 4회 읽기» 매직 시퀀스가 여는 창.  ctrl 도
 * 그 시퀀스 카운터도 레지스터 인덱스 공간 밖이다.  ctrl bit7 이 고컬러 경로
 * 전체를 여닫으므로 잃으면 15/16/24/32bpp 가 8bpp 로 그려진다. */
extern int osa_cl_blt_from_gr(struct svga_t *svga, const uint8_t *g);
extern int osa_cl_blt_to_gr(struct svga_t *svga, uint8_t *g);
extern int osa_cl_hidden_dac_get(struct svga_t *svga, uint8_t *ctrl, uint8_t *state);
extern int osa_cl_hidden_dac_set(struct svga_t *svga, uint8_t ctrl, uint8_t state);

/* ---- S3 레거시 «Enhanced Commands» 레지스터 파일 (8514/A) --------------
 *
 * 86C911 부터 Trio64 까지 모든 S3 가 I/O 0x*2E8 에 들고 있는 그리기 엔진의
 * 레지스터 파일.  CRTC 도 SEQ 도 GDC 도 ATTR 도 DAC 도 아니라 **어느 인덱스
 * 공간에도 없다** — 그래서 D4c 의 «포트 쓰기 재생» 으로도 못 살아난다.
 * 값 그대로 싣는다 (D4f).
 *
 * ★위 두 접근자와 달리 필드가 40 개라 스칼라 인자로 못 넘긴다.  구조체를
 *   여기 두고 양 축이 **바이트 동일하게** 미러한다 — 우리 쪽 거울은
 *   src/guest/vga/vga_device.c 의 `vga_snap_s3accel_t` 이고, 한쪽을 고치면
 *   같은 커밋에서 다른 쪽도 고쳐야 한다(양 축 _Static_assert 가 크기를 문다).
 *
 * ★86Box 가 들고 우리가 안 드는 필드는 전부 이 칩에 없는 분기다 — 스키마
 *   갭이 아니라 §chip scope 다.  검증하고 뺀 것:
 *     · pat_x/pat_y/px/py/ropmix/pat_*_color  = case 14 ROPBlt,
 *       `chip != VISION968 && chip != VISION868` 에서 즉시 break.
 *     · color_16bit / b2e8_pix / minus / *_actual[] / temp_cnt / start /
 *       mix_dat_upper / rd_mask_16bit_check / color_16bit_check*
 *       = 전부 `s3->color_16bit` 계열인데 그 필드는 `chip <= S3_86C805I`
 *         에서만 대입된다(vid_s3.c s3_recalctimings) → Trio64 는 영구 0.
 *     · poly_line_cx / blit_24bpp = 파일 전체에서 참조 0회.
 *     · pix_trans_val[2048][2048] = 4 MB, 위 b2e8_pix 경로 전용 버퍼.
 *   그리고 s3->width / s3->bpp 는 CR50/CR31/CR3A 에서 다시 유도되므로
 *   (recalctimings / 우리는 명령 시작 시) 싣지 않는다 — 원장은 하나.
 *
 * ★FIFO 큐는 이 블록에 없다.  86Box 는 엔진을 별도 스레드에 얹고 포트 쓰기를
 *   큐에 넣지만, 세이프포인트는 큐가 빈 상태에서 잡히지 않는다 — 로드 쪽에서
 *   큐를 **비우는** 것이 옳은 처리이고 그건 상태 전송이 아니다.  osa_snap_vga.c
 *   의 적용부가 그 순서를 못 박는다. */
#pragma pack(push, 1)
typedef struct {
    /* -- 게스트가 프로그램하는 레지스터 -- */
    uint16_t subsys_cntl;                   /* 42E8 쓰기 래치            */
    uint8_t  subsys_stat;                   /* 42E8 읽기 = 인터럽트 상태 */
    uint8_t  advfunc_cntl;                  /* 4AE8                      */
    uint16_t setup_md;                      /* 46E8                      */
    uint16_t cur_x, cur_y;                  /* 86E8 / 82E8               */
    uint16_t cur_x2, cur_y2;                /* 86EA / 82EA               */
    uint16_t cur_x_overflow;
    uint16_t destx_overflow;
    int16_t  desty_axstp, desty_axstp2;     /* 8AE8 / 8AEA               */
    int16_t  destx_distp;                   /* 8EE8                      */
    uint16_t x2;                            /* 8EEA                      */
    int16_t  err_term, err_term2;           /* 92E8 / 92EA               */
    int16_t  maj_axis_pcnt, maj_axis_pcnt2; /* 96E8 / 96EA               */
    uint16_t cmd, cmd2;                     /* 9AE8 / 9AEA               */
    uint16_t short_stroke;                  /* 9EE8                      */
    uint32_t bkgd_color, frgd_color;        /* A2E8 / A6E8               */
    uint32_t wrt_mask, rd_mask;             /* AAE8 / AEE8               */
    uint32_t color_cmp;                     /* B2E8                      */
    uint8_t  bkgd_mix, frgd_mix;            /* B6E8 / BAE8               */
    uint16_t multifunc_cntl;                /* BEE8 인덱스 래치          */
    uint16_t multifunc[16];                 /* 색인된 파일 자체          */
    uint16_t height;                        /* multifunc[0] 섀도         */
    uint16_t read_sel_reg;                  /* BEE8 되읽기 커서          */
    uint8_t  multifunc_phase;
    uint8_t  data_available;
    uint8_t  pix_trans[4];                  /* E2E8 이미지 전송          */

    /* -- 엔진이 걷고 있는 위치.  CPU 가 먹이는 blit 은 포트 쓰기 여러 번에
     *    걸쳐 이어지므로 이것도 레지스터만큼 진짜 상태다. -- */
    int16_t  sx, sy, cx, cy, dx, dy;
    uint32_t src, dest, pattern;
    uint8_t  ssv_state, ssv_dir, ssv_draw;
    uint8_t  point_1_updated, point_2_updated;
    int32_t  ssv_len;
    int32_t  poly_cx, poly_cx2, poly_cy, poly_cy2;
    int32_t  poly_dx1, poly_dx2, poly_x;
    uint32_t dat_buf;
    int32_t  dat_count;
} osa_s3_accel_t;
#pragma pack(pop)

/* 크기가 곧 교환 포맷이다 — 양 축이 같은 수를 물어야 한다. */
#define OSA_S3_ACCEL_BYTES 175

extern int osa_s3_accel_get(struct svga_t *svga, osa_s3_accel_t *a);
extern int osa_s3_accel_set(struct svga_t *svga, const osa_s3_accel_t *a);

/* ---- ViRGE: 스트림 프로세서 + MMIO S3D 2D 엔진 -------------------------
 *
 * 위 8514/A 파일과 **같은 부류, 다른 유닛**이다.  ViRGE 는 그 I/O 레지스터
 * 파일을 아예 모델링하지 않고(vid_s3_virge.c 에 `0x*2E8` 참조 0회) 대신
 * MMIO 에 두 유닛을 둔다 — 0x8180-0x81FC 의 스트림 프로세서와 0xA000-0xAFFF
 * 의 S3D 블리터.  둘 다 인덱스 공간 밖이라 D4c 의 «포트 쓰기 재생» 이 못
 * 살린다.  ★그리고 이 둘은 화면을 직접 만든다 — 스트림 프로세서가 켜지면
 * (CR67[3:2]=11) 주사 시작 주소·폭·높이가 CRTC 가 아니라 이 레지스터에서
 * 나온다.  잃으면 데스크톱이 통째로 어긋난다.
 *
 * ★원장 규약: **레지스터 원본값을 싣고 받는 쪽이 자기 파생을 다시 만든다.**
 *   86Box 도 우리도 «raw 를 저장하고 write 경로에서 파생» 이라 파생 필드
 *   (pri_w/pri_h, sec_x/y, sdif, dda_horiz, k1/k2_horiz)는 싣지 않는다.
 *   ★예외 셋 — 0x81E0/E4/E8 은 **양 축 모두 raw 를 안 들고 있다**(디코드된
 *   값만 저장한다).  그래서 그 셋만 디코드값으로 싣고 그대로 대입한다.
 *
 * ★FIFO/렌더 링은 상태가 아니라 시점이다 (D4g 와 같은 판단).  ViRGE 는
 *   Trio64 보다 한 겹 더 깊다 — 포트 쓰기가 fifo_thread 큐를 거치고, 3D
 *   삼각형은 거기서 다시 render_thread 링으로 넘어간다.  접근자 양쪽에서
 *   둘 다 **비운다**(osa_virge_drain).  전송물이 아니다.
 *
 * ★싣지 않는 것과 그 이유:
 *   · pattern_32[64]  = 파일 전체에서 **참조 1회**(그 쓰기 자신뿐).  86Box 가
 *     네 번째 뷰를 채우기만 하고 blit 은 8/16/24 만 고른다 — accel 의
 *     poly_line_cx 와 같은 부류(죽은 뷰).
 *   · s3d_tri + s3d_buffer[] = 3D 삼각형 셋업 레지스터와 그 링.  우리 축엔
 *     3D 엔진이 **아예 없어서** 건널 상대가 없고, 링은 위 규약대로 드레인
 *     대상이다.  드레인 뒤 s3d_tri 에 남는 것은 «다음 삼각형을 프로그램하다
 *     만 상태» 뿐이다.  이 블록은 2D(`s3d`)만 다룬다.
 */
#pragma pack(push, 1)
typedef struct {
    uint32_t pri_ctrl;           /* 8180 — 주 스트림 bpp[26:24]            */
    uint32_t chroma_ctrl;        /* 8184 — 컬러키                          */
    uint32_t sec_ctrl;           /* 8190 → sdif · dda_horiz_accumulator    */
    uint32_t chroma_upper_bound; /* 8194                                   */
    uint32_t sec_filter;         /* 8198 → k1/k2_horiz_scale               */
    uint32_t blend_ctrl;         /* 81A0 — 오버레이 enable                 */
    uint32_t pri_fb0;            /* 81C0                                   */
    uint32_t pri_fb1;            /* 81C4                                   */
    uint32_t pri_stride;         /* 81C8                                   */
    uint32_t buffer_ctrl;        /* 81CC — [0]=fb 선택 [1]=sec fb 선택     */
    uint32_t sec_fb0;            /* 81D0                                   */
    uint32_t sec_fb1;            /* 81D4                                   */
    uint32_t sec_stride;         /* 81D8                                   */
    uint32_t overlay_ctrl;       /* 81DC                                   */
    uint32_t fifo_ctrl;          /* 81EC                                   */
    uint32_t pri_start;          /* 81F0 → pri_x / pri_y                   */
    uint32_t pri_size;           /* 81F4 → pri_w / pri_h                   */
    uint32_t sec_start;          /* 81F8 → sec_x / sec_y                   */
    uint32_t sec_size;           /* 81FC → sec_w / sec_h                   */
    /* ★raw 가 어느 축에도 없는 셋 — 디코드값(부호확장 완료)을 싣는다. */
    int32_t  k1_vert_scale;      /* 81E0 */
    int32_t  k2_vert_scale;      /* 81E4 */
    int32_t  dda_vert_accum;     /* 81E8 */
} osa_s3_virge_streams_t;
#pragma pack(pop)

#define OSA_S3_VIRGE_STREAMS_BYTES 88

/* S3D 2D 블리터.  레지스터 파일은 0xA4xx(BitBLT) / 0xA8xx(line) / 0xACxx
 * (polygon) 세 별칭이 같은 물리 레지스터를 본다.  running 커서(src_/dest_
 * x,y,w,h)는 레지스터만큼 진짜 상태다 — CPU 가 먹이는 blit 은 이미지 포트
 * 쓰기 여러 번에 걸쳐 이어진다.
 *
 * 패턴 RAM 은 «하나의 256 B RAM» 이 아니라 86Box 가 dword 쓰기마다 동시에
 * 채우는 **뷰 세 벌**이다(각자 다른 인덱싱).  우리 쪽도 같은 식으로 포팅돼
 * 있으므로 뷰 그대로 싣는다 — 원본 RAM 이라는 원장이 양 축 어디에도 없다. */
#pragma pack(push, 1)
typedef struct {
    uint32_t src_base, dest_base;    /* A4D4 / A4D8                        */
    uint32_t src_str, dest_str;      /* A4E4 한 레지스터의 하/상위 반쪽     */
    uint16_t clip_l, clip_r;         /* A4DC                               */
    uint16_t clip_t, clip_b;         /* A4E0                               */
    uint32_t mono_pat_0, mono_pat_1; /* A4E8 / A4EC                        */
    uint32_t pat_bg_clr, pat_fg_clr; /* A4F0 / A4F4                        */
    uint32_t src_bg_clr, src_fg_clr; /* A4F8 / A4FC                        */
    uint32_t cmd_set;                /* A500                               */
    uint16_t r_width, r_height;      /* A504 — 명령이 매 행 되읽는 원본     */
    uint16_t rsrc_x, rsrc_y;         /* A508                               */
    uint16_t rdest_x, rdest_y;       /* A50C — 쓰면 명령이 발화한다         */
    int32_t  src_x, src_y;           /* 걷고 있는 커서                      */
    int32_t  dest_x, dest_y;
    int32_t  w, h;                   /* 남은 칸 수                          */
    uint32_t data_left;              /* CPU 이미지 전송의 남은 조각          */
    int32_t  data_left_count;
    uint8_t  rop;
    uint8_t  reserved[3];
    uint32_t pattern_8[64];
    uint32_t pattern_16[64];
    uint32_t pattern_24[64];
} osa_s3_virge_s3d_t;
#pragma pack(pop)

#define OSA_S3_VIRGE_S3D_BYTES 868

/* ★한쪽 축만 모델링하는 부분 — 2D 선/폴리곤 워커.
 *
 * 86Box 는 S3D_CMD 3(LINE)·5(POLY)를 구현하고 그 워커 상태를 같은 s3d
 * 구조체에 든다(0xA96C-0xA97C, 0xAD6C-0xAD84 가 그 레지스터들이다).  우리
 * 엔진은 BITBLT·RECTFILL 만 실행하고 그 레지스터를 **디코드조차 안 한다**
 * — 이건 §chip scope 가 아니라 우리 구현의 갭이다(래칫 항목).  갭을 닫으려면
 * 명령 두 개를 구현해야 하므로 스냅샷 작업에서 닫지 않고 기록만 한다.
 *
 * 그동안 이 자리는 «모델링하는 축이 썼는가» 플래그와 함께 실린다:
 *   · 86Box → 86Box  : 그대로 복원 (같은 축 무손실)
 *   · 86Box → 우리   : 우리가 못 받는다.  로그로 명시한다
 *   · 우리   → 86Box : 플래그 0.  받는 쪽은 **0 으로 철거**한다 — 로드 전
 *     머신의 워커를 그대로 두면 복원된 머신 위로 남의 선분이 이어진다
 *     (§«못 철거한 것» 부류). */
#pragma pack(push, 1)
typedef struct {
    int32_t  lxend0, lxend1;   /* A96C  선분 양 끝 x                        */
    int32_t  ldx;              /* A970  20 비트 소수부를 든 x 기울기         */
    uint32_t lxstart, lystart; /* A974 / A978                              */
    int32_t  lycnt;            /* A97C[10:0]  남은 스캔라인                 */
    int32_t  line_dir;         /* A97C[31]                                 */
    uint32_t prdx, prxstart;   /* AD68 / AD6C  오른쪽 모서리 워커            */
    uint32_t pldx, plxstart;   /* AD70 / AD74  왼쪽 모서리 워커              */
    uint32_t pystart, pycnt;   /* AD78 / AD7C                              */
    uint32_t dest_l, dest_r;   /* 걷고 있는 좌/우 경계 (20 비트 소수부)      */
} osa_s3_virge_s3d_ext_t;
#pragma pack(pop)

#define OSA_S3_VIRGE_S3D_EXT_BYTES 60

/* 셋을 한 번에 넣고 뺀다 — 드레인이 접근자 안에 있어서 호출마다 큐를 비우는
 * 것보다 한 번이 낫다.  `ext` 는 NULL 가능:
 *   get  — NULL 이면 그 축이 선/폴리곤 워커를 안 든다는 뜻
 *   set  — NULL 이면 «쓴 쪽이 안 실었다» → 받는 쪽이 자기 워커를 0 으로 철거 */
extern int osa_s3_virge_2d_get(struct svga_t *svga, osa_s3_virge_streams_t *st,
                               osa_s3_virge_s3d_t *d, osa_s3_virge_s3d_ext_t *ext);
extern int osa_s3_virge_2d_set(struct svga_t *svga, const osa_s3_virge_streams_t *st,
                               const osa_s3_virge_s3d_t *d,
                               const osa_s3_virge_s3d_ext_t *ext);

/* ---- PS/2 마우스 장치 상태 (i8042 모듈의 마우스 절반) -----------------
 *
 * 매핑을 kbc_at.c 가 아니라 `mouse_ps2.c` 에 두는 이유: 그 상태의 원장이
 * 전부 그 파일의 **file-static** 상수 뒤에 있다(FLAG_SCALED/FLAG_CTRLDAT/
 * FLAG_INTMODE, MODE_STREAM/MODE_REMOTE 열거).  상수를 kbc_at.c 로 베껴
 * 가면 upstream 이 값을 바꿀 때 조용히 썩는다 — 사실은 사는 곳에서 읽는다.
 *
 * 필드 표현은 **OS Adapter 쪽 정의**를 따른다(교환 스키마가 그쪽이므로):
 *   resolution_cpmm — 1/2/4/8 counts-per-mm.  86Box 는 0xE8 의 raw 코드
 *                     0..3 을 그대로 든다.
 *   scaling         — 1 = 1:1, 2 = 2:1 (86Box 는 FLAG_SCALED 한 비트).
 *   mode            — 아래 OSA_PS2_MODE_*.  ★두 축의 열거가 다르다:
 *                     86Box 는 STREAM 이 0 이고 우리는 RESET 이 0 이다.
 *                     생으로 옮기면 스트림 모드가 리셋 모드로 착륙한다.
 *   enable          — 0xF4/0xF5 데이터 리포팅.  86Box 는 전역 mouse_scan
 *                     이고 장치의 FLAG_ENABLED 가 아니다.
 *   expecting_param — 파라미터를 기다리는 명령(없으면 0).  86Box 는
 *                     «마지막 명령»(dev->command, 끈적하다) + FLAG_CTRLDAT
 *                     로 나눠 든다 — dev->command 만 옮기면 다음 명령이
 *                     파라미터로 먹힌다. */
#define OSA_PS2_MODE_RESET  0
#define OSA_PS2_MODE_STREAM 1
#define OSA_PS2_MODE_REMOTE 2
#define OSA_PS2_MODE_WRAP   3

typedef struct {
    uint8_t sample_rate;     /* 0xF3 로 프로그램된 raw 바이트 */
    uint8_t resolution_cpmm; /* 1 / 2 / 4 / 8 */
    uint8_t scaling;         /* 1 또는 2 */
    uint8_t mode;            /* OSA_PS2_MODE_* */
    uint8_t enable;          /* 데이터 리포팅 */
    uint8_t im_mode;         /* IntelliMouse 4바이트 모드에 들어가 있는가 */
    uint8_t expecting_param; /* 0xE8 / 0xF3 / 0 */
} osa_ps2_mouse_t;

/* priv = KBC 보조 포트의 장치 (atkbc_dev_t *).  PS/2 마우스가 아니면 아무
 * 것도 안 한다. */
extern void osa_snap_ps2_mouse_save(void *priv, osa_ps2_mouse_t *m);
extern void osa_snap_ps2_mouse_load(void *priv, const osa_ps2_mouse_t *m);

/* 부팅 직후 자동 로드 — 환경변수 OSA_SNAP_LOAD 가 가리키는 파일.
 * OS Adapter 의 SNAPINIT.BIN 자동재개와 대칭.  pc_run() 이 처음 돌 때
 * 한 번만 소비된다. */
extern void osa_snap_autoload_arm(void);

#ifdef __cplusplus
}
#endif

#endif /* EMU_OSA_SNAP_H */
