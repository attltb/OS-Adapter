/*
 * osa_snap — OS Adapter 호환 스냅샷 (86Box 측)
 *
 * 컨테이너 레이아웃 (OS-Adapter/src/tools/snapshot.c 와 바이트 동일):
 *
 *   0                 512 B  헤더 (osa_snap_hdr_t)
 *   512              1024 B  hw_state — AMD VMCB save area 를 offset 0 으로
 *                            rebase 한 blob + 0x200 의 fxsave 이미지
 *   1536                 …   디바이스 TLV 스트림 + 16 B 종료 sentinel
 *   ept_shadow_offset    …   EPT extent 레코드 — 86Box 엔 대응물이 없어 0 바이트
 *   memory_offset        …   게스트 RAM, 페이지 RLE
 *                            { u32 zero_pages; u32 data_pages; data[] } 반복
 *
 * 설계 = OS-Adapter/docs/platform/DESIGN-86BOX-SNAPSHOT.md.
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wchar.h>

#include <86box/86box.h>
#include <86box/mem.h>
#include <86box/plat.h>
#include <86box/ui.h>
#include <86box/timer.h>
#include <86box/osa_snap.h>
#include "cpu.h"
#include "x86.h"
#include "x86seg.h"
#include "x87_sf.h"     /* fpu_state — softfloat x87 상태 */
#include "x87.h"        /* fxsave 이미지 구성 — 게스트용 FXSAVE 와 같은 코드 */
#ifdef USE_DYNAREC
#    include "codegen.h"
#endif

/* ================================================================== */
/* On-disk layout                                                      */
/* ================================================================== */

#pragma pack(push, 1)
typedef struct {
    uint32_t magic;
    uint32_t version;
    uint8_t  slot_id;
    uint8_t  valid;
    uint8_t  backend_id;
    uint8_t  reserved0;
    uint64_t timestamp_tsc;
    uint64_t save_wall_seconds;

    uint32_t guest_ram_mb;
    uint32_t vga_vram_mb;
    uint64_t hw_state_offset;
    uint64_t hw_state_size;
    uint64_t memory_offset;
    uint64_t memory_size;
    uint64_t device_section_offset;
    uint64_t file_size;
    uint64_t ept_shadow_offset;
    uint64_t ept_shadow_size;

    /* VMCB 밖의 GPR.  RAX / RSP 는 hw_state 안에 있다. */
    uint64_t rbx, rcx, rdx, rsi, rdi, rbp;
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;

    uint8_t  pending_event_valid;
    uint8_t  pending_event_vector;
    uint8_t  pending_event_kind;
    uint8_t  pending_event_ec_valid;
    uint32_t pending_event_error_code;
    uint8_t  pending_vintr;
    uint8_t  pending_vintr_vector;
    uint8_t  reserved_evt[6];

    uint32_t pci_inventory_hash;
    uint32_t disk_topology_hash;
    uint32_t cpu_feature_hash;
    uint32_t reserved1;

    char     label[40];
    uint32_t mode_w;
    uint32_t mode_h;
    uint32_t reserved_build_hash;
    uint64_t thumb_offset;
    uint32_t thumb_size;
    uint32_t thumb_w;
    uint32_t thumb_h;
    char     saved_time_str[24];
    uint64_t save_anchor_addr;
    uint8_t  mode_kind;
    uint8_t  mode_bpp;
    uint8_t  int_shadow;
    uint8_t  reserved_cpu[3];
    uint64_t dr[4];

    /* 게스트가 보는 CPU 서술 (M4).  OS Adapter snapshot.c 의 같은 자리와 1:1.
     * 로드 게이트가 **아니다** — 구성이 갈린 채로 재개되는 것을 «보이게» 만드는
     * 것이 목적이다.  ini 를 안 거치는 디폴트가 제일 많이 숨는 곳이 CPU 라서. */
    uint32_t cpu_vendor[3];    /* CPUID(0) EBX, EDX, ECX */
    uint32_t cpu_signature;    /* CPUID(1) EAX */
    uint32_t cpu_features_edx; /* CPUID(1) EDX */
    uint32_t cpu_features_ecx; /* CPUID(1) ECX */
    uint32_t cpu_tsc_khz;      /* 게스트 타임베이스 */

    uint8_t  reserved[98];
} osa_snap_hdr_t;

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t fingerprint;
    uint32_t size;
} osa_snap_tlv_t;
#pragma pack(pop)

_Static_assert(sizeof(osa_snap_hdr_t) == OSA_SNAP_HEADER_SIZE,
               "osa_snap header must be 512 bytes");
_Static_assert(sizeof(osa_snap_tlv_t) == 16, "osa_snap TLV header must be 16 bytes");

/* hw_state 안의 위치 — OS-Adapter/src/vm.h HWST_* 와 일치.
 * 세그먼트 블록 16 B × 10, VMCB 순서 (ES,CS,SS,DS,FS,GS,GDTR,LDTR,IDTR,TR). */
#define HWST_SEG(i) ((unsigned) (i) * 0x10u)
#define HWST_ES     0
#define HWST_CS     1
#define HWST_SS     2
#define HWST_DS     3
#define HWST_FS     4
#define HWST_GS     5
#define HWST_GDTR   6
#define HWST_LDTR   7
#define HWST_IDTR   8
#define HWST_TR     9
#define HWST_CPL    0x0CB
#define HWST_EFER   0x0D0
#define HWST_CR2    0x140
#define HWST_CR4    0x148
#define HWST_CR3    0x150
#define HWST_CR0    0x158
#define HWST_DR7    0x160
#define HWST_DR6    0x168
#define HWST_RFLAGS 0x170
#define HWST_RIP    0x178
#define HWST_RSP    0x1D8
#define HWST_RAX    0x1F8
#define HWST_FPU    0x200

#pragma pack(push, 1)
typedef struct {
    uint16_t selector;
    uint16_t attrib; /* VMCB 압축 인코딩: [7:0]=access, [11:8]=ar_high[7:4] */
    uint32_t limit;
    uint64_t base;
} hwst_seg_t;
#pragma pack(pop)
_Static_assert(sizeof(hwst_seg_t) == 16, "hwst segment block must be 16 bytes");

/* ------------------------------------------------------------------ *
 * CPUX — hw_state/헤더가 자리를 못 주는 CPU 상태.
 *
 * ★이건 «우리 포맷에 아직 집이 없는 것» 이지 86Box 전용 확장이 아니다.
 * D1 에 따라 OS Adapter 쪽에도 같은 모듈이 생겨야 한다 (MSR·x87 내부).
 * 지금은 86Box 자기 왕복(M2)만 이걸로 정확해지고, 교차 로드(M4)에서
 * 스키마를 확정한다.
 * ------------------------------------------------------------------ */
#define OSA_MOWN_MAGIC   0x4E574F4Du /* 'MOWN' — §owned-ranges (OS Adapter snapshot.h) */
#define OSA_MOWN_MAX     32
static struct { uint64_t gpa; uint64_t size; } osa_mown[OSA_MOWN_MAX];
static uint32_t osa_mown_n;

/* ★받는 쪽도 선언할 수 있어야 한다.  «이 GPA 의 내용은 메모리 섹션이 아니라 장치
 * 모듈이 소유한다» 는 사실은 대개 **받는 쪽 메모리 배치의 성질**이다 — 86Box 는
 * SMRAM 을 별도 버퍼가 아니라 ram[0xA0000..] 안에 들고, 보내는 쪽은 자기 EPT 에
 * 그 별칭이 어떻게 걸렸는지만 안다.  보내는 쪽 선언만 믿으면 그 선언이 없던 시절에
 * 뜬 스냅샷이 조용히 깨진다(«반쪽 로드» 는 호환처럼 보인다).  덧붙이기 + 중복 제거. */
void
osa_snap_declare_owned(uint64_t gpa, uint64_t size)
{
    if (size == 0)
        return;
    for (uint32_t i = 0; i < osa_mown_n; i++)
        if ((osa_mown[i].gpa == gpa) && (osa_mown[i].size == size))
            return;
    if (osa_mown_n >= OSA_MOWN_MAX) {
        pclog("[osa_snap] ★ §owned-ranges 표가 찼다 — %08llX+%llX 미선언, "
              "메모리 섹션이 그 위를 덮는다\n",
              (unsigned long long) gpa, (unsigned long long) size);
        return;
    }
    osa_mown[osa_mown_n].gpa  = gpa;
    osa_mown[osa_mown_n].size = size;
    osa_mown_n++;
}

#define OSA_CPUX_MAGIC   0x58555043u /* 'CPUX' */
#define OSA_CPUX_VERSION 1u

#pragma pack(push, 1)
typedef struct {
    uint64_t tsc;

    /* x87 — 86Box 내부 표현 그대로.  hw_state 의 fxsave 영역(0x200)은 아직
     * 채우지 않는다: 비-softfloat 빌드는 ST 를 double 로 들고 있어 80비트
     * 확장정밀도로 무손실 변환이 안 된다.  fxsave 이미지 구성은 M3 숙제. */
    double   st[8];
    uint8_t  tag[8];
    int32_t  top;
    uint16_t npxc;
    uint16_t npxs;
    uint64_t mm[8];
    uint32_t x87op;
    uint8_t  ismmx;
    uint8_t  pad0[3];

    /* 실행 컨텍스트 — 파생이지만 재유도 규칙이 조용히 바뀌면 왕복이 깨지므로
     * 저장해 두고 로드 후 재유도 결과와 대조할 수 있게 한다. */
    uint32_t cpu_cur_status;
    uint32_t use32;
    int32_t  stack32;
    int32_t  oldcpl;

    int32_t  smm_in;
    uint32_t smm_base;
    uint8_t  smm_line;
    uint8_t  pad1[3];

    uint32_t dr4567[4]; /* dr[4..7]; dr[0..3] 은 헤더에 */

    /* ★실행 중 사이클 잔량.  cpu_exec 은 cycles_main 에 프레임 예산을 더해 두고
     * cycles(= cpu_state._cycles) 로 잘라 쓴다.  프레임 경계에서도 둘 다 0 이
     * 아니라서, 안 담으면 재개한 실행이 원본과 몇십 사이클 어긋난다.
     * 재생 게이트가 이걸 88 사이클 차이로 잡아냈다. */
    int32_t  cyc;
    int32_t  cyc_main;

    /* ★HLT 유휴 사이클 스킵(APM fast-off) 카운터.  게스트가 멈춰 있을 때
     * 얼마나 건너뛰었는지를 들고 있어서, 안 담으면 RAM 은 완전히 같은데
     * 소모 사이클만 어긋나는 형태로 드러난다(재생 게이트가 45 사이클 차이로
     * 잡았다 — 그 시점 게스트는 BIOS HLT 루프였다). */
    uint16_t fast_off_count;
    uint16_t fast_off_val;
    uint32_t fast_off_flags;

    msr_t    msr;       /* 86Box msr_t 그대로 */
} osa_cpux_t;
#pragma pack(pop)

#define OSA_SNAP_PATH_MAX 1024

/* ================================================================== */
/* 파일 I/O 래치                                                        */
/* ================================================================== */

typedef struct {
    FILE *f;
    int   err;
} osa_io_t;

static void
ow(osa_io_t *io, const void *p, size_t n)
{
    if (io->err || !n)
        return;
    if (fwrite(p, 1, n, io->f) != n)
        io->err = 1;
}

static void
orr(osa_io_t *io, void *p, size_t n)
{
    if (io->err || !n)
        return;
    if (fread(p, 1, n, io->f) != n)
        io->err = 1;
}

static uint64_t
otell(const osa_io_t *io)
{
    long p = ftell(io->f);
    return (p < 0) ? 0 : (uint64_t) p;
}

