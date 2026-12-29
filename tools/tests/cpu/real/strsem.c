/* tools/tests/cpu/real/strsem.c
 *
 * §string-sem — **REP 없는 STOS · LODS · SCAS** 의 «글로 쓴 의미론» 을 실리콘과
 * 맞댄다.
 *
 * ★★**자리가 «움직이는» 첫 셰이프**다.  그래서 재는 것이 다른 *sem 과 다르다:
 *   값 하나가 아니라 **셋**이다 —
 *     ① 어느 바이트가 쓰였나  ② 인덱스가 얼마나·어느 방향으로 갔나
 *     ③ **접혔나** (주소 크기로)
 *   ②③ 을 안 재면 「방향을 DF 가 정한다」와 「인덱스는 주소 크기로 접힌다」가
 *   조용히 틀려도 통과한다.  실제로 후자는 실측된 결함 부류다 (mode 12h stoswrap).
 *
 * ★축 — 같은 .COM 을 두 레그에서 돌려 자기 줄을 통째로 대조한다
 *   (tools/testcpu-pivot-campaign.sh 의 SEM 판정):
 *   골든 레그 → HV 가 게스트 명령을 직접 실행 = **실리콘**   (정본)
 *   JIT 레그  → JIT 이 번역한 코드 = **우리 번역**
 *   JIT 은 원소를 DSL(`string.dsl`)로, REP 루프와 덮인 세그먼트 폼은 `do_string` 으로 번역한다.
 *
 * ★★**앞쪽 폼은 REP 를 안 쓴다** — 원소 하나의 의미론을 재는 자리다.  REP 의
 *   «실행 정책»(횟수·배치·IRQ 양보)과 랩은 아래 REP 판이 따로 잰다.
 *
 * ★플래그도 잰다: STOS 는 플래그를 **하나도 안 바꾼다**.  「안 바뀌나」는 값을
 *   재는 것만으로는 안 보인다.
 *
 * ★**LODS/SCAS 가 재는 것은 STOS 와 다르다**:
 *   · LODS — 산출물이 **누산기**다.  그래서 폼마다 「AX 가 어떻게 되나」를 재고,
 *     그중 `lodsb` 는 **AH 가 보존되나**가 판정이다 (부분 레지스터 쓰기).
 *     ★그리고 LODS 는 플래그를 **하나도 안 바꾼다** — 그것도 잰다.
 *   · SCAS — 산출물이 **플래그뿐**이다.  값이 안 남으므로 플래그를 안 재면
 *     아무것도 안 재는 것이 된다.  메모리 쪽을 `putmem` 으로 놓아 같음·아래·위·
 *     부호 네 관계를 전부 만든다.
 *   · 두 부류 다 인덱스의 «증감·방향·접힘» 은 STOS 와 같은 방식으로 잰다.
 *
 * ★**세그먼트 오버라이드 폼은 앞쪽 표에 안 넣는다** — DSL 원소의 자리는 DS 로
 *   못박혀 있고 덮인 폼은 `do_string` 으로 간다.  그 폼은 아래 «원천 세그먼트
 *   오버라이드» 판이 따로 잰다.
 *
 * Build:  make build/tests/strsem.com && tools/build-testcpu-fixture.sh strsem
 * Run:    experiments/ini/cpu/strsem-rm.ini
 */
#include "test_lib.h"

/* 쓰기 대상 — 앞뒤에 «울타리» 를 둔다.  폭보다 많이 쓰면 울타리가 깨진다. */
static unsigned char buf[64];

/* ── 폼 ─────────────────────────────────────────────────────────────────────
 * 각 폼은 「DF 를 세우고 → DI 를 놓고 → STOS 한 번 → CLD」다.
 * ★마지막 `cld` 가 중요하다: STD 를 남기면 뒤따르는 라이브러리의 문자열 연산이
 *   역방향으로 돈다 (측정은 이미 끝났다).  `flagsem` 이 같은 자리에서 겪었다.
 * ★ES=DS 로 둔다 — STOS 의 목적지 세그먼트는 **ES 고정**이고 오버라이드가 없다. */
unsigned int so_b(unsigned int di, unsigned int ax, unsigned int fl);
#pragma aux so_b =                                                            \
    "push es" "push ds" "pop es"                                              \
    "push dx" "popf"                                                          \
    "stosb"                                                                   \
    "cld" "pop es"                                                            \
    parm [di] [ax] [dx] value [di] modify [di ax dx];

unsigned int so_w(unsigned int di, unsigned int ax, unsigned int fl);
#pragma aux so_w =                                                            \
    "push es" "push ds" "pop es"                                              \
    "push dx" "popf"                                                          \
    "stosw"                                                                   \
    "cld" "pop es"                                                            \
    parm [di] [ax] [dx] value [di] modify [di ax dx];

/* STOSD — 16비트 세그먼트에서 `66 AB`.  ★EAX 는 AX 를 영확장해 만든다 (16비트
 * 호출 규약으로 32비트 값을 나르는 배관을 시험이 지지 않게). */
unsigned int so_d(unsigned int di, unsigned int ax, unsigned int fl);
#pragma aux so_d =                                                            \
    "push es" "push ds" "pop es"                                              \
    "push dx" "popf"                                                          \
    "db 0x66" "db 0x0f" "db 0xb7" "db 0xc0"   /* movzx eax,ax */              \
    "db 0x66" "db 0xab"                       /* stosd        */              \
    "cld" "pop es"                                                            \
    parm [di] [ax] [dx] value [di] modify [di ax dx];

/* ★**주소 크기 축** — `67 AA` = 32비트 주소 STOSB.  EDI 를 쓰고 **EDI 로 접힌다**.
 *   이 폼이 없으면 a32 갈래가 한 번도 안 태워진다 (특수화 절반이 미검증). */
unsigned int so_b32(unsigned int di, unsigned int ax, unsigned int fl);
#pragma aux so_b32 =                                                          \
    "push es" "push ds" "pop es"                                              \
    "push dx" "popf"                                                          \
    "db 0x66" "db 0x0f" "db 0xb7" "db 0xff"   /* movzx edi,di — 상위를 지운다 */ \
    "db 0x67" "db 0xaa"                       /* stosb (addr32)              */ \
    "cld" "pop es"                                                            \
    parm [di] [ax] [dx] value [di] modify [di ax dx];

/* ★★**접힘** — a16 STOS 는 **DI 만** 고치고 `EDI[31:16]` 을 보존한다.  주소도
 * `DI`(16비트)로 만든다.  ∴ EDI 상위에 무늬를 넣어 두면 두 가지가 한 번에 재진다:
 *   ① 주소를 EDI 로 만들면(접기 없음) 엉뚱한 데 쓴다 — 울타리가 그걸 말한다
 *   ② 되쓰기가 상위를 뭉개면 반환값이 달라진다
 * ★이 폼이 없으면 「인덱스는 주소 크기로 접힌다」가 **한 번도 안 시험된다** —
 *   변종으로 확인했다(접기를 빼도 다른 폼은 전부 통과했다).  검증기의 «통과» 는
 *   「잡을 수 있다」의 증거가 아니다 ([[mutate_your_verifier_to_prove_it_bites]]). */
