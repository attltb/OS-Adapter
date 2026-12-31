# tools/multi-check.ps1 — tools/multi-check.sh 의 윈도우 판: 윈도우 박스 러너에서 여러 머신 동시에 켜기 (§multi)
#   -Exe <osa-vmm.exe> -Inst <설치 폴더: machines\one · two · zshare (one 의 디스크) · disks> -Out <결과 폴더>
#   설치 폴더 = 리눅스에서 multi-check.sh 가 만든 것을 그대로 옮긴다.  키 · 화면 = 이름 붙은 이벤트 (OSA_RUN_TAG · wbox 와 같다).
param([string]$Exe, [string]$Inst, [string]$Out, [string]$Launch = "$PSScriptRoot\wbox-launch.ps1", [int]$Hold = 0)
New-Item -ItemType Directory -Force $Out, "$Inst\manager" | Out-Null
Remove-Item "$Out\*" -Force -ea 0
$log = "$Out\vmm.log"; $script:fail = 0; $T = 'mc'
$env:OSA_MANAGER='1'; $env:OSA_REMOTE='1'; $env:OSA_INSTALL=$Inst; $env:META_MOUNT="$Inst\manager"; $env:OSA_ASSETS="$Inst\boot"; $env:KVM_RUN_SECS='0'
$env:OSA_RUN_TAG=$T; $env:SHOT_PATH="$Out\shot.ppm"; $env:KEY_PATH="$Out\key"; 'OSA_MANAGER_START','OSA_MANAGER_LAST','OSA_PIDFILE','CPU' | % { Remove-Item "env:$_" -ea 0 }
function Log { $f=[IO.File]::Open($log,'Open','Read','ReadWrite'); $r=New-Object IO.StreamReader($f); $s=$r.ReadToEnd(); $r.Close(); $s }
function Count($re) { [regex]::Matches((Log), $re).Count }
function Wait($re, $n=1, $sec=20) { for ($i=0; $i -lt $sec*5; $i++) { if ((Count $re) -ge $n) { return $true }; Start-Sleep -m 200 }; $false }
function Sig($what, $tag) { try { $e=[Threading.EventWaitHandle]::OpenExisting("Local\osa-$what-$tag"); [void]$e.Set(); $e.Close() } catch { "  (no event $what $tag)" } }
function Key { foreach ($k in $args) { [IO.File]::WriteAllText("$Out\key", "key $k`n"); Sig key $T; Start-Sleep -m 500 } }
function Shot($n, $tag=$T) { Remove-Item "$Out\shot.ppm" -ea 0; Sig shot $tag; for ($i=0; $i -lt 20 -and !(Test-Path "$Out\shot.ppm"); $i++) { Start-Sleep -m 200 }; Start-Sleep -m 400; Move-Item "$Out\shot.ppm" "$Out\$n.ppm" -Force -ea 0 }
function Chk($t, $ok) { if ($ok) { "  통과  $t" } else { "  ★실패 $t"; $script:fail=1 } }
function Pids { @(Get-CimInstance Win32_Process -Filter "Name='osa-vmm.exe'" | % { $_.ProcessId }) }
function Mgr { $p = & $Launch -Exe $Exe -Dir $Inst -Out $log -Err "$Out\err.log"; [void](Wait '\[manager\] screen' 1 40); Start-Sleep -m 700; $p }
try {
$mg = Mgr; "[multi] Manager $mg"
Key home enter;            Chk 'one 이 따로 켜진다' (Wait "'one' in a window of its own . process [1-9]"); Chk 'one 의 게스트가 돈다' (Wait 'guest runs on' 1 40)
Chk 'Manager 는 남는다' ((Pids) -contains $mg); Shot list-one
Key home down enter;       Chk 'two 도 켜진다' (Wait 'guest runs on' 2 40); Chk '프로세스 셋' ((Pids).Count -eq 3); Start-Sleep 3
Shot one-guest "$T-one"; Shot two-guest "$T-two"
$c=[regex]::Matches((Log), 'vCPU 스레드 \d+ . 코어 (\d+)') | % { $_.Groups[1].Value }; Chk "vCPU 코어가 다르다 ($c)" (@($c | sort -Unique).Count -eq 2)
$m=[regex]::Matches((Log), 'Initialized, MAC=(\S+)') | % { $_.Groups[1].Value }; Chk "MAC 이 다르다 ($m)" (@($m).Count -eq 2 -and @($m | sort -Unique).Count -eq 2)
Key home down down enter;  Start-Sleep 3; Chk '디스크를 같이 쓰는 zshare 는 거절' ((Count "'zshare' in a window") -eq 0); Shot refused
$n=(Pids).Count; Key home enter; Start-Sleep 1; Chk '켜진 머신에서 Enter = 새로 켜지 않음' ((Pids).Count -eq $n)
if ($Hold) { "[multi] $Hold 초 그대로 둔다"; Start-Sleep $Hold; Shot one-later "$T-one"; Shot two-later "$T-two" }
$g=Count 'guest runs on'; [IO.File]::WriteAllText("$Out\key", "reset`n"); Sig key "$T-one"; Start-Sleep -m 400
Key home down down enter;  Chk 'one 이 다시 시작한다' (Wait 'guest runs on' ($g+1) 40); Start-Sleep 1
Chk '다시 시작하는 동안에도 zshare 는 거절' ((Count "'zshare' in a window") -eq 0); Chk 'Manager 는 one 이 꺼졌다고 보지 않는다' ((Count "'one' is (off|gone)") -eq 0)
Key home right down enter; Shot turnoff; Key up enter; Chk 'Turn It Off 로 one 이 꺼진다' (Wait "'one' is off" 1 20)
Chk 'two 는 남는다' ((Count "'two' is (off|gone)") -eq 0)
Key esc esc home down down enter; $g=Count 'guest runs on'; Chk '이제 zshare 가 켜진다' (Wait "'zshare' in a window"); [void](Wait 'guest runs on' ($g+1) 40)
$z=[regex]::Match((Log), "'zshare' in a window of its own . process (\d+)").Groups[1].Value; Stop-Process -Id $z -Force; Chk 'Manager 가 죽은 것을 안다' (Wait "'zshare' is gone" 1 10); Shot died
$left=Pids; Stop-Process -Id $mg -Force; Start-Sleep 2; Chk 'Manager 가 끝나도 two 는 돈다' ((Pids).Count -eq 1 -and $left.Count -eq 2)
Copy-Item $log "$Out\vmm1.log"; Start-Sleep -m 300; $log = "$Out\vmm2.log"; $mg = Mgr; Shot reopened
Key home down enter; Start-Sleep 1; Chk '다시 연 Manager 도 two 가 켜진 것을 안다' ((Pids).Count -eq 2)
Key right down enter up enter; Start-Sleep 3; Chk '다시 연 Manager 에서 two 를 끈다' ((Pids).Count -eq 1)
} catch { "★$_"; $script:fail=1 } finally { Pids | % { Stop-Process -Id $_ -Force -ea 0 } }
if ($script:fail) { '[multi] ★실패 있음' } else { '[multi] 모두 통과' }
