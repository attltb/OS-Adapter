; installer/windows/os-adapter.iss — «OS Adapter Setup» for Windows (Inno Setup 6) · DESIGN-INSTALL-LAYOUT.md 3 단계.
;
; The wizard frame (pages, languages, uninstall entry, signing) is Inno's; the work is the installer
; core's helper, osa-install.exe (src/install · osi_win.c), run elevated (this setup is admin):
;   ① this computer  osa-install install --payload {app}\payload --dest <folder>
;                    (the install folder + our GRUB on the ESP + a firmware entry, LAST: Windows starts as before ·
;                    §own-grub 2026-12-18)
;                    installed already (osa-install there · §ins-change · one per computer): the same command on that
;                    folder («change») · or  osa-install move --from <folder> --dest <new>  (§ins-move)
;   ② boot USB       osa-install usb --device \\.\PhysicalDriveN --payload {app}\payload --yes   (ERASES the stick)
;   ③ bundle only    osa-install bundle --dest <an install folder>
;   uninstall        osa-install uninstall  (the boot entry and our ESP folder; the install folder stays)
; First run on Windows 2026-11-25 (Windows 10 VM · Inno Setup 7.1.1): ① install · uninstall · §mok — tools/win10-vm.sh.
;
; Build:  ISCC.exe /DSrc=<repo>\build installer\windows\os-adapter.iss
;         (needs Src\win\osa-install.exe — the mingw build — and Src\payload — make install-payload)

#ifndef Src
  #define Src "..\..\build"
#endif
; the version = the payload's VERSION (written from src/ui/version.h — the one place)
#define VerFile FileOpen(Src + "\payload\VERSION")
#define AppVer Trim(FileRead(VerFile))
#expr FileClose(VerFile)

