# OPL3 FM 합성 에뮬레이션 참조 문서

DOSBox의 OPL3 에뮬레이션 구현을 분석하여, OS Adapter 프로젝트의 SB16 장치 중 OPL3 부분 구현에 참조할 수 있도록 정리한 문서이다.

---

## 1. 소스 파일 구조

### DOSBox SVN (원본)

DOSBox의 OPL3 관련 코드는 `src/hardware/` 디렉토리에 위치한다.

| 파일 | 역할 |
|------|------|
| `adlib.cpp` | OPL 모듈의 **진입점**. I/O 포트 핸들러 등록, 에뮬레이션 엔진 선택, mixer 연결, 타이머 관리를 담당. OPL2/Dual OPL2/OPL3/OPL3Gold 모드 설정. |
| `adlib.h` | adlib 모듈의 헤더. `Adlib::Handler` 추상 인터페이스 정의. |
| `dbopl.cpp` | **DBOPL 엔진** 구현. DOSBox 팀이 자체 개발한 OPL2/OPL3 에뮬레이터. C++. |
| `dbopl.h` | DBOPL 엔진 헤더. Operator, Channel, Chip 클래스 정의. |
| `opl.cpp` | **호환 모드(compat)** OPL2/OPL3 엔진. MAME 계열 코드 기반. |
| `opl.h` | 호환 모드 엔진 헤더. |
| `nukedopl.h` | Nuked OPL3 엔진 헤더 (DOSBox에 패치로 통합 가능). |
| `sblaster.cpp` | Sound Blaster 전체 에뮬레이션. SB1.0~SB16. OPL은 adlib.cpp에 위임. |

### Nuked OPL3 (독립 프로젝트)

저장소: https://github.com/nukeykt/Nuked-OPL3

| 파일 | 역할 |
|------|------|
| `opl3.c` | 전체 에뮬레이션 구현 (단일 파일). 약 1,400줄의 C 코드. |
| `opl3.h` | 헤더. `opl3_chip`, `opl3_channel`, `opl3_slot` 구조체 및 API 선언. |

### DBOPL 독립 추출

저장소: https://github.com/rofl0r/dbopl

DOSBox SVN r4391에서 추출하여 독립 컴파일 가능하게 만든 버전. `dbopl.cpp` + `dbopl.h` 두 파일로 구성.

---

## 2. 에뮬레이션 엔진 비교

DOSBox 생태계에는 4가지 OPL 에뮬레이션 엔진이 존재한다.

### 2.1 DBOPL ("fast")

- **개발**: DOSBox 팀 자체 개발
- **언어**: C++
- **라이선스**: GPL v2+
- **특징**:
  - 속도 최적화에 중점. 선형 테이블 기반 곱셈 방식(`WAVE_TABLEMUL`) 사용.
  - OPL2/OPL3 통합 에뮬레이터 (OPL3 모드 비활성화 시 OPL2로 동작).
  - DOSBox 0.74 기본 엔진.
- **정확도**: 중간. 실제 칩 대비 차이가 존재하나 대부분의 게임에서 충분.

### 2.2 Nuked OPL3

- **개발**: Alexey Khokholov (nukeykt)
- **언어**: C (부동소수점 미사용)
- **라이선스**: LGPL v2.1+
- **특징**:
  - **비트 단위 정확도** (bit-perfect). 실제 YMF262 칩의 다이 리버스 엔지니어링 기반.
  - 정수 연산만 사용. 부동소수점 없음.
  - DOSBox-staging에서 유일한 OPL 엔진으로 채택 (다른 엔진 모두 제거).
  - Raspberry Pi 4에서도 충분한 성능.
- **정확도**: 최고. 실제 칩과 동일한 출력.
- **권장**: OS Adapter 프로젝트에 가장 적합한 선택.

### 2.3 compat (MAME 계열)

- DOSBox에서 `opl.cpp`로 포함.
- MAME의 OPL 에뮬레이션 코드 기반.
- DBOPL보다 약간 정확하나 Nuked에 크게 못 미침.

### 2.4 MAME OPL

- MAME 프로젝트의 `fmopl.c`/`ymf262.c` 기반.
- 가장 부정확.

**정확도 순위**: `mame <<< fast(DBOPL) << compat <<<<<< nuked`

### 2.5 OS Adapter 권장 사항

**Nuked OPL3**를 사용할 것을 권장한다:
- LGPL v2.1 라이선스로 우리 프로젝트에서 사용 가능 (정적 링크 시 오브젝트 파일 제공 조건).
- 순수 C, 부동소수점 미사용으로 UEFI 환경에 적합.
- 단 두 개 파일(`opl3.c`, `opl3.h`)로 통합이 간단.
- 비트 단위 정확도.

---

## 3. 핵심 자료구조

### 3.1 Nuked OPL3 구조체

#### `opl3_chip` (칩 전체 상태)

