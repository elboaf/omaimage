# Sets up a complete Windows build environment for OmaImage: MSYS2 UCRT64 with
# the pinned package set, plus the runtime pieces the packages do not provide
# (ONNX Runtime DLL). Idempotent: safe to re-run; finished steps are skipped.
#
# Usage:  powershell -ExecutionPolicy Bypass -File tools\setup-windows.ps1
#         [-Msys2Root <dir>]  default <repo>\build\win\msys64
#         [-SkipPackages]     skip the pacman package install step
#         [-SkipRuntime]      skip the ONNX Runtime download
param(
    [string]$Msys2Root = "",
    [switch]$SkipPackages,
    [switch]$SkipRuntime
)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$RepoRoot = (Resolve-Path "$PSScriptRoot\..").Path
if (-not $Msys2Root) { $Msys2Root = Join-Path $RepoRoot 'build\win\msys64' }
$Msys2Root = (New-Item -ItemType Directory -Force -Path $Msys2Root).FullName.TrimEnd('\')
$Bash = Join-Path $Msys2Root 'usr\bin\bash.exe'
$VendorDir = Join-Path $RepoRoot 'vendor\win'
$OnnxVersion = '1.30.0'
$OnnxDir = Join-Path $VendorDir "onnxruntime-win-x64-$OnnxVersion"

function Invoke-Msys([string]$Script, [int]$TimeoutSeconds = 840) {
    $log = Join-Path $env:TEMP 'omaimage-msys.log'
    # The first-boot banner and pacman progress go to stderr; under
    # ErrorActionPreference=Stop a stderr line becomes a terminating error
    # even when the step succeeds. Judge by exit code, like build.ps1 does.
    $prevEap = $ErrorActionPreference; $ErrorActionPreference = 'Continue'
    & $Bash -lc $Script *> $log
    $code = $LASTEXITCODE
    $ErrorActionPreference = $prevEap
    if ($code -ne 0) {
        Get-Content $log -Tail 25 | Write-Host
        throw "MSYS2 step failed (exit $code). See $log"
    }
    Get-Content $log -Tail 3
}

# ---- 1. MSYS2 base ---------------------------------------------------------
if (-not (Test-Path $Bash)) {
    Write-Host "== Installing MSYS2 into $Msys2Root"
    $sfx = Join-Path $env:TEMP 'msys2-sfx.exe'
    if (-not (Test-Path $sfx)) {
        Invoke-WebRequest 'https://repo.msys2.org/distrib/msys2-x86_64-latest.sfx.exe' -OutFile $sfx
    }
    # The 7-Zip SFX extracts with -y -o<dir>; without 7-Zip available, fall
    # back to the tar.xz base archive (tar.exe ships with Windows 10+).
    $parent = $Msys2Root | Split-Path -Parent
    $sfxProc = Start-Process -FilePath $sfx -ArgumentList "-y","-o$parent" -Wait -PassThru
    if (-not (Test-Path $Bash)) {
        Write-Host '   SFX extraction failed; using the tar.xz base archive'
        $xz = Join-Path $env:TEMP 'msys2-base.tar.xz'
        if (-not (Test-Path $xz)) {
            Invoke-WebRequest 'https://repo.msys2.org/distrib/x86_64/msys2-base-x86_64-latest.tar.xz' -OutFile $xz
        }
        New-Item -ItemType Directory -Force -Path $Msys2Root | Out-Null
        tar -xf $xz -C $Msys2Root
        if ($LASTEXITCODE -ne 0) { throw "tar extraction failed (exit $LASTEXITCODE)" }
    }
    if (-not (Test-Path $Bash)) { throw 'MSYS2 extraction failed' }
    # First boot: keyring, then a full base update.
    Invoke-Msys 'pacman-key --init; pacman-key --populate msys2' 600
    Invoke-Msys 'pacman -Syuu --noconfirm --overwrite=*' 840
    Write-Host '   MSYS2 base ready.'
} else {
    Write-Host "== MSYS2 already present at $Msys2Root"
}

# ---- 2. Build packages ------------------------------------------------------
$Packages = @(
    'mingw-w64-ucrt-x86_64-toolchain', 'mingw-w64-ucrt-x86_64-cmake',
    'mingw-w64-ucrt-x86_64-ninja', 'make', 'autoconf', 'automake', 'libtool',
    'mingw-w64-ucrt-x86_64-qt6-base', 'mingw-w64-ucrt-x86_64-qt6-shadertools',
    'mingw-w64-ucrt-x86_64-qt6-imageformats', 'mingw-w64-ucrt-x86_64-qt6-declarative',
    'mingw-w64-ucrt-x86_64-qt6-svg',
    'mingw-w64-ucrt-x86_64-opencv', 'mingw-w64-ucrt-x86_64-opencolorio',
    'mingw-w64-ucrt-x86_64-openexr', 'mingw-w64-ucrt-x86_64-lensfun',
    'mingw-w64-ucrt-x86_64-libjxl', 'mingw-w64-ucrt-x86_64-lcms2',
    'mingw-w64-ucrt-x86_64-libtiff', 'mingw-w64-ucrt-x86_64-libwebp',
    'mingw-w64-ucrt-x86_64-libjpeg-turbo', 'mingw-w64-ucrt-x86_64-zlib',
    'mingw-w64-ucrt-x86_64-pango', 'mingw-w64-ucrt-x86_64-harfbuzz',
    'mingw-w64-ucrt-x86_64-freetype', 'mingw-w64-ucrt-x86_64-fontconfig',
    'mingw-w64-ucrt-x86_64-glib2', 'mingw-w64-ucrt-x86_64-vulkan-headers',
    'mingw-w64-ucrt-x86_64-vulkan-loader', 'mingw-w64-ucrt-x86_64-python',
    'mingw-w64-ucrt-x86_64-clang'
) -join ' '

if (-not $SkipPackages) {
    Write-Host '== Installing UCRT64 toolchain and libraries (2 GB, several minutes)'
    Invoke-Msys "pacman -S --needed --noconfirm --overwrite=* $Packages" 840
    Write-Host '   Packages ready.'
}

# ---- 3. MSVC CRT runtime (ONNX Runtime is MSVC-built) -----------------------
$VcrtDir = Join-Path $VendorDir 'vcrt'
$VcrtPackages = @{
    'ntvlibs.msvcp.msvcp140.runtime.win-x64'       = '14.52.37029'
    'ntvlibs.msvcp.msvcp140_1.runtime.win-x64'     = '14.52.37029'
    'ntvlibs.msvcp.vcruntime140.runtime.win-x64'   = '14.52.37029'
    'ntvlibs.msvcp.vcruntime140_1.runtime.win-x64' = '14.52.37029'
}
$HaveVcrt = Test-Path (Join-Path $VcrtDir 'msvcp140.dll')
if (-not $HaveVcrt -and -not $SkipRuntime) {
    Write-Host '== Fetching the MSVC CRT runtime DLLs'
    New-Item -ItemType Directory -Force -Path $VcrtDir | Out-Null
    foreach ($id in $VcrtPackages.Keys) {
        $version = $VcrtPackages[$id]
        $lower = $id.ToLower()
        $pkg = Join-Path $env:TEMP "$lower.nupkg"
        Invoke-WebRequest "https://api.nuget.org/v3-flatcontainer/$lower/$version/$lower.$version.nupkg" -OutFile $pkg
        # A .nupkg is a zip, but Expand-Archive refuses non-.zip extensions.
        $zipCopy = Join-Path $env:TEMP "$lower.zip"
        Copy-Item $pkg $zipCopy -Force
        Expand-Archive $zipCopy -DestinationPath "$env:TEMP\$lower" -Force
        Copy-Item (Join-Path "$env:TEMP\$lower" 'runtimes\win-x64\native\*.dll') $VcrtDir -Force
        Remove-Item $pkg, $zipCopy, "$env:TEMP\$lower" -Recurse -Force -ErrorAction SilentlyContinue
    }
}

# ---- 4. ONNX Runtime --------------------------------------------------------
if (-not $SkipRuntime) {
    if (Test-Path (Join-Path $OnnxDir 'lib\onnxruntime.dll')) {
        Write-Host "== ONNX Runtime $OnnxVersion already vendored"
    } else {
        Write-Host "== Fetching ONNX Runtime $OnnxVersion (win-x64)"
        New-Item -ItemType Directory -Force -Path $VendorDir | Out-Null
        $zip = Join-Path $VendorDir "onnxruntime-win-x64-$OnnxVersion.zip"
        Invoke-WebRequest "https://github.com/microsoft/onnxruntime/releases/download/v$OnnxVersion/onnxruntime-win-x64-$OnnxVersion.zip" -OutFile $zip
        Expand-Archive $zip -DestinationPath $VendorDir -Force
        Remove-Item $zip
    }
    if (-not (Test-Path (Join-Path $OnnxDir 'lib\onnxruntime.dll'))) {
        throw 'ONNX Runtime DLL missing after setup'
    }
    Write-Host '   ONNX Runtime ready.'
}

# ---- 5. uv (the SAM 3 installer builds its private runtime with uv) --------
# Only needed when the app installs SAM 3 on this machine; the portable zip
# carries the installer scripts and downloads uv on demand. Skipped with
# -SkipRuntime so CI runners do not pay for it.
if (-not $SkipRuntime) {
    if (Get-Command uv -ErrorAction SilentlyContinue) {
        Write-Host "== uv already on PATH"
    } else {
        Write-Host '== Installing uv (SAM 3 private runtime)'
        powershell -ExecutionPolicy ByPass -c "irm https://astral.sh/uv/install.ps1 | iex"
        # The installer drops uv into %USERPROFILE%\.local\bin; make it visible
        # to the current session so install-sam3 finds it right away.
        $env:PATH = "$env:USERPROFILE\.local\bin;$env:PATH"
    }
    if (-not (Get-Command uv -ErrorAction SilentlyContinue)) {
        Write-Warning 'uv is not on PATH yet. Open a new terminal, or install it with: powershell -c "irm https://astral.sh/uv/install.ps1 | iex"'
    }
}

Write-Host ''
Write-Host 'Setup complete. Build with:'
Write-Host '  powershell -ExecutionPolicy Bypass -File tools\win\build.ps1'
Write-Host 'Run with:'
Write-Host '  powershell -ExecutionPolicy Bypass -File tools\win\run.ps1'