/* ================================================================== */
/* 디바이스 모듈 레지스트리                                              */
/* ================================================================== */

static osa_snap_ops_t *osa_dev_head = NULL;

void
osa_snap_register(osa_snap_ops_t *ops)
{
    if (!ops || !ops->magic)
        return;
    for (const osa_snap_ops_t *p = osa_dev_head; p; p = p->next) {
        if (p == ops)
            return; /* idempotent */
    }
    ops->next    = osa_dev_head;
    osa_dev_head = ops;
}

/* ================================================================== */
/* CPU 마샬링                                                           */
/* ================================================================== */

static void
seg_to_hwst(uint8_t *hw, unsigned idx, const x86seg *s)
{
    hwst_seg_t b;
    b.selector = s->seg;
    b.attrib   = (uint16_t) (s->access | (((s->ar_high >> 4) & 0x0f) << 8));
    b.limit    = s->limit;
    b.base     = s->base;
    memcpy(hw + HWST_SEG(idx), &b, sizeof(b));
}

/* do_seg_load(cpu/x86seg.c) 의 파생 필드 재유도.  limit_low/limit_high 는
 * base/limit/access/ar_high 에서 완전히 계산된다 — 그래서 hw_state 가
 * 그것들을 안 들고 있어도 손실이 없다. */
static void
seg_recalc(x86seg *s)
{
    if (((s->access & 0x18) != 0x10) || !(s->access & 0x04)) {
        s->limit_high = s->limit;
        s->limit_low  = 0;
    } else { /* expand-down */
        s->limit_high = (s->ar_high & 0x40) ? 0xffffffffu : 0xffffu;
        s->limit_low  = s->limit + 1;
    }
    s->checked = 0; /* 캐시 — 다시 검증하게 둔다 */
}

static void
seg_from_hwst(const uint8_t *hw, unsigned idx, x86seg *s)
{
    hwst_seg_t b;
    memcpy(&b, hw + HWST_SEG(idx), sizeof(b));
    s->seg    = b.selector;
    s->base   = (uint32_t) b.base;
    s->limit  = b.limit;
    s->access = (uint8_t) (b.attrib & 0xff);
    /* ar_high 상위 니블 = G/DB/L/AVL (attrib[11:8]).  하위 니블은 디스크립터의
     * limit[19:16] 인데 granularity 를 되돌리면 limit 에서 나온다. */
    {
        uint32_t raw = (b.attrib & 0x0800u) ? (b.limit >> 12) : b.limit;
        s->ar_high   = (uint8_t) ((((b.attrib >> 8) & 0x0f) << 4) | ((raw >> 16) & 0x0f));
    }
    seg_recalc(s);
}

static void
cpu_to_hw(uint8_t *hw, osa_snap_hdr_t *h)
{
    memset(hw, 0, OSA_SNAP_HW_SIZE);

    seg_to_hwst(hw, HWST_ES, &cpu_state.seg_es);
    seg_to_hwst(hw, HWST_CS, &cpu_state.seg_cs);
    seg_to_hwst(hw, HWST_SS, &cpu_state.seg_ss);
    seg_to_hwst(hw, HWST_DS, &cpu_state.seg_ds);
    seg_to_hwst(hw, HWST_FS, &cpu_state.seg_fs);
    seg_to_hwst(hw, HWST_GS, &cpu_state.seg_gs);
    seg_to_hwst(hw, HWST_GDTR, &gdt);
    seg_to_hwst(hw, HWST_LDTR, &ldt);
    seg_to_hwst(hw, HWST_IDTR, &idt);
    seg_to_hwst(hw, HWST_TR, &tr);

    hw[HWST_CPL] = (uint8_t) ((cpu_state.seg_cs.access >> 5) & 3);

    uint64_t q;
#define PUTQ(off, v)          \
    do {                      \
        q = (uint64_t) (v);   \
        memcpy(hw + (off), &q, 8); \
    } while (0)

    PUTQ(HWST_EFER, 0);          /* 86Box 의 이 CPU 군엔 EFER 가 없다 */
    PUTQ(HWST_CR2, cr2);
    PUTQ(HWST_CR4, cr4);
    PUTQ(HWST_CR3, cr3);
    PUTQ(HWST_CR0, cpu_state.CR0.l);
    PUTQ(HWST_DR7, dr[7]);
    PUTQ(HWST_DR6, dr[6]);
    PUTQ(HWST_RFLAGS, (uint32_t) cpu_state.flags | ((uint32_t) cpu_state.eflags << 16));
    PUTQ(HWST_RIP, cpu_state.pc);
    PUTQ(HWST_RSP, cpu_state.regs[4].l); /* ESP */
    PUTQ(HWST_RAX, cpu_state.regs[0].l); /* EAX */
#undef PUTQ

    /* hw[HWST_FPU..+512] = fxsave 이미지.
     *
     * ★이 자리는 오래 0 이었다("CPUX 에 86Box 내부 표현으로 들어간다").  그건 두
     * 가지를 동시에 틀리게 한다: 상대 축은 CPUX 를 안 읽으면 x87 을 통째로 잃고,
     * 더 나쁘게는 **전부 0 인 fxsave 를 그대로 설치**하면 게스트가 FCW=0(FP 예외
     * 전부 언마스크)으로 재개한다.  실측 2026-08-15: OS Adapter 가 이 파일을 싣고
     * 그렇게 됐다.
     *
     * 채우는 방법에 추측은 필요 없다 — 이 에뮬레이터는 **게스트용 FXSAVE 를 이미
     * 구현하고 있다**(x86_ops_i686.h `fx_save_stor`).  그 코드와 한 글자도 다르지
     * 않게 쓴다.  거기서 규약도 확정된다: 슬롯 j 는 `FPU_read_regi(j)` = **ST(j)
     * (스택 상대)**, 태그는 `pack_FPU_TW` 의 축약 바이트, 값은 floatx80 이라
     * 무손실이다(cpu_state.ST[] 의 double 이 아니라 fpu_state 를 쓴다).
     *
     * MXCSR 은 이 CPU 군에 SSE 상태가 없으므로 아키텍처 기본값을 쓴다. */
    {
        uint8_t *fx = hw + HWST_FPU;
        uint16_t cw, sw, tw16;
        uint32_t mxcsr = 0x00001F80u, mxmask = 0x0000FFFFu;

        /* ★두 표현이 있고, 사는 쪽은 런타임 플래그가 고른다 (`fpu_softfloat`).
         * 처음에 softfloat 쪽(`fpu_state`)만 읽었더니 이 빌드에서는 그게 안 채워져
         * FCW=0000 · ST 전부 0 · FTW=ff 가 나왔다 — 0 보다 나쁘다(«여덟 개 다
         * 유효» 라고 주장하면서 값은 0 이고, 받는 쪽의 all-zero 가드까지 무력화한다).
         * 왕복 게이트가 그걸 잡았다. */
        if (fpu_softfloat) {
            cw   = i387_get_control_word();
            sw   = i387_get_status_word();
            tw16 = fpu_state.tag;
            memcpy(fx + 6,  &fpu_state.foo, 2);
            memcpy(fx + 8,  &fpu_state.fip, 4);
            memcpy(fx + 16, &fpu_state.fdp, 4);
            {   uint32_t v = fpu_state.fcs; memcpy(fx + 12, &v, 4); }
            {   uint32_t v = fpu_state.fds; memcpy(fx + 20, &v, 4); }
            for (int i2 = 0; i2 < 8; i2++) {
                const floatx80 fp = FPU_read_regi(i2);
                memcpy(fx + 32 + (i2 * 16) + 0, &fp.signif,  8);
                memcpy(fx + 32 + (i2 * 16) + 8, &fp.signExp, 2);
            }
        } else {
            /* 비-softfloat: ST 는 double 이다.  double -> 80비트 확장은 **무손실**
             * 이므로 잃는 것은 없다 (호스트 x86 의 long double 이 그 포맷이다).
             * 상태워드의 TOP 합성은 이 에뮬레이터의 FSTSW 와 같은 식이고
             * (x87_ops_misc.h `(npxs & 0xC7FF) | ((TOP & 7) << 11)`), 태그는
             * x87_gettag() 가 만든 표준 16비트 워드를 축약한다. */
            cw   = cpu_state.npxc;
            sw   = (uint16_t) ((cpu_state.npxs & 0xC7FF) | ((cpu_state.TOP & 7) << 11));
            tw16 = x87_gettag();
            for (int i2 = 0; i2 < 8; i2++) {
                int      phys = (cpu_state.TOP + i2) & 7;
                uint16_t se;
                uint64_t sig;
                if (cpu_state.ismmx) {
                    /* MMX 는 물리 레지스터에 겹쳐 있고 지수는 전부 1 이다. */
                    sig = cpu_state.MM[phys].q;
                    se  = 0xFFFFu;
                } else {
                    long double ld = (long double) cpu_state.ST[phys];
                    uint8_t     b[sizeof(long double)];
                    memcpy(b, &ld, sizeof(b));
                    memcpy(&sig, b + 0, 8);
                    memcpy(&se,  b + 8, 2);
                }
                memcpy(fx + 32 + (i2 * 16) + 0, &sig, 8);
                memcpy(fx + 32 + (i2 * 16) + 8, &se,  2);
            }
        }

        memcpy(fx + 0, &cw, 2);
        memcpy(fx + 2, &sw, 2);
        fx[4] = (uint8_t) pack_FPU_TW(tw16);   /* 축약 태그 — 비트 j = 물리 R(j) 유효 */
        fx[5] = 0;
        memcpy(fx + 24, &mxcsr,  4);
        memcpy(fx + 28, &mxmask, 4);
    }

    h->rbx = cpu_state.regs[3].l;
    h->rcx = cpu_state.regs[1].l;
    h->rdx = cpu_state.regs[2].l;
    h->rsi = cpu_state.regs[6].l;
    h->rdi = cpu_state.regs[7].l;
    h->rbp = cpu_state.regs[5].l;
    h->r8 = h->r9 = h->r10 = h->r11 = h->r12 = h->r13 = h->r14 = h->r15 = 0;

    for (int i = 0; i < 4; i++)
        h->dr[i] = dr[i];
    h->int_shadow = 0; /* 86Box 는 세이프포인트가 명령 경계라 STI shadow 가 없다 */
}

/* 이 파일에 CPUX 모듈이 있었나.  osa_snap_load 가 매 로드 시작에 0 으로 두고
 * TLV 루프가 세운다.  없으면 cpu_from_hw 가 «CPUX 가 날랐어야 할 것» 중
 * hw_state 로 되살릴 수 있는 것을 되살리고, 못 되살리는 것은 소리내어 말한다. */
static int osa_cpux_seen = 0;
/* ★그리고 «그 CPUX 가 86Box 의 x87 표현을 실었나» 는 별개 질문이다.  v2 는 MSR·SMM
 * 만 나르므로, CPUX 가 있다는 이유로 fxsave 복원을 건너뛰면 x87 을 도로 잃는다 —
 * 두 조건을 한 플래그로 묶었다가 방금 그렇게 됐다. */
static int osa_cpux_had_x87 = 0;

/* fxsave 이미지(hw + HWST_FPU, 512 B) -> 86Box x87 상태.  `cpu_to_hw` 의 정확한
 * 역이고, 게스트용 **FXRSTOR**(x86_ops_i686.h)와 같은 규약을 쓴다 — 슬롯 j 는
 * ST(j)(스택 상대), 축약 태그 바이트는 물리 인덱스.
 *
 * ★이 자리가 오래 비어 있었다: 세이버는 fxsave 를 채우는데 **로더가 그걸 안 읽어서**,
 * CPUX 를 안 싣는 축(= OS Adapter)의 파일을 실으면 x87 이 통째로 86Box 자기 것으로
 * 남았다.  `stack32` 와 같은 부류의 구멍이다 — 파일에는 값이 있는데 받는 쪽이 안 본다. */