```c
typedef struct {
    opl3_channel    channel[18];    // 18개 채널
    opl3_slot       slot[36];       // 36개 오퍼레이터 슬롯
    uint16_t        timer;          // 엔벨로프 생성기 글로벌 타이머
    uint64_t        eg_timer;       // EG 타이밍 카운터
    uint8_t         eg_timerrem;    // EG 타이머 나머지
    uint8_t         eg_state;       // EG 상태
    uint8_t         eg_add;         // EG 증분 플래그
    uint8_t         newm;           // OPL3 모드 활성화 (reg 105h bit 0)
    uint8_t         nts;            // Note Select (reg 08h bit 6)
    uint8_t         rhy;            // 리듬 모드 플래그 (reg BDh bit 5)
    uint8_t         vibpos;         // 비브라토 위치
    uint8_t         vibshift;       // 비브라토 깊이 시프트
    uint8_t         tremolo;        // 트레몰로 현재 값
    uint8_t         tremolopos;     // 트레몰로 위치
    uint8_t         tremoloshift;   // 트레몰로 깊이 시프트
    uint32_t        noise;          // 23비트 LFSR 노이즈 생성기
    // 리듬 모드 phase 비트 캐시
    uint8_t         rm_hh_bit2;
    uint8_t         rm_hh_bit3;
    uint8_t         rm_hh_bit7;
    uint8_t         rm_tc_bit3;
    uint8_t         rm_tc_bit5;
    // 리샘플링용 버퍼
    int16_t         rateratio;
    int16_t         samplecnt;
    int16_t         oldsamples[4];
    int16_t         samples[4];
    // 버퍼링된 레지스터 쓰기 큐
    opl3_writebuf   writebuf[1024];
    uint32_t        writebuf_samplecnt;
    uint32_t        writebuf_cur;
    uint32_t        writebuf_last;
    uint8_t         writebuf_lasttime;
} opl3_chip;
```

#### `opl3_slot` (오퍼레이터/슬롯)

```c
typedef struct {
    opl3_channel   *channel;        // 소속 채널 포인터
    opl3_chip      *chip;           // 소속 칩 포인터
    int16_t         out;            // 현재 출력값
    int16_t         fbmod;          // 피드백 모듈레이션 입력
    int16_t        *mod;            // 모듈레이션 소스 포인터
    int16_t         prout;          // 이전 출력 (피드백용)
    uint16_t        eg_rout;        // 엔벨로프 원시 출력 (0~0x1FF)
    uint16_t        eg_out;         // 엔벨로프 최종 출력 (감쇠값)
    uint8_t         eg_inc;         // EG 증분
    uint8_t         eg_gen;         // EG 현재 상태 (Attack/Decay/Sustain/Release)
    uint8_t         eg_rate;        // EG 현재 레이트
    uint8_t         eg_ksl;         // Key Scale Level 감쇠
    uint8_t        *tl;             // Total Level 포인터
    uint8_t         reg_tl;         // Total Level 레지스터 값
    uint8_t         reg_ar;         // Attack Rate
    uint8_t         reg_dr;         // Decay Rate
    uint8_t         sl;             // Sustain Level
    uint8_t         reg_rr;         // Release Rate
    uint8_t         reg_wf;         // Waveform Select (0~7)
    uint8_t         reg_ksr;        // Key Scale Rate
    uint8_t         reg_mult;       // Frequency Multiplier
    uint8_t         reg_ksl;        // Key Scale Level
    uint8_t         reg_vib;        // Vibrato on/off
    uint8_t         reg_type;       // Envelope Type (sustain hold)
    uint8_t         reg_trem;       // Tremolo on/off
    uint8_t         key;            // Key-on 상태
    uint32_t        pg_phase;       // Phase 누적기 (현재 위상)
    uint32_t        pg_phase_out;   // Phase 출력 (웨이브폼 룩업용)
} opl3_slot;
```

#### `opl3_channel` (채널)

```c
typedef struct {
    opl3_slot      *slotz[2];      // 슬롯 2개 (Op1, Op2)
    opl3_channel   *pair;           // 4-OP 모드 시 페어 채널
    opl3_chip      *chip;           // 소속 칩 포인터
    int16_t         out[4];         // 출력 버퍼 [Left A, Left B, Right A, Right B]
    uint8_t         chtype;         // 채널 타입
    uint16_t        f_num;          // F-Number (10비트 주파수 값)
    uint8_t         block;          // Block Number (옥타브)
    uint8_t         fb;             // Feedback 레벨 (0~7)
    uint8_t         con;            // Connection 타입 (0=FM, 1=AM)
    uint8_t         alg;            // 4-OP 알고리즘
    uint8_t         ksv;            // Key Scale 값
    uint8_t         cha, chb;       // 스테레오 출력 (Left/Right)
    uint8_t         chc, chd;       // 4채널 출력 확장
} opl3_channel;
```

### 3.2 DBOPL 구조체 (참고)

DBOPL은 C++ 클래스로 구현:

- **`DBOPL::Operator`**: 웨이브 인덱스/증분, 엔벨로프 상태머신, 레지스터 저장
- **`DBOPL::Channel`**: Operator[2] 배열, 합성 핸들러 함수 포인터, 피드백 버퍼
- **`DBOPL::Chip`**: Channel[18] 배열, LFO 카운터, 노이즈 생성기, 룩업 테이블

---

## 4. 레지스터 맵

### 4.1 I/O 포트

OPL3는 4개의 I/O 포트를 사용한다. SB16에서 base는 0x220이지만, Adlib 호환 포트 0x388도 지원.

| 포트 | 읽기 | 쓰기 |
|------|------|------|
| base+0 (0x388) | Status 레지스터 | Primary Index 레지스터 |
| base+1 (0x389) | - | Primary Data 레지스터 |
| base+2 (0x38A) | - | Secondary Index 레지스터 |
| base+3 (0x38B) | - | Secondary Data 레지스터 |

SB16의 경우 추가로:

| 포트 | 용도 |
|------|------|
| 0x220 (base+0) | Primary Index (= 0x388 미러) |
| 0x221 (base+1) | Primary Data (= 0x389 미러) |
| 0x222 (base+2) | Secondary Index (= 0x38A 미러) |
| 0x223 (base+3) | Secondary Data (= 0x38B 미러) |

**접근 방식**: 게스트가 Index 포트에 레지스터 번호를 쓰고, Data 포트에 값을 쓴다.
- Primary (base+0/+1): 레지스터 0x00~0xFF → 채널 0~8, 오퍼레이터 0~17
- Secondary (base+2/+3): 레지스터 0x100~0x1FF → 채널 9~17, 오퍼레이터 18~35

