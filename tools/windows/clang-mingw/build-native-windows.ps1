#Requires -Version 5
<#
.SYNOPSIS
    Native on-Windows build of emusyne-gui (+ the headless GPU harness) using the
    llvm-mingw (clang + libc++) toolchain. Complements the Docker cross-compile path
    in build-emusyne-gui.sh -- same toolchain (llvm-mingw / libc++ / SDL3 / Vulkan),
    same CMake presets, but runs directly on Windows with no Docker.

.DESCRIPTION
    Mirrors tools/windows/clang-mingw/Dockerfile, but expects the pieces already laid
    out on the host instead of assembled in a container:

      - llvm-mingw   (clang>=21, libc++, libunwind, ninja)   default: C:\llvm-mingw
                     -- download: https://github.com/mstorsjo/llvm-mingw/releases
                        (ninja.exe dropped into <llvm-mingw>\bin)
      - SDL3 mingw devel  ->  EMUSYNE_LOCAL_LIBS_DIR          default: C:\dev\deps\SDL3-*\x86_64-w64-mingw32
                     -- download: SDL3-devel-<ver>-mingw.tar.gz
      - Vulkan seeded INTO the llvm-mingw sysroot (the mingw toolchain's find_package
        only searches its own sysroot):
            <llvm-mingw>\x86_64-w64-mingw32\include\vulkan\...      (headers)
            <llvm-mingw>\x86_64-w64-mingw32\lib\libvulkan-1.dll.a   (import lib,
                generated with: llvm-dlltool -m i386:x86-64 -D vulkan-1.dll -d vulkan-1.def -l ...)
      - glslc  (from the LunarG Vulkan SDK)                   auto-detected under C:\VulkanSDK

    The real vulkan-1.dll ships with the user's GPU driver, so it is never bundled --
    we only link against the generated import lib. SDL3.dll / libc++.dll / libunwind.dll
    ARE staged next to the built exe so it runs from the build tree.

.EXAMPLE
    pwsh tools\windows\clang-mingw\build-native-windows.ps1
        Release build of emusyne-gui + emusyne-headless.

.EXAMPLE
    pwsh tools\windows\clang-mingw\build-native-windows.ps1 -Presets windows-clang-mingw-debug -Clean
        Clean Debug build.
#>
[CmdletBinding()]
param(
    # Toolchain / dependency locations. Each falls back to an env var, then a sensible default.
    [string]   $LlvmMingwRoot = $env:LLVM_MINGW_ROOT,
    [string]   $Sdl3Dir       = $env:EMUSYNE_LOCAL_LIBS_DIR,
    [string]   $Glslc         = $env:GLSLC,
    # CMake >= 3.31 is required (the msys2 cmake is often too old). Falls back to C:\cmake\bin.
    [string]   $CMakeBin      = $env:CMAKE_BIN,

    # Which CMake presets to build (see CMakePresets.json). Release by default.
    [string[]] $Presets = @('windows-clang-mingw-release'),

    # Which targets to build. GUI + the surfaceless Vulkan headless harness by default.
    [string[]] $Targets = @('emusyne-gui', 'emusyne-headless'),

    # Bound compiler concurrency; Ninja's bare -j means unlimited jobs.
    [ValidateRange(1, 256)]
    [int]      $Jobs = [Math]::Min(16, [Environment]::ProcessorCount),

    # Wipe the preset's build dir before configuring.
    [switch]   $Clean
)

$ErrorActionPreference = 'Stop'

# Repo root is three levels up from tools/windows/clang-mingw.
$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path

# ---- resolve defaults ------------------------------------------------------
if (-not $LlvmMingwRoot) { $LlvmMingwRoot = 'C:\llvm-mingw' }

# The newest <prefix><version> folder under $root that holds $inner, by version, not by name.
function Find-Newest([string]$root, [string]$prefix, [string]$inner) {
    Get-ChildItem $root -Directory -ErrorAction SilentlyContinue |
        Where-Object { $_.Name -cmatch "^$([regex]::Escape($prefix))\d+(\.\d+){1,3}$" -and
                       (Test-Path (Join-Path $_.FullName $inner)) } |
        Sort-Object { [version]$_.Name.Substring($prefix.Length) } -Descending | Select-Object -First 1
}

if (-not $Sdl3Dir) {
    $cand = Find-Newest 'C:\dev\deps' 'SDL3-' 'x86_64-w64-mingw32\bin\SDL3.dll'
    if ($cand) { $Sdl3Dir = Join-Path $cand.FullName 'x86_64-w64-mingw32' }
}

if (-not $Glslc) {
    $vk = Find-Newest 'C:\VulkanSDK' '' 'Bin\glslc.exe'
    if ($vk) { $Glslc = Join-Path $vk.FullName 'Bin\glslc.exe' }
}

if (-not $CMakeBin) {
    if (Test-Path 'C:\cmake\bin\cmake.exe') { $CMakeBin = 'C:\cmake\bin' }
}

$Sysroot = Join-Path $LlvmMingwRoot 'x86_64-w64-mingw32'
# Forward-slash bin prefix for -D compiler paths (CMake wants '/', and the toolchain
# file names the target drivers WITHOUT .exe -- fine on Linux/Docker, but native Windows
# CMake needs the explicit .exe or project() rejects the path).
$McBin = ($LlvmMingwRoot -replace '\\', '/') + '/bin'