static void
x87_from_fxsave(const uint8_t *fx)
{
    /* 전부 0 이면 «안 채운 이미지» 다.  설치하면 FCW=0(FP 예외 전부 언마스크)로
     * 재개하므로, 옛 파일은 건드리지 않는 편이 낫다. */
    int nz = 0;
    for (int i = 0; i < 512 && !nz; i++)
        if (fx[i]) nz = 1;
    if (!nz) {
        pclog("[osa_snap] fxsave 이미지가 전부 0 — x87 복원 건너뜀 (옛 파일)\n");
        return;
    }

    uint16_t cw, sw;
    memcpy(&cw, fx + 0, 2);
    memcpy(&sw, fx + 2, 2);
    uint8_t tag_byte = fx[4];
    pclog("[osa_snap] x87 <- fxsave: FCW=%04x FSW=%04x FTW=%02x TOP=%u (%s)\n",
          cw, sw, tag_byte, (unsigned) ((sw >> 11) & 7),
          fpu_softfloat ? "softfloat" : "double");

    if (fpu_softfloat) {
        fpu_state.cwd = (cw & ~FPU_CW_Reserved_Bits) | 0x0040;
        fpu_state.swd = sw;
        fpu_state.tos = (sw >> 11) & 7;
        { uint16_t v; memcpy(&v, fx + 6, 2); fpu_state.foo = v & 0x7FF; }
        { uint32_t v; memcpy(&v, fx + 8,  4); fpu_state.fip = v; }
        { uint32_t v; memcpy(&v, fx + 12, 4); fpu_state.fcs = (uint16_t) v; }
        { uint32_t v; memcpy(&v, fx + 16, 4); fpu_state.fdp = v; }
        { uint32_t v; memcpy(&v, fx + 20, 4); fpu_state.fds = (uint16_t) v; }
        for (int i = 0; i < 8; i++) {
            floatx80 reg;
            memcpy(&reg.signif,  fx + 32 + (i * 16) + 0, 8);
            memcpy(&reg.signExp, fx + 32 + (i * 16) + 8, 2);
            /* 게스트 FXRSTOR 와 같이 «비어 있지 않을 때만» 태그를 갱신한다. */
            FPU_save_regi_tag(reg, IS_TAG_EMPTY(i) ? X87_TAG_EMPTY : FPU_tagof(reg), i);
        }
        fpu_state.tag = unpack_FPU_TW(tag_byte);
        if (fpu_state.swd & ~fpu_state.cwd & FPU_CW_Exceptions_Mask)
            fpu_state.swd |= (FPU_SW_Summary | FPU_SW_Backward);
        else
            fpu_state.swd &= ~(FPU_SW_Summary | FPU_SW_Backward);
    } else {
        /* 비-softfloat: ST 는 double.  80비트 -> long double -> double 로 되돌린다
         * (호스트 x86 의 long double 이 그 포맷이라 세이버의 double->80비트와 정확히
         * 역이다).  MMX 는 지수 전부 1 로 실려 있으므로 그걸로 가른다. */
        int      mmx  = 0;
        uint16_t tw16 = 0;
        cpu_state.npxc = cw;
        cpu_state.npxs = sw;
        cpu_state.TOP  = (sw >> 11) & 7;
        for (int i = 0; i < 8; i++) {
            int      phys = (cpu_state.TOP + i) & 7;
            uint64_t sig;
            uint16_t se;
            memcpy(&sig, fx + 32 + (i * 16) + 0, 8);
            memcpy(&se,  fx + 32 + (i * 16) + 8, 2);
            if (!((tag_byte >> phys) & 1)) {         /* 축약 태그: 물리 j 유효 비트 */
                tw16 |= (uint16_t) (X87_TAG_EMPTY << (phys * 2));
                cpu_state.ST[phys] = 0.0;
                continue;
            }
            if (se == 0xFFFFu) {
                cpu_state.MM[phys].q = sig;
                tw16 |= (uint16_t) (2u << (phys * 2));   /* UINT64 (MMX) */
                mmx = 1;
            } else {
                long double ld;
                uint8_t     b[sizeof(long double)];
                memset(b, 0, sizeof b);
                memcpy(b + 0, &sig, 8);
                memcpy(b + 8, &se,  2);
                memcpy(&ld, b, sizeof b);
                cpu_state.ST[phys] = (double) ld;
                tw16 |= (uint16_t) (X87_TAG_VALID << (phys * 2));
            }
        }
        /* ★`cpu_state.tag[]` 를 손으로 채우면 안 된다 — 이 배열의 인코딩이 빌드마다
         * 다르다(USE_NEW_DYNAREC 이면 TAG_EMPTY/TAG_VALID 비트, 아니면 X87_TAG_* 2비트
         * 값 그대로).  `TAG_EMPTY` 는 0 이고 그 값이 다른 빌드에서는 **VALID** 를
         * 뜻한다.  표준 16비트 태그워드를 만들어 `x87_settag()` 에 넘기면 빌드가
         * 알아서 자기 인코딩으로 바꾼다.  (되읽기 검사가 이걸 FTW=ff 로 잡았다.) */
        x87_settag(tw16);
        cpu_state.ismmx = (uint8_t) mmx;
    }

    /* ★되읽기.  «파일에서 읽었다» 와 «에뮬레이터에 들어갔다» 는 다른 주장이고,
     * 뒤엣것만이 이 함수의 목적이다.  둘이 다르면 여기서 바로 보인다. */
    {
        uint16_t rcw = fpu_softfloat ? i387_get_control_word() : cpu_state.npxc;
        uint16_t rsw = fpu_softfloat ? i387_get_status_word()  : (uint16_t) ((cpu_state.npxs & 0xC7FF) | ((cpu_state.TOP & 7) << 11));
        uint16_t rtw = fpu_softfloat ? fpu_state.tag : x87_gettag();
        pclog("[osa_snap] x87 되읽기: FCW=%04x FSW=%04x FTW=%02x%s\n",
              rcw, rsw, (unsigned) pack_FPU_TW(rtw),
              (rcw == cw && (uint8_t) pack_FPU_TW(rtw) == tag_byte) ? "" : "   ★설치 불일치");
    }
}

static void
cpu_from_hw(const uint8_t *hw, const osa_snap_hdr_t *h)
{
    seg_from_hwst(hw, HWST_ES, &cpu_state.seg_es);
    seg_from_hwst(hw, HWST_CS, &cpu_state.seg_cs);
    seg_from_hwst(hw, HWST_SS, &cpu_state.seg_ss);
    seg_from_hwst(hw, HWST_DS, &cpu_state.seg_ds);
    seg_from_hwst(hw, HWST_FS, &cpu_state.seg_fs);
    seg_from_hwst(hw, HWST_GS, &cpu_state.seg_gs);
    seg_from_hwst(hw, HWST_GDTR, &gdt);
    seg_from_hwst(hw, HWST_LDTR, &ldt);
    seg_from_hwst(hw, HWST_IDTR, &idt);
    seg_from_hwst(hw, HWST_TR, &tr);

    uint64_t q;
#define GETQ(off) (memcpy(&q, hw + (off), 8), q)

    cr2                = (uint32_t) GETQ(HWST_CR2);
    cr4                = (uint32_t) GETQ(HWST_CR4);
    cr3                = (uint32_t) GETQ(HWST_CR3);
    cpu_state.CR0.l    = (uint32_t) GETQ(HWST_CR0);
    dr[7]              = (uint32_t) GETQ(HWST_DR7);
    dr[6]              = (uint32_t) GETQ(HWST_DR6);
    uint32_t rflags    = (uint32_t) GETQ(HWST_RFLAGS);
    cpu_state.flags    = (uint16_t) (rflags & 0xffff);
    cpu_state.eflags   = (uint16_t) (rflags >> 16);
    cpu_state.pc       = (uint32_t) GETQ(HWST_RIP);
    cpu_state.regs[4].l = (uint32_t) GETQ(HWST_RSP);
    cpu_state.regs[0].l = (uint32_t) GETQ(HWST_RAX);
#undef GETQ

    cpu_state.regs[3].l = (uint32_t) h->rbx;
    cpu_state.regs[1].l = (uint32_t) h->rcx;
    cpu_state.regs[2].l = (uint32_t) h->rdx;
    cpu_state.regs[6].l = (uint32_t) h->rsi;
    cpu_state.regs[7].l = (uint32_t) h->rdi;
    cpu_state.regs[5].l = (uint32_t) h->rbp;

    for (int i = 0; i < 4; i++)
        dr[i] = (uint32_t) h->dr[i];

    cpu_state.oldpc  = cpu_state.pc;
    cpu_state.ea_seg = &cpu_state.seg_ds;
    cpu_state.abrt   = 0;

    /* ── 파생 캐시 재유도: use32 / stack32 ──────────────────────────────────
     * 이 둘은 CS/SS **디스크립터의 D/B 비트**에서 나오는 파생값이다(설계 D4 =
     * 파생 상태는 옮기지 말고 다시 만든다).  그런데 86Box 는 이 값을 CPUX
     * 모듈에만 싣고 있어서, **CPUX 를 안 쓰는 세이버(=OS Adapter)** 의 파일을
     * 실으면 로드 전 값이 그대로 살아남는다.  BIOS 가 리얼모드로 돌던 중에
     * 그래프트하면 `stack32 = 0` 인 채로 32비트 보호모드 게스트가 재개된다.
     *
     * ★실측한 증상(2026-08-15): 모든 PUSH 가 **SP(16비트)** 로 나가 선형
     * `ss.base + SP` 의 저위 메모리에 떨어지고 ESP 의 상위 반만 남는다.  게스트가
     * `[esp+n]` 으로 되읽으면 32비트 실효주소라 **자기가 방금 민 값을 못 본다**.
     * Win95 VMM 의 IDT 트램폴린(`C0004134: call C00010E4`)이 복귀주소를 못 읽어
     * 벡터를 쓰레기로 계산하고, 그 벡터로 디스패치 테이블을 때려 매핑 없는
     * 주소에서 #PF 가 무한 반복된다.
     *
     * ∴ 디스크립터에서 다시 유도한다.  CPUX 가 있는 파일에서도 값은 같아야
     * 하므로(같지 않으면 그 파일이 모순이다) 무조건 재계산이 안전하다. */
    {
        int pmode = (cpu_state.CR0.l & 1) && !(cpu_state.eflags & 0x0002 /* VM */);
        int u32   = pmode && (cpu_state.seg_cs.ar_high & 0x40);
        int s32   = pmode && (cpu_state.seg_ss.ar_high & 0x40);
        if (use32 != (u32 ? 0x300 : 0) || stack32 != s32)
            pclog("[osa_snap] 파생 캐시 재유도: use32 %d->%d, stack32 %d->%d "
                  "(CS.ar_high=%02x SS.ar_high=%02x)\n",
                  use32 ? 1 : 0, u32 ? 1 : 0, stack32, s32,
                  cpu_state.seg_cs.ar_high, cpu_state.seg_ss.ar_high);
        use32   = u32 ? 0x300 : 0;
        stack32 = s32;
        cpu_cur_status &= ~(CPU_STATUS_USE32 | CPU_STATUS_STACK32);
        if (u32)
            cpu_cur_status |= CPU_STATUS_USE32;
        if (s32)
            cpu_cur_status |= CPU_STATUS_STACK32;
        oldcpl = (cpu_state.seg_cs.access >> 5) & 3;   /* 파생: CS 디스크립터의 DPL */
    }

    /* ── CPUX 가 없는 파일 (= OS Adapter 가 쓴 것) ────────────────────────────
     * 없다고 조용히 넘어가면 «로드 전 값» 이 게스트 상태 행세를 한다.  되살릴 수
     * 있는 것은 여기서 되살리고, 못 되살리는 것은 한 줄로 말한다.  침묵이 이
     * 부류에서 가장 비싼 실패다 — `stack32` 가 그렇게 하루를 먹었다. */
    if (!osa_cpux_had_x87)
        x87_from_fxsave(hw + HWST_FPU);   /* ★hw_state 에 있다.  CPUX 없이도 복원된다 */
    if (!osa_cpux_seen) {
        pclog("[osa_snap] CPUX 없음 — x87 은 fxsave 로 복원, use32/stack32/oldcpl 은 "
              "디스크립터에서 재유도.  ★복원 안 되는 것: MSR · SMM(base/in/line) · "
              "86Box 사이클 회계(cycles/cycles_main/fast_off).  앞의 둘은 스키마 갭 "
              "(M4), 뒤의 것은 86Box 자기 것이라 한 프레임 안에 스스로 낫는다.\n");
    }
}