### 4.2 Status 레지스터 (읽기, base+0)

| 비트 | 필드 | 설명 |
|------|------|------|
| 7 | IRQ | 타이머 오버플로우 시 설정 |
| 6 | Timer 1 Flag | Timer 1 오버플로우 |
| 5 | Timer 2 Flag | Timer 2 오버플로우 |
| 4~0 | 미사용 | 항상 0 |

참고: OPL3의 타이머 인터럽트는 실제로 어떤 IRQ에도 연결되지 않는다. 타이머는 주로 OPL 칩 감지(detection)에 사용된다.

### 4.3 레지스터 상세

#### 시스템 레지스터

| 레지스터 | 비트 | 필드 | 설명 |
|----------|------|------|------|
| 01h | [5] | WSE | Waveform Select Enable. 0=사인파만, 1=8종 웨이브폼 사용 |
| 01h | [4:0] | TEST | 테스트 레지스터. 정상 동작 시 0 |
| 02h | [7:0] | T1 | Timer 1 카운트 값. 80μs 해상도 |
| 03h | [7:0] | T2 | Timer 2 카운트 값. 320μs 해상도 |
| 04h | [7] | RST | IRQ 리셋. 1 쓰면 모든 플래그 클리어 |
| 04h | [6] | T1M | Timer 1 마스크 |
| 04h | [5] | T2M | Timer 2 마스크 |
| 04h | [1] | T2S | Timer 2 시작 |
| 04h | [0] | T1S | Timer 1 시작 |
| 08h | [7] | CSW | Composite Sine Wave 모드 |
| 08h | [6] | NTS | Note Select. 키보드 분할점 제어 |
| 104h | [5:0] | 4OP | 4-Operator Enable. 비트별로 채널 쌍 지정 |
| 105h | [0] | NEW | OPL3 모드 활성화. 0=OPL2 호환, 1=OPL3 확장 |

#### 오퍼레이터 레지스터 (오프셋 0x00~0x15, 총 18개씩 Primary/Secondary)

오퍼레이터 인덱스와 레지스터 오프셋의 매핑:

```
오퍼레이터  0  1  2  3  4  5  6  7  8  9 10 11 12 13 14 15 16 17
오프셋     00 01 02 03 04 05 08 09 0A 0B 0C 0D 10 11 12 13 14 15
```

(Secondary 세트도 동일한 오프셋, 레지스터 주소에 0x100 추가)

| 레지스터 범위 | 비트 | 필드 | 설명 |
|---------------|------|------|------|
| 20h~35h | [7] | TREM | Tremolo (진폭 비브라토) on/off |
| | [6] | VIB | Frequency Vibrato on/off |
| | [5] | SUS | Sustain 유지. 1=sustain level 유지, 0=decay 후 release로 진행 |
| | [4] | KSR | Key Scale Rate. 1=높은 음일수록 짧은 엔벨로프 |
| | [3:0] | MULT | Frequency Multiplier |

MULT 매핑:

| 값 | 0 | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 | 9 | 10 | 11 | 12 | 13 | 14 | 15 |
|----|---|---|---|---|---|---|---|---|---|---|----|----|----|----|----|----|
| 배율 | 1/2 | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 | 9 | 10 | 10 | 12 | 12 | 15 | 15 |

| 레지스터 범위 | 비트 | 필드 | 설명 |
|---------------|------|------|------|
| 40h~55h | [7:6] | KSL | Key Scale Level. 높은 음에 대한 감쇠 |
| | [5:0] | TL | Total Level (출력 레벨). 0=최대 음량, 3Fh=최소 |

KSL 값:

| 값 | 감쇠 |
|----|------|
| 0 | 없음 |
| 1 | 1.5 dB/옥타브 |
| 2 | 3.0 dB/옥타브 |
| 3 | 6.0 dB/옥타브 |

| 레지스터 범위 | 비트 | 필드 | 설명 |
|---------------|------|------|------|
| 60h~75h | [7:4] | AR | Attack Rate. 높을수록 빠름. 0=무공격, 15=즉시 최대 |
| | [3:0] | DR | Decay Rate. 높을수록 빠름 |
| 80h~95h | [7:4] | SL | Sustain Level. 0=최대 음량, Fh=최소 |
| | [3:0] | RR | Release Rate. 높을수록 빠름 |
| E0h~F5h | [2:0] | WF | Waveform Select (0~7) |

#### 채널 레지스터 (채널 0~8 Primary, 9~17 Secondary)

| 레지스터 범위 | 비트 | 필드 | 설명 |
|---------------|------|------|------|
| A0h~A8h | [7:0] | FNUM-L | F-Number 하위 8비트 |
| B0h~B8h | [5] | KON | Key On. 1=음 시작, 0=음 종료 |
| | [4:2] | BLOCK | Block Number (옥타브) |
| | [1:0] | FNUM-H | F-Number 상위 2비트 |
| BDh | [7] | DAM | Tremolo Depth. 0=1.0dB, 1=4.8dB |
| | [6] | DVB | Vibrato Depth. 0=7 cent, 1=14 cent |
| | [5] | RHY | Rhythm Mode. 1=퍼커션 모드 |
| | [4] | BD | Bass Drum on |
| | [3] | SD | Snare Drum on |
| | [2] | TT | Tom-Tom on |
| | [1] | TC | Top Cymbal on |
| | [0] | HH | Hi-Hat on |
| C0h~C8h | [5] | CHR | Right Speaker Enable |
| | [4] | CHL | Left Speaker Enable |
| | [3:1] | FB | Feedback Modulation Factor (0~7) |
| | [0] | CNT | Connection Type. 0=FM, 1=AM (additive) |

