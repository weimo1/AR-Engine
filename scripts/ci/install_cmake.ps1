param(
    [Parameter(Mandatory = $true)]
    [string]$WorkspaceRoot,
    [string]$Version = '4.2.1',
    [string]$DownloadUrl = 'https://github.com/Kitware/CMake/releases/download/v4.2.1/cmake-4.2.1-windows-x86_64.zip',
    [string]$ExpectedSha256 = 'dfc2b2afac257555e3b9ce375b12b2883964283a366c17fec96cf4d17e4f1677',
    [string]$ToolchainFile = ''
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

if ($ToolchainFile -and (Test-Path -LiteralPath $ToolchainFile -PathType Leaf)) {
    $cfg = Get-Content -LiteralPath $ToolchainFile -Raw -Encoding utf8 | ConvertFrom-Json
    if ($cfg.downloads -and $cfg.downloads.cmake) {
        $Version = $cfg.downloads.cmake.version
        $DownloadUrl = $cfg.downloads.cmake.url
        $ExpectedSha256 = $cfg.downloads.cmake.sha256
    }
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
