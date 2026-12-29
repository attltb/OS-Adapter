#!/usr/bin/env bash
# tools/win10-vm.sh — drive the Windows 10 test VM (tools/win10-vm-build.sh makes it).
#
#   tools/win10-vm.sh install          boot base.qcow2 with the install ISOs (the build script calls this)
#   tools/win10-vm.sh start [fresh]    boot work.qcow2 (an overlay on base.qcow2 · «fresh» = new overlay + vars)
#                                      OSA_WIN_EXTRA="<qemu args>" adds drives (a USB stick: -device usb-storage …)
#                                      OSA_WIN_MEM=<MB> (3072) · OSA_WIN_SMP=<n> (3)
#                                      OSA_WIN_TPM=1 = with a TPM 2.0 (swtpm · state in build/vmtest/win10/tpm)
#   tools/win10-vm.sh sb-off           Secure Boot off, boot entries kept (virt-fw-vars — tools/tools.conf)
#   tools/win10-vm.sh shot [FILE.png]  screen → PNG (default build/vmtest/win10/shot.png)
#   tools/win10-vm.sh ssh [CMD…]       PowerShell over ssh (host port 2222)
#   tools/win10-vm.sh scp SRC… DST     copy to the VM (DST like 'C:/osa/')
#   tools/win10-vm.sh stop             ACPI power off (waits) · kill = hard stop
#   tools/win10-vm.sh wait-ssh [SECS]  until ssh answers
set -euo pipefail
cd "$(dirname "$0")/.."
W=build/vmtest/win10
MON=$W/mon.sock
PID=$W/qemu.pid
SSHO=(-i "$W/key" -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -o ConnectTimeout=5)

mon() { python3 - "$MON" "$1" <<'PY'
import socket, sys, time
s = socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); s.settimeout(5)
time.sleep(0.2); s.recv(65536)
s.sendall((sys.argv[2] + "\n").encode()); time.sleep(0.5)
try: print(s.recv(65536).decode(errors="replace"))
except Exception: pass
PY
}
running() { [ -f "$PID" ] && kill -0 "$(cat "$PID")" 2>/dev/null; }

boot() {  # $1 = disk · $2 = vars · rest = extra args
  local disk=$1 vars=$2; shift 2
  running && { echo "win10-vm: already running (pid $(cat "$PID"))" >&2; exit 1; }
  local bidx=,bootindex=1
  [ -n "${OSA_WIN_NOBOOTIDX:-}" ] && bidx=
  local code=/usr/share/OVMF/OVMF_CODE_4M.secboot.fd
  # OSA_WIN_TPM=1: a TPM 2.0 (swtpm — its state in $W/tpm, kept with work.qcow2: BitLocker's sealed key lives there)
  local tpm=()
  if [ "${OSA_WIN_TPM:-0}" = 1 ]; then
    command -v swtpm >/dev/null || { echo "win10-vm: no swtpm (sudo apt install swtpm swtpm-tools)" >&2; exit 1; }
    mkdir -p "$W/tpm"
    pkill -f "swtpm socket --tpmstate dir=$(realpath "$W")/tpm" 2>/dev/null || true
    swtpm socket --tpmstate dir="$(realpath "$W")/tpm" --ctrl type=unixio,path="$W/tpm.sock" --tpm2 --daemon \
          --log file="$W/tpm.log"
    for _ in $(seq 20); do [ -S "$W/tpm.sock" ] && break; sleep 0.1; done
    tpm=(-chardev socket,id=chrtpm,path="$W/tpm.sock" -tpmdev emulator,id=tpm0,chardev=chrtpm -device tpm-tis,tpmdev=tpm0)
  fi
  # shellcheck disable=SC2086
  qemu-system-x86_64 -name osa-win10 -machine q35,smm=on,accel=kvm -cpu host -smp "${OSA_WIN_SMP:-3}" -m "${OSA_WIN_MEM:-3072}" \
    -global driver=cfi.pflash01,property=secure,value=on \
    -drive if=pflash,format=raw,readonly=on,file="$code" \
    -drive if=pflash,format=raw,file="$vars" \
    -device ahci,id=ahci -drive id=d0,file="$disk",if=none,format=qcow2 -device ide-hd,drive=d0,bus=ahci.0$bidx \
    -netdev user,id=n0,hostfwd=tcp:127.0.0.1:2222-:22 -device e1000,netdev=n0 \
    -device qemu-xhci,id=xhci -device usb-tablet \
    -vga std -display none -monitor unix:"$MON",server,nowait \
    -rtc base=localtime "${tpm[@]}" "$@" ${OSA_WIN_EXTRA:-} \
    -daemonize -pidfile "$PID"
  echo "win10-vm: running (pid $(cat "$PID"))"
}

