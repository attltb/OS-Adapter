# tools/ — 무엇을 할 때 어느 도구

한 줄 = 도구 하나. 사용법은 각 파일 머리 주석에 있고 여기 옮기지 않는다. 새 도구를 넣거나 지우면 이 목록도 고친다 —
`make tools-check` (`tools/index-check.py`) 가 빠진 것 · 없는 것 · 없는 도구를 가리키는 문서를 잡는다 (`make pivot` 도 경고로 알린다).
`(부품)` = 다른 스크립트나 Makefile 이 부른다. 직접 돌릴 일은 거의 없다.

## 시작

- `setup-dev.sh` — ★새 우분투에 빌드 · 실행 준비물 전부 (패키지 + FreeDOS CD)
- `osa-tool.sh` — ★바깥 도구 (대조 가상머신 · 컴파일러) 의 자리 · 없으면 구하는 법 · 스크립트는 경로를 적지 말고 이것을 부른다
- `tools.conf` — 그 도구들의 목록 (하나뿐인 정의)

## 게스트 실행 (우리 VMM)

- `prun.sh` — ★기본. 헤드리스로 ini 하나를 켜고 shot · key · snap · stop (DEBUG-INFRA §2)
- `qrun.sh` — 같은 명령을 어플라이언스 (QEMU 안) 에서 · 디스크 구성이 본질인 작업만
- `qctl.py` — 켜진 qrun 세션 조작 (콘솔 명령 · 스냅샷 꺼내기)
- `qmp.py` — qrun 용 QMP 한 줄 (부품)
- `dev-run-vmm.sh` — `make new` / `new-drm` 의 실행부 (부품)
- `dev-key.sh` — `make new` 로 켠 판에 키 넣기
- `run-on-vt.sh` — 새 VT 에서 root 로 실행 (`make new DRM=1` · 부품)
- `no-compositor.sh` — 데스크톱 합성기를 끄고 명령 실행, 끝나면 되돌림
- `wnew.sh` — 윈도우의 `make new` (Git Bash)
- `wnew.cmd` — wnew.sh 를 PowerShell / cmd 에서
- `wbox.sh` — 윈도우 박스 러너로 ini 실행 (사용자와 같은 길)
- `wbox.cmd` — wbox.sh 를 PowerShell / cmd 에서
- `wbox-launch.ps1` — 바로가기와 같은 방식으로 Manager 띄우기 (부품)
- `run-appliance-qemu.sh` — 호스트 커널 + 우리 initramfs 만 QEMU 로
- `osa-runlib.sh` — prun · qrun 공통 수명 관리 (부품)
- `osa-busy.sh` — 다른 에뮬레이터가 돌고 있으면 막음 (부품)
- `osa-paths.sh` — osa-paths.conf 읽기 (부품)
- `99-osadapter-loop-ignore.rules` — 호스트 데스크톱이 우리 loop 장치를 무시하게 (`make dev-udev-install`)

## ini · 머신 폴더 · 게스트 디스크

