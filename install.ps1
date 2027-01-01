# Build and install keyhopper on Windows, into %USERPROFILE%\.local\bin.
#   .\install.ps1            both roles
#   .\install.ps1 sender     only the machine whose keyboard you use
#   .\install.ps1 receiver   only the machine you type on
param([ValidateSet("both", "sender", "receiver")][string]$Role = "both")
$ErrorActionPreference = "Stop"
Set-Location $PSScriptRoot

$blood = $env:BLOOD
if (-not $blood) {
    $found = Get-Command blood -ErrorAction SilentlyContinue
    $blood = if ($found) { $found.Source } else { "$HOME\.blood\toolchains\v0.0.26\blood.exe" }
}
New-Item -ItemType Directory -Force build | Out-Null
& $blood build --release -o build\keyhopper.exe
if ($LASTEXITCODE) { throw "build failed" }

$bin = "$HOME\.local\bin"
New-Item -ItemType Directory -Force $bin | Out-Null
if ($Role -ne "receiver") {
    Copy-Item build\keyhopper.exe "$bin\keyhopper.exe" -Force
    Write-Output "installed $bin\keyhopper.exe"
}
if ($Role -ne "sender") {
    $recv = "$bin\keyhopper-recv.exe"
    # A running agent keeps its file open.
    Get-Process keyhopper-recv -ErrorAction SilentlyContinue | Where-Object Path -eq $recv | Stop-Process -Force
    Start-Sleep -Milliseconds 300
    Copy-Item build\keyhopper.exe $recv -Force
    # sshd runs outside the desktop session, so an agent there does the typing.
    Set-ItemProperty HKCU:\Software\Microsoft\Windows\CurrentVersion\Run keyhopper "`"$recv`" --agent"
    Start-Process $recv --agent -WindowStyle Hidden
    Write-Output "installed $recv, and started its input agent (also at sign-in)"
}