case ${1:-} in
  install)
    # no bootindex anywhere: a bootindex makes OVMF put the CD back in front of «Windows Boot Manager» on every
    # boot → efisys_noprompt restarts Setup forever.  Without it the empty disk falls through to the CD once and
    # Setup's own BootOrder entry wins afterwards.
    OSA_WIN_NOBOOTIDX=1 boot "$W/base.qcow2" "$W/vars.fd" \
      -drive id=cd0,file="$W/win10.iso",if=none,media=cdrom,readonly=on -device ide-cd,drive=cd0,bus=ahci.1 \
      -drive id=cd1,file="$W/unattend.iso",if=none,media=cdrom,readonly=on -device ide-cd,drive=cd1,bus=ahci.2 ;;
  start)
    if [ "${2:-}" = fresh ] || [ ! -f "$W/work.qcow2" ]; then
      rm -rf "$W/work.qcow2" "$W/tpm"
      qemu-img create -q -f qcow2 -b base.qcow2 -F qcow2 "$W/work.qcow2"
      cp "$W/vars.fd" "$W/work-vars.fd"
    fi
    boot "$W/work.qcow2" "$W/work-vars.fd" ;;
  sb-off)  # Secure Boot off for work.qcow2 — delete PK (setup mode) · boot entries stay · «start fresh» brings it back
    running && { echo "win10-vm: stop it first" >&2; exit 1; }
    FWV=$(tools/osa-tool.sh virt-fw-vars) || exit 1
    "$FWV" -i "$W/work-vars.fd" -o "$W/work-vars.fd.new" -d PK 2>/dev/null
    mv "$W/work-vars.fd.new" "$W/work-vars.fd"; echo "win10-vm: Secure Boot off (PK deleted)" ;;
  shot)
    out=$(realpath -m "${2:-$W/shot.png}")
    mon "screendump $out -f png" >/dev/null; echo "$out" ;;
  ps)   # a PowerShell script on stdin (no quoting games · UTF-8 output) — tools/win10-vm.sh ps <<'EOF' … EOF
    enc=$( { printf '[Console]::OutputEncoding=[Text.Encoding]::UTF8; $ProgressPreference="SilentlyContinue"\n'; cat; } \
           | iconv -f UTF-8 -t UTF-16LE | base64 -w0)
    exec ssh "${SSHO[@]}" -p 2222 osa@127.0.0.1 "powershell -NoProfile -NonInteractive -EncodedCommand $enc" ;;
  key)  # QEMU key names, one press each: tools/win10-vm.sh key tab tab ret   (alt-n = a chord)
    shift; for k in "$@"; do mon "sendkey $k" >/dev/null; done ;;
  type)  # tools/win10-vm.sh type 'text' — US keyboard, through sendkey (firmware · GRUB · MokManager)
    shift
    python3 - "$MON" "$*" <<'PY2'
import socket, sys, time
m = {' ': 'spc', '-': 'minus', '=': 'equal', '/': 'slash', '\\': 'backslash', '.': 'dot', ',': 'comma', ';': 'semicolon',
     "'": 'apostrophe', '[': 'bracket_left', ']': 'bracket_right', '`': 'grave_accent', '\n': 'ret'}
sh = {'$': '4', '(': '9', ')': '0', '"': 'apostrophe', '_': 'minus', ':': 'semicolon', '{': 'bracket_left', '}': 'bracket_right',
      '|': 'backslash', '*': '8', '!': '1', '@': '2', '#': '3', '%': '5', '^': '6', '&': '7', '+': 'equal', '<': 'comma', '>': 'dot', '?': 'slash', '~': 'grave_accent'}
s = socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); time.sleep(0.2); s.recv(65536)
for c in sys.argv[2]:
    if c in sh: k = 'shift-' + sh[c]
    elif c.isupper(): k = 'shift-' + c.lower()
    else: k = m.get(c, c)
    s.sendall(('sendkey ' + k + '\n').encode()); time.sleep(0.05)
