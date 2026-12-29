// memslow.dsl — 메모리 접근의 «느린 길» 을 proc 으로 (docs/cpu/dsl/DESIGN-PROC.md §5).
//
// 번역 코드의 접근 자리(EA 머리 + TLB 꼬리)가 «빠른 길» 을 못 밟으면 여기로 온다.  여기가 정본이 아니다 —
// 정본은 C 의 `lmem_get_core` 이고, 이 proc 은 그것과 **같은 순서**로 판정한다:
// 세그먼트(#GP/#SS) → 페이지(#PF) → #AC(성공 직전) → 장치/RAM.  검사기 = markverify sweep (접근은
// 느린 길을 밟는다) + tcpumemp/tcpupf/tcpusegp/segs/segu.
//
// EA 는 안 센다(RSI 가 lin 이다) · TLB 한 번 · 영역은 항목이 든다(`t.region`) · 잎은 「미스·
// 걸침·대형·A/D 미완」(`leaf_slow_get` = lmem_get_core 그대로) 과 「장치 읽기」 둘뿐.
//
// ★`seg` 는 축이다 — 접근 자리의 세그먼트는 번역 시점 값(구멍)이라 자리가 표 칸을 고른다.  그래서
//   `seg_base()` 류가 `[rbp + 상수]` 한 방이다.  `pe()` 는 문맥 — 리얼모드 판의 ① 절은 한계 비교 하나다.
// ★폭 6·8(먼 포인터·m64)도 이 proc 이 받는다 — 몸 전체가 정본 잎(`leaf_slow_get/put`)으로 접힌다
//   (`if w > 4` 는 빌드 상수라 그 벌엔 판정 바이트가 없다).  드문 접근이라 빠른 판정을 안 편다.

axis segx { ES | CS | SS | DS | FS | GS }
axis wrx  { R | W }
axis rmwx { STORE | RMW }      // §res-dup ④ — 쓰기 앞 proc: 순수 저장(값을 안 읽는다 — 장치 읽기의 부작용을 막는다) / RMW(값을 읽어 둔다)
axis dfx  { NOW | DEFER }      // §res-dup ④ — 뒤 proc: 자기 블록 SMC 의 bail 시점 (저장이 명령의 마지막 효과가 아니면 지연)

// C 잎 — 전부 `nofile`(레지스터 파일을 안 읽는다).  정의는 jit.c §proc-leaf.  반환 = `leaf_ret_t {값, 상태}` (RAX:RDX) —
//   상태 0 정상 · 1 join(값 = 호스트 포인터) · 2 실패(폴트를 적었다).  값은 64 비트라 폭 6/8 도 든다.
// `wsw` = w | seg<<8 | wr<<16 — 축 셋을 한 워드로 (전부 빌드 상수라 `mov imm` 하나).
leaf leaf_slow_get(off: u32, wsw: u32) -> u64 nofile;                 // lmem_get_core 판 — 미스·걸침·대형·A/D·PG=0 채움·영역 없음
leaf leaf_dev_get(t: ptr, lin: u32, off: u32, wsw: u32) -> u64 nofile;  // 장치 프레임: PTE 되읽기(tlb_ad_fresh) 뒤 항목의 영역으로 한 번
// ★§res-dup ④ — 쓰기 잎 셋 (jit.c §proc-leaf).  wsw 비트 17 = defer.
leaf leaf_slow_put(off: u32, wsw: u32, val: u64) -> u64 nofile;                  // lmem_put_core + selfmod_note (val 64 = cmpxchg8b)
leaf leaf_dev_put(t: ptr, lin: u32, off: u32, wsw: u32, val: u64) -> u64 nofile;   // 장치 프레임: PTE 되읽기 뒤 항목의 영역으로 한 번 (자기수정 판정 없음 — 장치 프레임엔 블록이 없다)
leaf leaf_ram_put(t: ptr, lin: u32, w: u32, rmw: u32) -> u64 nofile;              // RAM 프레임: 스탬프·desc·자기블록 판정 → join(호스트 포인터) / 일반(rmw 면 읽은 값)

const TLB_MASK = 4095;       // TLB_N - 1  (jit.c 가 _Static_assert 로 묶는다)

// ★세그먼트 검사는 proc 몸 «안» 에 편다 — `fn` 술어는 검사기가 따로 보는데 proc 의 프리미티브
//   (`seg_attr()` 류)와 축 판별(`wr is R`)을 모른다.  규칙은 `seg_access_vec`(handlers.c:69) 한 벌.

