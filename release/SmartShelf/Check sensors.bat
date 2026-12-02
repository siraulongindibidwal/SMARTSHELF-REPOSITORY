@echo off
title SmartShelf - sensor check
cd /d "%~dp0"
echo Close the SmartShelf app first. Watching the serial ports for 40 seconds...
echo Look for "sgp40_state":"READY"
echo.
"%~dp0SmartShelf.exe" --check-sensors
echo.
pause