Feedback 계수:

| 값 | 0 | 1 | 2 | 3 | 4 | 5 | 6 | 7 |
|----|---|---|---|---|---|---|---|---|
| 피드백 | 없음 | π/16 | π/8 | π/4 | π/2 | π | 2π | 4π |

구현: `fbmod = (prev_out + curr_out) >> (9 - fb)`

#### 주파수 계산

```
F-Number = Music_Frequency × 2^(20 - Block) / 49716
```

예: A4 (440Hz), Block=4: `F-Number = 440 × 2^16 / 49716 ≈ 580`

---

## 5. FM 합성 알고리즘

### 5.1 오퍼레이터 출력 계산

OPL3는 실제 곱셈 없이 로그/지수 테이블을 사용하여 FM 합성을 수행한다.

```
output = exp_table[ logsin_table[phase + modulation_input] + envelope ]
```

이 설계의 핵심: 로그 도메인에서 곱셈이 덧셈이 되므로, 진폭 조절(엔벨로프, 트레몰로, TL)이 모두 덧셈으로 구현된다.

#### 로그 사인 테이블 (logsin)

256개 엔트리. 사인파의 첫 번째 1/4 주기를 로그 변환하여 저장.

```
logsin[x] = round(-log2(sin((x + 0.5) × π / 512)) × 256)
```

- 입력: 0~255 (10비트 위상의 상위 8비트)
- 출력: 0~2137 (12비트). 값이 클수록 진폭이 작음 (감쇠)
- 나머지 3/4 주기는 대칭으로 유도:
  - 2사분면: `logsin[255 - x]`
  - 3,4사분면: 부호 반전

#### 지수 테이블 (exp)

256개 엔트리. 로그→선형 변환.

```
exp[x] = round((2^(x/256) - 1) × 1024)
```

- 입력: 로그값의 하위 8비트
- 출력: 0~1018 (10비트)
- 실제 사용: `(exp[mantissa] + 1024) >> exponent`

#### 오퍼레이터 출력 공식

```c
// Nuked OPL3 구현 (간략화)
static int16_t OPL3_EnvelopeCalcSin0(uint16_t phase, uint16_t envelope)
{
    uint16_t out = 0;
    uint16_t neg = 0;
    
    // 위상에서 사분면 판별
    neg = (phase & 0x200) ? ~0 : 0;        // 비트 9: 부호
    if (phase & 0x100) phase = ~phase;      // 비트 8: 좌우 대칭
    
    // logsin 테이블 + 엔벨로프 감쇠 (로그 덧셈 = 진폭 곱셈)
    out = logsinrom[phase & 0xFF] + (envelope << 3);
    
    // exp 테이블로 선형 변환
    uint16_t level = out & 0xFF;            // mantissa
    uint16_t shift = out >> 8;              // exponent
    out = (exprom[level] + 1024) >> shift;
    
    // 부호 적용
    return (out ^ neg) - neg;
}
```

### 5.2 8종 웨이브폼

| 번호 | 이름 | 설명 | OPL2 | OPL3 |
|------|------|------|------|------|
| 0 | Sine | 완전한 사인파 | O | O |
| 1 | Half-Sine | 양의 반주기만, 음의 반주기는 0 | O | O |
| 2 | Abs-Sine | 사인파의 절대값 (정류) | O | O |
| 3 | Pulse-Sine | 1/4 주기 양의 사인, 나머지 0 | O | O |
| 4 | Sine (짝수) | 짝수 주기만 사인, 홀수 주기 0 | X | O |
| 5 | Abs-Sine (짝수) | 짝수 주기만 절대 사인, 홀수 0 | X | O |
| 6 | Square | 구형파 (+1 / -1) | X | O |
| 7 | Derived Square | 지수 톱니파 | X | O |

Nuked OPL3에서 `envelope_sin[0~7]` 함수 배열로 구현. 각 함수는 위상 비트를 조작하여 해당 웨이브폼을 생성.

### 5.3 2-Operator 합성 모드

| CNT 비트 | 모드 | 연결 | 설명 |
|-----------|------|------|------|
| 0 | FM | Op1 → Op2 → 출력 | Op1이 Op2의 주파수를 변조 |
| 1 | AM | Op1 + Op2 → 출력 | 두 오퍼레이터 출력을 합산 |

FM 모드에서 Op1(Modulator)의 출력이 Op2(Carrier)의 위상에 더해진다. AM 모드에서는 두 출력을 단순 합산.

### 5.4 4-Operator 합성 모드

4-OP 모드는 두 2-OP 채널의 CNT 비트를 조합하여 4가지 알고리즘을 구성한다.

| CNT(1-2) | CNT(3-4) | 알고리즘 | 연결 |
|-----------|-----------|----------|------|
| 0 | 0 | FM-FM | Op1→Op2→Op3→Op4→출력 |
| 1 | 0 | AM-FM | (Op1) + (Op2→Op3→Op4)→출력 |
| 0 | 1 | FM-AM | (Op1→Op2) + (Op3→Op4)→출력 |
| 1 | 1 | AM-AM | (Op1) + (Op2→Op3) + (Op4)→출력 |

각 알고리즘에서 음량(TL) 조절이 의미 있는 오퍼레이터:

| 알고리즘 | Op1 | Op2 | Op3 | Op4 |
|----------|-----|-----|-----|-----|
| FM-FM | - | - | - | 음량 |
| AM-FM | 음량 | - | - | 음량 |
| FM-AM | - | 음량 | - | 음량 |
| AM-AM | 음량 | - | 음량 | 음량 |

### 5.5 피드백 메커니즘

각 채널의 첫 번째 오퍼레이터(Op1)만 피드백을 가질 수 있다. 피드백은 자기 자신의 이전 출력을 위상 입력에 더하는 것이다.

