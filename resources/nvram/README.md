# 당대 BIOS NVRAM 시드

`system_bios = real` 축에서 **첫 부팅을 "BIOS 가 이미 자기 CMOS 를 쓴 뒤" 상태로
시작시키기 위한** 512바이트 `cmos_data_t` 블롭들.  Makefile (`SYSBIOS_NVRAM_INC`) 이
VMM 에 박아 넣고, 저장된 CMOS 가 없는 첫 부팅에 `cmos_init` 이 그 축에서만 쓴다.

## 왜 필요한가

당대 BIOS 는 자기가 authored 하지 않은 NVRAM 을 신뢰하지 않는다.  처녀 NVRAM 이면
`CMOS checksum error - Defaults loaded` 를 찍고 F1 을 기다린 뒤 자기 레이아웃을 쓰는데,
**그건 결함이 아니라 정상 동작이다** — 같은 ROM 을 순수 86Box 축에서 nvr 만 지우고
돌려도 화면이 같다(2026-08-04 측정).  그래서 우리 `priority` 오버레이(CMOS 0x3C)는
그 BIOS 가 레이아웃을 쓴 **다음** 부팅에만 얹을 수 있었고, 비교검증마다 부팅을 두 번
해야 했다.  재부팅 경로 자체가 불안정한 동안에는 그게 변수를 하나 더 얹는다.

시드가 있으면 첫 부팅이 곧 예전의 둘째 부팅이다 — 체크섬 에러도, F1 도 없다.

## ★예전 「공장 CMOS.BIN」 결함과 무엇이 다른가

이미지 빌드는 한때 **모든** 이미지에 `/CMOS.BIN` 을 스테이징했고
(커밋 `deceda5` 에서 삭제), 그게 다음을 망가뜨렸다:

- 내용이 `cmos_init()` 기본값을 **손으로 베낀 합성 블롭**이었다 — 어떤 BIOS 도 쓴 적
  없는 바이트열.
- **전 축에 적용**됐다.  SeaBIOS 축에서도 갓 만든 이미지의 첫 부팅에
  `g_cmos_restored`(= "저장된 NVRAM 을 불러왔다, 첫 부팅이 아니다")를 참으로 만들어
  **ini CMOS 시더 전체가 존재 이래 한 번도 안 돌았다.**

여기 있는 블롭은 둘 다 반대다:

- **진짜 authored 블롭**이다.  그 Award ROM 이 우리 장치 위에서 POST 를 완주하며 직접
  쓴 것을 그대로 떴다.  체크섬이 유효하고(`sum(0x10..0x2D) == 0x2E/0x2F`), 0x3C 는 그
  BIOS 자신의 기본값 `0xF1` 이다 — 86Box 의 독립 authored nvr 과 **바이트 일치**.
- **`system_bios = real` 인 이미지에만** 스테이징된다.  SeaBIOS 축은 손대지 않으므로
  거기 시더들은 예전 그대로 돈다.  그 축에서 `g_cmos_restored` 가 참이 되는 것은
  실제로 저장된 NVRAM 이 있을 때뿐이다.

즉 "우리가 지어낸 상태를 전 축에 강요"가 아니라 "그 BIOS 가 쓴 상태를 그 BIOS 의
축에만 되돌려주기"다.

## 파일

| 파일 | ROM | 기계 |
|---|---|---|
| `p65up5-ndkn0218.cmos.bin` | `NDKN0218.AWD` (Award 4.51PG) | ASUS P65UP5 / i440FX |
| `vli486sv2g-0402.cmos.bin` | `0402.001` (Award 4.51G) | ASUS VL/I-486SV2GX4 / SiS 471 — 처녀 NVRAM → F1 뒤의 값 (디스크 «None»).  디스크 칸은 첫 부팅에 `cmos.c` §nvram-486 이 붙은 디스크대로 채운다 |

이름은 **ROM 파일명을 따른다**.  다른 ROM 에는 다른 레이아웃이 필요하므로, 시드는
반드시 그 ROM 이름으로 찾도록 되어 있다 — 없으면 스테이징을 건너뛰고 예전의 두 번
부팅 동작으로 돌아간다(조용한 오적용 대신).

## ORIGIN — 다시 뜨는 방법 (자산이 없거나 ROM 이 바뀌었을 때)

포인터가 아니라 이 레시피가 정본이다.  자산은 재생성 가능하다.

```bash
# 1) 그 축을 처녀 이미지로 돌린다 (시드를 먼저 치워야 처녀가 된다)
mv resources/nvram/<rom>.cmos.bin /tmp/
rm -f build/os-adapter-blank-1024-raw.img
tools/qrun.sh start experiments/ini/win95/install-kor-realbios.ini (소실) \
              KVM_AUDIO_DEVICE=null SDL_AUDIODRIVER=dummy

# 2) `CMOS checksum error - Defaults loaded` + `Press F1` 까지 기다린 뒤 F1.
#    POST 를 끝까지 통과시켜야 BIOS 가 레이아웃을 완성한다
#    (`DISK BOOT FAILURE` 까지 가면 완료 — 빈 디스크라 정상이다).
tools/qrun.sh keys f1

# 3) 게스트 쓰기는 2초 정착 후 자동 플러시된다(커밋 3bbe552).
#    로그의 `CMOS: saved to metadata partition` 이 2회가 될 때까지 기다린 뒤 정지.
tools/qrun.sh stop

# 4) 뽑아서 검증 — 체크섬이 맞아야 한다.  안 맞으면 플러시 전에 멈춘 것이다.
#    머신 폴더의 CMOS.BIN — qrun 이미지에서는 tools/vol-file.sh, prun 이면 그 폴더에서 바로 복사.
mkdir -p /tmp/nvr
tools/vol-file.sh <이미지> get /machines/<머신>/CMOS.BIN /tmp/nvr/CMOS.BIN
python3 - <<'PY'
d=open('/tmp/nvr/CMOS.BIN','rb').read(); s=d[6:6+128]
chk=sum(s[0x10:0x2E])&0xFFFF
print('checksum ok:', chk==(s[0x2E]<<8|s[0x2F]), '0x3C=%02X 0x32=%02X'%(s[0x3C],s[0x32]))
PY
cp /tmp/nvr/CMOS.BIN resources/nvram/<rom>.cmos.bin
```

★**검수 기준**: 체크섬 일치 + `0x32`(세기) 가 `0x20` + `0x3C` 상위 니블이 `0xF`.
`0x32` 가 `0x19` 로 나오면 [세기 결함](../../src/guest/cmos/cmos.c) 이 되살아난
빌드에서 뜬 것이다(커밋 `20d77fe` 이전) — 버리고 다시 떠라.

★**RTC 는 들어 있지 않다**.  `0x00-0x0D` 는 0 이고 시각은 `rtc_offset_secs` 가
나른다 — 시드가 특정 날짜를 고정시키지 않는다.
