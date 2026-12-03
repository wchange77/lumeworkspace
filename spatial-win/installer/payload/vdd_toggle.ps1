# LumeSpatial 虚拟显示器开关（SYSTEM 身份，由计划任务 \LumeSpatial\VDD-On / \LumeSpatial\VDD-Off 运行）
# 用法：vdd_toggle.ps1 on|off
# 为什么：VDD 设备一直启用时，Windows 把虚拟屏当外接显示器并记住布局；一旦记成「只用外接屏」，
#        拔掉眼镜笔记本就黑屏（2026-10-12 同事电脑实测）。VDD 驱动最少保留 1 块屏（count=0 无效），
#        所以改为：LumeSpatial 不运行时禁用设备 → 系统里根本没有虚拟屏。
param([ValidateSet('on', 'off')][string]$Mode = 'off')
$log = Join-Path $PSScriptRoot 'vdd_toggle.log'
function Say($m) { "$(Get-Date -Format 'yyyy-MM-dd HH:mm:ss')  [$Mode] $m" | Out-File $log -Append -Encoding utf8 }
if ((Test-Path $log) -and (Get-Item $log).Length -gt 512KB) { Remove-Item $log -Force }

$devs = @(Get-CimInstance Win32_PnPEntity -ErrorAction SilentlyContinue | Where-Object { $_.HardwareID -contains 'Root\MttVDD' })
if ($devs.Count -eq 0) { Say '没有虚拟显示器设备'; exit 0 }
function Running($id) { (Get-PnpDevice -InstanceId $id -ErrorAction SilentlyContinue).Status -eq 'OK' }
foreach ($d in $devs) {
    $id = $d.PNPDeviceID
    if ($Mode -eq 'off') {
        $out = (& pnputil /disable-device $id) -join ' '
        Say "$id /disable-device → exit $LASTEXITCODE  $out"
        continue
    }
    # 重启后被禁用的根设备不会启动（pnputil 显示 Disconnected），/enable-device 报 1167「设备没有连接」
    # （2026-10-14 本机首次重启后实测）→ 只在 /enable-device 报错时依次换方法。
    # 不能按「是否在运行」判断再重试：VDD-Off 紧接着运行时会被这里重新启用（同日实测竞态）
    $out = (& pnputil /enable-device $id) -join ' '
    $code = $LASTEXITCODE
    Say "$id /enable-device → exit $code  $out"
    if ($code -eq 0) { continue }
    $tries = @(
        @('Enable-PnpDevice', { Enable-PnpDevice -InstanceId $id -Confirm:$false -ErrorAction Continue 2>&1 }),
        @('/scan-devices', { pnputil /scan-devices }),
        @('/restart-device', { pnputil /restart-device $id })
    )
    foreach ($t in $tries) {
        $out = (& $t[1]) -join ' '
        Start-Sleep -Milliseconds 1500
        $ok = Running $id
        Say "$id $($t[0]) → 运行=$ok  $out"
        if ($ok) { break }
    }
}
exit 0