static void
cpux_fill(osa_cpux_t *c)
{
    memset(c, 0, sizeof(*c));
    c->tsc = tsc;
    for (int i = 0; i < 8; i++) {
        c->st[i]  = cpu_state.ST[i];
        c->tag[i] = cpu_state.tag[i];
        c->mm[i]  = cpu_state.MM[i].q;
    }
    c->top    = cpu_state.TOP;
    c->npxc   = cpu_state.npxc;
    c->npxs   = cpu_state.npxs;
    c->x87op = x87_op; /* 매크로 = cpu_state.x87_op */
    c->ismmx  = cpu_state.ismmx;

    c->cpu_cur_status = cpu_cur_status;
    c->use32          = use32;
    c->stack32        = stack32;
    c->oldcpl         = oldcpl;

    c->smm_in   = in_smm;
    c->smm_base = smbase;
    c->smm_line = smi_line;

    for (int i = 0; i < 4; i++)
        c->dr4567[i] = dr[4 + i];
    c->cyc      = cycles;
    c->cyc_main = cycles_main;
    c->fast_off_count = cpu_fast_off_count;
    c->fast_off_val   = cpu_fast_off_val;
    c->fast_off_flags = cpu_fast_off_flags;
    c->msr = msr;
}


/* ── CPUX v2 — 중립적인 (index, value) MSR 목록 ─────────────────────────────
 *
 * v1 은 86Box 의 `msr_t` 를 통째로 실었다.  그건 «다른 기계의 사적 레이아웃을
 * 베낀 것» 이라, 어느 쪽이 레지스터를 하나 더하는 순간 조용히 썩는다.  v2 는
 * 상대 축(OS Adapter)이 다시 자른 스키마이고 각 축이 **자기** MSR 상태를 이
 * 목록으로 옮긴다 — 아래 매핑이 86Box 쪽에 있는 이유가 그것이다.  필드 이름이
 * 바뀌면 여기서 컴파일이 깨진다(다른 축에서 0 이 되는 대신).
 *
 * 목록에 없는 인덱스는 «그 CPU 에 그 레지스터가 없다» 는 뜻이지 «값이 0» 이
 * 아니다.  그래서 못 알아본 인덱스는 조용히 넘긴다 — 덮어쓰지 않는다. */
#pragma pack(push, 1)
typedef struct {
    uint64_t tsc;
    uint32_t smm_base;
    uint8_t  smm_in;
    uint8_t  smm_line;
    uint8_t  pad[2];
    uint32_t msr_count;
} osa_cpux2_hdr_t;
typedef struct {
    uint32_t index;
    uint32_t pad;
    uint64_t value;
} osa_cpux2_ent_t;
#pragma pack(pop)

static int
osa_cpux2_set_msr(uint32_t index, uint64_t v)
{
    switch (index) {
        case 0x0000001b: msr.apic_base = v; return 1;
        case 0x00000020: msr.ecx20 = v; return 1;
        case 0x00000033: msr.test_ctl = (uint32_t) v; return 1;
        case 0x00000079: msr.bios_updt = v; return 1;
        case 0x00000088: case 0x00000089:
        case 0x0000008a: case 0x0000008b:
            msr.bbl_cr_dx[index - 0x88] = v; return 1;
        case 0x000000c1: msr.perfctr[0] = v; return 1;
        case 0x000000c2: msr.perfctr[1] = v; return 1;
        case 0x000000fe: msr.mtrr_cap = v; return 1;
        case 0x00000116: msr.bbl_cr_addr = v; return 1;
        case 0x00000118: msr.bbl_cr_decc = v; return 1;
        case 0x00000119: msr.bbl_cr_ctl = v; return 1;
        case 0x0000011a: msr.bbl_cr_trig = v; return 1;
        case 0x0000011b: msr.bbl_cr_busy = v; return 1;
        case 0x0000011e: msr.bbl_cr_ctl3 = v; return 1;
        case 0x00000174: msr.sysenter_cs = (uint16_t) v; return 1;
        case 0x00000175: msr.sysenter_esp = (uint32_t) v; return 1;
        case 0x00000176: msr.sysenter_eip = (uint32_t) v; return 1;
        case 0x0000017b: msr.mcg_ctl = v; return 1;
        case 0x00000186: msr.evntsel[0] = v; return 1;
        case 0x00000187: msr.evntsel[1] = v; return 1;
        case 0x000001d9: msr.debug_ctl = (uint32_t) v; return 1;
        case 0x000001e0: msr.rob_cr_bkuptmpdr6 = (uint32_t) v; return 1;
        case 0x00000250: msr.mtrr_fix64k_8000 = v; return 1;
        case 0x00000258: msr.mtrr_fix16k_8000 = v; return 1;
        case 0x00000259: msr.mtrr_fix16k_a000 = v; return 1;
        case 0x00000277: msr.pat = v; return 1;
        case 0x000002ff: msr.mtrr_deftype = v; return 1;
        default:
            if (index >= 0x200 && index <= 0x20f) {   /* 가변 MTRR 쌍 */
                if (index & 1) msr.mtrr_physmask[(index - 0x200) >> 1] = v;
                else           msr.mtrr_physbase[(index - 0x200) >> 1] = v;
                return 1;
            }
            if (index >= 0x268 && index <= 0x26f) {   /* 고정 4K MTRR */
                msr.mtrr_fix4k[index - 0x268] = v;
                return 1;
            }
            return 0;
    }
}

static void
cpux2_apply(const uint8_t *b, uint32_t size)
{
    if (size < sizeof(osa_cpux2_hdr_t)) {
        pclog("[osa_snap] CPUX v2 runt (%u B) — 건너뜀\n", size);
        return;
    }
    const osa_cpux2_hdr_t *h = (const osa_cpux2_hdr_t *) b;
    const osa_cpux2_ent_t *e = (const osa_cpux2_ent_t *) (b + sizeof *h);
    uint32_t avail = (size - (uint32_t) sizeof *h) / (uint32_t) sizeof *e;
    uint32_t n     = h->msr_count < avail ? h->msr_count : avail;

    uint32_t ok = 0, unknown = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (e[i].index == 0x10)      /* TSC 는 헤더가 정본 */
            continue;
        if (osa_cpux2_set_msr(e[i].index, e[i].value)) ok++; else unknown++;
    }
    /* SMM 은 아키텍처 상태다 — 어느 축이 썼든 게스트의 것. */
    if (h->smm_base) smbase = h->smm_base;
    in_smm   = h->smm_in;
    smi_line = h->smm_line;

    pclog("[osa_snap] CPUX v2: MSR %u 적용, %u 미상; smbase=%08x in_smm=%d\n",
          ok, unknown, (unsigned) smbase, in_smm);
}

/* `native` = 이 파일을 86Box 자신이 썼나 (헤더의 backend_id — D6).
 *
 * ★CPUX 에는 성격이 다른 두 부류가 섞여 있다:
 *   (A) **아키텍처 상태** — TSC · MSR · SMM.  어느 축이 썼든 게스트의 것이므로
 *       항상 적용한다.
 *   (B) **86Box 내부 상태** — x87 의 86Box 표현 · `cpu_cur_status`/`use32`/
 *       `stack32`/`oldcpl` · 사이클 회계.  상대 축은 이 표현을 갖고 있지 않아
 *       0 을 싣는다.  그 0 을 그대로 설치하면 «복원» 이 아니라 **파괴**다
 *       (`stack32 = 0` 이 정확히 그렇게 하루를 먹었다 — fbe4e695).
 *
 * ∴ (B)는 native 파일에서만 적용한다.  교차 로드에서는 x87 은 hw_state 의
 * fxsave 가, 실행 컨텍스트는 디스크립터 재유도가, 사이클은 86Box 자신의 회계가
 * 각각 답한다. */
static void
cpux_apply(const osa_cpux_t *c, int native)
{
    /* ── (A) 아키텍처 상태 — 항상 ──────────────────────────────────────── */
    /* tsc 는 헤더가 정본 — 여기서 다시 쓰면 리베이스와 어긋난다. */
    in_smm   = c->smm_in;
    smbase   = c->smm_base;
    smi_line = c->smm_line;
    msr = c->msr;

    if (!native) {
        pclog("[osa_snap] CPUX(교차): MSR·SMM 만 적용한다.  x87 은 fxsave 가, "
              "use32/stack32/oldcpl 은 디스크립터 재유도가, 사이클 회계는 86Box "
              "자신이 답한다 (상대 축은 그 표현을 안 싣는다).\n");
        return;
    }

    /* ── (B) 86Box 내부 상태 — native 파일에서만 ───────────────────────── */
    osa_cpux_had_x87 = 1;
    for (int i = 0; i < 8; i++) {
        cpu_state.ST[i]  = c->st[i];
        cpu_state.tag[i] = c->tag[i];
        cpu_state.MM[i].q = c->mm[i];
    }
    cpu_state.TOP    = c->top;
    cpu_state.npxc   = c->npxc;
    cpu_state.npxs   = c->npxs;
    x87_op = c->x87op;
    cpu_state.ismmx  = c->ismmx;

    cpu_cur_status = c->cpu_cur_status;
    use32          = c->use32;
    stack32        = c->stack32;
    oldcpl         = c->oldcpl;

    for (int i = 0; i < 4; i++)
        dr[4 + i] = c->dr4567[i];
    cycles      = c->cyc;
    cycles_main = c->cyc_main;
    cpu_fast_off_count = c->fast_off_count;
    cpu_fast_off_val   = c->fast_off_val;
    cpu_fast_off_flags = c->fast_off_flags;
}

/* ================================================================== */
/* 게스트 RAM — 페이지 RLE                                              */
/* ================================================================== */

static int
page_is_zero(const uint8_t *p)
{
    const uint64_t *q = (const uint64_t *) p;
    for (unsigned i = 0; i < OSA_SNAP_PAGE_SIZE / sizeof(uint64_t); i++)
        if (q[i])
            return 0;
    return 1;
}

static void
ram_save_rle(osa_io_t *io, const uint8_t *src, uint64_t total_bytes)
{
    const uint64_t total_pages = total_bytes / OSA_SNAP_PAGE_SIZE;
    uint64_t       idx         = 0;

    while (idx < total_pages && !io->err) {
        uint64_t z = 0;
        while (idx + z < total_pages && page_is_zero(src + (idx + z) * OSA_SNAP_PAGE_SIZE))
            z++;
        uint64_t d = 0;
        while (idx + z + d < total_pages && !page_is_zero(src + (idx + z + d) * OSA_SNAP_PAGE_SIZE))
            d++;

        uint32_t rec[2] = { (uint32_t) z, (uint32_t) d };
        ow(io, rec, sizeof(rec));
        if (d)
            ow(io, src + (idx + z) * OSA_SNAP_PAGE_SIZE, (size_t) (d * OSA_SNAP_PAGE_SIZE));
        idx += z + d;
    }
}

