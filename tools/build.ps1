# Configure and build inside the VS developer shell (clang-cl + Ninja from the VS install).
#   tools\build.ps1 [-Config Debug|Release] [-Jobs N] [-Target shsm_game] [-Tools folder] [-Disc R5WEA4]
# -Tools: the folder tools\toolchain.ps1 filled, instead of Visual Studio.
# -Disc: the game of a second disc beside the first, for development: from generated_<disc>\ into build\<config>-<disc>\.
param(
  [ValidateSet('Debug', 'Release', 'Trace')][string]$Config = 'Debug',
  [int]$Jobs = 6,
  [string]$Target = '',
  [string]$Tools = '',
  [ValidatePattern('^\w*$')][string]$Disc = ''
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
. (Join-Path $PSScriptRoot 'toolchain.ps1')
if ($Tools) {
  $Tools = (Resolve-Path -LiteralPath $Tools).ProviderPath
  Enter-Toolchain $Tools
} else {
  $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
  $vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
  if (-not $vs) { throw 'Visual Studio with the C++ tools not found.' }
  $clang = (Get-Command clang-cl -ErrorAction SilentlyContinue).Source
  if (-not $clang -or (Get-ClangMajor $clang) -lt $OldestClang) {
    Import-Module (Join-Path $vs 'Common7\Tools\Microsoft.VisualStudio.DevShell.dll')
    Enter-VsDevShell -VsInstallPath $vs -SkipAutomaticLocation -DevCmdArguments '-arch=x64 -host_arch=x64' | Out-Null
    $env:PATH = "$vs\VC\Tools\Llvm\x64\bin;$env:PATH"  # before an older clang of another program (issue 9)
  }
  # Its own CMake before any other on the PATH: one without cmcldeps.exe cannot compile the icons (RC1107, issue 11).
  $vsCMake = "$vs\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin"
  if ((Test-Path -LiteralPath "$vsCMake\cmake.exe") -and (Test-Path -LiteralPath "$vsCMake\cmcldeps.exe")) { $env:PATH = "$vsCMake;$env:PATH" }
  $clang = (Get-Command clang-cl -ErrorAction SilentlyContinue).Source
  if (-not $clang) { throw 'clang-cl not found: Visual Studio needs its C++ Clang tools.' }
  $major = Get-ClangMajor $clang
  if ($major -lt $OldestClang) { throw "$clang is version $major; the game needs clang $OldestClang or newer (issue 9)." }
}
# For glslangValidator, which only a checkout needs: a release holds the shaders compiled. The Vulkan SDK's installer sets
# VULKAN_SDK machine-wide; shells started before the install lack it.
if (-not $env:VULKAN_SDK) { $env:VULKAN_SDK = [Environment]::GetEnvironmentVariable('VULKAN_SDK', 'Machine') }
$preset = $Config.ToLower()
$out = if ($Disc) { "build\$preset-$Disc" } else { "build\$preset" }
Push-Location $root
try {
  # Builds run below normal priority so they never starve a running game or the desktop.
  [System.Diagnostics.Process]::GetCurrentProcess().PriorityClass = 'BelowNormal'
  # CMake keeps the paths of the compiler it was first given: another one starts a new cache.
  $cache = "$out\CMakeCache.txt"
  $compiler = (Get-Command clang-cl).Source.Replace('\', '/')
  $files = @(Get-ChildItem "$out\CMakeFiles\*\CMakeCXXCompiler.cmake" -ErrorAction SilentlyContinue)
  if ((Test-Path $cache) -and -not ($files | Select-String -SimpleMatch "set(CMAKE_CXX_COMPILER `"$compiler`")")) {
    Remove-Item $cache
    $files | ForEach-Object { Remove-Item -LiteralPath $_.DirectoryName -Recurse -Force }
  }
  $own = if ($Disc) { '-B', $out, "-DSHSM_GENERATED_DIR=$($root.Replace('\', '/'))/generated_$Disc" } else { @() }
  "CMake: $((Get-Command cmake).Source)"  # for setup.log
  cmake --preset $preset @own
  if ($LASTEXITCODE) { throw "configure failed ($LASTEXITCODE)" }
  $buildArgs = @('--build', $out, '--parallel', $Jobs)
  if ($Target) { $buildArgs += @('--target', $Target) }
  cmake @buildArgs
  if ($LASTEXITCODE) { throw "build failed ($LASTEXITCODE)" }
} finally { Pop-Location }