unsigned int so_hi(unsigned int di, unsigned int ax, unsigned int fl);
#pragma aux so_hi =                                                           \
    "push es" "push ds" "pop es"                                              \
    "push dx" "popf"                                                          \
    "db 0x66" "db 0x0f" "db 0xb7" "db 0xff"   /* movzx edi,di      */          \
    "db 0x66" "db 0x81" "db 0xcf" "db 0x00" "db 0x00" "db 0x5a" "db 0x5a"     \
                                              /* or edi,0x5A5A0000 */          \
    "stosb"                                   /* a16 — DI 만 고친다 */          \
    "db 0x66" "db 0xc1" "db 0xef" "db 0x10"   /* shr edi,16        */          \
    "cld" "pop es"                                                            \
    parm [di] [ax] [dx] value [di] modify [di ax dx];

/* ── ★LODS — 원천이 «움직이는 자리» 다 (DS:SI).  산출물은 누산기 ────────────
 * 폼마다 둘을 잰다: `*_v` = 실행 «후» 의 누산기, `*_i` = 실행 «후» 의 SI.
 * ★한 함수가 둘을 못 돌려주므로 같은 명령을 두 번 돈다 (`mulsem` 의 관용구).
 * ★ES 를 안 건드린다 — LODS 는 DS:SI 를 쓰고, 그 DS 가 `buf` 의 세그먼트다. */
unsigned int lo_b(unsigned int si, unsigned int ax, unsigned int fl);
#pragma aux lo_b =                                                            \
    "push dx" "popf"                                                          \
    "lodsb"                                                                   \
    "cld"                                                                     \
    parm [si] [ax] [dx] value [ax] modify [ax dx si];

unsigned int lo_bi(unsigned int si, unsigned int ax, unsigned int fl);
#pragma aux lo_bi =                                                           \
    "push dx" "popf"                                                          \
    "lodsb"                                                                   \
    "mov ax, si" "cld"                                                        \
    parm [si] [ax] [dx] value [ax] modify [ax dx si];

unsigned int lo_w(unsigned int si, unsigned int ax, unsigned int fl);
#pragma aux lo_w =                                                            \
    "push dx" "popf"                                                          \
    "lodsw"                                                                   \
    "cld"                                                                     \
    parm [si] [ax] [dx] value [ax] modify [ax dx si];

unsigned int lo_wi(unsigned int si, unsigned int ax, unsigned int fl);
#pragma aux lo_wi =                                                           \
    "push dx" "popf"                                                          \
    "lodsw"                                                                   \
    "mov ax, si" "cld"                                                        \
    parm [si] [ax] [dx] value [ax] modify [ax dx si];

/* LODSD — `66 AD`.  ★EAX 전부를 봐야 한다 (폭 4 는 상위를 «지운다»): DX:AX 로
 * 갈라 돌려준다.  EAX 씨앗은 AX 를 영확장해 만든다. */
unsigned long lo_d(unsigned int si, unsigned int ax, unsigned int fl);
#pragma aux lo_d =                                                            \
    "push dx" "popf"                                                          \
    "db 0x66" "db 0x0f" "db 0xb7" "db 0xc0"   /* movzx eax,ax */              \
    "db 0x66" "db 0xad"                       /* lodsd        */              \
    "db 0x66" "db 0x89" "db 0xc2"             /* mov edx,eax  */              \
    "db 0x66" "db 0xc1" "db 0xea" "db 0x10"   /* shr edx,16   */              \
    "cld"                                                                     \
    parm [si] [ax] [dx] value [ax dx] modify [ax dx si];

unsigned int lo_di(unsigned int si, unsigned int ax, unsigned int fl);
#pragma aux lo_di =                                                           \
    "push dx" "popf"                                                          \
    "db 0x66" "db 0x0f" "db 0xb7" "db 0xc0"   /* movzx eax,ax */              \
    "db 0x66" "db 0xad"                       /* lodsd        */              \
    "mov ax, si" "cld"                                                        \
    parm [si] [ax] [dx] value [ax] modify [ax dx si];

/* ★**주소 크기 축** — `67 AC` = 32비트 주소 LODSB.  ESI 를 쓴다. */
unsigned int lo_b32(unsigned int si, unsigned int ax, unsigned int fl);
#pragma aux lo_b32 =                                                          \
    "push dx" "popf"                                                          \
    "db 0x66" "db 0x0f" "db 0xb7" "db 0xf6"   /* movzx esi,si */              \
    "db 0x67" "db 0xac"                       /* lodsb (addr32) */            \
    "cld"                                                                     \
    parm [si] [ax] [dx] value [ax] modify [ax dx si];

unsigned int lo_b32i(unsigned int si, unsigned int ax, unsigned int fl);
#pragma aux lo_b32i =                                                         \
    "push dx" "popf"                                                          \
    "db 0x66" "db 0x0f" "db 0xb7" "db 0xf6"   /* movzx esi,si */              \
    "db 0x67" "db 0xac"                       /* lodsb (addr32) */            \
    "mov ax, si" "cld"                                                        \
    parm [si] [ax] [dx] value [ax] modify [ax dx si];

/* ★★**접힘** — a16 LODS 는 **SI 만** 고치고 `ESI[31:16]` 을 보존한다.  주소도
 * `SI`(16비트)로 만든다.  `so_hi` 의 SI 판이다 — 이 폼이 없으면 접기 규칙이
 * LODS 쪽에서 한 번도 안 시험된다 ([[mutate_your_verifier_to_prove_it_bites]]). */
unsigned int lo_hi(unsigned int si, unsigned int ax, unsigned int fl);
#pragma aux lo_hi =                                                           \
    "push dx" "popf"                                                          \
    "db 0x66" "db 0x0f" "db 0xb7" "db 0xf6"   /* movzx esi,si      */          \
    "db 0x66" "db 0x81" "db 0xce" "db 0x00" "db 0x00" "db 0x5a" "db 0x5a"     \
                                              /* or esi,0x5A5A0000 */          \
    "lodsb"                                   /* a16 — SI 만 고친다 */          \
    "db 0x66" "db 0xc1" "db 0xee" "db 0x10"   /* shr esi,16        */          \
    "mov ax, si" "cld"                                                        \
    parm [si] [ax] [dx] value [ax] modify [ax dx si];

/* ★★그리고 **주소가 접혔나** 는 인덱스가 아니라 «무엇을 읽었나» 가 말한다.
 * 위 `lo_hi` 는 `ESI[31:16]` 만 보므로 접기를 빼도 안 흔들린다 — STOS 쪽은
 * 버퍼 해시가 그 자리를 봤다 (`fill_and_hash`).  읽는 쪽에는 그런 흔적이 없으니
 * **읽은 값**을 따로 걷는다 ([[mutate_your_verifier_to_prove_it_bites]]). */
unsigned int lo_hiv(unsigned int si, unsigned int ax, unsigned int fl);
#pragma aux lo_hiv =                                                          \
    "push dx" "popf"                                                          \
    "db 0x66" "db 0x0f" "db 0xb7" "db 0xf6"   /* movzx esi,si      */          \
    "db 0x66" "db 0x81" "db 0xce" "db 0x00" "db 0x00" "db 0x5a" "db 0x5a"     \
                                              /* or esi,0x5A5A0000 */          \
    "lodsb"                                   /* a16 — 주소는 SI 로 */          \
    "cld"                                                                     \
    parm [si] [ax] [dx] value [ax] modify [ax dx si];

/* LODS 도 플래그를 하나도 안 바꾼다 — 「안 바뀌나」는 값만으로는 안 보인다. */
unsigned int lo_flags(unsigned int si, unsigned int ax, unsigned int fl);
#pragma aux lo_flags =                                                        \
    "push dx" "popf"                                                          \
    "lodsb"                                                                   \
    "pushf" "pop ax" "cld"                                                    \
    parm [si] [ax] [dx] value [ax] modify [ax dx si];

