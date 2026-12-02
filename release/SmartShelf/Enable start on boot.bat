@echo off
powershell -NoProfile -ExecutionPolicy Bypass -Command ^
  "$s = (New-Object -ComObject WScript.Shell).CreateShortcut([Environment]::GetFolderPath('Startup') + '\SmartShelf.lnk');" ^
  "$s.TargetPath = '%~dp0SmartShelf.exe';" ^
  "$s.WorkingDirectory = '%~dp0';" ^
  "$s.IconLocation = '%~dp0SmartShelf.exe';" ^
  "$s.Save()"
if errorlevel 1 (echo Could not create the startup shortcut.) else (echo SmartShelf will now start when you sign in to Windows.)
pause
