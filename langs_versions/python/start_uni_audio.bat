@echo off
rem Double-click in Explorer: starts UNI Audio without a console window.
cd /d "%~dp0"
if exist "venv\Scripts\pythonw.exe" (
    start "" "venv\Scripts\pythonw.exe" ui.py %*
) else (
    start "" pythonw ui.py %*
)