/* ── ★SCAS — ES:DI 를 «읽고» 플래그만 낸다 (계산이 있는 첫 string 멤버) ─────
 * ★`*_f` = 실행 후 플래그, `*_i` = 실행 후 DI.  값이 안 남으므로 플래그가
 *   곧 산출물이다. */
unsigned int sc_b(unsigned int di, unsigned int ax, unsigned int fl);
#pragma aux sc_b =                                                            \
    "push es" "push ds" "pop es"                                              \
    "push dx" "popf"                                                          \
    "scasb"                                                                   \
    "pushf" "pop ax" "cld" "pop es"                                           \
    parm [di] [ax] [dx] value [ax] modify [di ax dx];

unsigned int sc_bi(unsigned int di, unsigned int ax, unsigned int fl);
#pragma aux sc_bi =                                                           \
    "push es" "push ds" "pop es"                                              \
    "push dx" "popf"                                                          \
    "scasb"                                                                   \
    "mov ax, di" "cld" "pop es"                                               \
    parm [di] [ax] [dx] value [ax] modify [di ax dx];

unsigned int sc_w(unsigned int di, unsigned int ax, unsigned int fl);
#pragma aux sc_w =                                                            \
    "push es" "push ds" "pop es"                                              \
    "push dx" "popf"                                                          \
    "scasw"                                                                   \
    "pushf" "pop ax" "cld" "pop es"                                           \
    parm [di] [ax] [dx] value [ax] modify [di ax dx];

unsigned int sc_wi(unsigned int di, unsigned int ax, unsigned int fl);
#pragma aux sc_wi =                                                           \
    "push es" "push ds" "pop es"                                              \
    "push dx" "popf"                                                          \
    "scasw"                                                                   \
    "mov ax, di" "cld" "pop es"                                               \
    parm [di] [ax] [dx] value [ax] modify [di ax dx];

/* SCASD — `66 AF`.  EAX 씨앗은 AX 를 영확장해 만든다 (so_d 와 같은 이유). */
unsigned int sc_d(unsigned int di, unsigned int ax, unsigned int fl);
#pragma aux sc_d =                                                            \
    "push es" "push ds" "pop es"                                              \
    "push dx" "popf"                                                          \
    "db 0x66" "db 0x0f" "db 0xb7" "db 0xc0"   /* movzx eax,ax */              \
    "db 0x66" "db 0xaf"                       /* scasd        */              \
    "pushf" "pop ax" "cld" "pop es"                                           \
    parm [di] [ax] [dx] value [ax] modify [di ax dx];

unsigned int sc_di(unsigned int di, unsigned int ax, unsigned int fl);
#pragma aux sc_di =                                                           \
    "push es" "push ds" "pop es"                                              \
    "push dx" "popf"                                                          \
    "db 0x66" "db 0x0f" "db 0xb7" "db 0xc0"   /* movzx eax,ax */              \
    "db 0x66" "db 0xaf"                       /* scasd        */              \
    "mov ax, di" "cld" "pop es"                                               \
    parm [di] [ax] [dx] value [ax] modify [di ax dx];

/* ★주소 크기 축 — `67 AE` = 32비트 주소 SCASB. */
unsigned int sc_b32(unsigned int di, unsigned int ax, unsigned int fl);
#pragma aux sc_b32 =                                                          \
    "push es" "push ds" "pop es"                                              \
    "push dx" "popf"                                                          \
    "db 0x66" "db 0x0f" "db 0xb7" "db 0xff"   /* movzx edi,di */              \
    "db 0x67" "db 0xae"                       /* scasb (addr32) */            \
    "pushf" "pop ax" "cld" "pop es"                                           \
    parm [di] [ax] [dx] value [ax] modify [di ax dx];

unsigned int sc_b32i(unsigned int di, unsigned int ax, unsigned int fl);
#pragma aux sc_b32i =                                                         \
    "push es" "push ds" "pop es"                                              \
    "push dx" "popf"                                                          \
    "db 0x66" "db 0x0f" "db 0xb7" "db 0xff"   /* movzx edi,di */              \
    "db 0x67" "db 0xae"                       /* scasb (addr32) */            \
    "mov ax, di" "cld" "pop es"                                               \
    parm [di] [ax] [dx] value [ax] modify [di ax dx];

/* ★접힘 — a16 SCAS 는 DI 만 고친다 (`so_hi` 의 SCAS 판). */
unsigned int sc_hi(unsigned int di, unsigned int ax, unsigned int fl);
#pragma aux sc_hi =                                                           \
    "push es" "push ds" "pop es"                                              \
    "push dx" "popf"                                                          \
    "db 0x66" "db 0x0f" "db 0xb7" "db 0xff"   /* movzx edi,di      */          \
    "db 0x66" "db 0x81" "db 0xcf" "db 0x00" "db 0x00" "db 0x5a" "db 0x5a"     \
                                              /* or edi,0x5A5A0000 */          \
    "scasb"                                   /* a16 — DI 만 고친다 */          \
    "db 0x66" "db 0xc1" "db 0xef" "db 0x10"   /* shr edi,16        */          \
    "mov ax, di" "cld" "pop es"                                               \
    parm [di] [ax] [dx] value [ax] modify [di ax dx];

/* 플래그를 걷는다 — STOS 가 하나도 안 바꾸는지. */
unsigned int so_flags(unsigned int di, unsigned int ax, unsigned int fl);
#pragma aux so_flags =                                                        \
    "push es" "push ds" "pop es"                                              \
    "push dx" "popf"                                                          \
    "stosb"                                                                   \
    "pushf" "pop ax" "cld" "pop es"                                           \
    parm [di] [ax] [dx] value [ax] modify [di ax dx];

#define F_ALL 0x0CD5u    /* CF PF AF ZF SF OF DF */

static unsigned long h_(unsigned long h, unsigned long v)
{
    return (h ^ v) * 16777619UL;
}

/* 버퍼를 씨앗으로 채우고 그 «전부» 를 해시에 넣는다 — 울타리가 깨졌는지를
 * 값이 아니라 **주변 바이트**가 말한다. */
static unsigned long fill_and_hash(unsigned long h)
{
    int i;
    for (i = 0; i < 64; i++) h = h_(h, (unsigned long)buf[i]);
    return h;
}

static void wipe(void)
{
    int i;
    for (i = 0; i < 64; i++) buf[i] = 0xCCu;
}

/* ★DI 시작 위치를 여럿 쓴다 — 그중 하나는 **폭보다 앞** 이라 DF=1 이 버퍼 밖으로
 *   나가지 않게 한다.  재는 것은 DI 의 «증감» 이지 절대 주소가 아니다. */
#define RUN(TAG, FN, VAL)                                                     \
    do {                                                                      \
        unsigned long h = 2166136261UL;                                       \
        unsigned int off, df, nd, st;                                         \
        for (df = 0; df < 2; df++)                                            \
            for (off = 8; off <= 40; off += 8) {                              \
                wipe();                                                       \
                st = (unsigned int)(unsigned long)&buf[off];                  \
                nd = FN(st, (VAL), df ? 0x0400u : 0x0000u);                   \
                h = h_(h, (unsigned long)(unsigned int)(nd - st));            \
                h = fill_and_hash(h);                                         \
            }                                                                 \
        log_str("[strsem] " TAG " def="); log_hex32(h); log_nl();             \
    } while (0)

