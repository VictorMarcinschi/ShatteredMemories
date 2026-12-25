# Bounded headless run of the recompiled game (recomp-test-runs rules):
# BelowNormal priority, hard timeout, muted, own run folder, display kept awake,
# refuses to start while another game process runs, only ever stops the process it started.
#   tools\boot_headless.ps1 [-Seconds 60] [-Tag name] [-Config Debug|Release] [-ExtraArgs '...'] [-Exe path]
# -Exe runs a frozen copy of a build (A/B of two builds while the tree is rebuilt meanwhile).
param(
  [double]$Seconds = 60,
  [string]$Tag = 'boot',
  [ValidateSet('Debug', 'Release', 'Trace')][string]$Config = 'Release',
  [string]$ExtraArgs = '',
  [string]$User = '',
  [string]$Exe = '',
  # Start even while other game processes run (several sessions testing at once; timings are then
  # noisy, so compare in-run counters, not wall-clock fps). Still only the process started here is stopped.
  [switch]$AllowConcurrent
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$exe = if ($Exe) { (Resolve-Path $Exe).Path } else { Join-Path $root "build\$($Config.ToLower())\shsm_game.exe" }
if (-not (Test-Path $exe)) { throw "not built: $exe (run tools\build.ps1)" }

$running = Get-Process -Name shsm_game -ErrorAction SilentlyContinue
if ($running -and -not $AllowConcurrent) { throw "shsm_game.exe already running (PID $($running.Id -join ', ')): not starting another run." }

$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
$runDir = Join-Path $root "logs\runs\$Tag-$stamp"
New-Item -ItemType Directory -Force $runDir | Out-Null
if (-not $User) { $User = Join-Path $root 'userdata\test' }  # never the real save folder
$log = Join-Path $runDir 'game.log'

Add-Type -Namespace Shsm -Name Power -MemberDefinition @'
[System.Runtime.InteropServices.DllImport("kernel32.dll")]
public static extern uint SetThreadExecutionState(uint esFlags);
'@
# ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED
[void][Shsm.Power]::SetThreadExecutionState([uint32]2147483651)

if ($env:SHSM_MUTE -ne '2') { $env:SHSM_MUTE = '1' }  # 2: the device runs, but gets silence
$argList = @('--headless', '--seconds', $Seconds, '--user', "`"$User`"", '--log', "`"$log`"")
if ($ExtraArgs) { $argList += $ExtraArgs }
$psi = @{
  FilePath = $exe; ArgumentList = $argList; WorkingDirectory = $root; PassThru = $true; NoNewWindow = $true
  RedirectStandardError = (Join-Path $runDir 'stderr.txt'); RedirectStandardOutput = (Join-Path $runDir 'stdout.txt')
}
$sw = [Diagnostics.Stopwatch]::StartNew()
$p = Start-Process @psi
$null = $p.Handle  # cache the handle now, or ExitCode reads back empty after exit
try { $p.PriorityClass = 'BelowNormal' } catch {}
$limitMs = [int](($Seconds + 30) * 1000)  # game's own --seconds plus a grace period
$timedOut = -not $p.WaitForExit($limitMs)
if ($timedOut) {
  Write-Warning "timeout after $([int]$sw.Elapsed.TotalSeconds) s: stopping the run we started (PID $($p.Id))"
  Stop-Process -Id $p.Id -Force
  $p.WaitForExit()
}
[void][Shsm.Power]::SetThreadExecutionState([uint32]2147483648)

# Summary
$lines = if (Test-Path $log) { Get-Content $log } else { @() }
$warn = @($lines | Select-String ' WRN ').Count
$err = @($lines | Select-String ' ERR ').Count
"run       : $runDir"
"exit code : $($p.ExitCode)$(if ($timedOut) { ' (timed out)' })"
"elapsed   : {0:N1} s" -f $sw.Elapsed.TotalSeconds
"warnings  : $warn   errors: $err"
foreach ($pat in 'unimplemented', 'unhandled', 'unresolved', 'skipped', 'fault') {
  $hits = @($lines | Select-String -SimpleMatch $pat)
  if ($hits.Count) { "--- $pat ($($hits.Count)) ---"; $hits | Select-Object -First 15 | ForEach-Object { $_.Line } }
}
"--- last lines ---"
$lines | Select-Object -Last 15
