# Deploys the runtime DLLs next to the built executable: Qt's own libraries
# and plugins (windeployqt) plus every UCRT64 dependency the app links.
# Equivalent of what pacman provides on Arch.
param(
    [string]$Msys2Root = "",
    [switch]$SkipQt
)

$ErrorActionPreference = 'Stop'
$RepoRoot = (Resolve-Path "$PSScriptRoot\..\..").Path
if (-not $Msys2Root) {
    $Candidates = @(
        (Join-Path $RepoRoot 'build\win\msys64'),
        'C:\Users\WDAGUtilityAccount\Desktop\toolkit\msys64'
    )
    $Msys2Root = $Candidates | Where-Object { Test-Path (Join-Path $_ 'usr\bin\bash.exe') } |
        Select-Object -First 1
}
$Ucrt64Bin = Join-Path $Msys2Root 'ucrt64\bin'
$Out = Join-Path $RepoRoot 'build\core'

if (-not (Test-Path (Join-Path $Out 'omaimage.exe'))) {
    throw "No omaimage.exe at $Out. Run tools\win\build.ps1 first."
}

if (-not $SkipQt) {
    Write-Host '== windeployqt'
    $deployLog = Join-Path $env:TEMP 'omaimage-windeployqt.log'
    # windeployqt writes benign warnings (dxcompiler missing) to stderr; with
    # ErrorActionPreference=Stop, PowerShell 5.1 would turn that into a
    # terminating NativeCommandError even on success.
    $prevEap = $ErrorActionPreference; $ErrorActionPreference = 'Continue'
    & (Join-Path $Ucrt64Bin 'windeployqt6.exe') (Join-Path $Out 'omaimage.exe') `
        --no-compiler-runtime --no-translations --no-system-d3d-compiler `
        --qmldir (Join-Path $RepoRoot 'src\qml') *> $deployLog
    $ErrorActionPreference = $prevEap
    if ($LASTEXITCODE -ne 0) { Get-Content $deployLog -Tail 8 | Write-Host; throw 'windeployqt failed' }
}

Write-Host '== MSVC runtime (needed by the MSVC-built onnxruntime.dll)'
$vcrt = Join-Path $RepoRoot 'vendor\win\vcrt'
if (Test-Path $vcrt) {
    Copy-Item (Join-Path $vcrt '*.dll') $Out -Force
} else {
    Write-Warning 'vendor\win\vcrt is missing; run the CRT fetch in tools\setup-windows.ps1'
}

Write-Host '== UCRT64 dependency DLLs (resolved from the import table)'
$deployed = @(Get-ChildItem $Out -Filter '*.dll' | ForEach-Object Name)
foreach ($pass in 1..3) {
    $exe = @((Join-Path $Out 'omaimage.exe'), (Join-Path $Out 'omaimage-fill.exe'))
    $needed = & (Join-Path $Msys2Root 'usr\bin\bash.exe') -lc `
        "export PATH=/ucrt64/bin:/usr/bin; for f in '$($Out -replace '\\','/')/omaimage.exe' '$($Out -replace '\\','/')/omaimage-fill.exe' '$($Out -replace '\\','/')'/*.dll; do objdump -p `"`$f`" 2>/dev/null | grep 'DLL Name:' | sed 's/.*DLL Name: //'; done" |
        ForEach-Object { $_.Trim() } | Sort-Object -Unique
    $copied = 0
    foreach ($dll in $needed) {
        if (-not $dll -or $deployed -contains $dll) { continue }
        $src = Join-Path $Ucrt64Bin $dll
        if (Test-Path $src) {
            Copy-Item $src $Out
            $deployed += $dll
            $copied++
        }
    }
    Write-Host "   pass ${pass}: copied $copied DLLs"
    if ($copied -eq 0) { break }
}

# Qt plugins for image formats need their own DLLs as well.
Get-ChildItem (Join-Path $Out 'plugins') -Recurse -Filter '*.dll' -ErrorAction SilentlyContinue |
    ForEach-Object { $env:PATH = "$Ucrt64Bin;$env:PATH" }

Write-Host 'Deploy complete.'