/* ★SCAS 판 — 접기가 빠지면 «다른 자리와» 비교한다.  플래그가 그걸 말한다. */
unsigned int sc_hiv(unsigned int di, unsigned int ax, unsigned int fl);
#pragma aux sc_hiv =                                                          \
    "push es" "push ds" "pop es"                                              \
    "push dx" "popf"                                                          \
    "db 0x66" "db 0x0f" "db 0xb7" "db 0xff"   /* movzx edi,di      */          \
    "db 0x66" "db 0x81" "db 0xcf" "db 0x00" "db 0x00" "db 0x5a" "db 0x5a"     \
                                              /* or edi,0x5A5A0000 */          \
    "scasb"                                   /* a16 — 주소는 DI 로 */          \
    "pushf" "pop ax" "cld" "pop es"                                           \
    parm [di] [ax] [dx] value [ax] modify [di ax dx];

/* ── ★MOVS / CMPS — 끝점이 «둘» 이다 ──────────────────────────────────────
 * ★한 번의 호출로 **SI 와 DI 를 같이** 돌려준다 (`value [ax dx]`) — MOVS 는 쓴
 *   바이트가 버퍼 해시에 남으므로 호출을 두 번 할 이유가 없다.
 * ★ES=DS 로 둔다 — 오버라이드 폼은 아래에 «따로» 있다. */
unsigned long mo_b(unsigned int di, unsigned int si, unsigned int fl);
#pragma aux mo_b =                                                            \
    "push es" "push ds" "pop es"                                              \
    "push dx" "popf"                                                          \
    "movsb"                                                                   \
    "mov ax, si" "mov dx, di" "cld" "pop es"                                  \
    parm [di] [si] [dx] value [ax dx] modify [ax dx si di];

unsigned long mo_w(unsigned int di, unsigned int si, unsigned int fl);
#pragma aux mo_w =                                                            \
    "push es" "push ds" "pop es"                                              \
    "push dx" "popf"                                                          \
    "movsw"                                                                   \
    "mov ax, si" "mov dx, di" "cld" "pop es"                                  \
    parm [di] [si] [dx] value [ax dx] modify [ax dx si di];

unsigned long mo_d(unsigned int di, unsigned int si, unsigned int fl);
#pragma aux mo_d =                                                            \
    "push es" "push ds" "pop es"                                              \
    "push dx" "popf"                                                          \
    "db 0x66" "db 0xa5"                       /* movsd */                     \
    "mov ax, si" "mov dx, di" "cld" "pop es"                                  \
    parm [di] [si] [dx] value [ax dx] modify [ax dx si di];

/* ★주소 크기 축 — `67 A4`.  ESI/EDI 를 쓴다 (a32 특수화가 안 태워지면 절반이 미검증). */
unsigned long mo_b32(unsigned int di, unsigned int si, unsigned int fl);
#pragma aux mo_b32 =                                                          \
    "push es" "push ds" "pop es"                                              \
    "push dx" "popf"                                                          \
    "db 0x66" "db 0x0f" "db 0xb7" "db 0xf6"   /* movzx esi,si */              \
    "db 0x66" "db 0x0f" "db 0xb7" "db 0xff"   /* movzx edi,di */              \
    "db 0x67" "db 0xa4"                       /* movsb (addr32) */            \
    "mov ax, si" "mov dx, di" "cld" "pop es"                                  \
    parm [di] [si] [dx] value [ax dx] modify [ax dx si di];

/* CMPS — 플래그가 산출물이다.  인덱스는 따로 걷는다. */
unsigned int cm_b(unsigned int di, unsigned int si, unsigned int fl);
#pragma aux cm_b =                                                            \
    "push es" "push ds" "pop es"                                              \
    "push dx" "popf"                                                          \
    "cmpsb"                                                                   \
    "pushf" "pop ax" "cld" "pop es"                                           \
    parm [di] [si] [dx] value [ax] modify [ax dx si di];

unsigned long cm_bi(unsigned int di, unsigned int si, unsigned int fl);
#pragma aux cm_bi =                                                           \
    "push es" "push ds" "pop es"                                              \
    "push dx" "popf"                                                          \
    "cmpsb"                                                                   \
    "mov ax, si" "mov dx, di" "cld" "pop es"                                  \
    parm [di] [si] [dx] value [ax dx] modify [ax dx si di];

unsigned int cm_w(unsigned int di, unsigned int si, unsigned int fl);
#pragma aux cm_w =                                                            \
    "push es" "push ds" "pop es"                                              \
    "push dx" "popf"                                                          \
    "cmpsw"                                                                   \
    "pushf" "pop ax" "cld" "pop es"                                           \
    parm [di] [si] [dx] value [ax] modify [ax dx si di];

unsigned long cm_wi(unsigned int di, unsigned int si, unsigned int fl);
#pragma aux cm_wi =                                                           \
    "push es" "push ds" "pop es"                                              \
    "push dx" "popf"                                                          \
    "cmpsw"                                                                   \
    "mov ax, si" "mov dx, di" "cld" "pop es"                                  \
    parm [di] [si] [dx] value [ax dx] modify [ax dx si di];

unsigned int cm_d(unsigned int di, unsigned int si, unsigned int fl);
#pragma aux cm_d =                                                            \
    "push es" "push ds" "pop es"                                              \
    "push dx" "popf"                                                          \
    "db 0x66" "db 0xa7"                       /* cmpsd */                     \
    "pushf" "pop ax" "cld" "pop es"                                           \
    parm [di] [si] [dx] value [ax] modify [ax dx si di];

unsigned long cm_di(unsigned int di, unsigned int si, unsigned int fl);
#pragma aux cm_di =                                                           \
    "push es" "push ds" "pop es"                                              \
    "push dx" "popf"                                                          \
    "db 0x66" "db 0xa7"                       /* cmpsd */                     \
    "mov ax, si" "mov dx, di" "cld" "pop es"                                  \
    parm [di] [si] [dx] value [ax dx] modify [ax dx si di];

unsigned int cm_b32(unsigned int di, unsigned int si, unsigned int fl);
#pragma aux cm_b32 =                                                          \
    "push es" "push ds" "pop es"                                              \
    "push dx" "popf"                                                          \
    "db 0x66" "db 0x0f" "db 0xb7" "db 0xf6"   /* movzx esi,si */              \
    "db 0x66" "db 0x0f" "db 0xb7" "db 0xff"   /* movzx edi,di */              \
    "db 0x67" "db 0xa6"                       /* cmpsb (addr32) */            \
    "pushf" "pop ax" "cld" "pop es"                                           \
    parm [di] [si] [dx] value [ax] modify [ax dx si di];

unsigned long cm_b32i(unsigned int di, unsigned int si, unsigned int fl);
#pragma aux cm_b32i =                                                         \
    "push es" "push ds" "pop es"                                              \
    "push dx" "popf"                                                          \
    "db 0x66" "db 0x0f" "db 0xb7" "db 0xf6"   /* movzx esi,si */              \
    "db 0x66" "db 0x0f" "db 0xb7" "db 0xff"   /* movzx edi,di */              \
    "db 0x67" "db 0xa6"                       /* cmpsb (addr32) */            \
    "mov ax, si" "mov dx, di" "cld" "pop es"                                  \
    parm [di] [si] [dx] value [ax dx] modify [ax dx si di];