- `config.py` — 실험 ini 읽기 · 검사 · 변환 (모든 하니스의 입구) · `check <ini>` = 여기서 돌 수 있나, 없는 파일은 어떻게 구하나 · `resolve <ini>` = 실제 파일로 푼 JSON
- `ini_v3.py` — v3 꼴 ini 를 `config.py` 의 안쪽 꼴로 내림 · 틀린 ini 는 v3 말로 거절 (`config.py` 가 부름)
- `ini_axes.py` — ini 의 게스트 PC 를 QEMU · 86Box · Bochs · DOSBox 의 말로 · 없는 장치면 거절 (`config.py` 가 부름 · 축마다 다른 점 = ini 의 `[axis.*]`)
- `ini-v3-selftest.py` — 그 시험: 틀린 ini 가 듣는 말 · 맞는 ini 가 되는 것 (3 초)
- `assets.py` — 라이브러리 자산: 어디 있나 · 없는 파일과 구하는 법 · `get <이름>` 으로 받기 (볼륨 번호의 정본)
- `devspec.py` — ★머신 클래스 · 장치 슬롯 · 옵션의 정본
- `ini-fanout.py` — ini 한 장 → 카드 3 × BIOS 2 사본
- `migrate-device-keys.py` — 옛 평면 장치 키 ini → 슬롯 키
- `make-machine-dir.sh` — ini → 머신 폴더 (부품)
- `make-install-dir.sh` — 머신 폴더들 → 설치 폴더 (부품)
- `make-test-boot.sh` — ini 없이 VMM 을 바로 돌릴 빈 머신 폴더 (부품)
- `run-guest-images.sh` — ini 의 `[disk.*]` 실행용 사본 (부품)
- `run-lib-disks.sh` — 라이브러리 디스크 목록 + 덧씌우기 (부품)
- `win-lib-disks.sh` — 그 윈도우판 (부품)
- `run-keep.sh` — `make new` 가 리셋하기 전에 이전 판 보관 (부품)
- `make-guest-image.sh` — 빈 게스트 디스크 이미지
- `make-testcd.sh` — 시험용 CD 자산 (`testcd`: 합성 cue · ISO · 5 GB DVD)
- `osad.py` — OSAD 델타 이미지 만들기 · 펼치기
- `scratch.sh` — 쓰고 버릴 파일의 임시 폴더 (메모리에 들어가면 메모리 · 아니면 build/) — 새 스크립트의 큰 임시 폴더는 이것으로
- `promote-master.sh` — 끝난 판의 디스크 → 설치 마스터 + ini
- `promote-direct.sh` — 끝난 판의 C: → 그 ini 의 마스터에 덮기
- `import-86box-disk.sh` — 86Box 에서 설치한 디스크 → 우리 마스터 + ini
- `p9x-master.sh` — Win9x 마스터에 patcher9x 적용
- `win31-cirrus-mode.sh` — Win3.1 / Cirrus 마스터의 색 · 해상도 바꾸기
- `virge-win31-mode.sh` — Win3.1 한글판 / ViRGE 마스터의 색 · 해상도 바꾸기
- `scene-set.sh` — 장면 디스패처 마스터에 «이번에 돌릴 것» 쓰기

## 파일 시스템 · 매체 변환

- `vol-file.sh` — 어플라이언스 · 설치 디스크 이미지 안의 파일 넣고 빼기 (ext4)
- `vm-fill-volume.sh` — 폴더 통째로 파일 시스템 이미지에 (root 없이)
- `exfat-add.py` — 새 exFAT 이미지에 파일 넣기
- `fat-edit.py` — mtools 가 없는 호스트용 FAT 편집 (부품)
- `ccd2cue.py` — .ccd → .cue
- `mds2ccd.py` — .mds → .ccd + .img
- `mds2cue.py` — .mds → .cue + .bin
- `eltorito-extract.py` — ISO 의 부팅 이미지 꺼내기
- `mbr-bootstrap.asm` — 표준 MBR 부트스트랩 소스
- `mbr-bootstrap.bin` — 그 빌드 결과 (부품)

## 시험용 픽스처 만들기

- `build-duke800-fixture.sh` — Duke3D VBE 800x600 (37 Hz 재현)
- `build-kbpoll-fixture.sh` — KBPOLL (키보드 폴링)
- `build-lfbtest-fixture.sh` — VBE 선형 프레임버퍼
- `build-testcpu-fixture.sh` — TESTCPU
- `build-vbetest-fixture.sh` — SciTech VBETEST
- `build-nic-driver-floppy.sh` — Win9x RTL8029 드라이버 디스켓
- `build-test-fs.sh` — fs_volume 검증용 작은 파일 시스템
- `make-net486-floppy.sh` — NE2000 패킷 드라이버 + mTCP 디스켓
- `synth-multi-cue.py` — 파일 여러 개짜리 CUE
- `synth-mixed-cue.py` — 섹터 크기가 섞인 CUE
- `recint-cd.py` — CD 녹음 시험용 톤 CD
- `fdprobe.asm` — INT 13h 플로피 상태 확인 (.COM)
- `setup-watcom.sh` — OpenWatcom 설치 (시험 .COM 컴파일러 · tools/watcom)

## CPU · JIT 검증

- `gate-quick.sh` — ★빠른 게이트: CPU · JIT 를 고친 커밋 전
- `testcpu-pivot-campaign.sh` — TESTCPU 클래스별 캠페인
- `testcpu-diff.py` — TESTCPU 결과 ↔ 골든
- `testcpu-audit.py` — TESTCPU 의 사각지대 찾기
- `gen-testcpu.py` — TESTCPU 폼 생성기 (부품)
- `gen_dslcover.py` — DSL 에서 유도한 폼 생성기
- `dslcover_forms.py` — 그 결과 목록 (부품)
- `pivot-run.sh` — kvm-vmm 자체 시험 헤드리스 실행
- `check-x87-users.sh` — §x87-always 계약 검사
- `gtime-audit.py` — 장치 코드가 게스트 시각을 guest_now() 로만 읽는지
- `gtime-allow.txt` — 그 예외 목록 (부품)
- `jit-rr-check.sh` — JIT_RECORD / REPLAY 자기검증
- `jit-rr-scan.py` — .rr 기록에서 언제 무엇이 들어왔는지
- `fam-profile.py` — JIT_STATS=fam,dev 로그 → 명령 · 장치 접근 프로파일
- `v86cost-report.py` — V86COST.COM 결과 → ns/op 표

