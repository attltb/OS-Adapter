@echo off
rem tools\wnew — `make new` on Windows from PowerShell / cmd (tools/wnew.sh in Git Bash · same arguments)
rem   tools\wnew experiments\ini\msdoskr\trio64\bench.ini            remake its machine and run it
rem   tools\wnew --keep <ini> CPU=HYBRID                           the run as it stands · run knobs
"C:\Program Files\Git\bin\bash.exe" "%~dp0wnew.sh" %*
