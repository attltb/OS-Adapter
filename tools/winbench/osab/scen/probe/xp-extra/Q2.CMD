@echo off
rem Q2.CMD - Quake 2 soft timedemo q2demo1; ends when qconsole.log has the fps line (the demo build ignores exec of a cfg).
cd /d C:\BENCH\Q2
del baseq2\qconsole.log 2>nul
del baseq2\pak1.pak 2>nul
del baseq2\bq.cfg 2>nul
start "" quake2.exe +set s_initsound 0 +set vid_ref soft +set sw_mode 3 +set vid_fullscreen 0 +set logfile 2 +timedemo 1 +demomap q2demo1.dm2
:w
ping -n 2 127.0.0.1 >nul
findstr /c:"fps" baseq2\qconsole.log >nul 2>&1 || goto w
taskkill /im quake2.exe /f >nul
