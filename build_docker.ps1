# One-click Windows build script using Docker Desktop
# Produces .\out\lswtcs.vpk and .\out\eboot.bin

$ErrorActionPreference = "Stop"

if (-not (Get-Command docker -ErrorAction SilentlyContinue)) {
    Write-Host "ERROR: Docker is not installed or not in PATH." -ForegroundColor Red
    Write-Host "Install Docker Desktop (https://www.docker.com/products/docker-desktop/) OR push this repo to GitHub to build automatically via GitHub Actions, OR run 'wsl --install' and use ./build_wsl.sh." -ForegroundColor Yellow
    exit 1
}

$RepoRoot = Split-Path -Parent $MyInvocation.MyCommand.Path
Write-Host "=== Building Docker image (vitasdk-softfp + patched vitaGL) ===" -ForegroundColor Cyan
docker build -t lswtcs-vita-builder "$RepoRoot"

Write-Host "=== Compiling lswtcs.vpk ===" -ForegroundColor Cyan
docker run --rm -v "${RepoRoot}:/src" lswtcs-vita-builder

Write-Host "=== Done! Output files in .\out\ ===" -ForegroundColor Green
Get-ChildItem "$RepoRoot\out" | Select-Object Name, Length | Format-Table -AutoSize