## DSL · 코드 생성

- `dslc.py` — 게스트 명령 의미론 DSL 컴파일러 (부품)
- `dslc-test.py` — dslc 가 틀린 입력을 거절하는지
- `dslc-calc-test.py` — dslc 식 내리기를 실행해 대조
- `dslc-mono-check.py` — `<>` 가 남지 않았는지 트리 전체 검사
- `jemgen.py` — .jem → C 방출 함수 (부품)
- `gen-simd-linkmap.py` — linkmap.tsv 의 MMX / SSE 행
- `gen-devspec.py` — devspec.py → C 표 (부품)
- `gen-banshee-modes.py` — Voodoo3 VBIOS 모드 표
- `gen-cirrus-modes.py` — Cirrus VBIOS 모드 표
- `gen-s3-modes.py` — ViRGE · Trio64 VBIOS 모드 표
- `gen-voodoo-layout.py` — voodoo_t 필드 배치 → 86Box 헤더 (스냅샷 교환)
- `gen-scancode-set2.py` — set 1 → set 2 스캔코드 표
- `gen-terminus.py` — Terminus 글꼴 → C
- `gen-unifont.py` — Unifont → C
- `gen-logo.py` — POST 로고
- `gen-sb-cert-h.sh` — Secure Boot 인증서 → C 헤더
- `gen_snap_layout.c` — snap_inspect.py 가 쓰는 구조체 오프셋 (부품)
- `osa-edid.c` — 게스트 모니터 모델의 EDID 를 파일로

## 화면 (VGA) 검증

- `verify-vga.sh` — ★시나리오 하나를 우리 축 · 86Box 에서 돌려 보고 두 벌 (`--ours` = 우리만)
- `vga-golden.sh` — 86Box 답을 얼려 두고 우리 것과 대조
- `vga-golden-fields.py` — 골든과 어긋난 필드 짚기
- `read-guest-report.sh` — 게스트 디스크에서 VGAREP.TXT 꺼내기
- `vga-case.sh` — 퍼즈 케이스 몇 개만 두 축에서
- `vga-frames.sh` — 시나리오가 그린 프레임 전부, 두 축
- `vga-hold.sh` — K 단계에서 멈추고 화면 유지
- `vga-aperture.sh` — 읽기 불일치의 실제 바이트, 두 축
- `aperture-diff.py` — 그 덤프 비교
- `frame-diff.py` — 두 축 프레임이 어떻게 다른지
- `frame-raw2png.py` — F<nn>.RAW → PNG
- `frame-sheet.py` — 프레임 전부를 한 장에
- `pat-decode.py` — 시험 무늬가 스스로 적은 좌표 읽기
- `vga-report.py` — 우리 로그에서 시나리오 보고 복원
- `shot-text.py` — 텍스트 모드 스크린샷 → 글자
- `screentext.py` — 텍스트 모드 스크린샷 → 바이트 (한글 EUC-KR)
- `shots.sh` — 스크린샷 여러 장을 한 장으로
- `vbeinfo-diff.py` — VBE 정보: 우리 VBIOS ↔ 실 ROM
- `v3vdump-diff.py` — Voodoo3 레지스터: 우리 VBIOS ↔ 실 ROM
- `vgatrace-record.sh` — 앱 하나의 VGA 동작 기록
- `vgatrace-rerecord.sh` — vgatrace-recipes.tsv 대로 다시 기록
- `vgatrace-recipes.tsv` — 기록 방법 표 (부품)
- `vgatrace-recipes.proven` — 바이트까지 재현된 기록 목록 (부품)
- `virge-win31-record.sh` — ViRGE Win3.1 드라이버의 모드 설정 기록
- `decode-vga-trace.py` — VGATRACE.BIN 읽기
- `vgatrace-gen.py` — 기록 → 시나리오 표 (C 헤더)
- `scen-catalog-gen.py` — 기록 전부 → 중복 없는 검증 목록

## 86Box · Bochs 대조

