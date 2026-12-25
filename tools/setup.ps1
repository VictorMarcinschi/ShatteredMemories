<#
Makes the playable game on this PC from the player's own disc (docs/PACKAGING.md). Run by ShatteredMemories.exe
(its Set Up page, or --prepare for RecompLauncher), or by hand:

  powershell -ExecutionPolicy Bypass -File tools\setup.ps1 -Game <folder or disc image>

-Game is the extracted DATA partition of the PAL disc (SHLPA4), or a disc image (ISO, RVZ, WBFS, GCZ, WIA) when
Dolphin's own DolphinTool.exe is installed: that program reads the image, this project never decrypts and holds no
keys. Without -Game the files kept from an earlier set-up are used (a rebuild after an update).

Steps: check the build tools, copy the game files to gamedata\extracted\DATA, build the recompiler, translate
main.dol to C++ (generated\), compile the game (build\release\shsm_game.exe). Finished steps are not repeated.
Output: "progress <0-1> <text>" lines, "wrong-input game <reason>" when the files are not the right game, the reason
last when it stops. Exit codes: 0 done, 1 stopped, 2 build tools missing.
#>
param([string]$Game = '', [int]$Jobs = 0)
$ErrorActionPreference = 'Stop'
try { [Console]::OutputEncoding = New-Object Text.UTF8Encoding $false } catch {}
$Root = Split-Path -Parent $PSScriptRoot
Set-Location -LiteralPath $Root
$Data = Join-Path $Root 'gamedata'
$Disc = Join-Path $Data 'extracted\DATA'
$Ready = Join-Path $Data 'ready.txt'          # written last: a set-up that was cut short never looks finished
$Copied = Join-Path $Data 'extracted\complete.txt'
$Config = Join-Path $Root 'tools\recomp\config\SHLPA4'
$Exe = Join-Path $Root 'build\release\shsm_game.exe'
$Version = (Get-Content -LiteralPath (Join-Path $Root 'VERSION') -TotalCount 1).Trim()

$script:last = ''
function Progress([double]$f, [string]$text) {
    $l = 'progress {0} {1}' -f $f.ToString('0.000', [Globalization.CultureInfo]::InvariantCulture), $text
    if ($l -ne $script:last) { $script:last = $l; [Console]::Out.WriteLine($l); [Console]::Out.Flush() }
}
function Stop-Setup([string]$why, [int]$code = 1) { [Console]::Out.WriteLine($why); [Console]::Out.Flush(); exit $code }
function Wrong-Input([string]$why) { [Console]::Out.WriteLine("wrong-input game $why"); [Console]::Out.Flush(); exit 1 }
function Sha1([string]$p) { (Get-FileHash -LiteralPath $p -Algorithm SHA1).Hash.ToLowerInvariant() }

# "<sha1> <size> <path>": hashes only
$want = foreach ($l in Get-Content -LiteralPath (Join-Path $Config 'extract_sha1.txt')) {
    if ($l -match '^([0-9a-fA-F]{40})\s+(\d+)\s+(.+)$') {
        [pscustomobject]@{ sha = $Matches[1].ToLowerInvariant(); size = [int64]$Matches[2]; path = $Matches[3].Trim() }
    }
}
$dol = $want | Where-Object { $_.path -eq 'sys/main.dol' } | Select-Object -First 1
$total = [double](($want | Measure-Object size -Sum).Sum)

# --- already done? ---
$haveFiles = (Test-Path -LiteralPath $Copied) -and (Test-Path -LiteralPath (Join-Path $Disc 'sys\main.dol'))
if ($haveFiles -and (Test-Path -LiteralPath $Exe) -and (Test-Path -LiteralPath $Ready) -and
    (Get-Content -LiteralPath $Ready -TotalCount 1).Trim() -eq $Version) {
    Progress 1 'Already built'
    exit 0
}
Remove-Item -LiteralPath $Ready -ErrorAction SilentlyContinue

