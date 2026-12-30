# Per-user installer for bloodfiles v2.0 (no administrator rights required)
$ErrorActionPreference = "Stop"
$installDir = Join-Path $env:LOCALAPPDATA "Programs\bloodfiles"
New-Item -ItemType Directory -Force -Path $installDir | Out-Null

foreach ($f in @("bloodfiles.exe", "bloodfiles-cli.exe", "README.md", "uninstall-bloodfiles.ps1")) {
    $src = Join-Path $PSScriptRoot $f
    if (Test-Path $src) { Copy-Item -Path $src -Destination (Join-Path $installDir $f) -Force }
}

$exe = Join-Path $installDir "bloodfiles.exe"
$ws = New-Object -ComObject WScript.Shell

# Start Menu shortcut
$startMenu = Join-Path $env:APPDATA "Microsoft\Windows\Start Menu\Programs"
$smLink = $ws.CreateShortcut((Join-Path $startMenu "bloodfiles.lnk"))
$smLink.TargetPath = $exe
$smLink.WorkingDirectory = $installDir
$smLink.IconLocation = "$exe,0"
$smLink.Description = "Fast native file manager written in Blood"
$smLink.Save()

# Desktop shortcut
$desktop = [Environment]::GetFolderPath("Desktop")
$dtLink = $ws.CreateShortcut((Join-Path $desktop "bloodfiles.lnk"))
$dtLink.TargetPath = $exe
$dtLink.WorkingDirectory = $installDir
$dtLink.IconLocation = "$exe,0"
$dtLink.Description = "Fast native file manager written in Blood"
$dtLink.Save()

Write-Host "Installed bloodfiles to $installDir" -ForegroundColor Green
Write-Host "Shortcuts created on Start Menu and Desktop."
Write-Host "Tip: To run uninstall later, execute: $installDir\uninstall-bloodfiles.ps1"