- `86run.sh` — ★86Box 를 같은 ini 로 (오라클 섀시 고정)
- `86any.sh` — 86Box 를 임의 기계로
- `build-86box-disk.sh` — 게스트 C: → 86Box 용 디스크 (부품)
- `brun.sh` — Bochs 를 같은 ini 로
- `build-bochs.sh` — 그 Bochs 빌드
- `trace-diff.sh` — 장치 추적 줄: 우리 ↔ Bochs
- `io-axis-diff.py` — 포트 I/O 흐름: 우리 ↔ 86Box
- `s3snap-run86.sh` — 86Box 스냅샷이 S3 2D 엔진을 되살리는지
- `s3snap-verify.py` — 스냅샷에 S3 2D 레지스터가 실렸는지
- `virsnap-run86.sh` — 86Box 스냅샷이 ViRGE 스트림 · S3D 를 되살리는지
- `virsnap-verify.py` — 스냅샷에 ViRGE MMIO 장치 둘이 실렸는지
- `xkey.c` — X 화면에 키 조합 누르기 (86Box 창 조작)

## 스냅샷 · 재현

- `snap_inspect.py` — 스냅샷 내용 보기 · 해석 라이브러리
- `snap_splice.py` — 스냅샷 사이에 장치 상태 옮기기 (이분용)
- `snap_migrate_pending_us.py` — 옛 스냅샷에 진행 중 완료 시각 넣기
- `snap-autoload-test.sh` — 부팅 때 자동 불러오기 시험
- `make-repro.sh` — 앱 안 스냅샷 → 재현 실험
- `make-repro-86box.sh` — 86Box 스냅샷 → 재현 실험
- `repro-ini.awk` — 재현 ini 만들기 (부품)
- `decode-irqev.py` — /IRQEV.BIN (IRQ 사건)
- `decode-devlog.py` — /DEVLOG.BIN (장치 사건)
- `decode-i8042.py` — /I8042.BIN (키보드 컨트롤러)
- `decode-audiodbg.py` — Ctrl+Alt+A 소리 진단

## 소리 · 네트워크 · 입력 · USB · 포트 시험

- `run-audio-test.sh` — 톤 시나리오 처음부터 끝까지
- `audio-analyze.py` — WAV 음량 · 기본 주파수 · 무음 · 잘림
- `audio-spectral.py` — WAV 스펙트럼
- `audio-level.py` — 날 PCM 의 구간별 음량
- `avsync-analyze.py` — 녹화물의 소리 · 화면 어긋남
- `midisyn-check.py` — MPU-401 GM 신스 판정
- `sb16rec-run.sh` — SB16 녹음 (마이크 없이)
- `net-echo.py` — NE2000 지속 통신용 UDP 에코 서버
- `r9-origin.py` — NE2000 지속 통신용 HTTP 서버
- `pcap-http-verify.py` — 게스트가 받은 HTTP 바이트 ↔ 원본
- `pcap-ipx-verify.py` — IPX 터널이 실제로 오갔는지
- `test-evdev-uinput.sh` — evdev 입력 경로 (가상 키보드 · root)
- `test-drm-vkms.sh` — DRM 모드 설정 (vkms · root)
- `test-picker.sh` — Picker 의 실제 마운트
- `com-host-test.py` — COM 패스스루의 반대쪽 끝
- `usb-fake.py` — QEMU usb-redir 용 가짜 웹캠 · 마이크
- `iscsi-burner.py` — 소프트웨어 CD / DVD 굽기 장치 (iSCSI)
- `ivshmem-test.py` — IVSHMEM 도어벨

## 성능 · 벤치

