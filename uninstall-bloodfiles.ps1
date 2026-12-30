# Per-user uninstaller for bloodfiles v2.0
$ErrorActionPreference = "SilentlyContinue"
Stop-Process -Name "bloodfiles" -Force
Remove-Item (Join-Path $env:APPDATA "Microsoft\Windows\Start Menu\Programs\bloodfiles.lnk") -Force
Remove-Item (Join-Path ([Environment]::GetFolderPath("Desktop")) "bloodfiles.lnk") -Force

# Clean reversible HKCU keys if enabled
Remove-ItemProperty -Path "HKCU:\Software\Microsoft\Windows\CurrentVersion\Run" -Name "bloodfiles"
Remove-Item -Path "HKCU:\Software\Classes\Directory\shell\bloodfiles" -Recurse -Force
$def = (Get-ItemProperty -Path "HKCU:\Software\Classes\Directory\shell" -Name "(default)").'(default)'
if ($def -eq "bloodfiles") { Remove-ItemProperty -Path "HKCU:\Software\Classes\Directory\shell" -Name "(default)" }

$installDir = Join-Path $env:LOCALAPPDATA "Programs\bloodfiles"
Remove-Item -Path $installDir -Recurse -Force
Write-Host "Uninstalled bloodfiles cleanly and restored File Explorer defaults." -ForegroundColor Green
