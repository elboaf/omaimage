# Stages a relocatable Windows OmaImage bundle: the executable with every DLL
# beside it (windeployqt + the dependency sweep from deploy.ps1), the vendored
# ONNX Runtime and CRT, the bundled data the app looks up beside the binary,
# and a zip for distribution. No installer, no system changes: unzip and run.
#
# Usage:  powershell -ExecutionPolicy Bypass -File tools\win\package.ps1
#         [-Msys2Root <dir>]  default build\win\msys64, then the toolkit
# Output: build\packages\omaimage-<version>-win-x64.zip (+ SHA256SUMS)
param(
    [string]$Msys2Root = ""
)

$ErrorActionPreference = 'Stop'
$RepoRoot = (Resolve-Path "$PSScriptRoot\..\..").Path
if (-not $Msys2Root) {
    $Candidates = @((Join-Path $RepoRoot 'build\win\msys64'),
                    'C:\Users\WDAGUtilityAccount\Desktop\toolkit\msys64')
    $Msys2Root = $Candidates | Where-Object { Test-Path (Join-Path $_ 'usr\bin\bash.exe') } |
        Select-Object -First 1
}
if (-not $Msys2Root) { throw 'MSYS2 not found. Run tools\setup-windows.ps1 first.' }
$Core = Join-Path $RepoRoot 'build\core'
$Exe = Join-Path $Core 'omaimage.exe'
if (-not (Test-Path $Exe)) { throw "No build at $Exe. Run tools\win\build.ps1 first." }

# Make sure the runtime DLLs are current beside the executable.
& (Join-Path $PSScriptRoot 'deploy.ps1') -Msys2Root $Msys2Root

# ---- Stage -------------------------------------------------------------------
$Version = '0.0.0'
$versionLine = Select-String -Path (Join-Path $RepoRoot 'src\core\bridge_core.cpp') -Pattern 'OmaImage ([0-9][^"\s]*)' | Select-Object -First 1
if ($versionLine) { $Version = $versionLine.Matches[0].Groups[1].Value }
$Out = Join-Path $RepoRoot 'build\packages'
$Stage = Join-Path $Out "omaimage-$Version-win-x64"
if (Test-Path $Stage) { Remove-Item $Stage -Recurse -Force }
# The app resolves its data at <exe-dir>/../../share/omaimage, so the bundle
# mirrors the installed layout:
#   <root>\bin\omaimage.exe   (exe + DLLs + plugins + selection models)
#   <root>\share\omaimage\... (qml, colour, assets)   <- two levels up from bin
# omaResourcePath finds the data with no environment variables. The launcher
# only puts bin\ on PATH for stray DLL loads.
$Bin = Join-Path $Stage 'bin'
New-Item -ItemType Directory -Force -Path $Bin | Out-Null

# Executables and their DLLs (the deploy sweep already collected them).
Copy-Item (Join-Path $Core 'omaimage.exe'), (Join-Path $Core 'omaimage-fill.exe'),
          (Join-Path $Core 'omaimage-colour-gpu.dll') $Bin
Copy-Item (Join-Path $Core '*.dll') $Bin   # Qt, MSYS2, CRT, onnxruntime
# Qt plugins windeployqt placed beside the executable (platforms, imageformats,
# svg, iconengines, tls, ...) plus the QML plugin tree it copied into qml\.
foreach ($plugin in 'platforms', 'iconengines', 'imageformats', 'networkinformation',
                    'tls', 'qml', 'qmltooling', 'generic') {
    $path = Join-Path $Core $plugin
    if (Test-Path $path) { Copy-Item $path $Bin -Recurse -Force }
}
# The vendored ONNX Runtime ships its provider DLL beside the core one.
$Onnx = Join-Path $RepoRoot 'vendor\win\onnxruntime-win-x64-1.30.0\lib'
if (Test-Path $Onnx) {
    Copy-Item (Join-Path $Onnx 'onnxruntime_providers_shared.dll') $Bin -ErrorAction SilentlyContinue
}