- `bench-app.sh` — 벤치 앱 하나를 한 축에서 완주 + 점수
- `bench-suite.sh` — 벤치 묶음을 여러 축에서 N 판 + 비교표
- `bench-ab.sh` — 바이너리 둘 A/B
- `bench-guard.sh` — 긴 캠페인 안전장치 (부품)
- `bench-run-check.py` — 판 하나를 믿을 수 있는지 (부품)
- `bench_score.py` — DOS 벤치 점수 읽기 (부품)
- `bench-share.py` — 결과를 docs/bench/runs 에 기록 · 비교
- `bench-time.sh` — BENCH.COM 국면의 호스트 시각
- `bench-86.py` — BENCH.COM 국면 시간, 86Box 축
- `3dbench-score.py` — 3DBench 화면 → 점수
- `chrisb-score.py` — Chris's Bench 화면 → 점수
- `speedsys-score.py` — SpeedSys 화면 → 수치
- `tb-series.py` — TopBench 연속 점수의 중앙값
- `pin-emu.sh` — QEMU · DOSBox 를 우리와 같은 꼴로 코어에 묶기
- `qmpc.py` — 벤치용 QMP 한 줄 (부품)
- `e9-stamp.py` — QEMU 0xE9 로그에 호스트 시각 (부품)
- `perfcase-round.sh` — 성능 케이스 라운드 한 벌
- `perfcase-run.sh` — 성능 케이스 커널을 축마다 N 판
- `perfcase-check.py` — 라운드가 유효한지
- `perfcase-solve.py` — 케이스 비용 풀기
- `perfcase-summary.py` — 케이스 × 모드 표
- `perfcase-app.py` — 앱 빈도 × 케이스 비용 = 예측
- `perfcase-hotlines.py` — perf 표본을 64 B 줄로 비교
- `perfcase-wobble.py` — 느린 판 ↔ 빠른 판 비교
- `box-check.sh` — 박스 러너: HYBRID 의 엔진 판정 점검
- `win-box-check.sh` — 그 윈도우판
- `box-check-sum.py` — 두 점검의 표

## 배포물 빌드 (어플라이언스 · 패키지 · 릴리스)

- `make-installers.sh` — ★설치기 넷 (.deb · .rpm · .tar.gz · setup.exe) 을 한 번에
- `guest-disks.sh` — 게스트용 디스크 셋 (패치 플로피 · XP 디스플레이 CD · 3D 패스스루 CD) + 라이선스가 요구하는 소스 · 릴리스 글을 한 번에 → `build/guest-disks/`
- `ship-names.py` — 배포물에 이 컴퓨터의 계정 · PC 이름이 들었는지 (만드는 스크립트가 부른다)
- `osa-version.sh` — 버전 출력 (부품)
- `make-payload.sh` — 설치기에 담는 내용물
- `make-deb.sh` — .deb
- `make-tarball.sh` — .tar.gz
- `rpm-vm-test.sh` — .rpm 빌드 + 시험 (Fedora VM)
- `manager-vm-build.sh` — 리눅스 패키지용 데스크톱 Manager (Ubuntu VM)
- `vm-base.sh` — 패키지를 깔아 둔 Ubuntu 바탕 디스크 (한 번 만들어 다시 씀 · 위 VM 들의 부품)
- `setup-gtk-vm-test.sh` — 리눅스 설치 화면 빌드 + 촬영 (Ubuntu VM)
- `win-build.sh` — 윈도우 프로그램 교차 빌드
- `win-vmm-build.sh` — 윈도우용 VMM 교차 빌드
- `win-genpack.sh` — 윈도우 네이티브 빌드용 생성 소스 묶음
- `win-gen-unported.py` — src/host/win/unported.c 다시 만들기
- `make-icons.py` — 프로그램 아이콘
- `make-own-grub.sh` — ESP 에 놓는 우리 GRUB
- `grub-sb-vm-build.sh` — Secure Boot 용 GRUB 재료 (Ubuntu VM)
- `make-bare-usb.sh` — 부팅 USB
- `make-install-disk.sh` — 설치된 컴퓨터 꼴의 시험 디스크 (부품)
- `make-release.sh` — 자동 업데이트 릴리스
- `make-sources.py` — 릴리스에 곁들이는 소스 묶음 (GPL)
- `release-keys.sh` — 릴리스 서명 키 만들기
- `write-pieces.sh` — 조각별 해시 PIECES (부품)
- `pieces.conf` — 조각 목록 (부품)
- `stage-ffmpeg.sh` — 녹화 라이브러리 담기 (부품)
- `stage-freedos.sh` — FreeDOS 디스크 담기 (부품)
- `stage-glide.sh` — Glide 패스스루 라이브러리 담기 (부품)
- `stage-gpu.sh` — GPU 펌웨어 담기 (부품)
- `stage-mesa.sh` — Mesa 담기 (부품)
- `stage-midi.sh` — MIDI 신스 담기 (부품)

## 설치 · 업데이트 시험

