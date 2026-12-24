@echo off
title Warband Vita mod tool
cd /d "%~dp0"
if not exist "python\python.exe" (
  echo Please unpack the whole zip first ^(right click, Extract All^), then start this file from the new folder.
  echo Once zip dosyasinin tamamini cikarin ^(sag tik, Tumunu ayikla^), sonra yeni klasordeki bu dosyayi acin.
  pause
  exit /b 1
)
set "WBMOD_HOME=%~dp0."
set "PATH=%~dp0ffmpeg;%~dp07zip;%PATH%"
"python\python.exe" -I -X utf8 "app\tools\mods\wizard.py" %*
echo.
pause
