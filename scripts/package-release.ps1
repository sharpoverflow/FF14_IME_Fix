Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$repoRoot = Split-Path -Parent $PSScriptRoot
& (Join-Path $repoRoot 'build.bat')
if ($LASTEXITCODE -ne 0) {
    throw "Release x64 build failed (exit code $LASTEXITCODE)."
}

$releaseDir = Join-Path $repoRoot 'build\Release'
$packageFiles = @(
    (Join-Path $releaseDir 'FF14IMEFix.exe')
    (Join-Path $releaseDir 'FF14IMEHook.dll')
    (Join-Path $repoRoot 'docs\V3-Setup-Guide.txt')
)
foreach ($file in $packageFiles) {
    if (-not (Test-Path -LiteralPath $file -PathType Leaf)) {
        throw "Release file missing: $file"
    }
}

$distDir = Join-Path $repoRoot 'dist'
New-Item -Path $distDir -ItemType Directory -Force | Out-Null
$zipPath = Join-Path $distDir 'FF14IMEFix-LauncherV3-win-x64.zip'
$tempZipPath = Join-Path $distDir ("FF14IMEFix-{0}.tmp.zip" -f [guid]::NewGuid())

try {
    Compress-Archive -LiteralPath $packageFiles -DestinationPath $tempZipPath -CompressionLevel Optimal
    Move-Item -LiteralPath $tempZipPath -Destination $zipPath -Force
} finally {
    if (Test-Path -LiteralPath $tempZipPath -PathType Leaf) {
        Remove-Item -LiteralPath $tempZipPath -Force
    }
}

Write-Output "Release: $zipPath"
Write-Output "SHA-256: $((Get-FileHash -LiteralPath $zipPath -Algorithm SHA256).Hash)"