- `pkg-vm-test.sh` — .deb · .rpm 의 설치 → 업그레이드 → 제거 (VM)
- `deb-vm-test.sh` — .deb 설치 → 부팅 (Ubuntu VM · `VIA=both`)
- `tar-vm-test.sh` — tar 묶음 (Ubuntu VM)
- `box-vm-test.sh` — 리눅스 박스 러너 (Ubuntu VM · 중첩 KVM)
- `box-desktop.sh` — ★창을 띄우는 점검을 사용자 바탕 화면이 아닌 따로 띄운 GNOME 에서 (거기서 죽어도 시험만 실패)
- `seat-check.sh` — 여러 머신 · 베어메탈 (전환 창 · 꺼짐 규칙 · 죽음 · USB) 을 QEMU PC 에서 (1.5 분 · 이름을 주면 그 장면만)
- `seat-vm.py` — 그 PC 한 대를 켜 두고 키 · 그림 · 안의 셸 (`sh=`)
- `multi-check.sh` — 여러 머신 동시에 켜기 (리눅스 박스 러너 · 1 분)
- `multi-check.ps1` — 같은 것 (윈도우 박스 러너)
- `launch-check.sh` — 데스크톱의 Manager 는 하나 · `--start` · 바로가기 (리눅스 박스 러너 · 1 분)
- `launch-check.ps1` — 같은 것 (윈도우 박스 러너 · 시험용 가상 PC 에서만)
- `mok-vm-test.sh` — Secure Boot 켠 Ubuntu
- `tpm-luks-vm-test.sh` — 설치가 TPM 봉인 LUKS 를 깨지 않는지
- `usb-write-test.sh` — `osa-install usb` 를 QEMU USB 에
- `own-grub-qemu-test.sh` — 우리 GRUB 부팅 경로 전부
- `boot-place-selftest.sh` — ESP 에 놓는 파일 (VM 없이)
- `win-place-selftest.sh` — 그 윈도우판 (Wine)
- `bm-install-qemu-test.sh` — 부팅 USB 의 Manager 에서 PC 에 설치
- `bm-install-pc.sh` — 그 시험의 빈 PC 디스크 (부품)
- `bm-vm.py` — 그 시험의 VM 조작 (부품)
- `import-selftest.sh` — 설치 폴더 사이 머신 가져오기
- `wine-osa-install.sh` — osa-install.exe 를 Wine 으로 (부품)
- `win10-vm-build.sh` — 윈도우 10 시험 VM 만들기
- `win10-vm.sh` — 그 VM 조작
- `piece-selftest.sh` — 조각 해시
- `pieces-update-selftest.sh` — 조각별 내려받기
- `sources-selftest.sh` — 소스 묶음만으로 빌드되는지
- `update-selftest.sh` — 자동 업데이트 세 단계 (VM 없이)
- `update-test-key.sh` — 릴리스 키 없이 업데이트 시험 (부품)
- `update-vm-test.sh` — 어플라이언스 안 자동 업데이트

## 정리 · 점검

- `index-check.py` — 이 목록 ↔ 실제 파일, 없는 도구를 가리키는 글 (`make tools-check`)
- `asset-check.sh` — 안 쓰는 마스터 · 스냅샷, 없는 ini 를 가리키는 글 (`make asset-check`)
- `INDEX.md` — 이 목록

## 하위 폴더

- `tests/` — 게스트 안에서 도는 시험 (.COM · CPU · 장치) + 골든
- `kvm-harness/` — VMM 부품 단위 하니스 (C)
- `dslc/` — dslc.py 의 본체
- `vgareg/` — VGA 회귀 장면 묶음
- `snap_layout_shim/` — gen_snap_layout.c 용 헤더
- `winbench/` — 윈도우 게스트 벤치 (osab 캠페인 · WinBench 등)
- `guesttest/` — 게스트에서 돌리는 윈도우 시험 프로그램
- `guestdrv/` — 게스트에 까는 우리 드라이버 (Glide PT · Bochs VBE NT · Win9x 패치 플로피)
- `glide-host/` — Glide 패스스루 호스트 라이브러리 빌드
- `glided/` — 다른 VMM 옆에서 도는 패스스루 데몬
- `disks/` — FreeDOS · 시험 파일 시스템 등 디스크 재료
- `doskit/` — DOS 도구 묶음의 우리 소스
- `freedos-patches/` — FreeDOS 패키지 수정
- `grub/` — 우리 GRUB 패치
- `pkg/` — 리눅스 패키지에 드는 파일
- `ffmpeg-win/` — 윈도우용 FFmpeg 빌드
- `virgl-win/` — 윈도우용 virglrenderer 빌드
- `win-hostinc/` — 윈도우 빌드용 대체 헤더
- `usbdk/` — 윈도우용 UsbDk 버전
- `86box/` — 86Box 소스 · 빌드 (오라클)
- `86box-patches/` — 86Box 계측 패치
- `bochs/` — Bochs 소스 (오라클)
