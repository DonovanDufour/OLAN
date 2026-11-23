@echo off
title Serveur OblivionLAN
cd /d "%~dp0"
echo Serveur OblivionLAN - laissez cette fenetre ouverte pendant la partie.
echo Pour arreter : tapez quit, ou Ctrl+C, ou fermez la fenetre.
echo.
set "PY="
where py >nul 2>nul && set "PY=py -3"
if not defined PY where python >nul 2>nul && set "PY=python"
if not defined PY (
  echo Python 3 est introuvable. Installez-le depuis https://www.python.org
  echo en cochant "Add python.exe to PATH", puis relancez ce fichier.
  start "" https://www.python.org/downloads/
  pause
  exit /b 1
)
%PY% server.py --port 28777
echo.
echo Le serveur s'est arrete. Le journal est dans server.log, a cote de ce fichier.
pause
