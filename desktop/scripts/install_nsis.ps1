# SPDX-License-Identifier: GPL-3.0-only
$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $false

for ($attempt = 1; $attempt -le 3; $attempt++) {
    $output = choco install nsis --version=3.11.0 --yes --no-progress 2>&1
    $code = $LASTEXITCODE
    $output | ForEach-Object { "$_" }
    if ($code -eq 0) { return }
    if ($attempt -eq 3 -or ($output -join [Environment]::NewLine) -notmatch '(?<!\d)503(?!\d)|Service Unavailable') {
        throw "NSIS installation failed (Chocolatey exit $code)."
    }
    $delay = 5 * $attempt
    Write-Warning "NSIS package feed unavailable (attempt $attempt/3); retrying in $($delay)s."
    Start-Sleep -Seconds $delay
}