static void
ram_load_rle(osa_io_t *io, uint8_t *dst, uint64_t total_bytes)
{
    const uint64_t total_pages = total_bytes / OSA_SNAP_PAGE_SIZE;
    uint64_t       idx         = 0;

    while (idx < total_pages && !io->err) {
        uint32_t rec[2];
        orr(io, rec, sizeof(rec));
        if (io->err)
            return;
        uint64_t z = rec[0];
        uint64_t d = rec[1];
        if (idx + z + d > total_pages) {
            io->err = 1;
            return;
        }
        if (z)
            memset(dst + idx * OSA_SNAP_PAGE_SIZE, 0, (size_t) (z * OSA_SNAP_PAGE_SIZE));
        if (d)
            orr(io, dst + (idx + z) * OSA_SNAP_PAGE_SIZE, (size_t) (d * OSA_SNAP_PAGE_SIZE));
        idx += z + d;
    }
}

/* ================================================================== */
/* 타이머 위상 진단 (OSA_SNAP_TIMERS=1)                                 */
/*                                                                     */
/* 재생 게이트가 «몇 사이클 어긋난다» 까지는 말해 주는데, 어느 장치의     */
/* 타이머 때문인지는 말해 주지 않는다.  86Box 의 슬라이스 길이는          */
/* (timer_target - tsc) + 1 이라 타이머 하나의 위상이 곧 실행 길이다.     */
/* 저장 직후와 로드 직후에 같은 목록을 찍어 놓고 대조하면, 아직 담기지     */
/* 않은 타이머가 바로 드러난다.  callback 함수 포인터가 그 타이머의        */
/* 정체다 — nm 으로 심볼을 찾으면 어느 장치인지 나온다.                   */
/* ================================================================== */

extern pc_timer_t *timer_head;

/* ★TSC 를 되감으면 타이머 목록 전체가 어긋난다.
 *
 * pc_timer_t 의 ts_integer 는 TSC 에 대한 «절대» 타임스탬프다.  스냅샷이
 * tsc 를 저장 시점 값으로 되돌리는 순간, 살아 있는 타이머들은 전부 그 차이만큼
 * 미래로 밀린다(실측: 로드 직후 12개 전부 +481,440,000).  86Box 의 슬라이스
 * 길이가 (timer_target - tsc) + 1 이므로 이건 곧 실행이 어긋난다는 뜻이다.
 *
 * 장치별로 풀 문제가 아니라 엔진 문제다 — 같은 delta 로 목록 전체를 옮기면
 * 모든 상대 위상이 그대로 보존된다.  정렬 순서도 전부 같은 값을 더하므로
 * 유지된다. */
static int osa_timers_rebased = 0;

int
osa_snap_timers_rebased(void)
{
    return osa_timers_rebased;
}

static void
osa_snap_rebase_timers(int64_t delta)
{
    int n = 0;
    for (pc_timer_t *t = timer_head; t; t = t->next, n++)
        t->ts_integer = (uint64_t) ((int64_t) t->ts_integer + delta);
    if (timer_head)
        timer_target = timer_head->ts_integer;
    osa_timers_rebased = 1;
    pclog("[osa_snap] 타이머 %d개를 %+lld 사이클 리베이스\n", n, (long long) delta);
}

static void
osa_snap_dump_timers(const char *when)
{
    if (!getenv("OSA_SNAP_TIMERS"))
        return;
    int n = 0;
    pclog("[osa_timers] %s tsc=%llu target=%llu\n", when,
          (unsigned long long) tsc, (unsigned long long) timer_target);
    for (pc_timer_t *t = timer_head; t && n < 64; t = t->next, n++) {
        int64_t rem = (int64_t) (t->ts_integer - tsc);
        pclog("[osa_timers]   cb=%p priv=%p flags=%d rem=%lld frac=%u\n",
              (void *) (uintptr_t) t->callback, t->priv, t->flags,
              (long long) rem, t->ts_frac);
    }
    pclog("[osa_timers] %s: %d개\n", when, n);
}

int
osa_snap_write_pages_rle(FILE *f, const uint8_t *src, uint64_t total_bytes)
{
    osa_io_t io = { f, 0 };
    ram_save_rle(&io, src, total_bytes);
    return io.err ? -1 : 0;
}

int
osa_snap_read_pages_rle(FILE *f, uint8_t *dst, uint64_t total_bytes)
{
    osa_io_t io = { f, 0 };
    ram_load_rle(&io, dst, total_bytes);
    return io.err ? -1 : 0;
}

/* ================================================================== */
/* Save / Load                                                          */
/* ================================================================== */

static uint64_t
guest_ram_bytes(void)
{
    /* mem_size 는 KB 단위.  RLE 는 페이지 정렬을 요구한다. */
    uint64_t n = (uint64_t) mem_size * 1024ull;
    return n & ~(uint64_t) (OSA_SNAP_PAGE_SIZE - 1);
}

/* 장치 모듈은 한 번만 등록한다.  ops 는 호출 시점에 전역/priv 를 찾아가므로
 * 머신 init 보다 먼저 등록돼도 안전하다. */
static void
osa_snap_devices_once(void)
{
    static int done = 0;
    if (!done) {
        done = 1;
        osa_snap_devices_register();
    }
}

int
osa_snap_save(const char *path)
{
    osa_io_t io = { NULL, 0 };

    osa_cpux_seen = osa_cpux_had_x87 = 0;   /* 파일마다 다시 묻는다 */
    osa_snap_devices_once();

    io.f = plat_fopen((char *) path, "wb");
    if (!io.f) {
        pclog("[osa_snap] save: cannot open %s\n", path);
        return -1;
    }

    osa_snap_hdr_t h;
    memset(&h, 0, sizeof(h));
    h.magic      = OSA_SNAP_MAGIC;
    h.version    = OSA_SNAP_VERSION;
    h.slot_id    = 0;
    h.valid      = 1;
    h.backend_id = OSA_SNAP_BACKEND_86BOX;
    /* 게스트 TSC.  OS Adapter 는 여기에 «저장 시각의 호스트 TSC» 를 넣는데,
     * 86Box 에선 그게 곧 게스트 TSC 이고 재개에 필요한 값이다. */
    h.timestamp_tsc = tsc;
    {
        time_t     now = time(NULL);
        struct tm  tmv;
        localtime_r(&now, &tmv);
        strftime(h.saved_time_str, sizeof(h.saved_time_str), "%Y-%m-%d %H:%M:%S", &tmv);
        h.save_wall_seconds = (uint64_t) now;
    }

    /* ── 게스트가 보는 CPU 서술 ──────────────────────────────────────────
     * ★cpu_s / cpu_table 을 읽어 «서술» 하지 않고, **게스트가 쓰는 그 명령을
     *   그대로 실행**해서 받는다.  CPUID 결과는 cpu_type 별 거대한 switch 로
     *   합성되므로(cpu.c cpu_CPUID), 테이블에서 유추하면 그 합성을 두 번째로
     *   베끼는 것이 되어 조용히 갈린다.  cpu_CPUID() 는 EAX 를 입력으로 받아
     *   EAX-EDX 를 덮으므로 레지스터 파일을 잠깐 빌렸다가 되돌려 놓는다.  */
    {
        const uint32_t sEAX = EAX, sEBX = EBX, sECX = ECX, sEDX = EDX;

        EAX = 0;
        cpu_CPUID();
        h.cpu_vendor[0] = EBX;
        h.cpu_vendor[1] = EDX;
        h.cpu_vendor[2] = ECX;

        EAX = 1;
        cpu_CPUID();
        h.cpu_signature    = EAX;
        h.cpu_features_edx = EDX;
        h.cpu_features_ecx = ECX;

        EAX = sEAX;
        EBX = sEBX;
        ECX = sECX;
        EDX = sEDX;
    }
    /* 86Box 의 tsc 는 CPU 클록으로 센다 — rspeed 가 곧 게스트 타임베이스다. */
    h.cpu_tsc_khz = (uint32_t) (cpu_s ? (cpu_s->rspeed / 1000u) : 0u);

    const uint64_t ram_bytes = guest_ram_bytes();
    h.guest_ram_mb          = (uint32_t) (ram_bytes / (1024ull * 1024ull));
    h.vga_vram_mb           = 0; /* M3 에서 VGA 모듈이 채운다 */
    h.hw_state_offset       = OSA_SNAP_HEADER_SIZE;
    h.hw_state_size         = OSA_SNAP_HW_SIZE;
    h.device_section_offset = OSA_SNAP_HEADER_SIZE + OSA_SNAP_HW_SIZE;
    h.memory_size           = ram_bytes;

    uint8_t hw[OSA_SNAP_HW_SIZE];
    cpu_to_hw(hw, &h);

    ow(&io, &h, sizeof(h)); /* file_size / offsets 는 아래에서 다시 쓴다 */
    ow(&io, hw, sizeof(hw));

    /* ---- 디바이스 TLV 스트림 ---- */
    for (osa_snap_ops_t *ops = osa_dev_head; ops && !io.err; ops = ops->next) {
        if (ops->save_stream) {
            /* TLV.size 를 먼저 0 으로 쓰고, 모듈이 쓴 실제 바이트 수를 재서
             * 되돌아가 덮는다 — 페이지 RLE 처럼 크기를 미리 모를 때. */
            osa_snap_tlv_t t = { ops->magic, ops->version,
                                 ops->fingerprint ? ops->fingerprint() : 0, 0 };
            uint64_t thdr = otell(&io);
            ow(&io, &t, sizeof(t));
            uint64_t body = otell(&io);
            if (!io.err && ops->save_stream(io.f) != 0)
                io.err = 1;
            uint64_t endp = otell(&io);
            if (!io.err) {
                t.size = (uint32_t) (endp - body);
                if (fseek(io.f, (long) thdr, SEEK_SET) != 0)
                    io.err = 1;
                ow(&io, &t, sizeof(t));
                if (!io.err && fseek(io.f, (long) endp, SEEK_SET) != 0)
                    io.err = 1;
            }
            continue;
        }
        uint32_t n = ops->size ? ops->size() : 0;
        void    *b = n ? calloc(1, n) : NULL;
        if (n && !b) {
            io.err = 1;
            break;
        }
        if (ops->save)
            ops->save(b);
        osa_snap_tlv_t t = { ops->magic, ops->version,
                             ops->fingerprint ? ops->fingerprint() : 0, n };
        ow(&io, &t, sizeof(t));
        ow(&io, b, n);
        free(b);
    }
    /* CPUX — 엔진 소유 모듈 (레지스트리 밖) */
    {
        osa_cpux_t c;
        cpux_fill(&c);
        osa_snap_tlv_t t = { OSA_CPUX_MAGIC, OSA_CPUX_VERSION, 0, (uint32_t) sizeof(c) };
        ow(&io, &t, sizeof(t));
        ow(&io, &c, sizeof(c));
    }
    /* 종료 sentinel = 0 으로 채운 TLV 헤더 */
    {
        osa_snap_tlv_t z;
        memset(&z, 0, sizeof(z));
        ow(&io, &z, sizeof(z));
    }

    /* ---- EPT shadow ----
     * 86Box 엔 대응물이 없다 (EPT 자체가 없고 ram[] + mem_mapping_t 라우팅이
     * 장치 로드로 다시 유도된다).  ★그렇다고 섹션을 «0 바이트» 로 두면 안 된다 —
     * OS Adapter 로더는 이 오프셋에서 record_count(uint64) 를 먼저 읽으므로,
     * 0 바이트면 바로 뒤 RAM RLE 스트림의 첫 8 바이트를 개수로 오독한다.
     * 컨테이너 규약대로 «레코드 0개» 를 명시적으로 쓴다 = 8 B.  받는 쪽은 그것을
     * «맵에 대해 아무것도 주장하지 않는다» 로 읽는다 (design §미해결 / M4). */
    h.ept_shadow_offset = otell(&io);
    {
        uint64_t record_count = 0;
        ow(&io, &record_count, sizeof(record_count));
    }
    h.ept_shadow_size = otell(&io) - h.ept_shadow_offset;

    /* ---- 게스트 RAM ---- */
    h.memory_offset = otell(&io);
    ram_save_rle(&io, ram, ram_bytes);

    h.file_size = otell(&io);

    /* ---- 헤더 재기록 ---- */
    if (!io.err) {
        if (fseek(io.f, 0, SEEK_SET) != 0)
            io.err = 1;
        else
            ow(&io, &h, sizeof(h));
    }

    if (fclose(io.f) != 0)
        io.err = 1;

    if (io.err) {
        pclog("[osa_snap] save FAILED: %s\n", path);
        return -1;
    }
    osa_snap_dump_timers("save");
    pclog("[osa_snap] saved %s (%llu B, ram %u MB, tsc %llu)\n", path,
          (unsigned long long) h.file_size, h.guest_ram_mb,
          (unsigned long long) h.timestamp_tsc);
    return 0;
}