```c
// fb = 0이면 피드백 없음, 1~7이면 시프트량 = 9 - fb
if (fb != 0) {
    fbmod = (prev_output + curr_output) >> (9 - fb);
} else {
    fbmod = 0;
}
```

4-OP 모드에서는 첫 번째 채널 쌍의 Op1 피드백만 사용된다.

---

## 6. 엔벨로프 생성기 (ADSR)

### 6.1 상태 전이

```
KEY-ON →  ATTACK → DECAY → SUSTAIN → (KEY-OFF) → RELEASE → OFF
              │                                        ↑
              └─ (AR=15: 즉시 최대)                    │
                                                       │
         OFF ─── KEY-OFF ──────────────────────────────┘
```

4개 상태:
- **Attack** (0): 음량이 0(최소 감쇠)을 향해 지수적으로 상승
- **Decay** (1): sustain level을 향해 선형 하강
- **Sustain** (2): SUS 비트가 1이면 이 레벨 유지, 0이면 release로 진행
- **Release** (3): 0x1FF(무음)를 향해 선형 하강

### 6.2 엔벨로프 값

- 9비트 값: 0x000 (최대 음량, 감쇠 0dB) ~ 0x1FF (무음, ~96dB 감쇠)
- 각 단위 = 약 0.1875 dB

### 6.3 레이트 계산

```
effective_rate = min(63, 4 * rate + key_scale_rate)
```

여기서:
- `rate` = AR, DR, RR 중 해당 레지스터 값 (4비트, 0~15)
- `key_scale_rate` = KSR 비트가 1이면 `(block << 1) | nts_bit`, 아니면 `>> 2`

레이트가 높을수록 엔벨로프 변화가 빠르다.

### 6.4 Nuked OPL3 엔벨로프 구현

```c
// 엔벨로프 증분 스텝 테이블
static const uint8_t eg_incstep[4][4] = {
    { 0, 0, 0, 0 }, { 1, 0, 0, 0 },
    { 1, 0, 1, 0 }, { 1, 1, 1, 0 }
};

// Attack: 지수적 감소 (감쇠→0)
if (state == ATTACK) {
    if (eg_rout == 0) {
        state = DECAY;
    } else if (rate_hi != 0x0f) {
        eg_rout += (~eg_rout * eg_inc) >> 3;  // 지수적 접근
    }
    // rate_hi == 0x0f: 즉시 0으로 점프
}

// Decay/Release: 선형 증가 (0→무음)
if (state == DECAY || state == RELEASE) {
    eg_rout += eg_inc;
    if (state == DECAY && eg_rout >= (sl << 4)) {
        state = SUSTAIN;
    }
    if (eg_rout >= 0x1FF) {
        eg_rout = 0x1FF;
        // 무음 도달
    }
}
```

### 6.5 최종 엔벨로프 출력

```
eg_out = eg_rout + (total_level << 2) + ksl + tremolo
```

모든 감쇠 요소가 로그 도메인에서 덧셈으로 결합된다.

---

## 7. 위상 생성기 (Phase Generator)

### 7.1 기본 주파수 계산

```c
// basefreq = (f_num << block) >> 1
// phase_increment = (basefreq * mult_table[reg_mult]) >> 1
// phase += phase_increment  (매 샘플마다)
```

위상 누적기는 매 샘플(49,716 Hz)마다 증분된다. 웨이브폼 룩업에는 상위 10비트를 사용.

### 7.2 Vibrato (주파수 비브라토)

- 비브라토 주기: 약 6.1 Hz (8단계 × 1024 샘플)
- 깊이: DVB=0이면 ±7 cent, DVB=1이면 ±14 cent
- F-Number에 대한 변조로 구현

```c
if (reg_vib) {
    // vibrato_shift에 따라 f_num의 일부를 더하거나 뺌
    int vib = (f_num >> (7 - vibshift)) * vibrato_sign;
    phase += vib;
}
```

### 7.3 Tremolo (진폭 비브라토)

- 트레몰로 주기: 약 3.7 Hz (210 샘플 삼각파)
- 깊이: DAM=0이면 1.0 dB, DAM=1이면 4.8 dB
- 엔벨로프 출력에 가산 (로그 도메인)

---

## 8. 리듬(퍼커션) 모드

### 8.1 개요

레지스터 BDh의 비트 5를 1로 설정하면 리듬 모드 활성화. 채널 6~8이 퍼커션으로 전환되어 5개의 드럼 악기를 생성한다.

| 악기 | 채널 | 사용 오퍼레이터 | 주파수 설정 가능 |
|------|------|-----------------|------------------|
| Bass Drum | 6 | Op12 + Op15 | 예 (2-OP FM 또는 AM) |
| Hi-Hat | 7 | Op13 | 예 |
| Snare Drum | 7 | Op16 | 예 |
| Tom-Tom | 8 | Op14 | 예 |
| Top Cymbal | 8 | Op17 | 예 |

### 8.2 Bass Drum

일반적인 2-OP 채널과 동일하게 동작. 채널 6의 두 오퍼레이터를 그대로 사용. 낮은 F-Number와 빠른 디케이로 킥 드럼 사운드 생성.

### 8.3 노이즈 생성기 (LFSR)

23비트 선형 피드백 시프트 레지스터:

```c
// Nuked OPL3 구현
n_bit = ((noise >> 14) ^ noise) & 0x01;  // 비트 14와 비트 0 XOR
chip->noise = (noise >> 1) | (n_bit << 22);  // 오른쪽 시프트, 피드백
```

특성 다항식: `x^23 + x^22 + x^15 + x^14 + 1` (Galois 구성)

### 8.4 Hi-Hat / Cymbal 위상 비트 연산