# The bundled AI models live beside the executable in a selection folder.
# install-selection-model stages it (models + the Windows runtime rows) from
# the vendored ONNX Runtime layout; the app verifies hashes on first use.
# Use the MSYS2 UCRT64 python (setup-windows installs it; the VM has no
# system python on PATH).
$Python = Join-Path $Msys2Root 'ucrt64\bin\python.exe'
if (-not (Test-Path $Python)) { $Python = 'python3' }
& $Python (Join-Path $RepoRoot 'bin\install-selection-model') `
    --from-dir (Join-Path $Core 'selection') `
    --output (Join-Path $Bin 'selection')
if ($LASTEXITCODE -ne 0) { throw 'install-selection-model failed' }

# Data the app resolves through omaResourcePath. It looks for
# <exe-dir>/../../share/omaimage first; with the executables in bin\ that is
# <bundle-root>\share\omaimage - no environment needed.
$Data = Join-Path $Stage 'share\omaimage'
New-Item -ItemType Directory -Force -Path $Data | Out-Null
Copy-Item (Join-Path $RepoRoot 'src\qml') $Data -Recurse -Force
foreach ($dir in 'colour', 'assets') {
    Copy-Item (Join-Path $RepoRoot $dir) $Data -Recurse -Force
}
# Fonts helper and licenses travel with the data.
New-Item -ItemType Directory -Force -Path "$Data\fonts", "$Data\licenses" | Out-Null
Copy-Item (Join-Path $RepoRoot 'src\fonts\fontfiles.py') "$Data\fonts"
Copy-Item (Join-Path $RepoRoot 'LICENSE') "$Data\licenses\COPYING"
foreach ($license in Get-ChildItem (Join-Path $RepoRoot 'src\core\worker') -Filter 'LICENSE.*' -ErrorAction SilentlyContinue) {
    Copy-Item $license.FullName "$Data\licenses"
}

# SAM 3 setup assets (the runtime itself downloads separately, gated).
New-Item -ItemType Directory -Force -Path "$Data\sam3" | Out-Null
Copy-Item (Join-Path $RepoRoot 'bin\install-sam3') "$Data\sam3"
Copy-Item (Join-Path $RepoRoot 'src\core\worker\sam3.json'),
          (Join-Path $RepoRoot 'src\core\worker\sam3.py') "$Data\sam3"
foreach ($lock in Get-ChildItem (Join-Path $RepoRoot 'tools') -Filter 'sam3-*.txt') {
    Copy-Item $lock.FullName "$Data\sam3"
}

# ---- Launcher ---------------------------------------------------------------
# The app resolves its data at <exe-dir>/../../share/omaimage, so the bundle
# nests the executables one level down (bin\) with the data at the root. The
# launcher only needs to put the bundle root on PATH for stray DLLs.
$Launcher = @'
@echo off
rem OmaImage portable launcher.
setlocal
set "HERE=%~dp0"
set "PATH=%HERE%bin;%PATH%"
start "" "%HERE%bin\omaimage.exe" %*
'@
Set-Content -Path (Join-Path $Stage 'OmaImage.bat') -Value $Launcher -Encoding ASCII

# ---- Zip --------------------------------------------------------------------
$Zip = "$Stage.zip"
if (Test-Path $Zip) { Remove-Item $Zip -Force }
Compress-Archive -Path (Join-Path $Stage '*') -DestinationPath $Zip -CompressionLevel Optimal
$hash = (Get-FileHash $Zip -Algorithm SHA256).Hash.ToLower()
Set-Content -Path (Join-Path $Out 'SHA256SUMS') -Value "$hash  $(Split-Path $Zip -Leaf)" -Encoding ASCII

Write-Host ""
Write-Host "Package: $Zip"
Write-Host "SHA256:  $hash"
Write-Host "Size:    $([math]::Round((Get-Item $Zip).Length / 1MB)) MB"