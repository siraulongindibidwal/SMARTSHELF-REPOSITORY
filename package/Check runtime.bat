@echo off
title SmartShelf - runtime check
cd /d "%~dp0SmartShelf"
"%~dp0SmartShelf\SmartShelf.exe" --check-runtime
echo.
pause