time.sleep(0.3)
PY2
    ;;
  click) # tools/win10-vm.sh click X Y — screen pixels (usb-tablet: absolute)
    # HMP mouse_move on the usb-tablet (absolute) takes 0..0x7fff — scaled from the screen (default 1280x800)
    mon "mouse_move $(( $2 * 32767 / ${OSA_WIN_W:-1280} )) $(( $3 * 32767 / ${OSA_WIN_H:-800} ))" >/dev/null
    sleep 0.3                    # the move lands first — else the press happens where the pointer WAS
    mon "mouse_button 1" >/dev/null; mon "mouse_button 0" >/dev/null ;;
  uikeys) # tools/win10-vm.sh uikeys "<window title>" "<SendKeys string>" — in the logged-on session (a task),
          # the window brought to front first: tasks start windows without focus, and QEMU keys go to the focus
    t=${2//\'/\'\'}; k=${3//\'/\'\'}
    "$0" ps <<EOF
Set-Content -Encoding UTF8 C:\\osa\\uikeys.ps1 @'
\$w = New-Object -ComObject WScript.Shell
for (\$i = 0; \$i -lt 20 -and -not \$w.AppActivate('$t'); \$i++) { Start-Sleep -Milliseconds 250 }
Start-Sleep -Milliseconds 300
\$w.SendKeys('$k')
'@
\$a = New-ScheduledTaskAction -Execute powershell.exe -Argument '-NoProfile -WindowStyle Hidden -ExecutionPolicy Bypass -File C:\\osa\\uikeys.ps1'
\$p = New-ScheduledTaskPrincipal -UserId osa -LogonType Interactive -RunLevel Highest
Register-ScheduledTask -TaskName osa-uikeys -Action \$a -Principal \$p -Force | Out-Null
Start-ScheduledTask osa-uikeys
while ((Get-ScheduledTask osa-uikeys).State -eq 'Running') { Start-Sleep -Milliseconds 200 }
EOF
    ;;
  uiclick) # tools/win10-vm.sh uiclick "<window title>" "<button text start>" ("" = restore + to front) — BM_CLICK to that Win32 button of
           # that window, from the logged-on session (no focus, no coordinates).  Text as shown («마운트(M)» → «마운트»).
    t=${2//\'/\'\'}; b=${3//\'/\'\'}
    "$0" ps <<EOF
Set-Content -Encoding UTF8 C:\\osa\\uiclick.ps1 @'
Add-Type @"
using System; using System.Text; using System.Runtime.InteropServices;
public static class U {
  public delegate bool P(IntPtr h, IntPtr l);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern IntPtr FindWindow(string c, string t);
  [DllImport("user32.dll")] public static extern bool EnumChildWindows(IntPtr h, P f, IntPtr l);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern int GetWindowText(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll")] public static extern IntPtr SendMessage(IntPtr h, int m, IntPtr w, IntPtr l);
  [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr h, int c);
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  public static string Click(string title, string text) {
    IntPtr w = FindWindow(null, title); if (w == IntPtr.Zero) return "no window";
    if (text == "") { ShowWindow(w, 9); SetForegroundWindow(w); return "front"; }   // "" = restore + bring to front
    IntPtr hit = IntPtr.Zero;
    EnumChildWindows(w, (h, l) => { var s = new StringBuilder(256); GetWindowText(h, s, 256);
      if (s.ToString().Replace("&", "").StartsWith(text)) { hit = h; return false; } return true; }, IntPtr.Zero);
    if (hit == IntPtr.Zero) return "no such button";
    SendMessage(hit, 0x00F5, IntPtr.Zero, IntPtr.Zero); return "clicked";
  }
}
"@
[U]::Click('$t', '$b') | Set-Content C:\\osa\\uiclick.out
'@
\$a = New-ScheduledTaskAction -Execute powershell.exe -Argument '-NoProfile -WindowStyle Hidden -ExecutionPolicy Bypass -File C:\\osa\\uiclick.ps1'
\$p = New-ScheduledTaskPrincipal -UserId osa -LogonType Interactive -RunLevel Highest
Register-ScheduledTask -TaskName osa-uiclick -Action \$a -Principal \$p -Force | Out-Null
Remove-Item C:\\osa\\uiclick.out -ErrorAction SilentlyContinue
Start-ScheduledTask osa-uiclick
while ((Get-ScheduledTask osa-uiclick).State -eq 'Running') { Start-Sleep -Milliseconds 200 }
Get-Content C:\\osa\\uiclick.out -ErrorAction SilentlyContinue
EOF
    ;;
  ssh) shift; exec ssh "${SSHO[@]}" -p 2222 osa@127.0.0.1 "$@" ;;
  scp) shift; dst=${!#}; set -- "${@:1:$#-1}"; exec scp "${SSHO[@]}" -P 2222 "$@" "osa@127.0.0.1:$dst" ;;
  wait-ssh)
    end=$((SECONDS + ${2:-600}))
    until ssh "${SSHO[@]}" -p 2222 osa@127.0.0.1 'echo ok' 2>/dev/null | grep -q ok; do
      [ $SECONDS -ge $end ] && { echo "win10-vm: ssh timeout" >&2; exit 1; }
      sleep 10
    done; echo "win10-vm: ssh up" ;;
  stop)
    running || exit 0
    mon system_powerdown >/dev/null
    for _ in $(seq 120); do running || { echo "win10-vm: off"; exit 0; }; sleep 1; done
    echo "win10-vm: still running after 120 s (tools/win10-vm.sh kill)" >&2; exit 1 ;;
  kill) running && kill "$(cat "$PID")"; rm -f "$PID" ;;
  *) sed -n '2,15p' "$0"; exit 1 ;;
esac