Hi-Hat과 Cymbal은 두 채널(7, 8)의 위상 비트를 XOR 조합하여 복잡한 비주기 파형을 생성한다.

```c
// 위상 비트 추출 (Nuked OPL3)
rm_hh_bit2 = (slot13_phase >> 2) & 1;  // Hi-Hat 슬롯 위상 비트 2
rm_hh_bit3 = (slot13_phase >> 3) & 1;  // Hi-Hat 슬롯 위상 비트 3
rm_hh_bit7 = (slot13_phase >> 7) & 1;  // Hi-Hat 슬롯 위상 비트 7
rm_tc_bit3 = (slot17_phase >> 3) & 1;  // Top Cymbal 슬롯 위상 비트 3
rm_tc_bit5 = (slot17_phase >> 5) & 1;  // Top Cymbal 슬롯 위상 비트 5

// XOR 조합
rm_xor = (rm_hh_bit2 ^ rm_hh_bit7)
       | (rm_hh_bit3 ^ rm_tc_bit5)
       | (rm_tc_bit3 ^ rm_tc_bit5);
```

#### Hi-Hat 위상 출력

```c
if (rm_xor) {
    if (noise & 1)
        phase_out = 0x2D0;  // (0x100 + (0xD0 >> 0))
    else
        phase_out = 0x234;
} else {
    if (noise & 1)
        phase_out = 0x034;
    else
        phase_out = 0x0D0;
}
```

#### Snare Drum 위상 출력

```c
phase_out = ((slot16_phase >> 8) & 0x01) ? 0x200 : 0x100;
if (noise & 1)
    phase_out ^= 0x100;  // 노이즈로 부호 반전
```

#### Top Cymbal 위상 출력

```c
if (rm_xor)
    phase_out = 0x300;
else
    phase_out = 0x100;
```

이들 위상 출력값은 일반 웨이브폼 룩업 대신 사용되어, 엔벨로프와 결합하여 최종 퍼커션 소리를 만든다.

---

## 9. 타이밍 / 클럭

### 9.1 칩 클럭 및 샘플레이트

| 항목 | 값 |
|------|-----|
| 외부 클럭 (OSC) | 14.31818 MHz |
| 내부 분주비 | ÷288 |
| **샘플레이트** | **49,716 Hz** (= 14,318,180 / 288) |
| 오퍼레이터 슬롯 수 | 36 |
| 슬롯당 클럭 | 8 사이클 (288 / 36) |

OPL2는 외부 3.579545 MHz (14.31818 / 4), 내부 ÷72로 동일한 49,716 Hz.

### 9.2 타이머 레지스터

**Timer 1** (레지스터 02h):
- 8비트 업카운터
- 80μs 해상도 (= 12,500 Hz)
- 오버플로우 주기: `(256 - preset) × 80μs`

**Timer 2** (레지스터 03h):
- 8비트 업카운터
- 320μs 해상도 (= 3,125 Hz)
- 오버플로우 주기: `(256 - preset) × 320μs`

타이머는 주로 소프트웨어의 OPL 칩 감지 루틴에서 사용된다:
1. Timer 1에 값을 쓰고 시작
2. Status 레지스터를 폴링하여 오버플로우 확인
3. 오버플로우 시간으로 칩 종류 판별

### 9.3 레지스터 쓰기 타이밍

| 항목 | OPL2 | OPL3 |
|------|------|------|
| Index 쓰기 후 대기 | 3.3μs | 거의 불필요 |
| Data 쓰기 후 대기 | 23μs | 0.28μs |

에뮬레이터에서는 이 대기 시간을 명시적으로 구현할 필요가 없다. 레지스터 쓰기는 즉시 반영하면 된다. (Nuked OPL3는 `OPL3_WriteRegBuffered`로 cycle-accurate 타이밍을 지원하지만, 대부분의 게임에서 불필요.)

### 9.4 에뮬레이터에서의 샘플 생성

DOSBox의 mixer는 **1ms 프레임** 단위로 오디오를 혼합한다. OPL 에뮬레이터는 콜백으로 호출되어 요청된 만큼의 샘플을 생성한다.

```
49,716 Hz ÷ 1000 = 약 50 샘플/ms
```

Nuked OPL3의 리샘플링 기능(`OPL3_GenerateResampled`)을 사용하면 임의의 출력 샘플레이트로 변환 가능.

---

## 10. OPL2 vs OPL3 차이점

| 항목 | OPL2 (YM3812) | OPL3 (YMF262) |
|------|---------------|---------------|
| 오퍼레이터 수 | 18 (9채널 × 2) | 36 (18채널 × 2) |
| 채널 수 | 9 | 18 |
| 4-OP 모드 | 미지원 | 최대 6채널 |
| 웨이브폼 | 4종 (0~3) | 8종 (0~7) |
| 스테레오 | 없음 (모노) | Left/Right/Center |
| 레지스터 세트 | 1개 | 2개 (Primary + Secondary) |
| 쓰기 대기 시간 | 길다 (3.3μs + 23μs) | 짧다 (0 + 0.28μs) |
| 내부 클럭 | 3.579545 MHz | 14.31818 MHz |
| 분주비 | ÷72 | ÷288 |
| 샘플레이트 | 49,716 Hz | 49,716 Hz (동일) |
| 호환 모드 | 해당 없음 | reg 105h bit 0 = 0일 때 OPL2 에뮬레이션 |

OPL3 칩은 전원 켜짐 시 기본적으로 OPL2 호환 모드이다. 레지스터 105h의 비트 0을 1로 설정하면 OPL3 확장 기능이 활성화된다. 대부분의 DOS 게임은 OPL2 모드만 사용하며, 일부 고급 게임과 음악 프로그램만 OPL3 확장을 활용한다.