# --- 1. build tools ---
Progress 0.01 'Checking the build tools'
$missing = @()
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = if (Test-Path -LiteralPath $vswhere) { & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath }
if (-not $vs) { $missing += 'Visual Studio 2022 or newer (or its Build Tools) with "Desktop development with C++"' }
else {
    if (-not ((Test-Path -LiteralPath "$vs\VC\Tools\Llvm\x64\bin\clang-cl.exe") -or (Get-Command clang-cl -ErrorAction SilentlyContinue))) {
        $missing += '"C++ Clang tools for Windows" (in the Visual Studio Installer, Individual components)'
    }
    if (-not ((Test-Path -LiteralPath "$vs\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe") -or (Get-Command cmake -ErrorAction SilentlyContinue))) {
        $missing += '"C++ CMake tools for Windows" (in the Visual Studio Installer, Individual components)'
    }
}
$sdk = if ($env:VULKAN_SDK) { $env:VULKAN_SDK } else { [Environment]::GetEnvironmentVariable('VULKAN_SDK', 'Machine') }
if (-not $sdk -or -not (Test-Path -LiteralPath $sdk)) { $missing += 'the Vulkan SDK (https://vulkan.lunarg.com)' }
if ($missing) { Stop-Setup ('To build the game this PC still needs: ' + ($missing -join '; ') + '. Install that, then press Set Up again.') 2 }

# --- 2. the game files ---
if ($Game -and -not $haveFiles) {
    if (-not (Test-Path -LiteralPath $Game)) { Wrong-Input "There is nothing at $Game." }
    New-Item -ItemType Directory -Force $Data | Out-Null
    $free = [IO.DriveInfo]::new([IO.Path]::GetPathRoot($Data)).AvailableFreeSpace
    if ($free -lt $total + 4GB) { Stop-Setup ('The drive needs {0:0} GB free for the game files and the build; {1:0} GB are free.' -f (($total + 4GB) / 1GB), ($free / 1GB)) }
    $src = $null
    if (Test-Path -LiteralPath $Game -PathType Leaf) {
        # a disc image: Dolphin's own tool extracts it, when the player has it
        $tool = @($env:DOLPHIN_TOOL, (Get-Command DolphinTool -ErrorAction SilentlyContinue | Select-Object -First 1 -ExpandProperty Source),
                  "$env:ProgramFiles\Dolphin-x64\DolphinTool.exe", "$env:ProgramFiles\Dolphin\DolphinTool.exe",
                  "$env:ProgramFiles\Dolphin Emulator\DolphinTool.exe") | Where-Object { $_ -and (Test-Path -LiteralPath $_) } | Select-Object -First 1
        if (-not $tool) {
            Wrong-Input ('A disc image needs DolphinTool.exe, and it was not found on this PC. Extract the disc yourself instead: in Dolphin, ' +
                         'Properties, Filesystem, right-click Data Partition, Extract Entire Partition. Then choose that folder.')
        }
        Progress 0.03 'Extracting the disc with DolphinTool'
        $tmp = Join-Path $Data 'extract_tmp'  # ours: what a cancelled run left goes first
        if (Test-Path -LiteralPath $tmp) { Remove-Item -LiteralPath $tmp -Recurse -Force }
        & $tool extract -i $Game -o $tmp -q | Out-Null
        if ($LASTEXITCODE) { Wrong-Input "DolphinTool could not read this disc image (code $LASTEXITCODE)." }
        $src = $tmp
    } else { $src = (Resolve-Path -LiteralPath $Game).ProviderPath }
    # the folder with sys\main.dol: this one, DATA below it, or its parent (sys or files was chosen)
    $dir = @($src, (Join-Path $src 'DATA'), (Split-Path -Parent $src)) |
        Where-Object { $_ -and (Test-Path -LiteralPath (Join-Path $_ 'sys\main.dol')) } | Select-Object -First 1
    if (-not $dir) { Wrong-Input 'This folder has no sys\main.dol. Choose the extracted Data Partition: the folder that holds "sys" and "files".' }
    $boot = Join-Path $dir 'sys\boot.bin'
    if (Test-Path -LiteralPath $boot) {
        $id = [Text.Encoding]::ASCII.GetString([IO.File]::ReadAllBytes($boot), 0, 6)
        if ($id -ne 'SHLPA4') { Wrong-Input "This is $id. The game needs the PAL disc of Silent Hill: Shattered Memories, SHLPA4." }
    }
    if ((Sha1 (Join-Path $dir 'sys\main.dol')) -ne $dol.sha) { Wrong-Input 'sys\main.dol is not the one of the PAL disc (SHLPA4), or it was changed.' }
    foreach ($f in $want) {
        $i = Get-Item -LiteralPath (Join-Path $dir $f.path) -ErrorAction SilentlyContinue
        if (-not $i -or $i.Length -ne $f.size) { Wrong-Input "$($f.path) is missing or cut short. Extract the whole Data Partition again." }
    }
    $done = 0.0
    foreach ($f in $want) {
        Progress (0.03 + 0.17 * [Math]::Round($done / $total, 2)) 'Copying the game files'
        $to = Join-Path $Disc $f.path
        $have = Get-Item -LiteralPath $to -ErrorAction SilentlyContinue
        if (-not $have -or $have.Length -ne $f.size -or (Sha1 $to) -ne $f.sha) {
            New-Item -ItemType Directory -Force (Split-Path -Parent $to) | Out-Null
            Copy-Item -LiteralPath (Join-Path $dir $f.path) -Destination $to -Force
            if ((Sha1 $to) -ne $f.sha) { Wrong-Input "$($f.path) differs from the PAL disc's: the dump or the extraction is damaged." }
        }
        $done += $f.size
    }
    if (Test-Path -LiteralPath (Join-Path $Data 'extract_tmp')) { Remove-Item -LiteralPath (Join-Path $Data 'extract_tmp') -Recurse -Force }
    Set-Content -LiteralPath $Copied -Value $dol.sha -Encoding ascii
} elseif (-not $haveFiles) {
    Wrong-Input 'The game files are not here yet. Choose the extracted Data Partition of your disc.'
}

