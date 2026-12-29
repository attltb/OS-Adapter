/*
 * mmio.h — Memory-Mapped I/O dispatch framework.
 *
 * Devices dynamically register/unregister MMIO trap regions.
 * When an EPT/NPT violation occurs for a registered GPA range,
 * the appropriate callback is invoked instead of treating it as fatal.
 *
 * The device is responsible for both:
 *   1. Setting EPT permissions (e.g. read-only) to trigger NPF exits.
 *   2. Calling mmio_register() / mmio_unregister() to install/remove
 *      the dispatch callback.
 *
 * Both actions should happen together — the device enables the trap
 * when entering a mode that needs it, and disables it when leaving.
 *
 * Design: simple flat table with linear scan.  Expected entry count
 * is very small (1-3 regions), so O(n) lookup is fine.
 */

#ifndef GUEST_MMIO_H
#define GUEST_MMIO_H

#include <efi.h>

struct vcpu;
typedef struct vcpu vcpu_t;   /* forward decl for guest_lin_to_phys */

/*
 * Callback signatures — size-aware (1/2/4 bytes).
 *
 * ★The address a callback receives is the DEVICE-INTERNAL address, not the guest physical one:
 * `iaddr = gpa - base + ibase`, computed once by the dispatcher from the region (`mmio_register`'s
 * `ibase` = the internal address of the region's first byte).  That is the card's address decoder:
 * it decides «this is my window X» once and the device logic sees only its own address space.
 * Windows that alias one internal space (S3 old/new MMIO, the VGA A/B windows) register with the
 * same internal base and share one callback that never asks which window it came through.
 *
 * `ctx` = the device instance the region was registered with (`mmio_register`'s `ctx`) — the first
 * argument, so a device keeps its state behind a pointer instead of a global.
 *
 * Read: returns up to `size` bytes packed little-endian into the
 * UINT32 return value.  Bits above (size*8) must be zero.
 *
 * Write: `value` carries the data little-endian; bits above (size*8)
 * are ignored.  The callback must apply all `size` bytes atomically
 * with respect to side effects (no torn dispatch).
 *
 * Until layer 2 (mini decoder) lands, mmio_dispatch always invokes
 * callbacks with size=1 — the wider sizes are part of the layer-1
 * interface contract so callbacks can be implemented once and not
 * re-touched when the decoder arrives.
 */
typedef UINT32 (JIT_ABI *mmio_read_fn)(void *ctx, UINT32 addr, UINT32 size);   /* §jit-abi — the JIT dev thunk calls it */
typedef void   (JIT_ABI *mmio_write_fn)(void *ctx, UINT32 addr, UINT32 value, UINT32 size);

/*
 * §mmio-bulk — 연속된 원소 여러 개를 «한 번의 조회» 로 장치에 넘기는 선택적 진입점.
 *
 * 왜 있나:
 * S3 ViRGE 의 이미지 전송 포트로 나가는 `rep movsd` 는 dword 하나가 픽셀 4개(4 B)만
 * 나르는데, 그 한 번마다 주소변환 2회 + A/D + 영역탐색 + 디코드 체인을 다시 치른다.
 * 실제 픽셀 작업은 324 ns/dword 중 62~69 ns(~20%)뿐이고 **나머지 80% 가 그 고정비**였다.
 * 런 단위로 넘기면 그 고정비가 런당 한 번으로 접힌다.
 *
 * 계약:
 *   · src 는 호스트 포인터, len 바이트, 원소 크기 esz (len % esz == 0).
 *   · 장치는 [addr, addr+len) 전체를 자기가 «원소 경로와 똑같은 의미로» 처리할 수
 *     있을 때만 TRUE.  조금이라도 다르면 FALSE 를 돌려 호출자가 원소 경로로
 *     떨어지게 한다 — 부분 처리는 금지(호출자가 어디까지 됐는지 알 수 없다).
 *   · 등록은 선택이다.  안 달면 mmio_try_write_bulk 는 언제나 FALSE.
 */