/* ── ★★원천 세그먼트 오버라이드 — STOS/LODS 표가 «일부러 뺀» 폼 ─────────
 * 여기서는 **넣어야 한다**: 안 넣으면 「덮인 세그먼트를 옮겼다」가 한 번도 안
 * 시험된다.
 * ★ES = DS + 1 로 둔다 — 리얼 모드에서 파라그래프 하나 = **16 바이트 앞**이라,
 *   `es lodsb` 는 `buf[off]` 가 아니라 `buf[off+16]` 을 읽는다.  ES=DS 로 두면
 *   오버라이드가 «관측되지 않아» 이 폼이 아무것도 안 재게 된다. */
unsigned int lo_es(unsigned int si, unsigned int ax, unsigned int fl);
#pragma aux lo_es =                                                           \
    "push es" "push bx"                                                       \
    "mov bx, ds" "inc bx" "mov es, bx"        /* ES = DS + 1 (16 바이트 앞) */  \
    "push dx" "popf"                                                          \
    "db 0x26" "db 0xac"                       /* es lodsb */                  \
    "cld" "pop bx" "pop es"                                                   \
    parm [si] [ax] [dx] value [ax] modify [ax bx dx si];

unsigned long mo_es(unsigned int di, unsigned int si, unsigned int fl);
#pragma aux mo_es =                                                           \
    "push es" "push bx"                                                       \
    "mov bx, ds" "inc bx" "mov es, bx"                                        \
    "push dx" "popf"                                                          \
    "db 0x26" "db 0xa4"                       /* es movsb — 원천이 ES:SI */    \
    "mov ax, si" "mov dx, di" "cld" "pop bx" "pop es"                         \
    parm [di] [si] [dx] value [ax dx] modify [ax bx dx si di];

unsigned int cm_es(unsigned int di, unsigned int si, unsigned int fl);
#pragma aux cm_es =                                                           \
    "push es" "push bx"                                                       \
    "mov bx, ds" "inc bx" "mov es, bx"                                        \
    "push dx" "popf"                                                          \
    "db 0x26" "db 0xa6"                       /* es cmpsb */                  \
    "pushf" "pop ax" "cld" "pop bx" "pop es"                                  \
    parm [di] [si] [dx] value [ax] modify [ax bx dx si di];

/* ── ★★REP — «원소를 루프가 부른다» 의 판 ───────────────────────────────────
 * ★여기서 재는 것이 앞과 다르다: 원소 하나가 아니라 **루프의 산출물**이다 —
 *   몇 번 돌았나(CX) · 어디서 멈췄나(ZF 종료) · 그리고 **접혔나**.
 * ★★접힘은 앞의 폼들이 **원리적으로** 못 쟀다 (전진 «후» 접기를 빼는 변종을 비REP 폼은 하나도 못 문다):
 *   비REP 한 원소에서는 되쓰기가 16비트를 어차피 자른다.  랩이 **실제로 일어나야**
 *   전진 «후» 접기가 관측된다 — 그래서 DI 를 0xFFFE 에 놓고 `rep stosw` 를 돌린다.
 *   ES 는 우리 세그먼트에서 64 KB 위(DS+0x1000)로 둔다 — 프로그램 자신과 스택 밖. */
unsigned int rp_b(unsigned int di, unsigned int ax, unsigned int cx);
#pragma aux rp_b =                                                            \
    "push es" "push ds" "pop es"                                              \
    "cld"                                                                     \
    "rep stosb"                                                               \
    "mov ax, di" "pop es"                                                     \
    parm [di] [ax] [cx] value [ax] modify [ax cx di];

unsigned int rp_bd(unsigned int di, unsigned int ax, unsigned int cx);
#pragma aux rp_bd =                                                           \
    "push es" "push ds" "pop es"                                              \
    "std"                                                                     \
    "rep stosb"                                                               \
    "cld" "mov ax, di" "pop es"                                               \
    parm [di] [ax] [cx] value [ax] modify [ax cx di];

unsigned long rp_mov(unsigned int di, unsigned int si, unsigned int cx);
#pragma aux rp_mov =                                                          \
    "push es" "push ds" "pop es"                                              \
    "cld"                                                                     \
    "rep movsb"                                                               \
    "mov ax, si" "mov dx, di" "pop es"                                        \
    parm [di] [si] [cx] value [ax dx] modify [ax cx dx si di];

/* ★REPE CMPSB — **ZF 종료**.  남은 CX 가 「어디서 멈췄나」를 말한다. */
unsigned long rp_cmp(unsigned int di, unsigned int si, unsigned int cx);
#pragma aux rp_cmp =                                                          \
    "push es" "push ds" "pop es"                                              \
    "cld"                                                                     \
    "repe cmpsb"                                                              \
    "mov dx, cx" "pushf" "pop ax" "pop es"                                    \
    parm [di] [si] [cx] value [ax dx] modify [ax cx dx si di];

/* ★REPNE SCASB — 반대 종료 조건. */
unsigned long rp_scas(unsigned int di, unsigned int ax, unsigned int cx);
#pragma aux rp_scas =                                                         \
    "push es" "push ds" "pop es"                                              \
    "cld"                                                                     \
    "repne scasb"                                                             \
    "mov dx, cx" "pushf" "pop ax" "pop es"                                    \
    parm [di] [ax] [cx] value [ax dx] modify [ax cx dx di];

/* ★REP 인데 CX=0 — 「한 원소도 안 돈다」.  전진도 없어야 한다. */
unsigned int rp_zero(unsigned int di, unsigned int ax, unsigned int cx);
#pragma aux rp_zero =                                                         \
    "push es" "push ds" "pop es"                                              \
    "cld"                                                                     \
    "rep stosb"                                                               \
    "mov ax, di" "pop es"                                                     \
    parm [di] [ax] [cx] value [ax] modify [ax cx di];

/* ★★**랩** — DI 가 0xFFFF 를 넘어간다.  ES = DS + 0x1000 (우리 블록 안, 64 KB 위).
 *   반환값은 `EDI` 의 **상위 절반**이다: 전진 «후» 접기를 빼면 캐리가 상위로 새어
 *   0x5A5A 가 0x5A5B 이 된다 — 이 폼이 그 변종을 무는 자리다. */
unsigned int rp_wrap(unsigned int di, unsigned int ax, unsigned int cx);
#pragma aux rp_wrap =                                                         \
    "push es" "push bx"                                                       \
    "mov bx, ds" "add bx, 1000h" "mov es, bx"                                 \
    "db 0x66" "db 0x0f" "db 0xb7" "db 0xff"   /* movzx edi,di      */          \
    "db 0x66" "db 0x81" "db 0xcf" "db 0x00" "db 0x00" "db 0x5a" "db 0x5a"     \
                                              /* or edi,0x5A5A0000 */          \
    "cld"                                                                     \
    "rep stosw"                                                               \
    "db 0x66" "db 0xc1" "db 0xef" "db 0x10"   /* shr edi,16        */          \
    "mov ax, di" "pop bx" "pop es"                                            \
    parm [di] [ax] [cx] value [ax] modify [ax bx cx di];

/* ★★랩이 «어디에 썼나» 로 관측되는 폼.  DI/EDI 만 보면 **랩 상한을 빼도 값이
 * 같다** — 전진의 접기가 DI 를 어차피 되돌리기 때문이다.  갈리는 것은 **바이트가
 * 세그먼트 앞으로 돌아왔나** 이고, 그래서 랩 뒤 자리를 미리 채워 두고 되읽는다.
 *   ① ES:0000 을 0x1111 로 채운다   ② DI=0xFFF0 에서 랩하는 rep stosw
 *   ③ ES:0000 을 읽는다 — 접었으면 새 값, 안 접었으면 0x1111 이 남는다 */
