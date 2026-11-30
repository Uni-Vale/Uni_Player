@echo off
chcp 65001 >nul
echo Integrity level of THIS process (S-1-16-4096 = Low, 8192 = Medium, 12288 = High):
whoami /groups | findstr "S-1-16"
echo.
echo Integrity level of explorer.exe is shown by Process Explorer only; compare the line above
echo between: Explorer double-click, Windows Terminal, and "cmd" typed in the Explorer address bar.
echo.
pause
