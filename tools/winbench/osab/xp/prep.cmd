@echo off
rem XP bench master preparation - runs once (tools/winbench/osab/xp-prep.sh puts it on the prep disk)
set S=%~dp0
set L=%S%prep.log
echo prep start %date% %time% > %L%
regedit /s %S%xp.reg
copy /y %S%osab.exe C:\WINDOWS\osab.exe >> %L%
md C:\BENCH
xcopy %S%7za C:\BENCH\7za /e /i /y /q >> %L%
xcopy %S%Q2 C:\BENCH\Q2 /e /i /y /q >> %L%
xcopy %S%bochs C:\DRV\bochs /e /i /y /q >> %L%
%S%drvinst.exe "PCI\VEN_1234&DEV_1111" C:\DRV\bochs\bochsvbe.inf >> %L% 2>&1
sc config wuauserv start= disabled >> %L%
sc config srservice start= disabled >> %L%
sc config cisvc start= disabled >> %L%
powercfg /hibernate off >> %L% 2>&1
echo prep end %date% %time% >> %L%
shutdown -s -t 5