# ---- validate the environment ---------------------------------------------
function Assert-Path($path, $what) {
    if (-not $path -or -not (Test-Path $path)) { throw "Missing ${what}: $path" }
}
Assert-Path (Join-Path $LlvmMingwRoot 'bin\x86_64-w64-mingw32-clang++.exe') 'llvm-mingw clang++ (set -LlvmMingwRoot or `$env:LLVM_MINGW_ROOT)'
Assert-Path (Join-Path $LlvmMingwRoot 'bin\ninja.exe')                      'ninja (drop ninja.exe into <llvm-mingw>\bin)'
Assert-Path (Join-Path $Sdl3Dir 'bin\SDL3.dll')                             'SDL3 mingw devel (set -Sdl3Dir or `$env:EMUSYNE_LOCAL_LIBS_DIR)'
Assert-Path (Join-Path $Sysroot 'include\vulkan\vulkan.h')                  'Vulkan headers in llvm-mingw sysroot'
Assert-Path (Join-Path $Sysroot 'lib\libvulkan-1.dll.a')                    'Vulkan import lib in llvm-mingw sysroot'
Assert-Path $Glslc                                                          'glslc (LunarG Vulkan SDK)'
if ($CMakeBin) { Assert-Path (Join-Path $CMakeBin 'cmake.exe') 'CMake >= 3.31 (set -CMakeBin, `$env:CMAKE_BIN, or extract CMake to C:\cmake)' }

# CMake (>=3.31) first, then ninja + the mingw drivers, then glslc -- all on PATH for this process.
# Putting $CMakeBin ahead of the msys2 bin dir shadows any older cmake already on PATH.
$env:PATH = ($(if ($CMakeBin) { "$CMakeBin;" }) + "$LlvmMingwRoot\bin;" + (Split-Path $Glslc) + ";" + $env:PATH)

Write-Host "==================================================================="
Write-Host " emusyne native Windows build (llvm-mingw / clang / libc++)"
Write-Host "==================================================================="
Write-Host " repo root   : $RepoRoot"
Write-Host " llvm-mingw  : $LlvmMingwRoot"
Write-Host " SDL3 dir    : $Sdl3Dir"
Write-Host " glslc       : $Glslc"
Write-Host " presets     : $($Presets -join ', ')"
Write-Host " targets     : $($Targets -join ', ')"
Write-Host "==================================================================="

Push-Location $RepoRoot
try {
    foreach ($preset in $Presets) {
        $binDir = Join-Path $RepoRoot "cmake-build-$preset"

        if ($Clean -and (Test-Path $binDir)) {
            Write-Host "`n[clean] removing $binDir"
            Remove-Item $binDir -Recurse -Force
        }

        Write-Host "`n[configure] $preset"
        # -D overrides retarget the Docker-shaped preset/toolchain at the native host paths.
        # (set(... CACHE) in the toolchain file does not overwrite a -D value, so these win.)
        cmake --preset $preset `
            "-DLLVM_MINGW_ROOT=$LlvmMingwRoot" `
            "-DCMAKE_C_COMPILER=$McBin/x86_64-w64-mingw32-clang.exe" `
            "-DCMAKE_CXX_COMPILER=$McBin/x86_64-w64-mingw32-clang++.exe" `
            "-DCMAKE_RC_COMPILER=$McBin/x86_64-w64-mingw32-windres.exe" `
            "-DVulkan_INCLUDE_DIR=$(($Sysroot -replace '\\','/'))/include" `
            "-DVulkan_LIBRARY=$(($Sysroot -replace '\\','/'))/lib/libvulkan-1.dll.a" `
            "-DEMUSYNE_LOCAL_LIBS_DIR=$Sdl3Dir" `
            "-DEMUSYNE_SDL3_LIBRARY=SDL3" `
            "-DGLSLC_EXECUTABLE=$Glslc"
        if ($LASTEXITCODE -ne 0) { throw "configure failed for preset '$preset'" }

        Write-Host "`n[build] $preset -> $($Targets -join ', ')"
        cmake --build $binDir --target $Targets -j $Jobs
        if ($LASTEXITCODE -ne 0) { throw "build failed for preset '$preset'" }

        # Stage runtime DLLs next to the exes so the build tree is directly runnable.
        # (vulkan-1.dll intentionally NOT bundled -- it comes from the GPU driver.)
        $outDir = Join-Path $binDir 'emusyne-gui'
        $headlessOutDir = Join-Path $binDir 'emusyne-headless'
        $runtimeDlls = @(
            (Join-Path $Sdl3Dir 'bin\SDL3.dll'),
            (Join-Path $Sysroot 'bin\libc++.dll'),
            (Join-Path $Sysroot 'bin\libunwind.dll'),
            (Join-Path $Sysroot 'bin\libwinpthread-1.dll')
        )
        foreach ($dll in $runtimeDlls) {
            if (Test-Path $dll) {
                Copy-Item $dll $outDir -Force
                if (Test-Path $headlessOutDir) { Copy-Item $dll $headlessOutDir -Force }
                Write-Host "[stage] $(Split-Path $dll -Leaf)"
            } else {
                Write-Warning "runtime DLL not found (skipped): $dll"
            }
        }

        Write-Host "`n[done] $preset  ->  $outDir"
        Get-ChildItem $outDir,$headlessOutDir -Filter *.exe -ErrorAction SilentlyContinue |
            ForEach-Object { Write-Host ("   {0,-28} {1,8:N1} MB" -f $_.Name, ($_.Length / 1MB)) }
    }
    Write-Host "`nAll requested presets built successfully."
}
finally {
    Pop-Location
}
