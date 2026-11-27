#Requires -Version 5.1
<#
    一键 Release 构建（MSVC + CMake + Ninja）
    不 pin 工具集版本：v143 / 14.5x 均可（方案 §3.1 已修订）。
#>
[CmdletBinding()]
param(
    [ValidateSet('release', 'debug')]
    [string]$Config = 'release',
    [switch]$Clean
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $MyInvocation.MyCommand.Definition
Set-Location $root

function Find-VsRoot {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (Test-Path $vswhere) {
        $p = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
        if ($p) { return $p.Trim() }
    }
    foreach ($c in @("$env:ProgramFiles\Microsoft Visual Studio\2022\Community",
                     "$env:ProgramFiles\Microsoft Visual Studio\2022\Professional",
                     "$env:ProgramFiles\Microsoft Visual Studio\2022\Enterprise",
                     "$env:ProgramFiles\Microsoft Visual Studio\18\BuildTools",
                     "${env:ProgramFiles(x86)}\Microsoft Visual Studio\18\BuildTools")) {
        if (Test-Path $c) { return $c }
    }
    throw '未找到 Visual Studio / Build Tools（需要 MSVC C++ 工具集）'
}

$vs = Find-VsRoot
Write-Host "[build] VS: $vs"

$vcvars = Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'
if (-not (Test-Path $vcvars)) { throw "缺少 vcvars64.bat: $vcvars" }

$cmake = Join-Path $vs 'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'
if (-not (Test-Path $cmake)) {
    $c = Get-Command cmake -ErrorAction SilentlyContinue
    if (-not $c) { throw '未找到 cmake.exe' }
    $cmake = $c.Source
}
$ninja = Join-Path $vs 'Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe'
if (-not (Test-Path $ninja)) {
    $n = Get-Command ninja -ErrorAction SilentlyContinue
    if (-not $n) { throw '未找到 ninja.exe（VS 自带）' }
    $ninja = $n.Source
}
$env:PATH = (Split-Path $ninja) + ';' + $env:PATH

if ($Clean) {
    Remove-Item (Join-Path $root "build\$Config") -Recurse -Force -ErrorAction SilentlyContinue
}

Write-Host "[build] configure ($Config)"
$cfgOut = cmd /c "call `"$vcvars`" >nul 2>&1 && `"$cmake`" --preset $Config" 2>&1
if ($LASTEXITCODE -ne 0) {
    $cfgOut | Select-Object -Last 40 | ForEach-Object { Write-Host "  $_" }
    throw "cmake configure 失败 ($LASTEXITCODE)"
}

Write-Host "[build] build"
$buildOut = cmd /c "call `"$vcvars`" >nul 2>&1 && `"$cmake`" --build --preset $Config" 2>&1
if ($LASTEXITCODE -ne 0) {
    $buildOut | Select-Object -Last 60 | ForEach-Object { Write-Host "  $_" }
    throw "构建失败 ($LASTEXITCODE)"
}
$warn = $buildOut | Select-String -Pattern 'warning C|warning LNK'
if ($warn) { Write-Host "[build] 警告:" -ForegroundColor Yellow; $warn | ForEach-Object { Write-Host "  $_" } }

$exe = Join-Path $root "build\$Config\SimpleStreamer.exe"
if (-not (Test-Path $exe)) { throw "未产出 exe: $exe" }
$size = (Get-Item $exe).Length
Write-Host ("[build] OK  {0}  ({1:N0} 字节 / {2:N2} MB)" -f $exe, $size, ($size / 1MB))
