# Windows port

Status: in progress. Goal: build and run OmaImage on Windows with the same
local-model approach as the Arch build, without Podman containers or any
Omarchy-specific requirement. Dependencies are provisioned, not hand-patched:
a setup script installs a pinned MSYS2 environment, and runtime pieces the
packages do not provide (ONNX Runtime DLL, Python, model runtimes) are fetched
into versioned directories next to the checkout.

## Decisions

| Decision | Choice | Why |
| --- | --- | --- |
| Toolchain | MSYS2 UCRT64 (MinGW-w64 GCC) | Every dependency except libplacebo is packaged; ships `qmake6`, `pkg-config`, bash. MSVC rejected: bundled LibRaw X3F build and the whole qmake/pkg-config flow are autotools-based. |
| Qt | `mingw-w64-ucrt-x86_64-qt6-base`, `qt6-shadertools`, `qt6-imageformats`, `qt6-declarative` | MSYS2 Qt ships gui-private headers; imageformats includes the TIFF+WebP plugins BUILDING.md requires. |
| libplacebo / HDR GPU module | Skipped initially | Not packaged on Windows; the `.pro` gates it behind `packagesExist(libplacebo)` so builds succeed without it. |
| OpenCV | MSYS2 `opencv` (monolithic, v4) | `.pro` falls back to `-lopencv_features2d -lopencv_calib3d` when `opencv5` is absent — that branch fires. |
| ONNX Runtime | `onnxruntime.dll` (win-x64 zip) shipped beside the app | The app dlopens `OrtGetApiBase` via QLibrary and never link-depends on it; only the name matching needs porting. Headers vendored at ABI 23 (v1.23.2-era). |
| Diffusion models (FLUX.2 Klein, Z-Image) | Native `sd-server` (sd.cpp) + de-omarchied Python bridge | `omarchy.py` already speaks `/sdcpp/v1`; only the omarchy-CLI / Podman / keyfile mediation is Omarchy-specific. Same local-model approach, no containers. |
| SAM 2 selection, AI Fill (LaMa), AI Upscale (Nomos8k) | Unchanged | Pure ONNX in-process/piped workers; portable already. |
| SAM 3 (PyTorch venv) | Ported paths, deferred bring-up | Needs `venv/Scripts/python.exe`, Windows pin files for torch wheels. |
| Python | python.org install required by setup script (not the embeddable zip — no `venv`/pip) | Bridges and SAM 3 create venvs. |

## Porting inventory (worklist)

Difficulty: trivial = mechanical, moderate = real design, hard = semantic redesign.

### Hard spots

| Location | What | Windows approach |
| --- | --- | --- |
| `src/app/actionbatch.cpp`, `src/app/exportactions.inc`, `src/app/aicliimage.cpp` | `renameat2(RENAME_NOREPLACE)` atomic no-clobber publish | Portability layer: `CreateFile`/`MoveFileEx` — no-clobber via `CREATE_NEW` temp + `MoveFileEx(MOVEFILE_REPLACE_EXISTING)` fallback dance, or `NTCreateFile`-style check. |
| `src/app/automationstudio.cpp` | `setrlimit(RLIMIT_CPU/RLIMIT_AS)` for the JS worker sandbox | Job Object with `JOBOBJECT_LIMIT_PROCESS_MEMORY` + commit limits; CPU watchdog timer. |
| `src/app/assistcontroller.cpp`, `src/app/localaisetup.cpp` | `getpgid`/`kill(-pid)` process-group kill; `UnixProcessFlag::CreateNewSession` | Job Objects: assign child to a kill-on-close job; `TerminateJobObject` for group kill. |
| `src/core/bridge_core.cpp` | cgroup memory limit via `/proc/self/cgroup` | Delete branch (read job/`GlobalMemoryStatusEx` limits instead). |
| `src/app/resourcesettings.cpp` | dirfd + `fstatat`/`unlinkat` race-hardened scan; `/proc/<pid>/comm` process scan | `FindFirstFile`-based scan (accept weaker race guarantees); `EnumProcesses` + image name for the single-instance check. |
| `src/core/surface.cpp` | `O_TMPFILE` anonymous tile-swap file | Use the existing `mkostemp`+`unlink` fallback path. |
| `src/core/stylepresets.cpp` | `flock` on a directory fd | Lock a sibling `.lock` file with `LockFileEx`. |
| `src/core/psd/psdfile.cpp` | `mmap(PROT_READ)` of PSD | `CreateFileMapping`+`MapViewOfFile` behind a small RAII shim. |
| `src/core/bridge_core.cpp` | `flock(LOCK_SH)` cache lease | `LockFileEx` shared mode on the same lock file name. |

