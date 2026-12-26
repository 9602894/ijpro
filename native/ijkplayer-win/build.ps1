# build.ps1 - build ijkplayer-win.exe and stage it into resources/ijkplayer/
# ASCII only on purpose: PowerShell 5.1 reads .ps1 as ANSI and mangles CJK.
#
# Usage:
#   powershell -ExecutionPolicy Bypass -File native\ijkplayer-win\build.ps1
#   powershell -ExecutionPolicy Bypass -File native\ijkplayer-win\build.ps1 -OutputDir dist\ijkplayer
# Requires: CMake >= 3.20 and Visual Studio 2022 (C++ workload) on PATH.
# Idempotent and non-interactive (no prompts, no admin): safe for local
# Windows and for GitHub Actions windows-latest runners.
param([string]$OutputDir = '')

$ErrorActionPreference = 'Stop'
$Here = Split-Path -Parent $MyInvocation.MyCommand.Path
$RepoRoot = Resolve-Path (Join-Path $Here '..\..')
$ThirdParty = Join-Path $Here 'third_party'
$BuildDir = Join-Path $Here 'build'
if ($OutputDir) {
  $StageDir = $OutputDir
  if (-not [System.IO.Path]::IsPathRooted($StageDir)) {
    $StageDir = Join-Path (Get-Location) $StageDir
  }
} else {
  $StageDir = Join-Path $RepoRoot 'resources\ijkplayer'
}
$ProgressPreference = 'SilentlyContinue'
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12

# Pinned dependency packages:
#   FFmpeg: BtbN win64 GPL shared build (headers + import libs + DLLs).
#           "latest" tracks FFmpeg master; the code needs FFmpeg >= 7 APIs
#           (swr_alloc_set_opts2, av_image_copy return value).
#   SDL2:   official VC development package.
$FfmpegUrl = 'https://github.com/BtbN/FFmpeg-Builds/releases/download/latest/ffmpeg-master-latest-win64-gpl-shared.zip'
$SdlVersion = '2.30.9'
$SdlUrl = "https://github.com/libsdl-org/SDL/releases/download/release-$SdlVersion/SDL2-devel-$SdlVersion-VC.zip"

function Fail($msg) { Write-Host "ERROR: $msg" -ForegroundColor Red; exit 1 }

if (-not (Get-Command cmake -ErrorAction SilentlyContinue)) {
  Fail 'cmake not found on PATH. Install CMake >= 3.20 first.'
}

New-Item -ItemType Directory -Force -Path $ThirdParty | Out-Null

function Get-Package($name, $url, $marker) {
  $dest = Join-Path $ThirdParty $name
  if (Test-Path (Join-Path $dest $marker)) {
    Write-Host "[$name] already present, skipping download"
    return $dest
  }
  $zip = Join-Path $ThirdParty "$name.zip"
  Write-Host "[$name] downloading $url"
  try {
    Invoke-WebRequest -Uri $url -OutFile $zip -UseBasicParsing
  } catch {
    Fail "download failed for $name : $($_.Exception.Message)"
  }
  $extract = Join-Path $ThirdParty "$name-extract"
  if (Test-Path $extract) { Remove-Item -Recurse -Force $extract }
  Expand-Archive -Path $zip -DestinationPath $extract -Force
  # The zip contains a single top-level folder; flatten it into $dest.
  $top = Get-ChildItem $extract | Where-Object { $_.PSIsContainer } | Select-Object -First 1
  if (-not $top) { Fail "unexpected zip layout for $name" }
  if (Test-Path $dest) { Remove-Item -Recurse -Force $dest }
  Move-Item $top.FullName $dest
  Remove-Item -Recurse -Force $extract
  if (-not (Test-Path (Join-Path $dest $marker))) {
    Fail "$name package is missing $marker after extraction"
  }
  return $dest
}

$FfmpegDir = Get-Package 'ffmpeg' $FfmpegUrl 'include\libavformat\avformat.h'
$SdlDir = Get-Package 'sdl2' $SdlUrl 'include\SDL.h'

Write-Host '[cmake] configuring'
& cmake -S $Here -B $BuildDir -A x64 "-DFFMPEG_DIR=$FfmpegDir" "-DSDL2_DIR=$SdlDir"
if ($LASTEXITCODE -ne 0) { Fail 'cmake configure failed (is Visual Studio 2022 C++ installed?)' }

Write-Host '[cmake] building Release'
& cmake --build $BuildDir --config Release
if ($LASTEXITCODE -ne 0) { Fail 'cmake build failed' }

$Exe = Join-Path $BuildDir 'Release\ijkplayer-win.exe'
if (-not (Test-Path $Exe)) { $Exe = Join-Path $BuildDir 'ijkplayer-win.exe' }
if (-not (Test-Path $Exe)) { Fail 'ijkplayer-win.exe not found after build' }

New-Item -ItemType Directory -Force -Path $StageDir | Out-Null
Copy-Item $Exe $StageDir -Force
# Runtime DLLs next to the exe: FFmpeg shared libs + SDL2.
$FfmpegBin = Join-Path $FfmpegDir 'bin'
Get-ChildItem $FfmpegBin -Filter '*.dll' | ForEach-Object {
  Copy-Item $_.FullName $StageDir -Force
}
Copy-Item (Join-Path $SdlDir 'lib\x64\SDL2.dll') $StageDir -Force

Write-Host "OK: staged to $StageDir"
Get-ChildItem $StageDir | ForEach-Object { Write-Host "  $($_.Name)" }
