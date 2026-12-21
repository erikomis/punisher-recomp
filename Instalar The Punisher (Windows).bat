@echo off
cd /d "%~dp0"
where pythonw >nul 2>nul
if %errorlevel%==0 (
  start "" pythonw "installer\punisher_installer.py"
) else (
  python "installer\punisher_installer.py"
)
