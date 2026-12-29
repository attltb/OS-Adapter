@ECHO OFF
CLS
ECHO.
ECHO   OS Adapter - Windows 95 / 98 / Me fix disk
ECHO   ------------------------------------------
ECHO.
ECHO   Windows 95, 98 and Me have bugs that stop them on a fast, modern
ECHO   processor. This disk fixes them, so that the machine can use the
ECHO   Hybrid or Host CPU engine. Your files and settings stay as they are.
ECHO.
SET WDIR=
IF "%WDIR%"=="" IF EXIST C:\WINDOWS\SYSTEM\VMM32.VXD SET WDIR=C:\WINDOWS
IF "%WDIR%"=="" IF EXIST C:\WIN95\SYSTEM\VMM32.VXD SET WDIR=C:\WIN95
IF "%WDIR%"=="" IF EXIST C:\WIN98\SYSTEM\VMM32.VXD SET WDIR=C:\WIN98
IF "%WDIR%"=="" IF EXIST C:\WINME\SYSTEM\VMM32.VXD SET WDIR=C:\WINME
IF "%WDIR%"=="" IF EXIST C:\WIN\SYSTEM\VMM32.VXD SET WDIR=C:\WIN
IF "%WDIR%"=="" IF EXIST D:\WINDOWS\SYSTEM\VMM32.VXD SET WDIR=D:\WINDOWS
IF "%WDIR%"=="" IF EXIST D:\WIN95\SYSTEM\VMM32.VXD SET WDIR=D:\WIN95
IF "%WDIR%"=="" IF EXIST D:\WIN98\SYSTEM\VMM32.VXD SET WDIR=D:\WIN98
IF "%WDIR%"=="" IF EXIST D:\WINME\SYSTEM\VMM32.VXD SET WDIR=D:\WINME
IF "%WDIR%"=="" IF EXIST D:\WIN\SYSTEM\VMM32.VXD SET WDIR=D:\WIN
IF "%WDIR%"=="" IF EXIST E:\WINDOWS\SYSTEM\VMM32.VXD SET WDIR=E:\WINDOWS
IF "%WDIR%"=="" IF EXIST E:\WIN95\SYSTEM\VMM32.VXD SET WDIR=E:\WIN95
IF "%WDIR%"=="" IF EXIST E:\WIN98\SYSTEM\VMM32.VXD SET WDIR=E:\WIN98
IF "%WDIR%"=="" IF EXIST E:\WINME\SYSTEM\VMM32.VXD SET WDIR=E:\WINME
IF "%WDIR%"=="" IF EXIST E:\WIN\SYSTEM\VMM32.VXD SET WDIR=E:\WIN
IF "%WDIR%"=="" GOTO NONE
ECHO   Found Windows in %WDIR%
ECHO.
ECHO   To fix it, press any key.
ECHO   To leave it as it is, turn the machine off now.
ECHO.
PAUSE
CLS
ECHO   Working. This can take a minute...
ECHO.
PATCH9X -auto -select tlb,speed %WDIR%\SYSTEM
IF ERRORLEVEL 1 GOTO FAIL
ECHO.
ECHO   ------------------------------------------
ECHO   DONE. Windows is fixed.
ECHO.
ECHO   1. Take this disk out of drive A:
ECHO   2. Restart the machine.
ECHO   3. If you like, choose the Hybrid or Host CPU engine in Setup.
ECHO.
GOTO END
:NONE
ECHO   No installed Windows 95, 98 or Me was found on this machine.
ECHO.
ECHO   Install Windows first (with the JIT engine), then start the
ECHO   machine from this disk again.
ECHO.
ECHO   Windows in a folder with another name?  Type for example:
ECHO     patch9x -auto -select tlb,speed C:\MYWIN\SYSTEM
ECHO.
GOTO END
:FAIL
ECHO.
ECHO   ------------------------------------------
ECHO   NOTHING WAS CHANGED.
ECHO.
ECHO   "no patches to apply" above, and E in the list:
ECHO     this Windows is fixed already. All is well - take this disk
ECHO     out of drive A: and restart the machine.
ECHO   Anything else: the message above says what went wrong.
ECHO     To try again, type:  fix
ECHO.
:END