### Moderate

- File identity (`st_dev`/`st_ino` + `st_mtim`) in `documentpath.h`, `aicliimage.cpp`, `resourcesettings.cpp`, `bridge_core.cpp`, `qt/imageopen.cpp` → `GetFileInformationByHandle` (`FILE_ID_INFO`) shim.
- `fsync`/dir-fsync durability (`sessionrecovery.cpp`, `recovery*.inc`, `bridge_library.inc`) → `FlushFileBuffers`; directory flush via open-dir handle (best effort).
- `mkstemp`/`open(O_EXCL)` helpers → `_mktemp_s`/`CreateFile` shim in the portability layer.
- `poll()` on stdin (`aicli.cpp`) → `WaitForSingleObject` on the stdin handle; SIGTERM branches removed on Windows.
- XDG paths (`~/.config`, `~/.local/share`, `~/.cache`, `TMPDIR`) → `QStandardPaths(AppDataLocation/AppLocalDataLocation/TempLocation)` behind one helper.
- `QProcess` interpreter paths: `/usr/bin/python3` → resolved interpreter from setup (PATH or vendored); `venv/bin/python` → `venv/Scripts/python.exe`.
- `verifiedruntime.cpp` / `localaisetup.cpp` ONNX file-name matching: `libonnxruntime.so.*` → `onnxruntime.dll`; `libonnxruntime_providers_webgpu.so` → `onnxruntime_providers_webgpu.dll`.
- `graphicsruntime.cpp`: library name `omaimage-colour-gpu` extension handling; add `VK_KHR_win32_surface` to the instance extensions, drop Wayland/xcb branches.
- `bridge_library.inc` `path[0]=='/'` absolute-path check → `QDir::isAbsolutePath`.
- `fontlibrary.cpp` `~/.local/share/fonts` → additionally scan Windows Fonts dir via Pango/fontconfig (both enumerate it natively).
- `agentskill.cpp` symlink registration → copy (or junction) instead of `symlink()`.
- `main.cpp:146` omarchy theme accent reader → drop on Windows.
- `smart.cpp`/`psdoriginal.cpp` GLib file utilities: GLib builds on Windows; keep APIs, replace `fchmod`/permission preservation with no-op.
- `build-core`: keep bash (runs under MSYS2), conditionals for: compiler command (g++ ok), `pkg-config` (ok), no mold (`OMAIMAGE_MOLD=0` default), `-fPIC` harmless, output names `.dll`/`.a`, no rpath.

### Trivial (mechanical)

`unistd.h` includes, `getuid` ownership checks (drop), `isatty`, `readlink` walker (`QFileInfo::symLinkTarget`), Wayland platform branches, `/tmp` literals (`QTemporaryDir`/`TempLocation`), `QMAKE_RPATHDIR` (drop on win32), SONAME `libraw_r-omaimage.so.25` → import lib/DLL naming, `-Wno-array-parameter` flag gating.

## Dependency → package map

| Dependency | MSYS2 UCRT64 package |
| --- | --- |
| Qt 6 (private headers, ShaderTools, imageformats TIFF/WebP, QML) | `qt6-base qt6-shadertools qt6-imageformats qt6-declarative` |
| Toolchain | `cc cmake ninja make pkg-config patchelf` (patchelf unused on win; kept for parity) |
| OpenColorIO / OpenEXR | `opencolorio openexr` |
| Codec/format | `libjpeg-turbo libtiff libwebp libjxl zlib lcms2` |
| Lensfun | `lensfun` |
| OpenCV (DNN, features2d, calib3d, flann, imgproc, imgcodecs) | `opencv` |
| Text stack | `pango harfbuzz freetype fontconfig glib2` |
| Vulkan (headers, loader) | `vulkan-headers vulkan-loader` |
| Python 3 | `python` (MSYS2) for build helpers; python.org install for app venvs |
| Not packaged | `libplacebo` (skip), ONNX Runtime DLL (fetched zip), sd-server binary (fetched release), SAM 3 wheels (pip) |

Note: Qt on Windows uses DirectWrite, while the text engine uses
Pango/fontconfig (which enumerate `C:\Windows\Fonts` via the registry). The two
font views may disagree on fallbacks; flagged as a known quirk to test, not a
blocker.

## Vendored/runtime layout (created by the setup script)

```
build/win/                     out-of-tree build outputs (never committed)
vendor/win/
  onnxruntime-win-x64-<ver>/   official ORT zip, extracted; DLL copied to app dir
  python/                      python.org install (per-user, by setup script)
models/                        diffusion model files (recipes dir served by sd-server)
```

