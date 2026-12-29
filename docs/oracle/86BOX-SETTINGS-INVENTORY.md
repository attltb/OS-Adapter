# 86Box 설정 화면 항목 전수 목록 (Settings Inventory)

> **출처 = `tools/86box/src`** (우리 repo 에 벤더링된 86Box 소스).  UPSTREAM 버전/커밋은
> `tools/86box/UPSTREAM` 파일에 있다 — 작성 시점 기준 `base : 4fef696 (Merge pull request #7201
> from 86Box-chan/weblate-86box-86box)`.
>
> - 이 문서는 **86Box 쪽 사실만** 담는다.  우리(OS-Adapter) 구현 여부는 적지 않는다.
> - 모든 경로는 `tools/86box/src/src/` 기준 상대 경로다 (예: `qt/qt_settingsdisplay.ui:76` =
>   `tools/86box/src/src/qt/qt_settingsdisplay.ui` 의 76 번째 줄).
> - 장치 목록은 각 표(`sound_cards[]` 등)에 들어 있는 `device_t` 의 `.name`(표시 이름) ·
>   `.internal_name`(cfg 에 저장되는 값) · `.flags`(버스) 를 소스에서 기계적으로 뽑았다.  표의
>   «버스» 칸은 `include/86box/device.h:81-118` 의 `DEVICE_*` 플래그를 그대로 옮긴 것이다
>   (`ISA` = `DEVICE_ISA` 8 비트, `ISA16` = `DEVICE_ISA16` AT 16 비트, `Sidecar` = PCjr 사이드카,
>   `BIOS_ALIAS` · `HOTPLUG*` 는 버스가 아니라 부가 플래그).
> - `#ifdef` 로 감싼 항목은 표 안에 그 조건을 그대로 남겼다 — **그 빌드 옵션이 켜져야 화면에
>   나온다**.  우리가 쓰는 AppImage / 빌드에서 어떤 옵션이 켜졌는지는 **확인 안 함**.
> - 화면에 실제로 보이는지는 표에 있는 것만으로 정해지지 않는다: 모든 드롭다운은
>   `device_available()`(ROM 파일 존재) 와 `device_is_valid(dev, machine)`(현재 기계의 버스에
>   맞는가) 로 거른다 (예: `qt/qt_settingssound.cpp:167-168`, `qt/qt_settingsdisplay.cpp:199`).
>   즉 **고른 기계에 따라 보이는 목록이 다르다**.
> - `osa_*.c` 파일(예: `osa_snap_usb.c`) 은 우리가 벤더 트리에 더한 파일이다 (upstream
>   `4fef696` 의 `src/` 에 없음) — 이 문서의 86Box 사실에서 제외했다.
> - 추측은 쓰지 않았다.  확인하지 못한 것은 «확인 안 함» 으로 적었다.

## 목차

