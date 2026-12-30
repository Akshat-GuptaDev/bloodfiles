# Build script for bloodfiles v2.0 on Windows (native GUI + CLI + installer zip)
$ErrorActionPreference = "Stop"
$env:BLOOD_CC = "C:\Program Files\LLVM\bin\clang.exe"
$env:PATH = "C:\Program Files\LLVM\bin;$env:USERPROFILE\.blood\bin;$env:PATH"

Stop-Process -Name "bloodfiles" -Force -ErrorAction SilentlyContinue
Start-Sleep -Milliseconds 200

blood pkg lock
blood check --all-errors
blood build bloodfiles.gui.main --opt 3 -o "$PSScriptRoot\bloodfiles.exe"
blood build bloodfiles.main --opt 3 -o "$PSScriptRoot\bloodfiles-cli.exe"

# Switch bloodfiles.exe PE Subsystem from CUI (3 = Console) to GUI (2 = Windows)
# so double-clicking bloodfiles.exe never opens a background terminal window.
$guiExe = "$PSScriptRoot\bloodfiles.exe"
$bytes = [System.IO.File]::ReadAllBytes($guiExe)
$peOff = [BitConverter]::ToInt32($bytes, 0x3C)
$sig = [System.Text.Encoding]::ASCII.GetString($bytes, $peOff, 4)
$subOff = $peOff + 0x5C
if ($sig -eq "PE`0`0" -and [BitConverter]::ToUInt16($bytes, $subOff) -eq 3) {
    $bytes[$subOff] = 2
    $bytes[$subOff + 1] = 0
    [System.IO.File]::WriteAllBytes($guiExe, $bytes)
    Write-Host "ok: set PE Subsystem=WINDOWS_GUI on bloodfiles.exe"
}

blood test
New-Item -ItemType Directory -Force -Path "$PSScriptRoot\dist" | Out-Null
Compress-Archive -Path `
    "$PSScriptRoot\bloodfiles.exe", `
    "$PSScriptRoot\bloodfiles-cli.exe", `
    "$PSScriptRoot\install-bloodfiles.ps1", `
    "$PSScriptRoot\uninstall-bloodfiles.ps1", `
    "$PSScriptRoot\README.md" `
    -DestinationPath "$PSScriptRoot\dist\bloodfiles-v2.0-windows-x64.zip" -Force
Write-Host "ok: packaged $PSScriptRoot\dist\bloodfiles-v2.0-windows-x64.zip"
$hash = (Get-FileHash -Path "$PSScriptRoot\dist\bloodfiles-v2.0-windows-x64.zip" -Algorithm SHA256).Hash.ToLower()
"$hash  bloodfiles-v2.0-windows-x64.zip" | Set-Content -Path "$PSScriptRoot\dist\bloodfiles-v2.0-windows-x64.zip.sha256" -Encoding Ascii
Write-Host "ok: sha256=$hash"
