# 마스터 고치기 장면 (12-19 · 윈도우 PC)

12-09 마스터를 리눅스 마스터와 같은 설정으로 만드는 osab 장면.  마스터 «사본» 에서 한 번 돌리고 (`WBOX_COW=0` — wbox 가 마스터를 복사한
머신 디스크에 쓴다) 꺼진 뒤 그 `C.IMG` 를 새 마스터로 옮긴다 (`docs/platform/DESIGN-WINDOWS-PORT.md` «12-19 마스터»).

| 장면 | 시나리오 디스크에 같이 넣는 것 | 하는 일 |
|---|---|---|
| `w98-dma.txt` | `w98-dma-extra/DMA.REG` | Win98 · w98v — `Enum\ESDI\…\DMACurrentlyUsed` · `Class\hdc\000N\IDEDMADrive0/1` = 01 (IDE DMA) |
| `xp-wc.txt` | `BOCHSVID.SYS` (아래) | XP — 12-13 bochsvid (프레임버퍼 WC) 를 `bochsvd2.sys` 로 · 서비스 `ImagePath` 를 그리로 |

`BOCHSVID.SYS` = `git archive f419a931 tools/guestdrv/nt-bochs` 의 `miniport.c` 를 `tools/guestdrv/nt-bochs/build.sh` 의 miniport 두 줄 + `pefix.py`
로 빌드한 것 (리눅스 12-16 XP 마스터의 드라이버 판).  파일 이름은 대문자 (시나리오 디스크 FAT).