typedef BOOLEAN (*mmio_write_bulk_fn)(void *ctx, UINT32 addr, const UINT8 *src,
                                      UINT32 len, UINT32 esz);

/* ★§dev-direct — 영역 구조체의 콜백 칸 변위.  JIT 의 장치 직행 proc 이 `[region + 변위]` 로 읽어 곧장 부른다
 *   (mmio.c 가 _Static_assert 로 묶는다 — 구조체가 바뀌면 빌드가 터진다). */
#define MMIO_REGION_READ_OFF   16
#define MMIO_REGION_WRITE_OFF  24
#define MMIO_REGION_DELTA_OFF  48   /* UINT32 — iaddr = gpa + delta (ibase − base, 32 비트 랩) */
#define MMIO_REGION_CTX_OFF    56   /* void * — 콜백의 첫 인자 (장치 인스턴스) */
#define MMIO_REGION_DIRECT_OFF 80   /* UINT8 * — §vram-direct 메모리 (NULL = 진짜 장치) */
#define MMIO_REGION_DMASK_OFF  88   /* UINT32 — 그 메모리의 내부 주소 마스크 */
#define MMIO_REGION_CYC_OFF    64   /* UINT16 [2][3] — §pacer 접근 한 번의 모델 사이클: [0 읽기 · 1 쓰기][1 · 2 · 4 바이트] */

/* ★§pacer — 장치의 «버스 시간» (docs/cpu/DESIGN-PACER.md §5.3).  장치 문맥(ctx) 하나에 접근 한 번의 ns 를 폭별로
 *   (1 · 2 · 4 바이트) 등록하면, 그 문맥으로 등록된(될) 영역이 모델 사이클로 바꿔 든다.  값은 카드·버스의 사실이다
 *   (예: 86Box 의 카드 표 — PCI 클럭 수 × 30 ns).  등록이 없으면 0.
 *   청구는 `g_mmio_pace_hook` (페이서가 켜지면 JIT 이 단다) — C 경로는 region_read/write, JIT 직행 썽크는 표를 직접 읽는다. */
void mmio_set_ctx_bus_ns(void *ctx, const UINT16 rd_ns[3], const UINT16 wr_ns[3]);
extern void (*g_mmio_pace_hook)(UINT32 cycles);
/* ★§vbe-dirty — «KVM 더티 로그 밖에서 VRAM 이나 화면 뜻이 바뀌었을 수 있다» 세대.  VGA 포트 쓰기 · MMIO 쓰기 (LAPIC · IOAPIC · HPET 밖) ·
 *   장치 벌크 런 · 엔진 전환 · LFB 슬롯 바뀜 · 스냅샷 로드가 올린다.  렌더러는 이 값이 지난 프레임과 같을 때만 «바뀐 줄만» 그린다 (vbe_render.c). */
extern volatile UINT64 g_vram_ugen;

/* 이미 등록된 영역의 원소 쓰기 콜백을 갈아 끼운다 (장치가 모드별 쓰기 함수를 고를 때). */
void mmio_set_write(int handle, mmio_write_fn fn);
/* §dual-head — FALSE 인 동안 그 영역은 없는 것 (겹친 다른 카드의 영역이 보인다).  술어가 바뀌면 mmio_decode_changed(). */
void mmio_set_decode(int handle, BOOLEAN (*fn)(void), UINT8 rank);   /* rank: 겹치면 작은 쪽 (주 카드 0) */
void mmio_decode_changed(void);


/* 이미 등록된 영역에 벌크 라이터를 단다 (핸들은 mmio_register 가 준 것). */
void mmio_set_write_bulk(int handle, mmio_write_bulk_fn fn);
/* §cpu-local — this region is inside the CPU (the local APIC): it wins over every overlapping bus region. */
void mmio_set_cpu_local(int handle);

/* [gpa, gpa+len) 이 벌크 라이터를 가진 «한» 영역 안에 완전히 들어가면 넘긴다.
 * FALSE = 호출자가 원소 경로로 처리해야 한다 (아무것도 쓰이지 않았다). */
