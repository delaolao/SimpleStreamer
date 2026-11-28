#Requires -Version 5.1
<#
    依赖白名单检查（方案 §7.3 / 附录 A）
    断言：exe 只导入系统 DLL；不出现 vcruntime / msvcp / ucrtbase / concrt。
    退出码：0 = 通过，1 = 违规
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$Exe
)

$ErrorActionPreference = 'Stop'

if (-not (Test-Path $Exe)) { Write-Error "找不到 exe: $Exe"; exit 1 }

# ---- 定位 dumpbin ----
function Find-Dumpbin {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (Test-Path $vswhere) {
        $p = & $vswhere -latest -products * -property installationPath
        if ($p) {
            $c = Get-ChildItem (Join-Path $p.Trim() 'VC\Tools\MSVC') -Directory -ErrorAction SilentlyContinue |
                 Sort-Object Name -Descending | Select-Object -First 1
            if ($c) {
                $d = Join-Path $c.FullName 'bin\Hostx64\x64\dumpbin.exe'
                if (Test-Path $d) { return $d }
            }
        }
    }
    $c = Get-Command dumpbin -ErrorAction SilentlyContinue
    if ($c) { return $c.Source }
    throw '未找到 dumpbin.exe'
}

$allow = @(
    'kernel32.dll', 'user32.dll', 'gdi32.dll', 'advapi32.dll', 'shell32.dll', 'comctl32.dll',
    'ole32.dll', 'oleaut32.dll', 'shlwapi.dll', 'version.dll', 'comdlg32.dll', 'setupapi.dll',
    'd3d11.dll', 'dxgi.dll', 'dcomp.dll', 'd2d1.dll',
    # 界面观感：窗口圆角（DWM）与主按钮自绘的圆角抗锯齿（GDI+）。
    # 两者都是 Windows 自带组件（Win10 1809+ 均在位），不随包分发。
    'dwmapi.dll', 'gdiplus.dll',
    'mfplat.dll', 'mfreadwrite.dll', 'mf.dll', 'mfuuid.dll', 'mfh264enc.dll', 'mfaacenc.dll',
    'ksuser.dll', 'winmm.dll', 'secur32.dll', 'crypt32.dll', 'bcrypt.dll', 'ncrypt.dll',
    'propsys.dll', 'windowscodecs.dll', 'avrt.dll', 'ws2_32.dll', 'mswsock.dll', 'secur32.dll',
    'api-ms-win-crt-*.dll'
)
$forbidden = @('vcruntime*.dll', 'msvcp*.dll', 'ucrtbase.dll', 'concrt*.dll', 'vcruntime140_*.dll')

$dumpbin = Find-Dumpbin
$out = & $dumpbin /nologo /DEPENDENTS $Exe 2>&1
if ($LASTEXITCODE -ne 0) { Write-Error "dumpbin 失败: $out"; exit 1 }

$deps = @()
foreach ($line in $out) {
    if ($line -match '^\s+([A-Za-z0-9_\-\.]+\.dll)\s*$') { $deps += $Matches[1].ToLower() }
}

if ($deps.Count -eq 0) { Write-Error '未能解析出任何依赖'; exit 1 }

$bad = @()
foreach ($d in $deps) {
    $hitForbidden = $false
    foreach ($f in $forbidden) { if ($d -like $f) { $hitForbidden = $true } }
    if ($hitForbidden) { $bad += "$d  (禁止：VC 运行库)"; continue }

    $ok = $false
    foreach ($a in $allow) {
        if ($d -like $a) { $ok = $true; break }
        if ($d -like 'api-ms-win-*') { $ok = $true; break }
        if ($d -like 'ext-ms-win-*') { $ok = $true; break }
    }
    if (-not $ok) { $bad += "$d  (不在白名单)" }
}

Write-Host "== 依赖检查: $Exe =="
foreach ($d in ($deps | Sort-Object -Unique)) { Write-Host "  OK  $d" }

if ($bad.Count -gt 0) {
    Write-Host ''
    foreach ($b in $bad) { Write-Host "  FAIL $b" -ForegroundColor Red }
    Write-Host "依赖检查失败：$($bad.Count) 项违规" -ForegroundColor Red
    exit 1
}
Write-Host "依赖检查通过：$($deps.Count) 个导入，全部为系统组件" -ForegroundColor Green
exit 0
