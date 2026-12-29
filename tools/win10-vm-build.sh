#!/usr/bin/env bash
# tools/win10-vm-build.sh — a Windows 10 VM (QEMU + OVMF · Secure Boot on) for the Windows installer / bundle
# round (DESIGN-INSTALL-LAYOUT.md).  Built once from a Windows 10 install USB (Media Creation Tool), unattended;
# afterwards tools/win10-vm.sh boots it and we drive it over ssh.
#
#   tools/win10-vm-build.sh [USB_DIR]     USB_DIR = the mounted install stick (default /media/$USER/ESD-USB)
#   tools/win10-vm-build.sh FILE.iso      … or Microsoft's ISO as it is (12-26 · Windows 11: no TPM · Secure Boot · RAM checks)
#                                         OSA_WIN_EDITION="Windows 11 Pro" (default for an ISO)
#
# Out: build/vmtest/win10/{win10.iso, unattend.iso, base.qcow2, vars.fd, key, key.pub}
#   - win10.iso    = the stick's files as a UEFI-bootable ISO (efisys_noprompt.bin — no «press any key»)
#   - unattend.iso = autounattend.xml (+ firstlogon.ps1) — Windows Setup reads it from any CD root
#   - base.qcow2   = 64 G · SATA (AHCI) + e1000 → in-box drivers only
#   - local admin «osa» / «osa» · autologon · OpenSSH server (key = build/vmtest/win10/key) · port 2222 on the host
# The product key is Microsoft's public generic install key for Pro (selects the edition · never activates).
set -euo pipefail
cd "$(dirname "$0")/.."
USB=${1:-/media/$USER/ESD-USB}
W=build/vmtest/win10
ISO=; EDITION=${OSA_WIN_EDITION:-Windows 10 Pro}
case $USB in *.iso) ISO=$(realpath "$USB"); EDITION=${OSA_WIN_EDITION:-Windows 11 Pro} ;; esac
[ -n "$ISO" ] || [ -f "$USB/sources/install.esd" ] || [ -f "$USB/sources/install.wim" ] || { echo "win10-vm-build: no install.esd/wim under $USB" >&2; exit 1; }
[ -n "$ISO" ] || [ -f "$USB/efi/microsoft/boot/efisys_noprompt.bin" ] || { echo "win10-vm-build: no efisys_noprompt.bin" >&2; exit 1; }
[ -e "$W/base.qcow2" ] && { echo "win10-vm-build: $W/base.qcow2 exists (remove it to rebuild)" >&2; exit 1; }
mkdir -p "$W/unattend"

[ -f "$W/key" ] || ssh-keygen -q -t ed25519 -N '' -C osa-win10-vm -f "$W/key"
PUB=$(cat "$W/key.pub")

if [ -n "$ISO" ]; then ln -sfn "$ISO" "$W/win10.iso"
elif [ ! -f "$W/win10.iso" ]; then
  echo "win10-vm-build: ISO from $USB"
  xorriso -as mkisofs -quiet -iso-level 3 -J -joliet-long -r -V WIN10_OSA \
    -b boot/etfsboot.com -no-emul-boot -boot-load-size 8 \
    -eltorito-alt-boot -e efi/microsoft/boot/efisys_noprompt.bin -no-emul-boot \
    -o "$W/win10.iso.part" "$USB"
  mv "$W/win10.iso.part" "$W/win10.iso"
fi