---

## 11. DOSBox의 통합 방식

### 11.1 모듈 구조

```
sblaster.cpp (SB 에뮬레이션)
    └── OPL 포트 접근 → adlib.cpp로 위임

adlib.cpp (OPL 관리 모듈)
    ├── I/O 포트 핸들러 등록 (0x388~0x38B, 0x220~0x223)
    ├── OPL 엔진 인스턴스 생성 (DBOPL / Nuked / compat)
    ├── mixer 채널 등록 및 콜백
    └── 타이머 관리

dbopl.cpp / opl3.c (에뮬레이션 엔진)
    └── WriteReg(), Generate() 제공
```

### 11.2 I/O 포트 핸들러 등록

```cpp
// adlib.cpp 내부 (DOSBox)
// 표준 Adlib 포트
IO_RegisterWriteHandler(0x388, write_callback, IO_MB, 4);
IO_RegisterReadHandler(0x388, read_callback, IO_MB, 4);

// SB16 base 포트 (0x220~0x223도 OPL로 매핑)
IO_RegisterWriteHandler(0x220, write_callback, IO_MB, 4);
IO_RegisterReadHandler(0x220, read_callback, IO_MB, 4);
```

### 11.3 포트 쓰기 처리 흐름

```
게스트: OUT 0x388, reg_num     → Index 레지스터에 저장
게스트: OUT 0x389, value       → chip.WriteReg(reg_num, value)
게스트: OUT 0x38A, reg_num     → Secondary Index 레지스터에 저장  
게스트: OUT 0x38B, value       → chip.WriteReg(reg_num + 0x100, value)
게스트: IN  0x388              → Status 레지스터 반환
```

### 11.4 Mixer 연결

```cpp
// DOSBox adlib.cpp
mixerChan = mixerObject.Install(OPL_CallBack, rate, "FM");
mixerChan->SetScale(2.0);

void OPL_CallBack(Bitu len) {
    // len = 요청된 샘플 수 (약 50/ms)
    handler->Generate(mixerChan, len);
    
    // 30초간 무음이면 자동 비활성화
    if (all_keys_off_for_30sec) {
        mixerChan->Enable(false);
    }
}

// OPL3 모드: 스테레오 출력
void DBOPL::Handler::Generate(MixerChannel* chan, Bitu samples) {
    Bit32s buf[1024];
    chip.GenerateBlock3(samples, buf);
    chan->AddSamples_s16(samples, (Bit16s*)buf);  // 스테레오
}

// OPL2 모드: 모노 출력
void Generate(MixerChannel* chan, Bitu samples) {
    Bit32s buf[512];
    chip.GenerateBlock2(samples, buf);
    chan->AddSamples_m16(samples, (Bit16s*)buf);  // 모노
}
```

### 11.5 OS Adapter에서의 통합 설계

OS Adapter에서는 DOSBox의 mixer 시스템 대신 자체 오디오 파이프라인을 구성해야 한다.

```
게스트 I/O (0x388~0x38B)
    ↓ VMEXIT → I/O 포트 핸들러
OPL3 에뮬레이터 (Nuked OPL3)
    ↓ OPL3_WriteReg(reg, val)
    ↓ OPL3_GenerateResampled() 호출 (주기적)
PCM 샘플 버퍼
    ↓
호스트 오디오 출력 (HDA 드라이버)
```

Nuked OPL3 API 사용 예:

```c
opl3_chip chip;

// 초기화
OPL3_Reset(&chip, host_sample_rate);  // 예: 48000

// 게스트 레지스터 쓰기 처리
void opl3_port_write(uint16_t port, uint8_t val) {
    switch (port & 3) {
    case 0: opl3_index_primary = val; break;
    case 1: OPL3_WriteRegBuffered(&chip, opl3_index_primary, val); break;
    case 2: opl3_index_secondary = val; break;
    case 3: OPL3_WriteRegBuffered(&chip, opl3_index_secondary | 0x100, val); break;
    }
}

// 게스트 Status 읽기
uint8_t opl3_port_read(uint16_t port) {
    if ((port & 3) == 0) {
        return timer_status;  // 비트 7: IRQ, 비트 6: T1, 비트 5: T2
    }
    return 0xFF;
}

// 주기적 샘플 생성 (호스트 오디오 콜백에서)
void opl3_generate_samples(int16_t *buf, int count) {
    // 스테레오: buf는 count*2 크기
    for (int i = 0; i < count; i++) {
        int16_t samples[4];
        OPL3_GenerateResampled(&chip, samples);
        buf[i*2 + 0] = samples[0];  // Left
        buf[i*2 + 1] = samples[1];  // Right
    }
    // 또는 스트림 API 사용:
    // OPL3_GenerateStream(&chip, buf, count);
}
```

---

## 12. 샘플 생성 흐름 (전체 파이프라인)

하나의 샘플이 생성되는 전체 과정:

```
1. 글로벌 LFO 업데이트
   ├── tremolo 카운터 증가 (삼각파, 210 스텝 주기)
   └── vibrato 카운터 증가 (8단계, 1024 샘플 주기)

2. 엔벨로프 생성기 타이머 업데이트
   └── 64비트 카운터 증가, shift/rate 계산

3. 각 슬롯(0~35) 순차 처리:
   a. 위상 생성 (Phase Generator)
      ├── phase += (f_num << block >> 1) × mult[reg_mult] >> 1
      ├── vibrato 적용 (옵션)
      └── phase_out = phase >> 9 (상위 10비트)
   
   b. 엔벨로프 생성 (Envelope Generator)  
      ├── ADSR 상태 전이
      ├── eg_rout 업데이트
      └── eg_out = eg_rout + TL + KSL + tremolo
   
   c. 피드백 계산 (Op1만)
      └── fbmod = (prev + curr) >> (9 - fb)
   
   d. 오퍼레이터 출력 계산
      └── out = waveform[reg_wf](phase_out + modulation, eg_out)
          = exp[logsin[phase + mod] + (eg_out << 3)]

4. 채널 믹싱
   ├── 2-OP: out = FM(op1→op2) 또는 AM(op1+op2)
   ├── 4-OP: 4가지 알고리즘 중 선택
   └── 스테레오 패닝 (Left/Right 마스크 적용)

5. 전체 출력 합산
   ├── Left = Σ(channel.out × channel.left_enable)
   └── Right = Σ(channel.out × channel.right_enable)

6. 노이즈 LFSR 업데이트 (퍼커션 모드용)
```

