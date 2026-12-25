# Create and analyze a headless Ghidra project for the game's executable.
#   tools\ghidra\create_project.ps1 -Image main -Dol gamedata\extracted\DATA\sys\main.dol `
#       -Symbols <dtk symbols.txt> -R2 0x805353A0 -R13 0x805304A0
# Imports with the GameCube/Wii loader (PowerPC:BE:32:Gekko_Broadway), seeds dtk's functions and
# labels (ImportDtkSymbols.java), sets r2 / r13 as constants over all code (SetSdaRegisters.java;
# without this no small-data references exist), runs auto-analysis, then names the SDK library
# inits from their version banners (SdkBannerInits.java rename). Log: gamedata\analysis\ghidra\<image>_import.log.
param(
  [Parameter(Mandatory)][string]$Image,
  [Parameter(Mandatory)][string]$Dol,
  [Parameter(Mandatory)][string]$Symbols,
  [Parameter(Mandatory)][string]$R2,
  [Parameter(Mandatory)][string]$R13,
  [int]$TimeoutMinutes = 40
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$env:JAVA_HOME = 'D:\Tools\jdk-21.0.12.1+1'
$proj = Join-Path $root 'gamedata\analysis\ghidra'
New-Item -ItemType Directory -Force $proj | Out-Null
function Resolve-Root([string]$p) { if ([IO.Path]::IsPathRooted($p)) { $p } else { Join-Path $root $p } }
$dolPath = Resolve-Root $Dol
$symPath = Resolve-Root $Symbols
if (Test-Path (Join-Path $proj "SHLPA4_$Image.gpr")) { throw "project SHLPA4_$Image exists; delete it first if you want it rebuilt" }
$log = Join-Path $proj "${Image}_import.log"
# -loader-autoloadMaps false: the GameCube loader otherwise opens a "load a symbol map?" dialog,
# which blocks a headless import forever; dtk's symbols come in
# through ImportDtkSymbols instead.
$args2 = @($proj, "SHLPA4_$Image", '-import', $dolPath, '-loader', 'GameCubeLoader', '-loader-autoloadMaps', 'false',
  '-scriptPath', (Join-Path $root 'tools\ghidra'),
  '-preScript', 'ImportDtkSymbols.java', $symPath,
  '-preScript', 'SetSdaRegisters.java', $R2, $R13,
  '-postScript', 'SdkBannerInits.java', 'rename')
# The project folder may have a space in its path: quote every argument by hand,
# Start-Process does not when given an array.
$argStr = ($args2 | ForEach-Object { if ($_ -match '\s') { '"' + $_ + '"' } else { $_ } }) -join ' '
$p = Start-Process -FilePath 'D:\Tools\ghidra_12.1.4_PUBLIC\support\analyzeHeadless.bat' -ArgumentList $argStr -NoNewWindow -PassThru -RedirectStandardOutput $log
$null = $p.Handle
try { $p.PriorityClass = 'BelowNormal' } catch {}
if (-not $p.WaitForExit($TimeoutMinutes * 60000)) { Stop-Process -Id $p.Id -Force; throw 'ghidra import timed out' }
Select-String -Path $log -Pattern 'ImportDtkSymbols:|SetSdaRegisters:|BANNER|Import succeeded|ERROR|Analysis succeeded|took' | ForEach-Object { $_.Line } | Select-Object -Last 60
"project SHLPA4_$Image written (log $log)"
