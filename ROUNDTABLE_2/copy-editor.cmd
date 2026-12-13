@echo off
powershell.exe -NoProfile -STA -ExecutionPolicy Bypass -File "%~dp0copy-editor.ps1"
if errorlevel 1 echo Copy could not be completed. Your original folder is unchanged.
pause
