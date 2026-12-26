$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$tp = Join-Path $root 'third_party'
New-Item -ItemType Directory -Force $tp | Out-Null
$vlcDir = Join-Path $tp 'vlc-3.0.21'
if (-not (Test-Path (Join-Path $vlcDir 'libvlc.dll'))) {
  $seven = Join-Path $tp '7zr.exe'
  if (-not (Test-Path $seven)) { Invoke-WebRequest 'https://www.7-zip.org/a/7zr.exe' -OutFile $seven }
  $archive = Join-Path $tp 'vlc.7z'
  Invoke-WebRequest 'https://download.videolan.org/pub/videolan/vlc/3.0.21/win64/vlc-3.0.21-win64.7z' -OutFile $archive
  if ((Get-Item $archive).Length -lt 10MB) { throw "vlc archive download failed, size=$((Get-Item $archive).Length)" }
  & $seven x $archive "-o$tp" -y | Out-Null
}
$env:VLC_DIR = $vlcDir
$build = Join-Path $root 'build'
cmake -S $root -B $build -A x64 | Out-Null
cmake --build $build --config Release
if ($LASTEXITCODE -ne 0) { throw "cmake build failed" }
$out = Join-Path (Split-Path -Parent (Split-Path -Parent $root)) 'resources\vlcplayer'
New-Item -ItemType Directory -Force $out | Out-Null
Copy-Item (Join-Path $build 'Release\vlc-win.exe') $out -Force
Copy-Item (Join-Path $vlcDir 'libvlc.dll') $out -Force
Copy-Item (Join-Path $vlcDir 'libvlccore.dll') $out -Force
Copy-Item (Join-Path $vlcDir 'plugins') $out -Recurse -Force
Write-Host "vlc-win staged to $out"
