# tools/launch-check.ps1 — tools/launch-check.sh 의 윈도우 판: Manager 는 하나 (§one-mgr) · --start (§mgr-start) · 바탕화면 바로가기 (§shortcut)
#   -Bin <osa-manager.exe · osa-vmm.exe 폴더> -Inst <설치 폴더: machines\one · two · zshare (one 의 디스크) · disks> -Out <새 결과 폴더>
#   설치 폴더 = 리눅스에서 multi-check.sh 가 만든 것 · 로그온한 세션에서 · 시험용 가상 PC 에서만 (바탕화면에 바로가기를, ProgramData 에 install.ini 를 남긴다)
param([string]$Bin, [string]$Inst, [string]$Out)
New-Item -ItemType Directory -Force $Out, "$Inst\manager" | Out-Null
$log = "$env:LOCALAPPDATA\OS Adapter\manager.log"; $script:fail = 0; $desk = [Environment]::GetFolderPath('Desktop'); $env:KEY_PATH = "$Out\key"; $env:SHOT_PATH = "$Out\shot.ppm"
Add-Type 'using System; using System.Runtime.InteropServices; public static class Fg { [DllImport("user32.dll")] static extern IntPtr GetForegroundWindow(); [DllImport("user32.dll")] static extern int GetWindowThreadProcessId(IntPtr h, out int p); public static int Pid() { int p; GetWindowThreadProcessId(GetForegroundWindow(), out p); return p; } }'
function Log { try { $f=[IO.File]::Open($log,'Open','Read','ReadWrite'); $r=New-Object IO.StreamReader($f); $s=$r.ReadToEnd(); $r.Close(); $s } catch { '' } }
function Count($re) { [regex]::Matches((Log), $re).Count }
function W([scriptblock]$cond, $sec=15) { for ($wi=0; $wi -lt $sec*5; $wi++) { if (& $cond) { return $true }; Start-Sleep -m 200 }; $false }
function Sig($what, $tag) { try { $e=[Threading.EventWaitHandle]::OpenExisting("Local\osa-$what-$tag"); [void]$e.Set(); $e.Close() } catch { "  (no event $what $tag)" } }
function Key($tag) { foreach ($k in $args) { [IO.File]::WriteAllText("$Out\key", "key $k`n"); Sig key $tag; Start-Sleep -m 400 } }
function Shot($n, $tag) { Sig shot $tag; [void](W { Test-Path "$Out\shot.ppm" } 4); Start-Sleep -m 300; Move-Item "$Out\shot.ppm" "$Out\$n.ppm" -Force -ea 0 }
function Chk($t, $ok) { if ($ok) { "  통과  $t" } else { "  ★실패 $t"; $script:fail=1 } }
function Pids { @(Get-Process osa-vmm -ea 0 | % { $_.Id }) }
function Run($tag) { $env:OSA_RUN_TAG = $tag; $a = @($args | % { '"' + $_ + '"' }); if ($a) { Start-Process "$Bin\osa-manager.exe" $a } else { Start-Process "$Bin\osa-manager.exe" } }
function Lnk($n) { if (Test-Path "$desk\$n.lnk") { (New-Object -ComObject WScript.Shell).CreateShortcut("$desk\$n.lnk") } }
function Title($p) { (Get-Process -Id $p -ea 0).MainWindowTitle }
function StopAll { Pids | % { Stop-Process -Id $_ -Force -ea 0 }; Start-Sleep 1 }
try {
'[launch] 하나만'
Run mg $Inst; [void](W { (Count '\[manager\] screen') -ge 1 } 30); Start-Sleep 1; $mg = Pids; Chk "Manager 하나 ($mg)" ($mg.Count -eq 1); $mg = $mg[0]
$np = Start-Process notepad -PassThru; Start-Sleep 2; $n = [Fg]::Pid()
Run x $Inst.ToUpper(); Chk '둘째는 스스로 끝난다 (글자 크기가 달라도)' (W { (Count 'is open already') -ge 1 -and (Pids).Count -eq 1 }); Start-Sleep -m 500
Chk "첫째 창이 앞으로 온다 (앞: $n → $([Fg]::Pid()))" ($n -ne $mg -and [Fg]::Pid() -eq $mg); Stop-Process -Id $np.Id -ea 0
Chk '첫째의 로그가 남아 있다' ((Count '\[manager\] screen') -ge 1)
'[launch] --start'
Run s --start one $Inst; Chk 'Manager 가 있어도 머신이 켜진다' (W { (Count "'one' runs") -ge 1 }); [void](W { (Count 'guest runs on') -ge 1 } 30); Start-Sleep 1; $p = Pids
$one = $p | ? { $_ -ne $mg }; Chk "창 둘: Manager 와 머신 ($(Title $one))" ($p.Count -eq 2 -and (Title $one) -like 'one - OS Adapter*')
Run x --start one $Inst; Start-Sleep 3; Chk '이미 켜진 머신 = 그 창만 앞으로' ((Pids).Count -eq 2 -and [Fg]::Pid() -eq $one)
function Fails($t, $name, $re, $key) { $had = Count $re; Run f --start $name $Inst; Chk "$t → 까닭" (W { (Count $re) -gt $had }); Start-Sleep -m 700; $np = (Pids).Count; Shot "fail-$name" f; Key f $key; Chk "  $key = 끝난다" (W { (Pids).Count -eq $np - 1 } 8) }
Fails '디스크를 다른 머신이 쓴다' zshare 'failed: .*in use by' enter
Fails '없는 머신' nosuch 'failed: .*no machine named' esc
Stop-Process -Id $one -Force; Start-Sleep 1
'[launch] 설정이 열린 머신'
Key mg home right down enter; Start-Sleep 3
Fails '설정이 열린 머신' one 'failed: .*settings are open' enter
$k = Count 'is open already'; Run x $Inst; Chk '설정을 보이는 동안에도 하나' (W { (Count 'is open already') -gt $k -and (Pids).Count -eq 1 })
$k = Count '\[manager\] screen'; Key mg esc; [void](W { (Count '\[manager\] screen') -gt $k } 20); Start-Sleep 1; $mg = (Pids)[0]
'[launch] 바로가기'
Key mg home right down down down down down enter; Shot shortcut mg; $l = Lnk one
Chk "바탕화면에 생긴다 ($($l.Arguments))" ($l -and $l.TargetPath -eq "$Bin\osa-manager.exe" -and $l.Arguments -eq "--start `"one`" `"$Inst`"")
Key mg enter; Chk '다시 해도 하나' (@(Get-ChildItem "$desk\one*.lnk").Count -eq 1)
$k = Count 'guest runs on'; $env:OSA_RUN_TAG = 'i'; Invoke-Item "$desk\one.lnk"; Chk '바로가기를 열면 켜진다' (W { (Count 'guest runs on') -gt $k } 30); Pids | ? { $_ -ne $mg } | % { Stop-Process -Id $_ -Force }; Start-Sleep 1
Copy-Item "$desk\one.lnk" "$desk\mine.lnk"
Key mg esc home right down down enter backspace backspace backspace u n o enter; Start-Sleep 1; Shot renamed mg
Chk '이름을 바꾸면 따라간다' ((Test-Path "$Inst\machines\uno") -and !(Lnk one) -and (Lnk uno).Arguments -eq "--start `"uno`" `"$Inst`"" -and (Lnk mine).Arguments -like '*"uno"*')
Key mg down down down down down down enter down enter; Start-Sleep 1; Shot removed mg
Chk '머신을 지우면 없어진다' (!(Test-Path "$Inst\machines\uno") -and !(Lnk uno) -and !(Lnk mine))
'[launch] 이 컴퓨터의 설치 폴더 (인수 없이)'
StopAll; New-Item -ItemType Directory -Force "$env:ProgramData\OS Adapter" | Out-Null; [IO.File]::WriteAllText("$env:ProgramData\OS Adapter\install.ini", "dest = $Inst`n")
$s=(New-Object -ComObject WScript.Shell).CreateShortcut("$desk\two.lnk"); $s.TargetPath="$Bin\osa-manager.exe"; $s.Arguments="--start `"two`" `"$Inst`""; $s.Save()
Run mg; [void](W { (Count '\[manager\] screen') -ge 1 } 30); Start-Sleep 1; Key mg home right down down down down down enter; Start-Sleep -m 500; Chk '폴더를 적어 만든 것을 바꿔 쓴다 (새로 안 생긴다)' (@(Get-ChildItem "$desk\two*.lnk").Count -eq 1); Chk "바로가기에 폴더가 없다 ($((Lnk two).Arguments))" ((Lnk two).Arguments -eq '--start "two"')
StopAll; Invoke-Item "$desk\two.lnk"; Chk 'Manager 없이도 켜진다' (W { (Count 'guest runs on') -ge 1 } 30); Start-Sleep 1; Chk '창은 머신 하나' ((Pids).Count -eq 1 -and (Title (Pids)[0]) -like 'two - OS Adapter*')
} catch { "★$_"; $script:fail=1 } finally { StopAll; Copy-Item $log "$Out\manager.log" -ea 0 }
if ($script:fail) { '[launch] ★실패 있음' } else { '[launch] 모두 통과' }
