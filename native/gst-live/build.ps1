$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$tp = Join-Path $root 'third_party'
New-Item -ItemType Directory -Force $tp | Out-Null
$ver = '1.24.12'
foreach ($kind in @('runtime','devel')) {
  $msi = Join-Path $tp "gstreamer-$kind.msi"
  if (-not (Test-Path $msi)) {
    $name = if ($kind -eq 'runtime') { "gstreamer-1.0-msvc-x86_64-$ver.msi" } else { "gstreamer-1.0-devel-msvc-x86_64-$ver.msi" }
    $url = "https://gstreamer.freedesktop.org/data/pkg/windows/$ver/msvc/$name"
    Write-Host "downloading $url"
    Invoke-WebRequest $url -OutFile $msi
  }
  $out = Join-Path $tp $kind
  if (-not (Test-Path $out)) {
    Start-Process msiexec -ArgumentList "/a `"$msi`" /qn TARGETDIR=`"$out`"" -Wait
  }
}
$gst = Get-ChildItem (Join-Path $tp 'devel') -Recurse -Directory -Filter 'gstreamer-1.0' |
  Where-Object { $_.FullName -match 'include' } | Select-Object -First 1
$env:GST_DIR = Split-Path (Split-Path $gst.FullName)
Write-Host "GST_DIR=$env:GST_DIR"
$build = Join-Path $root 'build'
cmake -S $root -B $build -A x64 | Out-Host
if ($LASTEXITCODE -ne 0) { throw "cmake configure failed" }
cmake --build $build --config Release | Out-Host
if ($LASTEXITCODE -ne 0) { throw "cmake build failed" }
$dest = Join-Path (Split-Path (Split-Path $root)) 'resources\gstlive'
New-Item -ItemType Directory -Force $dest | Out-Null
Copy-Item (Join-Path $build 'Release\gst-live.exe') $dest -Force
$rt = Get-ChildItem (Join-Path $tp 'runtime') -Recurse -Directory -Filter 'bin' | Select-Object -First 1
$rtRoot = Split-Path $rt.FullName
Copy-Item (Join-Path $rtRoot 'bin\*.dll') $dest -Force
Copy-Item (Join-Path $rtRoot 'lib') (Join-Path $dest 'lib') -Recurse -Force
Copy-Item (Join-Path $rtRoot 'libexec') (Join-Path $dest 'libexec') -Recurse -Force -ErrorAction SilentlyContinue
Write-Host "staged gst-live -> $dest"
