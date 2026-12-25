# One picture from a run's screenshots: tools\contact_sheet.ps1 -Dir <run>\shots -Out sheet.png [-Max 30] [-Cols 6] [-From N] [-To N]
param([string]$Dir, [string]$Out, [int]$Max = 30, [int]$Cols = 6, [int]$From = 0, [int]$To = 99999999, [int]$W = 320)
Add-Type -AssemblyName System.Drawing
$num = { if ($_.BaseName -match '(\d+)\D*$') { [int64]$Matches[1] } else { 0 } }
$f = @(Get-ChildItem $Dir -Filter *.png | Sort-Object $num | Where-Object { $n = & $num; $n -ge $From -and $n -le $To })
$step = [math]::Max(1, [math]::Ceiling($f.Count / $Max))
$f = @(for ($i = 0; $i -lt $f.Count; $i += $step) { $f[$i] })
$H = [int]($W * 9 / 16)
$bmp = New-Object Drawing.Bitmap ($Cols * $W), ([math]::Ceiling($f.Count / $Cols) * $H)
$g = [Drawing.Graphics]::FromImage($bmp); $font = New-Object Drawing.Font 'Segoe UI', 9
for ($i = 0; $i -lt $f.Count; $i++) {
  $im = [Drawing.Image]::FromFile($f[$i].FullName); $x = ($i % $Cols) * $W; $y = [math]::Floor($i / $Cols) * $H
  $g.DrawImage($im, $x, $y, $W, $H); $g.DrawString($f[$i].BaseName, $font, [Drawing.Brushes]::Yellow, $x + 2, $y + 2); $im.Dispose()
}
$bmp.Save([IO.Path]::GetFullPath((Join-Path (Get-Location) $Out)))