unsigned int rp_wrapv(unsigned int di, unsigned int ax, unsigned int cx);
#pragma aux rp_wrapv =                                                        \
    "push es" "push bx" "push si"                                             \
    "mov bx, ds" "add bx, 1000h" "mov es, bx"                                 \
    "mov si, ax" "mov bx, cx"                 /* 인수를 잠깐 옮긴다 */          \
    "cld"                                                                     \
    "xor di, di" "mov ax, 1111h" "mov cx, 4" "rep stosw"   /* ① 미리 채운다 */ \
    "mov di, 0FFF0h" "mov ax, si" "mov cx, bx" "rep stosw" /* ② 랩한다     */ \
    "db 0x26" "db 0xa1" "db 0x00" "db 0x00"   /* ③ mov ax, es:[0] */          \
    "pop si" "pop bx" "pop es"                                                \
    parm [di] [ax] [cx] value [ax] modify [ax bx cx di si];

/* 같은 랩에서 **DI 자신**도 본다 (0xFFFE + 3 워드 = 0x0004). */
unsigned int rp_wrapd(unsigned int di, unsigned int ax, unsigned int cx);
#pragma aux rp_wrapd =                                                        \
    "push es" "push bx"                                                       \
    "mov bx, ds" "add bx, 1000h" "mov es, bx"                                 \
    "cld"                                                                     \
    "rep stosw"                                                               \
    "mov ax, di" "pop bx" "pop es"                                            \
    parm [di] [ax] [cx] value [ax] modify [ax bx cx di];

/* ── LODS/SCAS 의 판 놓기 ───────────────────────────────────────────────────
 * ★LODS 는 «읽는다» — 그래서 버퍼가 0xCC 한 값이면 오프셋을 바꿔도 같은 값을
 *   읽어 「어느 자리에서 읽었나」가 안 재진다.  자리마다 다른 무늬를 깐다. */
static void seedbuf(void)
{
    int i;
    for (i = 0; i < 64; i++) buf[i] = (unsigned char)(i * 7u + 0x31u);
}

/* SCAS 의 산출물은 플래그뿐이다 — 그래서 «관계» 를 만들어 줘야 한다.  누산기를
 * 고정하고 메모리 쪽을 같음/아래/위/부호로 놓는다. */
static void putmem(unsigned int off, unsigned int w, unsigned long v)
{
    buf[off] = (unsigned char)v;
    if (w >= 2) buf[off + 1] = (unsigned char)(v >> 8);
    if (w >= 4) {
        buf[off + 2] = (unsigned char)(v >> 16);
        buf[off + 3] = (unsigned char)(v >> 24);
    }
}

/* ★LODS — 산출물(누산기)과 인덱스를 둘 다 걷는다.  누산기 씨앗 0xC3A5 는
 *   `lodsb` 가 **AH(0xC3)를 보존하나**를 재기 위한 것이다. */
#define RUNL(TAG, VFN, IFN, MASK)                                             \
    do {                                                                      \
        unsigned long h = 2166136261UL;                                       \
        unsigned int off, df, st, fl;                                         \
        for (df = 0; df < 2; df++)                                            \
            for (off = 8; off <= 40; off += 8) {                              \
                seedbuf();                                                    \
                st = (unsigned int)(unsigned long)&buf[off];                  \
                fl = df ? 0x0400u : 0x0000u;                                  \
                h = h_(h, (unsigned long)(VFN(st, 0xC3A5u, fl) & (MASK)));    \
                h = h_(h, (unsigned long)(unsigned int)                       \
                             (IFN(st, 0xC3A5u, fl) - st));                    \
            }                                                                 \
        log_str("[strsem] " TAG " def="); log_hex32(h); log_nl();             \
    } while (0)

/* ★SCAS — 플래그와 인덱스.  누산기 넷 × 관계 넷을 돈다. */
#define RUNS(TAG, W, FFN, IFN)                                                \
    do {                                                                      \
        unsigned long h = 2166136261UL;                                       \
        unsigned int off, df, k, j, st, fl, a;                                \
        unsigned long m;                                                      \
        static const unsigned int A4[4] =                                     \
            { 0x0000u, 0x0001u, 0x7FFFu, 0xFFFFu };                           \
        for (df = 0; df < 2; df++)                                            \
            for (off = 8; off <= 40; off += 8)                                \
                for (j = 0; j < 4; j++)                                       \
                    for (k = 0; k < 4; k++) {                                 \
                        seedbuf();                                            \
                        a = A4[j];                                            \
                        m = (k == 0) ? (unsigned long)a                       \
                          : (k == 1) ? (unsigned long)(a - 1u)                \
                          : (k == 2) ? (unsigned long)(a + 1u)                \
                                     : (unsigned long)(a ^ 0xFFFFu);          \
                        putmem(off, (W), m);                                  \
                        st = (unsigned int)(unsigned long)&buf[off];          \
                        fl = df ? 0x0400u : 0x0000u;                          \
                        h = h_(h, (unsigned long)(FFN(st, a, fl) & F_ALL));   \
                        h = h_(h, (unsigned long)(unsigned int)               \
                                     (IFN(st, a, fl) - st));                  \
                    }                                                         \
        log_str("[strsem] " TAG " def="); log_hex32(h); log_nl();             \
    } while (0)

/* ★MOVS — 산출물이 셋이다: 쓴 바이트(버퍼) · SI · DI.  한 호출이 셋을 다 준다. */
#define RUNM(TAG, FN)                                                         \
    do {                                                                      \
        unsigned long h = 2166136261UL;                                       \
        unsigned int off, df, sp_, dp_;                                       \
        unsigned long r;                                                      \
        for (df = 0; df < 2; df++)                                            \
            for (off = 4; off <= 20; off += 8) {                              \
                seedbuf();                                                    \
                sp_ = (unsigned int)(unsigned long)&buf[off];                 \
                dp_ = (unsigned int)(unsigned long)&buf[off + 24];            \
                r = FN(dp_, sp_, df ? 0x0400u : 0x0000u);                     \
                h = h_(h, (unsigned long)(unsigned int)                       \
                             (((unsigned int)r) - sp_));                      \
                h = h_(h, (unsigned long)(unsigned int)                       \
                             (((unsigned int)(r >> 16)) - dp_));              \
                h = fill_and_hash(h);                                         \
            }                                                                 \
        log_str("[strsem] " TAG " def="); log_hex32(h); log_nl();             \
    } while (0)