cat > "$W/unattend/autounattend.xml" <<'EOF'
<?xml version="1.0" encoding="utf-8"?>
<unattend xmlns="urn:schemas-microsoft-com:unattend" xmlns:wcm="http://schemas.microsoft.com/WMIConfig/2002/State">
  <settings pass="windowsPE">
    <component name="Microsoft-Windows-International-Core-WinPE" processorArchitecture="amd64" publicKeyToken="31bf3856ad364e35" language="neutral" versionScope="nonSxS">
      <SetupUILanguage><UILanguage>ko-KR</UILanguage></SetupUILanguage>
      <InputLocale>0412:00000412</InputLocale><SystemLocale>ko-KR</SystemLocale>
      <UILanguage>ko-KR</UILanguage><UserLocale>ko-KR</UserLocale>
    </component>
    <component name="Microsoft-Windows-Setup" processorArchitecture="amd64" publicKeyToken="31bf3856ad364e35" language="neutral" versionScope="nonSxS">
      <RunSynchronous>
        <RunSynchronousCommand wcm:action="add"><Order>1</Order><Path>reg add HKLM\SYSTEM\Setup\LabConfig /v BypassTPMCheck /t REG_DWORD /d 1 /f</Path></RunSynchronousCommand>
        <RunSynchronousCommand wcm:action="add"><Order>2</Order><Path>reg add HKLM\SYSTEM\Setup\LabConfig /v BypassRAMCheck /t REG_DWORD /d 1 /f</Path></RunSynchronousCommand>
        <RunSynchronousCommand wcm:action="add"><Order>3</Order><Path>reg add HKLM\SYSTEM\Setup\LabConfig /v BypassSecureBootCheck /t REG_DWORD /d 1 /f</Path></RunSynchronousCommand>
      </RunSynchronous>
      <DiskConfiguration>
        <Disk wcm:action="add">
          <DiskID>0</DiskID><WillWipeDisk>true</WillWipeDisk>
          <CreatePartitions>
            <CreatePartition wcm:action="add"><Order>1</Order><Type>EFI</Type><Size>260</Size></CreatePartition>
            <CreatePartition wcm:action="add"><Order>2</Order><Type>MSR</Type><Size>16</Size></CreatePartition>
            <CreatePartition wcm:action="add"><Order>3</Order><Type>Primary</Type><Extend>true</Extend></CreatePartition>
          </CreatePartitions>
          <ModifyPartitions>
            <ModifyPartition wcm:action="add"><Order>1</Order><PartitionID>1</PartitionID><Format>FAT32</Format><Label>System</Label></ModifyPartition>
            <ModifyPartition wcm:action="add"><Order>2</Order><PartitionID>3</PartitionID><Format>NTFS</Format><Label>Windows</Label><Letter>C</Letter></ModifyPartition>
          </ModifyPartitions>
        </Disk>
      </DiskConfiguration>
      <ImageInstall><OSImage>
        <InstallFrom><MetaData wcm:action="add"><Key>/IMAGE/NAME</Key><Value>@EDITION@</Value></MetaData></InstallFrom>
        <InstallTo><DiskID>0</DiskID><PartitionID>3</PartitionID></InstallTo>
      </OSImage></ImageInstall>
      <UserData>
        <ProductKey><Key>VK7JG-NPHTM-C97JM-9MPGT-3V66T</Key><WillShowUI>Never</WillShowUI></ProductKey>
        <AcceptEula>true</AcceptEula>
      </UserData>
    </component>
  </settings>
  <settings pass="specialize">
    <component name="Microsoft-Windows-Shell-Setup" processorArchitecture="amd64" publicKeyToken="31bf3856ad364e35" language="neutral" versionScope="nonSxS">
      <ComputerName>OSA-WIN10</ComputerName><TimeZone>Korea Standard Time</TimeZone>
    </component>
  </settings>
  <settings pass="oobeSystem">
    <component name="Microsoft-Windows-International-Core" processorArchitecture="amd64" publicKeyToken="31bf3856ad364e35" language="neutral" versionScope="nonSxS">
      <InputLocale>0412:00000412</InputLocale><SystemLocale>ko-KR</SystemLocale>
      <UILanguage>ko-KR</UILanguage><UserLocale>ko-KR</UserLocale>
    </component>
    <component name="Microsoft-Windows-Shell-Setup" processorArchitecture="amd64" publicKeyToken="31bf3856ad364e35" language="neutral" versionScope="nonSxS">
      <OOBE>
        <HideEULAPage>true</HideEULAPage><HideOEMRegistrationScreen>true</HideOEMRegistrationScreen>
        <HideOnlineAccountScreens>true</HideOnlineAccountScreens><HideWirelessSetupInOOBE>true</HideWirelessSetupInOOBE>
        <ProtectYourPC>3</ProtectYourPC><SkipMachineOOBE>true</SkipMachineOOBE><SkipUserOOBE>true</SkipUserOOBE>
      </OOBE>
      <UserAccounts><LocalAccounts>
        <LocalAccount wcm:action="add">
          <Name>osa</Name><Group>Administrators</Group>
          <Password><Value>osa</Value><PlainText>true</PlainText></Password>
        </LocalAccount>
      </LocalAccounts></UserAccounts>
      <AutoLogon><Enabled>true</Enabled><Username>osa</Username><LogonCount>9999</LogonCount>
        <Password><Value>osa</Value><PlainText>true</PlainText></Password></AutoLogon>
      <FirstLogonCommands>
        <SynchronousCommand wcm:action="add"><Order>1</Order>
          <CommandLine>cmd /c for %d in (D E F G H) do if exist %d:\firstlogon.ps1 powershell -NoProfile -ExecutionPolicy Bypass -File %d:\firstlogon.ps1</CommandLine>
          <Description>OpenSSH + test setup</Description></SynchronousCommand>
      </FirstLogonCommands>
    </component>
  </settings>
