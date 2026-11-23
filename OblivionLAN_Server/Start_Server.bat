@echo off
title OblivionLAN server
cd /d "%~dp0"
echo OblivionLAN relay server - keep this window open while playing.
echo Stop it by typing quit, with Ctrl+C or by closing the window.
echo.
set "PY="
where py >nul 2>nul && set "PY=py -3"
if not defined PY where python >nul 2>nul && set "PY=python"
if not defined PY (
  echo Python 3 was not found. Install it from https://www.python.org
  echo with "Add python.exe to PATH" ticked, then start this file again.
  start "" https://www.python.org/downloads/
  pause
  exit /b 1
)
%PY% server.py --port 28777
echo.
echo The server stopped. Its log is server.log, next to this file.
pause
