@echo off
rem Build the DDR Ultramix 4 executable from your own disc image in rom\
rem (scripts\build.py says what each step does). Double-click it, or run it
rem from a command prompt in this folder.
setlocal
cd /d "%~dp0"

set "DDR_PY="
where py >nul 2>nul && set "DDR_PY=py -3"
if not defined DDR_PY where python >nul 2>nul && set "DDR_PY=python"
if not defined DDR_PY (
    echo Python 3.10 or newer was not found. Install it from python.org, then run
    echo   py -3 -m pip install capstone
    goto :end
)

%DDR_PY% scripts\build.py %*

:end
rem Keep the window open when started by double-click, so the result can be read.
echo %cmdcmdline% | find /i "%~0" >nul && pause
endlocal
