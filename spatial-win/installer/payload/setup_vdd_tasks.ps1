# 安装 LumeSpatial 虚拟显示器开关任务（管理员身份；install_driver.ps1 调用，也可单独运行）
# 用户已确认此方案（2026-10-12）：
#   \LumeSpatial\VDD-On   开启虚拟屏（LumeSpatial.exe 开扩展屏时由 Vdd.On() 用 schtasks /run 触发）
#   \LumeSpatial\VDD-Off  关闭虚拟屏（LumeSpatial 关扩展屏/退出/崩溃守护时由 Vdd.Off() 触发；另有 开机 + 任意用户登录 触发器 → 强关/断电后也会自动关掉）
# 任务名与测试版 LumeSpatial Legacy 相同（共用）；任务描述里的 "LumeSpatial Legacy" 字样沿用测试版，未改。
# 任务以 SYSTEM 运行；安全描述符允许已登录用户「运行」任务（不能修改），所以普通权限的 LumeSpatial 无需再弹 UAC。
# 任务动作固定为 vdd_toggle.ps1 on|off（只启用/禁用硬件 ID 为 Root\MttVDD 的设备），
# 脚本放在 C:\ProgramData\LumeSpatial（仅管理员/SYSTEM 可写，防止被替换成别的命令以 SYSTEM 执行）。
# -Remove：删除任务和脚本（卸载用）
param([switch]$Remove)
$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$dir = Join-Path $env:ProgramData 'LumeSpatial'
$ts = New-Object -ComObject Schedule.Service
$ts.Connect()
$root = $ts.GetFolder('\')

if ($Remove) {
    try {
        $f = $ts.GetFolder('\LumeSpatial')
        foreach ($n in 'VDD-On', 'VDD-Off') { try { $f.DeleteTask($n, 0) } catch {} }
        $root.DeleteFolder('LumeSpatial', 0)
    } catch {}
    Remove-Item -Recurse -Force $dir -ErrorAction SilentlyContinue
    Write-Host '已删除 LumeSpatial 计划任务'
    exit 0
}

New-Item -ItemType Directory -Force $dir | Out-Null
& icacls $dir /inheritance:r /grant:r '*S-1-5-32-544:(OI)(CI)F' '*S-1-5-18:(OI)(CI)F' '*S-1-5-32-545:(OI)(CI)RX' | Out-Null
Copy-Item (Join-Path $here 'vdd_toggle.ps1') $dir -Force
$toggle = Join-Path $dir 'vdd_toggle.ps1'

try { $f = $ts.GetFolder('\LumeSpatial') } catch { $f = $root.CreateFolder('LumeSpatial') }
# BA/SY 完全控制；AU（已登录用户）读取 + 执行（= 可以 schtasks /run，不能改任务）
$sddl = 'D:(A;;FA;;;BA)(A;;FA;;;SY)(A;;GRGX;;;AU)'

function RegisterToggle($name, $mode, [bool]$atBoot) {
    $td = $ts.NewTask(0)
    $td.RegistrationInfo.Description = "LumeSpatial Legacy：$mode 虚拟显示器（Virtual Display Driver）"
    $td.Principal.UserId = 'S-1-5-18'
    $td.Principal.LogonType = 5          # TASK_LOGON_SERVICE_ACCOUNT
    $td.Principal.RunLevel = 1           # TASK_RUNLEVEL_HIGHEST
    $td.Settings.AllowDemandStart = $true
    $td.Settings.DisallowStartIfOnBatteries = $false
    $td.Settings.StopIfGoingOnBatteries = $false
    $td.Settings.ExecutionTimeLimit = 'PT2M'
    $td.Settings.MultipleInstances = 0   # TASK_INSTANCES_PARALLEL（开/关连续触发不丢）
    if ($atBoot) {
        [void]$td.Triggers.Create(8)     # TASK_TRIGGER_BOOT
        [void]$td.Triggers.Create(9)     # TASK_TRIGGER_LOGON（开了「快速启动」时开机触发器可能不跑）
    }
    $a = $td.Actions.Create(0)
    $a.Path = 'powershell.exe'
    $a.Arguments = "-NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File `"$toggle`" $mode"
    [void]$f.RegisterTaskDefinition($name, $td, 6, 'SYSTEM', $null, 5, $sddl)   # 6=CREATE_OR_UPDATE
}
RegisterToggle 'VDD-On' 'on' $false
RegisterToggle 'VDD-Off' 'off' $true
Write-Host '已安装 LumeSpatial 计划任务：\LumeSpatial\VDD-On、\LumeSpatial\VDD-Off'
exit 0
