@echo off
rem ESP-Mosaico LE Audio Player: hardware test launcher.
rem Double-click for the interactive menu, or pass a command:
rem   mosaico_test.bat flash / monitor / shot / shotseq / all
setlocal
cd /d "%~dp0"

set "PY=C:\Users\akrsh\AppData\Local\Programs\Python\Python311\python.exe"
if not exist "%PY%" set "PY=python"

"%PY%" "%~dp0mosaico_test.py" %*
if errorlevel 1 (
  echo.
  echo Failed. Check the messages above.
)
pause
endlocal
