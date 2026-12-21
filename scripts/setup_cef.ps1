# Downloads and extracts the CEF 156 Windows x64 binary distribution used by
# this project into third_party/. Requires Windows' built-in tar.exe.
$ErrorActionPreference = 'Stop'

$root = Split-Path -Parent $PSScriptRoot
$tp = Join-Path $root 'third_party'
$name = 'cef_binary_156.0.35+gee5e2fa+chromium-156.0.8078.149_windows64'
$dir = Join-Path $tp $name

if (Test-Path -LiteralPath $dir) {
  Write-Host "CEF already present: $dir"
  exit 0
}

New-Item -ItemType Directory -Force -Path $tp | Out-Null
$archive = Join-Path $tp 'cef.tar.xz'
if (-not (Test-Path -LiteralPath $archive)) {
  $url = 'https://cef-builds.spotifycdn.com/cef_binary_156.0.35%2Bgee5e2fa%2Bchromium-156.0.8078.149_windows64.tar.xz'
  Write-Host "Downloading CEF 156 (~290 MB)..."
  Invoke-WebRequest -Uri $url -OutFile $archive
}

Write-Host "Extracting CEF..."
& tar.exe -xf $archive -C $tp
if ($LASTEXITCODE -ne 0) { throw "tar extraction failed ($LASTEXITCODE)" }

if (-not (Test-Path -LiteralPath $dir)) {
  throw "Extraction finished but expected folder was not found: $dir"
}
Write-Host "CEF ready: $dir"