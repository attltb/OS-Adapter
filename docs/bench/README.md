# 벤치 기록 — PC · OS 사이에서 나눠 보기

`runs/*.json` = 캠페인 하나에 파일 하나.  **판마다의 값과 잰 조건**이 들어 있고 git 으로 나눈다 — 잰 PC 의 폴더를 열지 않아도 비교된다.
파일이 캠페인마다 따로라 여러 PC · 브랜치가 동시에 더해도 합칠 때 부딪히지 않는다.

| 자리 | 무엇 | 커밋 |
|---|---|---|
| `bench-results/<폴더>` (윈도우 `build/win/…`) | 원자료 — 로그 · 화면 · 바이너리 | 안 함 (잰 PC 에만) |
| **`docs/bench/runs/`** | 판별 값 + 조건 (한 파일 1–9 KB) | **함** |
| [`docs/cpu/BENCH-COMPARISON.md`](../cpu/BENCH-COMPARISON.md) | 고른 결과의 요약 · 해석 · 닫힌 조사 | 함 |

## 보기 — 파이썬 표준 라이브러리만 (윈도우는 앞에 `python`)

```sh
git pull
tools/bench-share.py list xp                                             # 이름에 xp 가 든 기록
tools/bench-share.py compare 20261213-1625:ours-HV_ONLY 20261216-1056:ours-HV_ONLY   # 기록:축 (이름은 하나로 정해질 만큼만)
tools/bench-share.py compare <PC 1 기록>:ours-HV_ONLY <PC 2 기록>:ours-HV_ONLY --ratio qkvm   # 다른 PC 끼리
```

- 맨 위에 **조건이 다른 것** (PC · 커널 · 빌드 · 마스터 · 시나리오 · 노브) 이 먼저 나온다.  그것부터 읽는다 · «?» = 기록에 없음.
- **PC 가 다르면 절대값 차이는 우리 코드의 차이가 아니다.**  `--ratio <축>` = 같은 PC 에서 잰 대조 축의 몇 배인가.
  같은 PC 의 윈도우 ↔ 리눅스는 절대값으로 봐도 된다 (시나리오 · 마스터가 같을 때).
- `≈` = 판들의 범위가 겹침 — 차이라고 말하지 않는다.

## 남기기

- **osab-campaign.sh · bench-suite.sh** 는 시작 때 조건을 찍고 끝나면 스스로 `runs/` 에 쓴다 (`BENCH_SHARE=0` = 안 씀).
  **커밋 · 푸시해야 다른 PC 가 본다.**  나눌 값어치가 없는 시험 판이면 그 파일을 지운다.  무엇을 본 판인지 `--note` 로 남긴다 (다시 `record` 하면 덮어쓴다).
- 이미 있는 결과 폴더: `tools/bench-share.py record <폴더> --here` (그 PC 에서).  `--here` 로 지금 채운 칸은 `filled_later` 에 이름이 남는다.
  폴더 꼴 = `<축>/r1/OUT.TXT …` (osab) 또는 `<축>/<앱>.1.out` (DOS).  시계 비율이 없는 판은 빠진다 — 일부러 넣으려면 `--no-clock-ok`.
- 하니스 없이 잰 값 (두 번째 축은 같은 `--name --date` 로 한 번 더):
  `tools/bench-share.py add --name w98v-notepad --date 20261215-1800 --axis ours-HV_ONLY --cond master=eebb89bd303f1f61 "창 notepad 데운 ms=12.6,12.9,12.9"`
- 축 이름은 하니스와 같게: `ours-HV_ONLY` · `ours-HYBRID` · `ours-JIT_ONLY` · `qkvm` · `qtcg` · `dosbox`.  항목 이름도 기존 기록과 **글자까지 같아야** 한 줄에 놓인다.
- PC 는 CPU 모델 + OS 로 부른다 (`amd-ryzen-3-2200g-linux`).  컴퓨터 이름 · 사용자 이름은 적지 않는다.

화면에만 점수가 남는 앱 (TopBench · Chris · SpeedSys) 은 기록에 없다.
12-13 · 12-14 DOS 폴더의 `table.md` 는 평균이라 여기 중앙값과 조금 다르다 (예: 3DBench HYBRID 742.3 ↔ 753.5).
