@echo off
rem The DDR Ultramix 4 launcher (scripts\launcher.py): play the game, install its
rem downloadable songs, or build it. Double-click it.
setlocal
cd /d "%~dp0"

rem pythonw opens the window without a console; py/python as a fallback.
where pyw >nul 2>nul && (start "" pyw -3 scripts\launcher.py & goto :end)
where pythonw >nul 2>nul && (start "" pythonw scripts\launcher.py & goto :end)
where py >nul 2>nul && (py -3 scripts\launcher.py & goto :end)
where python >nul 2>nul && (python scripts\launcher.py & goto :end)

echo Python 3.10 or newer was not found. Install it from python.org, then
echo double-click this again.
pause

:end
endlocal
