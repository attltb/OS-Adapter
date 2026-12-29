# PC BIOS / Hardware Reference Specifications

1990년대 IBM PC 호환기종 BIOS 구현에 필요한 표준 스펙 및 참고 문서 모음.
OS Adapter 프로젝트에서 BIOS 인터럽트 서비스, 하드웨어 에뮬레이션, DOS 호환성 구현 시 참조한다.

---

## 목차

1. [BIOS 인터럽트 서비스 (종합)](#1-bios-인터럽트-서비스-종합)
2. [BDA / 메모리 맵 / IBM 공식 기술 문서](#2-bda--메모리-맵--ibm-공식-기술-문서)
3. [하드웨어 칩셋 (PIC, PIT, DMA, I/O 포트)](#3-하드웨어-칩셋-pic-pit-dma-io-포트)
4. [VGA / 비디오](#4-vga--비디오)
5. [키보드 (PS/2, 8042, 스캔코드)](#5-키보드-ps2-8042-스캔코드)
6. [디스크 (INT 13h, ATA)](#6-디스크-int-13h-ata)
7. [사운드 (Sound Blaster 16, OPL3)](#7-사운드-sound-blaster-16-opl3)
8. [DOS 내부구조](#8-dos-내부구조)
9. [x86 리얼 모드 / CPU](#9-x86-리얼-모드--cpu)
10. [PCI](#10-pci)
11. [부팅 과정](#11-부팅-과정)
12. [종합 서적](#12-종합-서적)
13. [종합 참조 사이트](#13-종합-참조-사이트)
14. [우선순위 가이드](#14-우선순위-가이드)

---

## 1. BIOS 인터럽트 서비스 (종합)

### Ralf Brown's Interrupt List (RBIL)

x86 인터럽트 콜의 **사실상 표준 레퍼런스**. BIOS, DOS, 서드파티 소프트웨어의 모든 알려진
인터럽트 서비스를 망라한다. INT 10h(비디오), INT 13h(디스크), INT 14h(시리얼),
INT 15h(시스템), INT 16h(키보드), INT 17h(프린터), INT 1Ah(시간/PCI), INT 21h(DOS) 등.

- **저자**: Ralf Brown (Carnegie Mellon University)
- **버전**: Release 61 (2000-07-16, 최종)
- **링크**:
  - 원본: https://www.cs.cmu.edu/~ralf/files.html
  - HTML 브라우저 (Ctyme): https://ctyme.com/rbrown.htm
  - HTML 브라우저 (fd.lod.bz): https://fd.lod.bz/rbil/
  - DJGPP 버전: https://www.delorie.com/djgpp/doc/rbinter/
  - GitHub 미러: https://github.com/cirosantilli/ralf-brown-interrupt-list

### HelpPC 2.10 Quick Reference

BIOS/DOS 인터럽트, I/O 포트, 메모리 맵, 하드웨어를 간결하게 정리한 하이퍼텍스트 레퍼런스.
RBIL보다 덜 방대하지만 빠른 조회에 유용하다.

- **저자**: David Jurgens
- **링크**: https://stanislavs.org/helppc/

---

## 2. BDA / 메모리 맵 / IBM 공식 기술 문서

### IBM PS/2 and PC BIOS Interface Technical Reference

BDA(BIOS Data Area, 0040:0000-0040:00FF) 레이아웃의 **공식 정의**. 모든 BIOS 인터럽트
서비스의 동작 명세, 어댑터 ROM 호출 규약, 비디오 호환성, 키보드 버퍼 구조를 포함한다.

- **발행**: IBM Corporation
- **버전**: April 1987 / May 1988 / September 1991
- **링크**:
  - 1987: http://bitsavers.trailing-edge.com/pdf/ibm/pc/ps2/PS2_and_PC_BIOS_Interface_Technical_Reference_Apr87.pdf
  - 1988: https://bitsavers.org/pdf/ibm/pc/ps2/15F0306_PS2_and_PC_BIOS_Interface_Technical_Reference_May88.pdf
  - 1991: https://archive.org/details/ps2bios_202305/

### IBM PC AT (5170) Technical Reference

IBM PC AT 하드웨어 기술 문서. **완전한 BIOS 소스코드 리스팅**, 하드웨어 회로도, 메모리 맵,
I/O 포트 할당, DMA/인터럽트 컨트롤러 설정을 포함한다.

- **발행**: IBM Corporation
- **버전**: March 1984 / September 1985
- **링크**:
  - 1984: https://bitsavers.trailing-edge.com/pdf/ibm/pc/at/1502494_PC_AT_Technical_Reference_Mar84.pdf
  - 1985: https://minuszerodegrees.net/manuals/IBM_5170_Technical_Reference_6280070_SEP85.pdf
  - Internet Archive: https://archive.org/details/IBMPCATIBM5170TechnicalReference6280070SEP85

---

## 3. 하드웨어 칩셋 (PIC, PIT, DMA, I/O 포트)

### Intel 8259A Programmable Interrupt Controller

듀얼 PIC 인터럽트 컨트롤러 데이터시트. ICW/OCW 프로그래밍, 캐스케이드 모드, 우선순위 모드,
인터럽트 확인(ACK) 시퀀스를 다룬다. IRQ 처리 구현에 필수.

- **발행**: Intel Corporation, 1988 (Order No. 231468-003)
- **링크**: https://pdos.csail.mit.edu/6.828/2014/readings/hardware/8259A.pdf

### Intel 8254 Programmable Interval Timer

시스템 타이머 칩 데이터시트. 3개 독립 16비트 카운터 (IRQ0 시스템 타이머 18.2Hz, RAM
리프레시, 스피커 톤). 6가지 동작 모드, 리드백 명령, 프로그래밍 시퀀스를 다룬다.

- **발행**: Intel Corporation, 1993 (Order No. 231164-005)
- **링크**: https://www.scs.stanford.edu/10wi-cs140/pintos/specs/8254.pdf

### Intel 8237A DMA Controller

DMA 컨트롤러 데이터시트. AT에서는 두 개의 8237A를 캐스케이드하여 7개 DMA 채널을 제공한다.
싱글/블록/디맨드/캐스케이드 전송 모드, 자동 초기화, 페이지 레지스터 주소 지정을 다룬다.
Sound Blaster PCM 재생, 플로피 디스크 I/O에 필수.

- **발행**: Intel Corporation
- **링크**: Lo-tech Wiki 참조 — https://www.lo-tech.co.uk/wiki/8237_DMA_Controller

### PC I/O 포트 맵

표준 x86 PC I/O 포트 할당 정보. 000h-0FFh(시스템 보드: DMA, PIC, PIT, 8042, CMOS/RTC),
100h-3FFh(ISA 버스: COM, LPT, VGA, Sound Blaster, IDE 등).

- **링크**:
  - OSDev Wiki: https://wiki.osdev.org/I/O_Ports
  - HelpPC: https://stanislavs.org/helppc/ports.html

---

## 4. VGA / 비디오

### FreeVGA Project

VGA 레지스터 레벨 프로그래밍의 최고 무료 레퍼런스. CRT 컨트롤러, 시퀀서, 그래픽스 컨트롤러,
어트리뷰트 컨트롤러 등 모든 레지스터 그룹, 텍스트/그래픽스 모드, 디스플레이 메모리 구조,
하드웨어 커서를 다룬다.

- **링크**:
  - http://www.osdever.net/FreeVGA/vga/vga.htm
  - Stanford 미러: https://www.scs.stanford.edu/10wi-cs140/pintos/specs/freevga/home.htm

### VESA BIOS Extension (VBE) Core Functions Standard

INT 10h 확장(AH=4Fh)으로 표준 VGA를 넘어서는 SVGA 모드를 지원한다.
모드 열거, 모드 설정, 리니어 프레임버퍼, 디스플레이 시작 주소, 보호모드 진입점을 다룬다.

- **발행**: VESA (Video Electronics Standards Association)
- **버전**: VBE 2.0 (1994) / VBE 3.0 (1998)
- **링크**:
  - VBE 3.0: https://pdos.csail.mit.edu/6.828/2018/readings/hardware/vbe3.pdf
  - VBE 2.0: https://www.phatcode.net/res/221/files/vbe20.pdf

### Programmer's Guide to the EGA, VGA, and Super VGA Cards (3rd Ed.)

VGA 프로그래밍의 정석 서적. EGA/VGA/SVGA 레지스터, 디스플레이 모드, 그래픽스 프로세서,
다운로드 폰트, 컬러 처리, BIOS 콜을 다루며 70개 이상의 C/어셈블리 예제를 포함한다.

- **저자**: Richard F. Ferraro
- **출판**: Addison-Wesley, 1994
- **링크**: https://archive.org/details/programmers-guide-to-the-ega-vga-and-super-vga-cards-1994

---

## 5. 키보드 (PS/2, 8042, 스캔코드)

### PS/2 Keyboard — OSDev Wiki

스캔코드 세트 1/2/3, 8042 PS/2 컨트롤러 인터페이스, 키보드 명령, 세트 간 변환을 다루는
종합 레퍼런스. 키보드가 내부적으로 세트 2를 사용하고 8042가 세트 1로 변환하는 과정을 설명한다.

- **링크**: https://wiki.osdev.org/PS/2_Keyboard

### "8042" PS/2 Controller — OSDev Wiki

키보드/마우스 컨트롤러 상세 레퍼런스. 명령 포트(0x64), 데이터 포트(0x60), 상태 레지스터,
컨트롤러 명령, 듀얼 포트(키보드+마우스) 동작을 다룬다.

- **링크**: https://wiki.osdev.org/%228042%22_PS/2_Controller

### The AT-PS/2 Keyboard Interface

물리적/논리적 키보드 프로토콜 상세 기술 문서. 클록/데이터 시그널링, 스캔코드 세트,
명령/응답 시퀀스, 타이프매틱 레이트 프로그래밍을 다룬다.

- **저자**: Adam Chapweske, 2001
- **링크**: https://www.tayloredge.com/reference/Interface/atkeyboard.pdf

### PS/2 Scan Code Translation Tables

세 가지 스캔코드 세트의 모든 Make/Break 코드를 정리한 완전한 테이블.
구현 시 직접 조회 참조용.

- **링크**: https://www.vetra.com/scancodes.html

---

## 6. 디스크 (INT 13h, ATA)

### BIOS Enhanced Disk Drive Specification (EDD) 3.0

INT 13h 확장(함수 41h-48h)을 정의한다. CHS를 LBA로 대체하여 8GB 이상 디스크를 지원한다.
패킷 기반 호출 규약, 드라이브 파라미터 테이블, EDD 디바이스 패스 정보를 다룬다.

- **발행**: Phoenix Technologies (원래 IBM/Microsoft, 1992)
- **버전**: 3.0 Rev 0.8 (March 1998)
- **링크**:
  - http://www.o3one.org/hwdocs/bios_doc/bios_specs_edd30.pdf
  - Internet Archive: https://archive.org/details/specs-edd30

### ATA/ATAPI Specifications (T13 Committee)

IDE/ATA 디스크 인터페이스 공식 표준. IDENTIFY DEVICE, READ/WRITE SECTORS 등 명령 세트,
레지스터 파일, PIO/DMA 전송 모드, ATAPI 패킷 명령을 정의한다.

- **발행**: INCITS Technical Committee T13
- **링크**:
  - 공식: https://www.t13.org/standards-published
  - 실용 가이드: https://www.cs.utexas.edu/~dahlin/Classes/UGOS/reading/ide.html

---

## 7. 사운드 (Sound Blaster 16, OPL3)

### Sound Blaster Series Hardware Programming Guide

Creative Labs 공식 프로그래밍 레퍼런스. SB 1.x/Pro/SB16의 DSP 명령, 믹서 칩 레지스터,
MIDI 포트, 8비트/16비트 PCM DMA 전송, 자동 초기화 DMA 모드, DSP 버전 감지를 다룬다.

- **발행**: Creative Technology Ltd., 1993-1996
- **링크**: https://pdos.csail.mit.edu/6.828/2018/readings/hardware/SoundBlaster.pdf

### Yamaha YMF262 / OPL3 FM Synthesizer Programming Guide

OPL3 FM 합성 칩 레지스터 레벨 프로그래밍 레퍼런스. 듀얼 레지스터 세트(포트 388h-38Bh),
오퍼레이터 설정, 2-op/4-op 채널 모드, 웨이브폼 선택, ADSR 엔벨로프, OPL3 고유 기능
(스테레오 패닝, 신규 웨이브폼)을 다룬다.

- **링크**:
  - 프로그래밍 가이드: http://www.asvcorp.ru/darch/docs/sound/opl3/index.html
  - YMF262 데이터시트 (Yamaha, 1991): https://www.bitsavers.org/components/yamaha/YMF262_199110.pdf

### Programming the AdLib/Sound Blaster FM Music Chips

OPL2/OPL3 프로그래밍 실용 가이드. 레지스터 설명과 예제 코드 포함.
1990년대 데모씬/게임 개발 커뮤니티에서 널리 사용되었다.

- **저자**: Jeffrey S. Lee
- **링크**: http://www.shipbrook.net/jeff/sb.html

---

## 8. DOS 내부구조

### Microsoft MS-DOS Programmer's Reference

모든 INT 21h 서브펑션의 공식 Microsoft 레퍼런스. 파일 I/O(핸들/FCB), 메모리 관리(MCB),
프로세스 관리(PSP, EXEC), 캐릭터 디바이스 I/O, 디렉토리 서비스를 다룬다.

- **발행**: Microsoft Press, 1991 (DOS 6까지)
- **링크**: https://archive.org/details/isbn_9781556153297

### Undocumented DOS (2nd Edition)

실제 소프트웨어가 의존하는 비문서화 DOS 데이터 구조와 함수를 공개한다.
List of Lists, SFT(System File Table), CDS(Current Directory Structure), 비문서화 PSP 필드,
MCB 체인 내부 구조, DOS Swappable Data Area 등.

- **저자**: Andrew Schulman 외
- **출판**: Addison-Wesley, 1994
- **링크**:
  - PDF: https://vtda.org/books/Computing/Programming/UndocumentedDOS.pdf
  - 관련 사이트: http://www.fysnet.net/undoc.htm

### Programmer's Technical Reference for MSDOS and the IBM PC

DOS 내부구조, INT 21h 함수, 디바이스 드라이버 아키텍처, EXE/COM 파일 포맷을 다루는
온라인 레퍼런스.

- **링크**: http://www.o3one.org/hwdocs/bios_doc/dosref22.html

---

## 9. x86 리얼 모드 / CPU

### Intel 80386 Programmer's Reference Manual

리얼 모드 동작, 세그먼트 주소 지정, 보호 모드, V86 모드, 명령어 세트를 정의한다.
Chapter 14가 리얼 모드 동작 및 8086/8088 호환성을 다룬다.

- **발행**: Intel Corporation, 1986
- **링크**: https://pdos.csail.mit.edu/6.828/2018/readings/i386/toc.htm (HTML)

### x86 메모리 맵 — OSDev Wiki

컨벤셔널 메모리 맵: IVT(0000:0000), BDA(0040:0000), 컨벤셔널 메모리,
비디오 메모리(A000:0000-B000:FFFF), ROM 영역(C000:0000-F000:FFFF), BIOS(F000:0000).

- **링크**: https://wiki.osdev.org/Memory_Map_(x86)

### Interrupt Vector Table — OSDev Wiki

물리 주소 0x0000-0x03FF의 256개 IVT 엔트리. 표준 BIOS 인터럽트 벡터 할당 목록.

- **링크**: https://wiki.osdev.org/Interrupt_Vector_Table

---

## 10. PCI

### PCI BIOS Specification, Revision 2.1

리얼 모드(INT 1Ah, AH=B1h) 및 32비트 보호 모드(BIOS32 Service Directory)에서의
PCI 소프트웨어 인터페이스. PCI 디바이스 열거, 설정 공간 읽기/쓰기, IRQ 라우팅을 다룬다.

- **발행**: PCI Special Interest Group, August 1994
- **링크**: http://www.o3one.org/hwdocs/bios_doc/pci_bios_21.pdf

---

## 11. 부팅 과정

### BIOS Boot Specification (BBS) 1.01

IPL(Initial Program Load) 부팅 디바이스 우선순위, BCV(Boot Connection Vector) 처리,
옵션 ROM 초기화 순서, INT 19h 부팅 시퀀스를 표준화한다.

- **발행**: Compaq / Phoenix Technologies / Intel, January 1996
- **링크**: https://www.scs.stanford.edu/nyu/04fa/lab/specsbbs101.pdf

---

## 12. 종합 서적

### System BIOS for IBM PC/XT/AT Computers and Compatibles (2nd Ed.)

**BIOS 개발자의 바이블**. Phoenix Technologies 엔지니어들이 집필. 모든 BIOS 디바이스
서비스(비디오, 디스크, 키보드, 프린터, 시리얼, 시간, 시스템 서비스)를 상세히 다룬다.

- **저자**: Phoenix Technologies
- **출판**: Addison-Wesley, 1989
- **ISBN**: 0-201-51806-6
- **링크**: https://archive.org/details/System_BIOS_for_IBM_PC-XT-AT_Computersand_Compatibles_Phoenix

### The Undocumented PC (2nd Edition)

비문서화 I/O 포트, CPU 명령, 고정 메모리 영역, BIOS 함수를 공개한다.
실제 소프트웨어가 종종 비문서화 동작에 의존하므로 호환성 구현에 필수.

- **저자**: Frank van Gilluwe
- **출판**: Addison-Wesley, 1996
- **ISBN**: 0-201-47950-8
- **링크**: https://archive.org/details/The_Undocumented_PC_Second_Edition_Frankvan_Gilluwe

### Programmer's Guide to the AMIBIOS

AMI BIOS의 모든 ISA/EISA 시스템 BIOS 함수, PCI BIOS, APM, PCMCIA Socket Services 문서.
Phoenix 서적과 다른 관점에서의 BIOS 구현 참조.

- **발행**: American Megatrends, 1993
- **ISBN**: 0-07-001561-9

---

## 13. 종합 참조 사이트

### OSDev Wiki — Technical Specifications

OS/BIOS 개발에 필요한 데이터시트, 스펙, 레퍼런스 링크 큐레이션.
Intel CPU 매뉴얼, BIOS/UEFI 스펙, PCI, ATA 등.

- **링크**: https://wiki.osdev.org/Technical_Specifications

### Davmac's PC Hardware Programming Encyclopaedia

8259 PIC, 8254 PIT, 8042 키보드 컨트롤러, DMA, CMOS/RTC 등 표준 PC 하드웨어의
프로그래밍 예제 포함 레퍼런스.

- **링크**: https://davmac.org/osdev/index.html

### IBM PC BIOS Source Code (Reconstructed)

IBM Technical Reference 매뉴얼에서 추출한 원본 1981-82 IBM PC BIOS 어셈블리 소스코드 복원본.
각 인터럽트 서비스의 실제 구현 방식을 이해하는 데 유용하다.

- **저자**: Phil Spilindrini (복원)
- **링크**: https://github.com/philspil66/IBM-PC-BIOS

---

## 14. 우선순위 가이드

OS Adapter 프로젝트 구현 시 참조 우선순위:

| 순위 | 문서 | 용도 |
|------|------|------|
| 1 | Ralf Brown's Interrupt List | 모든 INT 콜의 일상적 레퍼런스 |
| 2 | System BIOS (Phoenix 서적) | BIOS 구현자의 교과서 |
| 3 | IBM PS/2 BIOS Interface Tech Ref | BDA 레이아웃, 인터럽트 스펙 공식 정의 |
| 4 | FreeVGA + Ferraro VGA 서적 | VGA 에뮬레이션 |
| 5 | SB16 Programming Guide + OPL3 | 사운드 에뮬레이션 |
| 6 | EDD 3.0 Specification | INT 13h 확장 |
| 7 | Intel 칩 데이터시트 (8259A, 8254, 8237) | 하드웨어 에뮬레이션 |
| 8 | Undocumented DOS + MS-DOS Ref | DOS 호환성 |
| 9 | The Undocumented PC | 비문서화 동작 의존 소프트웨어 대응 |
