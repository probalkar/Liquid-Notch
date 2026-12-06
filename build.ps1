param(
    [switch]$Run,
    [switch]$Clean
)

$ErrorActionPreference = "Stop"

# Automatically load Visual Studio C++ x64 environment if missing in this terminal
if (-not $env:INCLUDE -or -not $env:LIB) {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    $vsPath = $null
    if (Test-Path $vswhere) {
        $vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    }
    if (-not $vsPath) {
        throw "Visual Studio C++ Build Tools not found."
    }

    $devShell = Join-Path $vsPath "Common7\Tools\Launch-VsDevShell.ps1"
    & $devShell -Arch amd64 -HostArch amd64 -SkipAutomaticLocation | Out-Null
}

Stop-Process -Name LiquidNotch -ErrorAction SilentlyContinue

if ($Clean -and (Test-Path "build")) {
    Remove-Item -Recurse -Force "build"
}

if (-not (Test-Path "build\build.ninja") -and -not (Test-Path "build\LiquidNotch.sln")) {
    cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
}

cmake --build build

if ($Run) {
    Start-Process -FilePath ".\build\LiquidNotch.exe"
}