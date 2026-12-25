# End-to-end test on a real Windows desktop: plays, stops, sleeps, wakes, converts.
param([string]$Exe)
$ErrorActionPreference = 'Stop'
$Exe = (Resolve-Path $Exe).Path
Add-Type -AssemblyName System.Windows.Forms, System.Drawing
Add-Type @'
using System; using System.Runtime.InteropServices;
public static class U {
  [DllImport("user32.dll")] public static extern void mouse_event(uint f, int x, int y, uint d, UIntPtr e);
  [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
}
'@
[void][U]::SetProcessDPIAware()
$script:failed = 0
function Nudge { [U]::mouse_event(1, 1, 0, 0, [UIntPtr]::Zero); [U]::mouse_event(1, -1, 0, 0, [UIntPtr]::Zero) }
function Status {
  Nudge
  $p = [Diagnostics.ProcessStartInfo]::new($Exe, '--status')
  $p.RedirectStandardOutput = $true; $p.UseShellExecute = $false
  $q = [Diagnostics.Process]::Start($p); $s = $q.StandardOutput.ReadToEnd().Trim(); $q.WaitForExit()
  $o = [ordered]@{ raw = $s; state = '' }
  if ($s -match 'state="([^"]*)"') { $o.state = $Matches[1] }
  foreach ($m in [regex]::Matches($s, '(\w+)=(\d+)')) { $o[$m.Groups[1].Value] = [int]$m.Groups[2].Value }
  [pscustomobject]$o
}
function WaitState($want, $sec) {
  $end = (Get-Date).AddSeconds($sec)
  do { $s = Status; if ($s.state -like $want) { return $s }; Start-Sleep -Milliseconds 300 } while ((Get-Date) -lt $end)
  $s
}
function Check($what, $ok, $detail) {
  if ($ok) { Write-Host "PASS  $what   $detail" } else { Write-Host "FAIL  $what   $detail"; $script:failed++ }
}
function Shot($name) {
  $b = [Windows.Forms.Screen]::PrimaryScreen.Bounds
  $i = [Drawing.Bitmap]::new($b.Width, $b.Height); $g = [Drawing.Graphics]::FromImage($i)
  $g.CopyFromScreen(0, 0, 0, 0, $i.Size); $i.Save("$PWD/$name.png"); $i
}
# Trust the screen, not our own status: compare two screenshots of the desktop.
function CheckMoving($name) {
  $a = Shot "$name-1"; Start-Sleep 2; $b = Shot "$name-2"; $diff = 0
  for ($y = 5; $y -lt $a.Height; $y += 9) { for ($x = 5; $x -lt $a.Width; $x += 9) { if ($a.GetPixel($x, $y) -ne $b.GetPixel($x, $y)) { $diff++ } } }
  Check "$name`: the desktop really shows it moving" ($diff -gt 50) "$diff of $([int]($a.Width/9)*[int]($a.Height/9)) sampled pixels changed"
}
function Convert($what) {
  $t = [Diagnostics.Stopwatch]::StartNew()
  $p = Start-Process $Exe -ArgumentList '--convert', $what -PassThru
  if (-not $p.WaitForExit(100000)) { $null = Shot "stuck-$([IO.Path]::GetFileName($what))"; $p.Kill(); return "timed out" }
  "exit $($p.ExitCode), $([math]::Round($t.Elapsed.TotalSeconds,1)) s, peak $([math]::Round($p.PeakWorkingSet64/1MB)) MB"
}
function Measure-Cpu($sec) { $a = Status; Start-Sleep $sec; $b = Status; [math]::Round(($b.cpu_ms - $a.cpu_ms) / ($sec * 10.0), 2) }

Write-Host "$([Environment]::OSVersion.VersionString)  screen $([Windows.Forms.Screen]::PrimaryScreen.Bounds)  explorer: $([bool](Get-Process explorer -ea 0))"
(New-Object -ComObject Shell.Application).MinimizeAll(); Start-Sleep 1

$r = Convert 'demo'
$s = WaitState 'Playing' 20
Check 'demo converts and plays' ($s.state -eq 'Playing') "$r | $($s.raw)"
Start-Sleep 5
$cpu = Measure-Cpu 10; $s = Status
Check 'playing: under 15 MB RAM' ($s.ram_kb -lt 15000) "$([math]::Round($s.ram_kb/1024,1)) MB working set, $([math]::Round($s.private_kb/1024,1)) MB private"
Check 'playing: under 3% of one core' ($cpu -lt 3) "$cpu %"
CheckMoving 'playing'

$f = [Windows.Forms.Form]::new(); $f.Text = 'cover'; $f.WindowState = 'Maximized'; $f.TopMost = $true; $f.Show(); [Windows.Forms.Application]::DoEvents()
$s = WaitState '*covered*' 6
Check 'stops when a window covers it' ($s.state -like '*covered*') $s.raw
$cpu = Measure-Cpu 10
Check 'covered: practically no CPU' ($cpu -lt 0.5) "$cpu %"
Start-Sleep 13; $s = Status
Check 'deep sleep: under 3 MB RAM' ($s.ram_kb -lt 3000) $s.raw
$f.WindowState = 'Normal'; $f.SetBounds(100, 100, 400, 300); [Windows.Forms.Application]::DoEvents()
$s = WaitState 'Playing' 6
Check 'resumes when uncovered' ($s.state -eq 'Playing') $s.raw
$f.Close(); [Windows.Forms.Application]::DoEvents()

& $Exe --pause; $s = WaitState '*by you*' 4
Check 'manual pause' ($s.state -like '*by you*') $s.raw
& $Exe --play; $s = WaitState 'Playing' 4
Check 'manual play' ($s.state -eq 'Playing') $s.raw

$r = Convert "$PWD\anim.gif"; Start-Sleep 2; $s = WaitState 'Playing' 5
Check 'GIF' ($r -like 'exit 0*' -and $s.state -eq 'Playing') "$r | $($s.raw)"; $null = Shot 'gif'
$r = Convert "$PWD\still.png"; Start-Sleep 2; $s = WaitState 'Still*' 5
Check 'picture' ($r -like 'exit 0*' -and $s.state -like 'Still*') "$r | $($s.raw)"; $null = Shot 'still'
if (Test-Path "$env:windir\System32\mfreadwrite.dll") {
  $r = Convert "$PWD\clip.mp4"; Start-Sleep 2; $s = WaitState 'Playing' 5
  Check 'MP4 video' ($r -like 'exit 0*' -and $s.state -eq 'Playing') "$r | $($s.raw)"; $null = Shot 'mp4'
  Start-Sleep 3; $cpu = Measure-Cpu 10; Write-Host "INFO  MP4 playing: $cpu % of one core, $((Status).raw)"
} else { Write-Host 'SKIP  MP4 video: this Windows Server has no Media Foundation' }

Get-Process explorer -ea 0 | Stop-Process -Force; Start-Sleep 3
if (-not (Get-Process explorer -ea 0)) { Start-Process explorer }
Start-Sleep 5; $s = WaitState 'Playing' 20
Check 'survives an Explorer restart' ($s.state -eq 'Playing') $s.raw; Start-Sleep 2; CheckMoving 'after-explorer-restart'

& $Exe --quit; Start-Sleep 2
Check 'exits cleanly' ((Status).raw -eq 'not running') (Status).raw
$null = Shot 'after-exit'
if ($script:failed) { Write-Host "$script:failed check(s) failed"; exit 1 }
exit 0
