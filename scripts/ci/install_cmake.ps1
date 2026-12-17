param(
    [Parameter(Mandatory = $true)]
    [string]$WorkspaceRoot,
    [Parameter(Mandatory = $true)]
    [string]$ToolchainFile
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$cfg = Get-Content -LiteralPath $ToolchainFile -Raw -Encoding utf8 | ConvertFrom-Json
$download = $cfg.downloads.cmake
$Version = $download.version
$DownloadUrl = $download.url
$ExpectedSha256 = $download.sha256
if ($Version -notmatch '^\d+(\.\d+)+$' -or $DownloadUrl -notmatch '^https://' -or $ExpectedSha256 -notmatch '^[0-9a-f]{64}$') {
    throw "Invalid pinned download in $ToolchainFile"
}

$toolDir = Join-Path $WorkspaceRoot 'build/tools/cmake'
New-Item -ItemType Directory -Path $toolDir -Force | Out-Null
$archive = Join-Path $toolDir "cmake-$Version-windows-x86_64.zip"

Write-Host "Downloading pinned CMake $Version..."
Invoke-WebRequest -Uri $DownloadUrl -OutFile $archive -TimeoutSec 300

$actualHash = (Get-FileHash -LiteralPath $archive -Algorithm SHA256).Hash
if ($actualHash -ine $ExpectedSha256) {
    throw "Pinned CMake archive checksum mismatch: expected=$ExpectedSha256 actual=$actualHash"
}

Expand-Archive -LiteralPath $archive -DestinationPath $toolDir -Force
$cmakeBin = Join-Path $toolDir "cmake-$Version-windows-x86_64/bin"
if (-not (Test-Path -LiteralPath (Join-Path $cmakeBin 'cmake.exe') -PathType Leaf)) {
    throw "Pinned CMake archive did not contain cmake.exe under $cmakeBin"
}

if ($env:GITHUB_PATH) {
    Add-Content -LiteralPath $env:GITHUB_PATH -Value $cmakeBin -Encoding utf8
}
Write-Host "Installed pinned CMake $Version at $cmakeBin"