proc mem_get<w: width{1|2|4|6|8}, seg: segx, wr: wrx>(lin: u32) -> u64 {
    let off = lin - seg_base();
    let wsw = w | (segnum() << 8) | ((wr is W) << 16);
    // §rdoff — 읽기 워치포인트 무장 시 «모든» 읽기가 정본 깔때기(leaf_slow_get → lmem_get_core →
    //   wwatch_load)로 간다.  proc 이 인라인(HOST<w>[…])으로 갈라 잎을 안 부르는 갈래가 관측
    //   사각이 되지 않게.  store 의 store_native_off 대칭.
    if load_native_off() != 0 { return leaf_slow_get(off, wsw); }
    if w > 4 { return leaf_slow_get(off, wsw); }      // 폭 6/8 — 정본 잎으로 통째로 (빌드 상수: 그 벌엔 아래가 없다)
    else {
    // ① 세그먼트 — 순서 = seg_access_vec (리얼 판은 한계만):
    //    P(usable) → 쓰기면 W → 한계 (expand-down 이면 (limit, upper], 아니면 [0, limit]).
    //    «off + w-1 > limit» 는 32 비트 안에서 «limit < w-1 or off > limit - (w-1)» (넘침 없음).
    if pe() {
        let ar = seg_attr();
        var bad = 0;
        if (ar & 0x80) == 0 { bad = 1; }
        if wr is W and !((ar & 0x18) == 0x10 and (ar & 0x02) != 0) { bad = 1; }
        let lim = seg_limit();
        if (ar & 0x1C) == 0x14 {
            let up = seg_upper();
            if off <= lim or off > up or (up - off) < (w - 1) { bad = 1; }
        } else {
            if lim < (w - 1) or off > lim - (w - 1) { bad = 1; }
        }
        if bad != 0 {
            if seg is SS { raise #SS(0); } else { raise #GP(0); }
        }
    } else {
        // 리얼 — 캐시된 한계와 방향만 (P · 타입 · W 는 안 본다).  언리얼은 한계가 4G−1 이라 통과한다.
        let ar = seg_attr();
        var bad = 0;
        let lim = seg_limit();
        if (ar & 0x1C) == 0x14 {
            let up = seg_upper();
            if off <= lim or off > up or (up - off) < (w - 1) { bad = 1; }
        } else {
            if lim < (w - 1) or off > lim - (w - 1) { bad = 1; }
        }
        if bad != 0 {
            if seg is SS { raise #SS(0); } else { raise #GP(0); }
        }
    }
    // ② 페이지 — 항목 하나, 꼬리와 같은 판정.  못 미치면 잎(정본 C)이 전부 한다
    if (lin & 0xFFF) + w > 0x1000 { return leaf_slow_get(off, wsw); }
    let t = TLB<1>[((lin >> 12) + (lin >> 20)) & TLB_MASK];
    if t.valid == 0 or t.tag != (lin >> 12) or t.large != 0 { return leaf_slow_get(off, wsw); }
    let pg = (cr0() >> 31) & 1;
    if pg != 0 {
        if t.accessed == 0 or (wr is W and t.dirty == 0) { return leaf_slow_get(off, wsw); }
        if cpl() == 3 and t.us == 0 { return leaf_slow_get(off, wsw); }                     // #PF(U) — 잎이 낸다
        if wr is W and t.rw == 0 and (cpl() == 3 or ((cr0() >> 16) & 1) != 0) { return leaf_slow_get(off, wsw); }   // #PF(W)
    }
    // ③ #AC — 페이지가 확정된 «뒤», 성공 직전 (ac_check 의 규칙)
    if w != 1 and cpl() == 3 and ((cr0() >> 18) & 1) != 0 and ((rflags() >> 18) & 1) != 0 and (lin & (w - 1)) != 0 {
        raise #AC(0);
    }
    // ④ RAM — 호스트 포인터 (꼬리가 놓친 «A/D 미승격·권한» 판이 여기 온다)
    if t.hostpg != 0 { return HOST<w>[t.hostpg + (lin & 0xFFF)]; }
    // ⑤ 장치 — 항목이 든 영역으로 한 번.  PG 면 PTE 되읽기(EMM386 리맵 정직성)는 잎 안에서
    if t.region == 0 { return leaf_slow_get(off, wsw); }
    return leaf_dev_get(t, lin, off, wsw);
    }
}

// ══ §res-dup ④ — 쓰기 (DESIGN-PROC §12) ═══════════════════════════════════════════════════════════════
//
// 번역 코드의 쓰기 접근은 구멍으로 선다: 앞(열림) · 본문 A · 중간 · 본문 B · 뒤.  빠른 길은 꼬리에서 본문 A 로 떨어진다.
// 느린 길이면 중간 구멍이 «앞 proc» 을 부른다 — 여기가 그것이다.  판정은 mem_get 과 같은 순서(세그먼트 → 페이지 →
// #AC)이고, 결과가 셋이다:
//   · 폴트          → raise (셸이 k 로 bail)
//   · join          → RAM 으로 풀렸고 저장 전 의무(스탬프·desc)를 잎이 치렀다: 호스트 포인터로 본문 A 를 다시 탄다
//   · 일반(상태 0)  → 목적지를 KEEP 에 남기고(lin · 장치면 TLB 항목) 본문 B 가 스크래치 위에서 돈 뒤 «뒤 proc» 이 커밋한다.
//                    RMW 면 그 «읽은 값» 을 낸다 (본문 B 의 입력).  순수 저장은 값을 안 읽는다 — 장치 읽기는 부작용이 있다.
// ★일반 길의 뒤 proc 은 정본 C(`lmem_put_core`)가 세그먼트·페이지를 다시 판정한다 — 그래서 여기서 «못 미친» 판정
//   (미스·걸침·A/D 미승격·권한)은 그냥 일반으로 보내면 된다.  둘 사이에 인터럽트 창이 없으니 두 번째 풀이가 같다.

proc mem_put_front<w: width{1|2|4|6|8}, seg: segx, rmw: rmwx>(lin: u32) -> u64 {
    let off = lin - seg_base();
    let wsw = w | (segnum() << 8) | (1 << 16);
    if w > 4 {
        // 폭 8 (cmpxchg8b m64) — 판정은 정본 잎.  목적지는 «일반» 으로 뒤 proc 에 (KEEP).  6 은 쓰기가 없다.
        KEEP<4>[0] = lin;
        KEEP<8>[1] = 0;
        KEEP<8>[2] = 0;
        if rmw is RMW { return leaf_slow_get(off, wsw); }
        return 0;
    } else {
    if pe() {
        let ar = seg_attr();
        var bad = 0;
        if (ar & 0x80) == 0 { bad = 1; }
        if !((ar & 0x18) == 0x10 and (ar & 0x02) != 0) { bad = 1; }
        let lim = seg_limit();
        if (ar & 0x1C) == 0x14 {
            let up = seg_upper();
            if off <= lim or off > up or (up - off) < (w - 1) { bad = 1; }
        } else {
            if lim < (w - 1) or off > lim - (w - 1) { bad = 1; }
        }
        if bad != 0 {
            if seg is SS { raise #SS(0); } else { raise #GP(0); }
        }
    } else {
        let ar = seg_attr();                         // 리얼 — mem_get 과 같다 (한계와 방향만)
        var bad = 0;
        let lim = seg_limit();
        if (ar & 0x1C) == 0x14 {
            let up = seg_upper();
            if off <= lim or off > up or (up - off) < (w - 1) { bad = 1; }
        } else {
            if lim < (w - 1) or off > lim - (w - 1) { bad = 1; }
        }
        if bad != 0 {
            if seg is SS { raise #SS(0); } else { raise #GP(0); }
        }
    }
    KEEP<4>[0] = lin;
    KEEP<8>[1] = 0;
    KEEP<8>[2] = 0;          // §dev-direct — 이 접근은 직행이 아니다 (뒤 구멍이 이 칸으로 가른다)
    var gen = 0;
    // ★계측 게이트 — 네이티브 저장이 꺼져 있으면(워치포인트·기록기·VRAM_WATCH 무장) «모든» 쓰기가 정본 깔때기
    //   (`lmem_put_core`)로 간다: 장치 쓰기도.  proc 이 스스로 갈라 잎을 안 부르는 갈래가 관측 사각이 되지 않게.
    if store_native_off() != 0 { gen = 1; }
    // §rdoff (RMW) — RMW 는 여기서 «읽어-되돌림» 을 한다(아래 rmw is RMW 갈래).  읽기 워치가
    //   무장돼 있으면 그 읽기도 잡아야 하므로 gen=1 → leaf_slow_get(→ lmem_get_core → wwatch_load).
    //   순수 저장(rmw is STORE)은 읽기워치에 영향 없다(읽지 않으니).  b안(스텐실 성기게·proc 정밀).
    if rmw is RMW and load_native_off() != 0 { gen = 1; }
    if (lin & 0xFFF) + w > 0x1000 { gen = 1; }
    let t = TLB<1>[((lin >> 12) + (lin >> 20)) & TLB_MASK];
    if t.valid == 0 or t.tag != (lin >> 12) or t.large != 0 { gen = 1; }
    let pg = (cr0() >> 31) & 1;
    if pg != 0 and gen == 0 {
        if t.accessed == 0 or t.dirty == 0 { gen = 1; }
        if cpl() == 3 and t.us == 0 { gen = 1; }
        if t.rw == 0 and (cpl() == 3 or ((cr0() >> 16) & 1) != 0) { gen = 1; }
    }
    if gen != 0 {
        if rmw is RMW { return leaf_slow_get(off, wsw); }
        return 0;
    }
    // #AC — 페이지가 확정된 «뒤», 성공 직전
    if w != 1 and cpl() == 3 and ((cr0() >> 18) & 1) != 0 and ((rflags() >> 18) & 1) != 0 and (lin & (w - 1)) != 0 {
        raise #AC(0);
    }
    if t.hostpg != 0 {
        if (t.fast & 2) == 0 {
            // 쓰기 보호 RAM (ROM 그림자·PAM) — 깔때기가 버리거나 핸들러로
            if rmw is RMW { return leaf_slow_get(off, wsw); }
            return 0;
        }
        if rmw is RMW { return leaf_ram_put(t, lin, w, 1); }
        return leaf_ram_put(t, lin, w, 0);
    }
    if t.region == 0 {
        if rmw is RMW { return leaf_slow_get(off, wsw); }
        return 0;
    }
    KEEP<8>[1] = t;
    if rmw is RMW { return leaf_dev_get(t, lin, off, wsw); }
    return 0;
    }
}

// 뒤 proc — 본문 B 가 스크래치에 둔 값을 앞 proc 이 남긴 목적지에 커밋한다.  검사 없음 — 잎이 정본이다.
proc mem_put_back<w: width{1|2|4|6|8}, seg: segx, df: dfx>(val: u64) -> u64 {
    let lin = KEEP<4>[0];
    let off = lin - seg_base();
    let wsw = w | (segnum() << 8) | (1 << 16) | ((df is DEFER) << 17);
    let t = KEEP<8>[1];
    if t == 0 { return leaf_slow_put(off, wsw, val); }
    return leaf_dev_put(t, lin, off, wsw, val);
}

// ══ §mmio-first — 장치 전용 길 ════════════════════════════════════════════════════════════
//
// 꼬리의 «태그 불일치» 출구 하나만 착지 첫 줄에서 장치 태그(`페이지 | TLB_TAG_DEV`, `tlb_tags_refresh`)를 다시 비교하고,
// 맞으면 일반 느린 길(mem_get / mem_put_front)을 건너 여기로 온다.  그래서 여기에는 판정이 «없다»:
//   · 세그먼트·#AC — 꼬리 앞의 인라인 게이트가 통과시켰다 (그 게이트의 실패 출구는 이 착지에 안 온다)
//   · 권한·A/D·페이지 걸침 — 장치 태그에 접혀 있다 (맞았으면 전부 통과)
//   · 관측(§wroff/§rdoff) — 무장된 번역에는 이 착지가 아예 안 선다
// PG 에서의 PTE 되읽기(EMM386 리맵 정직성)는 잎이 그대로 한다.  순수 저장은 proc 도 안 부른다 — 착지가 KEEP 두 칸을
// 인라인으로 적고 본문 B 로 간다 (jit.c `jit_emit_res_mid`).  여기는 «값을 읽어야 하는» 둘: 읽기 · RMW 쓰기의 앞.
proc mem_dev<w: width{1|2|4}, seg: segx, wr: wrx>(lin: u32) -> u64 {
    let off = lin - seg_base();
    let wsw = w | (segnum() << 8) | ((wr is W) << 16);
    let t = TLB<1>[((lin >> 12) + (lin >> 20)) & TLB_MASK];
    if wr is W {
        KEEP<4>[0] = lin;
        KEEP<8>[1] = t;
    }
    return leaf_dev_get(t, lin, off, wsw);
}

// ══ §dev-direct — 장치 «직행» 은 proc 이 없다 ════════════════════════════════════════════════════════════════════
//
// 착지가 태그(§mmio-first)와 감시 세대(§pte-watch)로 항목을 확정한 뒤 부르는 것은 jit.c 가 부팅에 굽는 썽크
// (`jit_emit_dev_thunk`)다 — 내부 주소 = 항목의 ipage(채울 때 센 (frame & A20) + 영역 delta) + (lin & 0xFFF).
// KEEP<8>[2] = «직행 표식» (항목 포인터 — RMW·순수 저장의 착지가 세우고 뒤 구멍의 쓰기 썽크가 소비) · KEEP<4>[0] = lin.
// 일반 앞 proc(`mem_put_front`)은 KEEP<8>[2] 에 0 을 적는다 — 그래서 뒤 구멍은 언제나 «이 접근» 의 길을 본다.
