# 打安装包：自包含发布 → Inno Setup 编译 → 发布\LumeSpatial_安装包_v<版本>.exe
# 用法：powershell -ExecutionPolicy Bypass -File installer\build.ps1
# 需要：.NET 10 SDK（%LOCALAPPDATA%\Microsoft\dotnet）、Inno Setup 6（ISCC.exe）
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$csproj = Join-Path $root 'src\LumeSpatial.App\LumeSpatial.App.csproj'
$ver = ([xml](Get-Content $csproj -Encoding UTF8)).Project.PropertyGroup.Version | Where-Object { $_ } | Select-Object -First 1
$pub = Join-Path $root "发布\v$ver"

# 装/卸驱动脚本由 Windows PowerShell 5.1 执行：没有 BOM 会按 GBK 读中文 → 解析失败、什么都不做（v1.0.3 踩过）
foreach ($ps in Get-ChildItem (Join-Path $PSScriptRoot 'payload\*.ps1')) {
    $b = [IO.File]::ReadAllBytes($ps.FullName)
    if ($b[0] -ne 0xEF) { throw "$($ps.Name) 不是 UTF-8 带 BOM" }
    $e = $null; [void][Management.Automation.Language.Parser]::ParseFile($ps.FullName, [ref]$null, [ref]$e)
    if ($e) { throw "$($ps.Name) 语法错误：$($e[0].Message)" }
}

$dotnet = Join-Path $env:LOCALAPPDATA 'Microsoft\dotnet\dotnet.exe'
$env:DOTNET_ROOT = Split-Path $dotnet
& $dotnet publish $csproj -c Release -r win-x64 --self-contained true -o $pub -nologo -v q
if ($LASTEXITCODE) { throw "发布失败" }

# 眼镜硬件标识不进开源仓库：私有的 spatial-win\glasses.local.json（被 *.local.json 忽略）放在程序目录一起打包
$profile = Join-Path $root 'glasses.local.json'
if (Test-Path $profile) { Copy-Item $profile $pub -Force }
else { Write-Warning "没有 glasses.local.json：安装包装好后不识别眼镜，需另行放到 %APPDATA%\LumeSpatial\（格式见 glasses.profile.example.json）" }

$iscc = @("$env:LOCALAPPDATA\Programs\Inno Setup 6\ISCC.exe", "${env:ProgramFiles(x86)}\Inno Setup 6\ISCC.exe", "$env:ProgramFiles\Inno Setup 6\ISCC.exe") |
    Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $iscc) { throw "没找到 Inno Setup 6（ISCC.exe）" }
& $iscc /Qp "/DAppVersion=$ver" "/DPublishDir=$pub" (Join-Path $PSScriptRoot 'spatial.iss')
if ($LASTEXITCODE) { throw "Inno Setup 编译失败" }
$exe = Join-Path $root "发布\LumeSpatial_安装包_v$ver.exe"
Write-Host ("完成：{0}（{1:N1} MB）" -f $exe, ((Get-Item $exe).Length / 1MB))