[Setup]
AppId={{6F3C2B1E-0A57-4E4B-9C1F-05A0DA70E7A1}
AppName=OS Adapter
AppVersion={#AppVer}
AppPublisher=OS Adapter Project
DefaultDirName={autopf}\OS Adapter
; the bundle's own place is not a choice — the only folder the user picks is the install folder (our page)
DisableDirPage=yes
DisableProgramGroupPage=yes
PrivilegesRequired=admin
; x64os, not x64compatible: an ARM64 Windows runs x64 programs, but OS Adapter itself (an x86-64 Linux appliance)
; cannot start on that computer — refuse rather than install something that never boots
ArchitecturesAllowed=x64os
ArchitecturesInstallIn64BitMode=x64os
OutputDir={#Src}\win
OutputBaseFilename=os-adapter-{#AppVer}-setup
Compression=lzma2/max
SolidCompression=yes
WizardStyle=modern
UninstallDisplayName=OS Adapter
; the icons: resources/icons (tools/make-icons.py) · the uninstaller's own: UninstallerIcon below
SetupIconFile=..\..\resources\icons\os-adapter-setup.ico
WizardSmallImageFile=..\..\resources\icons\os-adapter-setup.png
UninstallDisplayIcon={app}\osa-manager.exe

[Languages]
Name: "en"; MessagesFile: "compiler:Default.isl"
Name: "ko"; MessagesFile: "compiler:Languages\Korean.isl"

[Messages]
; ── Inno 의 기본 문구 가운데 우리 화면에 나오는 것 (2026-12-26 사용자: 다른 설치기들과 비교해 다듬기) ──
;   «OS Adapter을(를)» 을 없애고, 목적 (설치 · 변경 · 옮기기 · USB · 관리 프로그램만) 어느 것에도 맞는 말로.
;   목적마다 다른 말 (준비 완료의 부제와 단추 · 끝 페이지) 은 아래 CustomMessages 의 Ready… · Done… (CurPageChanged 가 넣는다).
ko.SetupAppTitle=OS Adapter 설치
ko.SetupWindowTitle=%1 설치
ko.SelectLanguageLabel=이 설치 프로그램의 언어를 고르세요.
ko.BrowseDialogLabel=아래 목록에서 폴더를 고른 뒤 "확인"을 클릭하세요.
en.ExitSetupMessage=Setup is not finished yet. Exit now?%n%nYou can run Setup again at any time to start over.
ko.ExitSetupMessage=설치가 아직 끝나지 않았습니다. 지금 종료할까요?%n%n나중에 설치 프로그램을 다시 실행하면 처음부터 다시 할 수 있습니다.
ko.WizardReady=준비 완료
en.ReadyLabel2a=Check the details below. To change anything, click Back.
ko.ReadyLabel2a=아래 내용을 확인하세요. 바꿀 것이 있으면 "뒤로"를 클릭하세요.
en.InstallingLabel=Please wait until Setup is finished.
ko.InstallingLabel=끝날 때까지 잠시만 기다려 주세요.
ko.StatusExtractFiles=파일을 복사하는 중...
ko.StatusRollback=변경한 내용을 되돌리는 중...
ko.ClickFinish="마침"을 클릭하면 설치 프로그램이 끝납니다.
ko.SetupAborted=설치를 끝내지 못했습니다.%n%n문제를 해결한 뒤 설치 프로그램을 다시 실행하세요.
en.ConfirmUninstall=Remove %1 from this computer?%n%nInstall folders with machines and disks are kept.
ko.ConfirmUninstall=이 컴퓨터에서 OS Adapter를 제거할까요?%n%n머신과 디스크가 든 설치 폴더는 지우지 않고 남겨 둡니다.
ko.WizardUninstalling=제거 중
ko.UninstallStatusLabel=OS Adapter를 제거하는 동안 잠시만 기다려 주세요.
ko.StatusUninstalling=OS Adapter를 제거하는 중...
ko.UninstalledAll=OS Adapter를 제거했습니다.
ko.UninstalledMost=OS Adapter를 제거했습니다.%n%n일부 파일은 지우지 못했습니다. 직접 지워도 됩니다.
ko.UninstalledAndNeedsRestart=OS Adapter 제거를 마치려면 컴퓨터를 다시 시작해야 합니다.%n%n지금 다시 시작할까요?

[CustomMessages]
; ── 글 (2026-12-21 사용자: «한글 설명이 조잡하다» → 한국어로 처음부터 다시 씀) ──
;   규칙: 용어는 «Windows» · «설치 폴더» · «부팅 메뉴» · «드라이브» 로 하나씩.  마침표 뒤 한 칸.  가운뎃점 나열 대신 쉼표.
;   선택지는 짧은 제목 + 그 아래 설명 (설명은 %n 으로 직접 줄을 나눈다 — 자동 줄바꿈이 낱말 가운데서 끊지 않게).
;   변수 뒤에 조사를 붙이지 않는다 («%1의» 만 — 받침과 무관).
;   설치된 것을 «설치» 라고 부르지 않는다 («관리할 설치» ✗ → «관리할 OS Adapter» · «설치 폴더») · 단추 이름은 "따옴표" 로 ·
;   진행 상태는 «…하는 중...» · 리눅스 설치기 (po/ko.po) 에 같은 뜻의 글이 있으면 그 말로 (2026-12-26).
en.ProbeCaption=OS Adapter Setup
ko.ProbeCaption=OS Adapter 설치
en.ProbeText=Looking for an OS Adapter installed on this computer.%nOne moment, please.
ko.ProbeText=이 컴퓨터에 설치된 OS Adapter를 찾고 있습니다.%n잠시만 기다려 주세요.

en.PurposeTitle=How to install
ko.PurposeTitle=설치 방법
en.PurposeSub=Choose how to install OS Adapter.
ko.PurposeSub=OS Adapter를 어떻게 설치할지 고르세요.
en.PurposeThis=Install on this computer
ko.PurposeThis=이 컴퓨터에 설치
en.PurposeThisDesc=OS Adapter can then be chosen in the boot menu when the computer starts.%nWindows starts as it does now.
ko.PurposeThisDesc=컴퓨터를 켤 때 부팅 메뉴에서 OS Adapter를 고를 수 있게 됩니다.%nWindows는 지금처럼 시작합니다.
en.PurposeUsb=Install on a removable drive
ko.PurposeUsb=이동식 드라이브에 설치
en.PurposeUsbDesc=Start OS Adapter on any computer from a USB stick, an external SSD or the like.%nThis computer is not changed. Everything on the drive is erased.
ko.PurposeUsbDesc=USB 메모리나 외장 SSD 등으로 어느 컴퓨터에서나 OS Adapter를 시작합니다.%n이 컴퓨터는 바뀌지 않습니다. 드라이브의 내용은 모두 지워집니다.
en.PurposeBundle=Install the management programs only
ko.PurposeBundle=관리 프로그램만 설치
en.PurposeBundleDesc=Manage, from this Windows, an OS Adapter installed from another operating%nsystem or on a removable drive.
ko.PurposeBundleDesc=다른 운영체제에서 설치했거나 이동식 드라이브에 있는 OS Adapter를%n이 Windows에서 관리할 수 있게 합니다.

en.ManagerComment=Manage the machines, their settings and disks from Windows
ko.ManagerComment=머신과 설정, 디스크를 Windows에서 관리합니다
en.ManagerName=Machine Manager (OS Adapter)
ko.ManagerName=머신 관리 (OS Adapter)
en.DisksName=Disk Mounter (OS Adapter)
ko.DisksName=디스크 연결 (OS Adapter)
en.DisksComment=Connect a machine's hard disks to Windows
ko.DisksComment=머신의 하드 디스크를 Windows에 연결합니다

en.ThereTitle=Already installed
ko.ThereTitle=이미 설치되어 있습니다
en.ThereSub=OS Adapter is installed on this computer. Choose what to do.
ko.ThereSub=이 컴퓨터에 OS Adapter가 설치되어 있습니다. 무엇을 할지 고르세요.
en.InfoWhere=Location:
ko.InfoWhere=위치:
en.InfoVer=Version:
ko.InfoVer=버전:
en.InfoSize=Size:
ko.InfoSize=크기:
en.PlaceOs=%2 in %1
ko.PlaceOs=%1의 %2
en.PlaceDisk=%3 on disk %1, partition %2
ko.PlaceDisk=디스크 %1의 파티션 %2에 있는 %3
en.PlaceNote=disk %1, partition %2 (a Linux file system)
ko.PlaceNote=디스크 %1의 파티션 %2 (리눅스 파일 시스템)
en.ThereChange=Change
ko.ThereChange=변경
en.ThereChangeDesc=Update it to this version.%nIts machines, disks and settings are kept.
ko.ThereChangeDesc=이 버전으로 업데이트합니다.%n머신과 디스크, 설정은 그대로 유지됩니다.
en.ThereMove=Move to another drive
ko.ThereMove=다른 드라이브로 옮기기
en.ThereMoveDesc=Move everything, machines and disks included, to another drive.%nThe old folder stays until you delete it.
ko.ThereMoveDesc=머신과 디스크까지 모두 다른 드라이브로 옮깁니다.%n원래 폴더는 직접 지우기 전까지 남겨 둡니다.
en.ThereRemove=Remove
ko.ThereRemove=제거
en.ThereRemoveDesc=Take OS Adapter out of the boot menu.%nThe install folder with the machines and disks is kept.
ko.ThereRemoveDesc=부팅 메뉴에서 OS Adapter를 뺍니다.%n머신과 디스크가 든 설치 폴더는 지우지 않고 남겨 둡니다.
en.ThereBundleDesc=Manage its machines and disks from this Windows.%nThe installation and the boot menu are not changed.
ko.ThereBundleDesc=이 Windows에서 머신과 디스크를 관리할 수 있게 합니다.%n설치된 OS Adapter와 부팅 메뉴는 바뀌지 않습니다.
en.ThereRemoveBundle=Remove the management programs
ko.ThereRemoveBundle=관리 프로그램 제거
en.ThereRemoveBundleDesc=Removes them from this Windows only.%nOS Adapter stays installed and in the boot menu.
ko.ThereRemoveBundleDesc=이 Windows에서 관리 프로그램만 제거합니다.%nOS Adapter와 부팅 메뉴는 그대로 남습니다.
en.LeftTitle=An earlier install folder is here
ko.LeftTitle=이전 설치 폴더가 있습니다
en.LeftSub=The install folder of an OS Adapter removed earlier is still on this computer.
ko.LeftSub=예전에 제거한 OS Adapter의 설치 폴더가 남아 있습니다. 무엇을 할지 고르세요.
en.LeftUse=Install into this folder again
ko.LeftUse=이 폴더에 다시 설치
en.LeftUseDesc=Its machines, disks and settings are used as they are.
ko.LeftUseDesc=안에 있는 머신과 디스크, 설정을 그대로 이어서 씁니다.
en.LeftOther=Install into a new folder
ko.LeftOther=다른 폴더에 새로 설치
en.LeftOtherDesc=This folder is left untouched.
ko.LeftOtherDesc=이 폴더는 건드리지 않고 그대로 둡니다.

en.GuideTitleChange=This installation cannot be changed from Windows
ko.GuideTitleChange=Windows에서는 변경할 수 없습니다
en.GuideSubLinux=Its install folder is in a place Windows cannot read.
ko.GuideSubLinux=설치 폴더가 Windows에서 읽을 수 없는 곳에 있습니다.
en.GuideWhyLinux=OS Adapter is installed in %1.%nThat folder is on a Linux file system, which Windows can neither read nor change.
ko.GuideWhyLinux=OS Adapter는 %1에 설치되어 있습니다.%n이 폴더는 리눅스 파일 시스템에 있어서 Windows에서는 읽거나 바꿀 수 없습니다.
en.GuideHowChangeHead=To change it
en.GuideHowChange=1.  Restart the computer and choose %1 in the boot menu.%n2.  There, run the OS Adapter setup and choose Change.
ko.GuideHowChangeHead=변경하는 방법
ko.GuideHowChange=1.  컴퓨터를 다시 시작하고 부팅 메뉴에서 %1 항목을 고릅니다.%n2.  그 운영체제에서 OS Adapter 설치 프로그램을 실행해 변경합니다.
en.GuideWinHead=To manage it from Windows as well
en.GuideWin=In that operating system's OS Adapter setup, move the installation to an NTFS or exFAT drive.%nAfter that, this setup can change it.
ko.GuideWinHead=Windows에서도 관리하려면
ko.GuideWin=그 운영체제의 OS Adapter 설치 프로그램에서 설치 폴더를 NTFS나 exFAT 드라이브로 옮기세요.%n그러면 이 설치 프로그램에서도 변경할 수 있습니다.
en.GuideClose=Close
ko.GuideClose=닫기
en.AnOs=the other operating system
ko.AnOs=다른 운영체제
en.RemoveAsk=Remove OS Adapter?%n%nIt is taken out of the boot menu. The install folder (%1) with its machines and disks is kept.
ko.RemoveAsk=OS Adapter를 제거할까요?%n%n부팅 메뉴에서 OS Adapter가 빠집니다.%n설치 폴더(%1)의 머신과 디스크는 지우지 않고 남겨 둡니다.
en.RemoveOtherAsk=Remove OS Adapter?%n%nIt was not installed from this Windows.%nIt is taken out of the boot menu. The install folder (%1) with its machines and disks is kept.
ko.RemoveOtherAsk=OS Adapter를 제거할까요?%n%n이 Windows에서 설치한 OS Adapter가 아닙니다.%n부팅 메뉴에서 OS Adapter가 빠집니다.%n설치 폴더(%1)의 머신과 디스크는 지우지 않고 남겨 둡니다.
en.RemovedOther=OS Adapter was removed from the boot menu.%n%nThe install folder is still there:%n%1
ko.RemovedOther=부팅 메뉴에서 OS Adapter를 제거했습니다.%n%n설치 폴더는 그대로 남아 있습니다.%n%1
en.RemoveOtherFail=OS Adapter could not be removed from the boot menu.%n%n%1
ko.RemoveOtherFail=부팅 메뉴에서 OS Adapter를 제거하지 못했습니다.%n%n%1
en.RemoveBundleAsk=Remove the management programs from this Windows?%n%nOS Adapter (%1) stays installed and in the boot menu.
ko.RemoveBundleAsk=이 Windows에서 관리 프로그램을 제거할까요?%n%nOS Adapter(%1)와 부팅 메뉴는 그대로 남습니다.
en.RemovedBundle=The management programs were removed.
ko.RemovedBundle=관리 프로그램을 제거했습니다.

en.FindTitle=OS Adapter to manage
ko.FindTitle=관리할 OS Adapter
en.FindText=Choose the installation to manage from this Windows.%nNothing in it and nothing in the boot menu is changed.
ko.FindText=이 Windows에서 관리할 OS Adapter를 고르세요.%n설치 폴더의 내용과 부팅 메뉴는 바뀌지 않습니다.
en.FindEmptySub=There is no installation this Windows can manage.
ko.FindEmptySub=이 Windows에서 관리할 수 있는 OS Adapter가 없습니다.
en.FindNone=No OS Adapter install folder was found on this computer.
ko.FindNone=이 컴퓨터에서 OS Adapter 설치 폴더를 찾지 못했습니다.
en.FindNoneHead=If it is installed
ko.FindNoneHead=설치되어 있다면
en.FindNoneHow=On a removable drive: connect the drive and run this setup again.%nOn another drive: make sure Windows can open that drive (NTFS, exFAT or FAT).
ko.FindNoneHow=이동식 드라이브에 있다면 드라이브를 연결한 뒤 이 설치 프로그램을 다시 실행하세요.%n다른 드라이브에 있다면 그 드라이브를 Windows에서 열 수 있는지(NTFS, exFAT, FAT) 확인하세요.
en.FindLinux=OS Adapter is installed in %1.%nThat folder is on a Linux file system, which Windows cannot manage.
ko.FindLinux=OS Adapter는 %1에 설치되어 있습니다.%n이 폴더는 리눅스 파일 시스템에 있어서 Windows에서 관리할 수 없습니다.
en.FindLinuxHead=To manage it from Windows as well
ko.FindLinuxHead=Windows에서도 관리하려면
en.FindLinuxHow=1.  Restart the computer and choose %1 in the boot menu.%n2.  In its OS Adapter setup, move the installation to an NTFS or exFAT drive.%n3.  Come back to Windows and run this setup again.
ko.FindLinuxHow=1.  컴퓨터를 다시 시작하고 부팅 메뉴에서 %1 항목을 고릅니다.%n2.  그 운영체제의 OS Adapter 설치 프로그램에서 설치 폴더를 NTFS나 exFAT 드라이브로 옮깁니다.%n3.  Windows로 돌아와 이 설치 프로그램을 다시 실행합니다.
en.MemoBundle=OS Adapter to manage (not changed):
ko.MemoBundle=관리할 OS Adapter (바뀌지 않음):

en.VolTitle=Install folder
ko.VolTitle=설치 폴더
en.VolSub=Choose the folder to install OS Adapter in.
ko.VolSub=OS Adapter를 설치할 폴더를 고르세요.
en.VolText=Machines and their disk images are kept in this folder, so choose a drive with plenty of free space.%nA BitLocker-encrypted drive cannot be used.
ko.VolText=머신과 디스크 이미지가 이 폴더에 저장되므로 여유 공간이 넉넉한 드라이브를 고르세요.%nBitLocker로 암호화된 드라이브는 쓸 수 없습니다.
en.VolBad=OS Adapter cannot be installed on this drive:
ko.VolBad=이 드라이브에는 OS Adapter를 설치할 수 없습니다:
; the helper's reasons (osi_vol_state_text · osi_core.c) in words — VolWhy below
en.VolWhyMount=It is not mounted.
ko.VolWhyMount=마운트되어 있지 않습니다.
en.VolWhyRo=It is read-only.
ko.VolWhyRo=읽기 전용입니다.
en.VolWhyCrypt=It is encrypted and cannot be read when the computer starts.
ko.VolWhyCrypt=암호화되어 있어서 컴퓨터를 켤 때 읽을 수 없습니다.
en.VolWhyFs=Its file system is not supported.
ko.VolWhyFs=지원하지 않는 파일 시스템입니다.
en.VolWhyUsb=It is a removable drive. Go back and choose "Install on a removable drive".
ko.VolWhyUsb=이동식 드라이브입니다. 이동식 드라이브에는 "이동식 드라이브에 설치"를 골라 설치하세요.
en.VolWhyOther=OS Adapter cannot start from it.
ko.VolWhyOther=OS Adapter를 시작할 수 없는 드라이브입니다.
en.MoveSub=Choose the folder to move OS Adapter to.
ko.MoveSub=OS Adapter를 옮겨 갈 폴더를 고르세요.
en.MoveText=It must be on another drive, with plenty of free space.%nThe machines, disks, settings and the CD and floppy images they use are all copied and checked before the boot menu changes.
ko.MoveText=다른 드라이브에 있는 폴더여야 하고, 여유 공간이 넉넉해야 합니다.%n머신과 디스크, 설정, 머신이 쓰던 CD와 플로피 이미지까지 모두 복사하고 확인한 뒤에 부팅 메뉴를 바꿉니다.

en.UsbTitle=Removable drive
ko.UsbTitle=이동식 드라이브
en.UsbText=Choose the removable drive to install on: a USB stick, an external SSD or the like. Everything on it will be erased.
ko.UsbText=설치할 이동식 드라이브(USB 메모리, 외장 SSD 등)를 고르세요. 안의 내용은 모두 지워집니다.
en.UsbNone=No removable drive is connected.
ko.UsbNone=연결된 이동식 드라이브가 없습니다.
en.UsbNoneSub=Connect a USB stick or an external SSD, then run this setup again.
ko.UsbNoneSub=USB 메모리나 외장 SSD를 연결한 뒤 이 설치 프로그램을 다시 실행하세요.
en.UsbConfirm=Erase everything on this drive and install OS Adapter on it?%n%n%1
ko.UsbConfirm=이 드라이브의 내용을 모두 지우고 OS Adapter를 설치할까요?%n%n%1
en.MemoFolder=Install folder:
ko.MemoFolder=설치 폴더:
en.MemoUsb=Removable drive to install on (everything on it is erased):
ko.MemoUsb=설치할 이동식 드라이브 (내용이 모두 지워짐):

en.MokTitle=Secure Boot
ko.MokTitle=보안 부팅
en.MokSub=Secure Boot is on on this computer.
ko.MokSub=이 컴퓨터는 보안 부팅(Secure Boot)이 켜져 있습니다.
en.MokText=To start OS Adapter, this computer has to register OS Adapter's certificate once.%n%nThe first time you choose OS Adapter in the boot menu, a blue 'MOK management' screen appears. Choose Enroll MOK, Continue and Yes, then type the password you set here.
ko.MokText=OS Adapter를 시작하려면 이 컴퓨터에 OS Adapter의 인증서를 한 번 등록해야 합니다.%n%n부팅 메뉴에서 OS Adapter를 처음 고르면 파란색 'MOK management' 화면이 나옵니다. 거기서 Enroll MOK, Continue, Yes를 차례로 고르고 여기서 정한 암호를 입력하세요.
en.MokPw=Password to type there (used once):
ko.MokPw=등록할 때 입력할 암호 (한 번만 씀):
en.MokAgain=Confirm the password:
ko.MokAgain=암호 확인:
en.MokShort=The password needs at least 4 characters.
ko.MokShort=암호는 4자 이상이어야 합니다.
en.MokDiffer=The two passwords are different.
ko.MokDiffer=두 암호가 서로 다릅니다.
en.MokAscii=Use only English letters, digits and symbols: that screen takes an English keyboard only.
ko.MokAscii=암호에는 영문자, 숫자, 기호만 쓸 수 있습니다. 등록 화면에서는 영문 자판으로만 입력할 수 있기 때문입니다.
; an unsigned build with Secure Boot on: said on the first page, in the place of the choice's description · the box = Next all the same
en.SbUnsignedDesc=This computer has Secure Boot on, and this test build of OS Adapter%nis not signed for it. Turn Secure Boot off to install it here.
ko.SbUnsignedDesc=이 컴퓨터는 보안 부팅(Secure Boot)이 켜져 있어, 서명되지 않은 이 시험용 빌드를%n설치할 수 없습니다. 설치하려면 보안 부팅을 끄세요.
en.SbUnsigned=This computer has Secure Boot on, and this test build of OS Adapter is not signed for it. Installed like this, OS Adapter would not start.%n%nTurn Secure Boot off in the computer's firmware settings, then run this setup again. If Windows uses BitLocker, have its recovery key ready first: Windows may ask for it.
ko.SbUnsigned=이 컴퓨터는 보안 부팅(Secure Boot)이 켜져 있는데, 이 OS Adapter는 서명되지 않은 시험용 빌드입니다. 이대로 설치하면 OS Adapter가 시작되지 않습니다.%n%n컴퓨터의 펌웨어 설정에서 보안 부팅을 끈 다음, 설치 프로그램을 다시 실행하세요. BitLocker를 쓰고 있다면 Windows가 복구 키를 물을 수 있으니 먼저 준비해 두세요.
en.SbUntrusted=Secure Boot is on, but this computer does not trust the certificate OS Adapter's boot loader is signed with (%1, the Microsoft third-party UEFI CA). Installed like this, OS Adapter would not start.%n%nIn the firmware settings, allow that certificate (often 'Allow Microsoft 3rd Party UEFI CA') or turn Secure Boot off, then run this setup again. You can also install on a removable drive instead.
ko.SbUntrusted=이 컴퓨터는 보안 부팅이 켜져 있지만, OS Adapter 부트 로더에 서명한 인증서(%1, Microsoft 타사 UEFI CA)를 신뢰하지 않습니다. 이대로 설치하면 OS Adapter가 시작되지 않습니다.%n%n펌웨어 설정에서 이 인증서를 허용하거나(보통 'Allow Microsoft 3rd Party UEFI CA') 보안 부팅을 끈 다음, 설치 프로그램을 다시 실행하세요. 이동식 드라이브에 설치해 쓰는 방법도 있습니다.
en.BlSuspended=Windows now starts directly again, not through GRUB. For this, BitLocker is suspended until the next restart only; Windows turns it back on then. The drive stays encrypted.
ko.BlSuspended=이제 Windows가 GRUB을 거치지 않고 바로 시작합니다. 이를 위해 BitLocker를 다음 재시작 때까지만 일시 중단했습니다. 재시작하면 Windows가 BitLocker를 다시 켜며, 드라이브 암호화는 그대로 유지됩니다.
en.MemoMok=Secure Boot:
ko.MemoMok=보안 부팅:
en.MemoMokEnrollKeep=The certificate is registered the first time you choose OS Adapter in the boot menu (blue 'MOK management' screen).
ko.MemoMokEnrollKeep=부팅 메뉴에서 OS Adapter를 처음 고를 때 인증서를 등록합니다 (파란색 'MOK management' 화면).
en.MokNextKeep=The first time you choose OS Adapter in the boot menu, a blue 'MOK management' screen appears. Choose Enroll MOK, Continue and Yes, type the password you set, then choose Reboot. This is needed only once.
ko.MokNextKeep=부팅 메뉴에서 OS Adapter를 처음 고르면 파란색 'MOK management' 화면이 나옵니다. Enroll MOK, Continue, Yes를 차례로 고르고 정한 암호를 입력한 뒤 Reboot를 고르세요. 이 과정은 한 번만 하면 됩니다.
en.MemoBoot=How to start it:
ko.MemoBoot=시작 방법:
en.MemoBootHow=When the computer starts, choose OS Adapter in the boot menu%n(usually the F12, F11, F8 or Esc key). Windows starts as it does now.
ko.MemoBootHow=컴퓨터를 켤 때 부팅 메뉴(보통 F12, F11, F8, Esc 키)에서 OS Adapter를 고릅니다.%nWindows는 지금처럼 시작합니다.

en.NoInuse=%1 is using OS Adapter. Close it and try again.
ko.NoInuse=OS Adapter를 쓰고 있는 프로그램이 있습니다: %1%n이 프로그램을 닫은 뒤 다시 시도하세요.
en.NoMounted=A machine's hard disk is mounted in Windows. Unmount it in Disk Mounter (OS Adapter) and try again.
ko.NoMounted=머신의 하드 디스크가 Windows에 마운트되어 있습니다.%n"디스크 연결 (OS Adapter)"에서 마운트를 해제한 뒤 다시 시도하세요.
en.UnManager=Machine Manager (OS Adapter) is running. Turn off its machine and close it, then try again.
ko.UnManager="머신 관리 (OS Adapter)"가 실행 중입니다.%n머신을 끄고 창을 닫은 뒤 다시 시도하세요.
en.UnMounted=A machine's hard disk is mounted in Windows. Unmount it in Disk Mounter (OS Adapter), then try again.
ko.UnMounted=머신의 하드 디스크가 Windows에 마운트되어 있습니다.%n"디스크 연결 (OS Adapter)"에서 마운트를 해제한 뒤 다시 시도하세요.
en.UnDisks=Disk Mounter (OS Adapter) is running. Close it, then try again.
ko.UnDisks="디스크 연결 (OS Adapter)"이 실행 중입니다.%n창을 닫은 뒤 다시 시도하세요.
en.NoSame=That folder is on the same drive as the installation. Choose another drive.
ko.NoSame=지금 설치된 곳과 같은 드라이브입니다. 다른 드라이브를 고르세요.
en.NoRoom=There is not enough free space on that drive.
ko.NoRoom=이 드라이브에는 여유 공간이 부족합니다.
en.NoOwndisk=This disk is used as a hard disk by the machine '%1'. Choose another disk.
ko.NoOwndisk=이 디스크는 머신 '%1'의 하드 디스크로 쓰이고 있습니다. 다른 디스크를 고르세요.
en.NoTaken=This folder already holds other files:%n%1%n%nChoose another folder.
ko.NoTaken=이 폴더에는 이미 다른 파일이 있습니다.%n%1%n%n다른 폴더를 고르세요.
en.NoPath=Type the full path of the folder, for example D:\OS Adapter.
ko.NoPath=폴더의 전체 경로를 입력하세요. 예: D:\OS Adapter
en.NoUefi=This Windows was started without UEFI, so OS Adapter cannot be installed on this computer. You can install on a removable drive instead.
ko.NoUefi=이 Windows는 UEFI 없이 시작했기 때문에 이 컴퓨터에는 OS Adapter를 설치할 수 없습니다. 대신 이동식 드라이브에 설치할 수 있습니다.
en.NoSecond=OS Adapter is already installed in another place on this computer. Use that one, or remove it first.
ko.NoSecond=이 컴퓨터의 다른 곳에 OS Adapter가 이미 설치되어 있습니다. 그것을 쓰거나, 먼저 제거한 뒤 다시 설치하세요.
en.MemoChange=Installation to change:
ko.MemoChange=변경할 OS Adapter:
en.MemoMove=Move the installation:
ko.MemoMove=OS Adapter 옮기기:
en.Copying=Copying the install folder...
ko.Copying=설치 폴더를 복사하는 중...
en.StopMove=Stop moving? The installation stays where it is.
ko.StopMove=옮기기를 멈출까요? OS Adapter는 원래 위치에 그대로 남습니다.
en.MoveStopped=Moving was stopped. The installation is where it was.
ko.MoveStopped=옮기기를 멈췄습니다. OS Adapter는 원래 위치에 그대로 있습니다.
en.ForgetAsk=OS Adapter was moved.%nNew location: %1%n%nDelete the old folder now?%n%2%n%nYou can also keep it, check that everything works in the new location, and delete it yourself later.
ko.ForgetAsk=OS Adapter를 옮겼습니다.%n새 위치: %1%n%n원래 폴더를 지금 지울까요?%n%2%n%n남겨 두었다가 새 위치에서 잘 되는지 확인한 뒤 직접 지워도 됩니다.
en.ForgetFailed=The old folder could not be deleted.%n%nDetails:%n%1
ko.ForgetFailed=원래 폴더를 지우지 못했습니다.%n%n자세한 내용:%n%1
en.Working=Setting up OS Adapter...
ko.Working=OS Adapter를 설정하는 중...
en.Failed=OS Adapter could not be set up.%n%nDetails:%n%1
ko.Failed=OS Adapter를 설정하지 못했습니다.%n%n자세한 내용:%n%1

; ── the Ready page (its subtitle and button) and the last page, by purpose ──
en.ReadyInstall=OS Adapter is ready to be installed.
ko.ReadyInstall=OS Adapter를 설치할 준비가 되었습니다.
en.ReadyChange=OS Adapter is ready to be changed.
ko.ReadyChange=OS Adapter를 변경할 준비가 되었습니다.
en.ReadyMove=OS Adapter is ready to be moved.
ko.ReadyMove=OS Adapter를 옮길 준비가 되었습니다.
en.ReadyUsb=OS Adapter is ready to be installed on the removable drive.
ko.ReadyUsb=이동식 드라이브에 설치할 준비가 되었습니다.
en.ReadyBundle=The management programs are ready to be installed.
ko.ReadyBundle=관리 프로그램을 설치할 준비가 되었습니다.
en.ButtonChange=&Change
ko.ButtonChange=변경(&I)
en.ButtonMove=&Move
ko.ButtonMove=옮기기(&I)
en.ButtonErase=&Erase and Install
ko.ButtonErase=지우고 설치
en.DoneHeadInstall=OS Adapter is installed
ko.DoneHeadInstall=설치 완료
en.DoneHeadChange=OS Adapter is changed
ko.DoneHeadChange=변경 완료
en.DoneHeadMove=OS Adapter is moved
ko.DoneHeadMove=옮기기 완료
en.DoneHeadBundle=The management programs are installed
ko.DoneHeadBundle=설치 완료
en.DoneInstall=To start OS Adapter, restart the computer, open its boot menu (usually the F12, F11, F8 or Esc key) and choose OS Adapter.%n%nTo manage the machines and disks from Windows, open Machine Manager (OS Adapter) in the Start menu.
ko.DoneInstall=OS Adapter를 설치했습니다.%n%n시작하려면 컴퓨터를 다시 시작할 때 부팅 메뉴를 열고 OS Adapter를 고르세요.%n부팅 메뉴는 보통 F12, F11, F8, Esc 키로 엽니다.%n%n머신과 디스크를 관리하려면 Windows 시작 메뉴에서%n"머신 관리 (OS Adapter)"를 여세요.
en.DoneChange=OS Adapter starts the same way as before.
ko.DoneChange=OS Adapter를 변경했습니다.%n%n시작하는 방법은 전과 같습니다.
en.DoneMove=OS Adapter starts the same way as before.
ko.DoneMove=OS Adapter를 옮겼습니다.%n%n시작하는 방법은 전과 같습니다.
en.DoneUsb=To start a computer from the removable drive, open that computer's boot menu as it starts (usually the F12, F11, F8 or Esc key) and choose the drive.
ko.DoneUsb=이동식 드라이브에 설치했습니다.%n%n컴퓨터를 켤 때 부팅 메뉴(보통 F12, F11, F8, Esc 키)를 열고 이 드라이브를 고르면 OS Adapter가 시작됩니다.
en.DoneBundle=To manage the machines and disks, open Machine Manager (OS Adapter) in the Start menu.
ko.DoneBundle=관리 프로그램을 설치했습니다.%n%n머신과 디스크를 관리하려면 시작 메뉴에서%n"머신 관리 (OS Adapter)"를 여세요.

; our folders go with the programs: «uninsalwaysuninstall» = also when they were there before (removed and installed
;   again: Inno removes only the folders it made itself — both stayed behind, empty, on a real PC · 12-26).  Only when empty.
[Dirs]
Name: "{app}"; Flags: uninsalwaysuninstall
Name: "{commonappdata}\OS Adapter"; Flags: uninsalwaysuninstall

[Files]
; first: Setup reads them out on their own (UninstallerIcon) — further down it would have to unpack everything before them
Source: "..\..\resources\icons\os-adapter-setup.ico"; Flags: dontcopy
Source: "..\..\resources\icons\os-adapter-uninstall.ico"; Flags: dontcopy
; the shim's signer (make-payload.sh) — read by the wizard BEFORE the payload is installed (sb-state --shim-ca)
Source: "{#Src}\payload\EFI\SHIMX64.CA"; Flags: dontcopy
; ★the helper again, FIRST in the archive: setup runs it before the first page, and with SolidCompression a file listed
;   after the 600 MB payload is reached only by unpacking all of it (12-21: ~15 s of nothing on the screen).  Same source = stored once, here.
Source: "{#Src}\win\osa-install.exe"; Flags: dontcopy
; the kernel, looked at before the first page when Secure Boot is on (is it signed? — sb-state --kernel) · stored once, as above
Source: "{#Src}\payload\bzImage"; Flags: dontcopy
; the helper near the end, and the work in its AfterInstall: when it fails, RunMain rolls the whole setup back
Source: "{#Src}\payload\*"; DestDir: "{app}\payload"; Flags: ignoreversion recursesubdirs createallsubdirs; Check: NeedPayload
; the bundle programs (every purpose — ③ is them alone): «OS Adapter Disks» (DESIGN-INSTALL-LAYOUT.md §이미지 마운트)
Source: "{#Src}\win\osa-disks.exe"; DestDir: "{app}"; Flags: ignoreversion
; «OS Adapter Manager» = the VMM started as the Manager (osa-manager.exe sets it up · DESIGN-WINDOWS-PORT.md)
Source: "{#Src}\win\osa-manager.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#Src}\win\osa-vmm.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#Src}\win\SDL2.dll"; DestDir: "{app}"; Flags: ignoreversion
; §win-vidcap: what recording loads next to the exe (src/tools/avlib.c — names carry the build's header versions, so the
; same globs as tools/win-vmm-build.sh copies) and what those need beyond Windows (libFLAC → libogg · libwinpthread)
Source: "{#Src}\win\avutil-*.dll"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#Src}\win\avcodec-*.dll"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#Src}\win\avformat-*.dll"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#Src}\win\libx264-*.dll"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#Src}\win\libFLAC.dll"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#Src}\win\libogg-0.dll"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#Src}\win\libwinpthread-1.dll"; DestDir: "{app}"; Flags: ignoreversion
; §v3 virgl (DESIGN-WINDOWS-PORT 할 일 14 · tools/virgl-win/build.sh) — optional: without them virtio-gpu stays 2D
Source: "{#Src}\win\libvirglrenderer-1.dll"; DestDir: "{app}"; Flags: ignoreversion skipifsourcedoesntexist
Source: "{#Src}\win\libepoxy-0.dll"; DestDir: "{app}"; Flags: ignoreversion skipifsourcedoesntexist
; the host side of the «Glide pass-through» device (glidept.c · tools/glide-host/build-win.sh) — the Linux payload carries its .so
Source: "{#Src}\win\libglide2x.dll"; DestDir: "{app}"; Flags: ignoreversion
; §usb-pass: the UsbDk driver's own installer (tools/usbdk/VERSION) — not run here: Setup ▸ USB Configuration offers it
Source: "{#Src}\win\UsbDk_1.0.22_x64.msi"; DestDir: "{app}"; Flags: ignoreversion
; the licence, what else is inside and where the source code is (GPL · LGPL)
Source: "..\..\LICENSE"; DestDir: "{app}"; DestName: "LICENSE.txt"; Flags: ignoreversion
Source: "SOURCE.txt"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#Src}\win\COPYING.LGPLv2.1.txt"; DestDir: "{app}"; Flags: ignoreversion
; the picture of the uninstaller's window (InitializeUninstallProgressForm)
Source: "..\..\resources\icons\os-adapter-uninstall.ico"; DestDir: "{app}"; Flags: ignoreversion
; LAST: its AfterInstall does the work — with files after it the end looked stuck on «LICENSE.txt» for 12 s (12-26, a real PC)
Source: "{#Src}\win\osa-install.exe"; DestDir: "{app}"; Flags: ignoreversion; AfterInstall: RunMain

[InstallDelete]
; the Start menu names before 2026-12-27, and the other language's (Setup run again in another language)
Type: files; Name: "{autoprograms}\OS Adapter Manager.lnk"
Type: files; Name: "{autoprograms}\OS Adapter Disks.lnk"
Type: files; Name: "{autoprograms}\OS Adapter 디스크.lnk"
Type: files; Name: "{autoprograms}\Machine Manager (OS Adapter).lnk"
Type: files; Name: "{autoprograms}\Disk Mounter (OS Adapter).lnk"
Type: files; Name: "{autoprograms}\머신 관리 (OS Adapter).lnk"
Type: files; Name: "{autoprograms}\디스크 연결 (OS Adapter).lnk"

[Icons]
Name: "{autoprograms}\{cm:ManagerName}"; Filename: "{app}\osa-manager.exe"; Comment: "{cm:ManagerComment}"
Name: "{autoprograms}\{cm:DisksName}"; Filename: "{app}\osa-disks.exe"; Comment: "{cm:DisksComment}"

[UninstallRun]
Filename: "{app}\osa-install.exe"; Parameters: "uninstall --payload ""{app}\payload"""; Flags: runhidden; RunOnceId: "osa-uninstall"

[Code]
{ ── 흐름 (2026-12-21 사용자: 이미 설치되어 있으면 처음부터 그 길로 · 변경 / 제거만) ──
  시작: «찾는 중» 창을 띄운 채 도우미로 이 컴퓨터를 살핀다 (there · volumes · disks · sb-state · find).
  설치 없음 (none) · 남은 폴더 (left)  → «설치 방법» (이 컴퓨터 · 부팅 USB · 관리 프로그램만) → …
  설치 있음 (here: Windows 가 읽는 곳) → «이미 설치되어 있습니다» (변경 · 옮기기 · 제거) 가 첫 화면
  설치 있음 (other: 리눅스 파일 시스템 등) → 같은 첫 화면 (변경 · 제거) → 어느 쪽이든 «Windows에서는 … 할 수 없습니다» 안내 → 닫기
  제거 (here): 이 Windows 의 설치 프로그램이 깐 것이면 Windows 의 제거 프로그램 · 아니면 안내 페이지 }
var
  PurposePage, TherePage, GuidePage: TWizardPage;
  PurposeRadio, ThereRadio: array of TNewRadioButton;
  ThereActs: TStringList;          { ThereRadio[i] 의 뜻: change · bundle · move · remove · new }
  ChoiceGap: Integer;              { between two choices: 16 · less where there are four }
  Bundle: Boolean;                 { this Windows has the management programs only (③) }
  MineHere: Boolean;               { the install that is there was made by this Windows }
  GuideWhy, GuideHowHead, GuideHow, GuideWinHead, GuideWin: TNewStaticText;
  AllRadio: array of TNewRadioButton;   { a description's Tag → its choice (a click on the words picks it) }
  UsbPage, FindPage: TInputOptionWizardPage;
  FolderPage: TInputDirWizardPage;
  MokPage: TInputQueryWizardPage;
  UsbDevs, FoundDirs: TStringList;
  SbState, SbCa: String;          { §mok: osa-install sb-state — off · enrolled · enroll · untrusted (the firmware refuses our shim) · unsigned (this build's kernel) }
  LinuxFound, LinuxOs: String;    { §ext4-find: the first install inside a Linux's volume (osa-install find «linux» line) — told only }
  FindEmpty: Boolean;             { nothing this Windows can manage: the page says why and how, no list (12-21: a list item that wrapped mid-word + a message box) }
  { §ins-change: osa-install there — none · here (in the boot menu) · left (a folder in no menu) · other (not for Windows) }
  ThereKind, TherePath, ThereVer, ThereSize: String;
  OtherOs, OtherPath, OtherDisk, OtherPart: String;   { other: where, in parts (the helper's fields 2–5) }
  WhyPage: Integer;               { the page that has said why this build cannot be installed (AddInstall) }
  ThereShim: Boolean;             { its boot files are the Secure Boot ones: the certificate was asked for then }
  NewDir, MoveDir: String;        { the folder page's proposals: a first install · a move }
  Moving, QuietClose: Boolean;
  RunOut: TStringList;

const
  UninstKey = 'Software\Microsoft\Windows\CurrentVersion\Uninstall\{6F3C2B1E-0A57-4E4B-9C1F-05A0DA70E7A1}_is1';

function CancelFile: String;
begin
  Result := ExpandConstant('{tmp}\cancel');
end;

{ a folder as one argument: in "F:\" the last backslash would make the quote a letter — a drive's top folder is an
  install folder on every boot USB (2026-12-27, a real stick: «F:" is not an OS Adapter install folder») }
function Q(Path: String): String;
begin
  if Copy(Path, Length(Path), 1) = '\' then Path := Path + '\';
  Result := '"' + Path + '"';
end;

{ Run osa-install.exe with Params; its output lines (UTF-8) into Lines.  Returns the exit code. }
function RunHelper(Params: String; Lines: TStringList): Integer;
var
  Tmp: String; Code: Integer; A: AnsiString;
begin
  Tmp := ExpandConstant('{tmp}\osa-out.txt');
  if not Exec(ExpandConstant('{cmd}'), '/C ""' + ExpandConstant('{tmp}\osa-install.exe') + '" ' + Params + ' > "' + Tmp + '" 2>&1"',
              '', SW_HIDE, ewWaitUntilTerminated, Code) then Code := -1;
  if Lines <> nil then begin
    Lines.Clear;
    if LoadStringFromFile(Tmp, A) then Lines.Text := UTF8Decode(A);
  end;
  Result := Code;
end;

{ «a<TAB>b<TAB>c» → the field N (0-based) }
function Field(S: String; N: Integer): String;
var P: Integer;
begin
  while N > 0 do begin
    P := Pos(#9, S); if P = 0 then begin Result := ''; exit; end;
    Delete(S, 1, P); N := N - 1;
  end;
  P := Pos(#9, S); if P > 0 then Result := Copy(S, 1, P - 1) else Result := S;
end;

function EnableWindow(W: HWND; On: BOOL): BOOL; external 'EnableWindow@user32.dll stdcall';

{ the long work: its lines as they come — «progress<TAB>DONE<TAB>TOTAL<TAB>WHAT» moves the bar }
procedure OnLine(const S: String; const Error, FirstLine: Boolean);
var D, T: Int64;
begin
  { Inno disables its windows while a program runs: Cancel was drawn as usable and took no click (12-26, a real PC · Wine alike) }
  if Moving then EnableWindow(WizardForm.Handle, True);
  if Pos('progress' + #9, S) = 1 then begin
    D := StrToInt64Def(Field(S, 1), 0); T := StrToInt64Def(Field(S, 2), 0);
    if T > 0 then WizardForm.ProgressGauge.Position := Integer(D * 1000 div T);
    if Field(S, 3) = 'Boot menu' then WizardForm.FilenameLabel.Caption := '' else WizardForm.FilenameLabel.Caption := Field(S, 3);
  end else if Trim(S) <> '' then begin
    Log(S); RunOut.Add(S);
  end;
end;
function RunLong(Params: String): Integer;
var Code: Integer;
begin
  RunOut.Clear;
  if not ExecAndLogOutput(ExpandConstant('{app}\osa-install.exe'), Params, '', SW_HIDE, ewWaitUntilTerminated, Code, @OnLine) then Code := -1;
  Result := Code;
end;

{ ── the choices: a bold title with its explanation under it (lines broken by hand in the messages) ── }
function AddText(Page: TWizardPage; var Y: Integer; Indent: Integer; S: String; Gray: Boolean): TNewStaticText;
begin
  Result := TNewStaticText.Create(Page);
  Result.Parent := Page.Surface;
  Result.Left := Indent; Result.Top := Y;
  Result.Width := Page.SurfaceWidth - Indent;
  Result.WordWrap := True;
  Result.Caption := S;
  if Gray then Result.Font.Color := clGrayText;
  Result.AdjustHeight;
  Y := Result.Top + Result.Height;
end;
procedure DescClick(Sender: TObject);
begin
  if not AllRadio[TNewStaticText(Sender).Tag].Enabled then exit;
  AllRadio[TNewStaticText(Sender).Tag].Checked := True;
  WizardForm.ActiveControl := AllRadio[TNewStaticText(Sender).Tag];
end;
{ Idx = its place among the page's choices: they come first in the tab order, together — VCL's ↑ ↓ go to the next control
  in that order, and the words between them are controls too (12-21: ↓ went into a description and the focus was lost) }
function AddChoice(Page: TWizardPage; Idx: Integer; var Y: Integer; Title, Desc: String): TNewRadioButton;
var T: TNewStaticText; N: Integer;
begin
  Result := TNewRadioButton.Create(Page);
  Result.Parent := Page.Surface;
  Result.Left := 0; Result.Top := Y;
  Result.Width := Page.SurfaceWidth;
  Result.Height := ScaleY(20);
  Result.Caption := Title;
  Result.Font.Style := [fsBold];
  Result.TabOrder := Idx;
  Y := Result.Top + Result.Height + ScaleY(1);
  T := AddText(Page, Y, ScaleX(18), Desc, Desc <> CustomMessage('SbUnsignedDesc'));      { why it cannot be: not gray }
  N := GetArrayLength(AllRadio); SetArrayLength(AllRadio, N + 1); AllRadio[N] := Result;
  T.Tag := N; T.OnClick := @DescClick;
  Y := Y + ScaleY(ChoiceGap);
end;

{ a choice that puts OS Adapter on this computer: an unsigned build with Secure Boot on cannot (SbState) — it is there but cannot be
  chosen, and says why.  Nothing else is chosen in its place; Next then says it in full (NextButtonClick). }
function AddInstall(Page: TWizardPage; Idx: Integer; var Y: Integer; Title, Desc: String): TNewRadioButton;
begin
  if (SbState = 'unsigned') and (WhyPage <> Page.ID) then begin Desc := CustomMessage('SbUnsignedDesc'); WhyPage := Page.ID; end;      { once a page }
  Result := AddChoice(Page, Idx, Y, Title, Desc);
  Result.Enabled := SbState <> 'unsigned';
end;
{ the choice a page opens with · none when it cannot be chosen }
procedure Preset(R: TNewRadioButton);
begin
  if R.Enabled then R.Checked := True;
end;

function ThereAct: String;           { change · bundle · move · remove · new }
var I: Integer;
begin
  Result := 'change';
  for I := 0 to GetArrayLength(ThereRadio) - 1 do
    if ThereRadio[I].Checked then Result := ThereActs[I];
end;
function PurposeIdx: Integer;        { 0 this computer · 1 boot USB · 2 management programs only }
var I: Integer;
begin
  Result := 0;
  if (ThereKind = 'here') and (ThereAct = 'bundle') then Result := 2;
  if (ThereKind = 'here') or (ThereKind = 'other') then exit;
  for I := 0 to GetArrayLength(PurposeRadio) - 1 do
    if PurposeRadio[I].Checked then Result := I;
end;
{ ③ the folder to manage: the one that is there · the one picked from the list }
function BundleDir: String;
begin
  if ThereKind = 'here' then Result := TherePath else Result := FoundDirs[FindPage.SelectedValueIndex];
end;
function HaveUninstaller(var Cmd: String): Boolean;
begin
  Result := RegQueryStringValue(HKLM, UninstKey, 'UninstallString', Cmd) and (Cmd <> '');
end;
{ the guide instead of the work: an install Windows cannot reach · or one this Windows did not install, to remove }
function NeedGuide: Boolean;
begin
  Result := (ThereKind = 'other') and (ThereAct = 'change');
end;

{ ③ (the management programs only) writes no OS Adapter: the 600 MB payload is not copied }
function NeedPayload: Boolean;
begin
  Result := PurposeIdx <> 2;
end;

{ ① as chosen }
function IsMove: Boolean;
begin
  Result := (PurposeIdx = 0) and (ThereKind = 'here') and (ThereAct = 'move');
end;
function IsThere: Boolean;        { the folder that is there, in its place }
begin
  Result := (PurposeIdx = 0) and ((ThereKind = 'here') or (ThereKind = 'left')) and (ThereAct = 'change');
end;
function Dest: String;
begin
  if IsThere then Result := TherePath else Result := RemoveBackslashUnlessRoot(Trim(FolderPage.Values[0]));
end;

{ where an install Windows cannot reach is, in words }
function OtherPlace: String;
begin
  if OtherOs <> '' then Result := FmtMessage(CustomMessage('PlaceOs'), [OtherOs, OtherPath])
  else if OtherDisk <> '' then Result := FmtMessage(CustomMessage('PlaceDisk'), [OtherDisk, OtherPart, OtherPath])
  else Result := TherePath;          { an older helper: its own words }
end;

{ the helper's reason a volume cannot be used, in the wizard's language }
function VolWhy(S: String): String;
var K: String;
begin
  K := 'VolWhyOther';
  if Pos('not mounted', S) = 1 then K := 'VolWhyMount';
  if Pos('read-only', S) = 1 then K := 'VolWhyRo';
  if Pos('encrypted', S) = 1 then K := 'VolWhyCrypt';
  if Pos('file system', S) = 1 then K := 'VolWhyFs';
  if Pos('removable', S) = 1 then K := 'VolWhyUsb';
  Result := CustomMessage(K);
end;

{ osa-install … --check: '' = it can be done, else why not }
function WhyNot(Params: String): String;
var L: TStringList; I: Integer; C, A: String;
begin
  Result := '';
  L := TStringList.Create;
  if RunHelper(Params + ' --check', L) <> 0 then begin
    Result := Trim(L.Text);
    for I := 0 to L.Count - 1 do
      if Pos('refuse' + #9, L[I]) = 1 then begin
        C := Field(L[I], 1); A := Field(L[I], 2);
        if (C = 'inuse') and (A = 'Machine Manager (OS Adapter)') then A := CustomMessage('ManagerName');   { osi.h OSI_NAME_MANAGER }
        if C = 'inuse' then Result := FmtMessage(CustomMessage('NoInuse'), [A]);
        if C = 'mounted' then Result := CustomMessage('NoMounted');
        if C = 'same' then Result := CustomMessage('NoSame');
        if C = 'room' then Result := CustomMessage('NoRoom');
        if C = 'owndisk' then Result := FmtMessage(CustomMessage('NoOwndisk'), [A]);
        if C = 'taken' then Result := FmtMessage(CustomMessage('NoTaken'), [A]);
        if C = 'place' then
          if Pos('without UEFI', L.Text) > 0 then Result := CustomMessage('NoUefi') else Result := CustomMessage('NoSecond');
        if C = 'path' then Result := CustomMessage('NoPath');
        if C = 'volume' then Result := CustomMessage('VolBad') + #13#10 + Copy(Dest, 1, 2) + ' ' + VolWhy(A);
      end;
  end;
  L.Free;
end;

{ ── the first look at this computer, with a small window saying so (the helper reads the disks: seconds) ── }
procedure Probe(L: TStringList; var Find: TStringList);
var F: TSetupForm; T: TNewStaticText; Y: Integer; Fake: String;
begin
  F := CreateCustomForm(ScaleX(400), ScaleY(96), False, False);
  try
    F.Caption := CustomMessage('ProbeCaption');
    F.Position := poScreenCenter;
    F.BorderIcons := [];
    T := TNewStaticText.Create(F);
    T.Parent := F;
    T.Left := ScaleX(24); T.Top := ScaleY(26); T.Width := ScaleX(352);
    T.WordWrap := True;
    T.Caption := CustomMessage('ProbeText');
    T.AdjustHeight;
    F.Show; F.Refresh;

    ExtractTemporaryFile('osa-install.exe');
    ThereKind := 'none';
    { /osa-there="here;C:\OS Adapter;0.7;1234567890;0" — the helper's «there» line with ; for tabs (seeing each first page on
      one computer · the screens only: what is done still asks the helper) }
    Y := 0;
    if ExpandConstant('{param:osa-there|}') <> '' then begin
      Fake := ExpandConstant('{param:osa-there|}');
      StringChangeEx(Fake, ';', #9, True);
      L.Text := Fake;
      Y := 1;
    end;
    if ((Y = 1) or (RunHelper('there', L) = 0)) and (L.Count > 0) then begin
      ThereKind := Field(L[0], 0); TherePath := Field(L[0], 1);
      if ThereKind = 'other' then begin
        OtherOs := Field(L[0], 2); OtherPath := Field(L[0], 3); OtherDisk := Field(L[0], 4); OtherPart := Field(L[0], 5);
        if (OtherDisk = '-1') or (OtherPath = '') then OtherDisk := '';
      end else begin
        ThereVer := Field(L[0], 2);
        if StrToInt64Def(Field(L[0], 3), 0) >= 107374182 then ThereSize := Format('%.1f GB', [StrToInt64Def(Field(L[0], 3), 0) / 1073741824.0])
        else ThereSize := IntToStr((StrToInt64Def(Field(L[0], 3), 0) + 1048575) div 1048576) + ' MB';      { no machines yet: «0.0 GB» }
        ThereShim := Field(L[0], 4) = '1';
      end;
    end;
    Find := TStringList.Create;
    RunHelper('find', Find);
    for Y := 0 to Find.Count - 1 do   { the version of an install Windows cannot reach: the find line of the same folder }
      if (ThereKind = 'other') and (Copy(Find[Y], 1, 6) = 'linux' + #9) and (Field(Find[Y], 2) = OtherPath) then ThereVer := Field(Find[Y], 4);
  finally
    F.Free;
  end;
end;

procedure InitializeWizard;
var
  L, Find: TStringList; I, Y: Integer; Room, SdRoom, NewRoom, MoveRoom: Int64; Mount, Size, Ini, Os: String; A: AnsiString; Head: TNewStaticText;
begin
  ChoiceGap := 16;
  RunOut := TStringList.Create;
  ThereActs := TStringList.Create;
  SdRoom := 0; NewRoom := 0; MoveRoom := 0;
  L := TStringList.Create;
  Probe(L, Find);
  Ini := '';
  if LoadStringFromFile(ExpandConstant('{commonappdata}\OS Adapter\install.ini'), A) then Ini := UTF8Decode(A);
  Bundle := Pos('bcd_entry = bundle', Ini) > 0;       { this Windows has the management programs only (③) }
  { the install that is there was made by this Windows — else another system did (2026-12-26 user): ③ is offered for it, first }
  MineHere := not Bundle and (Pos('dest = ' + Lowercase(TherePath) + #13, Lowercase(Ini)) > 0);

  { §mok: Secure Boot — before the pages: an unsigned build says on the first one that it cannot be installed here }
  SbState := 'off';
  ExtractTemporaryFile('SHIMX64.CA');
  if (RunHelper('sb-state --shim-ca "' + ExpandConstant('{tmp}\SHIMX64.CA') + '"', L) = 0) and (L.Count > 0) then begin
    SbState := Trim(L[0]);
    if Pos('untrusted', SbState) = 1 then begin SbCa := Field(SbState, 1); SbState := 'untrusted'; end;
  end;
  if SbState <> 'off' then begin
    ExtractTemporaryFile('bzImage');
    if (RunHelper('sb-state --kernel "' + ExpandConstant('{tmp}\bzImage') + '"', L) = 0) and (L.Count > 0) then
      if Trim(L[0]) = 'unsigned' then SbState := 'unsigned';
    DeleteFile(ExpandConstant('{tmp}\bzImage'));
  end;

  { «설치 방법» — nothing installed (or a folder left behind) }
  PurposePage := CreateCustomPage(wpWelcome, CustomMessage('PurposeTitle'), CustomMessage('PurposeSub'));
  SetArrayLength(PurposeRadio, 3);
  Y := ScaleY(8);
  PurposeRadio[0] := AddInstall(PurposePage, 0, Y, CustomMessage('PurposeThis'), CustomMessage('PurposeThisDesc'));
  PurposeRadio[1] := AddChoice(PurposePage, 1, Y, CustomMessage('PurposeUsb'), CustomMessage('PurposeUsbDesc'));
  PurposeRadio[2] := AddChoice(PurposePage, 2, Y, CustomMessage('PurposeBundle'), CustomMessage('PurposeBundleDesc'));
  if Bundle then PurposeRadio[2].Checked := True else Preset(PurposeRadio[0]);

  { «이미 설치되어 있습니다» (or «이전 설치 폴더가 있습니다») }
  if ThereKind = 'left' then TherePage := CreateCustomPage(PurposePage.ID, CustomMessage('LeftTitle'), CustomMessage('LeftSub'))
  else TherePage := CreateCustomPage(PurposePage.ID, CustomMessage('ThereTitle'), CustomMessage('ThereSub'));
  Y := ScaleY(4);
  if ThereKind = 'other' then begin
    AddText(TherePage, Y, 0, CustomMessage('InfoWhere') + '  ' + OtherPlace, False);
    if (OtherOs <> '') and (OtherDisk <> '') then
      AddText(TherePage, Y, ScaleX(40), FmtMessage(CustomMessage('PlaceNote'), [OtherDisk, OtherPart]), True);
  end else
    AddText(TherePage, Y, 0, CustomMessage('InfoWhere') + '  ' + TherePath, False);
  if ThereVer <> '' then AddText(TherePage, Y, 0, CustomMessage('InfoVer') + '  ' + ThereVer, False);
  if (ThereKind <> 'other') and (ThereSize <> '') then AddText(TherePage, Y, 0, CustomMessage('InfoSize') + '  ' + ThereSize, False);
  Y := Y + ScaleY(22);
  if ThereKind = 'left' then begin
    SetArrayLength(ThereRadio, 2);
    ThereRadio[0] := AddChoice(TherePage, 0, Y, CustomMessage('LeftUse'), CustomMessage('LeftUseDesc')); ThereActs.Add('change');
    ThereRadio[1] := AddChoice(TherePage, 1, Y, CustomMessage('LeftOther'), CustomMessage('LeftOtherDesc')); ThereActs.Add('new');
  end else if ThereKind = 'other' then begin
    SetArrayLength(ThereRadio, 2);
    ThereRadio[0] := AddChoice(TherePage, 0, Y, CustomMessage('ThereChange'), CustomMessage('ThereChangeDesc')); ThereActs.Add('change');
    ThereRadio[1] := AddChoice(TherePage, 1, Y, CustomMessage('ThereRemove'), CustomMessage('ThereRemoveDesc')); ThereActs.Add('remove');
  end else if not MineHere then begin
    SetArrayLength(ThereRadio, 4);
    Y := Y - ScaleY(12); ChoiceGap := 6;
    ThereRadio[0] := AddChoice(TherePage, 0, Y, CustomMessage('PurposeBundle'), CustomMessage('ThereBundleDesc')); ThereActs.Add('bundle');
    ThereRadio[1] := AddInstall(TherePage, 1, Y, CustomMessage('ThereChange'), CustomMessage('ThereChangeDesc')); ThereActs.Add('change');
    ThereRadio[2] := AddInstall(TherePage, 2, Y, CustomMessage('ThereMove'), CustomMessage('ThereMoveDesc')); ThereActs.Add('move');
    if Bundle then ThereRadio[3] := AddChoice(TherePage, 3, Y, CustomMessage('ThereRemoveBundle'), CustomMessage('ThereRemoveBundleDesc'))
    else ThereRadio[3] := AddChoice(TherePage, 3, Y, CustomMessage('ThereRemove'), CustomMessage('ThereRemoveDesc'));
    ThereActs.Add('remove');
  end else begin
    SetArrayLength(ThereRadio, 3);
    ThereRadio[0] := AddInstall(TherePage, 0, Y, CustomMessage('ThereChange'), CustomMessage('ThereChangeDesc')); ThereActs.Add('change');
    ThereRadio[1] := AddInstall(TherePage, 1, Y, CustomMessage('ThereMove'), CustomMessage('ThereMoveDesc')); ThereActs.Add('move');
    ThereRadio[2] := AddChoice(TherePage, 2, Y, CustomMessage('ThereRemove'), CustomMessage('ThereRemoveDesc')); ThereActs.Add('remove');
  end;
  Preset(ThereRadio[0]);

  { the guide: what to do where — an install Windows cannot open is changed (its words are set when it is reached) }
  GuidePage := CreateCustomPage(TherePage.ID, '', '');
  Y := ScaleY(4);
  GuideWhy := AddText(GuidePage, Y, 0, '', False);
  GuideHowHead := AddText(GuidePage, Y, 0, '', False); GuideHowHead.Font.Style := [fsBold];
  GuideHow := AddText(GuidePage, Y, 0, '', False);
  GuideWinHead := AddText(GuidePage, Y, 0, '', False); GuideWinHead.Font.Style := [fsBold];
  GuideWin := AddText(GuidePage, Y, 0, '', False);

  { ① the install folder: the fixed volume with the most room that is usable (state 0 / 1 = FAT32) · a move: another one }
  if ThereKind = 'here' then     { reached only by a move then (IsMove) }
    FolderPage := CreateInputDirPage(GuidePage.ID, CustomMessage('VolTitle'), CustomMessage('MoveSub'), CustomMessage('MoveText'), False, '')
  else
    FolderPage := CreateInputDirPage(GuidePage.ID, CustomMessage('VolTitle'), CustomMessage('VolSub'), CustomMessage('VolText'), False, '');
  FolderPage.Add('');
  if RunHelper('volumes --tsv', L) = 0 then
    for I := 0 to L.Count - 1 do begin
      Mount := Field(L[I], 5);
      if ((Field(L[I], 6) = '0') or (Field(L[I], 6) = '1')) and (Mount <> '') then begin
        Room := StrToInt64Def(Field(L[I], 4), 0);
        { a first install: Windows' own drive when it has 20 GB, else the most room · a move: the most room (12-26: a 512 MB drive was proposed) }
        if CompareText(Copy(Mount, 1, 2), ExpandConstant('{sd}')) = 0 then SdRoom := Room;
        if Room > NewRoom then begin NewRoom := Room; NewDir := AddBackslash(Mount) + 'OS Adapter'; end;
        if (Room > MoveRoom) and (CompareText(Copy(Mount, 1, 2), Copy(TherePath, 1, 2)) <> 0) then begin MoveRoom := Room; MoveDir := AddBackslash(Mount) + 'OS Adapter'; end;
      end;
    end;
  if (NewDir = '') or (SdRoom div 1073741824 >= 20) then NewDir := ExpandConstant('{sd}\OS Adapter');
  if MoveDir = '' then MoveDir := NewDir;
  FolderPage.Values[0] := NewDir;

  { ② the stick: removable, not the system disk }
  UsbPage := CreateInputOptionPage(PurposePage.ID, CustomMessage('UsbTitle'), CustomMessage('UsbText'), '', True, True);
  UsbDevs := TStringList.Create;
  if RunHelper('disks --tsv', L) = 0 then
    for I := 0 to L.Count - 1 do
      if (Field(L[I], 3) = '1') and (Field(L[I], 4) = '0') then begin
        Size := IntToStr(StrToInt64Def(Field(L[I], 1), 0) div (1024 * 1024 * 1024)) + ' GB';
        UsbPage.Add(Field(L[I], 2) + '  (' + Size + ')');
        UsbDevs.Add(Field(L[I], 0));
      end;
  if UsbDevs.Count = 0 then begin
    UsbPage.Add(CustomMessage('UsbNone'));
    UsbPage.Description := CustomMessage('UsbNoneSub');
  end;

  { §mok: Secure Boot on and the project certificate not trusted yet — a one-time password for MokManager }
  MokPage := CreateInputQueryPage(FolderPage.ID, CustomMessage('MokTitle'), CustomMessage('MokSub'), CustomMessage('MokText'));
  MokPage.Add(CustomMessage('MokPw'), True);
  MokPage.Add(CustomMessage('MokAgain'), True);

  { ③ the install folders on this computer's volumes (osa-install find: «path<TAB>id<TAB>version» · «linux<TAB>OS<TAB>PATH<TAB>…») }
  FindPage := CreateInputOptionPage(PurposePage.ID, CustomMessage('FindTitle'), CustomMessage('FindText'), '', True, True);
  FoundDirs := TStringList.Create;
  for I := 0 to Find.Count - 1 do
    if Copy(Find[I], 1, 6) = 'linux' + #9 then begin
      if LinuxFound = '' then begin
        Os := Field(Find[I], 1);
        if Field(Find[I], 7) <> '' then
          Mount := FmtMessage(CustomMessage('PlaceOs'), [Os, Field(Find[I], 2)])
        else Mount := Os + ': ' + Field(Find[I], 2);
        LinuxFound := FmtMessage(CustomMessage('FindLinux'), [Mount]);
        LinuxOs := Os;
      end;
    end else if (Pos(#9, Find[I]) > 0) and (Copy(Find[I], 1, 1) <> '[') then begin
      FindPage.Add(Field(Find[I], 0) + '   (OS Adapter ' + Field(Find[I], 2) + ')');
      FoundDirs.Add(Field(Find[I], 0));
    end;
  FindEmpty := FoundDirs.Count = 0;
  if FindEmpty then begin
    FindPage.CheckListBox.Visible := False;
    Y := ScaleY(4);
    if LinuxFound <> '' then AddText(FindPage, Y, 0, LinuxFound, False)
    else AddText(FindPage, Y, 0, CustomMessage('FindNone'), False);
    Y := Y + ScaleY(24);
    if LinuxFound <> '' then Mount := CustomMessage('FindLinuxHead') else Mount := CustomMessage('FindNoneHead');
    Head := AddText(FindPage, Y, 0, Mount, False); Head.Font.Style := [fsBold];
    Y := Y + ScaleY(6);
    if LinuxFound <> '' then AddText(FindPage, Y, 0, FmtMessage(CustomMessage('FindLinuxHow'), [LinuxOs]), False)
    else AddText(FindPage, Y, 0, CustomMessage('FindNoneHow'), False);
  end else FindPage.SelectedValueIndex := 0;
  for I := 0 to FoundDirs.Count - 1 do
    if Bundle and (Pos('dest = ' + Lowercase(FoundDirs[I]) + #13, Lowercase(Ini)) > 0) then FindPage.SelectedValueIndex := I;
  L.Free; Find.Free;
end;

function ShouldSkipPage(PageID: Integer): Boolean;
begin
  Result := False;
  if PageID = PurposePage.ID then Result := (ThereKind = 'here') or (ThereKind = 'other');
  if PageID = TherePage.ID then Result := (ThereKind = 'none') or ((ThereKind = 'left') and (PurposeIdx <> 0));
  if PageID = GuidePage.ID then Result := (ThereKind = 'none') or (ThereKind = 'left') or not NeedGuide;
  if PageID = FolderPage.ID then Result := (PurposeIdx <> 0) or IsThere;
  if PageID = UsbPage.ID then Result := PurposeIdx <> 1;
  { an install that starts by our shim already: this computer was asked for the certificate then }
  if PageID = MokPage.ID then Result := (PurposeIdx <> 0) or (SbState <> 'enroll') or ((ThereKind = 'here') and ThereShim);
  if PageID = FindPage.ID then Result := (PurposeIdx <> 2) or (ThereKind = 'here');
end;

{ what is being done — the end of the message names Ready… · Done… }
function Purpose: String;
begin
  if PurposeIdx = 1 then Result := 'Usb'
  else if PurposeIdx = 2 then Result := 'Bundle'
  else if IsMove then Result := 'Move'
  else if IsThere and (ThereKind = 'here') then Result := 'Change'
  else Result := 'Install';
end;

procedure CurPageChanged(CurPageID: Integer);
var I: Integer; P: String;
begin
  P := Purpose;
  if CurPageID = wpReady then begin
    WizardForm.PageDescriptionLabel.Caption := CustomMessage('Ready' + P);
    if P = 'Change' then WizardForm.NextButton.Caption := CustomMessage('ButtonChange');
    if P = 'Move' then WizardForm.NextButton.Caption := CustomMessage('ButtonMove');
    if P = 'Usb' then WizardForm.NextButton.Caption := CustomMessage('ButtonErase');
  end;
  if CurPageID = wpFinished then begin
    WizardForm.FinishedLabel.Caption := CustomMessage('Done' + P) + #13#10#13#10 + SetupMessage(msgClickFinish);
    if P = 'Usb' then P := 'Install';
    WizardForm.FinishedHeadingLabel.Caption := CustomMessage('DoneHead' + P);
    WizardForm.FinishedHeadingLabel.AdjustHeight;
    WizardForm.FinishedLabel.Top := WizardForm.FinishedHeadingLabel.Top + WizardForm.FinishedHeadingLabel.Height + ScaleY(12);
    WizardForm.FinishedLabel.AdjustHeight;
  end;
  { the chosen one has the focus, as on Windows' own option pages: ↑ ↓ choose at once · none chosen (AddInstall): Next, so that
    the page does not choose one by itself }
  if (SbState = 'unsigned') and ((CurPageID = PurposePage.ID) or (CurPageID = TherePage.ID)) then WizardForm.ActiveControl := WizardForm.NextButton;
  if CurPageID = PurposePage.ID then
    for I := 0 to GetArrayLength(PurposeRadio) - 1 do if PurposeRadio[I].Checked then WizardForm.ActiveControl := PurposeRadio[I];
  if CurPageID = TherePage.ID then
    for I := 0 to GetArrayLength(ThereRadio) - 1 do if ThereRadio[I].Checked then WizardForm.ActiveControl := ThereRadio[I];
  WizardForm.CancelButton.Visible := (CurPageID <> GuidePage.ID) and (CurPageID <> wpFinished);
  WizardForm.NextButton.Enabled := not ((CurPageID = FindPage.ID) and FindEmpty);
  if (CurPageID = FindPage.ID) and FindEmpty then FindPage.Description := CustomMessage('FindEmptySub');
  if CurPageID = GuidePage.ID then WizardForm.NextButton.Caption := CustomMessage('GuideClose');
end;

{ a bold heading over its body }
procedure SetHeaded(Head, Body: TNewStaticText; H, S: String);
begin
  Head.Caption := H; Body.Caption := S;
end;
procedure PlaceGuide(C: TNewStaticText; var Y: Integer; Gap: Integer);
begin
  C.Top := Y; C.Width := GuidePage.SurfaceWidth; C.AdjustHeight;
  if C.Caption <> '' then Y := C.Top + C.Height + Gap;
end;

{ the guide's words, for what was chosen }
procedure FillGuide;
var Y: Integer; Os: String;
begin
  Os := OtherOs; if Os = '' then Os := CustomMessage('AnOs');
  GuidePage.Caption := CustomMessage('GuideTitleChange');
  GuidePage.Description := CustomMessage('GuideSubLinux');
  GuideWhy.Caption := FmtMessage(CustomMessage('GuideWhyLinux'), [OtherPlace]);
  SetHeaded(GuideHowHead, GuideHow, CustomMessage('GuideHowChangeHead'), FmtMessage(CustomMessage('GuideHowChange'), [Os]));
  SetHeaded(GuideWinHead, GuideWin, CustomMessage('GuideWinHead'), CustomMessage('GuideWin'));
  Y := ScaleY(4);
  PlaceGuide(GuideWhy, Y, ScaleY(24));
  PlaceGuide(GuideHowHead, Y, ScaleY(6));
  PlaceGuide(GuideHow, Y, ScaleY(24));
  PlaceGuide(GuideWinHead, Y, ScaleY(6));
  PlaceGuide(GuideWin, Y, 0);
end;

function AsciiOnly(S: String): Boolean;
var I: Integer;
begin
  Result := True;
  for I := 1 to Length(S) do
    if (Ord(S[I]) < 32) or (Ord(S[I]) > 126) then Result := False;
end;

function Refused(Why: String): Boolean;        { → NextButtonClick's result }
begin
  Result := Why = '';
  if not Result then SuppressibleMsgBox(Why, mbError, MB_OK, IDOK);
end;

{ setup closes without «exit setup?» — the guide's Close · the uninstaller started }
procedure CloseQuietly;
begin
  QuietClose := True;
  WizardForm.CancelButton.Visible := True;     { Inno closes the wizard only through a usable Cancel (12-21: Close did nothing) }
  WizardForm.Close;
end;

procedure RemoveOther;
var L: TStringList; Where, Args, Ask: String; Code: Integer;
begin
  if ThereKind = 'other' then begin Where := OtherPlace; Args := 'uninstall --other'; end
  else begin Where := TherePath; Args := 'uninstall --dest ' + Q(TherePath); end;
  if MineHere then Ask := 'RemoveAsk' else Ask := 'RemoveOtherAsk';
  if MsgBox(FmtMessage(CustomMessage(Ask), [Where]), mbConfirmation, MB_YESNO or MB_DEFBUTTON2) <> IDYES then exit;
  L := TStringList.Create;
  WizardForm.NextButton.Enabled := False;
  Code := RunHelper(Args, L);
  WizardForm.NextButton.Enabled := True;
  if Code = 0 then begin
    MsgBox(FmtMessage(CustomMessage('RemovedOther'), [Where]), mbInformation, MB_OK);
    CloseQuietly;
  end else MsgBox(FmtMessage(CustomMessage('RemoveOtherFail'), [Trim(L.Text)]), mbError, MB_OK);
  L.Free;
end;

function NextButtonClick(CurPageID: Integer): Boolean;
var Cmd, Msg: String; Code: Integer;
begin
  Result := True;
  if (CurPageID = PurposePage.ID) and (PurposeIdx = 0) then
    { a PC whose firmware would refuse our boot loader: say so now, write nothing }
    if SbState = 'unsigned' then begin Result := Refused(CustomMessage('SbUnsigned')); exit; end
    else if SbState = 'untrusted' then begin Result := Refused(FmtMessage(CustomMessage('SbUntrusted'), [SbCa])); exit; end;
  if CurPageID = TherePage.ID then begin
    if NeedGuide then begin FillGuide; exit; end;
    if ThereAct = 'bundle' then exit;
    if (ThereAct = 'remove') and (Bundle or MineHere) and HaveUninstaller(Cmd) and (ThereKind = 'here') then begin
      Result := False;
      if Bundle then Msg := 'RemoveBundleAsk' else Msg := 'RemoveAsk';
      if (MsgBox(FmtMessage(CustomMessage(Msg), [TherePath]), mbConfirmation, MB_YESNO or MB_DEFBUTTON2) = IDYES) then begin
        Exec(RemoveQuotes(Cmd), '/ASKED', '', SW_SHOW, ewNoWait, Code);
        CloseQuietly;
      end;
      exit;
    end;
    if ThereAct = 'remove' then begin     { §rm-any (2026-12-26 user): made by another system — the boot side goes from here }
      Result := False;
      RemoveOther;
      exit;
    end;
    if (ThereKind = 'here') and (SbState = 'unsigned') then begin Result := Refused(CustomMessage('SbUnsigned')); exit; end;
    if (ThereKind = 'here') and (SbState = 'untrusted') then begin Result := Refused(FmtMessage(CustomMessage('SbUntrusted'), [SbCa])); exit; end;
    if IsThere then Result := Refused(WhyNot('install --dest ' + Q(TherePath)))
    else if IsMove and (CompareText(FolderPage.Values[0], NewDir) = 0) then FolderPage.Values[0] := MoveDir
    else if not IsMove and (CompareText(FolderPage.Values[0], TherePath) = 0) then FolderPage.Values[0] := MoveDir;
    exit;
  end;
  if CurPageID = GuidePage.ID then begin Result := False; CloseQuietly; exit; end;
  if CurPageID = FolderPage.ID then begin
    if IsMove then Result := Refused(WhyNot('move --from ' + Q(TherePath) + ' --dest ' + Q(Dest)))
    else Result := Refused(WhyNot('install --dest ' + Q(Dest)));
    exit;
  end;
  if (CurPageID = FindPage.ID) and ((FoundDirs.Count = 0) or (FindPage.SelectedValueIndex < 0)) then begin
    MsgBox(CustomMessage('FindNone'), mbError, MB_OK); Result := False; exit;
  end;
  if CurPageID = MokPage.ID then begin
    if Length(MokPage.Values[0]) < 4 then begin MsgBox(CustomMessage('MokShort'), mbError, MB_OK); Result := False; exit; end;
    if MokPage.Values[0] <> MokPage.Values[1] then begin MsgBox(CustomMessage('MokDiffer'), mbError, MB_OK); Result := False; exit; end;
    if not AsciiOnly(MokPage.Values[0]) then begin MsgBox(CustomMessage('MokAscii'), mbError, MB_OK); Result := False; exit; end;
  end;
  if (CurPageID = UsbPage.ID) then begin
    if (UsbDevs.Count = 0) or (UsbPage.SelectedValueIndex < 0) then begin Result := False; exit; end;
    Result := MsgBox(FmtMessage(CustomMessage('UsbConfirm'), [UsbPage.CheckListBox.ItemCaption[UsbPage.SelectedValueIndex]]),
                     mbConfirmation, MB_YESNO or MB_DEFBUTTON2) = IDYES;
  end;
end;

{ a move can be stopped: the helper looks for this file, puts all back and ends (RunMain then rolls the setup back) ·
  the guide's Close and the uninstaller hand-off end setup without asking }
procedure CancelButtonClick(CurPageID: Integer; var Cancel, Confirm: Boolean);
begin
  if QuietClose then begin Cancel := True; Confirm := False; exit; end;
  if not Moving then exit;
  Cancel := False; Confirm := False;
  SaveStringToFile(CancelFile + '.ask', 'x', False);      { the helper waits while this is there }
  if MsgBox(CustomMessage('StopMove'), mbConfirmation, MB_YESNO or MB_DEFBUTTON2) = IDYES then SaveStringToFile(CancelFile, 'x', False);
  DeleteFile(CancelFile + '.ask');
end;

{ the setup's work (the [Files] AfterInstall of the helper — see there) }
procedure RunMain;
var Code: Integer; Params, Payload, Txt: String;
begin
  Payload := ExpandConstant('{app}\payload');
  if PurposeIdx = 2 then
    Params := 'bundle --dest ' + Q(BundleDir)
  else if PurposeIdx = 1 then
    Params := 'usb --device ' + UsbDevs[UsbPage.SelectedValueIndex] + ' --payload "' + Payload + '" --yes'
  else begin
    if IsMove then Params := 'move --from ' + Q(TherePath) + ' --dest ' + Q(Dest) + ' --cancel-file "' + CancelFile + '"'
    else Params := 'install --dest ' + Q(Dest);
    Params := Params + ' --payload "' + Payload + '"';
    { §mok: the password through a file in the setup's private temp folder (never a command line) — the helper
      reads and deletes it }
    if not ShouldSkipPage(MokPage.ID) then begin
      SaveStringToFile(ExpandConstant('{tmp}\mokpw.txt'), MokPage.Values[0], False);
      Params := Params + ' --mok-password-file "' + ExpandConstant('{tmp}\mokpw.txt') + '"';
    end;
  end;
  WizardForm.StatusLabel.Caption := CustomMessage('Working');
  Moving := IsMove;
  if Moving then begin
    WizardForm.StatusLabel.Caption := CustomMessage('Copying');
    WizardForm.ProgressGauge.Style := npbstNormal;
    WizardForm.ProgressGauge.Min := 0; WizardForm.ProgressGauge.Max := 1000; WizardForm.ProgressGauge.Position := 0;
    WizardForm.CancelButton.Enabled := True;
  end;
  Code := RunLong(Params);
  if Moving then WizardForm.CancelButton.Enabled := False;
  Moving := False;
  DeleteFile(ExpandConstant('{tmp}\mokpw.txt'));
  Log(Format('osa-install exit %d', [Code]));
  Txt := RunOut.Text;
  if Code <> 0 then begin
    { our own box, then the setup is rolled back the way a Cancel does it (no bundle, no uninstall entry left behind):
      Inno shows an exception out of AfterInstall as «내부 오류: … Runtime error (at …)» and then goes ON to «설치 완료» (12-26) }
    if FileExists(CancelFile) then SuppressibleMsgBox(CustomMessage('MoveStopped'), mbInformation, MB_OK, IDOK)
    else SuppressibleMsgBox(FmtMessage(CustomMessage('Failed'), [Trim(Txt)]), mbCriticalError, MB_OK, IDOK);
    WizardForm.CancelButton.Enabled := True;
    CloseQuietly;
    exit;
  end;
  if Pos('BitLocker on ', Txt) > 0 then SuppressibleMsgBox(CustomMessage('BlSuspended'), mbInformation, MB_OK, IDOK);
  { §mok: what the blue screen will want — it comes when OS Adapter is chosen in the firmware menu, no restart asked now }
  if Pos('MOK management', Txt) > 0 then SuppressibleMsgBox(CustomMessage('MokNextKeep'), mbInformation, MB_OK, IDOK);
  if IsMove then
    if SuppressibleMsgBox(FmtMessage(CustomMessage('ForgetAsk'), [Dest, TherePath]), mbConfirmation, MB_YESNO or MB_DEFBUTTON2, IDNO) = IDYES then
      if RunLong('move-forget --dest ' + Q(TherePath)) <> 0 then
        SuppressibleMsgBox(FmtMessage(CustomMessage('ForgetFailed'), [RunOut.Text]), mbError, MB_OK, IDOK);
end;

{ the uninstaller, before its question: our programs closed, no disk mounted — else files stay behind, and with a disk mounted
  the program that unmounts it would be gone (12-26, a real PC) }
function InUseStop: Boolean;
var Code: Integer; M: String;
begin
  Result := False;
  repeat
    if not Exec(ExpandConstant('{app}\osa-install.exe'), 'in-use', '', SW_HIDE, ewWaitUntilTerminated, Code) then exit;
    M := '';
    if Code = 2 then M := 'UnManager';
    if Code = 3 then M := 'UnMounted';
    if Code = 4 then M := 'UnDisks';
    if M = '' then exit;
  until MsgBox(CustomMessage(M), mbError, MB_RETRYCANCEL) = IDCANCEL;
  Result := True;
end;

function HasParam(const P: String): Boolean;
var i: Integer;
begin
  Result := False;
  for i := 1 to ParamCount do if CompareText(ParamStr(i), P) = 0 then Result := True;
end;

{ the uninstaller's icon: Inno gives it Setup's (UninstallIconFile is ignored since Inno 5).  The two .ico files have the same
  layout, so each image is changed in place — nothing in the file moves (the messages at its end stay where they are).
  Already changed (installed over an older one) or not found: left as it is.  When we sign the programs, this must be done before signing. }
procedure UninstallerIcon;
var Exe, New: String; E, A, B: AnsiString; I, N, Off, Len, P: Integer; Done: Boolean;
begin
  Exe := ExpandConstant('{uninstallexe}');
  New := Exe + '.new';
  ExtractTemporaryFile('os-adapter-setup.ico');
  ExtractTemporaryFile('os-adapter-uninstall.ico');
  if not LoadStringFromFile(ExpandConstant('{tmp}\os-adapter-setup.ico'), A) or
     not LoadStringFromFile(ExpandConstant('{tmp}\os-adapter-uninstall.ico'), B) or
     not LoadStringFromFile(Exe, E) then exit;
  if (Length(A) <> Length(B)) or (Copy(A, 1, 6 + 16 * Ord(A[5])) <> Copy(B, 1, 6 + 16 * Ord(A[5]))) then exit;
  Done := False;
  N := Ord(A[5]);
  for I := 0 to N - 1 do begin
    P := 6 + 16 * I + 8;
    Len := Ord(A[P + 1]) + Ord(A[P + 2]) * 256 + Ord(A[P + 3]) * 65536;
    Off := Ord(A[P + 5]) + Ord(A[P + 6]) * 256 + Ord(A[P + 7]) * 65536;
    P := Pos(Copy(A, Off + 1, Len), E);
    if P > 0 then begin
      E := Copy(E, 1, P - 1) + Copy(B, Off + 1, Len) + Copy(E, P + Len, Length(E));
      Done := True;
    end;
  end;
  if not Done then exit;
  if SaveStringToFile(New, E, False) and DeleteFile(Exe) then RenameFile(New, Exe)
  else DeleteFile(New);
end;

procedure SHChangeNotify(Event, Flags, Item1, Item2: Integer); external 'SHChangeNotify@shell32.dll stdcall';

procedure CurStepChanged(CurStep: TSetupStep);
begin
  if CurStep <> ssPostInstall then exit;
  UninstallerIcon;
  { Explorer remembers a program's icon by its path: over an older version (no icons · 12-27) it went on showing the old one }
  SHChangeNotify($08000000, 0, 0, 0);          { SHCNE_ASSOCCHANGED }
end;

procedure InitializeUninstallProgressForm;
var Ico: String;
begin
  Ico := ExpandConstant('{app}\os-adapter-uninstall.ico');
  if FileExists(Ico) then
    InitializeBitmapImageFromIcon(UninstallProgressForm.WizardSmallBitmapImage, Ico, clNone, [32, 48, 64, 256]);
end;

{ ③ only here: Inno's own question («Remove OS Adapter from this computer?») would be untrue — ours is asked, then the uninstaller
  runs again without a question.  The setup asked already (/ASKED): no second question either (2026-12-30, a real PC).
  /BUNDLE · /ALL = that second run: say at the end what was removed }
function InitializeUninstall: Boolean;
var Code: Integer; Ini: AnsiString; Dir: String;
begin
  Result := True;
  if UninstallSilent then exit;
  Result := not InUseStop;
  if not Result then exit;
  if not LoadStringFromFile(ExpandConstant('{commonappdata}\OS Adapter\install.ini'), Ini) or (Pos('bcd_entry = bundle', Ini) = 0) then begin
    if HasParam('/ASKED') then begin
      Result := False;
      Exec(ExpandConstant('{uninstallexe}'), '/SILENT /ALL', '', SW_SHOW, ewNoWait, Code);
    end;
    exit;
  end;
  Result := False;
  Dir := '';
  if Pos('dest = ', Ini) > 0 then begin
    Dir := UTF8Decode(Copy(Ini, Pos('dest = ', Ini) + 7, 400));
    if Pos(#10, Dir) > 0 then Dir := Trim(Copy(Dir, 1, Pos(#10, Dir) - 1));
  end;
  if not HasParam('/ASKED') then
    if MsgBox(FmtMessage(CustomMessage('RemoveBundleAsk'), [Dir]), mbConfirmation, MB_YESNO or MB_DEFBUTTON2) <> IDYES then exit;
  Exec(ExpandConstant('{uninstallexe}'), '/SILENT /BUNDLE', '', SW_SHOW, ewNoWait, Code);
end;

procedure DeinitializeUninstall;
begin
  if HasParam('/ALL') then
    if FileExists(ExpandConstant('{commonappdata}\OS Adapter\install.ini')) then
      MsgBox(FmtMessage(SetupMessage(msgUninstalledMost), ['OS Adapter']), mbError, MB_OK)
    else MsgBox(FmtMessage(SetupMessage(msgUninstalledAll), ['OS Adapter']), mbInformation, MB_OK);
  if HasParam('/BUNDLE') and not FileExists(ExpandConstant('{commonappdata}\OS Adapter\install.ini')) then
    MsgBox(CustomMessage('RemovedBundle'), mbInformation, MB_OK);
end;

{ the «Ready» page names what will be written — the install folder or the stick — not the bundle's folder }
function UpdateReadyMemo(Space, NewLine, MemoUserInfoInfo, MemoDirInfo, MemoTypeInfo, MemoComponentsInfo,
                         MemoGroupInfo, MemoTasksInfo: String): String;
var How: String;
begin
  if PurposeIdx = 2 then
    Result := CustomMessage('MemoBundle') + NewLine + Space + BundleDir
  else if PurposeIdx = 1 then
    Result := CustomMessage('MemoUsb') + NewLine + Space + UsbPage.CheckListBox.ItemCaption[UsbPage.SelectedValueIndex]
  else begin
    if IsMove then Result := CustomMessage('MemoMove') + NewLine + Space + TherePath + '  →  ' + Dest
    else if IsThere and (ThereKind = 'here') then Result := CustomMessage('MemoChange') + NewLine + Space + Dest
    else Result := CustomMessage('MemoFolder') + NewLine + Space + Dest;
    How := CustomMessage('MemoBootHow');
    StringChangeEx(How, #13#10, NewLine + Space, True);      { its second line, under the first }
    Result := Result + NewLine + NewLine + CustomMessage('MemoBoot') + NewLine + Space + How;
    if not ShouldSkipPage(MokPage.ID) then
      Result := Result + NewLine + NewLine + CustomMessage('MemoMok') + NewLine + Space + CustomMessage('MemoMokEnrollKeep');
  end;
end;
