# Launches a development build of OmaImage on Windows with the UCRT64 runtime
# DLLs and the vendored ONNX Runtime on PATH. Equivalent of bin/run on Linux.
#
# Usage:  powershell -ExecutionPolicy Bypass -File tools\win\run.ps1 [args...]
param(
    [string]$Msys2Root = "",
    [Parameter(ValueFromRemainingArguments = $true)]
    [string[]]$AppArgs = @()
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
if (-not $Msys2Root) { throw 'MSYS2 not found. Run tools\setup-windows.ps1 first.' }

$Exe = Join-Path $RepoRoot 'build\core\omaimage.exe'
if (-not (Test-Path $Exe)) { throw "No build found at $Exe. Run tools\win\build.ps1 first." }

$env:PATH = (Join-Path $Msys2Root 'ucrt64\bin') + ';' +
            (Get-ChildItem (Join-Path $RepoRoot 'vendor\win') -Directory -ErrorAction SilentlyContinue |
                ForEach-Object { Join-Path $_.FullName 'lib' } | Where-Object { Test-Path $_ }) -join ';' +
            ';' + $env:PATH

& $Exe @AppArgs
exit $LASTEXITCODE
