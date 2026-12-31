# docs — 지도

폴더는 [메모리 라우터](../CLAUDE.md)·`INDEX-*.md` 의 도메인과 **같은 이름**이다.
찾는 것이 어느 도메인인지만 알면 폴더가 정해진다.

| 폴더 | 무엇이 있나 |
|---|---|
| [`ref/`](ref/) | **외부 참고 — 우리가 쓴 것이 아니고 고치지 않는다.** 벤더 소스 트리(bochs·qemu·dosbox·seabios·freedos·opentyrian·secondreality), 하드웨어 스펙 정리, `vbios/` 실 VBIOS 레지스터 덤프 |
| [`cpu/`](cpu/) | 게스트 CPU — JIT 설계, CPU 모드, A20, SMM, 게스트 TSC·클럭·페이서, testcpu 오라클, 성능 벤치 · [`cpu/dsl/`](cpu/dsl/) 명령어 의미론 DSL·컴파일러(dslc) |
| [`device/`](device/) | 장치 에뮬레이션 — VGA/Cirrus/S3, 시리얼·LPT, PCI, MMIO, 디스크·ATAPI, 게스트 타이머, 머신 구성 |
| [`host/`](host/) | 호스트측 앱 — UI, 스냅샷 UX, 스크린샷, 여러 머신 동시에 켜기 |
| [`platform/`](platform/) | 플랫폼·부팅 — Linux+KVM pivot, 설치 배치·설치기·자가 업데이트, 게스트 디스크, 머신 폴더(META), VM 진입 전 setup, 스냅샷 포맷, 윈도우 이식 (할 일 = `TODO-LINUX.md` · `DESIGN-WINDOWS-PORT.md`) |
| [`oracle/`](oracle/) | 대조축 — 86Box(주력)·QEMU·Bochs, 실험 ini 규약, 상류 결함 대장, 86Box 매핑 조사 |
| [`bench/`](bench/) | 벤치 기록 — 모든 PC · OS 의 판별 값과 조건 (`tools/bench-share.py`) |
| [`debug/`](debug/) | 디버그 인프라 (하니스 방법론 · 통합 트랩) |

## 루트에 남는 문서 (세션 진입점)

`README.md` · `README.ko.md`(소개 — 두 언어를 같이 고친다) · `CONTRIBUTING.md`(코드를 고치려는 사람의 입구) · `THIRD-PARTY.md`(가져다 쓴 코드와 라이선스 — 남의 코드를 넣거나 옮겨 오면 같이 고친다) · `CLAUDE.md`(프로젝트 규약) · `DEBUG-INFRA.md`(디버그 도구 규약) · `DEVICE-TARGET.md`(구현된 장치 현황).

## 쓰는 규칙

- **`ref/` 는 읽기 전용**이다. 우리 판단을 거기 적지 않는다.
- 문서는 **현재 상태**를 적는다. 「예전엔 X였다」는 git 이 안다 — 되밟을 함정일 때만 한 줄 남긴다.
- 수정 이력·진행 경과·시도 실패담은 문서에 쌓지 않는다.

문서와 주석이 가리키는 `bench-results/…` 는 측정 원자료다 — 잰 컴퓨터에만 있고 저장소에는 없다 (2026-12-29).  나눌 값은 `docs/bench/`.