/* ★CMPS — 플래그 + 인덱스 둘.  ★관계를 만들어 준다: 뺄셈은 **DS:SI 빼기 ES:DI** 다. */
#define RUNCM(TAG, W, FFN, IFN)                                               \
    do {                                                                      \
        unsigned long h = 2166136261UL;                                       \
        unsigned int off, df, k, j, sp_, dp_, fl, a;                          \
        unsigned long m, r;                                                   \
        static const unsigned int A4[4] =                                     \
            { 0x0000u, 0x0001u, 0x7FFFu, 0xFFFFu };                           \
        for (df = 0; df < 2; df++)                                            \
            for (off = 4; off <= 20; off += 8)                                \
                for (j = 0; j < 4; j++)                                       \
                    for (k = 0; k < 4; k++) {                                 \
                        seedbuf();                                            \
                        a = A4[j];                                            \
                        m = (k == 0) ? (unsigned long)a                       \
                          : (k == 1) ? (unsigned long)(a - 1u)                \
                          : (k == 2) ? (unsigned long)(a + 1u)                \
                                     : (unsigned long)(a ^ 0xFFFFu);          \
                        putmem(off, (W), (unsigned long)a);                   \
                        putmem(off + 24, (W), m);                             \
                        sp_ = (unsigned int)(unsigned long)&buf[off];         \
                        dp_ = (unsigned int)(unsigned long)&buf[off + 24];    \
                        fl = df ? 0x0400u : 0x0000u;                          \
                        h = h_(h, (unsigned long)(FFN(dp_, sp_, fl) & F_ALL));\
                        r = IFN(dp_, sp_, fl);                                \
                        h = h_(h, (unsigned long)(unsigned int)               \
                                     (((unsigned int)r) - sp_));              \
                        h = h_(h, (unsigned long)(unsigned int)               \
                                     (((unsigned int)(r >> 16)) - dp_));      \
                    }                                                         \
        log_str("[strsem] " TAG " def="); log_hex32(h); log_nl();             \
    } while (0)

