# SPDX-License-Identifier: GPL-3.0-only
$ErrorActionPreference = 'Stop'

function Fail-Usage {
    throw 'Usage: hub/scripts/build-targets.ps1 [--version VER] [output-directory]'
}

$out = $null
$version = $null
for ($i = 0; $i -lt $args.Count; $i++) {
    $arg = $args[$i]
    if ($arg -in @('--version', '-Version')) {
        $i++
        if ($version -or $i -ge $args.Count -or $args[$i] -cnotmatch '\A[a-zA-Z0-9][a-zA-Z0-9._+-]*\z') {
            Fail-Usage
        }
        $version = $args[$i]
    } elseif ($out -or !$arg -or $arg.StartsWith('-')) {
        Fail-Usage
    } else {
        $out = $arg
    }
}

if (!$out) {
    $out = Join-Path $PSScriptRoot '../dist'
}
New-Item -ItemType Directory -Path $out -Force | Out-Null
$out = (Resolve-Path -LiteralPath $out).ProviderPath

$buildFlags = @('-mod=readonly', '-trimpath', '-buildvcs=false')
if ($version) {
    $buildFlags += @('-ldflags', "-X main.version=$version")
}

$oldCGO = $env:CGO_ENABLED
$oldOS = $env:GOOS
$oldArch = $env:GOARCH
Push-Location -LiteralPath (Join-Path $PSScriptRoot '..')
try {
    $env:CGO_ENABLED = '0'
    $sums = foreach ($target in 'darwin/amd64', 'darwin/arm64', 'linux/amd64', 'linux/arm64', 'windows/amd64') {
        $env:GOOS, $env:GOARCH = $target.Split('/')
        $binary = "lumehub-$($env:GOOS)-$($env:GOARCH)"
        if ($env:GOOS -eq 'windows') {
            $binary += '.exe'
        }
        $path = Join-Path $out $binary
        & go build @buildFlags -o $path ./cmd/lumehub
        if ($LASTEXITCODE -ne 0) {
            throw "go build failed for $target (exit $LASTEXITCODE)"
        }
        Write-Host "Built $path"
        $hash = (Get-FileHash -Algorithm SHA256 -LiteralPath $path).Hash.ToLowerInvariant()
        "$hash  $binary"
    }
    [IO.File]::WriteAllText((Join-Path $out 'SHA256SUMS.txt'), (($sums -join "`n") + "`n"), [Text.Encoding]::ASCII)
} finally {
    Pop-Location
    $env:CGO_ENABLED = $oldCGO
    $env:GOOS = $oldOS
    $env:GOARCH = $oldArch
}
