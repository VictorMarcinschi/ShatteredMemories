# Headless decompile of functions from the game's Ghidra project into a text file (gamedata/).
# The project is SHLPA4_main (sys/main.dol; create_project.ps1).
#   tools\ghidra\decompile.ps1 -Out gamedata\analysis\decomp\os_thread.c OSCreateThread 0x80300000 ...
# -Script Xrefs.java lists the references to each 0x address instead (callers, data readers / writers).
[CmdletBinding(PositionalBinding = $false)]
param(
  [string]$Image = 'main',
  [string]$Program = 'main.dol',
  [Parameter(Mandatory)][string]$Out,
  [string]$Script = 'Decompile.java',
  [Parameter(Position = 0, Mandatory, ValueFromRemainingArguments)][string[]]$Functions
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$env:JAVA_HOME = 'D:\Tools\jdk-21.0.12.1+1'
# gamedata may be a junction (worktrees): Ghidra refuses a project path with a '.claude' element,
# so the project is addressed through the junction's real target. The output path may stay as given.
$gd = Get-Item (Join-Path $root 'gamedata')
$gdPath = if ($gd.LinkType -eq 'Junction') { @($gd.Target)[0] } else { $gd.FullName }
$proj = Join-Path $gdPath 'analysis\ghidra'
$outPath = if ([IO.Path]::IsPathRooted($Out)) { $Out } else { Join-Path $root $Out }
New-Item -ItemType Directory -Force (Split-Path $outPath) | Out-Null
$log = "$outPath.log"
$args2 = @($proj, "SHLPA4_$Image", '-process', $Program, '-noanalysis', '-readOnly', '-scriptPath', (Join-Path $root 'tools\ghidra'),
  '-postScript', $Script, $outPath) + $Functions
# The project folder has a space in its path: quote every argument by hand.
$argStr = ($args2 | ForEach-Object { if ($_ -match '\s') { '"' + $_ + '"' } else { $_ } }) -join ' '
$p = Start-Process -FilePath 'D:\Tools\ghidra_12.1.4_PUBLIC\support\analyzeHeadless.bat' -ArgumentList $argStr -NoNewWindow -PassThru -RedirectStandardOutput $log
$null = $p.Handle
try { $p.PriorityClass = 'BelowNormal' } catch {}
if (-not $p.WaitForExit(600000)) { Stop-Process -Id $p.Id -Force; throw 'decompile timed out' }
if (-not (Test-Path $outPath)) { Get-Content $log -Tail 20; throw 'no output' }
"wrote $outPath"
