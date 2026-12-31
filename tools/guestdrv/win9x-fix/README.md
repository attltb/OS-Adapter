# win9x-fix — Windows 95 / 98 / Me 패치 디스크 (부팅 플로피)

윈도우 자체의 버그 둘을 고친다 — 패치하지 않으면 Host CPU · Hybrid 엔진에서 뜨지 않는다 (JIT 은 괜찮음).

| 윈도우 | 보이는 것 | 버그 | 바뀌는 파일 (한글 95 OSR2 · 98 SE) |
|---|---|---|---|
| 95 | 부팅 중 «IOS … Windows 보호 오류» (한글판은 글자가 깨져 보임) | CPU 속도 재기가 0 으로 나눔 | `IOS.VXD` · `ESDI_506.PDR` · `SCSIPORT.PDR` |
| 98 · 98 SE · Me | 바탕화면이 안 뜸 | 메모리 매핑을 바꾸고 TLB 를 안 비움 | `VMM32.VXD` · `NDIS.VXD` |

쓰는 법: 머신의 A: 에 넣고 켠다 → 아무 키 → «DONE» → 디스크를 빼고 다시 켠다.

- `build.sh [out.img]` → `build/guestdrv/osa-win9xfix.img`.  patcher9x (JHRobotics · MIT) 의 부팅 플로피에서 FreeDOS · CWSDPMI · `PATCH9X.EXE` 만
  그대로 가져오고, 화면 글과 자동 시작은 `files/` 다.  고치는 것은 `tlb,speed` 뿐 (메모리 한계 등 다른 패치는 안 넣는다).
- 설치기에는 안 넣는다 — Glide 패스스루 드라이버 CD 와 함께 사이트에서 따로 내놓는다 (2026-12-29 사용자).
  내놓을 묶음 (디스크 셋 + 라이선스가 요구하는 소스 · 릴리스 글) = `tools/guest-disks.sh` → `build/guest-disks/`.  FreeDOS 두 파일은
  공식 1.4 패키지의 것과 바이트까지 같다 (스크립트가 대조) — 그 패키지 (소스가 들어 있다) 를 같이 올린다.
- 실험에서는 `floppy_a = 3.5_hd vmdrivers:/osa-win9xfix.img`.  마스터 이미지를 고칠 때는 `tools/p9x-master.sh`.
