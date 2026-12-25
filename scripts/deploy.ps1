$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $PSScriptRoot
$BinDir = Join-Path $Root "bin"
$BuildExe = Join-Path $Root "build\computer-use-blood.exe"
$ExeName = "computer-use-blood.exe"

Set-Location $Root
if (-not (Test-Path (Join-Path $Root "build"))) { New-Item -ItemType Directory -Path (Join-Path $Root "build") | Out-Null }
if (-not (Test-Path $BinDir)) { New-Item -ItemType Directory -Path $BinDir | Out-Null }

Write-Host "[1/4] scripts\build-win.cmd..." -ForegroundColor Cyan
cmd.exe /c (Join-Path $Root "scripts\build-win.cmd")
if ($LASTEXITCODE -ne 0) { throw "build-win.cmd failed ($LASTEXITCODE)" }

Write-Host "[2/4] --doctor..." -ForegroundColor Cyan
& $BuildExe --doctor
if ($LASTEXITCODE -ne 0) { throw "--doctor failed ($LASTEXITCODE)" }

$DestExe = Join-Path $BinDir $ExeName
$NewExe = Join-Path $BinDir "computer-use-blood.new.exe"
$Ts = Get-Date -Format "yyyyMMdd-HHmmss"
$OldExe = Join-Path $BinDir "computer-use-blood.old.$Ts.exe"

Write-Host "[3/4] Atomic swap -> $DestExe" -ForegroundColor Cyan
Copy-Item -LiteralPath $BuildExe -Destination $NewExe -Force
if (Test-Path $DestExe) {
    try { Rename-Item -LiteralPath $DestExe -NewName (Split-Path $OldExe -Leaf) -Force } catch { Write-Warning $_.Exception.Message }
}
Rename-Item -LiteralPath $NewExe -NewName $ExeName -Force

Get-ChildItem -Path $BinDir -Filter "*.old.*.exe" -File -ErrorAction SilentlyContinue | ForEach-Object {
    try { Remove-Item -LiteralPath $_.FullName -Force -ErrorAction Stop } catch {}
}

$mb = [math]::Round((Get-Item $DestExe).Length / 1MB, 2)
Write-Host "[4/4] Deploy OK: $DestExe ($mb MB)" -ForegroundColor Green
