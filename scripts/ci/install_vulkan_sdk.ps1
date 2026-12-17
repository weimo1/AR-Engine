param(
    [Parameter(Mandatory = $true)]
    [string]$WorkspaceRoot,
    [Parameter(Mandatory = $true)]
    [string]$ToolchainFile
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$cfg = Get-Content -LiteralPath $ToolchainFile -Raw -Encoding utf8 | ConvertFrom-Json
$download = $cfg.downloads.vulkan_sdk
$Version = $download.version
$DownloadUrl = $download.url
$ExpectedSha256 = $download.sha256
if ($Version -notmatch '^\d+(\.\d+)+$' -or $DownloadUrl -notmatch '^https://' -or $ExpectedSha256 -notmatch '^[0-9a-f]{64}$') {
    throw "Invalid pinned download in $ToolchainFile"
}

$toolDir = Join-Path $WorkspaceRoot 'build/tools/vulkan'
New-Item -ItemType Directory -Path $toolDir -Force | Out-Null
$installer = Join-Path $toolDir 'vulkan-sdk.exe'

Write-Host "Downloading pinned Vulkan SDK $Version..."
Invoke-WebRequest -Uri $DownloadUrl -OutFile $installer -TimeoutSec 300

$actualHash = (Get-FileHash -LiteralPath $installer -Algorithm SHA256).Hash
if ($actualHash -ine $ExpectedSha256) {
    throw "Pinned Vulkan SDK installer checksum mismatch: expected=$ExpectedSha256 actual=$actualHash"
}

$sdk = Join-Path $toolDir $Version
$arguments = '--root "{0}" --accept-licenses --default-answer --confirm-command install copy_only=1' -f $sdk
$process = Start-Process -FilePath $installer -ArgumentList $arguments -WindowStyle Hidden -Wait -PassThru
if ($process.ExitCode -ne 0 -or
    -not (Test-Path -LiteralPath (Join-Path $sdk 'Bin/glslc.exe') -PathType Leaf) -or
    -not (Test-Path -LiteralPath (Join-Path $sdk 'Bin/spirv-val.exe') -PathType Leaf)) {
    throw "Vulkan SDK shader tool installation failed (exit $($process.ExitCode))"
}

if ($env:GITHUB_ENV) {
    Add-Content -LiteralPath $env:GITHUB_ENV -Value "VULKAN_SDK=$sdk" -Encoding utf8
}
Write-Host "Installed pinned Vulkan SDK $Version shader tools at $sdk"