BOOLEAN mmio_try_write_bulk(UINT32 gpa, const UINT8 *src, UINT32 len, UINT32 esz);
UINT32  mmio_bus_cycles(UINT32 gpa, BOOLEAN is_write, UINT32 esz);   /* §pacer — 접근 한 번의 버스 사이클 (장치 아니면 0) */

/* Initialize the MMIO dispatch table. */
void mmio_init(void);

/*
 * Register an MMIO trap region.
 *
 * Called by a device when it enters a mode that requires memory
 * access trapping (e.g. VGA entering planar write mode).
 * The device must also set EPT permissions to trigger the NPF.
 *
 * Returns a handle (>=0) on success, -1 if table is full.
 */
int mmio_register(UINT64 base, UINT64 size, UINT32 ibase, void *ctx,
                  mmio_read_fn read, mmio_write_fn write);

/*
 * Unregister an MMIO trap region by handle.
 *
 * Called by a device when it leaves the trapping mode.
 * The device must also restore EPT permissions to allow direct access.
 */
void mmio_unregister(int handle);

/*
 * Dispatch an NPF exit.
 *
 * Returns TRUE if the access was serviced — by a registered handler, or by
 * the unclaimed-GPA default policy below.  FALSE means the access could not
 * be RECOVERED at all (undecodable instruction, unsupported paging), which
 * is still fatal; "no device owns this address" no longer is.
 */
BOOLEAN mmio_dispatch(UINT64 gpa, BOOLEAN is_write, UINT64 next_rip);

/*
 * Default policy for a GPA no device claims — the ONE definition, shared by
 * both execution engines.
 *
 * The JIT has always had a blanket rule for an access outside guest
 * RAM: reads return 0, writes are offered to the system-flash decoder and
 * otherwise dropped (guest/command.h mem_read / mem_write → guest_himap_*).
 * The NPF path had no such default — it was a pure allowlist, so an access to
 * an address no device models was FATAL.  The two engines therefore disagreed
 * about the same guest instruction, and only the engine mattered: measured on
 * the real Award ROM axis, POST's IOAPIC presence probe at F000:15F2
 * (`mov esi,0FEC00000h` … `mov [esi],edx`) sails through the JIT (the
 * probe reads back garbage, the BIOS takes its "no IOAPIC" branch) and killed
 * the VM instantly.  That asymmetry is a blocker for the agreed primary mode
 * — HV execution with the JIT for exit storms (docs/cpu/DESIGN-CPU-BACKEND.md
 * "원칙 0") — so the default now lives here and both engines use it.
 *
 * `*val` carries the write data in, or receives the read result.
 */
void mmio_absorb_unclaimed(UINT32 gpa, BOOLEAN is_write, UINT32 size, UINT32 *val);

/*
 * Guest linear → physical translation (gva→gpa page-walk).  Identity when
 * paging is off (CR0.PG=0).  Legacy 32-bit 2-level 4KB + PSE 4MB only (PAE /
 * long mode out of scope).  Read-only walk — no permission check / A-D / #PF
 * injection (EPT/NPT already enforced).  Returns FALSE only when a page-table
 * entry is not present.  Shared with the software JIT (guest/jit.c).
 */
BOOLEAN guest_lin_to_phys(vcpu_t *v, UINT32 lin, UINT32 *phys);

/*
 * JIT device-routed memory access (guest/jit.c).  mmio_is_mmio
 * queries whether a GPA hits an active MMIO region; mmio_try_access performs
 * the device read/write through the same callback the NPF path uses (plain
 * value in/out of *val, no vcpu).  Lets the JIT service MMIO inline
 * with no NPF VMEXIT — the memory analogue of ioport_dispatch for IN/OUT.
 */
BOOLEAN mmio_is_mmio(UINT32 gpa, BOOLEAN is_write);   /* 그 접근 종류(읽기 R/쓰기 W)의 권한이 없으면 장치 */
BOOLEAN mmio_try_access(UINT32 gpa, BOOLEAN is_write, UINT32 size, UINT32 *val);
/* ★§dev-m64 — a 64-bit access (FPU fild/fistp qword copies, MOVQ, CMPXCHG8B) to a
 * device is two dword cycles on the 32-bit bus, low dword first.  The callbacks
 * take at most 4 bytes; handing them the whole access kept only the low dword
 * (Win95 Setup's dialogs into the Cirrus A0000 window: 4-on/4-off stripes). */
