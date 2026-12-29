# mem.ps1 — 메모리 한 줄 (win-box-check.sh 가 판 동안 15 초마다 부른다 · 12-18 판이 «메모리 부족» 으로 끊긴 원인을 가르려고).
#   free · avail = 쓸 수 있는 물리 (MB) · commit = 약속량 / 한도 · standby = 파일 캐시 · vmm = osa-vmm 의 실사용 (working set) · 약속량 (private).
#   쓸 수 있는 물리가 1 GB 아래면 실사용 큰 프로세스 다섯을 덧붙인다.
$c = Get-Counter '\Memory\Committed Bytes','\Memory\Commit Limit','\Memory\Available MBytes','\Memory\Standby Cache Normal Priority Bytes' -ErrorAction SilentlyContinue
$v = $c.CounterSamples | ForEach-Object { [int64]$_.CookedValue }
$p = Get-Process osa-vmm -ErrorAction SilentlyContinue | Select-Object -First 1
$s = "{0} avail={1}MB commit={2}/{3}MB standby={4}MB vmm ws={5}MB private={6}MB" -f (Get-Date -Format HH:mm:ss), $v[2], [int]($v[0]/1MB), [int]($v[1]/1MB), [int]($v[3]/1MB), $(if($p){[int]($p.WorkingSet64/1MB)}else{0}), $(if($p){[int]($p.PrivateMemorySize64/1MB)}else{0})
if ($v[2] -lt 1024) { $s += " | top: " + ((Get-Process | Sort-Object WorkingSet64 -Descending | Select-Object -First 5 | ForEach-Object { "{0}={1}" -f $_.Name, [int]($_.WorkingSet64/1MB) }) -join ' ') }
$s
