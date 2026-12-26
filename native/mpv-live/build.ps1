$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$build = Join-Path $root 'build'
cmake -S $root -B $build -A x64 | Out-Host
if ($LASTEXITCODE -ne 0) { throw "cmake configure failed" }
cmake --build $build --config Release | Out-Host
if ($LASTEXITCODE -ne 0) { throw "cmake build failed" }
$dest = Join-Path (Split-Path (Split-Path $root)) 'resources\mpvlive'
New-Item -ItemType Directory -Force $dest | Out-Null
Copy-Item (Join-Path $build 'Release\mpv-live.exe') $dest -Force
Write-Host "staged mpv-live.exe -> $dest"
