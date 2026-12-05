# LumeSpatial 正式版卸载程序调用（管理员）：只有驱动是本程序装的（有记号）才删驱动和开关任务；
# 否则（测试版装的）原样保留，免得把测试版弄坏
$ErrorActionPreference = 'Continue'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$log = Join-Path $env:ProgramData 'LumeSpatial-Setup.log'
$marker = Join-Path $env:ProgramData 'LumeSpatial-Formal-Driver.txt'
function Say($m) { "$(Get-Date -Format 'yyyy-MM-dd HH:mm:ss')  $m" | Out-File $log -Append -Encoding utf8 }

Say '==== 卸载开始'
if (-not (Test-Path $marker)) { Say '驱动不是本程序装的，保留驱动和开关任务'; exit 0 }

& (Join-Path $here 'setup_vdd_tasks.ps1') -Remove | Out-Null
Say '开关任务已删除'
foreach ($d in @(Get-CimInstance Win32_PnPEntity | Where-Object { $_.HardwareID -contains 'Root\MttVDD' })) {
    Say ("删除设备 $($d.PNPDeviceID)：" + ((& pnputil /remove-device $d.PNPDeviceID) -join ' '))
}
$cur = $null
foreach ($line in (& pnputil /enum-drivers)) {
    if ($line -match '^\s*(Published Name|发布名称)\s*[:：]\s*(oem\d+\.inf)') { $cur = $Matches[2] }
    elseif ($line -match '^\s*(Original Name|原始名称)\s*[:：]\s*mttvdd\.inf' -and $cur) {
        Say ("删除驱动包 ${cur}：" + ((& pnputil /delete-driver $cur /uninstall /force) -join ' '))
    }
}
Remove-Item -Recurse -Force 'C:\VirtualDisplayDriver' -ErrorAction SilentlyContinue
Remove-Item -Force $marker -ErrorAction SilentlyContinue
$left = @(Get-CimInstance Win32_PnPEntity | Where-Object { $_.HardwareID -contains 'Root\MttVDD' })
if ($left.Count) { Say "警告：还有 $($left.Count) 个虚拟显示器设备没删掉"; exit 20 }
Say '虚拟显示器已删除'
exit 0
