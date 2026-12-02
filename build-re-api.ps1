<#
.SYNOPSIS
  Builds RPCS3 (Release x64, the rpcs3.sln route) with the RE API (rivaborn fork, branch re-api; see RE_API.md).

.DESCRIPTION
  1. Sets VULKAN_SDK, QTDIR and Qt6_ROOT for this process (parameters, else the environment, else the defaults below).
  2. Builds the LLVM submodule once (build\lib\Release-x64\llvm_build), with the same CMake options as
     3rdparty\llvm\llvm_build.vcxproj but with a bounded ninja job count (the project runs plain `ninja`, i.e. all
     threads + 2). -RebuildLlvm forces it.
  3. Builds rpcs3.sln (Release|x64) with MSBuild, -Jobs projects at once and -MpCount compilers per project
     (CL_MPCount). Each cl.exe needs up to ~2 GB on this code base: keep Jobs * MpCount below free RAM / 2 GB.
  The toolset is the installed default (DefaultPlatformToolset, v145 on Visual Studio 2026): buildfiles\msvc\
  common_default_macros.props does not pin one, so no retargeting is needed.
  Output: bin\rpcs3.exe. Logs: build\logs\.

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File .\build-re-api.ps1 -Jobs 3 -MpCount 4
#>
param(
    [string]$VulkanSdk = $(if ($env:VULKAN_SDK) { $env:VULKAN_SDK } else { 'C:\VulkanSDK\1.4.341.1' }),
    [string]$QtDir = $(if ($env:QTDIR) { $env:QTDIR } else { 'C:\Qt\6.12.1\msvc2022_64' }),
    [int]$Jobs = 3,
    [int]$MpCount = 4,
    [int]$LlvmJobs = 8,
    [switch]$RebuildLlvm,
    [switch]$Rebuild
)

$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$logs = Join-Path $root 'build\logs'
New-Item -ItemType Directory -Force $logs | Out-Null

foreach ($p in @($VulkanSdk, $QtDir)) {
    if (-not (Test-Path $p)) { throw "missing: $p" }
}
$env:VULKAN_SDK = $VulkanSdk
$env:QTDIR = $QtDir
$env:Qt6_ROOT = $QtDir

$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
$vs = & $vswhere -latest -prerelease -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { throw 'Visual Studio with the C++ x64 tools not found' }
$vsdevcmd = Join-Path $vs 'Common7\Tools\VsDevCmd.bat'
Write-Host "Visual Studio: $vs"

$llvmOut = Join-Path $root 'build\lib\Release-x64\llvm_build'
if ($RebuildLlvm -or -not (Test-Path (Join-Path $llvmOut 'lib\LLVMCore.lib'))) {
    $tmp = Join-Path $root 'build\tmp\llvm_build-Release-x64'
    New-Item -ItemType Directory -Force $tmp | Out-Null
    $opts = @(
        '-G Ninja', '-DCMAKE_CXX_COMPILER=cl.exe', '-DCMAKE_C_COMPILER=cl.exe', '-DCMAKE_BUILD_TYPE=Release',
        "`"-DCMAKE_INSTALL_PREFIX=$llvmOut`"", '-DCMAKE_SYSTEM_VERSION=10.0',
        '-DCMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION=10.0', '-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded',
        '-DLLVM_TARGETS_TO_BUILD=X86', '-DLLVM_DEFAULT_TARGET_TRIPLE:STRING=x86_64-pc-windows-msvc',
        '-DLLVM_HOST_TRIPLE:STRING=x86_64-pc-windows-msvc', '-DLLVM_BUILD_RUNTIME=OFF', '-DLLVM_BUILD_TOOLS=OFF',
        '-DLLVM_BUILD_BENCHMARKS=OFF', '-DLLVM_BUILD_DOCS=OFF', '-DLLVM_BUILD_EXAMPLES=OFF', '-DLLVM_BUILD_TESTS=OFF',
        '-DLLVM_INCLUDE_TOOLS=OFF', '-DLLVM_INCLUDE_DOCS=OFF', '-DLLVM_INCLUDE_EXAMPLES=OFF', '-DLLVM_INCLUDE_TESTS=OFF',
        '-DLLVM_INCLUDE_BENCHMARKS=OFF', '-DLLVM_INCLUDE_UTILS=OFF', '-DLLVM_INSTALL_UTILS=OFF',
        '-DLLVM_ENABLE_DIA_SDK=OFF', '-DLLVM_ENABLE_PDB=OFF', '-DLLVM_USE_INTEL_JITEVENTS=ON',
        "`"$root\3rdparty\llvm\llvm\llvm`""
    ) -join ' '
    $cmd = "call `"$vsdevcmd`" -arch=amd64 -host_arch=amd64 && cd /d `"$tmp`" && cmake $opts && ninja -j $LlvmJobs && ninja install"
    Write-Host "LLVM: building (log build\logs\llvm_build.log)"
    $t = Get-Date
    # (stderr is merged inside cmd: under PowerShell 5.1 with ErrorActionPreference=Stop a native program's stderr
    # line redirected by PowerShell, e.g. VsDevCmd's "'vswhere.exe' is not recognized", is a terminating error)
    cmd /c "($cmd) > `"$logs\llvm_build.log`" 2>&1"
    if ($LASTEXITCODE -ne 0) { throw "LLVM build failed ($LASTEXITCODE); see build\logs\llvm_build.log" }
    Write-Host ("LLVM: done in {0:hh\:mm\:ss}" -f ((Get-Date) - $t))
}

# Target `rpcs3` (and what it depends on), not the whole solution: rpcs3_test needs gtest from NuGet (packages.config), which a
# command-line build does not restore ("gtest/gtest.h: No such file"), and the tests are not needed here.
$target = if ($Rebuild) { 'rpcs3:Rebuild' } else { 'rpcs3' }
$msb = "msbuild `"$root\rpcs3.sln`" /t:$target /p:Configuration=Release /p:Platform=x64 /m:$Jobs /p:CL_MPCount=$MpCount /nologo /v:minimal /fl /flp:logfile=`"$logs\rpcs3_build.log`";verbosity=normal"
Write-Host "RPCS3: $msb"
$t = Get-Date
cmd /c "call `"$vsdevcmd`" -arch=amd64 -host_arch=amd64 2>&1 && $msb 2>&1" | Tee-Object -FilePath (Join-Path $logs 'rpcs3_build_console.log') | Select-String -Pattern ': error |: fatal error |error MSB|error LNK|Build succeeded|-> ' | ForEach-Object { $_.Line }
$code = $LASTEXITCODE
Write-Host ("RPCS3: exit {0} in {1:hh\:mm\:ss}" -f $code, ((Get-Date) - $t))
if ($code -ne 0) { throw "RPCS3 build failed; see build\logs\rpcs3_build.log" }
Write-Host "Output: $root\bin\rpcs3.exe"
