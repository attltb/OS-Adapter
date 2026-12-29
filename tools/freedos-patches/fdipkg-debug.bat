@echo off

REM Debug-instrumented FDIPKG.BAT.  Mirrors the shipping FD14LITE
REM version but logs each branch to %FDRIVE%\IPKG.LOG and pauses on
REM :Failed so the operator can inspect before the outer stage600
REM script repaints the screen with the "Unable to install" frame.
REM
REM Target file in image: /FREEDOS/SETUP/FDIPKG.BAT.  Installed by
REM tools/disks/freedos-dev/build-kernel.sh when it builds experiments/lib/freedos-dev.img.

echo. >> %FDRIVE%\IPKG.LOG
echo [IPKG] === pkg=%1 === >> %FDRIVE%\IPKG.LOG
echo [IPKG] FMEDIA=%FMEDIA% FTARGET=%FTARGET% FINSP=%FINSP% FDRIVE=%FDRIVE% >> %FDRIVE%\IPKG.LOG

if "%1" == "" goto Success

:BinPackage
vfdutil /n %1 | set /p TEMPFILE=
if "%TEMPFILE%" == "" goto BinPackage
echo [IPKG] TEMPFILE=%TEMPFILE% >> %FDRIVE%\IPKG.LOG

if exist %FINSP%\PACKAGES\%TEMPFILE%.ZIP goto OverrideA
if exist %FINSP%\..\PACKAGES\%TEMPFILE%.ZIP goto OverrideB

echo [IPKG] probe %FMEDIA%\%1.zip >> %FDRIVE%\IPKG.LOG
vfdutil /u %FMEDIA%\%1.zip >nul
if errorlevel 1 goto FoundPackage
echo [IPKG] vfdutil /u reports not-found >> %FDRIVE%\IPKG.LOG
goto Missing

:FoundPackage
echo [IPKG] FoundPackage >> %FDRIVE%\IPKG.LOG
set /e TEMPFILE=vfdutil /f %FMEDIA%\%1.zip
if "%TEMPFILE%" == "" goto FoundPackage
echo [IPKG] first-entry TEMPFILE=%TEMPFILE% >> %FDRIVE%\IPKG.LOG
echo [IPKG] call fdinst install %TEMPFILE% >> %FDRIVE%\IPKG.LOG
REM fdinst may write diagnostics via INT 21h AH=09h directly to the
REM console, which batch-file stdout redirection can't capture.  Let
REM it render to the screen so the :Failed pause below leaves them
REM visible for the operator (and for our screenshot).
fdinst install %TEMPFILE%
echo [IPKG] fdinst returned errorlevel via if-check >> %FDRIVE%\IPKG.LOG
goto CheckSuccess

:OverrideA
echo [IPKG] OverrideA >> %FDRIVE%\IPKG.LOG
fdinst install %FINSP%\PACKAGES\%TEMPFILE%.ZIP
goto CheckSuccess

:OverrideB
echo [IPKG] OverrideB >> %FDRIVE%\IPKG.LOG
fdinst install %FINSP%\..\PACKAGES\%TEMPFILE%.ZIP
goto CheckSuccess

:CheckSuccess
if errorlevel 1 goto Failed
goto Success

:Missing
echo [IPKG] Missing FPSKP=%FPSKP% >> %FDRIVE%\IPKG.LOG
if "%FPSKP%" == "y" goto Success

:Failed
echo [IPKG] FAIL pkg=%1 >> %FDRIVE%\IPKG.LOG
echo.
echo [IPKG-DEBUG] package install failed: %1
echo [IPKG-DEBUG] log: %FDRIVE%\IPKG.LOG
pause
verrlvl 1
goto Done

:Success
verrlvl 0
goto Done

:Done
set TEMPFILE=
