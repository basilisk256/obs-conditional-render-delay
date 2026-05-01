#Requires -RunAsAdministrator
# This OBS install only scans C:\Program Files\obs-studio\obs-plugins\64bit\.
$src = "C:\Users\griff\dev\obs-conditional-delay\build\Release\obs-conditional-delay.dll"
$dst = "C:\Program Files\obs-studio\obs-plugins\64bit\obs-conditional-delay.dll"

$obs = Get-Process obs64 -ErrorAction SilentlyContinue
if ($obs) {
    Write-Host "Killing obs64.exe..."
    Stop-Process -Name obs64 -Force
    Start-Sleep -Milliseconds 500
}

Copy-Item -Path $src -Destination $dst -Force
Write-Host "Installed: $dst"
