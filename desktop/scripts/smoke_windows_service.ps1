param(
    [Parameter(Mandatory = $true)]
    [string]$Installer
)

$ErrorActionPreference = 'Stop'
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
Write-Output "$serviceName is installed, configured for boot and running."