## Build (Windows)

```powershell
tools\setup-windows.ps1          # one-time: MSYS2 + packages + runtime fetches
tools\win\build-core.ps1         # drives MSYS2 bash -> bin/build-core
```

`bin/build-core` keeps its bash form and gains win32 conditionals. The qmake
pro file gains `win32:` blocks for library names, no rpath, no
`UnixProcessFlags`, and defines `OMAIMAGE_WIN` where behaviour forks.

## Milestones

1. **M1 — compiles**: portability layer + source patches; app links with ONNX
   workers, selection assist, RAW, PSD, text. No diffusion models yet
   (catalog reports none installed).
2. **M2 — runs**: smoke launch in the sandbox; document open/edit/save;
   AI Fill, AI Upscale, SAM 2 selection verified against the shipped
   `onnxruntime.dll`. **Done**: the GUI launches in the sandbox and the full
   editor renders (title bar, tool column, colour/layers panels, status bar).
   Two Windows-only runtime gaps were fixed to get there: the QML import
   path (the plugins live in the MSYS2 tree, not beside the exe — the app
   now appends `ucrt64/share/qt6/qml` unless a launcher set `QML_IMPORT_PATH`)
   and the SVG image plugin (`qt6-svg`, needed by the inline SVG icons).
3. **M3 — diffusion**: native server bridge. `src/core/worker/sdserver.py`
   replaces `omarchy.py`: no omarchy CLI, no Podman, no keyfile. The server
   configuration (remote `sd.cpp` URL + optional bearer token, or a local
   `sd-server` command + model folder) lives in QSettings under
   `assist/server/*`, is written by Preferences, and travels to the bridge as
   a private `.server.json` in the job folder. Catalog (`list`), `verify`,
   `install` (reports catalog state only) and `generate` (polls `/sdcpp/v1`
   `img_gen` with progress + cooperative cancel) are implemented.
   **Done**: bridge logic unit-tested on Windows (trailing-slash URLs,
   unreachable servers, local-only mode), the app builds and launches with the
   new Preferences section. A live generation run needs a reachable sd.cpp
   server — bring-up left to the user's server address.
4. **M4 — packaging**: portable zip bundle, no MSI installer.
   `tools/win/package.ps1` stages `bin\` (exe + DLLs + Qt plugins + QML tree +
   `selection\` models via `install-selection-model`) and `share\omaimage\`
   (qml, colour, assets, sam3 assets) at the exact `<exe>\..\..\share` position
   `omaResourcePath` expects, plus an `OmaImage.bat` launcher; zips with a
   SHA256SUMS. `main.cpp` prefers the bundled `qml\` plugin tree over the MSYS2
   development paths. Verified standalone in the sandbox: unzip, run, full
   editor renders, no setup dialog. `.github/workflows/windows-package.yml`
   builds on a windows-2022 runner and publishes the zip on `v*` tags
   (prerelease for dashed tags); `workflow_dispatch` uploads it as an artifact.
   SAM 3 bring-up: the installer (`bin/install-sam3`) is Windows-aware: `venv/Scripts/python.exe`
   layout, `LOCALAPPDATA` model directory, WMI-based backend detection
   (NVIDIA → `+cu130`, Intel → `+xpu`, otherwise CPU — no ROCm wheels exist
   for Windows). The Windows runtime locks are `tools/sam3-{cpu,nvidia,intel}-win.txt`
   (torch/torchvision 2.9.0/0.24.0 variant wheels from the PyTorch index plus,
   for XPU, the SYCL/MKL dependency chain), installed with uv against
   `download.pytorch.org/whl/<variant>` + PyPI under `--require-hashes`.
   `colorama` was added to the shared lock (tqdm/typer pull it on Windows).
   `tools/setup-windows.ps1` installs uv (skipped with `-SkipRuntime` for CI).
   Resolution verified with `uv pip install --dry-run` for all three backends;
   a live download and `--check` run still need the gated facebook/sam3 token.

## Known quirks / deferred

- libplacebo HDR output deferred (M-later, needs Meson source build).
- Two font stacks (Qt DirectWrite vs Pango) may resolve fallbacks differently.
- `resourcesettings` single-instance detection uses `EnumProcesses` (weaker
  than `/proc` but equivalent in practice).
- SAM 3 on Windows targets CUDA or DirectML; the AMD/Intel provider split from
  `tools/sam3-*.txt` maps differently (no ROCm Windows parity).