void main(void)
{
    unsigned long h;
    unsigned int i;

    irq_off();
    testcpu_arm();                      /* ★BREAK 로 오라클 모드(JIT 레그)를 무장 — test_lib.h */
    log_str("[strsem] begin"); log_nl();

    RUN("stosb",   so_b,   0x5AA5u);
    RUN("stosw",   so_w,   0x1234u);
    RUN("stosd",   so_d,   0xBEEFu);
    RUN("stosb32", so_b32, 0x3C7Eu);
    /* ★접힘 — 반환값이 «증감» 이 아니라 `EDI` 상위다 (0x5A5A 여야 한다). */
    {
        unsigned long hh = 2166136261UL;
        unsigned int off, df;
        for (df = 0; df < 2; df++)
            for (off = 8; off <= 40; off += 8) {
                wipe();
                hh = h_(hh, (unsigned long)so_hi((unsigned int)(unsigned long)&buf[off],
                                                 0x6Bu, df ? 0x0400u : 0x0000u));
                hh = fill_and_hash(hh);
            }
        log_str("[strsem] fold def="); log_hex32(hh); log_nl();
    }

    /* ── ★LODS — 누산기가 산출물이다 ───────────────────── */
    RUNL("lodsb",   lo_b,   lo_bi,   0xFFFFu);      /* ★AH 보존까지 본다 */
    RUNL("lodsw",   lo_w,   lo_wi,   0xFFFFu);
    RUNL("lodsd",   lo_d,   lo_di,   0xFFFFFFFFUL); /* EAX 전부 */
    RUNL("lodsb32", lo_b32, lo_b32i, 0xFFFFu);
    /* ★접힘 — 반환값이 «증감» 이 아니라 `ESI` 상위다 (0x5A5A 여야 한다). */
    {
        unsigned long hh = 2166136261UL;
        unsigned int off, df;
        for (df = 0; df < 2; df++)
            for (off = 8; off <= 40; off += 8) {
                seedbuf();
                hh = h_(hh, (unsigned long)lo_hi((unsigned int)(unsigned long)&buf[off],
                                                 0xC3A5u, df ? 0x0400u : 0x0000u));
                hh = h_(hh, (unsigned long)lo_hiv((unsigned int)(unsigned long)&buf[off],
                                                  0xC3A5u, df ? 0x0400u : 0x0000u));
            }
        log_str("[strsem] lods fold def="); log_hex32(hh); log_nl();
    }

    /* ── ★SCAS — 플래그가 산출물이다 ────────────────────────────────────── */
    RUNS("scasb",   1, sc_b,   sc_bi);
    RUNS("scasw",   2, sc_w,   sc_wi);
    RUNS("scasd",   4, sc_d,   sc_di);
    RUNS("scasb32", 1, sc_b32, sc_b32i);
    {
        unsigned long hh = 2166136261UL;
        unsigned int off, df;
        for (df = 0; df < 2; df++)
            for (off = 8; off <= 40; off += 8) {
                seedbuf();
                hh = h_(hh, (unsigned long)sc_hi((unsigned int)(unsigned long)&buf[off],
                                                 0x0034u, df ? 0x0400u : 0x0000u));
                hh = h_(hh, (unsigned long)(sc_hiv((unsigned int)(unsigned long)&buf[off],
                                                   0x0034u, df ? 0x0400u : 0x0000u) & F_ALL));
            }
        log_str("[strsem] scas fold def="); log_hex32(hh); log_nl();
    }

    /* ── ★MOVS / CMPS — 끝점이 둘이다 ─────────────────── */
    RUNM("movsb",   mo_b);
    RUNM("movsw",   mo_w);
    RUNM("movsd",   mo_d);
    RUNM("movsb32", mo_b32);
    RUNCM("cmpsb",   1, cm_b,   cm_bi);
    RUNCM("cmpsw",   2, cm_w,   cm_wi);
    RUNCM("cmpsd",   4, cm_d,   cm_di);
    RUNCM("cmpsb32", 1, cm_b32, cm_b32i);

    /* ── ★★원천 세그먼트 오버라이드 — ES = DS + 1 (16 바이트 앞을 읽는다) ─── */
    {
        unsigned long hh = 2166136261UL;
        unsigned int off, df, sp_, dp_, fl;
        unsigned long r;
        for (df = 0; df < 2; df++)
            for (off = 4; off <= 20; off += 8) {
                fl = df ? 0x0400u : 0x0000u;
                sp_ = (unsigned int)(unsigned long)&buf[off];
                dp_ = (unsigned int)(unsigned long)&buf[off + 24];
                seedbuf();
                hh = h_(hh, (unsigned long)lo_es(sp_, 0xC3A5u, fl));
                seedbuf();
                r = mo_es(dp_, sp_, fl);
                hh = h_(hh, (unsigned long)(unsigned int)(((unsigned int)r) - sp_));
                hh = h_(hh, (unsigned long)(unsigned int)
                                (((unsigned int)(r >> 16)) - dp_));
                hh = fill_and_hash(hh);
                seedbuf();
                hh = h_(hh, (unsigned long)(cm_es(dp_, sp_, fl) & F_ALL));
            }
        log_str("[strsem] segovr def="); log_hex32(hh); log_nl();
    }

    /* ── ★★REP — 루프의 산출물을 잰다 ───────────────── */
    {
        unsigned long h = 2166136261UL;
        unsigned int off, n, st;
        unsigned long r;
        /* ① REP STOSB — 앞으로.  버퍼 + 최종 DI. */
        for (off = 8; off <= 24; off += 8)
            for (n = 0; n <= 6; n += 2) {
                seedbuf();
                st = (unsigned int)(unsigned long)&buf[off];
                h = h_(h, (unsigned long)(unsigned int)(rp_b(st, 0x77u, n) - st));
                h = fill_and_hash(h);
            }
        /* ② REP STOSB — 뒤로 (DF=1). */
        for (off = 24; off <= 40; off += 8)
            for (n = 1; n <= 5; n += 2) {
                seedbuf();
                st = (unsigned int)(unsigned long)&buf[off];
                h = h_(h, (unsigned long)(unsigned int)(rp_bd(st, 0x5Au, n) - st));
                h = fill_and_hash(h);
            }
        /* ③ REP MOVSB. */
        for (off = 4; off <= 12; off += 4)
            for (n = 1; n <= 5; n += 2) {
                unsigned int sp_, dp_;
                seedbuf();
                sp_ = (unsigned int)(unsigned long)&buf[off];
                dp_ = (unsigned int)(unsigned long)&buf[off + 24];
                r = rp_mov(dp_, sp_, n);
                h = h_(h, (unsigned long)(unsigned int)(((unsigned int)r) - sp_));
                h = h_(h, (unsigned long)(unsigned int)
                             (((unsigned int)(r >> 16)) - dp_));
                h = fill_and_hash(h);
            }
        /* ★④ CX=0 — 한 원소도 안 돈다. */
        seedbuf();
        st = (unsigned int)(unsigned long)&buf[16];
        h = h_(h, (unsigned long)(unsigned int)(rp_zero(st, 0x99u, 0) - st));
        h = fill_and_hash(h);
        log_str("[strsem] rep def="); log_hex32(h); log_nl();
    }
    /* ★⑤ ZF 종료 — REPE CMPSB · REPNE SCASB.  남은 CX 가 「어디서 멈췄나」다. */
    {
        unsigned long h = 2166136261UL;
        unsigned int off, n, j, sp_, dp_;
        unsigned long r;
        for (off = 4; off <= 12; off += 4)
            for (n = 1; n <= 6; n++)
                for (j = 0; j < 3; j++) {
                    seedbuf();
                    sp_ = (unsigned int)(unsigned long)&buf[off];
                    dp_ = (unsigned int)(unsigned long)&buf[off + 24];
                    /* 두 구간을 j 바이트째까지 «같게» 만든다 → 거기서 멈춘다. */
                    { unsigned int t; for (t = 0; t < j; t++) buf[off + 24 + t] = buf[off + t]; }
                    r = rp_cmp(dp_, sp_, n);
                    h = h_(h, (unsigned long)((unsigned int)r & F_ALL));
                    h = h_(h, (unsigned long)(unsigned int)(r >> 16));
                    seedbuf();
                    r = rp_scas(dp_, buf[off + 24 + (j % 4u)], n);
                    h = h_(h, (unsigned long)((unsigned int)r & F_ALL));
                    h = h_(h, (unsigned long)(unsigned int)(r >> 16));
                }
        log_str("[strsem] repzf def="); log_hex32(h); log_nl();
    }
    /* ★★⑥ 랩 — 인덱스가 0xFFFF 를 넘는다.  **전진 후 접기**가 여기서만 관측된다. */
    {
        unsigned long h = 2166136261UL;
        unsigned int n;
        for (n = 1; n <= 4; n++) {
            h = h_(h, (unsigned long)rp_wrap(0xFFFEu, 0x1234u, n));
            h = h_(h, (unsigned long)rp_wrapd(0xFFFEu, 0x5678u, n));
        }
        log_str("[strsem] repwrap def="); log_hex32(h); log_nl();
    }

    /* ── ★★S7b — «런» 이 실제로 접히는 판 (CX 가 정책 문턱 8 을 넘는다) ────── */
    {
        unsigned long h = 2166136261UL;
        unsigned int n, st;
        for (n = 8; n <= 24; n += 4) {
            seedbuf();
            st = (unsigned int)(unsigned long)&buf[8];
            h = h_(h, (unsigned long)(unsigned int)(rp_b(st, 0xA7u, n) - st));
            h = fill_and_hash(h);
        }
        /* MOVS 도 같은 문턱을 넘겨 본다 (MOVS 는 `do_string` 벌크가 든다). */
        for (n = 8; n <= 16; n += 4) {
            unsigned long r;
            seedbuf();
            r = rp_mov((unsigned int)(unsigned long)&buf[32],
                       (unsigned int)(unsigned long)&buf[0], n);
            h = h_(h, (unsigned long)(unsigned int)r);
            h = fill_and_hash(h);
        }
        log_str("[strsem] runbig def="); log_hex32(h); log_nl();
    }
    /* ★★런이 **주소 크기 랩에서 잘리는** 판 — 토큰 생성자가 소유하는 그 경계다.
     *   DI=0xFFF0, CX=16, STOSW → 첫 런은 8 개에서 «잘리고» 나머지가 랩 뒤에 간다. */
    {
        unsigned long h = 2166136261UL;
        unsigned int n;
        for (n = 8; n <= 20; n += 4) {
            h = h_(h, (unsigned long)rp_wrap(0xFFF0u, 0x2345u, n));
            h = h_(h, (unsigned long)rp_wrapd(0xFFF0u, 0x6789u, n));
            /* ★★랩이 «어디에 썼나» — 상한을 뺀 판과 여기서만 갈린다. */
            h = h_(h, (unsigned long)rp_wrapv(0xFFF0u, 0xABCDu, n));
        }
        log_str("[strsem] runwrap def="); log_hex32(h); log_nl();
    }

    /* ── ★★겹치는 REP MOVSB — 하드웨어는 바이트를 «전파» 한다 ────────────────
     * `dst = src + 1` 은 「한 바이트를 구간 전체에 퍼뜨리는」 옛 관용구다.  벌크는
     * **원본을 읽으므로** 접으면 결과가 다르다 — 그래서 겹치면 런이 애초에 성립하지
     * 않는다.  ★이 폼이 없으면 「겹치면 안 접는다」가 한 번도 안 시험된다. */
    {
        unsigned long h = 2166136261UL;
        unsigned int n;
        unsigned long r;
        for (n = 8; n <= 24; n += 4) {
            seedbuf();
            buf[8] = 0x5Au;
            r = rp_mov((unsigned int)(unsigned long)&buf[9],
                       (unsigned int)(unsigned long)&buf[8], n);   /* 앞으로 전파 */
            h = h_(h, (unsigned long)(unsigned int)r);
            h = h_(h, (unsigned long)(unsigned int)(r >> 16));
            h = fill_and_hash(h);
        }
        for (n = 8; n <= 24; n += 4) {
            seedbuf();
            r = rp_mov((unsigned int)(unsigned long)&buf[8],
                       (unsigned int)(unsigned long)&buf[9], n);   /* 반대 겹침 */
            h = h_(h, (unsigned long)(unsigned int)r);
            h = h_(h, (unsigned long)(unsigned int)(r >> 16));
            h = fill_and_hash(h);
        }
        log_str("[strsem] ovl def="); log_hex32(h); log_nl();
    }

    /* 플래그 — 씨앗을 여럿 넣고 「그대로 나오나」.  ★STOS 는 플래그를 안 바꾼다. */
    h = 2166136261UL;
    for (i = 0; i < 6; i++) {
        static const unsigned int SD[6] =
            { 0x0000u, 0x0001u, 0x0400u, 0x08D5u, 0x0CD5u, 0x0084u };
        wipe();
        h = h_(h, (unsigned long)(so_flags((unsigned int)(unsigned long)&buf[16],
                                           0x77u, SD[i]) & F_ALL));
    }
    log_str("[strsem] flags def="); log_hex32(h); log_nl();

    /* ★LODS 도 플래그를 하나도 안 바꾼다. */
    h = 2166136261UL;
    for (i = 0; i < 6; i++) {
        static const unsigned int SD2[6] =
            { 0x0000u, 0x0001u, 0x0400u, 0x08D5u, 0x0CD5u, 0x0084u };
        seedbuf();
        h = h_(h, (unsigned long)(lo_flags((unsigned int)(unsigned long)&buf[16],
                                           0xC3A5u, SD2[i]) & F_ALL));
    }
    log_str("[strsem] lods flags def="); log_hex32(h); log_nl();

    log_str("[strsem] end"); log_nl();
    halt_guest();
}
