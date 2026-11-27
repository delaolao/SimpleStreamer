#Requires -Version 5.1
<#
    打包（方案 §10）：产出 SimpleStreamer-win64.zip 并断言 ≤ 8 MB
    输入：build\release\SimpleStreamer.exe
#>
[CmdletBinding()]
param(
    [string]$Exe = '',
    [string]$OutDir = ''
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Definition)

if (-not $Exe) { $Exe = Join-Path $root 'build\release\SimpleStreamer.exe' }
if (-not $OutDir) { $OutDir = Join-Path $root 'dist' }
if (-not (Test-Path $Exe)) { throw "找不到 exe: $Exe（先跑 build.ps1）" }

$stage = Join-Path $OutDir 'SimpleStreamer-win64'
if (Test-Path $stage) { Remove-Item $stage -Recurse -Force }
New-Item -ItemType Directory -Path $stage -Force | Out-Null

Copy-Item $Exe (Join-Path $stage 'SimpleStreamer.exe')

# README.md 是唯一事实来源；包里给老师一个 .txt，双击就能用记事本看
$readme = Join-Path $root 'README.md'
if (Test-Path $readme) { Copy-Item $readme (Join-Path $stage 'README.txt') }
$change = Join-Path $root 'CHANGELOG.md'
if (Test-Path $change) { Copy-Item $change (Join-Path $stage 'CHANGELOG.txt') }
foreach ($f in @('LICENSE', 'THIRD-PARTY.txt')) {
    $src = Join-Path $root $f
    if (Test-Path $src) { Copy-Item $src (Join-Path $stage $f) }
}

$zip = Join-Path $OutDir 'SimpleStreamer-win64.zip'
if (Test-Path $zip) { Remove-Item $zip -Force }
Compress-Archive -Path (Join-Path $stage '*') -DestinationPath $zip -CompressionLevel Optimal

$zipSize = (Get-Item $zip).Length
$dirSize = (Get-ChildItem $stage -Recurse -File | Measure-Object Length -Sum).Sum
$limitZip = 8MB
$limitDir = 20MB

Write-Host ("== 打包 ==`n  {0}`n  zip  = {1:N2} MB (限 {2} MB)`n  dir  = {3:N2} MB (限 {4} MB)" -f `
        $zip, ($zipSize / 1MB), ($limitZip / 1MB), ($dirSize / 1MB), ($limitDir / 1MB))

if ($zipSize -gt $limitZip) { Write-Host '体积超限：zip > 8 MB' -ForegroundColor Red; exit 1 }
if ($dirSize -gt $limitDir) { Write-Host '体积超限：解压后 > 20 MB' -ForegroundColor Red; exit 1 }

Write-Host '体积检查通过' -ForegroundColor Green
exit 0
