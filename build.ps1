param(
  [ValidateSet("Debug", "Release")][string]$Config = "Release",
  [switch]$Clean,
  [switch]$RunTests
)
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $MyInvocation.MyCommand.Path

if (-not (Get-Command cmake.exe -ErrorAction SilentlyContinue)) {
  throw "未找到 cmake.exe。请安装 Visual Studio 2022（含 C++ 桌面开发工作负载）或独立 CMake 3.25+。"
}
if (-not (Get-Command cl.exe -ErrorAction SilentlyContinue)) {
  Write-Host "提示：当前 shell 没有 MSVC 环境变量，CMake 会自动定位 VS2022 工具链。" -ForegroundColor Yellow
}

if ($Clean -and (Test-Path "$root\build")) {
  Remove-Item -Recurse -Force "$root\build"
}

Write-Host "== configure ==" -ForegroundColor Cyan
# 不指定 -G：让 CMake 选本机已装的 Visual Studio（2022 / 2026 都可以）。
cmake -S $root -B "$root\build" -A x64

Write-Host "== build ($Config) ==" -ForegroundColor Cyan
cmake --build "$root\build" --config $Config --parallel

$bin = Join-Path $root "build\bin"
Write-Host "== done: $bin" -ForegroundColor Green
Get-ChildItem $bin -Filter *.exe | ForEach-Object { Write-Host ("  {0}  {1:N0} KB" -f $_.Name, ($_.Length / 1KB)) }

if ($RunTests) {
  $tests = Join-Path $bin "tw_tests.exe"
  if (Test-Path $tests) {
    & $tests
    if ($LASTEXITCODE -ne 0) { throw "测试失败（exit $LASTEXITCODE）" }
  } else {
    Write-Host "未找到 tw_tests.exe（-DTW_BUILD_TESTS=OFF？）" -ForegroundColor Yellow
  }
}