/* §vram-direct — «메모리 + 버스 값» 영역 (mmio.c).  span = 직행 영역 하나 안이면 호스트 포인터 (버스 값 청구), 아니면 NULL. */
void    mmio_set_direct(int handle, UINT8 *mem, UINT32 mask);
/* §win-pace — 이 영역은 [lo, hi) 호스트 백킹에 «직접 사상된» 페이지에서도 이긴다 (페이서 판 VGA 창의 버스 시간).
 *   mmio_over_direct_frame = JIT 빠른 길이 묻는 자리 (그 프레임이 지금 그런 영역의 몫인가). */
void    mmio_set_over_direct(int handle, const UINT8 *lo, const UINT8 *hi);
BOOLEAN mmio_over_direct_frame(UINT32 gpa);
UINT8  *mmio_direct_span(UINT32 gpa, UINT32 len, BOOLEAN is_write);
UINT64  mmio_dev_read64(UINT32 gpa);
void    mmio_dev_write64(UINT32 gpa, UINT64 val);
/* §proc (DESIGN-PROC §6) — 영역 «포인터» 를 한 번 얻어 TLB 항목에 둔다 (region_for 그대로 — W 페이지는
 * NULL).  포인터로 읽기/쓰기: `mmio_try_access` 의 조회 없는 판.  영역은 등록 해제/재청구 때만 바뀌고
 * 그때 그 프레임의 항목이 비워진다 (`tlb_flush_gpa_range`). */
void   *mmio_region_lookup(UINT32 gpa);
void   *mmio_region_lookup_w(UINT32 gpa);   /* §split-owner — 쓰기 쪽 주인 (읽기 쪽과 다르면 TLB 가 영역을 안 든다) */
UINT32  mmio_region_delta(const void *region);   /* 영역의 delta (내부 주소 = gpa + delta) — TLB 채움이 내부 페이지를 셀 때 */
UINT32  mmio_region_read(void *r, UINT32 gpa, UINT32 size);
BOOLEAN mmio_region_spans(const void *r, UINT32 gpa, UINT32 len);   /* §dev-copy-run — [gpa, gpa+len) 가 영역 r 안 */
void    mmio_region_write(void *r, UINT32 gpa, UINT32 size, UINT32 val);
void   *mmio_region_pseudo(mmio_read_fn rd, mmio_write_fn wr, void *ctx);   /* §smc-guard 3b — 표 밖 영역 (장치 직행 썽크 전용) */

/*
 * Which registered region would serve `gpa` — the handle mmio_dispatch picks,
 * or -1 for none.  Regions are scanned in slot order and the FIRST match wins,
 * so two devices registering the same address are resolved by registration
 * ORDER, which nothing else reports.  A diagnostic can then say who owns an
 * aperture instead of inferring it from the registers, and the 0xA0000 case
 * (legacy VGA planar vs the Cirrus interleaved engine) is exactly one where the
 * loser's layout and the winner's reader disagree byte for byte.
 */
int mmio_region_index(UINT64 gpa);

/* §dev-stat (JIT_STATS=dev) — 창 델타: 영역별 R/W · 벌크 쓰기.  계수는 mmio.c 의 읽기·쓰기 입구. */
void mmio_stat_report(void);

/* The slot a handle names (mmio.c §handle-gen — a handle is generation-tagged,
 * NOT a bare slot index).  Only for diagnostics that compare a holder's handle
 * against mmio_region_index()'s "who wins this GPA"; -1 for "not registered". */
int mmio_handle_slot(int handle);

/* ★임시 계측 — 리전 테이블 + 그 GPA 의 승자 슬롯을 찍는다 (mmio.c). */
void mmio_dump_regions(const char *tag, UINT64 gpa);

#endif /* GUEST_MMIO_H */
