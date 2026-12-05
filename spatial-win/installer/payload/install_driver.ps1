# LumeSpatial 正式版安装程序调用（管理员）：装虚拟显示器驱动 + 开关任务
# 驱动：VirtualDrivers VDD 25.7.23（SignPath Foundation 签名，MIT），硬件 ID Root\MttVDD；配置 C:\VirtualDisplayDriver\vdd_settings.xml
# 做法沿用测试版 install_driver.ps1。区别：本程序新装的驱动会留一个记号，卸载时只删自己装的（测试版也在用同一个驱动）
$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$spatialDir = Join-Path $env:ProgramData 'LumeSpatial'
New-Item -ItemType Directory -Force $spatialDir | Out-Null
$log = Join-Path $env:ProgramData 'LumeSpatial-Setup.log'
$marker = Join-Path $env:ProgramData 'LumeSpatial-Formal-Driver.txt'
function Say($m) { "$(Get-Date -Format 'yyyy-MM-dd HH:mm:ss')  $m" | Out-File $log -Append -Encoding utf8 }

try {
    Say '==== 驱动/任务安装开始'
    $needRestart = $false
    $installed = [bool](Get-CimInstance Win32_PnPEntity | Where-Object { $_.HardwareID -contains 'Root\MttVDD' })
    if (-not $installed) {
        $cfgDir = 'C:\VirtualDisplayDriver'
        New-Item -ItemType Directory -Force $cfgDir | Out-Null
        $xml = Join-Path $cfgDir 'vdd_settings.xml'
        $xmlExisted = Test-Path $xml
        if ($xmlExisted) { Copy-Item $xml "$xml.bak_before_spatial" -Force; Say '已有 vdd_settings.xml，已备份' }
        Copy-Item (Join-Path $here 'vdd\vdd_settings.xml') $xml -Force          # 2 块屏，1920×1080@60
        & icacls $cfgDir /grant '*S-1-5-11:(OI)(CI)M' | Out-Null                    # 普通权限的 LumeSpatial 要能改屏数
        . (Join-Path $here 'vdd_devnode.ps1')
        try {
            $rc = Install-RootDevice (Join-Path $here 'vdd\driver\MttVDD.inf') 'Root\MttVDD'
            if ($rc -eq 1) { $needRestart = $true }
            Say "建设备 + 装驱动：成功$(if ($needRestart) { '（需要重启）' })"
            Set-Content $marker "LumeSpatial 正式版 $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss') 安装了虚拟显示器驱动" -Encoding utf8
        } catch {
            Say "建设备 + 装驱动失败：$($_.Exception.Message)"
            # 恢复配置文件原状，不留下"看起来装好了"的痕迹
            if ($xmlExisted) { Copy-Item "$xml.bak_before_spatial" $xml -Force } else { Remove-Item $xml -Force -ErrorAction SilentlyContinue }
            exit 10
        }
    } else {
        Say '驱动已安装（可能是测试版装的），跳过'
    }
    & (Join-Path $here 'setup_vdd_tasks.ps1') | Out-Null
    Say '开关任务已安装'
    & (Join-Path $spatialDir 'vdd_toggle.ps1') off
    Say '虚拟屏已关闭（只在 LumeSpatial 运行时开启）'
    if ($needRestart) { exit 3010 }
    exit 0
} catch {
    Say "出错：$($_.Exception.Message)"
    exit 11
}