0. [요약 — 슬롯 수 한눈에](#0-요약--슬롯-수-한눈에)
1. [Machine (기계 · CPU · 메모리)](#1-machine)
2. [Display (비디오 · 3D 애드온 · 모니터)](#2-display)
3. [Input (키보드 · 마우스 · 조이스틱)](#3-input)
4. [Sound (사운드카드 4 슬롯 · FM · MIDI · MPU-401)](#4-sound)
5. [Network (어댑터 4 개)](#5-network)
6. [Ports (COM · LPT)](#6-ports)
7. [Storage controllers (FDC · CD-ROM 컨트롤러 · HDC 4 · SCSI 4 · 카세트)](#7-storage-controllers)
8. [Hard disks](#8-hard-disks)
9. [Floppy & CD-ROM drives](#9-floppy--cd-rom-drives)
10. [Other removable devices (MO · 이동식 디스크(ZIP) · 테이프)](#10-other-removable-devices)
11. [Other peripherals (ISA RTC · ISA 메모리 · ISA ROM · 기타)](#11-other-peripherals)
12. [USB — 있는가, 어떤 형태인가](#12-usb)
13. [모니터 — EDID · DDC · PnP · 다중 모니터](#13-모니터)
14. [대표 장치의 «장치별 설정» (device_config_t)](#14-대표-장치의-장치별-설정)
15. [설정 화면에 없는 것 (소스에는 있으나 화면에서 못 고름)](#15-설정-화면에-없는-것)

설정 대화상자의 페이지 순서 = `qt/qt_settings.cpp:169-179` (Machine → Display → Input → Sound →
Network → Ports → Storage controllers → Hard disks → Floppy & CD-ROM → Other removable →
Other peripherals).  cfg 파일 섹션 이름은 `config.c` 의 `save_*()` 가 만드는
`ini_find_or_create_section(config, "...")` 문자열이다.

---

## 0. 요약 — 슬롯 수 한눈에

| 범주 | 동시에 꽂을 수 있는 수 | 근거 |
|---|---|---|
| 비디오카드 | 2 (주 + «Video #2») | `GFXCARD_MAX 2` include/86box/86box.h:34 |
| 3D 애드온 (Voodoo 1/2 계열) | 1 (체크박스 하나) | qt/qt_settingsdisplay.ui:148 · `voodoo` 키 config.c:3182 |
| 기타 그래픽 애드온 | 8514/A · XGA · PS/55 DA2 체크박스 각 1 | qt/qt_settingsdisplay.ui:162,176,190 |
| 모니터 | 2 (`MONITORS_NUM 2`) — 2 차 카드용 | include/86box/video.h:180 |
| 사운드카드 | **4** (+ 독립 MPU-401 1) | `SOUND_CARD_MAX 4` include/86box/sound.h:22 |
| MIDI | 출력 1 · 입력 1 | qt/qt_settingssound.ui:271,298 |
| 네트워크 어댑터 | 4 | `NET_CARD_MAX 4` include/86box/network.h:61 |
| COM | 화면 4 (COM1–4) · cfg 루프 7 (`SERIAL_MAX-1`) | qt/qt_settingsports.ui:210-298 · include/86box/86box.h:35 · config.c:3492 |
| LPT | 4 | `PARALLEL_MAX 4` include/86box/86box.h:36 |
| HDC (하드디스크 컨트롤러) | 4 | `HDC_MAX 4` include/86box/hdc.h:28 |
| SCSI 컨트롤러 | 4 | `SCSI_CARD_MAX 4` include/86box/scsi.h:23 |
| FDC | 1 | qt/qt_settingsstoragecontrollers.ui:70 |
| CD-ROM 컨트롤러 (Mitsumi/MKE 전용 카드) | 1 | qt/qt_settingsstoragecontrollers.ui:97 |
| 하드디스크 | 88 | `HDD_NUM 88` include/86box/hdd.h:27 |
| 플로피 드라이브 | 4 | `FDD_NUM 4` include/86box/fdd.h:24 |
| CD-ROM 드라이브 | 8 | `CDROM_NUM 8` include/86box/cdrom.h:22 |
| MO 드라이브 | 4 | `MO_NUM 4` include/86box/mo.h:23 |
| 이동식 디스크(ZIP) | 4 | `RDISK_NUM 4` include/86box/rdisk.h:19 |
| 테이프 | 4 | `TAPE_NUM 4` include/86box/scsi_tape.h:19 |
| ISA 메모리 확장 카드 | 4 | `ISAMEM_MAX 4` include/86box/isamem.h:46 |
| ISA ROM 카드 | 4 | `ISAROM_MAX 4` include/86box/isarom.h:18 |
| ISA RTC | 1 | qt/qt_settingsotherperipherals.ui:71 |
| 조이스틱 | 종류 1 + 물리 조이스틱 매핑 4 버튼 | qt/qt_settingsinput.ui:116-152 |

드롭다운 선택지 개수 (표의 `None`/`Internal` 포함, `#ifdef` 조건 항목과 `#if 0` 으로 꺼진 항목도 포함 — 꺼진 것: HDC `ali5213`, FDC `compaticard_iv`; 마우스 15 에는 정의를 못 찾은 `mouse_genibus_device` 1 포함):

| 드롭다운 | 선택지 수 |
|---|---|
| 기계 | 469 (기계 종류 26 개로 묶임) |
| CPU 계열 | 84 계열 · 속도 항목 437 |
| 비디오카드 | 146 |
| 사운드카드 | 88 |
| MIDI 출력 / 입력 | 9 / 2 |
| 네트워크 카드 | 32 |
| HDC | 43 |
| SCSI | 40 |
| FDC | 16 |
| CD-ROM 컨트롤러 | 4 |
| CD-ROM 드라이브 형식 | 91 |
| 하드디스크 모델(프리셋) | 155 |
| 플로피 드라이브 형식 | 13 (None 포함) |
| 키보드 / 마우스 / 조이스틱 | 6 / 15 / 45 |
| COM·LPT 장치 (`char_devices[]`) | 23 |
| ISA 메모리 / ISA ROM / ISA RTC | 24 / 5 / 7 |

---

## 1. Machine

화면: `qt/qt_settingsmachine.ui` · 코드: `qt/qt_settingsmachine.cpp` · cfg 섹션 `[Machine]`
(`save_machine()` config.c:3074-3134).  탭 3 개 (Machine / Processor / Performance).

| 탭 | 필드 (위젯) | 종류 | cfg 키 | 근거 |
|---|---|---|---|---|
| Machine | Machine type (`comboBoxMachineType`) | 드롭다운 — 기계를 거르는 필터, 저장 안 함 | — | ui:69 · cpp:60-84 |
| Machine | Machine (`comboBoxMachine`) | 드롭다운 | `machine` (internal_name) | ui:83 · config.c:3080 |
| Machine | Memory (`spinBoxRAM`) | 숫자 (기계별 min/max/granularity) | `mem_size` (KB) | ui:116 · config.c:3110 · machine/machine_table.c:23598-23614 |
| Machine | Time synchronization: Disabled / Enabled (local time) / Enabled (UTC) | 라디오 | `time_sync` (`disabled`/`utc`/없음=local) | ui:135-163 · config.c:3119-3126 |
| Processor | CPU type (`comboBoxCPU`) | 드롭다운 (기계의 소켓으로 거름) | `cpu_family` | ui:268 · config.c:3082 |
| Processor | Frequency (`comboBoxSpeed`) | 드롭다운 | `cpu_speed`, `cpu_multi` | ui:291 · config.c:3083-3084 |
| Processor | FPU (`comboBoxFPU`) | 드롭다운 (CPU 별 `fpus_*` 표) | `fpu_type` | ui:314 · config.c:3106 · cpu/cpu_table.c:37 이하 |
| Processor | Wait states (`comboBoxWaitStates`) | Default + 0–7 | `cpu_waitstates` | ui:328 · cpp:91-100 · config.c:3101 |
| Processor | Softfloat FPU (`checkBoxFPUSoftfloat`) | 체크 | `fpu_softfloat` | ui:348 · config.c:3117 |
| Performance | PIT mode (`comboBoxPitMode`) | Auto(-1) / Slow(0) / Fast(1) | `pit_mode` | ui:438 · cpp:102-115 · config.c:3130 |
| Performance | Use the 486 interpreter for 286 and 386 processors | 체크 | `cpu_override_interpreter` | ui:458 · config.c:3090 |
| Performance | Dynamic Recompiler | 체크 | `cpu_use_dynarec` | ui:476 · config.c:3112 |
| Performance | CPU frame size: Larger frames / Smaller frames | 라디오 | `[General] force_10ms` | ui:496-517 · cpp:131-132 · config.c:2876 |
| (화면 없음) | — | — | `cpu_override` | config.c:3086 |

기계 위젯 옆 «Configure» 버튼은 기계 자체의 `device_config_t` (예: 온보드 BIOS 선택 등)를 연다
— 기계별 항목은 **확인 안 함** (기계 수가 많아 전수 안 봄).

### 1.1 기계 목록 (machines[] = machine/machine_table.c:195)

전체 **469 종**.  «Machine type» 표 = `machine_types[]` machine/machine_table.c:44-72.
«USB 플래그 기계 수» 는 그 기계 항목의 `.flags`/`.bus_flags` 에 `MACHINE_USB`(·`MACHINE_PIIX3`·
`MACHINE_PIIX4` 매크로가 포함) 또는 `MACHINE_BUS_USB` 가 있는 수 — 의미는 §12.

| machine_type | 표시 이름 | 개수 | USB 플래그 기계 수 |
|---|---|---|---|
| `MACHINE_TYPE_8088` | [1979] 8088 | 49 | 0 |
| `MACHINE_TYPE_8086` | [1978] 8086 | 18 | 0 |
| `MACHINE_TYPE_286` | [1982] 80286 | 46 | 0 |
| `MACHINE_TYPE_386SX` | [1988] i386SX | 26 | 0 |
| `MACHINE_TYPE_M6117` | [1997] ALi M6117 | 4 | 0 |
| `MACHINE_TYPE_486SLC` | [1992] 486SLC | 1 | 0 |
| `MACHINE_TYPE_386DX` | [1985] i386DX | 15 | 0 |
| `MACHINE_TYPE_386DX_486` | [1989] i386DX/i486 | 6 | 0 |
| `MACHINE_TYPE_486` | [1989] i486 (Socket 168 and 1) | 20 | 0 |
| `MACHINE_TYPE_486_S2` | [1992] i486 (Socket 2) | 12 | 0 |
| `MACHINE_TYPE_486_S3` | [1994] i486 (Socket 3) | 18 | 0 |
| `MACHINE_TYPE_486_S3_PCI` | [1994] i486 (Socket 3 PCI) | 40 | 0 |
| `MACHINE_TYPE_486_MISC` | [1994] i486 (Miscellaneous) | 6 | 1 |
| `MACHINE_TYPE_SOCKET4` | [1993] Socket 4 | 16 | 0 |
| `MACHINE_TYPE_SOCKET4_5` | [1994] Socket 4/5 | 2 | 0 |
| `MACHINE_TYPE_SOCKET5` | [1994] Socket 5 | 29 | 0 |
| `MACHINE_TYPE_SOCKET7_3V` | [1995] Socket 7 (Single Voltage) | 27 | 3 |
| `MACHINE_TYPE_SOCKET7` | [1996] Socket 7 (Dual Voltage) | 54 | 43 |
| `MACHINE_TYPE_SOCKETS7` | [1998] Super Socket 7 | 12 | 12 |
| `MACHINE_TYPE_SOCKET8` | [1995] Socket 8 | 12 | 9 |
| `MACHINE_TYPE_SLOT1` | [1997] Slot 1 | 35 | 35 |
| `MACHINE_TYPE_SLOT1_2` | [1998] Slot 1/2 | 1 | 1 |
| `MACHINE_TYPE_SLOT1_370` | [1998] Slot 1/Socket 370 | 3 | 3 |
| `MACHINE_TYPE_SLOT2` | [1998] Slot 2 | 2 | 2 |
| `MACHINE_TYPE_SOCKET370` | [1998] Socket 370 | 14 | 14 |
| `MACHINE_TYPE_MISC` | Miscellaneous | 1 | 1 |

<details><summary>[1979] 8088 — 49 종</summary>

[8088] IBM PC (1981) (`ibmpc`) · [8088] IBM PC (1982) (`ibmpc82`) · [8088] IBM PCjr (`ibmpcjr`) · [8088] IBM XT (1982) (`ibmxt`) · [8088] IBM XT (1986) (`ibmxt86`) · [8088] American XT Computer (`americxt`) · [8088] AMI XT clone (`amixt`) · [8088] Atari PC 3 (`ataripc3`) · [8088] Bondwell BW230 (`bw230`) · [8088] CDP MPC-1600 (`mpc1600`) · [8088] Compaq Portable (`portable`) · [8088] DTK PIM-TB10-Z (`dtk`) · [8088] Eagle PC Spirit (`pcspirit`) · [8088] Generic XT clone (`genxt`) · [8088] GLaBIOS (`glabios`) · [8088] Hyosung Topstar 88T (`top88`) · [8088] Hyundai SUPER-16T (`super16t`) · [8088] Hyundai SUPER-16TE (`super16te`) · [8088] Juko ST (`jukopc`) · [8088] Kaypro PC (`kaypropc`) · [8088] Multitech PC-500 (`pc500`) · [8088] Multitech PC-500+ (`pc500plus`) · [8088] Multitech PC-700 (`pc700`) · [8088] NCR PC4i (`pc4i`) · [8088] Olivetti M19 (`m19`) · [8088] OpenXT (`openxt`) · [8088] Philips P3105/NMS9100 (`p3105`) · [8088] Phoenix XT clone (`pxxt`) · [8088] Pravetz 16 (`pravetz16`) · [8088] Pravetz-16ES (`mxl7t`) · [8088] Pravetz 16S (`pravetz16s`) · [8088] Samsung SPC-3000V (`pb8810`) · [8088] Sanyo SX-16 (`sansx16`) · [8088] Schneider EuroPC (`europc`) · [8088] Super PC (`pcxt`) · [8088] Tandy 1000 SX (`tandy1000sx`) · [8088] Tandy 1000 HX (`tandy1000hx`) · [8088] Thomson TO16 (`to16`) · [8088] Toshiba T1000 (`t1000`) · [8088] Vendex HeadStart Turbo 888-XT (`vendex`) · [8088] VTech Laser Turbo XT (`ltxt`) · [8088] Xi8088 (`xi8088`) · [8088] Z-NIX PC-1600 (`znic`) · [8088] Zenith Data Systems Z-151 (`zdsz151`) · [8088] Zenith Data Systems Z-159 (`zdsz159`) · [8088] Zenith Data Systems Z-184 (`zdsupers`) · [GC100A] Philips P3120 (`p3120`) · [V20] PC-XT (`v20xt`) · [V20] Tulip PC Compact 2 (`tuliptc8`)

</details>

<details><summary>[1978] 8086 — 18 종</summary>

[8086] Amstrad PC1512 (`pc1512`) · [8086] Amstrad PC1640 (`pc1640`) · [8086] Amstrad PC2086 (`pc2086`) · [8086] Amstrad PC3086 (`pc3086`) · [8086] Amstrad PC5086 (`pc5086`) · [8086] Amstrad PC20(0) (`pc200`) · [8086] Amstrad PPC512/640 (`ppc512`) · [8086] Compaq Deskpro (`deskpro`) · [8086] Epson Equity LT (`elt`) · [8086] IBM Multistation 5550 (`ibm5550`) · [8086] Mazovia 1016 (`maz1016`) · [8086] Olivetti M24 (`m24`) · [8086] Olivetti M240 (`m240`) · [8086] Schetmash Iskra-3104 (`iskra3104`) · [8086] Tandy 1000 SL/2 (`tandy1000sl2`) · [8086] Toshiba T1200 (`t1200`) · [8086] Victor V86P (`v86p`) · [8086] VTech Laser XT3 (`lxt3`)

</details>

<details><summary>[1982] 80286 — 46 종</summary>

[ISA] IBM AT (`ibmat`) · [ISA] IBM PS/1 model 2011 (`ibmps1es`) · [ISA] IBM PS/2 model 30-286 (`ibmps2_m30_286`) · [ISA] IBM XT model 286 (`ibmxt286`) · [ISA] Commodore PC-30 III (`cmdpc30`) · [ISA] Compaq Portable II (`portableii`) · [ISA] Compaq Portable III (`portableiii`) · [ISA] GRiD GRiDcase 1520 (`grid1520`) · [ISA] Multitech PC-900 (`pc900`) · [ISA] MR BIOS 286 clone (`mr286`) · [ISA] NCR PC8 (`pc8`) · [ISA] Olivetti M290 (`m290`) · [ISA] Packard Bell PB286 (`pb286`) · [ISA] Phoenix AT clone (`ibmatpx`) · [ISA] Quadtel AT clone (`ibmatquadtel`) · [ISA] Sanyo MBC-17PLUS (`mbc17`) · [ISA] Sharp AX286D (`ax286`) · [ISA] Siemens PCD-2L (`siemens`) · [ISA] Toshiba T3100e (`t3100e`) · [ISA] Trangg Bow Unknown 286 (`ibmatami`) · [C&T PC/AT] Dell System 200 (`dells200`) · [C&T PC/AT] Hyundai Super-286C (`super286c`) · [C&T PC/AT] PC's Limited 28608L (`at122`) · [C&T PC/AT] Tulip AT Compact (`tuliptc7`) · [C&T PC/AT] Wells American A*Star (`wellamerastar`) · [GC103] Quadtel 286 clone (`quadt286`) · [GC103] TriGem VULCAN-II (`tg286m`) · [NEAT] Arche AMA-2010 (`px286`) · [NEAT] Atari PC 4 (`ataripc4`) · [NEAT] DataExpert 286 (`ami286`) · [NEAT] NCR 3302 (`3302`) · [NEAT] Nixdorf 8810 M30 (`n8810m30`) · [SCAMP] Amstrad PC7286 (`pc7286`) · [SCAT] Amstrad PC5286 (`pc5286`) · [SCAT] GW-286CT GEAR (`gw286ct`) · [SCAT] GoldStar GDC-212M (`gdc212m`) · [SCAT] Hyundai Solomon 286KP (`award286`) · [SCAT] Hyundai Super-286TR (`super286tr`) · [SCAT] ICL DRS M35/286 (`drsm35286`) · [SCAT] Samsung Deskmaster 286 (`deskmaster286`) · [SCAT] Samsung SPC-4200P (`spc4200p`) · [SCAT] Samsung SPC-4216P (`spc4216p`) · [SCAT] Samsung SPC-4620P (`spc4620p`) · [SCAT] Senor Science Co. SCAT-286-003 (`senorscat286`) · [MCA] IBM PS/2 model 50 (`ibmps2_m50`) · [MCA] IBM PS/2 model 60 (`ibmps2_m60`)

</details>

<details><summary>[1988] i386SX — 26 종</summary>

[ISA] IBM PS/1 model 2121 (`ibmps1_2121`) · [ISA] NCR PC916SX (`pc916sx`) · [ISA] QTC-SXM KT X20T02/HI (`quadt386sx`) · [ACC 2036] Packard Bell PB300 (`pbl300sx`) · [ALi M1217] AAEON SBC-350A (`sbc350a`) · [ALi M1217] Acrosser AR-B1374 (`arb1374`) · [ALi M1217] Chaintech 3xxAX/AXB (`325ax`) · [ALi M1217] Flytech A36 (`flytech386`) · [ALi M1409] Acer 100T (`acer100t`) · [HT18] Arche AMA-932J (`ama932j`) · [HT18] Tandy 1000 RSX (`tandy1000rsx`) · [Intel 82335] ADI 386SX (`adi386sx`) · [NEAT] Commodore SL386SX-16 (`cmdsl386sx16`) · [NEAT] DTK PM-1630C (`dtk386`) · [NEAT] Philips P3345 (`p3345`) · [NEATsx] OKI if386AX30L (`if386sx`) · [OPTi 283] Silicon Valley Computer SVC386SX/P1 (`svc386sxp1`) · [OPTi 291] DTK PPM-3333P (`awardsx`) · [SCAMP] Commodore SL386SX-25 (`cmdsl386sx25`) · [SCAMP] DataExpert 386SX (`dataexpert386sx`) · [SCAMP] Dell System 333s/L (`dells333sl`) · [SCAMP] Samsung SPC-6033P (`spc6033p`) · [SCATsx] Kaimei KMX-C-02 (`kmxc02`) · [WD76C10] Amstrad MegaPC (`megapc`) · [MCA] IBM PS/2 model 55SX (`ibmps2_m55sx`) · [MCA] IBM PS/2 model 65SX (`ibmps2_m65sx`)

</details>

<details><summary>[1997] ALi M6117 — 4 종</summary>

[ALi M6117] Acrosser PJ-A511M (`pja511m`) · [ALi M6117] ICOP-6021 (`icop6021`) · [ALi M6117] JUMPtec MOPS/386A (`mops386a`) · [ALi M6117] Protech ProX-1332 (`prox1332`)

</details>

<details><summary>[1992] 486SLC — 1 종</summary>

[OPTi 283] RYC Leopard LX (`rycleopardlx`)

</details>

<details><summary>[1985] i386DX — 15 종</summary>

[ISA] Compaq Deskpro 386 (`deskpro386`) · [ISA] Compaq Portable III (386) (`portableiii386`) · [ISA] Micronics 09-00021 (Tandon BIOS) (`micronics386`) · [ISA] Micronics 09-00021 (Phoenix BIOS) (`micronics386px`) · [ACC 2168] Juko AT046DX3 (`acc386`) · [ALi M1429] ECS Panda 386V (`ecs386v`) · [C&T 386/AT] ECS 386/32 (`ecs386`) · [C&T 386/AT] Samsung SPC-6000A (`spc6000a`) · [C&T 386/AT] Tandy 4000 (`tandy4000`) · [OPTi 391] DataExpert 386C (`dataexpert386wb`) · [OPTi 495SLC] U-Board OPTi 495SLC (`award495`) · [SiS 310] ASUS 386/33-64K (`asus3863364k`) · [SiS 310] ASUS ISA-386C (`asus386`) · [MCA] IBM PS/2 model 80 (type 2) (`ibmps2_m80`) · [MCA] IBM PS/55 model 5550-S/T Stage II (`ibmps55_m50t`)

</details>

<details><summary>[1989] i386DX/i486 — 6 종</summary>

[ALi M1429G] DataExpert EXP4349 (`exp4349`) · [OPTi 495SX] CAF Technology C747 (`c747`) · [OPTi 495SX] DataExpert OPTI-495SX (`ami495`) · [MCA] IBM PS/2 model 70 (type 3) (`ibmps2_m70_type3`) · [MCA] IBM PS/2 model 80 (type 3) (`ibmps2_m80_type3`) · [MCA] IBM PS/55 model 5550-V0/V1 (`ibmps55_m50v`)

</details>

<details><summary>[1989] i486 (Socket 168 and 1) — 20 종</summary>

[CS4031] AMI 486 CS4031 (`cs4031`) · [OPTi 481] Gigabyte GA-486L (`ga486l`) · [OPTi 481] Pioneer Vantage 4865C-25/33 (`vantage4865c`) · [OPTi 493] Silicon Valley Computer 486WB (`svc486wb`) · [OPTi 498] Mylex MVI486 (`mvi486`) · [SiS 401] ASUS ISA-486 (`isa486`) · [SiS 401] Chaintech 4xxSX/SC (`sis401`) · [SiS 460] ABIT AB-AV4 (`av4`) · [SiS 461] DEC DECpc LPV+ (`decpclpv`) · [SiS 471] AST Advantage! 40xxd (`advantage40xxd`) · [Symphony SL42C460] DTK PKM-0031Y (`dtk461`) · [VIA VT82C495] FIC 486-VC-HD (`486vchd`) · [VLSI 82C480] HP Vectra 486VL (`vect486vl`) · [VLSI 82C481] Siemens Nixdorf D824 (`d824`) · [VLSI 82C486] Olivetti PCS 44/C (`pcs44c`) · [VLSI 82C486] Tandy Sensation! (25-1650) (`sensation1`) · [VLSI 82C486] Tulip 486 DC/DT (`tuliptc38`) · [ZyMOS Poach] ASUS ISA-486C (`isa486c`) · [ZyMOS Poach] Genoa Unknown 486 (`genoa486`) · [MCA] IBM PS/2 model 70 (type 4) (`ibmps2_m70_type4`)

</details>

<details><summary>[1992] i486 (Socket 2) — 12 종</summary>

[ACC 2168] Packard Bell PB410A (`pb410a`) · [ALi M1429] Olystar LIL1429 (`ali1429`) · [ALi M1429G] Acer A1G (`acera1g`) · [ALi M1429G] Kaimei SA-486 VL-BUS M.B. (`win486`) · [i420TX] J-Bond PCI400C-A (`pci400ca`) · [IMS 8848] Tekram G486IP (`g486ip`) · [OPTi 499] Alaris COUGAR 486BL (`cougar`) · [SiS 461] Dell System 4xx/NP (`dell466np`) · [SiS 461] IBM PS/ValuePoint 433DX/Si (`valuepoint433`) · [VLSI 82C480] Intel Classic R (`monsoon`) · [VLSI 82C480] ZEOS Martin (`martin`) · [VLSI 82C486] Tandy Sensation! II (25-1651) (`sensation2`)

</details>

<details><summary>[1994] i486 (Socket 3) — 18 종</summary>

[ALi M1429G] A-Trend ATC-1762 (`atc1762`) · [ALi M1429G] ECS AL486 (`ecsal486`) · [ALi M1429G] Lanner Electronics AP-4100AA (`ap4100aa`) · [Contaq 82C596A] A-Trend 4GPV5 (`4gpv5`) · [Contaq 82C597] Visionex Green-B (`greenb`) · [OPTi 499] ADD-X Normerel Xenon (`xenon`) · [OPTi 499] Alaris Cobalt LPX (`cobalt`) · [OPTi 895] Jetway J-403TG (`403tg`) · [SiS 461] Acer V10 (`acerv10`) · [SiS 471] ABIT AB-AH4 (`win471`) · [SiS 471] ABIT AB-AH4T (`win471t`) · [SiS 471] Acer Vi15G (`vi15g`) · [SiS 471] ASUS VL/I-486SV2GX4 (`vli486sv2g`) · [SiS 471] DEC Venturis 4xx (`dvent4xx`) · [SiS 471] DTK PKM-0038S E-2 (`dtk486`) · [SiS 471] Epox GXA486SG (`ami471`) · [SiS 471] TriGem 486G (`tg486g`) · [SiS 471] Unknown VL-BUS 471 REV. A1 (`px471`)

</details>

<details><summary>[1994] i486 (Socket 3 PCI) — 40 종</summary>

[ALi M1429G] MSI MS-4134 (`ms4134`) · [ALi M1429G] TriGem 486GP (`tg486gp`) · [ALi M1489] AAEON SBC-490 (`sbc490`) · [ALi M1489] ABIT AB-PB4 (`abpb4`) · [ALi M1489] Acrosser AR-B1476 (`arb1476`) · [ALi M1489] ESA TF-486 (`tf486`) · [ALi M1489] MSI MS-4145 (`ms4145`) · [ALi M1489] Unknown PCI486 V1-HJ3 (`win486pci`) · [i420EX] AIR 486PI (`486pi`) · [i420EX] Anigma BAT4IP3e (`bat4ip3e`) · [i420EX] ASUS PVI-486AP4 (`486ap4`) · [i420EX] ICS SB486P (`sb486p`) · [i420EX] Intel Classic/PCI ED (`ninja`) · [i420TX] AMI Super Voyager PCI (`amis76`) · [i420TX] ASUS PCI/I-486SP3 (`486sp3`) · [i420TX] Intel Classic/PCI (`alfredo`) · [i420ZX] ASUS PCI/I-486SP3G (`486sp3g`) · [i420ZX] ICS SB486PV (`sb486pv`) · [IMS 8848] J-Bond PCI400C-B (`pci400cb`) · [OPTi 802G] IBM PC 330 (type 6573) (`pc330_6573`) · [OPTi 895] Packard Bell PB450 (`pb450`) · [SiS 496] Acer P3 (`acerp3`) · [SiS 496] ASUS PVI-486SP3 (`486sp3c`) · [SiS 496] Lucky Star LS-486E (`ls486e`) · [SiS 496] Micronics M4Li (`m4li`) · [SiS 496] MSI MS-4144 (`ms4144`) · [SiS 496] Rise Computer R418 (`r418`) · [SiS 496] Soyo 4SAW2 (`4saw2`) · [SiS 496] Zida Tomato 4DPS (`4dps`) · [UMC 8881] A-Trend ATC-1415 (`atc1415`) · [UMC 8881] Biostar MB-84xxUUD-A (`84xxuuda`) · [UMC 8881] Compaq Presario 7100 Series 486 (`pl4600c`) · [UMC 8881] ECS Elite UM8810P-AIO (`ecs486`) · [UMC 8881] Epson ActionPC 2600 (`actionpc2600`) · [UMC 8881] Epson ActionTower 7x00 (`actiontower8400`) · [UMC 8881] PC Chips M919 (`m919`) · [UMC 8881] Samsung SPC7700P-LW (`spc7700plw`) · [UMC 8881] Shuttle HOT-433A (`hot433a`) · [VIA VT82C496G] DFI G486VPA (`g486vpa`) · [VIA VT82C496G] FIC 486-VIP-IO2 (`486vipio2`)

</details>

<details><summary>[1994] i486 (Miscellaneous) — 6 종</summary>

[STPC Client] ITOX STAR (`itoxstar`) · [STPC Consumer-II] Acrosser AR-B1423C (`arb1423c`) · [STPC Consumer-II] Acrosser AR-B1479 (`arb1479`) · [STPC Consumer-II] Lanner Electronics IAC-H488 (`iach488`) · [STPC Elite] Advantech PCM-9340 (`pcm9340`) · [STPC Atlas] AAEON PCM-5330 (`pcm5330`)

</details>

<details><summary>[1993] Socket 4 — 16 종</summary>

[i430LX] Acer V12P (`v12p`) · [i430LX] AMI Excalibur PCI Pentium (`excaliburpci`) · [i430LX] ASUS P/I-P5MP3 (`p5mp3`) · [i430LX] Dell OptiPlex 560/L (`opti560l`) · [i430LX] Gigabyte GA-586IS (`586is`) · [i430LX] IBM PS/ValuePoint P60 (`valuepointp60`) · [i430LX] Intel Premiere/PCI (`batman`) · [i430LX] Intel Premiere/PCI ED (`revenge`) · [i430LX] Micronics M5Pi (`m5pi`) · [i430LX] Packard Bell PB520R (`pb520r`) · [OPTi 597] AMI Excalibur VLB (`excalibur`) · [OPTi 597] AT&T Globalyst 330 (Pentium) (`globalyst330_p5`) · [OPTi 597] Supermicro P5VL-PCI (`p5vl`) · [SiS 501] AMI Excalibur PCI-II Pentium ISA (`excaliburpci2`) · [SiS 501] ASUS PCI/I-P5SP4 (`p5sp4`) · [SiS 501] ECS SI5PI AIO (`ecs50x`)

</details>

<details><summary>[1994] Socket 4/5 — 2 종</summary>

[OPTi 597] Taken PCI560-01 (`pci56001`) · [VLSI SuperCore] DEC Celebris 5xx (`celebris5xx`)

</details>

<details><summary>[1994] Socket 5 — 29 종</summary>

[i430NX] ASUS PCI/I-P54NP4 (`p54np4`) · [i430NX] Gigabyte GA-586IP (`586ip`) · [i430NX] Intel Premiere/PCI II (`plato`) · [i430NX] Siemens-Nixdorf D842 (`d842`) · [i430NX] Teknor TEK-932 (`tek932`) · [i430FX] Acer V30 (`acerv30`) · [i430FX] AMI Apollo (`apollo`) · [i430FX] Dell OptiPlex GXL/GXM (`optiplexgxl`) · [i430FX] FIC PT-2000 (`pt2000`) · [i430FX] HP Pavilion 50x0/70xx (`morrison32`) · [i430FX] IBM PC 3x0 (type 65x6) (`pc330_65x6`) · [i430FX] Intel Advanced/ZP (`zappa`) · [i430FX] NEC PowerMate Vxxx (`powermatev`) · [i430FX] TriGem Hawk (`hawk`) · [OPTi 597] NCS Elegance Pentium 90 (`ncselp90`) · [OPTi 597] Shuttle HOT-543 (`hot543`) · [OPTi 597] TMC PAT54PV (`pat54pv`) · [SiS 501] ASUS PCI/I-P54SP4 (`p54sp4`) · [SiS 501] BCM SQ-588 (`sq588`) · [SiS 501] Gemlight GMB-P54SPS (`p54sps`) · [SiS 5501] MSI MS-5109 (`ms5109`) · [SiS 5501] Olivetti Torino (`torino`) · [UMC 889x] Compaq Presario 7100 Series 586 (`pl5600d`) · [UMC 889x] Shuttle HOT-539 (`hot539`) · [VLSI SuperCore] AST Bravo MS (`bravoms586`) · [VLSI SuperCore] Micronics M54Si (`m54si`) · [VLSI SuperCore] Packard Bell PB600 (`pb600`) · [VLSI Wildcat] AT&T Globalyst 620 (`globalyst620`) · [VLSI Wildcat] DFI G586VPM (rev. C) (`g586vpmc`)

</details>

<details><summary>[1995] Socket 7 (Single Voltage) — 27 종</summary>

[i430FX] ASUS P/I-P55TP4XE (`p54tp4xe`) · [i430FX] DataExpert EXP8551 (`exp8551`) · [i430FX] HP Pavilion 51xx (`holly`) · [i430FX] HP Vectra 500 Series xxx/MT (`vectra500mt`) · [i430FX] HP Vectra VE 5/xxx Series 2 (`vectra52`) · [i430FX] HP Vectra VL 5/xxx Series 4 (`vectra54`) · [i430FX] Intel Advanced/AS (`atlantis`) · [i430FX] Intel Advanced/ATX (`thor`) · [i430FX] Intel Advanced/EV (`endeavor`) · [i430FX] Intel Advanced/MA (`monaco`) · [i430FX] MSI MS-5119 (`ms5119`) · [i430FX] Packard Bell PB640 (`pb640`) · [i430FX] PC Partner MB500N (`mb500n`) · [i430FX] QDI FMB (`fmb`) · [i430HX] Acer V35N (`acerv35n`) · [i430HX] AOpen AP53 (`ap53`) · [i430HX] Biostar MB-8500TUC (`8500tuc`) · [i430HX] Siemens-Nixdorf D943 (`d943`) · [i430HX] Siemens Simatic OP47 (`op47`) · [i430VX] Gateway 2000 Mailman (`gw2kma`) · [SiS 5501] Chaintech 5SBM2 (`5sbm2`) · [SiS 5511] AMI Atlas PCI-II (`amis727`) · [SiS 5511] AOpen AP5S (`ap5s`) · [SiS 5511] HP Pavilion 52xx (`fm562`) · [SiS 5511] IBM PC 140 (type 6260) (`pc140_6260`) · [SiS 5511] MSI MS-5124 (`ms5124`) · [VLSI Wildcat] ZEOS Boa 2 (`zeoswildcat`)

</details>

<details><summary>[1996] Socket 7 (Dual Voltage) — 54 종</summary>

[ALi ALADDiN IV+] Biostar M5ATA (`m5ata`) · [ALi ALADDiN IV+] MSI MS-5164 (`ms5164`) · [ALi ALADDiN IV+] PC Chips M560 (`m560`) · [i430HX] Acer AcerPower Ultima (`acerm3a`) · [i430HX] ASUS P/I-P55T2P4 (`p55t2p4`) · [i430HX] ASUS P/I-P65UP5 (C-P55T2D) (`p65up5_cp55t2d`) · [i430HX] HP Pavilion 73xx (`rubyusb`) · [i430HX] Intel CU430HX (`cu430hx`) · [i430HX] Intel TC430HX (`tc430hx`) · [i430HX] Micronics M7S-Hi (`m7shi`) · [i430HX] RadiSys EPC-2102 (`epc2102`) · [i430HX] Sony Vaio PCV-90 (`pcv90`) · [i430HX] Supermicro P55T2S (`p55t2s`) · [i430VX] AOpen AP5VM (`ap5vm`) · [i430VX] ASUS P/I-P55TVP4 (`p55tvp4`) · [i430VX] Azza PT-5IV (`5ivg`) · [i430VX] Biostar MB-8500TVX-A (`8500tvxa`) · [i430VX] Compaq Presario 224x (`presario2240`) · [i430VX] Compaq Presario 45xx (`presario4500`) · [i430VX] Dell Dimension XPS Pxxxa/Mxxxa (`dellhannibalp`) · [i430VX] ECS P5VX-B (`p5vxb`) · [i430VX] Epox P55-VA (`p55va`) · [i430VX] Gateway 2000 Hitman (`gw2kte`) · [i430VX] HP Brio 80xx (`brio80xx`) · [i430VX] LG IBM Multinet x52 (`lgibmx52`) · [i430VX] Packard Bell PB68x (`pb680`) · [i430VX] Packard Bell PB810 (`pb810`) · [i430VX] PC Partner MB520N (`mb520n`) · [i430VX] Shuttle HOT-557 (`430vx`) · [i430TX] ADLink NuPRO-591/592 (`nupro592`) · [i430TX] ASUS TX97 (`tx97`) · [i430TX] ASUS TXP4-X (`txp4x`) · [i430TX] Dell OptiPlex GN+ (`optiplexgn`) · [i430TX] Gateway E-1000 (`tomahawk`) · [i430TX] HP Pavilion 81xx (`tx97xv`) · [i430TX] Intel AN430TX (`an430tx`) · [i430TX] Intel YM430TX (`ym430tx`) · [i430TX] Micronics Thunderbolt (`thunderbolt`) · [i430TX] MSI MS-5156 (`ms5156`) · [i430TX] NEC Mate NX MA23C (`ma23c`) · [i430TX] PC Partner MB540N (`mb540n`) · [i430TX] Soltek SL-56A5 (`56a5`) · [i430TX] Supermicro P5MMS98 (`p5mms98`) · [i430TX] TriGem RD535 (`richmond`) · [SiS 5571] Daewoo CD520 (`cb52xsi`) · [SiS 5571] MSI MS-5146 (`ms5146`) · [SiS 5571] Rise R534F (`r534f`) · [SiS 5581] ASUS SP97-XV (`sp97xv`) · [SiS 5581] BCM SQ-578 (`sq578`) · [SiS 5591] MSI MS-5172 (`ms5172`) · [VIA VPX] FIC VA-502 (`ficva502`) · [VIA VP3] FIC PA-2012 (`ficpa2012`) · [VIA VP3] Lucky Star 5AVP3 (`5avp3`) · [VIA VP3] PC Partner VIA809DS (`via809ds`)

</details>

<details><summary>[1998] Super Socket 7 — 12 종</summary>

[ALi ALADDiN V] ASUS P5A (`p5a`) · [ALi ALADDiN V] Gateway Lucas (`gwlucas`) · [ALi ALADDiN V] Gigabyte GA-5AA (`5aa`) · [ALi ALADDiN V] Gigabyte GA-5AX (`5ax`) · [ALi ALADDiN V] PC Chips M579 (`m579`) · [SiS 5591] Gigabyte GA-5SG100 (`5sg100`) · [VIA MVP3] AOpen AX59 Pro (`ax59pro`) · [VIA MVP3] DFI K6BV3+ (rev. A+) (`k6bv3p_a`) · [VIA MVP3] FIC VA-503+ (`ficva503p`) · [VIA MVP3] FIC VA-503A (`ficva503a`) · [VIA MVP3] Soyo 5EMA PRO (`5emapro`) · [VIA MVP3] TriGem Delhi-III (`delhi3`)

</details>

<details><summary>[1995] Socket 8 — 12 종</summary>

[i450KX] AOpen AP61 (`ap61`) · [i450GX] ASUS P/I-P6RP4 (`p6rp4`) · [i450GX] FIC PO-6000 (`ficpo6000`) · [i440FX] Acer V60N (`acerv60n`) · [i440FX] ASUS P/I-P65UP5 (C-P6ND) (`p65up5_cp6nd`) · [i440FX] Biostar MB-8600TTC (`8600ttc`) · [i440FX] Gigabyte GA-686NX (`686nx`) · [i440FX] Intel AP440FX (`ap440fx`) · [i440FX] Intel VS440FX (`vs440fx`) · [i440FX] LG IBM Multinet x61 (`lgibmx61`) · [i440FX] Micronics M6Mi (`m6mi`) · [i440FX] PC Partner MB600N (`mb600n`)

</details>

<details><summary>[1997] Slot 1 — 35 종</summary>

[ALi ALADDiN-PRO II] PC Chips M729 (`m729`) · [i440FX] Acer V62X (`acerv62x`) · [i440FX] AIR P6KDI (`p6kdi`) · [i440FX] ASUS P/I-P65UP5 (C-PKND) (`p65up5_cpknd`) · [i440FX] ASUS KN97 (`kn97`) · [i440FX] FIC KN-6000 (`fickn6000`) · [i440LX] ABIT AB-LX6 (`lx6`) · [i440LX] Dell OptiPlex GXa (`optiplexgxa`) · [i440LX] Micronics Spitfire (`spitfire`) · [i440LX] MSI MS-6117 (`ms6117`) · [i440LX] NEC Mate NX MA30D (`ma30d`) · [i440EX] HP Brio 83xx (`brio83xx`) · [i440EX] QDI EXCELLENT II (`p6i440e2`) · [i440EX] TriGem Como (`como`) · [i440BX] ABIT AB-BF6 (`bf6`) · [i440BX] ABIT AB-BX6 (`bx6`) · [i440BX] AOpen AX6BC (`ax6bc`) · [i440BX] ASUS P2B-LS (`p2bls`) · [i440BX] ASUS P3B-F (`p3bf`) · [i440BX] Gigabyte GA-686BX (`686bx`) · [i440BX] MSI MS-6119 (`ms6119`) · [i440BX] MSI MS-6147 (`ms6147`) · [i440BX] Supermicro P6SBA (`p6sba`) · [i440BX] Tyan Tsunami ATX (`s1846`) · [i440ZX] MiTAC/Trigon 6110Zu (`vei8`) · [i440ZX] MSI MS-6168 (`ms6168`) · [i440ZX] Packard Bell Bora Pro (`borapro`) · [SiS 5600] Freetech/Flexus P6F99 (`p6f99`) · [SiS 5600] PC Chips M747 (`m747`) · [SMSC VictoryBX-66] A-Trend ATC6310BXII (`atc6310bxii`) · [VIA Apollo Pro] FIC KA-6130 (`ficka6130`) · [VIA Apollo Pro 133] ASUS P3V133 (`p3v133`) · [VIA Apollo Pro 133] MSI MS-6199VA (`ms6199va`) · [VIA Apollo Pro 133A] ASUS P3V4X (`p3v4x`) · [VIA Apollo Pro 133A] BCM GT694VA (`gt694va`)

</details>

<details><summary>[1998] Slot 1/2 — 1 종</summary>

[i440GX] Freeway FW-6400GX (`fw6400gx`)

</details>

<details><summary>[1998] Slot 1/Socket 370 — 3 종</summary>

[i440BX] ECS P6BXT-A+ (`prosignias31x_bx`) · [i440BX] Tyan Trinity 371 (`s1857`) · [VIA Apollo Pro 133] ECS P6BAT-A+ (`p6bat`)

</details>

<details><summary>[1998] Slot 2 — 2 종</summary>

[i440GX] Gigabyte GA-6GXU (`6gxu`) · [i440GX] Supermicro S2DGE (`s2dge`)

</details>

<details><summary>[1998] Socket 370 — 14 종</summary>

[i440LX] Supermicro 370SLM (`s370slm`) · [i440BX] AEWIN AW-O671R (`awo671r`) · [i440BX] AmazePC AM-BX133 (`ambx133`) · [i440BX] ASUS CUBX (`cubx`) · [i440ZX] Soltek SL-63A1 (`63a1`) · [SiS 600] Soyo SY-7SBB (`7sbb`) · [SMSC VictoryBX-66] A-Trend ATC7020BXII (`atc7020bxii`) · [SMSC VictoryBX-66] PC Chips M773 (`m773`) · [VIA Apollo Pro] PC Partner VIM863S (`vim863s`) · [VIA Apollo Pro 133] ECS P6BAP-A+ (`p6bap`) · [VIA Apollo Pro 133A] Acorp 6VIA90AP (`6via90ap`) · [VIA Apollo Pro 133A] ASUS CUV4X-LS (`cuv4xls`) · [VIA Apollo Pro 133A] MSI MS-6318 (`ms6318`) · [VIA Apollo Pro 133A] Samsung CAIRO-5 (`cairo5`)

</details>

<details><summary>Miscellaneous — 1 종</summary>

[i440BX] Microsoft Virtual PC 2007 (`vpc2007`)

</details>

### 1.2 CPU 계열 (cpu_families[] = cpu/cpu_table.c:73)

**84 계열 · 속도 항목 437 개** (`.cpu_type` 수를 센 값 — `#ifdef USE_AMD_K5`
cpu/cpu_table.c:4628-4783 의 K5 2 계열 포함).  패키지(소켓)별로 묶음; 각 항목 = 제조사 이름
(`internal_name`, 속도 수, 정의 줄).  기계가 받는 패키지만 «CPU type» 에 뜬다.

| 패키지 | 계열 수 | 계열 |
|---|---|---|
| `CPU_PKG_8088` | 2 | Intel 8088 (`8088`, 7종, :76); NEC V20 (`necv20`, 6종, :656) |
| `CPU_PKG_8088_EUROPC` | 1 | Intel 8088 (`8088_europc`, 3종, :206) |
| `CPU_PKG_8088_VTECH` | 1 | Intel 8088 (`8088_vtech`, 2종, :266) |
| `CPU_PKG_8086` | 2 | Intel 8086 (`8086`, 7종, :310); NEC V30 (`necv30`, 6종, :929) |
| `CPU_PKG_8086_VTECH` | 1 | Intel 8086 (`8086_vtech`, 2종, :451) |
| `CPU_PKG_188` | 1 | Intel 80188 (`80188`, 9종, :494) |
| `CPU_PKG_186` | 1 | Intel 80186 (`80186`, 9종, :767) |
| `CPU_PKG_286` | 1 | Intel 80286 (`286`, 7종, :1040) |
| `CPU_PKG_386SX` | 4 | Intel i386SX (`i386sx`, 5종, :1168); AMD Am386SX (`am386sx`, 5종, :1262); Cyrix Cx486SLC (`cx486slc`, 3종, :1733); Cyrix Cx486SRx2 (`cx486srx2`, 3종, :1793) |
| `CPU_PKG_386DX` | 5 | Intel i386DX (`i386dx`, 5종, :1356); Intel RapidCAD (`rapidcad`, 3종, :1510); AMD Am386DX (`am386dx`, 3종, :1570); Cyrix Cx486DLC (`cx486dlc`, 3종, :2085); Cyrix Cx486DRx2 (`cx486drx2`, 4종, :2145) |
| `CPU_PKG_386DX_DESKPRO386` | 1 | Intel i386DX (`i386dx_deskpro386`, 3종, :1450) |
| `CPU_PKG_M6117` | 1 | ALi M6117 (`m6117`, 2종, :1630) |
| `CPU_PKG_386SLC_IBM` | 1 | IBM 386SLC (`ibm386slc`, 3종, :1673) |
| `CPU_PKG_486SLC_IBM` | 3 | IBM 486SLC (`ibm486slc`, 1종, :1853); IBM 486SLC2 (`ibm486slc2`, 3종, :1879); IBM 486SLC3 (`ibm486slc3`, 3종, :1939) |
| `CPU_PKG_486BL` | 2 | IBM 486BL2 (`ibm486bl2`, 2종, :1999); IBM 486BL3 (`ibm486bl3`, 2종, :2042) |
| `CPU_PKG_SOCKET1` | 16 | Intel i486SX (`i486sx`, 4종, :2222); Intel i486SX-S (`i486sx_slenh`, 2종, :2299); Intel i486SX2 (`i486sx2`, 2종, :2342); Intel i486DX (`i486dx`, 3종, :2385); Intel i486DX-S (`i486dx_slenh`, 2종, :2445); Intel i486DX2 (`i486dx2`, 3종, :2488); Intel i486DX2-S (`i486dx2_slenh`, 3종, :2548); AMD Am486SX (`am486sx`, 2종, :2737); AMD Am486SX2 (`am486sx2`, 2종, :2780); AMD Am486DX (`am486dx`, 2종, :2823); AMD Am486DX2 (`am486dx2`, 3종, :2866); AMD Am486DXL (`am486dxl`, 2종, :2926); AMD Am486DXL2 (`am486dxl2`, 3종, :2969); Cyrix Cx486S (`cx486s`, 3종, :3269); Cyrix Cx486DX (`cx486dx`, 2종, :3329); Cyrix Cx486DX2 (`cx486dx2`, 3종, :3372) |
| `CPU_PKG_SOCKET1 \| CPU_PKG_SOCKET3_PC330` | 2 | Intel i486DX2 WB (`i486dx2_pc330`, 2종, :2608); Intel iDX4 (`idx4`, 2종, :2651) |
| `CPU_PKG_SOCKET3 \| CPU_PKG_SOCKET3_PC330` | 1 | Intel Pentium OverDrive (`pentium_p24t`, 2종, :2694) |
| `CPU_PKG_SOCKET3` | 6 | AMD Am486DX4 (`am486dx4`, 4종, :3029); AMD Am486DX2 (Enhanced) (`am486dx2_slenh`, 2종, :3106); AMD Am486DX4 (Enhanced) (`am486dx4_slenh`, 3종, :3149); AMD Am5x86 (`am5x86`, 3종, :3209); Cyrix Cx486DX4 (`cx486dx4`, 2종, :3432); Cyrix Cx5x86 (`cx5x86`, 4종, :3475) |
| `CPU_PKG_STPC` | 2 | ST STPC-DX (`stpc_dx`, 2종, :3552); ST STPC-DX2 (`stpc_dx2`, 1종, :3595) |
| `CPU_PKG_SOCKET4` | 2 | Intel Pentium (P5) (`pentium_p5`, 3종, :3621); Intel Pentium OverDrive (`pentium_p54c_od5v`, 3종, :3681) |
| `CPU_PKG_SOCKET5_7` | 20 | Intel Pentium (P54C) (`pentium_p54c`, 9종, :3741); Intel Pentium MMX (`pentium_p55c`, 3종, :3903); Intel Mobile Pentium MMX (`pentium_tillamook`, 8종, :3963); Intel Pentium OverDrive (`pentium_p54c_od3v`, 3종, :4108); Intel Pentium OverDrive MMX (`pentium_p55c_od`, 6종, :4168); IDT WinChip (`winchip`, 11종, :4279); IDT WinChip 2 (`winchip2`, 4종, :4475); IDT WinChip 2A (`winchip2a`, 4종, :4552); AMD K5 (Model 0) (`k5_ssa5`, 3종, :4630); AMD K5 (Model 1/2/3) (`k5_5k86`, 5종, :4690); AMD K6 (Model 6) (`k6_m6`, 6종, :4785); AMD K6 (Model 7) (`k6_m7`, 7종, :4895); AMD K6-2 (`k6_2`, 20종, :5015); AMD K6-2+ (`k6_2p`, 18종, :5363); AMD K6-III (`k6_3`, 13종, :5677); AMD K6-III+ (`k6_3p`, 15종, :5907); Cyrix Cx6x86 (`cx6x86`, 6종, :6171); Cyrix Cx6x86L (`cx6x86l`, 4종, :6282); Cyrix Cx6x86MX (`cx6x86mx`, 4종, :6359); Cyrix MII (`mii`, 10종, :6436) |
| `CPU_PKG_SOCKET8` | 2 | Intel Pentium Pro (`pentiumpro`, 10종, :6615); Intel Pentium II OverDrive (`pentium2_od`, 9종, :6794) |
| `CPU_PKG_SLOT1` | 3 | Intel Pentium II (Klamath) (`pentium2_klamath`, 8종, :6956); Intel Pentium II (Deschutes) (`pentium2_deschutes`, 12종, :7100); Intel Celeron (Covington) (`celeron_covington`, 8종, :7313) |
| `CPU_PKG_SLOT2` | 1 | Intel Pentium II Xeon (`pentium2_xeon`, 8종, :7457) |
| `CPU_PKG_SOCKET370` | 2 | Intel Celeron (Mendocino) (`celeron_mendocino`, 15종, :7602); VIA Cyrix III (Samuel) (`c3_samuel`, 23종, :7866) |

---

## 2. Display

화면: `qt/qt_settingsdisplay.ui` (탭 General / Monitor) · 코드: `qt/qt_settingsdisplay.cpp` ·
cfg 섹션 `[Video]` (`save_video()` config.c:3137-3219) — 단 Monitor 탭의 일부는 `[General]`.

| 탭 | 필드 | 종류 | cfg 키 | 근거 |
|---|---|---|---|---|
| General | Video (`comboBoxVideo`) + Configure | 드롭다운 | `gfxcard` | ui:76 · config.c:3141 |
| General | Video #2 (`comboBoxVideoSecondary`) + Configure | 드롭다운 (None + 2 차로 허용된 카드) | `gfxcard_2` | ui:118 · cpp:321-358 · config.c:3204 |
| General | Voodoo 1 or 2 Graphics (`checkBoxVoodoo`) + Configure | 체크 — **PCI 기계에서만 켜짐**, 주 카드가 3dfx 계열이면 꺼짐 | `voodoo` | ui:148 · cpp:282-290, 359-379 · config.c:3182 |
| General | IBM 8514/A Graphics + Configure | 체크 (ISA16 또는 MCA 기계, 주 카드에 8514 없을 때) | `8514a` | ui:162 · cpp:292-302 · config.c:3187 |
| General | XGA Graphics + Configure | 체크 (MCA 기계) | `xga` | ui:176 · cpp:299 · config.c:3192 |
| General | IBM PS/55 Display Adapter Graphics + Configure | 체크 (MCA 기계) | `da2` | ui:190 · cpp:300 · config.c:3197 |
| Monitor | VGA screen type (`comboBoxScreenType`) | RGB Color / RGB Grayscale / Amber monitor / Green monitor / White monitor | `[General] video_grayscale` | ui:265 · cpp:73-77 · config.c:2932 |
| Monitor | Grayscale conversion type (`comboBoxConversionType`) | BT601 (NTSC/PAL) / BT709 (HDTV) / Average | `[General] video_graytype` | ui:291 · cpp:80-82 · config.c:2937 |
| Monitor | **Monitor EDID**: Default (+ Export…) / Custom… (파일) | 라디오 + 파일 | `monitor_edid` (1=Custom), `monitor_edid_path` | ui:305-353 · cpp:163-166, 440-452 · config.c:3145, 3150 |
| Monitor | Overscan | 체크 | `[General] enable_overscan` | ui:369 · config.c:2922 |
| Monitor | Inverted VGA monitor | 체크 | **cfg 키 없음** (config.c 에 `invert_display` 저장 코드 없음 — 86box.c:157 변수 · config.c:2740 사용만) | ui:382 · cpp:142 |
| Monitor | Change contrast for monochrome display | 체크 | `[General] vid_cga_contrast` | ui:389 · config.c:2927 |

2 차 카드 허용 규칙 (cpp:336-343): 주 카드와 같은 `VIDEO_FLAG_TYPE_*` 는 안 됨(단
`SECONDARY` 형 제외), 8514/XGA 형 주 카드엔 MDA/SECONDARY 형만, MDA 주 카드면 2 차는 None
고정(cpp:327-331).  기계가 `MACHINE_VIDEO_ONLY` 면 2 차 없음 (cpp:353-356).

같은 `[Video]` 섹션의 화면 밖 키: `vid_cga_comp_brightness/sharpness/contrast/hue/saturation`
(CGA 합성 설정 대화상자, config.c:3155-3175), `show_second_monitors` (메뉴, config.c:3210),
`video_fullscreen_scale_maximized` (config.c:3215).

### 2.1 비디오카드 목록 (video_cards[] = video/vid_table.c:55-215)

`Internal` = 기계 내장 비디오.  `*_migrated*` · `BIOS_ALIAS` 표시가 붙은 항목은 장치별 설정의
`bios` 선택으로 여러 실제 보드(BIOS)를 하나로 묶은 것이다 (§14.3 예).

| # | 표시 이름 | internal_name | 버스 | 정의 |
|---|---|---|---|---|
| 1 | None | `none` |  | device.c:1171 |
| 2 | Internal | `internal` |  | device.c:1185 |
| | **ISA** | | | |
| 3 | ATI-18800 | `ati18800w` | ISA | video/vid_ati18800.c:366 |
| 4 | ATI 18800-1 | `ati18800v` | ISA | video/vid_ati18800.c:380 |
|  | `#ifdef USE_XL24` | | | |
| 5 | ATI-28800 (VGA Wonder XL24) | `ati28800w` | ISA | video/vid_ati28800.c:937 |
|  | `#endif /* USE_XL24 */` | | | |
| 6 | ATI 28800-5 | `ati28800_5` | ISA | video/vid_ati28800.c:863 |
| 7 | ATI 28800-6 | `ati28800_wonder1024d_xl_plus` | ISA | video/vid_ati28800.c:921 |
| 8 | ATI EGA Wonder 800+ | `egawonder800p` | ISA | video/vid_ega.c:1925 |
| 9 | ATI Mach8 (ATI Graphics Ultra) (ISA) | `mach8_vga_isa` | ISA | video/vid_ati_mach8.c:8015 |
| 10 | ATI Mach32 (ISA) | `mach32_isa` | ISA | video/vid_ati_mach8.c:8029 |
| 11 | ATI Korean VGA | `ati28800k` | ISA | video/vid_ati28800.c:877 |
| 12 | ATI VGA Edge 16 | `ati18800` | ISA | video/vid_ati18800.c:394 |
| 13 | Chips & Technologies SuperEGA | `superega` | ISA | video/vid_ega.c:1911 |
| 14 | Cirrus Logic GD5401 (ISA) | `cl_gd5401_isa` | ISA | video/vid_cl54xx.c:5654 |
| 15 | Cirrus Logic GD5402 (ISA) | `cl_gd5402_isa` | ISA | video/vid_cl54xx.c:5684 |
| 16 | Colorplus | `plantronics` | ISA | video/vid_cga_colorplus.c:430 |
| 17 | Compaq CGA | `compaq_cga` | ISA | video/vid_cga_compaq.c:485 |
| 18 | Compaq CGA 2 | `compaq_cga_2` | ISA | video/vid_cga_compaq.c:499 |
| 19 | Compaq EGA | `compaq_ega` | ISA | video/vid_ega.c:1897 |
| 20 | G2 GC205 | `g2_gc205` | ISA | video/vid_ht216.c:1936 |
| 21 | Genius VHR | `genius` | ISA | video/vid_genius.c:818 |
| 22 | Hercules | `hercules` | ISA | video/vid_hercules.c:687 |
| 23 | Hercules Plus | `hercules_plus` | ISA | video/vid_hercules_plus.c:770 |
| 24 | Hercules InColor | `incolor` | ISA | video/vid_hercules_incolor.c:1090 |
| 25 | IBM CGA | `cga` | ISA | video/vid_cga.c:944 |
| 26 | IBM EGA | `ega` | ISA | video/vid_ega.c:1883 |
| 27 | IBM MDA | `mda` | ISA | video/vid_mda.c:528 |
| 28 | IBM PGC | `pgc` | ISA | video/vid_pgc.c:2735 |
| 29 | IBM VGA | `vga` | ISA | video/vid_vga.c:218 |
| 30 | ImageManager 1024 | `im1024` | ISA | video/vid_im1024.c:1082 |
| 31 | Iskra EGA (Cyrillic ROM) | `iskra_ega` | ISA | video/vid_ega.c:1939 |
| 32 | JEGA | `jega` | ISA | video/vid_jega.c:905 |
| 33 | NCR NGA | `nga` | ISA | video/vid_cga_ncr.c:667 |
| 34 | Olivetti OGC (GO708) | `ogc` | ISA | video/vid_cga_olivetti.c:683 |
| 35 | Oak OTI-037C | `oti037c` | ISA | video/vid_oak_oti.c:712 |
| 36 | Oak OTI-067 | `oti067` | ISA | video/vid_oak_oti.c:741 |
| 37 | Oak OTI-077 | `oti077` | ISA | video/vid_oak_oti.c:785 |
| 38 | Paradise PVGA1A | `pvga1a` | ISA | video/vid_paradise.c:1031 |
| 39 | Paradise WD90C11-LR | `wd90c11` | ISA | video/vid_paradise.c:1060 |
| 40 | Paradise WD90C30-LR | `wd90c30` | ISA | video/vid_paradise.c:1096 |
| 41 | Pravetz VDC-2 | `cga_pravetz` | ISA | video/vid_cga.c:958 |
| 42 | Quadram Quadcolor I / I+II | `quadcolor` | ISA | video/vid_cga_quadcolor.c:994 |
| 43 | Realtek RTG3105 (ISA) | `rtg3105` | ISA | video/vid_rtg310x.c:428 |
| 44 | Realtek RTG3106 (ISA) | `rtg3106` | ISA | video/vid_rtg310x.c:442 |
| 45 | Sigma Color 400 | `sigma400` | ISA | video/vid_sigma.c:917 |
| 46 | Trident TVGA 8900 | `tvga8900` | ISA BIOS_ALIAS | video/vid_tvga.c:627 |
| 47 | Trident TVGA 9000B | `tvga9000b_migrated` | ISA | video/vid_tvga.c:655 |
| 48 | Tseng Labs ET2000 | `et2000` | ISA | video/vid_ega.c:1953 |
| 49 | Tseng Labs ET3000AX (ISA) | `et3000ax` | ISA | video/vid_et3000.c:583 |
| 50 | Tseng Labs ET4000AX (ISA) | `et4000ax` | ISA | video/vid_et4000.c:1086 |
| 51 | Video 7 VGA 1024i (HT208) | `v7_vga_1024i` | ISA | video/vid_ht216.c:1950 |
| 52 | Wyse 700 | `wy700` | ISA | video/vid_wy700.c:996 |
| 53 | Yamaha V6355D | `v6355d` | ISA | video/vid_cga_v6355.c:1057 |
| | **ISA16** | | | |
| 54 | ATI Mach64GX ISA | `mach64gx_isa` | ISA16 | video/vid_ati_mach64.c:5712 |
| 55 | Cirrus Logic GD5420 (ISA) | `cl_gd5420_isa` | ISA16 | video/vid_cl54xx.c:5730 |
| 56 | Cirrus Logic GD5422 (ISA) | `cl_gd5422_migrated_isa` | ISA16 | video/vid_cl54xx.c:5758 |
| 57 | Cirrus Logic GD5426 (ISA) | `cl_gd5426_migrated_isa` | ISA16 | video/vid_cl54xx.c:5805 |
| 58 | Cirrus Logic GD5428 (ISA) | `cl_gd5428_isa` | ISA16 | video/vid_cl54xx.c:5866 |
| 59 | Cirrus Logic GD5429 (ISA) | `cl_gd5429_isa` | ISA16 | video/vid_cl54xx.c:6003 |
| 60 | Cirrus Logic GD5434 (ISA) | `cl_gd5434_migrated_isa` | ISA16 | video/vid_cl54xx.c:6092 |
| 61 | INMOS XGA (ISA) | `inmos_xga_isa` | ISA16 | video/vid_xga.c:3976 |
| 62 | OKI VGA/H-2 (JVGA/H) | `jvga` | ISA16 | video/vid_jega.c:919 |
| 63 | Radius SVGA Multiview ISA (HT209) | `radius_isa` | ISA16 | video/vid_ht216.c:1993 |
| 64 | S3 86c911 ISA | `s3_86c911_isa` | ISA16 | video/vid_s3.c:13110 |
| 65 | S3 86c924 ISA | `s3_86c924_isa` | ISA16 | video/vid_s3.c:13124 |
| 66 | S3 86c928 ISA | `s3_86c928_isa` | ISA16 | video/vid_s3.c:13138 |
| 67 | S3 86c801 ISA | `s3_86c801_isa` | ISA16 | video/vid_s3.c:13180 |
| 68 | S3 86c805 ISA | `s3_86c805_isa` | ISA16 | video/vid_s3.c:13194 |
| 69 | Tseng Labs ET4000/w32 ISA | `et4000w32` | ISA16 | video/vid_et4000w32.c:3186 |
| 70 | Tseng Labs ET4000/w32i ISA | `et4000w32i` | ISA16 | video/vid_et4000w32.c:3228 |
| | **MCA** | | | |
| 71 | ATI Mach32 (MCA) | `mach32_mca` | MCA | video/vid_ati_mach8.c:8057 |
| 72 | Cirrus Logic GD5426 (MCA) | `replymcasvga` | MCA | video/vid_cl54xx.c:5914 |
| 73 | Cirrus Logic GD5428 (MCA) | `ibm1mbsvga` | MCA | video/vid_cl54xx.c:5899 |
| 74 | Radius SVGA Multiview MCA (HT209) | `radius_mc` | MCA | video/vid_ht216.c:2007 |
| 75 | Tseng Labs ET4000AX (MCA) | `et4000mca` | MCA | video/vid_et4000.c:1100 |
| | **VLB** | | | |
| 76 | ATI Mach32 (VLB) | `mach32_vlb` | VLB | video/vid_ati_mach8.c:8043 |
| 77 | ATI Mach64GX VLB | `mach64gx_vlb` | VLB | video/vid_ati_mach64.c:5726 |
| 78 | Cirrus Logic GD5424 (VLB) | `cl_gd5424_vlb` | VLB | video/vid_cl54xx.c:5777 |
| 79 | Cirrus Logic GD5426 (VLB) | `cl_gd5426_vlb` | VLB | video/vid_cl54xx.c:5824 |
| 80 | Cirrus Logic GD5428 (VLB) | `cl_gd5428_migrated_vlb` | VLB | video/vid_cl54xx.c:5880 |
| 81 | Cirrus Logic GD5429 (VLB) | `cl_gd5429_vlb` | VLB | video/vid_cl54xx.c:6017 |
| 82 | Cirrus Logic GD5430 (VLB) | `cl_gd5430_migrated_vlb` | VLB | video/vid_cl54xx.c:6031 |
| 83 | Cirrus Logic GD5434 (VLB) (Orchid KELVIN 64) | `cl_gd5434_vlb` | VLB | video/vid_cl54xx.c:6125 |
| 84 | Headland HT216-32 | `ht216_32` | VLB | video/vid_ht216.c:1979 |
| 85 | S3 86c928 VLB | `s3_86c928_vlb` | VLB | video/vid_s3.c:13152 |
| 86 | S3 86c805 VLB | `s3_86c805_vlb` | VLB | video/vid_s3.c:13208 |
| 87 | S3 Trio32 VLB | `s3_trio32_vlb` | VLB | video/vid_s3.c:13250 |
| 88 | S3 Trio64 VLB | `s3_trio64_vlb` | VLB | video/vid_s3.c:13306 |
| 89 | S3 Trio64V+ VLB | `s3_trio64vplus_vlb` | VLB | video/vid_s3.c:13376 |
| 90 | S3 Vision864 VLB | `s3_vision864_vlb` | VLB | video/vid_s3.c:13222 |
| 91 | S3 Vision964 VLB | `s3_vision964_vlb` | VLB | video/vid_s3.c:13278 |
| 92 | S3 Vision968 VLB | `s3_vision968_vlb` | VLB | video/vid_s3.c:13348 |
| 93 | Trident TGUI 9400CXi | `tgui9400cxi_vlb` | VLB | video/vid_tgui9440.c:4215 |
| 94 | Trident TGUI 9440AGi VLB | `tgui9440_vlb` | VLB | video/vid_tgui9440.c:4229 |
| 95 | Tseng Labs ET4000/w32 VLB | `et4000w32_vlb` | VLB | video/vid_et4000w32.c:3200 |
| 96 | Tseng Labs ET4000/w32i VLB | `et4000w32i_vlb` | VLB | video/vid_et4000w32.c:3242 |
| 97 | Tseng Labs ET4000/w32p VLB | `et4000w32p_migrated_vlb` | VLB | video/vid_et4000w32.c:3256 |
| | **PCI** | | | |
| 98 | 3Dfx Voodoo Banshee PCI | `voodoo_banshee_migrated_pci` | PCI BIOS_ALIAS | video/vid_voodoo_banshee.c:4197 |
| 99 | 3dfx Voodoo3 1000 | `voodoo3_1k_pci` | PCI | video/vid_voodoo_banshee.c:4216 |
| 100 | 3dfx Voodoo3 2000 | `voodoo3_2k_pci` | PCI | video/vid_voodoo_banshee.c:4244 |
| 101 | 3dfx Voodoo3 3000 | `voodoo3_3k_pci` | PCI | video/vid_voodoo_banshee.c:4286 |
| 102 | ATI Mach32 (PCI) | `mach32_pci` | PCI | video/vid_ati_mach8.c:8071 |
| 103 | ATI Mach64GX PCI | `mach64gx_pci` | PCI | video/vid_ati_mach64.c:5740 |
| 104 | ATI WinCharger (ATI Mach64CT) | `mach64ct` | PCI | video/vid_ati_mach64.c:5754 |
| 105 | ATI Mach64VT | `mach64vt` | PCI | video/vid_ati_mach64.c:5782 |
| 106 | ATI Mach64VT2 | `mach64vt2` | PCI | video/vid_ati_mach64.c:5796 |
| 107 | Bochs SVGA | `bochs_svga` | PCI | video/vid_bochs_vbe.c:954 |
| 108 | Chips & Technologies B69000 | `chips_69000` | PCI | video/vid_chips_69000.c:2917 |
| 109 | Cirrus Logic GD5430 (PCI) | `cl_gd5430_pci` | PCI | video/vid_cl54xx.c:6064 |
| 110 | Cirrus Logic GD5434 (PCI) | `cl_gd5434_pci` | PCI | video/vid_cl54xx.c:6139 |
| 111 | Cirrus Logic GD5436 (PCI) | `cl_gd5436_pci` | PCI | video/vid_cl54xx.c:6182 |
| 112 | Cirrus Logic GD5440 (PCI) | `cl_gd5440_pci` | PCI | video/vid_cl54xx.c:6210 |
| 113 | Cirrus Logic GD5446 (PCI) | `cl_gd5446_migrated_pci` | PCI | video/vid_cl54xx.c:6224 |
| 114 | Cirrus Logic GD5480 (PCI) | `cl_gd5480_pci` | PCI | video/vid_cl54xx.c:6243 |
| 115 | Matrox Millennium | `millennium` | PCI | video/vid_mga.c:7040 |
| 116 | Matrox Millennium II | `millennium_ii` | PCI | video/vid_mga.c:7082 |
| 117 | Matrox Mystique | `mystique` | PCI | video/vid_mga.c:7054 |
| 118 | Matrox Mystique 220 | `mystique_220` | PCI | video/vid_mga.c:7068 |
| 119 | S3 86c928 PCI | `s3_86c928_pci` | PCI | video/vid_s3.c:13166 |
| 120 | S3 Trio32 PCI | `s3_trio32_pci` | PCI | video/vid_s3.c:13264 |
| 121 | S3 Trio3D/2X (362) PCI | `trio3d2x` | PCI | video/vid_s3_virge.c:6600 |
| 122 | S3 Trio64 PCI | `s3_trio64_pci` | PCI | video/vid_s3.c:13320 |
| 123 | S3 Trio64V+ PCI | `s3_trio64vplus_pci` | PCI | video/vid_s3.c:13390 |
| 124 | S3 Trio64V2/DX PCI | `s3_trio64v2dx_pci` | PCI | video/vid_s3.c:13404 |
| 125 | S3 ViRGE PCI | `virge_pci` | PCI | video/vid_s3_virge.c:6488 |
| 126 | S3 ViRGE/DX PCI | `virge_dx_pci` | PCI | video/vid_s3_virge.c:6530 |
| 127 | S3 ViRGE/GX PCI | `virge385_pci` | PCI | video/vid_s3_virge.c:6558 |
| 128 | S3 ViRGE/GX2 PCI | `virge357_pci` | PCI | video/vid_s3_virge.c:6572 |
| 129 | S3 ViRGE/VX PCI | `virge_vx_pci` | PCI | video/vid_s3_virge.c:6516 |
| 130 | S3 Vision864 PCI | `s3_vision864_pci` | PCI | video/vid_s3.c:13236 |
| 131 | S3 Vision964 PCI | `s3_vision964_pci` | PCI | video/vid_s3.c:13292 |
| 132 | S3 Vision868 PCI | `s3_vision868_pci` | PCI | video/vid_s3.c:13334 |
| 133 | S3 Vision968 PCI | `s3_vision968_pci` | PCI | video/vid_s3.c:13362 |
| 134 | Trident TGUI 9440AGi PCI | `tgui9440_pci` | PCI | video/vid_tgui9440.c:4243 |
| 135 | Trident TGUI 9660XGi PCI | `tgui9660_pci` | PCI | video/vid_tgui9440.c:4271 |
| 136 | Trident TGUI 9680XGi PCI | `tgui9680_pci` | PCI | video/vid_tgui9440.c:4299 |
| 137 | Tseng Labs ET4000/w32p PCI | `et4000w32p_migrated_pci` | PCI | video/vid_et4000w32.c:3275 |
| | **AGP** | | | |
| 138 | 3dfx Velocity 100 | `velocity100_agp` | AGP | video/vid_voodoo_banshee.c:4328 |
| 139 | 3dfx Velocity 200 | `velocity200_agp` | AGP | video/vid_voodoo_banshee.c:4342 |
| 140 | 3dfx Voodoo3 1000 | `voodoo3_1k_agp` | AGP | video/vid_voodoo_banshee.c:4230 |
| 141 | 3dfx Voodoo3 2000 | `voodoo3_2k_agp` | AGP | video/vid_voodoo_banshee.c:4258 |
| 142 | 3dfx Voodoo3 3000 | `voodoo3_3k_agp` | AGP | video/vid_voodoo_banshee.c:4300 |
| 143 | 3dfx Voodoo3 3500 AGP | `voodoo3_3500_agp` | AGP BIOS_ALIAS | video/vid_voodoo_banshee.c:4314 |
|  | `#ifdef USE_G100` | | | |
| 144 | Matrox Productiva G100 | `productiva_g100` | AGP | video/vid_mga.c:7097 |
|  | `#endif /*USE_G100 */` | | | |
| 145 | S3 Trio3D/2X (362) AGP | `trio3d2x_agp` | AGP | video/vid_s3_virge.c:6614 |
| 146 | S3 ViRGE/GX2 AGP | `virge_gx2_agp` | AGP | video/vid_s3_virge.c:6586 |

### 2.2 3D 가속 — 어디에 있나

- **애드온 3D (2D 카드와 별도)** = `voodoo_device` 하나 (video/vid_voodoo.c:1733, `DEVICE_PCI`).
  «Voodoo 1 or 2 Graphics» 체크로 켠다 (video/vid_table.c:505-511).  종류는 장치별 설정
  `type` 에서 **3Dfx Voodoo Graphics / Obsidian SB50 + Amethyst (2 TMUs) / 3Dfx Voodoo 2**,
  SLI 체크 있음 (video/vid_voodoo.c:1609-1700) — §14.2.
- **2D+3D 통합 카드** (주 비디오카드 드롭다운): 3dfx Voodoo Banshee · Voodoo3 1000/2000/3000/3500 ·
  Velocity 100/200, S3 ViRGE · ViRGE/DX · /GX · /GX2 · /VX · Trio3D/2X, Matrox Millennium · II ·
  Mystique · Mystique 220 · (Productiva G100, `#ifdef USE_G100`), ATI Mach64 계열, Trident TGUI
  96x0, C&T B69000 등 — 위 §2.1 표.  어떤 카드가 실제 3D 엔진을 에뮬하는지는 카드별 소스를
  봐야 하며 **확인 안 함** (이 문서는 설정 항목 목록).

---

## 3. Input

화면: `qt/qt_settingsinput.ui` · cfg 섹션 `[Input devices]` (`save_input_devices()` config.c:3222-3297).

| 필드 | 종류 | cfg 키 | 근거 |
|---|---|---|---|
| Keyboard (`comboBoxKeyboard`) + Configure | 드롭다운 | `keyboard_type` | ui:50 · config.c:3228 |
| Mouse (`comboBoxMouse`) + Configure | 드롭다운 | `mouse_type` | ui:83 · config.c:3230 |
| Joystick (`comboBoxJoystick0`) | 드롭다운 | `joystick_type` | ui:116 · config.c:3261 |
| Joystick 1… ~ Joystick 4… | 버튼 — 호스트 조이스틱·축·버튼·POV 매핑 | `joystick_N_nr`, `joystick_N_axis_M`, `joystick_N_button_M`, `joystick_N_pov_M` | ui:131-152 · config.c:3263-3285 |
| (화면 없음 · 메뉴) | 태블릿 도구 | `tablet_tool_type` | config.c:3292 · qt/qt_mainwindow.cpp:2491-2498 |

### 3.1 키보드 (keyboard_devices[] = device/keyboard.c:61-71)

| # | 표시 이름 | internal_name | 요구 | 정의 |
|---|---|---|---|---|
| 1 | Internal | `internal` |  | device/keyboard.c:47 |
| 2 | PC/XT Keyboard | `keyboard_pc_xt` | XT-KBC | device/keyboard_xt.c:621 |
| 3 | AT Keyboard | `keyboard_at` | AT-KBC | device/keyboard_at.c:6248 |
| 4 | AX Keyboard | `keyboard_ax` | AT-KBC | device/keyboard_at.c:6262 |
| 5 | PS/2 Keyboard | `keyboard_ps2` | AT-KBC PS2_KBC | device/keyboard_at.c:6276 |
| 6 | PS/55 Keyboard | `keyboard_ps55` | AT-KBC PS2_KBC | device/keyboard_at.c:6290 |

### 3.2 마우스 (mouse_devices[] = device/mouse.c:88-114)

| # | 표시 이름 | internal_name | 버스 | 정의 |
|---|---|---|---|---|
| 1 | None | `none` |  | device/mouse.c:60 |
| 2 | Internal | `internal` |  | device/mouse.c:74 |
| 3 | Logitech/Microsoft Bus Mouse | `logibus` | ISA Sidecar | device/mouse_bus.c:813 |
| 4 | Microsoft Bus Mouse (InPort) | `msbus` | ISA Sidecar | device/mouse_bus.c:841 |
|  | `#ifdef USE_GENIBUS` | | | |
| 5 | ?mouse_genibus_device | | | 정의 못 찾음 |
|  | `#endif` | | | |
| 6 | Mouse Systems Serial Mouse | `mssystems` | COM | device/mouse_serial.c:1190 |
| 7 | Mouse Systems Bus Mouse | `mssystems_bus` | ISA | device/mouse_serial.c:1204 |
| 8 | Microsoft Serial Mouse | `msserial` | COM | device/mouse_serial.c:1218 |
| 9 | Microsoft Serial BallPoint | `msballpoint` | COM | device/mouse_serial.c:1232 |
| 10 | Logitech Serial Mouse | `ltserial` | COM | device/mouse_serial.c:1246 |
| 11 | PS/2 Mouse | `ps2` | PS2_KBC | device/mouse_ps2.c:447 |
|  | `#ifdef USE_STANDALONE_QUICKPORT` | | | |
| 12 | PS/2 QuickPort Mouse | `mouse_upc_standalone` | ISA | device/mouse_upc.c:434 |
|  | `#endif` | | | |
|  | `#ifdef USE_WACOM` | | | |
| 13 | Wacom SD-510C | `wacom_serial` | COM | device/mouse_wacom_tablet.c:719 |
| 14 | Wacom ArtPad | `wacom_serial_artpad` | COM | device/mouse_wacom_tablet.c:733 |
|  | `#endif` | | | |
| 15 | 3M MicroTouch (Serial) | `microtouch_touchpen` | COM | device/mouse_microtouch_touchscreen.c:609 |

(`mouse_genibus_device` 는 `#ifdef USE_GENIBUS` 안이고 이 트리에서 정의를 못 찾았다.)

### 3.3 조이스틱 (joysticks[] = game/gameport.c:88-137, 45 종)

`joystick_t` 는 device_t 가 아니다.  축/버튼/POV/최대 개수 = 정의의 `axis_count` ·
`button_count` · `pov_count` · `max_joysticks`.

| # | 표시 이름 | internal_name | 축 | 버튼 | POV | 최대 수 | 정의 |
|---|---|---|---|---|---|---|---|
| 1 | None | `none` | 0 | 0 | 0 | 0 | game/gameport.c:70 |
| 2 | Generic paddle controller(s) | `generic_paddle` | 1 | 1 | 0 | 4 | game/joystick_standard.c:414 |
| 3 | 2-axis, 1-button joystick(s) | `2axis_1button` | 2 | 1 | 0 | 2 | game/joystick_standard.c:432 |
| 4 | 2-axis, 2-button joystick(s) | `2axis_2button` | 2 | 2 | 0 | 2 | game/joystick_standard.c:450 |
| 5 | 2-axis, 3-button joystick | `2axis_3button` | 2 | 3 | 0 | 1 | game/joystick_standard.c:468 |
| 6 | 2-axis, 4-button joystick | `2axis_4button` | 2 | 4 | 0 | 1 | game/joystick_standard.c:486 |
| 7 | 2-axis, 6-button joystick | `2axis_6button` | 2 | 6 | 0 | 1 | game/joystick_standard.c:504 |
| 8 | 2-axis, 8-button joystick | `2axis_8button` | 2 | 8 | 0 | 1 | game/joystick_standard.c:522 |
| 9 | 3-axis, 2-button joystick | `3axis_2button` | 3 | 2 | 0 | 1 | game/joystick_standard.c:540 |
| 10 | 3-axis, 3-button joystick | `3axis_3button` | 3 | 3 | 0 | 1 | game/joystick_standard.c:558 |
| 11 | 3-axis, 4-button joystick | `3axis_4button` | 3 | 4 | 0 | 1 | game/joystick_standard.c:576 |
| 12 | 4-axis, 2-button joystick | `4axis_2button` | 4 | 2 | 0 | 1 | game/joystick_standard.c:594 |
| 13 | 4-axis, 3-button joystick | `4axis_3button` | 4 | 3 | 0 | 1 | game/joystick_standard.c:612 |
| 14 | 4-axis, 4-button joystick | `4axis_4button` | 4 | 4 | 0 | 1 | game/joystick_standard.c:630 |
| 15 | 2-button gamepad(s) | `2button_gamepad` | 2 | 2 | 0 | 2 | game/joystick_standard.c:648 |
| 16 | 3-button gamepad | `3button_gamepad` | 2 | 3 | 0 | 1 | game/joystick_standard.c:666 |
| 17 | 4-button gamepad | `4button_gamepad` | 2 | 4 | 0 | 1 | game/joystick_standard.c:684 |
| 18 | 6-button gamepad | `6button_gamepad` | 2 | 6 | 0 | 1 | game/joystick_standard.c:702 |
| 19 | Gravis PC GamePad | `gravis_gamepad` | 2 | 4 | 0 | 1 | game/joystick_standard.c:720 |
| 20 | 2-button flight yoke | `2button_flight_yoke` | 2 | 2 | 0 | 2 | game/joystick_standard.c:739 |
| 21 | 3-button flight yoke | `3button_flight_yoke` | 2 | 3 | 0 | 1 | game/joystick_standard.c:757 |
| 22 | 4-button flight yoke | `4button_flight_yoke` | 2 | 4 | 0 | 1 | game/joystick_standard.c:775 |
| 23 | 2-button flight yoke with throttle | `2button_yoke_throttle` | 3 | 2 | 0 | 1 | game/joystick_standard.c:793 |
| 24 | 3-button flight yoke with throttle | `3button_yoke_throttle` | 3 | 3 | 0 | 1 | game/joystick_standard.c:811 |
| 25 | 4-button flight yoke with throttle | `4button_yoke_throttle` | 3 | 4 | 0 | 1 | game/joystick_standard.c:829 |
| 26 | Steering wheel (3-axis, 2-button) | `steering_wheel_2_button` | 3 | 2 | 0 | 1 | game/joystick_standard.c:847 |
| 27 | Steering wheel (3-axis, 3-button) | `steering_wheel_3_button` | 3 | 3 | 0 | 1 | game/joystick_standard.c:865 |
| 28 | Steering wheel (3-axis, 4-button) | `steering_wheel_4_button` | 3 | 4 | 0 | 1 | game/joystick_standard.c:883 |
| 29 | CH Flightstick | `ch_flightstick` | 3 | 2 | 0 | 1 | game/joystick_ch_flightstick_pro.c:145 |
| 30 | CH Flightstick + CH Pedals | `ch_flightstick_ch_pedals` | 4 | 2 | 0 | 1 | game/joystick_ch_flightstick_pro.c:163 |
| 31 | CH Flightstick + CH Pedals Pro | `ch_flightstick_ch_pedals_pro` | 4 | 2 | 0 | 1 | game/joystick_ch_flightstick_pro.c:181 |
| 32 | CH Flightstick Pro | `ch_flightstick_pro` | 3 | 4 | 1 | 1 | game/joystick_ch_flightstick_pro.c:199 |
| 33 | CH Flightstick Pro + CH Pedals | `ch_flightstick_pro_ch_pedals` | 4 | 4 | 1 | 1 | game/joystick_ch_flightstick_pro.c:217 |
| 34 | CH Flightstick Pro + CH Pedals Pro | `ch_flightstick_pro_ch_pedals_pro` | 4 | 4 | 1 | 1 | game/joystick_ch_flightstick_pro.c:235 |
| 35 | CH Virtual Pilot | `ch_virtual_pilot` | 3 | 2 | 0 | 1 | game/joystick_ch_flightstick_pro.c:253 |
| 36 | CH Virtual Pilot + CH Pedals | `ch_virtual_pilot_ch_pedals` | 4 | 2 | 0 | 1 | game/joystick_ch_flightstick_pro.c:271 |
| 37 | CH Virtual Pilot + CH Pedals Pro | `ch_virtual_pilot_ch_pedals_pro` | 4 | 2 | 0 | 1 | game/joystick_ch_flightstick_pro.c:289 |
| 38 | CH Virtual Pilot Pro | `ch_virtual_pilot_pro` | 3 | 6 | 2 | 1 | game/joystick_ch_flightstick_pro.c:307 |
| 39 | CH Virtual Pilot Pro + CH Pedals | `ch_virtual_pilot_pro_ch_pedals` | 4 | 6 | 2 | 1 | game/joystick_ch_flightstick_pro.c:325 |
| 40 | CH Virtual Pilot Pro + CH Pedals Pro | `ch_virtual_pilot_pro_ch_pedals_pro` | 4 | 6 | 2 | 1 | game/joystick_ch_flightstick_pro.c:343 |
| 41 | Microsoft SideWinder Pad | `sidewinder_pad` | 2 | 10 | 0 | 4 | game/joystick_sw_pad.c:251 |
| 42 | Thrustmaster Flight Control System | `thrustmaster_fcs` | 2 | 4 | 1 | 1 | game/joystick_tm_fcs.c:112 |
| 43 | Thrustmaster FCS + Rudder Control System | `thrustmaster_fcs_rcs` | 3 | 4 | 1 | 1 | game/joystick_tm_fcs.c:130 |
| 44 | Thrustmaster Formula T1/T2 with adapter | `thrustmaster_formula_t1t2` | 2 | 4 | 0 | 1 | game/joystick_standard.c:901 |
| 45 | Thrustmaster Formula T1/T2 without adapter | `thrustmaster_formula_t1t2wa` | 2 | 4 | 0 | 1 | game/joystick_standard.c:920 |

---

## 4. Sound

화면: `qt/qt_settingssound.ui` (탭 General / MIDI) · 코드: `qt/qt_settingssound.cpp` · cfg 섹션
`[Sound]` (`save_sound()` config.c:3301-3378).

| 탭 | 필드 | 종류 | cfg 키 | 근거 |
|---|---|---|---|---|
| General | Sound card 1 ~ Sound card 4 (+ Configure 각각) | 드롭다운 4 개 | `sndcard`, `sndcard2`, `sndcard3`, `sndcard4` | ui:69,96,123,150 · config.c:3308-3323 |
| General | FM synth driver | Nuked (more accurate) / YMFM (faster) | `fm_driver` (없음=Nuked, `ymfm`) | ui:177 · cpp:199-203 · config.c:3369 |
| General | Use FLOAT32 sound | 체크 | `sound_type` (`float`/`int16`) | ui:190 · config.c:3364 |
| General | Audio output device | 드롭다운 (System Default + 호스트 장치) | `sound_output_device` | ui:204 · cpp:274 · config.c:3374 |
| MIDI | MIDI Out Device (+ Configure) | 드롭다운 | `midi_device` | ui:271 · config.c:3328 |
| MIDI | MIDI In Device (+ Configure) | 드롭다운 | `midi_in_device` | ui:298 · config.c:3333 |
| MIDI | Standalone MPU-401 (+ Configure) | 체크 — MIDI 출력이나 입력이 None 이 아니고 ISA 또는 MCA 기계일 때만 | `mpu401_standalone` | ui:318 · cpp:296-308, 401 · config.c:3338 |

- **슬롯 규칙**: 같은 `sound_cards[]` 목록이 네 슬롯 모두에 뜬다.  `Internal`(목록 1 번)은
  기계에 내장 사운드(`MACHINE_SOUND`)가 있을 때 **슬롯 1 에만** 뜬다 (cpp:167-170).
  같은 카드를 여러 슬롯에 고르는 것을 막는 코드는 이 파일에서 **확인 안 함**.
- 독립 MPU-401 의 장치 = ISA 면 `mpu401_device` «Roland MPU-IPC-T», MCA 면 `mpu401_mca_device`
  «Roland MPU-IMC» (cpp:434-441 · sound/snd_mpu401.c:1911, 1925).
- 하위 호환 키: v3.11 이하의 독립 `ssi2001` · `gameblaster` · `gus` 키를 값 2 로 같이 쓴다
  (config.c:3341-3361).

### 4.1 사운드카드 목록 (sound_cards[] = sound/sound.c:119-219)

| # | 표시 이름 | internal_name | 버스 | 정의 |
|---|---|---|---|---|
| 1 | None | `none` |  | device.c:1171 |
| 2 | Internal | `internal` |  | device.c:1185 |
| | **ISA** | | | |
| 3 | AdLib Gold | `adlibgold` | ISA | sound/snd_adlibgold.c:1144 |
| 4 | Covox Sound Master | `csm` | ISA | sound/snd_csm.c:594 |
| 5 | Creative Music System / Game Blaster | `cms` | ISA | sound/snd_cms.c:279 |
| 6 | IBM Music Feature Card | `imfc` | ISA | sound/snd_imfc.cpp:13747 |
| 7 | Innovation SSI-2001 | `ssi2001` | ISA | sound/snd_ssi2001.c:213 |
| 8 | MediaVision ThunderBoard | `thunderboard` | ISA | sound/snd_sb.c:6143 |
| 9 | Mindscape Music Board | `mmb` | ISA | sound/snd_mmb.c:323 |
|  | `#ifdef USE_LIBSERIALPORT /*The following devices required LIBSERIALPORT*/` | | | |
| 10 | OPL2Board (External Device) | `opl2board_device` | ISA | sound/snd_opl2board.c:181 |
|  | `#endif` | | | |
| 11 | Pro Audio Spectrum | `pas` | ISA | sound/snd_pas16.c:3290 |
| 12 | Sound Blaster v1.0 | `sb` | ISA | sound/snd_sb.c:6157 |
| 13 | Sound Blaster v1.5 | `sb1.5` | ISA | sound/snd_sb.c:6171 |
| 14 | Sound Blaster v2.0 | `sb2.0` | ISA | sound/snd_sb.c:6199 |
| 15 | Sound Blaster Pro v1 | `sbprov1` | ISA | sound/snd_sb.c:6213 |
| 16 | Sound Blaster Pro v2 | `sbprov2` | ISA | sound/snd_sb.c:6227 |
| 17 | The Entertainer | `Entertainer` | ISA | sound/snd_ssi2001.c:227 |
| 18 | Tandy PSSJ Clone | `pssj_isa` | ISA | sound/snd_pssj.c:300 |
| 19 | TexElec SAAYM | `saaym` | ISA | sound/snd_saaym.c:208 |
| 20 | TNDY | `tndy` | ISA | sound/snd_sn76489.c:380 |
| | **ISA/Sidecar** | | | |
| 21 | AdLib | `adlib` | ISA Sidecar | sound/snd_adlib.c:161 |
| 22 | Covox Sound Master Plus | `soundmasterplus` | ISA Sidecar | sound/snd_covox.c:313 |
| 23 | Covox Voice Master Key | `voicemasterkey` | ISA Sidecar | sound/snd_covox.c:263 |
| 24 | ISA DAC-r0 | `isadacr0` | ISA Sidecar | sound/snd_covox.c:394 |
| 25 | ISA DAC-r1 | `isadacr1` | ISA Sidecar | sound/snd_covox.c:449 |
| 26 | Rainbow Arts PC-Soundman | `soundman` | ISA Sidecar | sound/snd_covox.c:463 |
| | **ISA16** | | | |
| 27 | AcerMagic S20 | `acermagic_s20` | ISA16 | sound/snd_optimc.c:1258 |
| 28 | Analog Devices AD1816 | `ad1816` | ISA16 | sound/snd_ad1816.c:986 |
| 29 | Aztech Sound Galaxy Pro 16 | `aztpr16` | ISA16 | sound/snd_azt2316a.c:2480 |
| 30 | Aztech Sound Galaxy Nova 16 Extra | `azt1605` | ISA16 | sound/snd_azt2316a.c:2465 |
| 31 | Aztech Sound Galaxy Pro 16 AB | `azt2316a` | ISA16 | sound/snd_azt2316a.c:2450 |
| 32 | Aztech Sound Galaxy Pro 16 II | `azt2316r` | ISA16 | sound/snd_azt2316a.c:2435 |
| 33 | HP Multimedia Pro 16V-A | `azt2320` | ISA16 | sound/snd_azt2320.c:405 |
| 34 | Creative EMU8000 PnP (Goldfinch) | `sb_goldfinch` | ISA16 | sound/snd_sb.c:6465 |
| 35 | Crystal CS4232 | `cs4232` | ISA16 | sound/snd_cs423x.c:1121 |
| 36 | Crystal CS4235 | `cs4235` | ISA16 | sound/snd_cs423x.c:1149 |
| 37 | Crystal CS4236B | `cs4236b` | ISA16 | sound/snd_cs423x.c:1191 |
| 38 | ESS AudioDrive ES688 | `ess_es688` | ISA16 | sound/snd_sb.c:6577 |
| 39 | ESS AudioDrive ES688 (ESS0100) PnP | `ess_ess0100_pnp` | ISA16 | sound/snd_sb.c:6591 |
| 40 | ESS AudioDrive ES688 (ESS0968) PnP | `ess_ess0968_pnp_es688` | ISA16 | sound/snd_sb.c:6633 |
| 41 | ESS AudioDrive ES1688 | `ess_es1688` | ISA16 | sound/snd_sb.c:6605 |
| 42 | ESS AudioDrive ES1688 (ESS0102) PnP | `ess_ess0102_pnp` | ISA16 | sound/snd_sb.c:6619 |
| 43 | ESS AudioDrive ES1688 (ESS0968) PnP | `ess_ess0968_pnp` | ISA16 | sound/snd_sb.c:6647 |
| 44 | Gravis UltraSound | `gus` | ISA16 | sound/snd_gus.c:1856 |
| 45 | Gravis UltraSound (rev 3.7) | `gusv37` | ISA16 | sound/snd_gus.c:1870 |
| 46 | Gravis UltraSound MAX | `gusmax` | ISA16 | sound/snd_gus.c:1884 |
| 47 | Gravis UltraSound ACE | `gusace` | ISA16 | sound/snd_gus.c:1898 |
| 48 | miroSOUND PCM10 | `mirosound_pcm10` | ISA16 | sound/snd_optimc.c:1272 |
| 49 | OPTi 82C930 | `opti_82c930` | ISA16 | sound/snd_optimc.c:1286 |
| 50 | OPTi 82C931 | `opti_82c931` | ISA16 | sound/snd_optimc.c:1300 |
| 51 | Pro Audio Spectrum Plus | `pasplus` | ISA16 | sound/snd_pas16.c:3304 |
| 52 | Pro Audio Spectrum 16 | `pas16` | ISA16 | sound/snd_pas16.c:3318 |
| 53 | Pro Audio Spectrum 16D | `pas16d` | ISA16 | sound/snd_pas16.c:3332 |
| 54 | Sound Blaster 16 | `sb16` | ISA16 | sound/snd_sb.c:6269 |
| 55 | Sound Blaster 16 PnP | `sb16_pnp` | ISA16 | sound/snd_sb.c:6409 |
| 56 | Sound Blaster 16 PnP (IDE) | `sb16_pnp_ide` | ISA16 | sound/snd_sb.c:6423 |
| 57 | Sound Blaster 32 PnP | `sb32_pnp` | ISA16 | sound/snd_sb.c:6479 |
| 58 | Sound Blaster AWE32 | `sbawe32` | ISA16 | sound/snd_sb.c:6493 |
| 59 | Sound Blaster AWE32 PnP | `sbawe32_pnp` | ISA16 | sound/snd_sb.c:6507 |
| 60 | Sound Blaster AWE64 Value | `sbawe64_value` | ISA16 | sound/snd_sb.c:6521 |
| 61 | Sound Blaster AWE64 | `sbawe64` | ISA16 | sound/snd_sb.c:6535 |
| 62 | Sound Blaster AWE64 (IDE) | `sbawe64_ide` | ISA16 | sound/snd_sb.c:6549 |
| 63 | Sound Blaster AWE64 Gold | `sbawe64_gold` | ISA16 | sound/snd_sb.c:6563 |
| 64 | Sound Blaster ViBRA 16C | `sb_vibra16c` | ISA16 | sound/snd_sb.c:6297 |
| 65 | Sound Blaster ViBRA 16CL | `sb_vibra16cl` | ISA16 | sound/snd_sb.c:6325 |
| 66 | Sound Blaster ViBRA 16S | `sb_vibra16s` | ISA16 | sound/snd_sb.c:6353 |
| 67 | Sound Blaster ViBRA 16XV | `sb_vibra16xv` | ISA16 | sound/snd_sb.c:6381 |
| 68 | Windows Sound System | `wss` | ISA16 | sound/snd_wss.c:277 |
| 69 | Yamaha YMF-701 (OPL3-SA) | `ymf701` | ISA16 | sound/snd_ymf701.c:507 |
| 70 | Yamaha YMF718 (OPL3-SA2) | `ymf718` | ISA16 | sound/snd_ymf71x.c:878 |
| 71 | Yamaha YMF719 (OPL3-SA3) | `ymf719` | ISA16 | sound/snd_ymf71x.c:892 |
| | **MCA** | | | |
| 72 | AdLib (MCA) | `adlib_mca` | MCA | sound/snd_adlib.c:175 |
| 73 | ChipChat 16 (ESS AudioDrive ES1688) MCA | `chipchat_16_mca` | MCA | sound/snd_sb.c:6689 |
| 74 | NCR Business Audio | `ncraudio` | MCA | sound/snd_wss.c:291 |
| 75 | Sound Blaster MCV | `sbmcv` | MCA | sound/snd_sb.c:6185 |
| 76 | Sound Blaster Pro MCV | `sbpromcv` | MCA | sound/snd_sb.c:6241 |
| 77 | Sound Blaster 16 Reply MCA | `sb16_reply_mca` | MCA | sound/snd_sb.c:6395 |
| 78 | SoundPiper 16 (ESS AudioDrive ES688) MCA | `soundpiper_16_mca` | MCA | sound/snd_sb.c:6661 |
| 79 | SoundPiper 32 (ESS AudioDrive ES1688) MCA | `soundpiper_32_mca` | MCA | sound/snd_sb.c:6675 |
| | **PCI** | | | |
| 80 | C-Media CMI8338 | `cmi8338` | PCI | sound/snd_cmi8x38.c:1551 |
| 81 | C-Media CMI8738 | `cmi8738` | PCI | sound/snd_cmi8x38.c:1579 |
| 82 | Ensoniq AudioPCI (ES1370) | `es1370` | PCI | sound/snd_audiopci.c:2874 |
| 83 | Ensoniq AudioPCI (ES1371) | `es1371` | PCI | sound/snd_audiopci.c:2888 |
| 84 | Sound Blaster PCI 128 (ES1373) | `es1373` | PCI | sound/snd_audiopci.c:2916 |
| 85 | Sound Blaster PCI 4.1 (CT5880) | `ct5880` | PCI | sound/snd_audiopci.c:2944 |
| | **AC97** | | | |
| 86 | Analog Devices AD1881 | `ad1881` | AC97 | sound/snd_ac97_codec.c:831 |
| 87 | Crystal CS4297A | `cs4297a` | AC97 | sound/snd_ac97_codec.c:887 |
|  | `#ifdef USE_SOFTMODEM` | | | |
| 88 | Silicon Laboratories Si3036 Modem | `si3036` | AC97 | sound/snd_ac97_codec.c:986 |
|  | `#endif` | | | |

(소스 주석의 그룹 머리말 — ISA / ISA/Sidecar / ISA16 / MCA / PCI / AC97 — 을 그대로 남겼다.
AC97 항목은 AC'97 코덱이며 `DEVICE_AC97` 버스 = 기계에 AC'97 링크가 있어야 함.)

### 4.2 MIDI 출력 (midi_out_devices[] = sound/midi.c:79-101)

| # | 표시 이름 | internal_name | 버스 | 정의 |
|---|---|---|---|---|
| 1 | None | `none` |  | device.c:1171 |
|  | `#ifdef USE_FLUIDSYNTH` | | | |
| 2 | FluidSynth | `fluidsynth` |  | sound/midi_fluidsynth.c:567 |
|  | `#endif /* USE_FLUIDSYNTH */` | | | |
|  | `#ifdef USE_MUNT` | | | |
| 3 | Roland MT-32 Emulation | `mt32` |  | sound/midi_mt32.c:439 |
| 4 | Roland MT-32 (New) Emulation | `mt32_new` |  | sound/midi_mt32.c:453 |
| 5 | Roland CM-32L Emulation | `cm32l` |  | sound/midi_mt32.c:467 |
| 6 | Roland CM-32LN Emulation | `cm32ln` |  | sound/midi_mt32.c:481 |
|  | `#endif /*USE_MUNT */` | | | |
|  | `#ifdef USE_OPL4ML` | | | |
| 7 | OPL4-ML Daughterboard | `opl4-ml` |  | sound/midi_opl4.c:717 |
|  | `#endif /* USE_OPL4ML */` | | | |
|  | `#ifdef USE_SOUNDCANVAS` | | | |
| 8 | Roland Sound Canvas (CLAP) | `soundcanvas` |  | sound/midi_soundcanvas.c:565 |
|  | `#endif /* USE_SOUNDCANVAS */` | | | |
|  | `#ifdef USE_RTMIDI` | | | |
| 9 | SYSTEM_MIDI_NAME | `SYSTEM_MIDI_INTERNAL_NAME` |  | sound/midi_rtmidi.cpp:298 |
|  | `#endif /* USE_RTMIDI */` | | | |

`SYSTEM_MIDI_NAME` 은 Windows 에서 «Windows MIDI»(`windows_midi`), 그 밖에서는 «System MIDI»
(`system_midi`) — include/86box/midi.h:91-99.

### 4.3 MIDI 입력 (midi_in_devices[] = sound/midi.c:104-110)

| # | 표시 이름 | internal_name | 버스 | 정의 |
|---|---|---|---|---|
| 1 | None | `none` |  | device.c:1171 |
|  | `#ifdef USE_RTMIDI` | | | |
| 2 | MIDI_INPUT_NAME | `MIDI_INPUT_INTERNAL_NAME` |  | sound/midi_rtmidi.cpp:312 |
|  | `#endif /* USE_RTMIDI */` | | | |

`MIDI_INPUT_NAME` = «MIDI Input Device»(`midi_in`) — include/86box/midi.h:102-103.

---

## 5. Network

화면: `qt/qt_settingsnetwork.ui` (탭 Adapter 1 ~ Adapter 4) · 코드: `qt/qt_settingsnetwork.cpp` ·
cfg 섹션 `[Network]` (`save_network()` config.c:3381-3473).  키의 `NN` = 01–04.

| 필드 (어댑터마다) | 종류 | cfg 키 | 근거 |
|---|---|---|---|
| Mode | Null Driver / SLiRP / PCap (호스트 장치 2 개 이상일 때) / VDE (`HAS_VDE`) / TAP (unix·mac) / Local Switch / Remote Switch (`ENABLE_NET_NRSWITCH`) | `net_NN_net_type` (`slirp`/`pcap`/`vde`/`tap`/`nlswitch`/`nrswitch`) | ui:58 · cpp:386-404 · config.c:3400-3426 |
| Adapter (+ Configure) | 드롭다운 (아래 표) | `net_NN_card` | ui:84 · config.c:3394-3399 |
| Interface (PCap) | 드롭다운 (호스트 NIC) | `net_NN_host_device` | ui:142 · config.c:3427-3435 |
| VDE Socket | 문자열 | `net_NN_host_device` | ui:159 |
| TAP Bridge Device | 문자열 | `net_NN_host_device` | ui:173 |
| Shared secret (스위치) | 문자열 | `net_NN_secret` | ui:187 · config.c:3452 |
| Hub Mode (스위치) | 체크 | `net_NN_promisc` | ui:201 · config.c:3458 |
| Hostname (원격 스위치) | 문자열 | `net_NN_nrs_host` | ui:215 · config.c:3464 |
| (화면 없음) | 링크 속도/이중 비트마스크 | `net_NN_link` | config.c:3436-3443 |
| (화면 없음) | SLiRP 네트워크 주소 | `net_NN_addr` | config.c:3445-3451 |

### 5.1 네트워크 카드 목록 (net_cards[] = network/network.c:86-129)

| # | 표시 이름 | internal_name | 버스 | 정의 |
|---|---|---|---|---|
| 1 | None | `none` |  | device.c:1171 |
| 2 | Internal | `internal` |  | device.c:1185 |
| | **ISA** | | | |
| 3 | 3Com EtherLink (3c500/3c501) | `3c501` | ISA | network/net_3c501.c:1220 |
| 4 | 3Com EtherLink II | `3c503` | ISA | network/net_3c503.c:741 |
| 5 | NE1000 Compatible | `ne1k` | ISA | network/net_ne2000.c:1975 |
| 6 | NE2000 Compatible 8-bit | `ne2k8` | ISA | network/net_ne2000.c:2017 |
| 7 | Novell NE1000 | `novell_ne1k` | ISA | network/net_ne2000.c:1961 |
| 8 | Novell NE2000 | `novell_ne2k` | ISA | network/net_ne2000.c:1989 |
| 9 | Realtek RTL8019AS | `ne2kpnp` | ISA | network/net_ne2000.c:2045 |
| 10 | Western Digital WD8003E | `wd8003e` | ISA | network/net_wd8003.c:1108 |
| 11 | Western Digital WD8003EB | `wd8003eb` | ISA | network/net_wd8003.c:1122 |
| 12 | Western Digital WD8013EBT | `wd8013ebt` | ISA | network/net_wd8003.c:1136 |
| | **COM** | | | |
| 13 | Standard Hayes-compliant Modem | `modem` | COM | network/net_modem.c:1623 |
| | **LPT** | | | |
| 14 | Parallel Line Internet Protocol | `plip` | LPT | network/net_plip.c:474 |
| | **ISA16** | | | |
| 15 | AMD PCnet-ISA | `pcnetisa` | ISA16 | network/net_pcnet.c:3231 |
| 16 | AMD PCnet-ISA+ | `pcnetisaplus` | ISA16 | network/net_pcnet.c:3277 |
| 17 | D-Link DE-220P | `de220p` | ISA16 | network/net_ne2000.c:2059 |
| 18 | NE2000 Compatible | `ne2k` | ISA16 | network/net_ne2000.c:2003 |
| 19 | Racal Interlan EtherBlaster | `pcnetracal` | ISA16 | network/net_pcnet.c:3245 |
| | **MCA** | | | |
| 20 | NetWorth EtherNext/MC | `ethernextmc` | MCA | network/net_ne2000.c:2031 |
| 21 | Western Digital WD8003E/A | `wd8003ea` | MCA | network/net_wd8003.c:1164 |
| 22 | Western Digital WD8003ET/A | `wd8003eta` | MCA | network/net_wd8003.c:1150 |
| 23 | Western Digital WD8013EP/A | `wd8013epa` | MCA | network/net_wd8003.c:1178 |
| | **VLB** | | | |
| 24 | AMD PCnet-32 | `pcnetvlb` | VLB | network/net_pcnet.c:3263 |
| | **PCI** | | | |
| 25 | AMD PCnet-FAST III | `pcnetfast` | PCI | network/net_pcnet.c:3305 |
| 26 | AMD PCnet-PCI II | `pcnetpci` | PCI | network/net_pcnet.c:3291 |
| 27 | DECchip 21040 "Tulip" | `dec_21040_tulip` | PCI | network/net_tulip.c:1791 |
| 28 | DECchip 21140 "Tulip FasterNet" | `dec_21140_tulip_migrate` | PCI | network/net_tulip.c:1776 |
| 29 | DECchip 21143 "Tulip" | `dec_21143_tulip` | PCI | network/net_tulip.c:1761 |
| 30 | Realtek RTL8029AS | `ne2kpci` | PCI | network/net_ne2000.c:2073 |
| 31 | Realtek RTL8139C+ | `rtl8139c+` | PCI | network/net_rtl8139.c:3329 |
| 32 | SMC 83C170 "EPIC/100" | `smc_epic100` | PCI | network/net_smc_epic100.c:1297 |

(Hayes 모뎀은 COM, PLIP 은 LPT 에 붙는 «네트워크 카드» 로 이 목록에 있다.)

---

## 6. Ports

화면: `qt/qt_settingsports.ui` (탭 Parallel ports / Serial ports) · 코드: `qt/qt_settingsports.cpp` ·
cfg 섹션 `[Ports (COM & LPT)]` (`save_ports()` config.c:3476-3550).

| 탭 | 필드 | 종류 | cfg 키 | 근거 |
|---|---|---|---|---|
| Parallel | Internal LPT ECP DMA | 드롭다운 (기계가 점퍼를 가질 때만 켜짐; 값 이름 None/Disabled/0/1/2/3/5/6/7) | `jumpered_internal_ecp_dma` | ui:57 · cpp:159-200 · machine/machine_table.c:23213 · config.c:3488 |
| Parallel | LPT1 ~ LPT4: 체크 + 장치 드롭다운 + Configure | 체크·드롭다운 ×4 | `lptN_enabled`, `lptN_device` | ui:72-173 · config.c:3507-3520 |
| Serial | COM1 ~ COM4: 체크 + 장치 드롭다운 + Configure | 체크·드롭다운 ×4 | `serialN_enabled`, `serialN_device` | ui:210-311 · config.c:3492-3505 |

LPT 드롭다운 = `char_devices[]` 중 `DEVICE_LPT` 플래그 (cpp:226), COM 드롭다운 = `DEVICE_COM`
플래그 (cpp:282).  COM 마우스·모뎀은 여기가 아니라 Input/Network 페이지에서 고른다.

### 6.1 COM/LPT 장치 목록 (char_devices[] = char/char.c:50-80)

| # | 표시 이름 | internal_name | 대상 | 정의 |
|---|---|---|---|---|
| 1 | None | `none` | COM LPT HOTPLUG | char/char.c:34 |
| 2 | Disney Sound Source | `dss` | LPT HOTPLUG_IN | sound/snd_lpt_dss.c:217 |
| 3 | LPT DAC / Covox Speech Thing | `lpt_dac` | LPT HOTPLUG_IN | sound/snd_lpt_dac.c:269 |
| 4 | Stereo LPT DAC | `lpt_dac_stereo` | LPT HOTPLUG_IN | sound/snd_lpt_dac.c:283 |
| 5 | FTL Sound Adapter | `lpt_dac_ftl` | LPT HOTPLUG_IN | sound/snd_lpt_dac.c:297 |
| 6 | SiliconSoft SoundJr | `lpt_dac_soundjr` | LPT HOTPLUG_IN | sound/snd_lpt_dac.c:311 |
| 7 | AdLib-on-LPT (adlipt/OPL2LPT) | `lpt_adlipt` | LPT HOTPLUG_IN | sound/snd_lpt_adlipt.c:214 |
| 8 | AdLib-on-LPT (OPL3LPT) | `lpt_opl3` | LPT HOTPLUG_IN | sound/snd_lpt_adlipt.c:228 |
| 9 | Creative Music System-on-LPT (CMSLPT) | `lpt_cms` | LPT HOTPLUG_IN | sound/snd_lpt_cms.c:179 |
| 10 | Tandy-on-LPT (TNDLPT) | `lpt_tndlpt` | LPT HOTPLUG_IN | sound/snd_lpt_tndlpt.c:155 |
| 11 | Generic Text Printer | `text_prt` | LPT HOTPLUG | printer/prt_text.c:527 |
| 12 | Generic ESC/P 2 Dot-Matrix Printer | `dot_matrix` | LPT HOTPLUG | printer/prt_escp.c:2330 |
| 13 | Generic PostScript Printer | `postscript` | LPT HOTPLUG | printer/prt_ps.c:674 |
| 14 | Generic PCL Printer | `pcl` | LPT HOTPLUG | printer/prt_ps.c:688 |
| 15 | Protection Dongle for Savage Quest | `dongle_savquest` | LPT HOTPLUG | device/hasp.c:335 |
| 16 | Named Pipe (LPT) | `pipe` | LPT HOTPLUG | char/char_pipe.c:557 |
| 17 | File (LPT) | `file` | LPT HOTPLUG | char/char_file.c:303 |
| 18 | Loopback Plug (LPT) | `loopback` | LPT HOTPLUG | char/char_loopback.c:255 |
| 19 | Serial Passthrough (COM) | `serial_passthrough` | COM HOTPLUG | char/char_serial.c:803 |
| 20 | Named Pipe (COM) | `pipe` | COM HOTPLUG | char/char_pipe.c:543 |
| 21 | File (COM) | `file` | COM HOTPLUG | char/char_file.c:250 |
| 22 | Virtual Console (COM) | `stdio` | COM HOTPLUG | char/char_stdio.c:548 |
| 23 | Loopback Plug (COM) | `loopback` | COM HOTPLUG | char/char_loopback.c:224 |

---

## 7. Storage controllers

화면: `qt/qt_settingsstoragecontrollers.ui` (탭 General / SCSI controllers) · cfg 섹션
`[Storage controllers]` (`save_storage_controllers()` config.c:3620-3763).

| 탭 | 필드 | 종류 | cfg 키 | 근거 |
|---|---|---|---|---|
| General | Floppy disk controller (+ Configure) | 드롭다운 | `fdc` | ui:70 · config.c:3642 |
| General | CD-ROM controller (+ Configure) | 드롭다운 (Mitsumi/MKE 독자 인터페이스 카드) | `cdrom_interface` | ui:97 · config.c:3682 |
| General | Hard disk controllers: Controller 1 ~ 4 (+ Configure) | 드롭다운 ×4 | `hdc_1` ~ `hdc_4` | ui:134-215 · config.c:3647-3660 |
| General | Cassette | 체크 | `cassette_enabled` (+ `cassette_file/mode/position/srate/append/pcm`) | ui:238 · config.c:3688-3726 |
| SCSI controllers | Controller 1 ~ 4 (+ Configure) | 드롭다운 ×4 | `scsicard_1` ~ `scsicard_4` | ui:280-361 · config.c:3629-3637 |
| (화면 없음) | PCjr 카트리지 2 | — | `cartridge_01_fn`, `cartridge_02_fn` | config.c:3729-3749 |

### 7.1 HDC 목록 (controllers[] = disk/hdc.c:55-109)

| # | 표시 이름 | internal_name | 버스 | 정의 |
|---|---|---|---|---|
| 1 | None | `none` |  | device.c:1171 |
| 2 | Internal | `internal` |  | device.c:1185 |
| | **ISA** | | | |
| 3 | Acculogic sIDE-1/16 (IDE) | `xtide_acculogic` | ISA | disk/hdc_xtide.c:751 |
| 4 | DTC 5150X (MFM) | `st506_xt_dtc5150x` | ISA | disk/hdc_st506_xt.c:2334 |
| 5 | IBM PC Fixed Disk Adapter (MFM) | `st506_xt` | ISA | disk/hdc_st506_xt.c:2306 |
| 6 | PC/XT XTIDE | `xtide` | ISA | disk/hdc_xtide.c:709 |
| 7 | jr-IDE | `jride` | Sidecar | disk/hdc_xtide.c:793 |
| 8 | ST-11M (MFM) | `st506_xt_st11_m` | ISA | disk/hdc_st506_xt.c:2348 |
| 9 | ST-11R (RLL) | `st506_xt_st11_r` | ISA | disk/hdc_st506_xt.c:2362 |
| 10 | ST-50X (XTA) | `xta_st50x` | ISA | disk/hdc_xta.c:1501 |
| 11 | Victor V86P Fixed Disk Adapter (RLL) | `st506_xt_victor_v86p` | ISA | disk/hdc_st506_xt.c:2460 |
| 12 | WD1002A-27X (RLL) | `st506_xt_wd1002a_27x` | ISA | disk/hdc_st506_xt.c:2404 |
| 13 | WD1002A-WX1 (MFM) | `st506_xt_wd1002a_wx1` | ISA | disk/hdc_st506_xt.c:2376 |
| 14 | WD1004-27X (RLL) | `st506_xt_wd1004_27x` | ISA | disk/hdc_st506_xt.c:2432 |
| 15 | WD1004a-27X (RLL) | `st506_xt_wd1004a_27x` | ISA | disk/hdc_st506_xt.c:2446 |
| 16 | WD1004A-WX1 (MFM) | `st506_xt_wd1004a_wx1` | ISA | disk/hdc_st506_xt.c:2418 |
| 17 | WDXT-150 (XTA) | `xta_wdxt150` | ISA | disk/hdc_xta.c:1459 |
| 18 | WDXT-GEN (MFM) | `st506_xt_gen` | ISA | disk/hdc_st506_xt.c:2320 |
| | **ISA16** | | | |
| 19 | ISA PC/AT IDE Controller | `ide_isa` | ISA16 | disk/hdc_ide.c:3589 |
| 20 | ISA PC/AT IDE Controller (Dual-Channel) | `ide_isa_2ch` | ISA16 | disk/hdc_ide.c:3617 |
| 21 | PC/AT XTIDE (Primary Only) | `xtide_at_1ch` | ISA16 | disk/hdc_xtide.c:723 |
| 22 | PC/AT XTIDE | `xtide_at` | ISA16 | disk/hdc_xtide.c:737 |
| 23 | PS/2 AT XTIDE (1.1.5) (Primary Only) | `xtide_at_ps2_1ch` | ISA16 | disk/hdc_xtide.c:765 |
| 24 | PS/2 AT XTIDE (1.1.5) | `xtide_at_ps2` | ISA16 | disk/hdc_xtide.c:779 |
| 25 | Tertiary IDE Controller | `ide_ter` | ISA16 | disk/hdc_ide.c:3785 |
| 26 | Quaternary IDE Controller | `ide_qua` | ISA16 | disk/hdc_ide.c:3813 |
| 27 | WD1003-WAH (MFM/RLL) | `st506_at` | ISA16 | disk/hdc_st506_at.c:812 |
| 28 | WD1007V-SE1 (ESDI) | `esdi_at` | ISA16 | disk/hdc_esdi_at.c:992 |
| | **MCA** | | | |
| 29 | IBM ESDI Fixed Disk Adapter | `esdi_mca` | MCA | disk/hdc_esdi_mca.c:1450 |
| 30 | IBM ST506 Fixed Disk Adapter | `st506_mca` | MCA | disk/hdc_st506_mca.c:1704 |
| 31 | IBM Integrated Fixed Disk | `esdi_integrated_mca` | MCA | disk/hdc_esdi_mca.c:1498 |
| 32 | MCA McIDE Controller | `ide_mcide` | MCA | disk/hdc_ide.c:3715 |
| | **VLB** | | | |
|  | `#if 0` | | | |
| 33 | ALi M5213 | `ali5213` |  | disk/hdc_ide_ali5213.c:253 |
|  | `#endif` | | | |
| 34 | CMD PCI-0640B VLB | `ide_cmd640_vlb` | VLB | disk/hdc_ide_cmd640.c:559 |
| 35 | VLB IDE Controller | `ide_vlb` | VLB | disk/hdc_ide.c:3631 |
| 36 | VLB IDE Controller (Dual-Channel) | `ide_vlb_2ch` | VLB | disk/hdc_ide.c:3659 |
| 37 | OPTi 82C611/82C611A VLB | `ide_opti611_vlb` | VLB | disk/hdc_ide_opti611.c:335 |
| | **PCI** | | | |
| 38 | CMD PCI-0640B PCI | `ide_cmd640_pci` | PCI | disk/hdc_ide_cmd640.c:643 |
| 39 | CMD PCI-0646 (Tertiary and Quaternary) | `ide_cmd646_ter_qua` | PCI | disk/hdc_ide_cmd646.c:852 |
| 40 | CMD PCI-0648 (Tertiary and Quaternary) | `ide_cmd648_ter_qua` | PCI | disk/hdc_ide_cmd646.c:866 |
| 41 | CMD PCI-0649 (Tertiary and Quaternary) | `ide_cmd649_ter_qua` | PCI | disk/hdc_ide_cmd646.c:894 |
| 42 | PCI IDE Controller | `ide_pci` | PCI | disk/hdc_ide.c:3673 |
| 43 | PCI IDE Controller (Dual-Channel) | `ide_pci_2ch` | PCI | disk/hdc_ide.c:3701 |

### 7.2 SCSI 컨트롤러 목록 (scsi_cards[] = scsi/scsi.c:53-103)

| # | 표시 이름 | internal_name | 버스 | 정의 |
|---|---|---|---|---|
| 1 | None | `none` |  | device.c:1171 |
| | **ISA** | | | |
| 2 | Longshine LCS-6821N | `lcs6821n` | ISA | scsi/scsi_ncr53c400.c:1064 |
| 3 | Rancho RT1000B | `rt1000b` | ISA | scsi/scsi_ncr53c400.c:1078 |
| 4 | Trantor T128 | `t128` | ISA | scsi/scsi_t128.c:604 |
| 5 | Trantor T130B | `t130b` | ISA | scsi/scsi_ncr53c400.c:1106 |
| | **ISA/Sidecar** | | | |
| 6 | Corel LS2000 | `ls2000` | ISA Sidecar | scsi/scsi_ncr53c400.c:1120 |
| | **ISA16** | | | |
| 7 | Adaptec AHA-154xA | `aha154xa` | ISA16 | scsi/scsi_aha154x.c:1676 |
| 8 | Adaptec AHA-154xB | `aha154xb` | ISA16 | scsi/scsi_aha154x.c:1690 |
| 9 | Adaptec AHA-154xC | `aha154xc` | ISA16 | scsi/scsi_aha154x.c:1704 |
| 10 | Adaptec AHA-154xCF | `aha154xcf` | ISA16 | scsi/scsi_aha154x.c:1718 |
| 11 | Adaptec AHA-154xCP | `aha154xcp` | ISA16 | scsi/scsi_aha154x.c:1732 |
| 12 | BusLogic BT-542B ISA | `bt542b` | ISA16 | scsi/scsi_buslogic.c:1909 |
| 13 | BusLogic BT-542BH ISA | `bt542bh` | ISA16 | scsi/scsi_buslogic.c:1937 |
| 14 | BusLogic BT-545S ISA | `bt545s` | ISA16 | scsi/scsi_buslogic.c:1923 |
| 15 | BusLogic BT-545C ISA | `bt545c` | ISA16 | scsi/scsi_buslogic.c:1951 |
| | **MCA** | | | |
| 16 | Adaptec AHA-1640 | `aha1640` | MCA | scsi/scsi_aha154x.c:1746 |
| 17 | BusLogic BT-640A MCA | `bt640a` | MCA | scsi/scsi_buslogic.c:1965 |
| 18 | IBM PS/2 SCSI Adapter (Spock) | `spock` | MCA | scsi/scsi_spock.c:1289 |
| 19 | IBM PS/2 SCSI Adapter (Tribble) | `tribble` | MCA | scsi/scsi_spock.c:1303 |
| 20 | NCR 53c90a MCA | `ncr53c90a` | MCA | scsi/scsi_pcscsi.c:2720 |
| 21 | Rancho RT1000B-MC | `rt1000mc` | MCA | scsi/scsi_ncr53c400.c:1092 |
| 22 | Trantor T228 | `t228` | MCA | scsi/scsi_t128.c:618 |
| | **VLB** | | | |
| 23 | BusLogic BT-445S VLB | `bt445s` | VLB | scsi/scsi_buslogic.c:1979 |
| 24 | BusLogic BT-445C VLB | `bt445c` | VLB | scsi/scsi_buslogic.c:1993 |
| | **PCI** | | | |
| 25 | AMD 53c974 PCI | `am53c974` | PCI | scsi/scsi_pcscsi.c:2692 |
| 26 | AMD 53c974A PCI | `am53c974a` | PCI | scsi/scsi_pcscsi.c:2706 |
| 27 | BusLogic BT-958D PCI | `bt958d` | PCI | scsi/scsi_buslogic.c:2007 |
| 28 | NCR 53c810 | `ncr53c810` | PCI | scsi/scsi_ncr53c8xx.c:2683 |
| 29 | NCR 53c815 | `ncr53c815` | PCI | scsi/scsi_ncr53c8xx.c:2711 |
| 30 | NCR 53c820 | `ncr53c820` | PCI | scsi/scsi_ncr53c8xx.c:2725 |
| 31 | NCR 53c825A | `ncr53c825a` | PCI | scsi/scsi_ncr53c8xx.c:2739 |
| 32 | NCR 53c860 | `ncr53c860` | PCI | scsi/scsi_ncr53c8xx.c:2753 |
| 33 | NCR 53c875 | `ncr53c875` | PCI | scsi/scsi_ncr53c8xx.c:2767 |
| 34 | QLogic ISP1020A | `isp1020a` | PCI | scsi/scsi_ql1xxx.c:4686 |
| 35 | QLogic ISP1040B | `qla1040b` | PCI | scsi/scsi_ql1xxx.c:4700 |
| 36 | QLogic ISP1080 | `qla1080` | PCI | scsi/scsi_ql1xxx.c:4714 |
| 37 | QLogic ISP1240 | `qla1240` | PCI | scsi/scsi_ql1xxx.c:4728 |
| 38 | QLogic ISP1280 | `qla1280` | PCI | scsi/scsi_ql1xxx.c:4742 |
| 39 | QLogic ISP12160A | `qla12160a` | PCI | scsi/scsi_ql1xxx.c:4756 |
| 40 | Tekram DC-390 PCI | `dc390` | PCI | scsi/scsi_pcscsi.c:2678 |

### 7.3 FDC 목록 (fdc_cards[] = floppy/fdc.c:106-128)

| # | 표시 이름 | internal_name | 버스 | 정의 |
|---|---|---|---|---|
| 1 | None | `none` |  | device.c:1171 |
| 2 | Internal | `internal` |  | device.c:1185 |
| 3 | Magitronic B215 | `b215` | ISA | floppy/fdc_magitronic.c:129 |
| 4 | DTK PII-151B (MiniMicro) FDC | `dtk_pii151b` | ISA | floppy/fdc_pii15xb.c:145 |
| 5 | DTK PII-158B (MiniMicro4) FDC | `dtk_pii158b` | ISA | floppy/fdc_pii15xb.c:159 |
| 6 | Micro Solutions CompatiCard I | `compaticard_i` | ISA | floppy/fdc_compaticard.c:327 |
| 7 | Micro Solutions CompatiCard II | `compaticard_ii` | ISA | floppy/fdc_compaticard.c:341 |
|  | `#if 0` | | | |
| 8 | Micro Solutions CompatiCard IV | `compaticard_iv` | ISA | floppy/fdc_compaticard.c:355 |
|  | `#endif` | | | |
| 9 | Monster FDC | `monster_fdc` | ISA | floppy/fdc_monster.c:213 |
| 10 | PC/AT FDC | `fdc_at` | ISA | floppy/fdc.c:2836 |
| 11 | PC/AT FDC (NSC DP8473) | `fdc_at_nsc_dp8473` | ISA | floppy/fdc.c:2990 |
| 12 | PC/AT FDC (NSC PC8730x) | `fdc_at_nsc` | ISA | floppy/fdc.c:2962 |
| 13 | PC/AT FDC (SM(s)C FDC37Cxxx) | `fdc_at_smc` | ISA | floppy/fdc.c:2920 |
| 14 | PC/AT FDC (Winbond W83x77F) | `fdc_at_winbond` | ISA | floppy/fdc.c:2948 |
| 15 | PC/XT FDC | `fdc_xt` | ISA | floppy/fdc.c:2696 |
| 16 | PC/XT FDC (UMC UM8398) | `fdc_xt_umc_um8398` | ISA | floppy/fdc.c:2794 |

### 7.4 CD-ROM 컨트롤러 목록 (controllers[] = cdrom/cdrom.c:119-129)

| # | 표시 이름 | internal_name | 버스 | 정의 |
|---|---|---|---|---|
| 1 | None | `none` |  | cdrom/cdrom.c:103 |
|  | `#ifdef USE_CDROM_MITSUMI` | | | |
| 2 | Mitsumi interface | `mcd` | ISA16 | cdrom/cdrom_mitsumi.c:524 |
|  | `#endif` | | | |
| 3 | MKE/Panasonic interface | `mkecd_normal` | ISA | cdrom/cdrom_mke.c:1064 |
| 4 | MKE/Panasonic interface (Creative) | `mkecd` | ISA | cdrom/cdrom_mke.c:1050 |

(ATAPI/SCSI CD-ROM 은 이 컨트롤러가 아니라 HDC·SCSI 컨트롤러에 붙는다 — §9.)

---

## 8. Hard disks

화면: `qt/qt_settingsharddisks.ui` (표 + 아래 필드) · cfg 섹션 `[Hard disks]`
(`save_hard_disks()` config.c:3856-).  디스크 `NN` = 01–88.

| 필드 | 선택지 | cfg 키 | 근거 |
|---|---|---|---|
| Bus | ST-506/ST-412 (MFM/RLL) / XTA / ESDI / IDE / ATAPI / SCSI | `hdd_NN_parameters` = «spt, hpc, tracks, wp, 버스» | ui:63 · qt/qt_harddrive_common.cpp:31-49 · config.c:3864-3871 |
| Channel | MFM/XTA/ESDI 0:0–0:1 (2) · IDE/ATAPI 0:0–3:1 (8) · SCSI 0:00–8:15 (9 버스 × 16 ID) | `hdd_NN_mfm_channel` / `_xta_channel` / `_esdi_channel` / `_ide_channel` / `_scsi_location` | ui:83 · qt/qt_harddrive_common.cpp:128-196 · config.c:3874-3904 |
| Model | 성능 프리셋 155 종 (아래) | `hdd_NN_speed` | ui:103 · disk/hdd.c:420-579 · config.c:3938 |
| Audio | None + 프로파일 (`hdd_audio_profiles.cfg` 에서 읽음; 회전수가 맞는 것만) | `hdd_NN_audio` | ui:123 · qt/qt_settingsharddisks.cpp:349-360 · disk/hdd_audio.c:125-160 · config.c:3947 |
| New… / Existing… / Remove | 이미지 형식: Raw (.img) / HDI / HDX / 고정 VHD / 동적 VHD / 차분 VHD; VHD 블록 크기 Large(2 MB)/Small(512 KB); 크기 = CHS 표 + Custom… + Custom (large)…; 최대 127 GB; 호스트 블록 장치(raw) 가능 | `hdd_NN_fn`, `hdd_NN_vhd_blocksize`, `hdd_NN_vhd_parent`, `hdd_NN_raw_device` | ui:141-155 · qt/qt_harddiskdialog.cpp:59-85, 341-396 · config.c:3913-3935 |

HDD 오디오 프로파일 목록은 소스가 아니라 자산 파일(`hdd_audio_profiles.cfg`)에 있고, 그 파일은
이 트리에 없다 — 목록 **확인 안 함**.

### 8.1 하드디스크 모델 프리셋 (hdd_speed_presets[] = disk/hdd.c:420-579, 155 종)

이름 앞 [대괄호] 로 묶여 있다.  각 항목은 회전수·존·평균 SPT·헤드·탐색 시간·캐시 세그먼트·
multiple 최대값을 갖는다.

- **[Generic]** (10): RAM Disk (max. speed) (`ramdisk`) · 1983 MFM (3600 RPM) (`mfm_3600rpm`) · 1983 RLL (3600 RPM) (`rll_3600rpm`) · 1989 (3500 RPM) (`1989_3500rpm`) · 1992 (3600 RPM) (`1992_3600rpm`) · 1994 (4500 RPM) (`1994_4500rpm`) · 1996 (5400 RPM) (`1996_5400rpm`) · 1997 (5400 RPM) (`1997_5400rpm`) · 1998 (5400 RPM) (`1998_5400rpm`) · 2000 (7200 RPM) (`2000_7200rpm`)
- **[MFM]** (7): Seagate ST-225 (20 MB) (`ST225`) · Seagate ST-251 (40 MB) (`ST251`) · Seagate ST-4038 (32 MB) (`ST4038`) · Seagate ST-4051 (43 MB) (`ST4051`) · Miniscribe 8425 (21 MB) (`MNS8425`) · Miniscribe 8438 (32 MB) (`MNS8438`) · Western Digital WD93028-X (20 MB) (`WD93028X`)
- **[RLL]** (2): Seagate ST-238R (32 MB) (`ST238R`) · Seagate ST-253R (63 MB) (`ST253R`)
- **[PIO IDE]** (1): IBM WDA-L42 (`WDAL42`)
- **[PIO-2]** (1): IBM DSAA-3270 (`DSAA3270`)
- **[ATA-1]** (20): Conner CP3024 (`CP3024`) · Conner CP3044 (`CP3044`) · Conner CP3104 (`CP3104`) · Conner CFS420A (`CFS420A`) · HP Kittyhawk (`C3014A`) · IBM H3256-A3 (`H3256A3`) · IBM H3342-A4 (`H3342A4`) · Kalok KL343 (`KL343`) · Kalok KL3100 (`KL3100`) · Maxtor 7060AT (`7060AT`) · Maxtor 7131AT (`7131AT`) · Maxtor 7213AT (`7213AT`) · Maxtor 7245AT (`7245AT`) · Quantum ProDrive LPS 105 (`LPS105AT`) · Quantum ProDrive LPS 120AT (`GM12A012`) · Seagate ST3243A (`ST3243A`) · Western Digital Caviar 140 (`AC140`) · Western Digital Caviar 280 (`AC280`) · Western Digital Caviar 1210 (`AC1210`) · Western Digital Caviar 2120 (`AC2120`)
- **[ATA-2]** (33): IBM DBOA-2720 (`DBOA2720`) · IBM DeskStar 4 (DCAA-32880) (`DCAA32880`) · IBM DeskStar 4 (DCAA-33610) (`DCAA33610`) · IBM DeskStar 4 (DCAA-34330) (`DCAA34330`) · Maxtor 7540AV (`7540AV`) · Maxtor 7546AT (`7546AT`) · Maxtor 7850AV (`7850AV`) · Maxtor 71336AP (`71336AP`) · Quantum Bigfoot 1.2AT (`BF12A011`) · Quantum Bigfoot (CY4320A) (`CY4320A`) · Quantum Fireball 640AT (`FB64A341`) · Quantum Fireball TM1080AT (`TM10A462`) · Quantum Fireball TM1.2AT (`TM12A012`) · Samsung PLS-31274A (`PLS31274A`) · Samsung Winner-1 (`WNR31601A`) · Seagate Medalist (ST3780A) (`ST3780A`) · Seagate Medalist (ST31220A) (`ST31220A`) · Seagate Medalist 210xe (`ST3250A`) · Seagate Medalist 275xe (`ST3295A`) · Seagate Medalist 545xe (`ST3660A`) · Seagate Medalist 640xe (`ST3630A`) · Seagate Medalist 850xe (`ST3850A`) · Seagate Medalist 1270SL (`ST51270A`) · Seagate Medalist 3240 (`ST33240A`) · Toshiba MK2101MAN (HDD2616) (`HDD2616`) · Western Digital Caviar 2540 (`AC2540`) · Western Digital Caviar 2850 (`AC2850`) · Western Digital Caviar 11000 (`AC11000`) · Western Digital Caviar 21200 (`AC21200`) · Western Digital Caviar 21600 (`AC21600`) · Western Digital Caviar 22000 (`AC22000`) · Western Digital Caviar 22100 (`AC22100`) · Western Digital Caviar 31200 (`AC31200`)
- **[ATA-3]** (14): Conner CFS1275A (`CFS1275A`) · Fujitsu MPA3017AT (`MPA3017AT`) · Fujitsu MPA3026AT (`MPA3026AT`) · Fujitsu MPA3035AT (`MPA3035AT`) · Fujitsu MPA3043AT (`MPA3043AT`) · Fujitsu MPA3052AT (`MPA3052AT`) · Samsung Voyager 6 (`SV0844A`) · Samsung Winner 5X (`WU33205A`) · Seagate Medalist 636 (`ST3636A`) · Seagate Medalist 1082 (`ST31082A`) · Seagate Medalist 1276 (`ST31276A`) · Seagate Medalist 1720 (`ST31720A`) · Seagate Medalist 2132 (`ST32132A`) · Western Digital Caviar 21700 (`AC21700`)
- **[ATA-4]** (39): Fujitsu MPB3021AT (`MPB3021AT`) · Fujitsu MPD3043AT (`MPD3043AT`) · Fujitsu MPD3064AT (`MPD3064AT`) · Fujitsu MPD3084AT (`MPD3084AT`) · Fujitsu MPE3064AT (`MPE3064AT`) · Maxtor DiamondMax 2160 (`86480D6`) · Maxtor DiamondMax 2880 (`90432D3`) · Maxtor DiamondMax 3400 (`90644D3`) · Maxtor DiamondMax 4320 (90432D2) (`90432D2`) · Maxtor DiamondMax 4320 (90845D4) (`90845D4`) · Maxtor DiamondMax Plus 6800 (90683U2) (`90683U2`) · Maxtor DiamondMax Plus 6800 (91024U3) (`91024U3`) · Maxtor DiamondMax Plus 6800 (91366U4) (`91366U4`) · Maxtor DiamondMax Plus 6800 (92049U6) (`92049U6`) · Maxtor DiamondMax Plus 6800 (92732U8) (`92732U8`) · Quantum Bigfoot TX4.3AT (`TX043A011`) · Quantum Fireball ST3.2AT (`ST32A461`) · Quantum Fireball SE4.3A (`SE43A011`) · Quantum Fireball SE6.4A (`SE64A011`) · Quantum Fireball SE8.4A (`SE84A011`) · Quantum Fireball EL2.5AT (`EL25A011`) · Quantum Fireball EL5.1AT (`EL51A011`) · Quantum Fireball EL7.6AT (`EL76A011`) · Quantum Fireball EL10.2AT (`EL10A012`) · Quantum Fireball EX12.7A (`EX12A012`) · Quantum Fireball LCT-08 (LA04A011) (`LA04A011`) · Seagate Medalist 2122 (`ST32122A`) · Seagate Medalist 3321 (`ST33221A`) · Seagate Medalist 4321 (`ST34321A`) · Seagate Medalist 6531 (`ST36531A`) · Seagate Medalist 8420 (`ST38420A`) · Seagate Medalist 13030 (`ST313030A`) · Seagate Medalist 17240 (`ST317240A`) · Toshiba MK4006MAV (`MK4006MAV`) · Western Digital Caviar 14300 (`AC14300`) · Western Digital Caviar 23200 (`AC23200`) · Western Digital Caviar 26400 (`AC26400`) · Western Digital Caviar 33200 (`AC33200`) · Western Digital Caviar 35100 (`AC35100`)
- **[ATA-5]** (28): IBM Travelstar 6GN (`DARA206000`) · IBM Travelstar 9GN (`DARA209000`) · IBM/Hitachi Travelstar 12GN (`DARA212000`) · Maxtor DiamondMax VL 17 (`90871U2`) · Maxtor DiamondMax VL 20 (91021U2) (`91021U2`) · Maxtor DiamondMax VL 20 (91531U3) (`91531U3`) · Maxtor DiamondMax VL 20 (92041U4) (`92041U4`) · Quantum Fireball EX3.2A (`EX32A012`) · Quantum Fireball EX5.1A (`EX51A012`) · Quantum Fireball EX6.4A (`EX64A012`) · Quantum Fireball EX10.2A (`EX10A011`) · Quantum Fireball EX12.7A (`EX12A011`) · Quantum Fireball CR4.3A (`CR43A013`) · Quantum Fireball CR6.4A (`CR64A011`) · Quantum Fireball CR8.4A (`CR84A011`) · Quantum Fireball CR13.0A (`CR13A011`) · Samsung SpinPoint V6800 (SV0682D) (`SV0682D`) · Samsung SpinPoint V6800 (SV1023D) (`SV1023D`) · Samsung SpinPoint V6800 (SV1364D) (`SV1364D`) · Samsung SpinPoint V6800 (SV1705D) (`SV1705D`) · Samsung SpinPoint V6800 (SV2046D) (`SV2046D`) · Seagate U8 - 4.3gb (`ST34313A`) · Seagate U8 - 8.4gb (`ST38410A`) · Seagate U8 - 13gb (`ST313021A`) · Seagate U8 - 17.2gb (`ST317221A`) · Western Digital Caviar 102AA (`WD102AA`) · Western Digital Expert 135BA (`WD135BA`) · Western Digital Expert 200BA (`WD200BA`)

---

## 9. Floppy & CD-ROM drives

화면: `qt/qt_settingsfloppycdrom.ui` (탭 Floppy drives / CD-ROM drives) · cfg 섹션
`[Floppy and CD-ROM drives]` (`save_floppy_and_cdrom_drives()` config.c:3964-).

| 탭 | 필드 | 선택지 | cfg 키 | 근거 |
|---|---|---|---|---|
| Floppy | Type | 아래 13 종 | `fdd_NN_type` | ui:78 · config.c:3972 |
| Floppy | Turbo timings | 체크 | `fdd_NN_turbo` | ui:91 · config.c:3994 |
| Floppy | Check BPB | 체크 | `fdd_NN_check_bpb` | ui:98 · config.c:4000 |
| Floppy | Audio | None + 프로파일 (`assets/sounds/fdd/fdd_audio_profiles.cfg` — 트리에 없음, **확인 안 함**) | `fdd_NN_audio` | ui:112 · floppy/fdd_audio.c:252-260 · config.c:4014 |
| CD-ROM | Bus | Disabled / ATAPI / SCSI / (Mitsumi, `USE_CDROM_MITSUMI`) / Panasonic/MKE | `cdrom_NN_parameters` = «sound_on, 버스» | ui:173 · qt/qt_harddrive_common.cpp:52-80 · config.c:4063-4075 |
| CD-ROM | Channel | ATAPI 0:0–3:1 · SCSI 0:00–8:15 · MKE 0:0–1:3 | `cdrom_NN_ide_channel` / `_scsi_location` / `_mke_channel` | ui:193 · config.c:4077-4100 |
| CD-ROM | Speed | 1x–72x (72 개) — 형식이 속도를 정하면 잠김 | `cdrom_NN_speed` (기본 8) | ui:213 · qt/qt_settingsfloppycdrom.cpp:200-201, 437-443 · config.c:4050 |
| CD-ROM | Type | 아래 91 종 (버스에 맞는 것만) | `cdrom_NN_type` | ui:233 · config.c:4056 |
| CD-ROM | Use EDC/ECC emulation | 체크 (반대로 저장) | `cdrom_NN_no_check` | ui:246 · cpp:424 · config.c:4045 |
| (메뉴) | 이미지 경로·기록 | — | `cdrom_NN_image_path`, `cdrom_NN_image_history_MM`, `fdd_NN_fn`, `fdd_NN_writeprot`, `fdd_NN_image_history_MM` | config.c:3979-4007, 4105-4115 |

### 9.1 플로피 드라이브 형식 (drive_types[] = floppy/fdd.c:175-211, None 포함 13 종)

| 표시 이름 | internal_name |
|---|---|
| None | `none` |
| 5.25" 180k | `525_1dd` |
| 5.25" 360k | `525_2dd` |
| 5.25" 720k | `525_2qd` |
| 5.25" 1.2M | `525_2hd` |
| 5.25" 1.2M 300/360 RPM | `525_2hd_dualrpm` |
| 3.5" 360k | `35_1dd` |
| 3.5" 720k | `35_2dd` |
| 3.5" 1.44M | `35_2hd` |
| 3.5" 1.25M PC-98 | `35_2hd_nec` |
| 3.5" 1.44M 300/360 RPM | `35_2hd_3mode` |
| 3.5" 2.88M | `35_2ed` |
| 3.5" 2.88M 300/360 RPM | `35_2ed_dualrpm` |

(주석 처리된 «3.5" 1.25M» `35_2hd_2mode` 는 목록에 없다 — floppy/fdd.c:200-201.)

### 9.2 CD-ROM / DVD 드라이브 형식 (cdrom_drive_types[] = include/86box/cdrom.h:117-250)

`bus` = `BOTH`(ATAPI·SCSI 둘 다) / `IDE`(ATAPI) / `SCSI` / `MKE`.  «DVD» = `is_dvd`.
«가변» = 속도를 Speed 콤보로 고름 (speed -1).

| # | vendor | model | rev | internal_name | bus | 속도(x) | DVD | caddy | 줄 |
|---|---|---|---|---|---|---|---|---|---|
| 1 | EMU_NAME (86Box) | 86B_CD | CDV (=EMU_VERSION_EX) | `86cd` | BOTH | 가변(속도 콤보) |  |  | include/86box/cdrom.h:130 |
| 2 | EMU_NAME (86Box) | 86B_CD | 1.00 | `86cd100` | BOTH | 가변(속도 콤보) |  | 예 | include/86box/cdrom.h:133 |
| 3 | EMU_NAME (86Box) | 86B_DVD | 5.00 | `86dvd` | BOTH | 가변(속도 콤보) | 예 |  | include/86box/cdrom.h:135 |
| 4 | ASUS | CD-S500/A | 1.41 | `asus_500` | IDE | 50 |  |  | include/86box/cdrom.h:136 |
| 5 | ASUS | CD-S520/A4 | 1.32 | `asus_520` | IDE | 52 |  |  | include/86box/cdrom.h:137 |
| 6 | AZT | CDA46802I | 1.15 | `azt_cda` | IDE | 4 |  |  | include/86box/cdrom.h:138 |
| 7 | BTC | CD-ROM BCD36XH | U1.0 | `btc_36xh` | IDE | 36 |  |  | include/86box/cdrom.h:139 |
| 8 | GOLDSTAR | CRD-8160B | 3.14 | `goldstar` | IDE | 16 |  |  | include/86box/cdrom.h:140 |
| 9 | GOLDSTAR | CRD-8400B | 1.03 | `goldstar_8400b` | IDE | 40 |  |  | include/86box/cdrom.h:141 |
| 10 | GOLDSTAR | GCD-R560B | 1.00 | `goldstar_r560b` | IDE | 6 |  |  | include/86box/cdrom.h:143 |
| 11 | HITACHI | CDR-8130 | 0020 | `hitachi_r8130` | IDE | 16 |  |  | include/86box/cdrom.h:144 |
| 12 | HITACHI | CDR-8435 | 0010 | `hitachi_r8435` | IDE | 32 |  |  | include/86box/cdrom.h:145 |
| 13 | HITACHI | GD-7500 | A1   | `hitachi_7500` | IDE | 40 | 예 |  | include/86box/cdrom.h:146 |
| 14 | HL-DT-ST | CD-ROM GCR-8526B | 1.01 | `hldtst_8526b` | IDE | 52 |  |  | include/86box/cdrom.h:147 |
| 15 | HL-DT-ST | DVDRAM GSA-4160 | A302 | `hldtst_4160` | IDE | 40 | 예 |  | include/86box/cdrom.h:148 |
| 16 | KENWOOD | CD-ROM UCR-421 | 208E | `kenwood_421` | IDE | 72 |  |  | include/86box/cdrom.h:149 |
| 17 | LG | CD-ROM CRN-8245B | 1.30 | `lg_8245b` | IDE | 24 |  |  | include/86box/cdrom.h:154 |
| 18 | LG | CD-ROM CRD-8322B | 1.06 | `lg_8322b` | IDE | 32 |  |  | include/86box/cdrom.h:155 |
| 19 | LITE-ON | LTN48125S | 1S07 | `liteon_48125s` | IDE | 48 |  |  | include/86box/cdrom.h:157 |
| 20 | LITE-ON | LTN526D | YSR5 | `liteon_526d` | IDE | 52 |  |  | include/86box/cdrom.h:159 |
| 21 | MATSHITA | CD-ROM CR-581-B | 1.05 | `matshita_581` | IDE | 4 |  |  | include/86box/cdrom.h:161 |
| 22 | MATSHITA | CD-ROM CR-583 | 1.07 | `matshita_583` | IDE | 8 |  |  | include/86box/cdrom.h:162 |
| 23 | MATSHITA | CD-ROM CR-585 | Z18P | `matshita_585` | IDE | 24 |  |  | include/86box/cdrom.h:163 |
| 24 | MATSHITA | CD-ROM CR-587 | 7S13 | `matshita_587` | IDE | 24 |  |  | include/86box/cdrom.h:164 |
| 25 | MATSHITA | CD-ROM CR-588 | LS15 | `matshita_588` | IDE | 32 |  |  | include/86box/cdrom.h:165 |
| 26 | MATSHITA | CR-571 | 1.0e | `matshita_571` | IDE | 2 |  |  | include/86box/cdrom.h:166 |
| 27 | MATSHITA | CR-572 | 1.0j | `matshita_572` | IDE | 4 |  |  | include/86box/cdrom.h:167 |
| 28 | MITSUMI | CRMC-FX4820T | D02A | `mitsumi_4820t` | IDE | 48 |  |  | include/86box/cdrom.h:168 |
| 29 | MITSUMI | CRMC-FX810T4 | a01  | `mitsumi_810t4` | IDE | 8 |  |  | include/86box/cdrom.h:170 |
| 30 | NEC | CD-ROM DRIVE:260 | 1.00 | `nec_260_early` | IDE | 2 |  | 예 | include/86box/cdrom.h:171 |
| 31 | NEC | CD-ROM DRIVE:260 | 1.01 | `nec_260` | IDE | 4 |  | 예 | include/86box/cdrom.h:172 |
| 32 | NEC | CD-ROM DRIVE:273 | 4.20 | `nec_273` | IDE | 4 |  |  | include/86box/cdrom.h:173 |
| 33 | NEC | CD-ROM DRIVE:280 | 1.05 | `nec_280_early` | IDE | 6 |  | 예 | include/86box/cdrom.h:174 |
| 34 | NEC | CD-ROM DRIVE:280 | 3.08 | `nec_280` | IDE | 8 |  | 예 | include/86box/cdrom.h:175 |
| 35 | NEC | CDR-1300A | 1.05 | `nec_1300a` | IDE | 6 |  |  | include/86box/cdrom.h:176 |
| 36 | NEC | CDR-1900A | 1.00 | `nec_1900a` | IDE | 32 |  |  | include/86box/cdrom.h:177 |
| 37 | PHILIPS | CD-ROM PCA403CD | U31P | `philips_403` | IDE | 40 |  |  | include/86box/cdrom.h:178 |
| 38 | SONY | CD-ROM CDU76 | 1.0i | `sony_76` | IDE | 4 |  |  | include/86box/cdrom.h:179 |
| 39 | SONY | CD-ROM CDU311 | 3.0h | `sony_311` | IDE | 8 |  |  | include/86box/cdrom.h:180 |
| 40 | SONY | CD-ROM CDU611 | 2.2c | `sony_611` | IDE | 24 |  |  | include/86box/cdrom.h:181 |
| 41 | SONY | CD-ROM CDU5225 | NYS4 | `sony_5225` | IDE | 52 |  |  | include/86box/cdrom.h:182 |
| 42 | TEAC | CD-516E | 1.0G | `teac_516e` | IDE | 16 |  |  | include/86box/cdrom.h:183 |
| 43 | TEAC | CD-524EA | 3.0D | `teac_524ea` | IDE | 24 |  |  | include/86box/cdrom.h:184 |
| 44 | TEAC | CD-532E | 2.0A | `teac_532e` | IDE | 32 |  |  | include/86box/cdrom.h:185 |
| 45 | TOSHIBA | CD-ROM XM-5302TA | 0305 | `toshiba_5302ta` | IDE | 4 |  |  | include/86box/cdrom.h:186 |
| 46 | TOSHIBA | CD-ROM XM-5702B | TA70 | `toshiba_5702b` | IDE | 12 |  |  | include/86box/cdrom.h:187 |
| 47 | TOSHIBA | CD-ROM XM-6102B | WA70 | `toshiba_6102b` | IDE | 24 |  |  | include/86box/cdrom.h:188 |
| 48 | TOSHIBA | CD-ROM XM-6202B | 1512 | `toshiba_6202b` | IDE | 32 |  |  | include/86box/cdrom.h:189 |
| 49 | TOSHIBA | CD-ROM XM-6402B | 1008 | `toshiba_6402b` | IDE | 32 |  |  | include/86box/cdrom.h:190 |
| 50 | TOSHIBA | CD-ROM XM-6702B | 1007 | `toshiba_6720b` | IDE | 48 |  |  | include/86box/cdrom.h:191 |
| 51 | TOSHIBA | DVD-ROM SD-M1202 | 1020 | `toshiba_m1202` | IDE | 32 | 예 |  | include/86box/cdrom.h:192 |
| 52 | TOSHIBA | DVD-ROM SD-M1802 | 1051 | `toshiba_m1802` | IDE | 48 | 예 |  | include/86box/cdrom.h:193 |
| 53 | CHINON | CD-ROM CDS-431 | H42  | `chinon_431` | SCSI | 1 |  | 예 | include/86box/cdrom.h:194 |
| 54 | CHINON | CD-ROM CDX-435 | M62  | `chinon_435` | SCSI | 2 |  | 예 | include/86box/cdrom.h:195 |
| 55 | DEC | RRD42   (C) DEC | 4.5d | `dec_42` | SCSI | 1 |  |  | include/86box/cdrom.h:196 |
| 56 | DEC | RRD45   (C) DEC | 0436 | `dec_45` | SCSI | 4 |  |  | include/86box/cdrom.h:197 |
| 57 | MATSHITA | CD-ROM CR-501 | 1.0b | `matshita_501` | SCSI | 1 |  | 예 | include/86box/cdrom.h:198 |
| 58 | NEC | CD-ROM DRIVE:25 | 1.0a | `nec_25` | SCSI | 2 |  |  | include/86box/cdrom.h:199 |
| 59 | NEC | CD-ROM DRIVE:38 | 1.00 | `nec_38` | SCSI | 1 |  |  | include/86box/cdrom.h:200 |
| 60 | NEC | CD-ROM DRIVE:75 | 1.03 | `nec_75` | SCSI | 1 |  | 예 | include/86box/cdrom.h:202 |
| 61 | NEC | CD-ROM DRIVE:77 | 1.06 | `nec_77` | SCSI | 1 |  | 예 | include/86box/cdrom.h:203 |
| 62 | NEC | CD-ROM DRIVE:211 | 1.00 | `nec_211` | SCSI | 3 |  |  | include/86box/cdrom.h:204 |
| 63 | NEC | CD-ROM DRIVE:464 | 1.05 | `nec_464` | SCSI | 3 |  |  | include/86box/cdrom.h:206 |
| 64 | NEC | CD-ROM DRIVE:900 | 2.5a | `nec_900` | SCSI | 4 |  |  | include/86box/cdrom.h:207 |
| 65 | ShinaKen | CD-ROM DM-3x1S | 1.04 | `shinaken_3x1s` | SCSI | 3 |  |  | include/86box/cdrom.h:209 |
| 66 | SONY | CD-ROM CDU-541 | 1.0i | `sony_541` | SCSI | 1 |  | 예 | include/86box/cdrom.h:210 |
| 67 | SONY | CD-ROM CDU-561 | 1.8k | `sony_561` | SCSI | 2 |  | 예 | include/86box/cdrom.h:211 |
| 68 | SONY | CD-ROM CDU-76S | 1.00 | `sony_76s` | SCSI | 4 |  |  | include/86box/cdrom.h:212 |
| 69 | PHILIPS | CDD2600 | 1.07 | `philips_2600` | SCSI | 6 |  |  | include/86box/cdrom.h:213 |
| 70 | PIONEER | CD-ROM DRM-604X | 2403 | `pioneer_604x` | SCSI | 4 |  |  | include/86box/cdrom.h:215 |
| 71 | PLEXTOR | CD-ROM PX-12CS | 1.04 | `plextor_12cs` | SCSI | 12 |  | 예 | include/86box/cdrom.h:216 |
| 72 | PLEXTOR | CD-ROM PX-12TS | 1.01 | `plextor_12ts` | SCSI | 12 |  |  | include/86box/cdrom.h:217 |
| 73 | PLEXTOR | CD-ROM PX-32TS | 1.03 | `plextor_32ts` | SCSI | 32 |  |  | include/86box/cdrom.h:218 |
| 74 | PLEXTOR | CD-ROM PX-83CS | 1.01 | `plextor_83cs` | SCSI | 8 |  | 예 | include/86box/cdrom.h:219 |
| 75 | TEAC | CD 50 | 1.00 | `teac_50` | SCSI | 4 |  | 예 | include/86box/cdrom.h:221 |
| 76 | TEAC | CD-ROM R55S | 1.0R | `teac_55s` | SCSI | 4 |  |  | include/86box/cdrom.h:222 |
| 77 | TEXEL | CD-ROM DM-3024 | 1.00 | `texel_3024` | SCSI | 2 |  | 예 | include/86box/cdrom.h:224 |
| 78 | TEXEL | CD-ROM DM-3028 | 1.06 | `texel_3028` | SCSI | 3 |  | 예 | include/86box/cdrom.h:229 |
| 79 | TOSHIBA | CD-ROM DRIVE:XM | 3433 | `toshiba_xm` | SCSI | 2 |  |  | include/86box/cdrom.h:236 |
| 80 | TOSHIBA | CD-ROM XM-3201B | 3232 | `toshiba_3201b` | SCSI | 1 |  | 예 | include/86box/cdrom.h:237 |
| 81 | TOSHIBA | CD-ROM XM-3301TA | 0272 | `toshiba_3301ta` | SCSI | 2 |  |  | include/86box/cdrom.h:238 |
| 82 | TOSHIBA | CD-ROM XM-3701B | 0236 | `toshiba_3701b` | SCSI | 6 |  |  | include/86box/cdrom.h:239 |
| 83 | TOSHIBA | CD-ROM XM-5701TA | 3136 | `toshiba_5701a` | SCSI | 12 |  |  | include/86box/cdrom.h:240 |
| 84 | TOSHIBA | DVD-ROM SD-M1401 | 1008 | `toshiba_m1401` | SCSI | 40 | 예 |  | include/86box/cdrom.h:241 |
| 85 | MATSHITA | CR-562 | 0.75 | `cr562` | MKE | 2 |  |  | include/86box/cdrom.h:242 |
| 86 | MATSHITA | CR-562 | 0.76 | `cr562_076` | MKE | 2 |  |  | include/86box/cdrom.h:243 |
| 87 | MATSHITA | CR-562 | 0.80 | `cr562_080` | MKE | 2 |  |  | include/86box/cdrom.h:244 |
| 88 | MATSHITA | CR-562 | 081k | `cr562_081k` | MKE | 2 |  |  | include/86box/cdrom.h:245 |
| 89 | MATSHITA | CR-563 | 0.74 | `cr563` | MKE | 2 |  |  | include/86box/cdrom.h:246 |
| 90 | MATSHITA | CR-563 | 0.75 | `cr563_075` | MKE | 2 |  |  | include/86box/cdrom.h:247 |
| 91 | MATSHITA | CR-563 | 0.80 | `cr563_080` | MKE | 2 |  |  | include/86box/cdrom.h:248 |

열거형에는 `CDROM_BUS_HITACHI(3)` · `CDROM_BUS_LPT(6)` · `CDROM_BUS_USB(10)` 도 있으나
(include/86box/cdrom.h:97-106) 설정 화면의 Bus 목록에는 없다 (qt/qt_harddrive_common.cpp:52-80).

---

## 10. Other removable devices

화면: `qt/qt_settingsotherremovable.ui` (탭 MO drives / Removable disk drives / Tape drives) ·
cfg 섹션 `[Other removable devices]` (`save_other_removable_devices()` config.c:4125-).

| 탭 | Bus | Channel | Type | cfg 키 | 근거 |
|---|---|---|---|---|---|
| MO drives (4) | Disabled / ATAPI / SCSI | IDE/SCSI | 아래 22 종 | `mo_NN_parameters` («형식, 버스»), `mo_NN_ide_channel`, `mo_NN_scsi_location`, `mo_NN_writeprot`, `mo_NN_image_path` | ui:79-119 · qt/qt_harddrive_common.cpp:83-96 · config.c:4182-4222 |
| Removable disk drives (4) | Disabled / ATAPI / SCSI | IDE/SCSI | 아래 3 종 | `rdisk_NN_parameters`, `rdisk_NN_ide_channel`, `rdisk_NN_scsi_location`, `rdisk_NN_writeprot`, `rdisk_NN_image_path` | ui:180-220 · config.c:4133-4173 |
| Tape drives (4) | Disabled / ATAPI / SCSI | IDE/SCSI | 아래 2 종 | `tape_NN_parameters`, `tape_NN_ide_channel`, `tape_NN_scsi_location`, `tape_NN_writeprot`, `tape_NN_image_path` | ui:281-321 · config.c:4231-4271 |

- **이동식 디스크 형식** (`rdisk_drive_types[]` include/86box/rdisk.h:72-82): 86BOX REMOVABLE DISK
  5.00 · IOMEGA ZIP 100 E.08 · IOMEGA ZIP 250 42.S.  `#if 0` 안: ZIP 750, Imation SuperDisk
  120/240 ATAPI (rdisk.h:76-80).  열거형에 `RDISK_BUS_LPT(6)` · `RDISK_BUS_USB(10)` 가 있으나
  화면 Bus 목록에 없다 (rdisk.h:83-90).
- **MO 형식** (`mo_drive_types[]` include/86box/mo.h:59-82, 22 종): 86BOX MAGNETO OPTICAL ·
  FUJITSU M2512A / M2513-MCC3064SS / MCE3130SS / MCF3064SS / MCJ3230UB-S · HP S6300.65 / C1716C ·
  IBM 0632AAA / 0632CHC / 0632CHX / MD3125A / MD3125B / MTA-3127 / MTA-3230 · MATSHITA LF-3000 ·
  MOST RMD-5100 · RICOH RO-5031E · SONY SMO-C301 / SMO-C501 · TEAC OD-3000 · TOSHIBA OD-D300.
  열거형 `MO_BUS_LPT(6)` · `MO_BUS_USB(10)` 은 화면에 없음 (mo.h:85-91).
- **테이프 형식** (`tape_drive_types[]` include/86box/scsi_tape.h:53-57): 86BOX TAPE · ARCHIVE
  VIPER 150 21247.  매체 = QIC-150 / QIC-525 / QIC-1000 (scsi_tape.h:40-42).

---

## 11. Other peripherals

화면: `qt/qt_settingsotherperipherals.ui` (탭 General / ISA Memory Expansion / ISA ROM Cards) ·
cfg 섹션 `[Other peripherals]` (`save_other_peripherals()` config.c:3766-3818).

| 탭 | 필드 | 종류 | cfg 키 | 장치 | 근거 |
|---|---|---|---|---|---|
| General | ISA RTC (+ Configure) | 드롭다운 | `isartc_type` | 아래 표 | ui:71 · config.c:3814 |
| General | ISABugger device | 체크 | `bugger_enabled` | «ISA/PCI Bus Bugger» `bugger` device/bugger.c:348 | ui:95 · config.c:3774 |
| General | POST card | 체크 | `postcard_enabled` | «POST Card» `postcard` device/postcard.c:238 | ui:102 · config.c:3779 |
| General | 86Box Unit Tester (+ Configure) | 체크 | `unittester_enabled` | `unittester` device/unittester.c:671 (설정 `exit_enabled`) | ui:113 · config.c:3784 |
| General | Novell NetWare 2.x Key Card (+ Configure) | 체크 | `novell_keycard_enabled` | `novellkeycard` device/novell_cardkey.c:114 (설정 `serial_number`) | ui:140 · config.c:3789 |
| ISA Memory Expansion | Card 1 ~ 4 (+ Configure) | 드롭다운 ×4 | `isamem0_type` ~ `isamem3_type` | 아래 표 | ui:225-306 · config.c:3793-3800 |
| ISA ROM Cards | Card 1 ~ 4 (+ Configure) | 드롭다운 ×4 | `isarom0_type` ~ `isarom3_type` | 아래 표 | ui:384-465 · config.c:3803-3810 |

### 11.1 ISA RTC (boards[] = device/isartc.c:1046-1057)

| # | 표시 이름 | internal_name | 버스 | 정의 |
|---|---|---|---|---|
| 1 | None | `none` |  | device.c:1171 |
| 2 | Everex EV-170 Magic I/O | `ev170` | ISA | device/isartc.c:769 |
| 3 | DTK PII-147 Hexa I/O Plus | `pii147` | ISA | device/isartc.c:804 |
| 4 | Paradise Systems 5-PAK | `p5pak` | ISA | device/isartc.c:841 |
| 5 | AST SixPakPlus | `a6pak` | ISA | device/isartc.c:878 |
| 6 | AST MegaPlus II | `mplus2` | ISA | device/isartc.c:914 |
| 7 | Generic MM58167 RTC | `rtc_mm58167` | ISA Sidecar | device/isartc.c:1001 |

### 11.2 ISA 메모리 확장 (boards[] = device/isamem.c:2289-2327)

| # | 표시 이름 | internal_name | 버스 | 정의 |
|---|---|---|---|---|
| 1 | None | `none` |  | device.c:1171 |
| 2 | IBM PCjr 128KB Memory Expansion | `ibmpcjr_mem` | Sidecar | device/isamem.c:1152 |
| 3 | Generic PCjr Memory Expansion | `genericpcjr_mem` | Sidecar | device/isamem.c:1166 |
| 4 | jr-IDE | `jride_mem` | Sidecar | device/isamem.c:1180 |
| 5 | IBM PC/XT 32K Memory Expansion Option | `ibmxt_32k` | ISA | device/isamem.c:930 |
| 6 | IBM PC/XT 64K Memory Expansion Option | `ibmxt_64k` | ISA | device/isamem.c:980 |
| 7 | IBM PC/XT 64/256K Memory Expansion Option | `ibmxt` | ISA | device/isamem.c:1030 |
| 8 | Generic PC/XT Memory Expansion | `genericxt` | ISA | device/isamem.c:1138 |
| 9 | Microsoft RAMCard | `msramcard` | ISA | device/isamem.c:1230 |
| 10 | Microsoft SystemCard | `mssystemcard` | ISA | device/isamem.c:1280 |
| 11 | IBM PC/AT 128KB Memory Expansion Option | `ibmat_128k` | ISA | device/isamem.c:1294 |
| 12 | IBM PC/AT Memory Expansion | `ibmat` | ISA | device/isamem.c:1344 |
| 13 | Generic PC/AT Memory Expansion | `genericat` | ISA | device/isamem.c:1395 |
| 14 | Paradise Systems 5-PAK | `p5pak` | ISA | device/isamem.c:1445 |
| 15 | AST SixPakPlus | `a6pak` | ISA | device/isamem.c:1495 |
| 16 | Micro Mainframe EMS-5150(T) | `ems5150` | ISA | device/isamem.c:1548 |
| 17 | Everex EV-159 RAM 3000 Deluxe | `ev159` | ISA | device/isamem.c:1698 |
| 18 | Everex Maxi Magic EV-165A | `ev165a` | ISA | device/isamem.c:1798 |
| 19 | BocaRAM/XT | `brxt` | ISA | device/isamem.c:1865 |
|  | `#ifdef USE_ISAMEM_BRAT` | | | |
| 20 | BocaRAM/AT | `brat` | ISA | device/isamem.c:1978 |
|  | `#endif /* USE_ISAMEM_BRAT */` | | | |
|  | `#ifdef USE_ISAMEM_RAMPAGE` | | | |
| 21 | AST RAMpage/XT | `rampage` | ISA | device/isamem.c:2120 |
|  | `#endif /* USE_ISAMEM_RAMPAGE */` | | | |
|  | `#ifdef USE_ISAMEM_IAB` | | | |
| 22 | Intel AboveBoard | `iab` | ISA | device/isamem.c:2224 |
|  | `#endif /* USE_ISAMEM_IAB */` | | | |
| 23 | Lo-tech EMS Board | `lotechems` | ISA | device/isamem.c:2047 |
| 24 | AST MegaPlus II | `mplus2` | ISA | device/isamem.c:2273 |

### 11.3 ISA ROM 카드 (boards[] = device/isarom.c:639-648)

| # | 표시 이름 | internal_name | 버스 | 정의 |
|---|---|---|---|---|
| 1 | None | `none` |  | device.c:1171 |
| 2 | Generic ISA ROM Board | `isarom` | ISA | device/isarom.c:581 |
| 3 | Generic Dual ISA ROM Board | `isarom_dual` | ISA | device/isarom.c:595 |
| 4 | Generic Quad ISA ROM Board | `isarom_quad` | ISA | device/isarom.c:609 |
| 5 | Vision Systems LBA Enhancer | `lba_enhancer` | ISA | device/isarom.c:623 |

---

## 12. USB

**설정 화면에 USB 항목은 없다.**  11 개 페이지의 .ui 어디에도 USB 위젯이 없고
(`qt/qt_settings*.ui` 전수), cfg 에도 USB 키가 없다 (`config.c` save_* 전수).

소스에 있는 USB 관련 사실:

| 무엇 | 내용 | 근거 |
|---|---|---|
| USB 호스트 컨트롤러 장치 | `usb_device` «Universal Serial Bus» (`usb`, `DEVICE_PCI`, config 없음).  **UHCI I/O 레지스터 32 바이트와 OHCI MMIO 4 KB 레지스터 창만** 있다 — 레지스터 읽기/쓰기·리셋 처리뿐이고, 프레임/전송 디스크립터/타이머를 처리하는 코드가 이 파일에 없다 (timer/frame/transfer/descriptor 를 grep 하면 usb.c:293 의 TODO 주석 «The clear should be on a 10 ms timer» 한 줄뿐). 붙일 USB 장치(키보드·마우스·저장장치) 개념도 이 파일에 없다. | usb.c:1-444 · usb.c:432-444 · include/86box/usb.h:23-41 |
| 누가 붙이나 | 칩셋 사우스브리지 코드가 내부에서 `device_add(&usb_device)` — 사용자가 고르는 항목이 아니다: Intel PIIX3/4 (chipset/intel_piix.c:1585), VIA (chipset/via_pipc.c:1735-1737, 2 개), ALi M1543 (chipset/ali1543.c:1641), SiS 5571/5572/5582/5595 (chipset/sis_5572_usb.c:276-311 · sis_5571.c:168 · sis_5581.c:168 · sis_5591.c:176 · sis_5600.c:176 · sis_5571_old.c:750), STPC (chipset/stpc.c:937) | 각 줄 |
| 기계 플래그 | `MACHINE_USB 0x80000000` «sys has int USB» (include/86box/machine.h:119), `MACHINE_BUS_USB 0x00040000` (machine.h:46), `MACHINE_PIIX3/PIIX4` 매크로가 `MACHINE_USB` 를 포함 (machine.h:142-143).  기계 표 469 종 중 **124 종**이 이 플래그를 단다 (Socket 7 이후 대부분 — §1.1 표).  이 플래그를 읽는 설정 화면 코드는 없다 (`qt/` 에서 `MACHINE_USB` grep 0 건). | 각 줄 |
| 장치 버스 플래그 | `DEVICE_USB 0x40000` «requires the USB bus» 정의 · device.c:760 에서 검사.  이 플래그를 단 `device_t` 는 소스에 **없다** (grep 0 건). | include/86box/device.h:99 · device.c:760 |
| 드라이브 버스 열거형 | `CDROM_BUS_USB=10` · `RDISK_BUS_USB=10` · `MO_BUS_USB=10` · `HDD_BUS_USB=10` (include/86box/hdd.h:76) 정의만 있고 화면 Bus 목록에 없음 | include/86box/cdrom.h:106 · rdisk.h:89 · mo.h:90 · hdd.h:76 · qt/qt_harddrive_common.cpp |

정리: 86Box 의 USB = **칩셋 내장 USB 컨트롤러의 레지스터 껍데기**이며, 설정 가능한 USB 장치나
USB 옵션은 없다.

---

## 13. 모니터

| 무엇 | 있음/없음 | 내용 | 근거 |
|---|---|---|---|
| 모니터 «종류» 선택 (모델·주파수 범위) | **없음** | 화면에 모니터 모델 드롭다운이 없다.  있는 것은 «VGA screen type» (컬러/흑백/앰버/그린/화이트 표현) 과 흑백 변환식 뿐 | §2 표 · qt/qt_settingsdisplay.cpp:73-82 |
| **EDID / DDC (모니터 PnP)** | **있음** | Display → Monitor 탭 «Monitor EDID»: **Default** (86Box 내장 EDID, «Export…» 로 파일 저장) / **Custom…** (EDID 바이너리 파일 지정).  cfg `monitor_edid`, `monitor_edid_path` | qt/qt_settingsdisplay.ui:305-353 · cpp:163-166, 440-452 · config.c:3145-3152 |
| 내장 EDID 내용 | — | EDID 1.4, 제조사 «BOX», 아날로그 입력, 표시 이름 «86Box Monitor», 선호 모드 800×600@60 Hz 상세 타이밍, 표준 타이밍 1280×720 ~ 2048×1536 @60, established timings 전부, 범위 한계 수직 45–125 Hz · 수평 30–115 kHz · 최대 픽셀클럭 300 MHz | video/vid_ddc.c:131-200 (`ddc_create_default_edid`) |
| Custom EDID 처리 | — | 파일을 읽어 DDC 에 싣는다; 너무 크면 오류 문자열 `STRING_EDID_TOO_LARGE` | video/vid_ddc.c:233-290 |
| EDID 가 실제로 나가는 카드 | — | `ddc_init()` 을 부르는 카드만 (I²C GPIO 위 DDC): ATI Mach64 (video/vid_ati_mach64.c:5414), Matrox (vid_mga.c:6922), S3 ViRGE 계열 (vid_s3_virge.c:5863), S3 Trio/Vision 계열 `s3_init` (vid_s3.c:11624-11625), Bochs SVGA (vid_bochs_vbe.c:869), 3dfx Banshee/Voodoo3 (vid_voodoo_banshee.c:3524), C&T 69000 (vid_chips_69000.c:2856), Trident TGUI 9440 이상 (vid_tgui9440.c:4111-4113), Cirrus GD5434 이상 (vid_cl54xx.c:4940-4943) | 각 줄 |
| 다중 모니터 | **있음 (2)** | `MONITORS_NUM 2` — 주 카드 + «Video #2» 카드가 각자 모니터를 갖는다.  2 차 모니터 창 표시는 설정 대화상자가 아니라 메뉴 «Show non-primary monitors» (`show_second_monitors`) | include/86box/video.h:180 · qt/qt_mainwindow.cpp:495 · qt/qt_main.cpp:223-224 · config.c:3210 |
| 모니터별 cfg | — | `[Monitor #N]` 섹션에 창 좌표·최대화 (`window_coordinates`, `window_maximized`) | config.c:3045-3061 |
| Overscan · 흑백 대비 · 반전 | 있음 | §2 표 | — |

---

## 14. 대표 장치의 «장치별 설정»

각 장치의 «Configure» 버튼이 여는 `device_config_t` 배열.  형식: `` `이름` «설명» 종류 기본=값 :
선택지 `` (선택지는 `표시=값` 을 « ; » 로 구분; BIOS 선택은 `BIOS 이름 (internal)`).  종류:
SELECTION · HEX16(주소) · BINARY(체크) · SPINNER(숫자) · FNAME(파일) · BIOS · MIDI_OUT/MIDI_IN ·
STRING.  여기 없는 장치의 설정은 **확인 안 함**.

### 14.1 사운드카드

**AdLib** (`adlib`, sound/snd_adlib.c:161) — 장치별 설정 없음 (`.config = NULL`)

**AdLib Gold** (`adlibgold`, sound/snd_adlibgold.c:1144) — config = `adgold_config`
  - 배열 sound/snd_adlibgold.c:1073
  - `irq` «IRQ» SELECTION 기본=7 : IRQ 3=3 ; IRQ 4=4 ; IRQ 5=5 ; IRQ 7=7
  - `dma` «Low DMA» SELECTION 기본=1 : DMA 1=1 ; DMA 3=3
  - `gameport` «Enable Game port» BINARY 기본=1
  - `surround` «Surround module» BINARY 기본=1
  - `receive_input` «Receive MIDI input» BINARY 기본=1

**Creative Music System / Game Blaster** (`cms`, sound/snd_cms.c:279) — config = `cms_config`
  - 배열 sound/snd_cms.c:254
  - `base` «Address» HEX16 기본=0x220 : 0x210=0x210 ; 0x220=0x220 ; 0x230=0x230 ; 0x240=0x240 ; 0x250=0x250 ; 0x260=0x260

**Innovation SSI-2001** (`ssi2001`, sound/snd_ssi2001.c:213) — config = `ssi2001_config`
  - 배열 sound/snd_ssi2001.c:136
  - `base` «Address» HEX16 기본=0x280 : 0x280=0x280 ; 0x2A0=0x2A0 ; 0x2C0=0x2C0 ; 0x2E0=0x2E0
  - `gameport` «Enable Game port» BINARY 기본=0
  - `sid_config` «SID Model» HEX16 기본=0x000 : 8580=0x001 ; 6581=0x000

**Sound Blaster v2.0** (`sb2.0`, sound/snd_sb.c:6199) — config = `sb2_config`
  - 배열 sound/snd_sb.c:4569
  - `base` «Address» HEX16 기본=0x220 : 0x220=0x220 ; 0x240=0x240
  - `mixaddr` «Mixer» HEX16 기본=0 : Disabled=0 ; 0x250=0x250 ; 0x260=0x260
  - `irq` «IRQ» SELECTION 기본=5 : IRQ 2=2 ; IRQ 3=3 ; IRQ 5=5 ; IRQ 7=7
  - `gameport` «Enable Game port» BINARY 기본=0
  - `opl` «Enable OPL» BINARY 기본=1
  - `cms` «Enable CMS» BINARY 기본=0
  - `receive_input` «Receive MIDI input» BINARY 기본=1
  - `dspver` «DSP Version» SELECTION 기본=SB_DSP_201 : 2.01=SB_DSP_201 ; 2.02=SB_DSP_202

**Sound Blaster Pro v2** (`sbprov2`, sound/snd_sb.c:6227) — config = `sb_pro_v2_config`
  - 배열 sound/snd_sb.c:4849
  - `base` «Address» HEX16 기본=0x220 : 0x220=0x220 ; 0x240=0x240
  - `irq` «IRQ» SELECTION 기본=7 : IRQ 2=2 ; IRQ 5=5 ; IRQ 7=7 ; IRQ 10=10
  - `dma` «DMA» SELECTION 기본=1 : DMA 0=0 ; DMA 1=1 ; DMA 3=3
  - `gameport` «Enable Game port» BINARY 기본=0
  - `opl` «Enable OPL» BINARY 기본=1
  - `receive_input` «Receive MIDI input» BINARY 기본=1
  - `dspver` «DSP Version» SELECTION 기본=SBPRO_DSP_302 : 3.01=SBPRO_DSP_301 ; 3.02=SBPRO_DSP_302

**Sound Blaster 16** (`sb16`, sound/snd_sb.c:6269) — config = `sb_16_config`
  - 배열 sound/snd_sb.c:4975
  - `base` «Address» HEX16 기본=0x220 : 0x220=0x220 ; 0x240=0x240 ; 0x260=0x260 ; 0x280=0x280
  - `base401` «MPU-401 Address» HEX16 기본=0x330 : Disabled=0 ; 0x300=0x300 ; 0x330=0x330
  - `irq` «IRQ» SELECTION 기본=5 : IRQ 2=2 ; IRQ 5=5 ; IRQ 7=7 ; IRQ 10=10
  - `dma` «Low DMA» SELECTION 기본=1 : DMA 0=0 ; DMA 1=1 ; DMA 3=3
  - `dma16` «High DMA» SELECTION 기본=5 : DMA 5=5 ; DMA 6=6 ; DMA 7=7
  - `gameport` «Enable Game port» BINARY 기본=0
  - `opl` «Enable OPL» BINARY 기본=1
  - `control_pc_speaker` «Control PC speaker» BINARY 기본=0
  - `receive_input` «Receive MIDI input» BINARY 기본=1
  - `receive_input401` «Receive MIDI input (MPU-401)» BINARY 기본=0
  - `dspver` «DSP Version» SELECTION 기본=SB16_DSP_405 : 4.04=SB16_DSP_404 ; 4.05=SB16_DSP_405 ; 4.11=SB16_DSP_411 ; 4.12=SBAWE32_DSP_412 ; 4.13=SBAWE32_DSP_413

**Sound Blaster 16 PnP** (`sb16_pnp`, sound/snd_sb.c:6409) — config = `sb_16_pnp_config`
  - 배열 sound/snd_sb.c:5275
  - `control_pc_speaker` «Control PC speaker» BINARY 기본=0
  - `receive_input` «Receive MIDI input» BINARY 기본=1
  - `receive_input401` «Receive MIDI input (MPU-401)» BINARY 기본=0
  - `dspver` «DSP Version» SELECTION 기본=SB16_DSP_405 : 4.04=SB16_DSP_404 ; 4.05=SB16_DSP_405 ; 4.11=SB16_DSP_411 ; 4.12=SBAWE32_DSP_412 ; 4.13=SBAWE32_DSP_413

**Sound Blaster 16 PnP (IDE)** (`sb16_pnp_ide`, sound/snd_sb.c:6423) — config = `sb_16_pnp_config`
  - 배열 sound/snd_sb.c:5275
  - `control_pc_speaker` «Control PC speaker» BINARY 기본=0
  - `receive_input` «Receive MIDI input» BINARY 기본=1
  - `receive_input401` «Receive MIDI input (MPU-401)» BINARY 기본=0
  - `dspver` «DSP Version» SELECTION 기본=SB16_DSP_405 : 4.04=SB16_DSP_404 ; 4.05=SB16_DSP_405 ; 4.11=SB16_DSP_411 ; 4.12=SBAWE32_DSP_412 ; 4.13=SBAWE32_DSP_413

**Sound Blaster ViBRA 16XV** (`sb_vibra16xv`, sound/snd_sb.c:6381) — config = `sb_vibra16_pnp_config`
  - 배열 sound/snd_sb.c:5330
  - `control_pc_speaker` «Control PC speaker» BINARY 기본=0
  - `receive_input` «Receive MIDI input» BINARY 기본=1
  - `receive_input401` «Receive MIDI input (MPU-401)» BINARY 기본=0

**Sound Blaster 32 PnP** (`sb32_pnp`, sound/snd_sb.c:6479) — config = `sb_32_pnp_config`
  - 배열 sound/snd_sb.c:5392
  - `onboard_ram` «Memory size» SELECTION 기본=0 : None=0 ; 512 KB=512 ; 2 MB=2048 ; 8 MB=8192 ; 28 MB=28672
  - `control_pc_speaker` «Control PC speaker» BINARY 기본=0
  - `receive_input` «Receive MIDI input» BINARY 기본=1
  - `receive_input401` «Receive MIDI input (MPU-401)» BINARY 기본=0

**Sound Blaster AWE32** (`sbawe32`, sound/snd_sb.c:6493) — config = `sb_awe32_config`
  - 배열 sound/snd_sb.c:5447
  - `base` «Address» HEX16 기본=0x220 : 0x220=0x220 ; 0x240=0x240 ; 0x260=0x260 ; 0x280=0x280
  - `emu_base` «EMU8000 Address» HEX16 기본=0x620 : 0x620=0x620 ; 0x640=0x640 ; 0x660=0x660 ; 0x680=0x680
  - `base401` «MPU-401 Address» HEX16 기본=0x330 : Disabled=0 ; 0x300=0x300 ; 0x330=0x330
  - `irq` «IRQ» SELECTION 기본=5 : IRQ 2=2 ; IRQ 5=5 ; IRQ 7=7 ; IRQ 10=10
  - `dma` «Low DMA» SELECTION 기본=1 : DMA 0=0 ; DMA 1=1 ; DMA 3=3
  - `dma16` «High DMA» SELECTION 기본=5 : DMA 5=5 ; DMA 6=6 ; DMA 7=7
  - `onboard_ram` «Memory size» SELECTION 기본=512 : None=0 ; 512 KB=512 ; 2 MB=2048 ; 8 MB=8192 ; 28 MB=28672
  - `gameport` «Enable Game port» BINARY 기본=0
  - `opl` «Enable OPL» BINARY 기본=1
  - `control_pc_speaker` «Control PC speaker» BINARY 기본=0
  - `receive_input` «Receive MIDI input» BINARY 기본=1
  - `receive_input401` «Receive MIDI input (MPU-401)» BINARY 기본=0

**Sound Blaster AWE32 PnP** (`sbawe32_pnp`, sound/snd_sb.c:6507) — config = `sb_awe32_pnp_config`
  - 배열 sound/snd_sb.c:5623
  - `onboard_ram` «Memory size» SELECTION 기본=512 : None=0 ; 512 KB=512 ; 2 MB=2048 ; 8 MB=8192 ; 28 MB=28672
  - `control_pc_speaker` «Control PC speaker» BINARY 기본=0
  - `receive_input` «Receive MIDI input» BINARY 기본=1
  - `receive_input401` «Receive MIDI input (MPU-401)» BINARY 기본=0

**Sound Blaster AWE64** (`sbawe64`, sound/snd_sb.c:6535) — config = `sb_awe64_config`
  - 배열 sound/snd_sb.c:5738
  - `onboard_ram` «Memory size» SELECTION 기본=1024 : 1 MB=1024 ; 2 MB=2048 ; 4 MB=4096 ; 8 MB=8192 ; 12 MB=12288 ; 16 MB=16384 ; 20 MB=20480 ; 24 MB=24576 ; 28 MB=28672
  - `control_pc_speaker` «Control PC speaker» BINARY 기본=0
  - `receive_input` «Receive MIDI input» BINARY 기본=1
  - `receive_input401` «Receive MIDI input (MPU-401)» BINARY 기본=0

**Sound Blaster AWE64 Gold** (`sbawe64_gold`, sound/snd_sb.c:6563) — config = `sb_awe64_gold_config`
  - 배열 sound/snd_sb.c:5797
  - `onboard_ram` «Memory size» SELECTION 기본=4096 : 4 MB=4096 ; 8 MB=8192 ; 12 MB=12288 ; 16 MB=16384 ; 20 MB=20480 ; 24 MB=24576 ; 28 MB=28672
  - `control_pc_speaker` «Control PC speaker» BINARY 기본=0
  - `receive_input` «Receive MIDI input» BINARY 기본=1
  - `receive_input401` «Receive MIDI input (MPU-401)» BINARY 기본=0

**Creative EMU8000 PnP (Goldfinch)** (`sb_goldfinch`, sound/snd_sb.c:6465) — config = `sb_goldfinch_config`
  - 배열 sound/snd_sb.c:5367
  - `onboard_ram` «Memory size» SELECTION 기본=0 : None=0 ; 512 KB=512 ; 1 MB=1024 ; 2 MB=2048 ; 4 MB=4096 ; 8 MB=8192 ; 16 MB=16384 ; 28 MB=28672

**Gravis UltraSound** (`gus`, sound/snd_gus.c:1856) — config = `gus_config`
  - 배열 sound/snd_gus.c:1639
  - `base` «Address» HEX16 기본=0x220 : 210H=0x210 ; 220H=0x220 ; 230H=0x230 ; 240H=0x240 ; 250H=0x250 ; 260H=0x260
  - `gus_ram` «Memory size» SELECTION 기본=0 : 256 KB=0 ; 512 KB=1 ; 1 MB=2
  - `gameport` «Enable Game port» BINARY 기본=0
  - `receive_input` «Receive MIDI input» BINARY 기본=1

**Gravis UltraSound (rev 3.7)** (`gusv37`, sound/snd_gus.c:1870) — config = `gus_v37_config`
  - 배열 sound/snd_gus.c:1702
  - `base` «Address» HEX16 기본=0x220 : 210H=0x210 ; 220H=0x220 ; 230H=0x230 ; 240H=0x240 ; 250H=0x250 ; 260H=0x260
  - `gus_ram` «Memory size» SELECTION 기본=0 : 256 KB=0 ; 512 KB=1 ; 1 MB=2
  - `receive_input` «Receive MIDI input» BINARY 기본=1

**Gravis UltraSound MAX** (`gusmax`, sound/snd_gus.c:1884) — config = `gus_max_config`
  - 배열 sound/snd_gus.c:1754
  - `base` «Address» HEX16 기본=0x220 : 210H=0x210 ; 220H=0x220 ; 230H=0x230 ; 240H=0x240 ; 250H=0x250 ; 260H=0x260
  - `gus_ram` «Memory size» SELECTION 기본=1 : 512 KB=1 ; 1 MB=2
  - `receive_input` «Receive MIDI input» BINARY 기본=1

**Gravis UltraSound ACE** (`gusace`, sound/snd_gus.c:1898) — config = `gus_ace_config`
  - 배열 sound/snd_gus.c:1805
  - `base` «Address» HEX16 기본=0x260 : 210H=0x210 ; 220H=0x220 ; 230H=0x230 ; 240H=0x240 ; 250H=0x250 ; 260H=0x260
  - `gus_ram` «Memory size» SELECTION 기본=1 : 512 KB=1 ; 1 MB=2
  - `adlib_ports` «Enable Adlib ports» BINARY 기본=0

**Pro Audio Spectrum Plus** (`pasplus`, sound/snd_pas16.c:3304) — config = `pas16_config`
  - 배열 sound/snd_pas16.c:3253
  - `control_pc_speaker` «Control PC speaker» BINARY 기본=0
  - `receive_input` «Receive MIDI input» BINARY 기본=1
  - `receive_input401` «Receive MIDI input (MPU-401)» BINARY 기본=0

**Pro Audio Spectrum 16** (`pas16`, sound/snd_pas16.c:3318) — config = `pas16_config`
  - 배열 sound/snd_pas16.c:3253
  - `control_pc_speaker` «Control PC speaker» BINARY 기본=0
  - `receive_input` «Receive MIDI input» BINARY 기본=1
  - `receive_input401` «Receive MIDI input (MPU-401)» BINARY 기본=0

**Windows Sound System** (`wss`, sound/snd_wss.c:277) — config = `wss_config`
  - 배열 sound/snd_wss.c:243
  - `base` «Address» HEX16 기본=0x530 : 0x530=0x530 ; 0x604=0x604 ; 0xe80=0xe80 ; 0xf40=0xf40
  - `opl` «Enable OPL» BINARY 기본=1

**Aztech Sound Galaxy Pro 16 AB** (`azt2316a`, sound/snd_azt2316a.c:2450) — config = `azt2316a_config`
  - 배열 sound/snd_azt2316a.c:2246
  - `codec` «Codec» SELECTION 기본=AD1848_TYPE_CS4248 : CS4248=AD1848_TYPE_CS4248 ; CS4231=AD1848_TYPE_CS4231
  - `addr` «SB Address» HEX16 기본=0 : 0x220=0x220 ; 0x240=0x240 ; Use EEPROM setting=0
  - `wss_irq` «WSS IRQ» SELECTION 기본=10 : IRQ 11=11 ; IRQ 10=10 ; IRQ 7=7
  - `wss_dma` «WSS DMA» SELECTION 기본=0 : DMA 0=0 ; DMA 1=1 ; DMA 3=3
  - `opl` «Enable OPL» BINARY 기본=1
  - `receive_input` «Receive MIDI input» BINARY 기본=1
  - `receive_input401` «Receive MIDI input (MPU-401)» BINARY 기본=0

**Crystal CS4232** (`cs4232`, sound/snd_cs423x.c:1121) — 장치별 설정 없음 (`.config = NULL`)

**OPTi 82C930** (`opti_82c930`, sound/snd_optimc.c:1286) — config = `optimc_config`
  - 배열 sound/snd_optimc.c:1230
  - `receive_input` «Receive MIDI input» BINARY 기본=1
  - `receive_input401` «Receive MIDI input (MPU-401)» BINARY 기본=0

**miroSOUND PCM10** (`mirosound_pcm10`, sound/snd_optimc.c:1272) — config = `optimc_config`
  - 배열 sound/snd_optimc.c:1230
  - `receive_input` «Receive MIDI input» BINARY 기본=1
  - `receive_input401` «Receive MIDI input (MPU-401)» BINARY 기본=0

**ESS AudioDrive ES688** (`ess_es688`, sound/snd_sb.c:6577) — config = `ess_688_config`
  - 배열 sound/snd_sb.c:5854
  - `base` «Address» HEX16 기본=0x220 : 0x220=0x220 ; 0x230=0x230 ; 0x240=0x240 ; 0x250=0x250
  - `irq` «IRQ» SELECTION 기본=5 : IRQ 2=2 ; IRQ 5=5 ; IRQ 7=7 ; IRQ 10=10
  - `dma` «DMA» SELECTION 기본=1 : DMA 0=0 ; DMA 1=1 ; DMA 3=3
  - `gameport` «Enable Game port» BINARY 기본=0
  - `ide_ctrl` «IDE Controller» HEX16 기본=0x0000 : Disabled=0x0000 ; 0x170, IRQ 15=0xf170 ; 0x1E8, IRQ 11=0xb1e8 ; 0x168, IRQ 9=0x9168 ; 0x168, IRQ 10=0xa168
  - `receive_input` «Receive MIDI input» BINARY 기본=1

**ESS AudioDrive ES1688** (`ess_es1688`, sound/snd_sb.c:6605) — config = `ess_1688_config`
  - 배열 sound/snd_sb.c:5948
  - `base` «Address» HEX16 기본=0x220 : 0x220=0x220 ; 0x230=0x230 ; 0x240=0x240 ; 0x250=0x250
  - `irq` «IRQ» SELECTION 기본=5 : IRQ 2=2 ; IRQ 5=5 ; IRQ 7=7 ; IRQ 10=10
  - `dma` «DMA» SELECTION 기본=1 : DMA 0=0 ; DMA 1=1 ; DMA 3=3
  - `gameport` «Enable Game port» BINARY 기본=0
  - `ide_ctrl` «IDE Controller» HEX16 기본=0x0000 : Disabled=0x0000 ; 0x170, IRQ 15=0xf170 ; 0x1E8, IRQ 11=0xb1e8 ; 0x168, IRQ 9=0x9168 ; 0x168, IRQ 10=0xa168
  - `control_pc_speaker` «Control PC speaker» BINARY 기본=0
  - `receive_input` «Receive MIDI input» BINARY 기본=1
  - `receive_input401` «Receive MIDI input (MPU-401)» BINARY 기본=0

**Yamaha YMF-701 (OPL3-SA)** (`ymf701`, sound/snd_ymf701.c:507) — config = `ymf701_config`
  - 배열 sound/snd_ymf701.c:479
  - `receive_input` «Receive MIDI input» BINARY 기본=1
  - `receive_input401` «Receive MIDI input (MPU-401)» BINARY 기본=0

**Yamaha YMF718 (OPL3-SA2)** (`ymf718`, sound/snd_ymf71x.c:878) — config = `ymf71x_config`
  - 배열 sound/snd_ymf71x.c:836
  - `receive_input` «Receive MIDI input» BINARY 기본=1
  - `receive_input401` «Receive MIDI input (MPU-401)» BINARY 기본=0

**Yamaha YMF719 (OPL3-SA3)** (`ymf719`, sound/snd_ymf71x.c:892) — config = `ymf71x_config`
  - 배열 sound/snd_ymf71x.c:836
  - `receive_input` «Receive MIDI input» BINARY 기본=1
  - `receive_input401` «Receive MIDI input (MPU-401)» BINARY 기본=0

**Analog Devices AD1816** (`ad1816`, sound/snd_ad1816.c:986) — config = `ad1816_config`
  - 배열 sound/snd_ad1816.c:958
  - `receive_input` «Receive MIDI input» BINARY 기본=1
  - `receive_input401` «Receive MIDI input (MPU-401)» BINARY 기본=0

**C-Media CMI8338** (`cmi8338`, sound/snd_cmi8x38.c:1551) — config = `cmi8x38_config`
  - 배열 sound/snd_cmi8x38.c:1506
  - `receive_input` «Receive MIDI input» BINARY 기본=1

**C-Media CMI8738** (`cmi8738`, sound/snd_cmi8x38.c:1579) — config = `cmi8738_config`
  - 배열 sound/snd_cmi8x38.c:1523
  - `six_channel` «6CH variant (6-channel)» BINARY 기본=1
  - `receive_input` «Receive MIDI input» BINARY 기본=1

**Ensoniq AudioPCI (ES1370)** (`es1370`, sound/snd_audiopci.c:2874) — config = `es1370_config`
  - 배열 sound/snd_audiopci.c:2743
  - `receive_input` «Receive MIDI input» BINARY 기본=1

**Ensoniq AudioPCI (ES1371)** (`es1371`, sound/snd_audiopci.c:2888) — config = `es1371_config`
  - 배열 sound/snd_audiopci.c:2760
  - `codec` «Codec» SELECTION 기본=AC97_CODEC_TR28023 : Asahi Kasei AK4540=AC97_CODEC_AK4540 ; TriTech TR28023 / Creative CT1297=AC97_CODEC_TR28023
  - `receive_input` «Receive MIDI input» BINARY 기본=1

**Sound Blaster PCI 128 (ES1373)** (`es1373`, sound/snd_audiopci.c:2916) — config = `es1373_config`
  - 배열 sound/snd_audiopci.c:2792
  - `codec` «Codec» SELECTION 기본=AC97_CODEC_CS4297A : Crystal CS4297A=AC97_CODEC_CS4297A ; SigmaTel STAC9721T=AC97_CODEC_STAC9721 ; TriTech TR28023 / Creative CT1297=AC97_CODEC_TR28023
  - `receive_input` «Receive MIDI input» BINARY 기본=1

**Sound Blaster PCI 4.1 (CT5880)** (`ct5880`, sound/snd_audiopci.c:2944) — config = `ct5880_config`
  - 배열 sound/snd_audiopci.c:2825
  - `codec` «Codec» SELECTION 기본=AC97_CODEC_STAC9708 : SigmaTel STAC9708T=AC97_CODEC_STAC9708 ; SigmaTel STAC9721T (stereo)=AC97_CODEC_STAC9721 ; TriTech TR28023 / Creative CT1297=AC97_CODEC_TR28023
  - `receive_input` «Receive MIDI input» BINARY 기본=1

**Roland MPU-IPC-T** (`mpu401`, sound/snd_mpu401.c:1911) — config = `mpu401_standalone_config`
  - 배열 sound/snd_mpu401.c:1814
  - `base` «MPU-401 Address» HEX16 기본=0x330 : 0x220=0x220 ; 0x230=0x230 ; 0x240=0x240 ; 0x250=0x250 ; 0x300=0x300 ; 0x320=0x320 ; 0x330=0x330 ; 0x332=0x332 ; 0x334=0x334 ; 0x336=0x336 ; 0x340=0x340 ; 0x350=0x350
  - `irq` «MPU-401 IRQ» SELECTION 기본=2 : IRQ 2=2 ; IRQ 3=3 ; IRQ 4=4 ; IRQ 5=5 ; IRQ 6=6 ; IRQ 7=7
  - `receive_input` «Receive MIDI input» BINARY 기본=1

**Roland MPU-IMC** (`mpu401_mca`, sound/snd_mpu401.c:1925) — config = `mpu401_standalone_mca_config`
  - 배열 sound/snd_mpu401.c:1875
  - `irq` «MPU-401 IRQ» SELECTION 기본=9 : IRQ 3=3 ; IRQ 4=4 ; IRQ 5=5 ; IRQ 6=6 ; IRQ 7=7 ; IRQ 9=9
  - `receive_input` «Receive MIDI input» BINARY 기본=1

### 14.2 3D (애드온 Voodoo · 3D 통합 카드)

**3Dfx Voodoo Graphics** (`voodoo`, video/vid_voodoo.c:1733) — config = `voodoo_config`
  - 배열 video/vid_voodoo.c:1609
  - `type` «Voodoo type» SELECTION 기본=0 : 3Dfx Voodoo Graphics=VOODOO_1 ; Obsidian SB50 + Amethyst (2 TMUs)=VOODOO_SB50 ; 3Dfx Voodoo 2=VOODOO_2
  - `framebuffer_memory` «Framebuffer memory size» SELECTION 기본=2 : 2 MB=2 ; 4 MB=4
  - `texture_memory` «Texture memory size» SELECTION 기본=2 : 2 MB=2 ; 4 MB=4
  - `bilinear` «Bilinear filtering» BINARY 기본=1
  - `dithersub` «Dither subtraction» BINARY 기본=1
  - `dacfilter` «Screen Filter» BINARY 기본=0
  - `render_threads` «Render threads» SELECTION 기본=2 : 1=1 ; 2=2 ; 4=4
  - `sli` «SLI» BINARY 기본=0
  - `recompiler` «Dynamic Recompiler» BINARY 기본=1

**3Dfx Voodoo Banshee PCI** (`voodoo_banshee_migrated_pci`, video/vid_voodoo_banshee.c:4197) — config = `voodoo_banshee_pci_config`
  - 배열 video/vid_voodoo_banshee.c:3846
  - `bios` «BIOS» BIOS 기본=0 기본="voodoo_banshee_pci" : BIOS 3Dfx Voodoo Banshee (`voodoo_banshee_pci`) ; Creative 3D Blaster Banshee (`ctl3d_banshee_pci`) ; Quantum3D Raven (`q3d_raven_pci`)
  - `memory` «Memory size» SELECTION 기본=16 : 8 MB=8 ; 16 MB=16
  - `bilinear` «Bilinear filtering» BINARY 기본=1
  - `chromakey` «Video chroma-keying» BINARY 기본=1
  - `dithersub` «Dither subtraction» BINARY 기본=1
  - `dacfilter` «Screen Filter» BINARY 기본=0
  - `render_threads` «Render threads» SELECTION 기본=2 : 1=1 ; 2=2 ; 4=4
  - `recompiler` «Dynamic Recompiler» BINARY 기본=1

**3dfx Voodoo3 1000** (`voodoo3_1k_pci`, video/vid_voodoo_banshee.c:4216) — config = `voodoo_sgram_config`
  - 배열 video/vid_voodoo_banshee.c:3754
  - `memory` «Memory size» SELECTION 기본=16 : 8 MB=8 ; 16 MB=16
  - `bilinear` «Bilinear filtering» BINARY 기본=1
  - `chromakey` «Video chroma-keying» BINARY 기본=1
  - `dithersub` «Dither subtraction» BINARY 기본=1
  - `dacfilter` «Screen Filter» BINARY 기본=0
  - `render_threads` «Render threads» SELECTION 기본=2 : 1=1 ; 2=2 ; 4=4
  - `recompiler` «Dynamic Recompiler» BINARY 기본=1

**3dfx Voodoo3 2000** (`voodoo3_2k_pci`, video/vid_voodoo_banshee.c:4244) — config = `voodoo_nomem_config`
  - 배열 video/vid_voodoo_banshee.c:3980
  - `bilinear` «Bilinear filtering» BINARY 기본=1
  - `chromakey` «Video chroma-keying» BINARY 기본=1
  - `dithersub` «Dither subtraction» BINARY 기본=1
  - `dacfilter` «Screen Filter» BINARY 기본=0
  - `render_threads` «Render threads» SELECTION 기본=2 : 1=1 ; 2=2 ; 4=4
  - `recompiler` «Dynamic Recompiler» BINARY 기본=1

**3dfx Voodoo3 3000** (`voodoo3_3k_pci`, video/vid_voodoo_banshee.c:4286) — config = `voodoo_nomem_config`
  - 배열 video/vid_voodoo_banshee.c:3980
  - `bilinear` «Bilinear filtering» BINARY 기본=1
  - `chromakey` «Video chroma-keying» BINARY 기본=1
  - `dithersub` «Dither subtraction» BINARY 기본=1
  - `dacfilter` «Screen Filter» BINARY 기본=0
  - `render_threads` «Render threads» SELECTION 기본=2 : 1=1 ; 2=2 ; 4=4
  - `recompiler` «Dynamic Recompiler» BINARY 기본=1

**3dfx Voodoo3 1000** (`voodoo3_1k_agp`, video/vid_voodoo_banshee.c:4230) — config = `voodoo_nomem_config`
  - 배열 video/vid_voodoo_banshee.c:3980
  - `bilinear` «Bilinear filtering» BINARY 기본=1
  - `chromakey` «Video chroma-keying» BINARY 기본=1
  - `dithersub` «Dither subtraction» BINARY 기본=1
  - `dacfilter` «Screen Filter» BINARY 기본=0
  - `render_threads` «Render threads» SELECTION 기본=2 : 1=1 ; 2=2 ; 4=4
  - `recompiler` «Dynamic Recompiler» BINARY 기본=1

**3dfx Voodoo3 2000** (`voodoo3_2k_agp`, video/vid_voodoo_banshee.c:4258) — config = `voodoo_nomem_config`
  - 배열 video/vid_voodoo_banshee.c:3980
  - `bilinear` «Bilinear filtering» BINARY 기본=1
  - `chromakey` «Video chroma-keying» BINARY 기본=1
  - `dithersub` «Dither subtraction» BINARY 기본=1
  - `dacfilter` «Screen Filter» BINARY 기본=0
  - `render_threads` «Render threads» SELECTION 기본=2 : 1=1 ; 2=2 ; 4=4
  - `recompiler` «Dynamic Recompiler» BINARY 기본=1

**3dfx Voodoo3 3000** (`voodoo3_3k_agp`, video/vid_voodoo_banshee.c:4300) — config = `voodoo_nomem_config`
  - 배열 video/vid_voodoo_banshee.c:3980
  - `bilinear` «Bilinear filtering» BINARY 기본=1
  - `chromakey` «Video chroma-keying» BINARY 기본=1
  - `dithersub` «Dither subtraction» BINARY 기본=1
  - `dacfilter` «Screen Filter» BINARY 기본=0
  - `render_threads` «Render threads» SELECTION 기본=2 : 1=1 ; 2=2 ; 4=4
  - `recompiler` «Dynamic Recompiler» BINARY 기본=1

**3dfx Voodoo3 3500 AGP** (`voodoo3_3500_agp`, video/vid_voodoo_banshee.c:4314) — config = `voodoo_3_3500_agp_config`
  - 배열 video/vid_voodoo_banshee.c:4057
  - `bios` «BIOS» BIOS 기본=0 기본="voodoo3_3500_si_agp" : BIOS 3dfx Voodoo3 3500 TV (NTSC) (`voodoo3_3500_agp_ntsc`) ; 3dfx Voodoo3 3500 TV (PAL) (`voodoo3_3500_agp_pal`) ; Compaq Voodoo3 3500 TV (`compaq_voodoo3_3500_agp`) ; Falcon Northwest Voodoo3 3500 SE (`voodoo3_3500_se_agp`) ; 3dfx Voodoo3 3500 SI (`voodoo3_3500_si_agp`)
  - `bilinear` «Bilinear filtering» BINARY 기본=1
  - `chromakey` «Video chroma-keying» BINARY 기본=1
  - `dithersub` «Dither subtraction» BINARY 기본=1
  - `dacfilter` «Screen Filter» BINARY 기본=0
  - `render_threads` «Render threads» SELECTION 기본=2 : 1=1 ; 2=2 ; 4=4
  - `recompiler` «Dynamic Recompiler» BINARY 기본=1

**3dfx Velocity 100** (`velocity100_agp`, video/vid_voodoo_banshee.c:4328) — config = `voodoo_nomem_config`
  - 배열 video/vid_voodoo_banshee.c:3980
  - `bilinear` «Bilinear filtering» BINARY 기본=1
  - `chromakey` «Video chroma-keying» BINARY 기본=1
  - `dithersub` «Dither subtraction» BINARY 기본=1
  - `dacfilter` «Screen Filter» BINARY 기본=0
  - `render_threads` «Render threads» SELECTION 기본=2 : 1=1 ; 2=2 ; 4=4
  - `recompiler` «Dynamic Recompiler» BINARY 기본=1

**3dfx Velocity 200** (`velocity200_agp`, video/vid_voodoo_banshee.c:4342) — config = `voodoo_nomem_config`
  - 배열 video/vid_voodoo_banshee.c:3980
  - `bilinear` «Bilinear filtering» BINARY 기본=1
  - `chromakey` «Video chroma-keying» BINARY 기본=1
  - `dithersub` «Dither subtraction» BINARY 기본=1
  - `dacfilter` «Screen Filter» BINARY 기본=0
  - `render_threads` «Render threads» SELECTION 기본=2 : 1=1 ; 2=2 ; 4=4
  - `recompiler` «Dynamic Recompiler» BINARY 기본=1

**S3 ViRGE PCI** (`virge_pci`, video/vid_s3_virge.c:6488) — config = `s3_virge_pci_config`
  - 배열 video/vid_s3_virge.c:6001
  - `bios` «BIOS» BIOS 기본=0 기본="virge325_pci" : BIOS Diamond Stealth 3D 2000 (`stealth3d_2000_pci`) ; Generic (`virge325_pci`) ; miroCRYSTAL 3D (`mirocrystal_3d_pci`)
  - `memory` «Memory size» SELECTION 기본=4 : 2 MB=2 ; 4 MB=4
  - `bilinear` «Bilinear filtering» BINARY 기본=1
  - `colorkey` «Video chroma-keying» BINARY 기본=1
  - `dithering` «Dithering» BINARY 기본=1

**S3 ViRGE/DX PCI** (`virge_dx_pci`, video/vid_s3_virge.c:6530) — config = `s3_virge_dx_pci_config`
  - 배열 video/vid_s3_virge.c:6215
  - `bios` «BIOS» BIOS 기본=0 기본="virge375_pci" : BIOS Diamond Stealth 3D 2000 Pro (`stealth3d_2000pro_pci`) ; Generic (`virge375_pci`)
  - `memory` «Memory size» SELECTION 기본=4 : 2 MB=2 ; 4 MB=4
  - `bilinear` «Bilinear filtering» BINARY 기본=1
  - `colorkey` «Video chroma-keying» BINARY 기본=1
  - `dithering` «Dithering» BINARY 기본=1

**S3 ViRGE/GX PCI** (`virge385_pci`, video/vid_s3_virge.c:6558) — config = `s3_virge_config`
  - 배열 video/vid_s3_virge.c:5950
  - `memory` «Memory size» SELECTION 기본=4 : 2 MB=2 ; 4 MB=4
  - `bilinear` «Bilinear filtering» BINARY 기본=1
  - `colorkey` «Video chroma-keying» BINARY 기본=1
  - `dithering` «Dithering» BINARY 기본=1

**S3 ViRGE/GX2 PCI** (`virge357_pci`, video/vid_s3_virge.c:6572) — config = `s3_virge_gx2_pci_config`
  - 배열 video/vid_s3_virge.c:6298
  - `memory` «Memory size» SELECTION 기본=4 : 2 MB=2 ; 4 MB=4
  - `bilinear` «Bilinear filtering» BINARY 기본=1
  - `colorkey` «Video chroma-keying» BINARY 기본=1
  - `dithering` «Dithering» BINARY 기본=1

**S3 ViRGE/VX PCI** (`virge_vx_pci`, video/vid_s3_virge.c:6516) — config = `s3_virge_vx_pci_config`
  - 배열 video/vid_s3_virge.c:6131
  - `bios` «BIOS» BIOS 기본=0 기본="stealth3d_3000_pci" : BIOS Diamond Stealth 3D 3000 (`stealth3d_3000_pci`) ; (STB Velocity 3D (`stb_velocity3d_pci`)
  - `memory` «Memory size» SELECTION 기본=4 : 2 MB=2 ; 4 MB=4 ; 8 MB=8
  - `bilinear` «Bilinear filtering» BINARY 기본=1
  - `colorkey` «Video chroma-keying» BINARY 기본=1
  - `dithering` «Dithering» BINARY 기본=1

**S3 ViRGE/GX2 AGP** (`virge_gx2_agp`, video/vid_s3_virge.c:6586) — config = `s3_virge_gx2_agp_config`
  - 배열 video/vid_s3_virge.c:6350
  - `bios` «BIOS» BIOS 기본=0 기본="virge357_agp" : BIOS Diamond Stealth 3D 4000 (`stealth3d_4000_agp`) ; Generic (`virge357_agp`)
  - `memory` «Memory size» SELECTION 기본=4 : 2 MB=2 ; 4 MB=4
  - `bilinear` «Bilinear filtering» BINARY 기본=1
  - `colorkey` «Video chroma-keying» BINARY 기본=1
  - `dithering` «Dithering» BINARY 기본=1

**S3 Trio3D/2X (362) PCI** (`trio3d2x`, video/vid_s3_virge.c:6600) — config = `s3_trio3d2x_config`
  - 배열 video/vid_s3_virge.c:6434
  - `memory` «Memory size» SELECTION 기본=4 : 4 MB=4 ; 8 MB=8
  - `bilinear` «Bilinear filtering» BINARY 기본=1
  - `colorkey` «Video chroma-keying» BINARY 기본=1
  - `dithering` «Dithering» BINARY 기본=1

**S3 Trio3D/2X (362) AGP** (`trio3d2x_agp`, video/vid_s3_virge.c:6614) — config = `s3_trio3d2x_config`
  - 배열 video/vid_s3_virge.c:6434
  - `memory` «Memory size» SELECTION 기본=4 : 4 MB=4 ; 8 MB=8
  - `bilinear` «Bilinear filtering» BINARY 기본=1
  - `colorkey` «Video chroma-keying» BINARY 기본=1
  - `dithering` «Dithering» BINARY 기본=1

### 14.3 MIDI 장치

**FluidSynth** (`fluidsynth`, sound/midi_fluidsynth.c:567) — config = `fluidsynth_config`
  - 배열 sound/midi_fluidsynth.c:359
  - `sound_font` «SoundFont» FNAME 기본=0
  - `output_gain` «Output Gain» SPINNER 기본=100 : spinner{.min = 0, .max = 100}
  - `chorus` «Chorus» BINARY 기본=1
  - `chorus_voices` «Chorus Voices» SPINNER 기본=3 : spinner{.min = 0, .max = 99}
  - `chorus_level` «Chorus Level» SPINNER 기본=20 : spinner{.min = 0, .max = 100}
  - `chorus_speed` «Chorus Speed» SPINNER 기본=30 : spinner{.min = 10, .max = 500}
  - `chorus_depth` «Chorus Depth» SPINNER 기본=80 : spinner{.min = 0, .max = 2560}
  - `chorus_waveform` «Chorus Waveform» SELECTION 기본=0 : Sine=0 ; Triangle=1
  - `reverb` «Reverb» BINARY 기본=1
  - `reverb_room_size` «Reverb Room Size» SPINNER 기본=20 : spinner{.min = 0, .max = 100}
  - `reverb_damping` «Reverb Damping» SPINNER 기본=0 : spinner{.min = 0, .max = 100}
  - `reverb_width` «Reverb Width» SPINNER 기본=5 : spinner{.min = 0, .max = 1000}
  - `reverb_level` «Reverb Level» SPINNER 기본=90 : spinner{.min = 0, .max = 100}
  - `interpolation` «Interpolation Method» SELECTION 기본=2 : None=0 ; Linear=1 ; 4th Order=2 ; 7th Order=3
  - `dynamic_sample_loading` «Dynamic Sample Loading» BINARY 기본=0

**Roland MT-32 Emulation** (`mt32`, sound/midi_mt32.c:439) — config = `mt32_config`
  - 배열 sound/midi_mt32.c:377
  - `output_gain` «Output Gain» SPINNER 기본=100 : spinner{.min = 0, .max = 100}
  - `reverb` «Reverb» BINARY 기본=1
  - `reverb_output_gain` «Reverb Output Gain» SPINNER 기본=100 : spinner{.min = 0, .max = 100}
  - `reversed_stereo` «Reversed stereo» BINARY 기본=0
  - `nice_ramp` «Nice ramp» BINARY 기본=1

**Roland MT-32 (New) Emulation** (`mt32_new`, sound/midi_mt32.c:453) — config = `mt32_config`
  - 배열 sound/midi_mt32.c:377
  - `output_gain` «Output Gain» SPINNER 기본=100 : spinner{.min = 0, .max = 100}
  - `reverb` «Reverb» BINARY 기본=1
  - `reverb_output_gain` «Reverb Output Gain» SPINNER 기본=100 : spinner{.min = 0, .max = 100}
  - `reversed_stereo` «Reversed stereo» BINARY 기본=0
  - `nice_ramp` «Nice ramp» BINARY 기본=1

**Roland CM-32L Emulation** (`cm32l`, sound/midi_mt32.c:467) — config = `mt32_config`
  - 배열 sound/midi_mt32.c:377
  - `output_gain` «Output Gain» SPINNER 기본=100 : spinner{.min = 0, .max = 100}
  - `reverb` «Reverb» BINARY 기본=1
  - `reverb_output_gain` «Reverb Output Gain» SPINNER 기본=100 : spinner{.min = 0, .max = 100}
  - `reversed_stereo` «Reversed stereo» BINARY 기본=0
  - `nice_ramp` «Nice ramp» BINARY 기본=1

**Roland CM-32LN Emulation** (`cm32ln`, sound/midi_mt32.c:481) — config = `mt32_config`
  - 배열 sound/midi_mt32.c:377
  - `output_gain` «Output Gain» SPINNER 기본=100 : spinner{.min = 0, .max = 100}
  - `reverb` «Reverb» BINARY 기본=1
  - `reverb_output_gain` «Reverb Output Gain» SPINNER 기본=100 : spinner{.min = 0, .max = 100}
  - `reversed_stereo` «Reversed stereo» BINARY 기본=0
  - `nice_ramp` «Nice ramp» BINARY 기본=1

**OPL4-ML Daughterboard** (`opl4-ml`, sound/midi_opl4.c:717) — 장치별 설정 없음 (`.config = NULL`)

**Roland Sound Canvas (CLAP)** (`soundcanvas`, sound/midi_soundcanvas.c:565) — config = `soundcanvas_config`
  - 배열 sound/midi_soundcanvas.c:525
  - `model` «Model» SELECTION 기본=0 : Auto-detect=0 ; SC-55 v1.00=1 ; SC-55 v1.10=2 ; SC-55 v1.20=3 ; SC-55 v1.21=4 ; SC-55 v2.00=5 ; SC-55mk2 v1.01=6
  - `output_gain` «Output Gain» SPINNER 기본=100 : spinner{.min = 0, .max = 100}

**SYSTEM_MIDI_NAME** (`SYSTEM_MIDI_INTERNAL_NAME`, sound/midi_rtmidi.cpp:298) — config = `system_midi_config`
  - 배열 sound/midi_rtmidi.cpp:231
  - `midi` «MIDI Output Device» MIDI_OUT 기본=0

**MIDI_INPUT_NAME** (`MIDI_INPUT_INTERNAL_NAME`, sound/midi_rtmidi.cpp:312) — config = `midi_input_config`
  - 배열 sound/midi_rtmidi.cpp:248
  - `midi_input` «MIDI Input Device» MIDI_IN 기본=0
  - `realtime` «MIDI Real time» BINARY 기본=0
  - `thruchan` «MIDI Thru» BINARY 기본=1
  - `clockout` «MIDI Clockout» BINARY 기본=1

### 14.4 모니터/디스플레이 · USB 관련 장치 설정

- 모니터 관련 설정은 장치별 설정이 아니라 Display → Monitor 탭에 있다 (§13).  DDC 를 쓰는
  카드들의 장치별 설정에 EDID 항목은 없다 (§14.2 의 3dfx·ViRGE 예 참고).
- `usb_device` 는 `.config = NULL` (usb.c:443) — 설정 없음.

---

## 15. 설정 화면에 없는 것

소스·cfg 에는 있으나 설정 대화상자에서 고를 수 없는 것 (다른 메뉴이거나 아예 UI 없음):

| 무엇 | 근거 |
|---|---|
| 게임 포트 카드 선택 (`gameports[]`: Game port 200h / 86Box PNP / 208h / PnP only / ThrustMaster ACM — 아래 표) — cfg 로드·저장 코드가 `#if 0` | game/gameport.c:803-813 · config.c:1224-1243, 3521-3547 |
| `cpu_override` | config.c:3086 |
| `tablet_tool_type` (메뉴) | config.c:3292 |
| CGA 합성 색 조정 5 키 (별도 대화상자) | config.c:3155-3175 · qt/qt_cgasettingsdialog.ui |
| `show_second_monitors` (메뉴) | config.c:3210 |
| 네트워크 `net_NN_link`, `net_NN_addr` | config.c:3436-3451 |
| PCjr 카트리지 (메뉴) | config.c:3729-3749 |
| USB 버스형 CD/ZIP/MO/HDD 열거형 | §12 |

게임 포트 표 (gameports[] = game/gameport.c:803-813):

| # | 표시 이름 | internal_name | 버스 | 정의 |
|---|---|---|---|---|
| 1 | None | `none` |  | device.c:1171 |
| 2 | Internal | `internal` |  | device.c:1185 |
| 3 | Game port (Port 200h-207h) | `gameport_200` |  | game/gameport.c:537 |
| 4 | 86Box PNP Game port | `gameport` |  | game/gameport.c:523 |
| 5 | Game port (Port 208h-20fh) | `gameport_208` |  | game/gameport.c:607 |
| 6 | Game port (Plug and Play only) | `gameport_pnp` |  | game/gameport.c:733 |
| 7 | Game port (ThrustMaster ACM) | `gameport_tmacm` | ISA | game/gameport.c:719 |
