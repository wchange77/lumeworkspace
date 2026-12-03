# LumeSpatial 发布关卡：一条命令跑完所有自动检查。任何一项不过，这个版本就不能发。
# 用法（项目根目录）：
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\release_gate.ps1            开发自检
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\release_gate.ps1 -Installer 再打安装包
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\release_gate.ps1 -Release   正式发布：另外要求代码签名、git 干净且打了标签、测试矩阵覆盖完整
param([switch]$Installer, [switch]$Release)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$dotnet = Join-Path $env:LOCALAPPDATA 'Microsoft\dotnet\dotnet.exe'
if (Test-Path $dotnet) { $env:DOTNET_ROOT = Split-Path $dotnet } else { $dotnet = 'dotnet' }
$script:bad = 0
function Result($ok, $name, $detail = '') {
    if ($ok) { Write-Output "[通过] $name $detail" } else { Write-Output "[失败] $name $detail"; $script:bad++ }
}
function Native([scriptblock]$b) { $ea = $ErrorActionPreference; $ErrorActionPreference = 'Continue'; try { & $b 2>&1 | ForEach-Object { "$_" } } finally { $ErrorActionPreference = $ea } }

# 1. 版本号一致
$csproj = Join-Path $root 'src\LumeSpatial.App\LumeSpatial.App.csproj'
$ver = ([xml](Get-Content -LiteralPath $csproj -Encoding UTF8)).Project.PropertyGroup.Version | Where-Object { $_ } | Select-Object -First 1
$iss = Get-Content -LiteralPath (Join-Path $root 'installer\spatial.iss') -Raw -Encoding UTF8
Result ($iss -match "define AppVersion `"$([regex]::Escape($ver))`"") '版本号一致（csproj 与 spatial.iss）' "v$ver"

# 2. 脚本必须 UTF-8 带 BOM 且语法正确（v1.0.3 踩过：没 BOM 时驱动从没装上过）
foreach ($ps in @(Get-ChildItem -LiteralPath (Join-Path $root 'installer\payload') -Filter *.ps1) + @(Get-ChildItem -LiteralPath (Join-Path $root 'installer') -Filter *.ps1) + @(Get-ChildItem -LiteralPath $PSScriptRoot -Filter *.ps1)) {
    $b = [IO.File]::ReadAllBytes($ps.FullName)
    $e = $null; [void][Management.Automation.Language.Parser]::ParseFile($ps.FullName, [ref]$null, [ref]$e)
    Result (($b[0] -eq 0xEF) -and (-not $e)) "脚本 $($ps.Name)" $(if ($e) { $e[0].Message } elseif ($b[0] -ne 0xEF) { '没有 BOM' })
}

# 3. 单元测试 + 模拟电脑矩阵
$out = Native { & $dotnet test (Join-Path $root 'src\LumeSpatial.Tests') --nologo -v q }
$line = $out | Where-Object { $_ -match '通过:\s*\d+|Passed:\s*\d+' } | Select-Object -Last 1
Result (($LASTEXITCODE -eq 0) -and $line) '单元测试与模拟电脑矩阵' $(if ($line) { $line.Trim() } else { ($out | Select-Object -Last 3) -join ' ' })

# 4. 编译
$out = Native { & $dotnet build $csproj --nologo -v q }
$errs = $out | Where-Object { $_ -match 'error ' }
Result (($LASTEXITCODE -eq 0) -and (-not $errs)) '编译' ($errs | Select-Object -First 2)
$exe = Join-Path $root 'src\LumeSpatial.App\bin\Debug\net10.0-windows\LumeSpatial.exe'

$tmp = Join-Path ([IO.Path]::GetTempPath()) ("spatial_gate_" + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory $tmp | Out-Null
try {
    # 5. 界面截图：所有界面状态都能画出来
    $shots = Join-Path $tmp 'shots'; New-Item -ItemType Directory $shots | Out-Null
    $p = Start-Process -FilePath $exe -ArgumentList '--snapshot', "`"$shots`"" -PassThru -WindowStyle Hidden
    [void]$p.WaitForExit(120000)
    $n = @(Get-ChildItem -LiteralPath $shots -Filter *.png).Count
    Result (($n -ge 20) -and -not (Test-Path (Join-Path $shots 'error.txt'))) '界面截图' "$n 张"

    # 6. 电脑检查：能跑完、报告有效、不改显示设置
    Add-Type -AssemblyName System.Windows.Forms
    $screens = { ([System.Windows.Forms.Screen]::AllScreens | ForEach-Object { "$($_.DeviceName) $($_.Bounds)" }) -join ';' }
    $before = & $screens
    $doc = Join-Path $tmp 'doctor'
    $p = Start-Process -FilePath $exe -ArgumentList '--doctor', "`"$doc`"" -PassThru -WindowStyle Hidden
    [void]$p.WaitForExit(60000)
    $j = Get-ChildItem -LiteralPath $doc -Filter *.json -ErrorAction SilentlyContinue | Select-Object -First 1
    $ok = $false; $verdict = '没有生成报告'
    if ($j) { $r = Get-Content -LiteralPath $j.FullName -Raw -Encoding UTF8 | ConvertFrom-Json; $ok = @($r.facts.monitors).Count -gt 0 -and @($r.facts.gpus).Count -gt 0; $verdict = $r.verdict }
    Result ($ok -and ($before -eq (& $screens))) '电脑检查（只读）' $verdict
} finally { Remove-Item -LiteralPath $tmp -Recurse -Force -ErrorAction SilentlyContinue }

# 7. 安装包
$setup = Join-Path $root "发布\LumeSpatial_安装包_v$ver.exe"
if ($Installer -or $Release) {
    $out = Native { & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $root 'installer\build.ps1') }
    Result (($LASTEXITCODE -eq 0) -and (Test-Path -LiteralPath $setup)) '安装包' $(if (Test-Path -LiteralPath $setup) { "{0:N1} MB" -f ((Get-Item -LiteralPath $setup).Length / 1MB) })
}

# 8. 测试矩阵覆盖（每种电脑至少一份本版本的实机结果）。发布时必须全覆盖
$matrix = Join-Path $root '测试矩阵'
$need = [ordered]@{ 'AMD 核显' = $false; 'Intel 核显' = $false; '独立显卡' = $false; 'Windows 10' = $false; 'Windows 11' = $false }
foreach ($f in Get-ChildItem -LiteralPath $matrix -Recurse -Filter 'LumeSpatial电脑检查_*.json' -ErrorAction SilentlyContinue) {
    $accept = Join-Path $f.DirectoryName '实机结果.txt'
    if (-not (Test-Path -LiteralPath $accept) -or -not (Select-String -LiteralPath $accept -Pattern '^结论[:：]\s*通过' -Quiet -Encoding UTF8)) { continue }
    $r = Get-Content -LiteralPath $f.FullName -Raw -Encoding UTF8 | ConvertFrom-Json
    if ($r.facts.spatialVersion -ne $ver -and $r.facts.SpatialVersion -ne $ver) { continue }
    $gpus = @($r.facts.Gpus)
    if ($gpus | Where-Object { $_.Discrete }) { $need['独立显卡'] = $true }
    if ($gpus | Where-Object { -not $_.Discrete -and $_.VendorId -eq 0x1002 }) { $need['AMD 核显'] = $true }
    if ($gpus | Where-Object { -not $_.Discrete -and $_.VendorId -eq 0x8086 }) { $need['Intel 核显'] = $true }
    if ($r.facts.OsBuild -ge 22000) { $need['Windows 11'] = $true } elseif ($r.facts.OsBuild -gt 0) { $need['Windows 10'] = $true }
}
$missing = @($need.Keys | Where-Object { -not $need[$_] })
if ($Release) { Result ($missing.Count -eq 0) '测试矩阵覆盖' $(if ($missing.Count) { '还缺：' + ($missing -join '、') }) }
elseif ($missing.Count) { Write-Output "[提醒] v$ver 实机还没覆盖：$($missing -join '、')（正式发布时这一项会拦住）" }

# 9. 正式发布才查：签名、git
if ($Release) {
    $sig = Get-AuthenticodeSignature -LiteralPath $setup
    Result ($sig.Status -eq 'Valid') '安装包代码签名' "$($sig.Status)"
    $dirty = Native { git -C $root status --porcelain }
    Result (-not $dirty) 'git 工作区干净'
    $tag = Native { git -C $root tag --points-at HEAD }
    Result ($tag -contains "v$ver") "当前提交打了标签 v$ver"
}

Write-Output ''
if ($script:bad) { Write-Output "结论：不通过（$script:bad 项失败）"; exit 1 }
Write-Output "结论：通过（v$ver，$(if ($Release) { '正式发布关卡' } else { '开发自检' })）"
exit 0
