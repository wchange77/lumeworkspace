# SPDX-License-Identifier: GPL-3.0-only
param(
    [Parameter(Mandatory = $true)]
    [string]$Installer
)

$ErrorActionPreference = 'Stop'

function Get-DisplayTopologyFingerprint {
    $pnp = @(Get-PnpDevice -Class Display -PresentOnly -ErrorAction SilentlyContinue |
        Sort-Object InstanceId |
        ForEach-Object { "$($_.InstanceId)|$($_.Status)" })
    $vc = @(Get-CimInstance Win32_VideoController -ErrorAction SilentlyContinue |
        Sort-Object DeviceID |
        ForEach-Object { "$($_.DeviceID)|$($_.CurrentHorizontalResolution)x$($_.CurrentVerticalResolution)@$($_.CurrentRefreshRate)" })
    return (($pnp -join ';') + '||' + ($vc -join ';'))
}
$brand = Get-Content -LiteralPath (Join-Path $PSScriptRoot '..\branding.json') -Raw | ConvertFrom-Json
$serviceName = $brand.windows_service_name
$existing = Get-Service -Name $serviceName -ErrorAction SilentlyContinue
if ($existing) {
    throw "The install smoke test needs a clean Windows login with no existing $serviceName."
}

$installerPath = (Resolve-Path -LiteralPath $Installer).Path
$setup = Start-Process -FilePath $installerPath -ArgumentList '/S' -WindowStyle Hidden -Wait -PassThru
if ($setup.ExitCode -ne 0) {
    throw "Setup exited with code $($setup.ExitCode)."
}

$service = Get-Service -Name $serviceName
if ($service.StartType -ne 'Automatic') {
    throw "$serviceName was registered without automatic startup."
}
$service.WaitForStatus('Running', [TimeSpan]::FromSeconds(20))
$unattendedPath = "HKLM:\Software\$($brand.product_name)\Unattended"
$unattended = Get-ItemPropertyValue -LiteralPath $unattendedPath -Name Enabled -ErrorAction SilentlyContinue
if ($unattended -eq 1) {
    throw 'A clean install unexpectedly enabled unattended sharing.'
}

$installDir = Join-Path $env:ProgramFiles $brand.product_name
$application = Join-Path $installDir ($brand.cli_prefix + '.exe')
$serviceApplication = Join-Path $installDir ($brand.cli_prefix + '_service.exe')
if (!(Test-Path -LiteralPath $serviceApplication -PathType Leaf)) {
    throw "The installed service executable is missing."
}

& $application --version
if ($LASTEXITCODE -ne 0) {
    exit $LASTEXITCODE
}

# Read-only --doctor --json check must succeed without mutating display topology.
$beforeTopology = Get-DisplayTopologyFingerprint
$doctorRaw = (& $application --doctor --json | Out-String).Trim()
$doctorExit = $LASTEXITCODE
if ([string]::IsNullOrWhiteSpace($doctorRaw)) {
    throw 'Read-only --doctor --json returned empty output.'
}
$doctor = $doctorRaw | ConvertFrom-Json
if ($null -eq $doctor.platform -or $null -eq $doctor.ok -or $null -eq $doctor.summary -or
    $null -eq $doctor.facts -or $null -eq $doctor.checks) {
    throw 'Read-only --doctor --json payload is missing required top-level fields.'
}
if ($doctorExit -ne 0 -or -not $doctor.ok) {
    throw "Read-only --doctor --json failed (exit=$doctorExit, fail=$($doctor.summary.fail))."
}
$afterTopology = Get-DisplayTopologyFingerprint
if ($afterTopology -ne $beforeTopology) {
    throw "Read-only --doctor --json altered display topology ($beforeTopology -> $afterTopology)."
}

Write-Output "$serviceName is installed, configured for boot and running."
