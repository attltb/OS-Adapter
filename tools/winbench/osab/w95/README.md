# osab `w95` — Win95 OSR2 한글 · WinBench 96 Processor (12-14 · 새 PC)

`tools/winbench/osab/osab-run.sh <축> w95 tools/winbench/osab/scen/w95-wb96.txt <출력>` — 축 = ours@HV_ONLY · ours@HYBRID ·
ours@JIT_ONLY · qkvm · qtcg · dbx.  시나리오 = 로그온 20 s 뒤 표식 → `WB96 AUTO APROC.INI` (suite PROC.WBS = Processor/16-Bit ·
32-Bit · ExitWindows=False · ExitBenchmark=True) → 표식 → 내보내기 `PROC.TXT` 를 시나리오 디스크로 → 끔.
osab-sum 이 `PROC.TXT` 의 `CPUmark16` · `CPUmark32` 를 읽는다.  86Box 기준값 (10-11 옛 PC · PII 300 · 32 MB · Trio64 · 실 BIOS)
= 1130 · 1500 — 86Box 는 사이클 단위라 호스트와 무관 · 다시 재지 않는다 ([[project_winbench96_three_axis]]).

## 마스터 셋 (build/w95bench/ · 보관 experiments/masters/bench-20261209/)

| 파일 | 축 | 만든 법 |
|---|---|---|
| `w95-master.img` (+ `.sha16`) | 우리 세 축 | `WIN95-trio64-installed-kor-4g-p9x.osad` (patcher9x speed) 펼침 + WinBench 96 (아래) + osab · WIN.INI `run=C:\WINDOWS\OSAB.EXE` · MSDOS.SYS `AutoScan=0` → 우리 HV 에서 한 번 띄워 `regdel HKLM …\Run Voodoo2` (마스터는 Voodoo2 를 깐 기계에서 설치됐다 — 없으면 로그온 때 «glide2x.dll expected Voodoo^2» 창) |
| `w95-master-qemu.img` (+ `.stamp` base=) | qkvm · qtcg | `w95-master.img` (Voodoo 지우기 전 판) 을 qtcg + std 카드 + Win95 CD (`OSAB_QEXTRA="-drive file=<win95_OS2_Korean_x86.iso>,media=cdrom,if=ide,index=2,readonly=on"`) 로 띄워 «Standard PCI Graphics Adapter (VGA)» 드라이버 설치 (원본 경로 `E:\WIN95`) → 재시작 → 같은 regdel |
| `w95-master-dbx.img` (+ `.stamp`) | dbx | `DOSBOX-W95KOR-trio64-bench95.osad` (10-13 DOSBox-X 안에서 처음부터 설치 · WB96 · Sandra · WB99 · WinTach 포함) 펼침 + osab · WIN.INI run · `APROC.INI` · AutoScan=0 → dbx 축에서 한 번 띄운 사본 |

WinBench 96 = DOSBox-X 마스터의 설치본에서 `C:\ZDBENCH\{WB96, RESULT96.ZDB, ERRORS.TXT, SYSINFO.INI}` · `WINDOWS\WB96.INI` ·
`WINDOWS\SYSTEM\BWCC.DLL` 를 옮겼다 (WB96 설치기가 그 밖에 쓴 파일 없음 — SYSTEM 비교) + `APROC.INI`.

## 왜 Trio64 · 왜 QEMU 만 std

- Cirrus Win95 마스터 (`WIN95-cirrus-installed-kor-4g` + patcher9x) 는 하드웨어 CPU (우리 HV · QEMU-KVM 둘 다) 에서 바탕 화면
  모래시계로 멈춘다 (아이콘 · 트레이 안 뜸).  같은 이미지가 우리 JIT 에선 뜨고, Trio64 마스터는 HV 에서 떴다.  우리 쪽 원인 = HV 쓰기 묶음이 BLT 시작을 늦춤, 12-16 고침 (§cl-blt-order · DESIGN-HV-EXITS §1).
- 패치 없는 Win95 는 하드웨어 CPU 에서 «IOS 초기화 보호 오류» (속도 버그) → patcher9x 필수.
- QEMU 에는 Trio64 가 없다 → std 카드 + Win95 표준 VGA 드라이버 (640×480 · 16 색).  CPUmark 는 CPU 시험이라 화면을 거의 안 쓴다.
- QEMU-KVM 축은 `kernel_irqchip=split` (osab-run.sh 기본 · 12-16) — QEMU 기본값 (커널 PIT) 에선 WB96 이 시작하자마자 나누기 오류 (UPSTREAM-DEFECTS §2.8).
- std 드라이버를 QEMU-KVM 에서 깔면 재시작 뒤 치명적 오류 0D (VMM(01)+1860) — qtcg 에서 깔면 이후 KVM 도 정상 (12-14).

## 다른 것 (못 맞춤)

화면 (우리 1024×768×32 Trio64 · QEMU 640×480×4 std · DOSBox-X Trio64) · 칩셋 · 보이는 CPU (HV · KVM = 호스트 · JIT = 우리 모델 ·
TCG = pentium2 · DOSBox-X = pentium_ii) · DOSBox-X 마스터는 다른 설치본 (같은 CD · 같은 WB96 원본).
