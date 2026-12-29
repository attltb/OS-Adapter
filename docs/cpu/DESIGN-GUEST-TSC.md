# 게스트 TSC — 흉내 낸 CPU 의 클럭으로, 두 엔진이 같은 값을

코드: `src/guest/cpu/x86/cpu_clock.{h,c}` · `src/kvm.c` §guest-tsc ·
`src/guest/cpu/x86/msr_emu.c`(MSR 0x10 · 0x2A).

## 왜

- TSC 로 CPU 클럭을 재는 당시 프로그램(SpeedSys 등)은 게스트 TSC 가 모델 클럭(예: 200 MHz)으로 흘러야
  맞는 값을 찍는다 — 86Box 도 모델 클럭으로 흐른다.  호스트 클럭으로 흘리면 «Pentium Pro 인데 3.5 GHz».
- 게스트 TSC 는 `tsc_now()`(정지를 빼는 우리 시계)와 **같은 원천**이어야 UI 정지·스냅샷 동안 멈추고
  PIT·장치 시계와 어긋나지 않는다.

## 모양

```
guest_tsc = scale(host_tsc) + off          scale(h) = (h × ratio) >> frac
ratio     = floor(2^frac × guest_khz / host_khz)      ← KVM 과 같은 고정소수점
```

- **JIT**: `gtsc_read()` 가 식을 직접 계산한다 (ioctl 없음).  페이서 판 (`JIT_PACE` 4·5) 은 같은 꼴로 G 를 따른다 (`g_follow_g`).
- **HV**: RDTSC 는 네이티브다 — CPU 가 **같은 식**을 계산하게 만든다.  기울기는
  `KVM_SET_TSC_KHZ`(하드웨어 TSC 스케일링), 절편은 `KVM_VCPU_TSC_OFFSET` 으로 `off` 를
  **그대로** 넣는다.  `frac` 는 KVM 이 알려 주지 않아 벤더로 정한다: SVM 8.32 → 32,
  VMX 16.48 → 48 (`kvm_caps.tsc_scaling_ratio_frac_bits`).  그래서 두 엔진의 값이 비트까지 같고,
  JIT↔HV 전환에서 되감기지 않는다.
- **규칙은 한 곳**(`cpu_clock.c`).  백엔드는 `off` 가 바뀌었을 때만(`gtsc_offset_stale`) 네이티브
  진입 직전에 KVM 에 넣는다 — 바뀌는 사건은 셋: 전원 투입, 정지 해제, 게스트의 WRMSR 0x10.
- **정지**: `tsc_pause_begin/end` 동안 `host_now()` 가 정지 시작점에 서 있고, 끝난 정지의 길이
  `d` 는 `off -= scale(d)` 로 접는다.  `scale` 이 floor 단조라 정지 너머로도 되감기지 않는다.
  KVM 오프셋을 이 모듈 밖에서 움직이는 길(스냅샷 op 의 MSR 되쓰기 같은)을 두지 않는다.
- **MSR 0x10** 은 `msr_emu` 가 소유한다 → KVM MSR 필터가 자동으로 HV 의 RDMSR/WRMSR 0x10 을
  유저스페이스로 보낸다(필터는 `msr_emu_owns()` 에서 도출).  게스트 WRMSR 0x10 = `gtsc_write`.

## 클럭은 한 사실, 소비자는 여럿

ini `cpu_mhz`(없으면 부품의 최상위 빈: **PII 300 · PPro 200**) →
`cpu_clock_select()` 가 86Box `cpu_table` 과 같은 부품 표(속도·배수)에서 고르고 버스를 유도한다.

| 소비자 | 값 |
|---|---|
| 게스트 TSC | `mhz × 1000` kHz |
| i440FX 0x51 (PMCCFG 호스트 버스 strap) | 버스 ≤ 60 MHz → 0x01, ≤ 66.7 → 0x02 (86Box `intel_4x0.c`) |
| MSR 0x2A EBL_CR_POWERON | 배수 비트 25:22 (86Box `cpu.c` 의 `cpu_dmulti` 인코딩) |
| 스냅샷 헤더 `cpu_tsc_khz` | `gtsc_khz()` |
| POST 화면 CPU Clock (auto) | `mhz` |
| `tools/86run.sh` | 같은 `cpu_mhz` → 86Box `cpu_speed`·`cpu_multi` (`OSA86_CPU_SPEED` 가 여전히 덮는다) |

부품이 출하한 적 없는 속도는 기본값으로 바꾸고 `[cpu-clock] ★` 줄을 찍는다(86run 은 거절).

## 한계

- **하드웨어 TSC 스케일링이 없는 CPU**(Intel Skylake 이전 · AMD Zen 이전): KVM 이 호스트보다 느린
  TSC 를 거부한다.  그때는 `frac = 0` — **두 엔진 모두 호스트 속도**로 돈다(`[gtsc] ★ NOT scaled`).
  RDTSC 를 VM exit 로 받아 JIT 처럼 처리하는 길은 KVM 이 그 exit 를 유저스페이스에 넘기지 않아
  커널 수정이 필요하다 — 시스템콜 라인 아래라 안 한다.
- **HV · 페이서 없는 JIT (`JIT_PACE=0`) 에는 사이클 모델이 없다**: TSC 로 잰 클럭은 200 MHz 인데 명령은 호스트 속도로
  돈다.  경과 시간 측정은 맞고, 「명령당 사이클」을 재는 벤치는 비현실적으로 빠른 값을 낸다.  페이서 판 JIT 은 TSC 가 G (모델
  사이클 장부) 를 따른다 (`gtsc_follow_g` — DESIGN-PACER §9.8).
- `KVM_VCPU_TSC_OFFSET` 이 없는 커널(< 5.16)은 오프셋을 MSR 0x10 쓰기로 넣는다 — 커널이 자기
  시점의 호스트 TSC 로 다시 유도하므로 두 엔진이 그 쓰기 지연만큼 어긋날 수 있다.
- 디버그 포트의 `DBG_TSC_PAUSE` 는 게스트가 도는 채로 `tsc_pause` 를 건다 — 그 구간에 HV 로 돌면
  네이티브 TSC 는 흐르고 JIT 은 멈춘다(테스트 도구 전용 경로).
