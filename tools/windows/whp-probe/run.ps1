#Requires -Version 5
[CmdletBinding()]
param(
    [string]$LlvmRoot = 'C:\llvm-mingw',
    [string]$MsvcRoot = 'C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Tools\MSVC\14.38.33130',
    [string]$SdkRoot = 'C:\Program Files (x86)\Windows Kits\10',
    [string]$SdkVersion = '10.0.22621.0',
    [switch]$BuildOnly
)
$ErrorActionPreference = 'Stop'
$ProbeRepo = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path
$ProbeOut = Join-Path $ProbeRepo 'cmake-build-whp-probe'
New-Item -ItemType Directory -Force $ProbeOut | Out-Null
$ProbeCl = Join-Path $MsvcRoot 'bin\Hostx64\x64\cl.exe'
$ProbeAsm = Join-Path $PSScriptRoot 'resident.S'
$ProbeCpp = Join-Path $PSScriptRoot 'whp_probe.cpp'
$ProbeIncludeBefore = $env:INCLUDE
$ProbeLibBefore = $env:LIB
$ProbePathBefore = $env:PATH
try {
    $env:INCLUDE = "$MsvcRoot\include;$SdkRoot\Include\$SdkVersion\ucrt;$SdkRoot\Include\$SdkVersion\shared;$SdkRoot\Include\$SdkVersion\um"
    $env:LIB = "$MsvcRoot\lib\x64;$SdkRoot\Lib\$SdkVersion\ucrt\x64;$SdkRoot\Lib\$SdkVersion\um\x64"
    $env:PATH = "$MsvcRoot\bin\Hostx64\x64;$SdkRoot\bin\$SdkVersion\x64;$env:PATH"
    & "$LlvmRoot\bin\clang.exe" --target=x86_64-unknown-none -c $ProbeAsm -o "$ProbeOut\resident.o"
    if ($LASTEXITCODE -ne 0) { throw 'Resident assembly failed' }
    & "$LlvmRoot\bin\ld.lld.exe" --image-base=0 -Ttext=0x10000 -e probe_header "$ProbeOut\resident.o" -o "$ProbeOut\resident.elf"
    if ($LASTEXITCODE -ne 0) { throw 'Resident link failed' }
    & "$LlvmRoot\bin\llvm-objcopy.exe" -O binary "$ProbeOut\resident.elf" "$ProbeOut\resident.bin"
    if ($LASTEXITCODE -ne 0) { throw 'Resident extraction failed' }
    & $ProbeCl /nologo /std:c++17 /O2 /W4 /EHsc /MT /D_WIN32_WINNT=0x0A00 $ProbeCpp "/Fo$ProbeOut\whp_probe.obj" "/Fe$ProbeOut\whp-probe.exe" /link WinHvPlatform.lib OneCore.lib Advapi32.lib /MANIFEST:EMBED /MANIFESTUAC:NO "/MANIFESTINPUT:$PSScriptRoot\as-invoker.manifest"
    if ($LASTEXITCODE -ne 0) { throw 'Host probe build failed' }
} finally {
    $env:INCLUDE = $ProbeIncludeBefore
    $env:LIB = $ProbeLibBefore
    $env:PATH = $ProbePathBefore
}
if (-not $BuildOnly) {
    & "$ProbeOut\whp-probe.exe" "$ProbeOut\resident.bin" 2>&1 | Tee-Object -FilePath "$ProbeOut\results.txt"
    if ($LASTEXITCODE -ne 0) { throw "WHP experiment failed (exit $LASTEXITCODE)" }
}