---

## 13. 채널-오퍼레이터 매핑

### 13.1 2-OP 멜로디 모드 (18채널)

| 채널 | 0 | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 | 9 | 10 | 11 | 12 | 13 | 14 | 15 | 16 | 17 |
|------|---|---|---|---|---|---|---|---|---|---|----|----|----|----|----|----|----|----|
| Op1 | 0 | 1 | 2 | 6 | 7 | 8 | 12 | 13 | 14 | 18 | 19 | 20 | 24 | 25 | 26 | 30 | 31 | 32 |
| Op2 | 3 | 4 | 5 | 9 | 10 | 11 | 15 | 16 | 17 | 21 | 22 | 23 | 27 | 28 | 29 | 33 | 34 | 35 |

채널 0~8 = Primary 레지스터 세트, 채널 9~17 = Secondary 레지스터 세트.

### 13.2 4-OP 가능 채널 쌍

| 4OP 채널 | 구성 채널 | Op1 | Op2 | Op3 | Op4 | reg 104h 비트 |
|----------|-----------|-----|-----|-----|-----|---------------|
| 0 | 0+3 | 0 | 3 | 6 | 9 | 비트 0 |
| 1 | 1+4 | 1 | 4 | 7 | 10 | 비트 1 |
| 2 | 2+5 | 2 | 5 | 8 | 11 | 비트 2 |
| 9 | 9+12 | 18 | 21 | 24 | 27 | 비트 3 |
| 10 | 10+13 | 19 | 22 | 25 | 28 | 비트 4 |
| 11 | 11+14 | 20 | 23 | 26 | 29 | 비트 5 |

채널 6~8과 15~17은 항상 2-OP만 가능.

### 13.3 퍼커션 모드 (채널 6~8 전용)

퍼커션 모드 활성화 시 채널 6~8의 오퍼레이터가 재배치:

| 악기 | Key-on 비트 | 오퍼레이터 | 레지스터 오프셋 |
|------|------------|-----------|----------------|
| Bass Drum | BD (비트4) | 12, 15 | 10h, 13h |
| Hi-Hat | HH (비트0) | 13 | 11h |
| Snare Drum | SD (비트3) | 16 | 14h |
| Tom-Tom | TT (비트2) | 14 | 12h |
| Top Cymbal | TC (비트1) | 17 | 15h |

---

## 14. 라이선스 고려사항

### Nuked OPL3 (권장)

- **라이선스**: LGPL v2.1+
- **사용 조건**:
  - 수정한 `opl3.c`/`opl3.h`의 소스 코드 공개 의무
  - 수정하지 않고 사용하면 소스 공개 불필요 (이미 공개됨)
  - 정적 링크 시: 사용자가 라이브러리를 교체하여 재링크할 수 있도록 오브젝트 파일 제공
  - 동적 링크 시: 별도 조건 없음
  - OS Adapter 본체 코드는 LGPL 영향을 받지 않음

### DBOPL

- **라이선스**: GPL v2+
- **사용 조건**: GPL이므로 DBOPL을 사용하면 연결된 전체 프로그램이 GPL 적용
- **주의**: OS Adapter가 GPL이 아닌 경우 DBOPL 사용 불가

### 권장 방안

Nuked OPL3를 수정 없이 사용하는 것이 가장 안전하다. LGPL 조건만 충족하면 되며, 코드 품질과 정확도도 최고이다.

---

## 15. 구현 체크리스트

OS Adapter의 OPL3 구현 시 확인해야 할 항목:

### 필수

- [ ] Nuked OPL3 소스(`opl3.c`, `opl3.h`) 프로젝트에 통합
- [ ] I/O 포트 핸들러 등록 (0x388~0x38B, SB16 base+0~3)
- [ ] Index/Data 레지스터 쓰기 처리
- [ ] Status 레지스터 읽기 (타이머 플래그)
- [ ] Timer 1/2 구현 (OPL 감지에 필요)
- [ ] 호스트 오디오 출력과 연결 (HDA 드라이버)
- [ ] 49,716 Hz → 호스트 샘플레이트 리샘플링 (Nuked OPL3 내장 기능 사용)
- [ ] OPL3_Reset() 초기화

### OPL3 동작 확인 항목

- [ ] OPL2 호환 모드 (reg 105h = 0) 기본 동작
- [ ] OPL3 모드 활성화 (reg 105h = 1)
- [ ] 4-OP 모드 (reg 104h)
- [ ] 리듬 모드 (reg BDh bit 5)
- [ ] 8종 웨이브폼
- [ ] 스테레오 출력 (Left/Right)
- [ ] 타이머 감지 루틴 통과

### 성능 고려

- [ ] VMEXIT 빈도 최소화 (I/O 포트 접근은 불가피하게 VMEXIT 발생)
- [ ] 샘플 생성은 배치로 처리 (호스트 오디오 콜백 타이밍에 맞춰)
- [ ] Nuked OPL3는 부동소수점 미사용이므로 UEFI 환경에서 안전
