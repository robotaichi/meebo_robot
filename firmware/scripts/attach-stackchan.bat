@echo off
REM Attach M5 Stack-Chan (CoreS3) to WSL2 (one-click launcher).
REM Usage: double-click this .bat, approve UAC, keep the window open.
setlocal
set "PS1=%~dp0attach-stackchan.ps1"
powershell -NoProfile -ExecutionPolicy Bypass -Command ^
  "Start-Process powershell -Verb RunAs -ArgumentList '-NoExit','-NoProfile','-ExecutionPolicy','Bypass','-File','\""%PS1%\"\"'"
endlocal
