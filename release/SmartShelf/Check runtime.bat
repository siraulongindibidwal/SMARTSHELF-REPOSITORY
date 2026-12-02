@echo off
title SmartShelf - runtime check
cd /d "%~dp0"
"%~dp0SmartShelf.exe" --check-runtime
echo.
pause
