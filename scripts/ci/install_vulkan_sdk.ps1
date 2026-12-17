param(
    [Parameter(Mandatory = $true)]
    [string]$WorkspaceRoot,
    [string]$Version = '1.4.363.0',
    [string]$DownloadUrl = 'https://vulkan.lunarg.com/sdk/download/1.4.363.0/windows/vulkan_sdk.exe',
    [string]$ExpectedSha256 = '94A82D378F7A5E3E54C9DB7D2FB7016AF136E14AC0A18DBF0F2F67A36352D141',
    [string]$ToolchainFile = ''
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

if ($ToolchainFile -and (Test-Path -LiteralPath $ToolchainFile -PathType Leaf)) {
    $cfg = Get-Content -LiteralPath $ToolchainFile -Raw -Encoding utf8 | ConvertFrom-Json
    if ($cfg.downloads -and $cfg.downloads.vulkan_sdk) {
        $Version = $cfg.downloads.vulkan_sdk.version
        $DownloadUrl = $cfg.downloads.vulkan_sdk.url
        $ExpectedSha256 = $cfg.downloads.vulkan_sdk.sha256
    }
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