# --- 3 to 5. build ---
if ($Jobs -le 0) {  # the translated files are large: 2 GB of memory per compiler, one core left for the PC
    $mem = (Get-CimInstance Win32_OperatingSystem).FreePhysicalMemory / 1MB
    $Jobs = [int][Math]::Max(1, [Math]::Min([Environment]::ProcessorCount - 1, [Math]::Floor($mem / 2)))
}
$log = Join-Path $Data 'setup.log'
Set-Content -LiteralPath $log -Value "set-up of $Version, $Jobs jobs" -Encoding utf8
function Build([string]$target, [double]$from, [double]$to, [string]$text) {
    Progress $from $text
    $ErrorActionPreference = 'Continue'
    & powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot 'build.ps1') -Config Release -Jobs $Jobs -Target $target 2>&1 |
        ForEach-Object {
            $l = "$_"
            Add-Content -LiteralPath $log -Value $l -Encoding utf8
            if ($l -match '^\[(\d+)/(\d+)\]') { Progress ($from + ($to - $from) * [double]$Matches[1] / [double]$Matches[2]) "${text}: $($Matches[1]) of $($Matches[2])" }
        }
    $code = $LASTEXITCODE
    $ErrorActionPreference = 'Stop'
    if ($code) {
        $why = @(Select-String -LiteralPath $log -Pattern ': (fatal )?error|error:|LNK\d+' | Select-Object -Last 3 | ForEach-Object { $_.Line.Trim() }) -join "`n"
        Stop-Setup "$why`nBuilding stopped. The full log is $log"
    }
}
Build 'shsm_recomp' 0.20 0.25 'Building the recompiler'
Progress 0.25 'Translating the game code'
# the game's icon, from the disc's channel banner; without it the build takes the project's own
$ErrorActionPreference = 'Continue'
& (Join-Path $Root 'build\release\shsm_recomp.exe') icon (Join-Path $Disc 'files\opening.bnr') (Join-Path $Data 'icon.ico') 2>&1 | ForEach-Object { Add-Content -LiteralPath $log -Value "$_" -Encoding utf8 }
$ErrorActionPreference = 'Stop'
$gen = Join-Path $Root 'generated'
$genStamp = Join-Path $gen 'complete.txt'
$tool = Join-Path $Root 'build\release\shsm_recomp.exe'
$key = "$(Sha1 $tool) $($dol.sha) $(Sha1 (Join-Path $Config 'analysis.txt')) $(Sha1 (Join-Path $Config 'hle.txt'))"
if (-not (Test-Path -LiteralPath $genStamp) -or (Get-Content -LiteralPath $genStamp -TotalCount 1) -ne $key) {
    if (Test-Path -LiteralPath $genStamp) { Remove-Item -LiteralPath $genStamp }
    & $tool generate (Join-Path $Disc 'sys\main.dol') (Join-Path $Config 'analysis.txt') (Join-Path $Config 'hle.txt') $gen | Add-Content -LiteralPath $log -Encoding utf8
    if ($LASTEXITCODE) { Stop-Setup "Translating the game code stopped (code $LASTEXITCODE). The full log is $log" }
    Set-Content -LiteralPath $genStamp -Value $key -Encoding ascii
}
Build 'shsm_game' 0.30 0.99 'Compiling the game'
if (-not (Test-Path -LiteralPath $Exe)) { Stop-Setup "The build ended without $Exe. The full log is $log" }
Set-Content -LiteralPath $Ready -Value $Version -Encoding ascii
Progress 1 'Ready to play'
exit 0