</unattend>
EOF

sed -i "s/@EDITION@/$EDITION/" "$W/unattend/autounattend.xml"
cat > "$W/unattend/firstlogon.ps1" <<EOF
\$ErrorActionPreference = 'Continue'
Start-Transcript -Path C:\\osa-firstlogon.log
powercfg /hibernate off
powercfg /change standby-timeout-ac 0
powercfg /change monitor-timeout-ac 0
Set-NetConnectionProfile -NetworkCategory Private -ErrorAction SilentlyContinue
# OpenSSH server: a Feature on Demand (Windows Update) — retry a few times
for (\$i = 0; \$i -lt 10; \$i++) {
  Add-WindowsCapability -Online -Name OpenSSH.Server~~~~0.0.1.0
  if ((Get-WindowsCapability -Online -Name OpenSSH.Server~~~~0.0.1.0).State -eq 'Installed') { break }
  Start-Sleep 30
}
Set-Service sshd -StartupType Automatic
Start-Service sshd
New-NetFirewallRule -Name osa-sshd -DisplayName 'OpenSSH (osa)' -Protocol TCP -LocalPort 22 -Action Allow -Direction Inbound -ErrorAction SilentlyContinue
Set-Content -Encoding ascii C:\\ProgramData\\ssh\\administrators_authorized_keys '$PUB'
icacls C:\\ProgramData\\ssh\\administrators_authorized_keys /inheritance:r /grant 'Administrators:F' /grant 'SYSTEM:F'
New-ItemProperty -Path 'HKLM:\\SOFTWARE\\OpenSSH' -Name DefaultShell -Value 'C:\\Windows\\System32\\WindowsPowerShell\\v1.0\\powershell.exe' -PropertyType String -Force
Restart-Service sshd
Set-Content C:\\osa-firstlogon.done 'ok'
Stop-Transcript
EOF
xorriso -as mkisofs -quiet -J -r -V OSA_UNATTEND -o "$W/unattend.iso" "$W/unattend"

qemu-img create -q -f qcow2 "$W/base.qcow2" 64G
cp /usr/share/OVMF/OVMF_VARS_4M.ms.fd "$W/vars.fd"
echo "win10-vm-build: installing (unattended · watch with tools/win10-vm.sh shot)"
tools/win10-vm.sh install
# Microsoft's own ISO waits for «Press any key to boot from CD»
[ -z "$ISO" ] || for _ in $(seq 25); do tools/win10-vm.sh key ret; sleep 0.5; done