/* 로드 후 파생 캐시 무효화.  이것들은 저장 대상이 아니라 flush 대상이다
 * (설계 D4) — 파생 상태를 옮기려 들면 반드시 틀어진다. */
static void
osa_snap_invalidate_caches(void)
{
    flushmmucache();
#ifdef USE_DYNAREC
    if (cpu_use_dynarec)
        codegen_reset();
#endif
}

int
osa_snap_load(const char *path)
{
    osa_io_t io = { NULL, 0 };

    osa_snap_devices_once();

    io.f = plat_fopen((char *) path, "rb");
    if (!io.f) {
        pclog("[osa_snap] load: cannot open %s\n", path);
        return -1;
    }

    osa_snap_hdr_t h;
    orr(&io, &h, sizeof(h));
    if (io.err || h.magic != OSA_SNAP_MAGIC) {
        pclog("[osa_snap] load: bad magic in %s\n", path);
        fclose(io.f);
        return -1;
    }
    if (h.version != OSA_SNAP_VERSION) {
        pclog("[osa_snap] load: version %u != %u\n", h.version, OSA_SNAP_VERSION);
        fclose(io.f);
        return -1;
    }
    const uint64_t ram_bytes = guest_ram_bytes();
    if (h.memory_size != ram_bytes) {
        pclog("[osa_snap] load: RAM %llu != %llu — 같은 mem_size 로 띄워라\n",
              (unsigned long long) h.memory_size, (unsigned long long) ram_bytes);
        fclose(io.f);
        return -1;
    }

    /* ★TLV 루프보다 «먼저» TSC 를 되돌리고 타이머를 리베이스한다.
     * 장치 모듈이 자기 타이머를 다시 세울 때 이미 맞는 시간축을 보게 하려면
     * 순서가 이래야 한다.  TSC 는 장치 상태가 아니라 엔진 상태라 헤더에 있다. */
    osa_timers_rebased = 0;
    if (h.timestamp_tsc) {
        int64_t delta = (int64_t) h.timestamp_tsc - (int64_t) tsc;
        tsc           = h.timestamp_tsc;
        if (delta)
            osa_snap_rebase_timers(delta);
    }

    uint8_t hw[OSA_SNAP_HW_SIZE];
    if (fseek(io.f, (long) h.hw_state_offset, SEEK_SET) != 0)
        io.err = 1;
    orr(&io, hw, sizeof(hw));

    /* ---- 디바이스 TLV 스트림 ---- */
    if (fseek(io.f, (long) h.device_section_offset, SEEK_SET) != 0)
        io.err = 1;
    while (!io.err) {
        osa_snap_tlv_t t;
        orr(&io, &t, sizeof(t));
        if (io.err || (t.magic == 0 && t.size == 0))
            break; /* sentinel */

        /* ★TLV 버전을 «무시» 하던 자리 (M4 에서 닫음).  여기서 안 보면 우리가
         * 못 읽는 판의 페이로드를 **조용히 오해석**한다 — OS Adapter 로더는
         * 같은 자리에서 거절하므로 양축이 비대칭이었다.  버전이 다르면 그
         * 모듈만 건너뛴다(= 미구현 모듈과 같은 처리): 축이 둘인 이상 한 모듈이
         * 다른 축보다 한 판 앞서는 일은 계속 생기고, 그 한 건 때문에 나머지를
         * 다 버릴 이유가 없다.  대신 조용히 넘기지 않는다. */
        {
            osa_snap_ops_t *known = NULL;
            for (osa_snap_ops_t *p = osa_dev_head; p; p = p->next) {
                if (p->magic == t.magic) {
                    known = p;
                    break;
                }
            }
            if (known && known->version != t.version) {
                pclog("[osa_snap] ★ %s 교환 레이아웃 v%u (우리는 v%u) — 이 모듈만 "
                      "건너뛴다.  로드된 머신은 그 장치만 «로드 전» 상태다\n",
                      known->name, t.version, known->version);
                if (fseek(io.f, (long) (otell(&io) + t.size), SEEK_SET) != 0)
                    io.err = 1;
                continue;
            }
        }

        {
            osa_snap_ops_t *sops = NULL;
            for (osa_snap_ops_t *p = osa_dev_head; p; p = p->next) {
                if (p->magic == t.magic && p->load_stream) {
                    sops = p;
                    break;
                }
            }
            if (sops) {
                uint64_t body = otell(&io);
                if (sops->load_stream(io.f, t.size) != 0) {
                    pclog("[osa_snap] device %s load_stream failed\n", sops->name);
                    io.err = 1;
                }
                /* 모듈이 정확히 size 를 소비했는지와 무관하게 다음 TLV 위치로. */
                if (!io.err && fseek(io.f, (long) (body + t.size), SEEK_SET) != 0)
                    io.err = 1;
                continue;
            }
        }

        void *b = t.size ? malloc(t.size) : NULL;
        if (t.size && !b) {
            io.err = 1;
            break;
        }
        orr(&io, b, t.size);

        if (!io.err) {
            if (t.magic == OSA_MOWN_MAGIC) {
                /* ★§owned-ranges — 이 GPA 범위의 «내용» 은 장치 모듈이 소유한다.
                 * 교환 포맷의 메모리 섹션은 «게스트가 보는 주소공간» 이라, PAM 이
                 * 꺼진 리전에서는 섀도 DRAM 이 아니라 ROM(장착 안 된 자리는 0)을
                 * 담는다 — 게스트 뷰로는 맞다.  그런데 우리는 게스트 RAM 과 섀도
                 * DRAM 을 **하나의 `ram[]`** 에 들고 메모리 섹션을 TLV 뒤에 적용하므로,
                 * 그 0 이 44FX 모듈이 방금 되살린 섀도를 지운다.
                 * 실측 2026-08-15: 0xC8000-0xDFFFF 96 KB 가 통째로 0 이 되고 게스트가
                 * 전진하지 못했다.  보내는 쪽이 이제 그 범위를 선언하므로, 여기서는
                 * 메모리 섹션을 그 위에 덮지 않기만 하면 된다. */
                uint32_t n = 0;
                if (t.size >= 4) {
                    memcpy(&n, b, 4);
                    if (n > OSA_MOWN_MAX) n = OSA_MOWN_MAX;
                    if (t.size >= 4 + n * 24u) {
                        /* 덮어쓰기가 아니라 덧붙이기 — 받는 쪽 모듈(SMM 등)이 이미
                         * 선언해 둔 범위를 지우면 안 된다. */
                        for (uint32_t i2 = 0; i2 < n; i2++) {
                            uint64_t g, s;
                            memcpy(&g, b + 4 + i2 * 24 + 0, 8);
                            memcpy(&s, b + 4 + i2 * 24 + 8, 8);
                            osa_snap_declare_owned(g, s);
                        }
                        pclog("[osa_snap] §owned-ranges: %u 개 — 메모리 섹션을 그 위에 "
                              "덮지 않는다\n", n);
                    }
                }
            } else if (t.magic == OSA_CPUX_MAGIC) {
                if (t.version >= 2) {
                    cpux2_apply(b, t.size);
                    osa_cpux_seen = 1;
                } else if (t.size == sizeof(osa_cpux_t)) {
                    cpux_apply((const osa_cpux_t *) b, h.backend_id == OSA_SNAP_BACKEND_86BOX);
                    osa_cpux_seen = 1;
                }
                else
                    pclog("[osa_snap] CPUX v%u size %u != %zu — 건너뜀\n", t.version,
                          t.size, sizeof(osa_cpux_t));
            } else {
                osa_snap_ops_t *ops = NULL;
                for (osa_snap_ops_t *p = osa_dev_head; p; p = p->next) {
                    if (p->magic == t.magic) {
                        ops = p;
                        break;
                    }
                }
                if (ops && ops->load) {
                    if (ops->load(b, t.size) != 0) {
                        pclog("[osa_snap] device %s load failed\n", ops->name);
                        io.err = 1;
                    }
                } else {
                    /* 우리가 아직 안 만든 모듈.  ★조용히 넘기면 «호환됨» 으로
                     * 보이는 반쪽 로드가 되므로 반드시 남긴다. */
                    pclog("[osa_snap] ★ 미구현 모듈 '%c%c%c%c' %u B — 건너뜀\n",
                          (char) (t.magic & 0xff), (char) ((t.magic >> 8) & 0xff),
                          (char) ((t.magic >> 16) & 0xff), (char) ((t.magic >> 24) & 0xff),
                          t.size);
                }
            }
        }
        free(b);
    }

    /* ---- 게스트 RAM ---- */
    /* §owned-ranges — 선언된 범위는 소유 모듈이 이미 되살렸다.  로더는 선형 쓰기라
     * 범위를 건너뛰게 만들기보다, 뜬 뒤 되돌리는 편이 단순하고 순서에 무관하다. */
    uint8_t *mown_keep[OSA_MOWN_MAX] = { NULL };
    for (uint32_t i = 0; i < osa_mown_n; i++) {
        uint64_t g = osa_mown[i].gpa, n = osa_mown[i].size;
        if (ram == NULL || n == 0 || g + n > ram_bytes) continue;
        mown_keep[i] = (uint8_t *) malloc((size_t) n);
        if (mown_keep[i]) memcpy(mown_keep[i], ram + g, (size_t) n);
    }

    if (!io.err && fseek(io.f, (long) h.memory_offset, SEEK_SET) != 0)
        io.err = 1;
    ram_load_rle(&io, ram, ram_bytes);

    for (uint32_t i = 0; i < osa_mown_n; i++) {
        if (!mown_keep[i]) continue;
        memcpy(ram + osa_mown[i].gpa, mown_keep[i], (size_t) osa_mown[i].size);
        free(mown_keep[i]);
    }

    /* 게스트 BDA 는 이제야 의미가 있다 — 눌린 채 굳은 모디파이어를 여기서 푼다.
     * (OS Adapter 의 디버그 콘솔에서 뜬 스냅샷은 Ctrl+Alt 가 눌린 채로 온다.) */
    if (!io.err) {
        extern void osa_kbc_release_stuck_modifiers(void);
        osa_kbc_release_stuck_modifiers();
    }

    fclose(io.f);

    if (io.err) {
        pclog("[osa_snap] load FAILED (부분 적용됨): %s\n", path);
        return -1;
    }

    /* CPU 는 TLV(CPUX) 뒤에 적용한다 — CPUX 가 cpu_cur_status 등 파생값을
     * 덮어쓰므로 아키텍처 상태를 나중에 얹어야 순서가 맞다. */
    cpu_from_hw(hw, &h);
    osa_snap_invalidate_caches();

    osa_snap_dump_timers("load");
    pclog("[osa_snap] loaded %s (cs:eip %04X:%08X, tsc %llu)\n", path,
          cpu_state.seg_cs.seg, cpu_state.pc, (unsigned long long) tsc);
    return 0;
}

