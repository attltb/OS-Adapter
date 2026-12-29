@echo off
rem tools\wbox — the box runner harness from PowerShell / cmd (tools/wbox.sh in Git Bash · same arguments)
rem   tools\wbox experiments\ini\msdoskr\trio64\bench.ini      its machine → the Manager → Start
rem   tools\wbox <ini> <ini> ...                              several → the Manager's list
rem   tools\wbox                                              the Manager · tools\wbox stop · shot x.png · key "cmd dir"
"C:\Program Files\Git\bin\bash.exe" "%~dp0wbox.sh" %*
