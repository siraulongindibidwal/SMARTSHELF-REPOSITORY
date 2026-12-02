@echo off
powershell -NoProfile -ExecutionPolicy Bypass -Command ^
  "$s = (New-Object -ComObject WScript.Shell).CreateShortcut([Environment]::GetFolderPath('Startup') + '\SmartShelf.lnk');" ^
  "$s.TargetPath = '%~dp0SmartShelf\SmartShelf.exe';" ^
  "$s.WorkingDirectory = '%~dp0SmartShelf';" ^
  "$s.IconLocation = '%~dp0SmartShelf\SmartShelf.exe';" ^
  "$s.Save()"
if errorlevel 1 (echo Could not create the startup shortcut.) else (echo SmartShelf will now start when you sign in to Windows.)
pause