/* ================================================================== */
/* 왕복 자기검사                                                        */
/* ================================================================== */

/* 두 저장 사이에 게스트가 한 명령도 안 돌았는데도 달라지는 필드들.
 * 시각 도장뿐이다 — 그 밖에 다른 게 나오면 그건 마스킹할 게 아니라 버그다. */
static int
volatile_hdr_field(uint64_t off)
{
    return (off >= 20 && off < 28)      /* save_wall_seconds */
        || (off >= 316 && off < 340);   /* saved_time_str    */
}

static const char *
section_of(const osa_snap_hdr_t *h, uint64_t off)
{
    if (off < OSA_SNAP_HEADER_SIZE)
        return "header";
    if (off < h->device_section_offset)
        return "hw_state";
    if (off < h->ept_shadow_offset)
        return "devices";
    if (off < h->memory_offset)
        return "ept_shadow";
    return "memory";
}

/* 두 스냅샷 파일을 바이트 비교한다.  다른 바이트 수를 돌려주고, 처음 몇 개는
 * 어느 섹션인지와 함께 찍는다.  0 = 동일. */
static int
osa_snap_cmp(const char *pa, const char *pb, const char *what)
{
    FILE *fa = plat_fopen((char *) pa, "rb");
    FILE *fb = plat_fopen((char *) pb, "rb");
    if (!fa || !fb) {
        if (fa)
            fclose(fa);
        if (fb)
            fclose(fb);
        pclog("[osa_snap] %s: 비교 파일을 못 연다\n", what);
        return -1;
    }

    osa_snap_hdr_t h;
    memset(&h, 0, sizeof(h));
    if (fread(&h, 1, sizeof(h), fa) != sizeof(h)) {
        fclose(fa);
        fclose(fb);
        return -1;
    }
    rewind(fa);

    enum { CHUNK = 64 * 1024 };
    uint8_t *ba = malloc(CHUNK);
    uint8_t *bb = malloc(CHUNK);
    if (!ba || !bb) {
        free(ba);
        free(bb);
        fclose(fa);
        fclose(fb);
        return -1;
    }

    uint64_t off       = 0;
    int      diffs     = 0;
    uint64_t first_off = 0;
    for (;;) {
        size_t na = fread(ba, 1, CHUNK, fa);
        size_t nb = fread(bb, 1, CHUNK, fb);
        if (na != nb) {
            pclog("[osa_snap] %s: 길이가 다르다 (@%llu)\n", what,
                  (unsigned long long) off);
            diffs++;
            break;
        }
        if (!na)
            break;
        for (size_t i = 0; i < na; i++) {
            if (ba[i] == bb[i])
                continue;
            uint64_t o = off + i;
            if (o < OSA_SNAP_HEADER_SIZE && volatile_hdr_field(o))
                continue;
            if (!diffs)
                first_off = o;
            diffs++;
            if (diffs <= 12) {
                pclog("[osa_snap] %s DIFF @0x%llX (%s): %02X != %02X\n", what,
                      (unsigned long long) o, section_of(&h, o), ba[i], bb[i]);
            }
        }
        off += na;
    }

    free(ba);
    free(bb);
    fclose(fa);
    fclose(fb);

    if (diffs)
        pclog("[osa_snap] ★ %s FAIL: %d 바이트 불일치, 첫 지점 0x%llX (%s)\n", what,
              diffs, (unsigned long long) first_off, section_of(&h, first_off));
    else
        pclog("[osa_snap] ✓ %s PASS: %llu B 바이트 동일\n", what,
              (unsigned long long) off);
    return diffs;
}

int
osa_snap_selfcheck(const char *dir)
{
    char pa[OSA_SNAP_PATH_MAX];
    char pb[OSA_SNAP_PATH_MAX];

    if (!dir || !dir[0])
        dir = "/tmp";
    snprintf(pa, sizeof(pa), "%s/osa_snap_check_a.bin", dir);
    snprintf(pb, sizeof(pb), "%s/osa_snap_check_b.bin", dir);

    if (osa_snap_save(pa) != 0)
        return -1;

    /* ★섭동.  이게 없으면 load 가 아무것도 안 해도 A == B 라 게이트가 통과한다 —
     * «저장은 되는가» 만 재고 «복원은 되는가» 는 못 재는 반쪽 게이트가 된다.
     * 각 섹션에서 한 곳씩 뒤집어, 로드가 실제로 그 섹션을 덮어쓰는지 강제한다. */
    ram[0x500] ^= 0xff;                       /* memory 섹션 */
    cpu_state.regs[1].l ^= 0xa5a5a5a5u;       /* 헤더 GPR (ECX) */
    cpu_state.pc ^= 0x1000u;                  /* hw_state (RIP) */

    /* ★tsc 섭동은 타이머 목록도 같이 끌고 가야 «tsc 만» 을 뒤집는 게 된다.
     *
     * pc_timer_t 의 ts_integer 는 tsc 에 대한 절대값이라, tsc 만 +1234 하면
     * 살아 있는 타이머 전부의 «남은 시간» 이 1234 사이클 줄어든다.  로드의
     * 리베이스는 그 시점의 남은 시간을 보존하므로 이 줄어듦은 되돌아오지
     * 않는다 — 즉 섭동이 tsc 를 넘어 타이머 위상까지 영구히 바꾼다.
     * 타이머 위상을 페이로드에 싣는 모듈(CMOS 의 초 안 위상)이 생기자마자
     * 이게 «로드가 복원 못 한 상태» 로 보고돼 게이트가 빨간불을 켰다.
     * 목록을 같은 부호로 함께 옮기면 남은 시간이 그대로라, 게이트는 여전히
     * «tsc 를 헤더에서 되돌리는가» 만 정확히 묻는다. */
    tsc += 1234;                              /* CPUX TLV */
    osa_snap_rebase_timers(1234);

    if (osa_snap_load(pa) != 0)
        return -1;

    /* 음성 대조.  «한 번도 빨간불을 못 본 게이트» 는 게이트가 아니다 — 비교
     * 루프가 조용히 망가져도 계속 PASS 를 찍는다.  OSA_SNAP_CHECK_NEGATIVE=1 이면
     * 로드 «뒤» 에 뒤집어 B 가 정당하게 달라지게 하고, 그때 FAIL 이 나오는지 본다. */
    if (getenv("OSA_SNAP_CHECK_NEGATIVE")) {
        ram[0x500] ^= 0xff;
        pclog("[osa_snap] selfcheck: 음성 대조 켜짐 — 이 실행은 FAIL 이 정답이다\n");
    }

    if (osa_snap_save(pb) != 0)
        return -1;

    int diffs = osa_snap_cmp(pa, pb, "selfcheck");
    if (diffs != 0)
        return -1;

    /* 통과했으면 비교본은 지운다 — 슬롯 디렉터리에 SNAPn.BIN 과 나란히 남으면
     * 나중에 «이게 뭐였더라» 가 된다.  FAIL 이면 조사해야 하니 남겨 둔다. */
    remove(pa);
    remove(pb);
    return 0;
}

/* ================================================================== */
/* 재생 게이트 — «되감고 다시 달려도 같은 곳에 도착하는가»              */
/*                                                                     */
/* ★왕복(selfcheck)만으로는 장치 모듈을 검증할 수 없다.  왕복은 우리가       */
/* «저장한 바이트» 끼리 비교하는 것이라, 86Box 가 들고 있는데 우리 페이로드에 */
/* 안 담긴 필드는 로드가 통째로 뭉개도 A 와 B 가 같게 나온다.  빠진 상태는     */
/* «앞으로 실행해 봐야» 드러난다.                                         */
/*                                                                     */
/*   A 저장 → N 프레임 실행 → B 저장 → A 로드 → N 프레임 실행 → C 저장       */
/*   B 와 C 가 달라야 할 이유가 없다.  다르면 그 차이는 «A 가 안 담은 상태».  */
/*                                                                     */
/* 86Box 는 프레임마다 고정 사이클을 돌리므로(cpu_exec(rspeed/1000)) 호스트   */
/* 벽시계와 무관하게 결정적이다.  ★단 실행 중 키/마우스를 넣으면 안 된다 —    */
/* 그건 두 실행을 다르게 만드는 진짜 입력이다.                              */
/*                                                                     */
/* pc_run 안에서 pc_run 을 다시 돌릴 수 없으므로 poll 이 프레임마다 한 칸씩   */
/* 진행하는 상태 기계로 만든다.                                            */
/* ================================================================== */

enum {
    REPLAY_IDLE = 0,
    REPLAY_RUN1,
    REPLAY_RUN2
};

static int  replay_state = REPLAY_IDLE;
static int  replay_left;
static int  replay_frames;
static char replay_dir[OSA_SNAP_PATH_MAX];

static void
replay_path(char *out, size_t cap, char which)
{
    snprintf(out, cap, "%s/osa_replay_%c.bin", replay_dir, which);
}

void
osa_snap_request_replay(const char *dir, int frames)
{
    if (replay_state != REPLAY_IDLE) {
        pclog("[osa_snap] replay: 이미 진행중\n");
        return;
    }
    strncpy(replay_dir, (dir && dir[0]) ? dir : "/tmp", sizeof(replay_dir) - 1);
    replay_dir[sizeof(replay_dir) - 1] = '\0';
    replay_frames = (frames > 0) ? frames : 1000;
    replay_left   = -1;   /* poll 이 시작 처리 */
    replay_state  = REPLAY_RUN1;
}

/* 프레임마다 한 번.  0 = 이번 프레임엔 할 일 없음. */
static void
replay_tick(void)
{
    char pa[OSA_SNAP_PATH_MAX];
    char pb[OSA_SNAP_PATH_MAX];
    char pc[OSA_SNAP_PATH_MAX];

    if (replay_state == REPLAY_IDLE)
        return;

    replay_path(pa, sizeof(pa), 'a');
    replay_path(pb, sizeof(pb), 'b');
    replay_path(pc, sizeof(pc), 'c');

    if (replay_state == REPLAY_RUN1) {
        if (replay_left < 0) {   /* 시작 */
            if (osa_snap_save(pa) != 0) {
                replay_state = REPLAY_IDLE;
                return;
            }
            pclog("[osa_snap] replay: A 저장, %d 프레임 실행\n", replay_frames);
            replay_left = replay_frames;
            return;
        }
        if (--replay_left > 0)
            return;
        if (osa_snap_save(pb) != 0 || osa_snap_load(pa) != 0) {
            replay_state = REPLAY_IDLE;
            return;
        }
        pclog("[osa_snap] replay: B 저장 + A 로드, 같은 %d 프레임 재실행\n",
              replay_frames);
        replay_left  = replay_frames;
        replay_state = REPLAY_RUN2;
        return;
    }

    /* REPLAY_RUN2 */
    if (--replay_left > 0)
        return;
    replay_state = REPLAY_IDLE;
    if (osa_snap_save(pc) != 0)
        return;
    if (osa_snap_cmp(pb, pc, "replay") == 0) {
        remove(pa);
        remove(pb);
        remove(pc);
    } else {
        pclog("[osa_snap] replay: 차이 조사용으로 %s / %s / %s 남겨둠\n", pa, pb, pc);
    }
}

