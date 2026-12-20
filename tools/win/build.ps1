# Builds OmaImage on Windows by driving the MSYS2 UCRT64 toolchain through the
# same bin/build-core flow the Linux build uses. Environment variables honored
# by the scripts (OMAIMAGE_BUILD_JOBS, OMAIMAGE_GPU, OMAIMAGE_MOLD) pass through.
#
# Usage:  powershell -ExecutionPolicy Bypass -File tools\win\build.ps1
param(
    [string]$Msys2Root = "",
    [string[]]$BuildArgs = @()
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
$Bash = Join-Path $Msys2Root 'usr\bin\bash.exe'

# The MSYS2 shell needs a Windows-style repo path converted for bash and the
# UCRT64 environment on PATH so qmake6, pkg-config and g++ resolve.
$RepoMsys = ($RepoRoot -replace '\\', '/') -replace '^([A-Za-z]):', '/$1'
$argList = ($BuildArgs | ForEach-Object { "'$_'" }) -join ' '
$log = Join-Path $RepoRoot 'build\win\build.log'
New-Item -ItemType Directory -Force -Path (Split-Path $log) | Out-Null

Write-Host "== Building OmaImage (log: $log)"
# cmake/qmake write benign warnings to stderr; with ErrorActionPreference=Stop,
# PowerShell 5.1 turns the first stderr line into a terminating error even when
# the build succeeds. Run the child with Continue and judge by exit code.
$prevEap = $ErrorActionPreference; $ErrorActionPreference = 'Continue'
& $Bash -lc "export PATH=/ucrt64/bin:/usr/bin PKG_CONFIG_PATH=/ucrt64/lib/pkgconfig:/ucrt64/share/pkgconfig MSYSTEM=UCRT64; cd '$RepoMsys' && bin/build-core $argList" *> $log
$code = $LASTEXITCODE
$ErrorActionPreference = $prevEap
Get-Content $log -Tail 40 | Write-Host
if ($code -ne 0) { throw "build failed (exit $code). See $log" }
