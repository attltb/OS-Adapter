# busy.ps1 on|off <pidfile> — Windows box-check's busy host (tools/win-box-check.sh): one spinning PowerShell per logical CPU,
# each pinned to its CPU (ProcessorAffinity), at normal priority.  Linux box-check.sh's BOXCHK_PINLOAD=1 is the same load.
# The pids go to <pidfile>; «off» stops only those.  Prints how many of them are alive.
# ★Not `cmd //c start /b /affinity` from Git Bash: MSYS turns /b into B:/ («the system cannot find the drive» popups).
param([string]$mode, [string]$pidfile)
if ($mode -eq 'on') {
  $n = [Environment]::ProcessorCount; $ids = @()
  for ($c = 0; $c -lt $n; $c++) {
    $p = Start-Process -FilePath powershell.exe -ArgumentList '-NoProfile', '-Command', 'while ($true) { }' -WindowStyle Hidden -PassThru
    $p.ProcessorAffinity = [IntPtr](1 -shl $c); $ids += $p.Id
  }
  Set-Content -Path $pidfile -Value $ids
} elseif (Test-Path $pidfile) {
  foreach ($i in Get-Content $pidfile) { Stop-Process -Id ([int]$i) -Force -ErrorAction SilentlyContinue }
  Remove-Item $pidfile
}
Start-Sleep 1
$alive = 0; if (Test-Path $pidfile) { foreach ($i in Get-Content $pidfile) { if (Get-Process -Id ([int]$i) -ErrorAction SilentlyContinue) { $alive++ } } }
$alive