/* ================================================================== */
/* 세이프포인트 큐 (모니터 스레드 → 메인 스레드)                          */
/*                                                                     */
/* 모니터 콘솔은 별도 스레드다.  거기서 상태를 직접 만지면 명령 중간을     */
/* 잡는다 — 요청만 걸고 메인 스레드가 pc_run() 진입부에서 수행한다.        */
/* ================================================================== */

static char osa_pend_save[OSA_SNAP_PATH_MAX];
static char osa_pend_load[OSA_SNAP_PATH_MAX];
static char osa_pend_check[OSA_SNAP_PATH_MAX];
static int  osa_pend_check_set = 0;
static char osa_pend_replay_dir[OSA_SNAP_PATH_MAX];
static int  osa_pend_replay_frames = 0;
static int  osa_pend_replay_set = 0;

void
osa_snap_request_save(const char *path)
{
    strncpy(osa_pend_save, path, sizeof(osa_pend_save) - 1);
    osa_pend_save[sizeof(osa_pend_save) - 1] = '\0';
}

void
osa_snap_request_load(const char *path)
{
    strncpy(osa_pend_load, path, sizeof(osa_pend_load) - 1);
    osa_pend_load[sizeof(osa_pend_load) - 1] = '\0';
}

void
osa_snap_request_selfcheck(const char *dir)
{
    strncpy(osa_pend_check, dir ? dir : "", sizeof(osa_pend_check) - 1);
    osa_pend_check[sizeof(osa_pend_check) - 1] = '\0';
    osa_pend_check_set = 1;
}

void
osa_snap_request_replay_q(const char *dir, int frames)
{
    strncpy(osa_pend_replay_dir, dir ? dir : "", sizeof(osa_pend_replay_dir) - 1);
    osa_pend_replay_dir[sizeof(osa_pend_replay_dir) - 1] = '\0';
    osa_pend_replay_frames = frames;
    osa_pend_replay_set    = 1;
}

/* ================================================================== */
/* 수동 트리거 — 인터랙티브 창의 RCtrl 핫키                              */
/* ================================================================== */

static int osa_slot       = 0;
static int osa_title_hold = 0;

/* 화면 피드백.  86Box SDL 프론트엔드엔 토스트 API 가 없어서 창 제목을 쓴다.
 * pc_run 의 주기적 «속도 %» 갱신이 1초 안에 덮어쓰므로, 몇 번의 갱신을
 * 건너뛰게 hold 를 걸어 메시지가 읽을 만큼 남아 있게 한다. */
static void
osa_notify(const char *fmt, ...)
{
    char    buf[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    pclog("[osa_snap] %s\n", buf);
    ui_window_title(buf);
    osa_title_hold = 4;
}

int
osa_snap_title_held(void)
{
    if (osa_title_hold > 0) {
        osa_title_hold--;
        return 1;
    }
    return 0;
}

/* <usr_path>/snapshots — usr_path 는 -P 로 준 VM 디렉터리라 시나리오마다 다르다.
 * 끝에 '/' 가 붙어 오는 경우가 있어 한 번 정규화한다. */
static void
osa_snap_dir(char *out, size_t cap)
{
    size_t n = strlen(usr_path);
    if (n && (usr_path[n - 1] == '/'))
        snprintf(out, cap, "%.*ssnapshots", (int) n, usr_path);
    else
        snprintf(out, cap, "%s/snapshots", usr_path);
}

void
osa_snap_slot_path(char *out, size_t cap, int slot)
{
    char dir[OSA_SNAP_PATH_MAX];
    osa_snap_dir(dir, sizeof(dir));
    snprintf(out, cap, "%s/SNAP%d.BIN", dir, slot);
}

static void
osa_snap_ensure_dir(void)
{
    char dir[OSA_SNAP_PATH_MAX];
    osa_snap_dir(dir, sizeof(dir));
    plat_dir_create(dir);
}

static int
osa_file_exists(const char *path)
{
    FILE *f = plat_fopen((char *) path, "rb");
    if (!f)
        return 0;
    fclose(f);
    return 1;
}

int
osa_snap_hotkey(int is_digit, int digit, int letter)
{
    char path[OSA_SNAP_PATH_MAX];

    if (is_digit) {
        osa_slot = digit;
        osa_snap_slot_path(path, sizeof(path), osa_slot);
        osa_notify("snapshot slot %d %s", osa_slot,
                   osa_file_exists(path) ? "(있음)" : "(빈 슬롯)");
        return 1;
    }

    switch (letter) {
        case 's':
        case 'S':
            osa_snap_ensure_dir();
            osa_snap_slot_path(path, sizeof(path), osa_slot);
            osa_snap_request_save(path);
            osa_notify("snapshot save -> slot %d", osa_slot);
            return 1;
        case 'l':
        case 'L':
            osa_snap_slot_path(path, sizeof(path), osa_slot);
            if (!osa_file_exists(path)) {
                osa_notify("snapshot slot %d 는 비어 있다 — 로드 안 함", osa_slot);
                return 1;
            }
            osa_snap_request_load(path);
            osa_notify("snapshot load <- slot %d", osa_slot);
            return 1;
        case 'k':
        case 'K':
            osa_snap_ensure_dir();
            osa_snap_dir(path, sizeof(path));
            osa_snap_request_selfcheck(path);
            osa_notify("snapshot self-check 요청 (결과는 stdout 의 [osa_snap] 줄)");
            return 1;
        default:
            return 0;
    }
}

void
osa_snap_autoload_arm(void)
{
    const char *p = getenv("OSA_SNAP_LOAD");
    if (p && p[0]) {
        osa_snap_request_load(p);
        pclog("[osa_snap] autoload armed: %s\n", p);
    }
}

void
osa_snap_poll(void)
{
    /* 부팅 직후 자동 로드를 여기서 무장한다.  ★호출자가 아니라 여기인 이유:
     * 이 함수가 도는 자리가 정의상 세이프포인트이자 «머신이 다 섰다» 는 유일한
     * 보증이다 (pc_run() 진입부, 그리고 일시정지 루프).  main() 에서 부르면
     * 장치 init 순서를 눈으로 맞춰야 하고, 그 순서가 바뀌면 조용히 어긋난다.
     *
     * ★그런데 «첫» 세이프포인트는 안 된다 — 거기서 로드하면 재개한 게스트가
     * 곧바로 깨진다(실측: FreeDOS+JemmEx 가 랩된 주소 0000:0020 에서 #UD,
     * 2/2 재현).  첫 폴은 `pc_reset_hard_init()` 을 방금 끝낸 **같은 pc_run()
     * 호출 안**이라 아직 cpu_exec() 슬라이스가 한 번도 안 돌았고, 그래서 리셋이
     * 걸어 둔 장치 타이머가 전부 rem=0 (즉시 만기) 로 줄서 있다 — 측정하면 7개:
     * kbc_at_poll · kbc_at_dev_poll · svga_poll · sound_poll · music_poll ·
     * wavetable_poll · video_update_framerates.  로드는 그것들을 철거하지
     * 않으므로(그건 «교체당한 머신» 의 잔재다,
     * feedback_a_load_must_clean_up_the_machine_it_replaces) 복원된 게스트
     * 위로 한꺼번에 쏟아진다.  슬라이스가 한 번 돌면 그 전이가 소진되고 각
     * 타이머는 제 위상으로 다시 걸린다 — 그래서 **두 번째** 폴부터 무장한다.
     * 버리는 것은 BIOS 1 ms 어치이고 로드가 어차피 덮어쓴다.
     *
     * 숫자가 아니라 «전이가 소진됐나» 가 규약이다.  더 미뤄도(10·100 폴) 결과는
     * 같으므로 이 경계는 «충분한 POST 진행» 이 아니라 그 전이 하나다.
     * OSA_SNAP_LOAD_AT=<n> 으로 다시 이분할 수 있다(0 = 첫 폴 = 알려진 고장). */
    static int  autoload_armed = 0;
    static long autoload_skip  = -1;
    if (!autoload_armed) {
        if (autoload_skip < 0) {
            const char *d = getenv("OSA_SNAP_LOAD_AT");
            autoload_skip = (d && d[0]) ? strtol(d, NULL, 0) : 1;
        }
        if (autoload_skip-- <= 0) {
            autoload_armed = 1;
            osa_snap_autoload_arm();
        }
    }

    /* 저장 쪽 미러 — `OSA_SNAP_SAVE=<파일> OSA_SNAP_SAVE_AT=<n>` 이면 n 번째
     * 폴에서 **한 번** 저장한다(기본 n=0 = 첫 폴).
     *
     * 왜 필요한가: 저장은 여태 모니터 명령으로만 큐에 들어갔고, 사람이 명령을
     * 넣을 수 있을 때는 이미 POST 가 수 초 진행돼 있다.  그래서 이 축에서는
     * «게스트가 0 명령 실행한 기계» 를 뜰 수단이 없었고, OS Adapter 쪽의 같은
     * 지점(`KVM_SNAP_AT_BUDGET`)과 **짝을 맞춘 대조**를 만들 수 없었다.
     *
     * ★첫 폴에서 저장하는 것은 위 §D8 과 다른 이야기다.  D8 은 그 자리에서
     * **로드**하면 리셋이 걸어 둔 rem=0 타이머 7 개가 복원된 게스트 위로
     * 쏟아진다는 것이고, 여기는 그냥 그 순간의 기계를 **읽는다**.  이 함수가
     * 도는 자리는 첫 폴이라도 정의상 세이프포인트다. */
    {
        static int  autosave_init = 0;
        static long autosave_left = -1;   /* <0 = 비활성 */
        if (!autosave_init) {
            autosave_init = 1;
            const char *f = getenv("OSA_SNAP_SAVE");
            if (f && f[0]) {
                const char *n = getenv("OSA_SNAP_SAVE_AT");
                autosave_left = (n && n[0]) ? strtol(n, NULL, 0) : 0;
                pclog("[osa_snap] autosave armed: poll %ld → %s\n", autosave_left, f);
            }
        }
        if (autosave_left == 0) {
            autosave_left = -1;
            osa_snap_save(getenv("OSA_SNAP_SAVE"));
        } else if (autosave_left > 0)
            autosave_left--;
    }

    if (osa_pend_load[0]) {
        char p[OSA_SNAP_PATH_MAX];
        strcpy(p, osa_pend_load);
        osa_pend_load[0] = '\0';
        osa_snap_load(p);
    }
    if (osa_pend_save[0]) {
        char p[OSA_SNAP_PATH_MAX];
        strcpy(p, osa_pend_save);
        osa_pend_save[0] = '\0';
        osa_snap_save(p);
    }
    replay_tick();
    if (osa_pend_replay_set) {
        char p[OSA_SNAP_PATH_MAX];
        strcpy(p, osa_pend_replay_dir);
        int n = osa_pend_replay_frames;
        osa_pend_replay_set = 0;
        osa_snap_request_replay(p[0] ? p : NULL, n);
    }
    if (osa_pend_check_set) {
        char p[OSA_SNAP_PATH_MAX];
        strcpy(p, osa_pend_check);
        osa_pend_check_set = 0;
        /* ★한 poll 안에서 save→load→save 를 끝낸다.  중간에 pc_run 이 돌면
         * 게스트가 명령을 실행해 버려서 «왕복이 상태를 보존했는가» 가 아니라
         * «1 프레임 뒤 상태가 같은가» 를 재게 된다. */
        osa_snap_selfcheck(p[0] ? p : NULL);
    }
}
