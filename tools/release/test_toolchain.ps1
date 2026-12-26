<#
Tries the set-up of a release the way a PC without Visual Studio and Vulkan SDK does it: unpacks the zip, lets the set-up
download the compiler, builds the game, and checks that the build used no file from outside.

  tools\release\test_toolchain.ps1 [-Work folder] [-List file] [-Image file]

It downloads about 130 MB from Microsoft: run it only when you accept the licences named in docs/PACKAGING.md. With -Image the
set-up starts from that disc image and also downloads Dolphin's disc tool (20 MB). Without it the game files come from
gamedata\extracted of this checkout, through a junction. -List: another tools\toolchain.txt, to test with a server
of your own. The folder is left for a look; remove the junction <Work>\gamedata\extracted\DATA before you delete it.
#>
param([string]$Work = '', [string]$List = '', [string]$Image = '')
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$version = (Get-Content -LiteralPath "$root\VERSION" -TotalCount 1).Trim()
$name = "ShatteredMemories-$version-Windows-x64"
$disc = "$root\gamedata\extracted\DATA"
if (-not $Image -and -not (Test-Path -LiteralPath "$disc\sys\main.dol")) { throw "$disc is missing" }
if (-not $Work) { $Work = "$root\out\try-$version-$(Get-Date -Format yyyyMMddHHmmss)" }
if (Test-Path -LiteralPath $Work) { throw "$Work exists already" }
Add-Type -AssemblyName System.IO.Compression.FileSystem
[IO.Compression.ZipFile]::ExtractToDirectory("$root\out\$name.zip", $Work)
$dir = Join-Path $Work $name
if ($List) { Copy-Item -LiteralPath $List -Destination "$dir\tools\toolchain.txt" }
if (-not $Image) {
    New-Item -ItemType Directory -Force "$dir\gamedata\extracted" | Out-Null
    New-Item -ItemType Junction -Path "$dir\gamedata\extracted\DATA" -Target $disc | Out-Null
    Set-Content -LiteralPath "$dir\gamedata\extracted\complete.txt" -Value 'test' -Encoding ascii
}

function Invoke-Prepare([string[]]$Options) {
    $i = New-Object Diagnostics.ProcessStartInfo "$dir\ShatteredMemories.exe", (@('--prepare') + $Options -join ' ')
    $i.UseShellExecute = $false
    $i.RedirectStandardOutput = $true
    foreach ($v in 'DOLPHIN_TOOL', 'VULKAN_SDK', 'VK_SDK_PATH', 'INCLUDE', 'LIB', 'VCINSTALLDIR', 'VCToolsInstallDir', 'VSINSTALLDIR') { $i.EnvironmentVariables.Remove($v) }
    $i.EnvironmentVariables['PATH'] = "$env:SystemRoot\System32;$env:SystemRoot;$env:SystemRoot\System32\WindowsPowerShell\v1.0"
    $i.EnvironmentVariables['SHSM_TOOLCHAIN'] = 'download'
    $p = [Diagnostics.Process]::Start($i)
    $text = $p.StandardOutput.ReadToEnd()
    $p.WaitForExit()
    [pscustomobject]@{ code = $p.ExitCode; lines = $text.Trim() -split "`r?`n" }
}
$failed = @()
$from = @()
if ($Image) {
    # a disc with another name, and an image without the permission to fetch the tool: refused, nothing downloaded
    $fake = New-Object byte[] 0x10000
    [Text.Encoding]::ASCII.GetBytes('SHLE00').CopyTo($fake, 0)
    ([byte[]](0x5D, 0x1C, 0x9E, 0xA3)).CopyTo($fake, 0x18)
    [IO.File]::WriteAllBytes("$Work\wrong.iso", $fake)
    $all = '--accept-msvc-license', '--accept-sdk-license'
    $r = Invoke-Prepare ($all + '--fetch-dolphin-tool' + "`"--game=$Work\wrong.iso`"")
    if ($r.code -ne 1 -or $r.lines[-1] -notmatch '^wrong-input game This is the disc SHLE00') { $failed += "wrong disc: code $($r.code), $($r.lines[-1])" }
    $r = Invoke-Prepare ($all + "`"--game=$Image`"")
    if ($r.code -ne 1 -or $r.lines[-1] -notmatch 'Turn on its download') { $failed += "no permission for the disc tool: code $($r.code), $($r.lines[-1])" }
    if (Test-Path -LiteralPath "$dir\buildtools") { $failed += 'a refused disc image downloaded something' }
    $from = '--fetch-dolphin-tool', "`"--game=$Image`""
}
$r = Invoke-Prepare ($from + '--accept-msvc-license')
if ($r.code -ne 2 -or (Test-Path -LiteralPath "$dir\buildtools")) { $failed += "one licence alone: code $($r.code), expected 2 and no download" }
$watch = [Diagnostics.Stopwatch]::StartNew()
$r = Invoke-Prepare ($from + '--accept-msvc-license' + '--accept-sdk-license')
"set-up: code $($r.code) after $([int]$watch.Elapsed.TotalSeconds) s; last line: $($r.lines[-1])"
if ($r.code) { $failed += "the set-up failed: $($r.lines[-3..-1] -join ' / ')" }
$r = Invoke-Prepare '--accept-msvc-license', '--accept-sdk-license'
if ($r.code -or $r.lines[-1] -ne 'progress 1.000 Already built') { $failed += "second run: code $($r.code), $($r.lines[-1])" }
if ($Image) {
    if (Test-Path -LiteralPath "$dir\gamedata\extract_tmp") { $failed += 'extract_tmp was left behind' }
    "disc tool: $((Get-ChildItem -LiteralPath "$dir\buildtools\dolphin").Name -join ', ')"
}
# every header the compiler opened, and the linker's libraries
$used = & "$dir\buildtools\bin\ninja.exe" -C "$dir\build\release" -t deps | Where-Object { $_ -match '^\s+\S' } | ForEach-Object { $_.Trim().Replace('/', '\') } | Sort-Object -Unique
$outside = @($used | Where-Object { [IO.Path]::IsPathRooted($_) -and -not $_.StartsWith($dir, [StringComparison]::OrdinalIgnoreCase) })
"$($used.Count) files compiled or included, $($outside.Count) from outside the folder"
if (-not $used.Count -or $outside) { $failed += "from outside: $($outside | Select-Object -First 5)" }
if (Select-String -LiteralPath "$dir\build\release\CMakeCache.txt" -Pattern 'Microsoft Visual Studio|Windows Kits|VulkanSDK' -Quiet) { $failed += 'CMakeCache.txt names an installed tool' }
"folder: $dir"
if ($failed) { $failed; exit 1 }
'passed'
