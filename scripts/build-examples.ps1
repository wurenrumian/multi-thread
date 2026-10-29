param(
  [string]$BuildDir = "build",
  [switch]$Run,
  [switch]$Clean
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$build = Join-Path $root $BuildDir

$clang = Get-Command clang++ -ErrorAction SilentlyContinue
if (-not $clang) {
  throw "clang++ not found. Add C:\msys64\clang64\bin to PATH."
}
$clangDir = Split-Path -Parent $clang.Source
if ($env:PATH -notlike "*$clangDir*") {
  $env:PATH = "$clangDir;$env:PATH"
}

$ninja = Get-Command ninja -ErrorAction SilentlyContinue
if (-not $ninja) {
  throw "ninja not found. Install mingw-w64-clang-x86_64-ninja."
}

if ($Clean -and (Test-Path $build)) {
  Remove-Item -Recurse -Force $build
}

Write-Host "clang++ : $(& clang++ --version | Select-Object -First 1)"
Write-Host "cmake   : $(& cmake --version | Select-Object -First 1)"
Write-Host "ninja   : $(& ninja --version)"
Write-Host "build   : $build`n"

cmake -S (Join-Path $root "examples") -B $build `
  -G Ninja `
  -DCMAKE_BUILD_TYPE=Release `
  -DCMAKE_CXX_COMPILER=clang++ `
  -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
if ($LASTEXITCODE -ne 0) { throw "cmake configure failed" }

cmake --build $build
if ($LASTEXITCODE -ne 0) { throw "build failed" }

if ($Run) {
  ctest --test-dir $build --output-on-failure
  if ($LASTEXITCODE -ne 0) { throw "tests failed" }
}

Write-Host "`nOK"
