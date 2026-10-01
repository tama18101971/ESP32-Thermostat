# Serial port watcher: timestamped capture plus noise reduction.
#
# Why not tools\serial_read.ps1 for long runs:
#
#   1. NO TIMESTAMPS. Over 8 hours you cannot tell "relay chattered 30 times
#      in a minute" from "two events per shift" - and intervals are exactly
#      what separates the BUG-039 class from normal operation. Here every
#      line gets an [+seconds since start] prefix.
#
#   2. NOISE BEATS SIGNAL. With two UI tabs open the device emits ~15
#      "HTTP /api/..." lines per 45 s, i.e. roughly 9600 lines per 8 hours.
#      For a model with a 4K context that is the whole budget spent on
#      nothing. HTTP lines are counted here and collapsed to one number.
#
#   3. STDOUT STAYS TINY. Only three summary lines are printed. The detail
#      goes to files: digest.txt is normally 20-60 lines. An agent that
#      ingested the raw log directly would blow its context immediately.
#
# CHUNKING. This script runs ONE chunk and exits by itself. The agent calls
# it repeatedly (for example 16 x 30 min = 8 hours). A chunk boundary can
# split a reboot, so uptime and counters must also be polled separately
# via tools\http_raw.ps1 -Path /api/status.
#
# ASCII ONLY, ON PURPOSE. This file carries no Cyrillic: Windows PowerShell
# reads a BOM-less .ps1 as ANSI and the script then fails to parse. Labels in
# the digest are English for the same reason.
param(
  [string]$Port = 'COM7',
  [int]$Baud = 115200,
  [int]$Seconds = 1800,
  [string]$OutDir = "$env:TEMP\kilo\watch",
  [int]$MaxRelayLines = 120,
  [int]$MaxOtherLines = 400
)

$ErrorActionPreference = 'Stop'
# Force invariant culture: under ru-RU, -f renders 25.44 as "25,44", which a
# model reading the digest would mis-parse as a thousands separator.
[System.Threading.Thread]::CurrentThread.CurrentCulture = [System.Globalization.CultureInfo]::InvariantCulture
if (-not (Test-Path -LiteralPath $OutDir)) { New-Item -ItemType Directory -Path $OutDir | Out-Null }

# Lines that matter. Matched as substrings; [regex]::Escape per pattern.
$sigPatterns = @(
  'Entering SAFE MODE', 'Reason:', 'WARNING: NO TEMPERATURE',
  'Entering SENSOR_BACKUP', 'SENSOR_BACKUP:', 'Stuck check', 'Stuck confirmed',
  'Could not read temperature', 'disappeared from the bus',
  'restarted (85 C', 'present on the bus', 'diverged', 'Sensors agree again',
  'not found', 'DS18B20:', 'line dropped', 'Previous session',
  'Sensors stable', 'Sensor recovery started', 'loop stalled', 'LOW HEAP',
  'THERMOSTAT START', 'Self-test', 'AP fallback', 'WebSocket:',
  'Heating cycle', 'reject', 'Mode:', 'SETPOINT', 'Firmware:', 'Device:'
)
$rxSig = ($sigPatterns | ForEach-Object { [regex]::Escape($_) }) -join '|'

function Get-StampedLines {
  param($sp, $sw, [ref]$remain)
  $out = New-Object System.Collections.ArrayList
  $buf = New-Object byte[] 4096
  while ($sw.Elapsed.TotalSeconds -lt $Seconds) {
    try {
      $n = $sp.Read($buf, 0, $buf.Length)
      if ($n -gt 0) { $remain.Value += [System.Text.Encoding]::ASCII.GetString($buf, 0, $n) }
    } catch { }
    if ($remain.Value -notmatch "[\r\n]") { continue }
    $parts = $remain.Value -split "`r?`n"
    $remain.Value = $parts[$parts.Count - 1]
    for ($i = 0; $i -lt ($parts.Count - 1); $i++) {
      $line = ($parts[$i] -replace '[^\x20-\x7E]', '').TrimEnd()
      if ($line.Trim().Length -gt 0) {
        [void]$out.Add(('[+{0,6}s] {1}' -f [int]$sw.Elapsed.TotalSeconds, $line))
      }
    }
  }
  $tail = $remain.Value -split "`r?`n"
  for ($i = 0; $i -lt $tail.Count; $i++) {
    $line = ($tail[$i] -replace '[^\x20-\x7E]', '').TrimEnd()
    if ($line.Trim().Length -gt 0) {
      [void]$out.Add(('[+{0,6}s] {1}' -f [int]$sw.Elapsed.TotalSeconds, $line))
    }
  }
  return $out
}

$sp = New-Object System.IO.Ports.SerialPort $Port, $Baud, None, 8, one
$sp.ReadTimeout = 250
$sp.DtrEnable = $false
$sp.RtsEnable = $false
$sp.Open()
$sw = [System.Diagnostics.Stopwatch]::StartNew()
$remain = ''
$all = Get-StampedLines -sp $sp -sw $sw -remain ([ref]$remain)
$sp.Close()

$total = $all.Count
$relay = New-Object System.Collections.ArrayList
$hbKept = New-Object System.Collections.ArrayList
$other = New-Object System.Collections.ArrayList
$nHttp = 0; $nHb = 0; $nSig = 0; $nFresh0 = 0
$prevSig = ''
$tMin = [double]::PositiveInfinity
$tMax = [double]::NegativeInfinity

foreach ($l in $all) {
  if ($l -match 'HTTP /api/') { $nHttp++; continue }
  if ($l -match '!RELAY (ON|OFF)!') { [void]$relay.Add($l); continue }
  if ($l -match '\[HB\]') {
    $nHb++
    $problem = ($l -match 'loop stalled|LOW HEAP')
    if ($l -match 'fresh=0') { $nFresh0++ }
    if ($l -match 'temp=(-?[0-9.]+)') {
      $t = [double]$Matches[1]
      if ($t -lt $tMin) { $tMin = $t }
      if ($t -gt $tMax) { $tMax = $t }
    }
    # Keep a line when the mode/relay/fresh part changed, or on a problem.
    $sig = ($l -replace '^\[\+\s*\d+s\]\s*', '') -replace 'temp=[-\d.]+ filtered=[-\d.]+ cycle=\S+ heap=\d+', ''
    if ($problem -or $sig -ne $prevSig) { [void]$hbKept.Add($l) }
    $prevSig = $sig
    continue
  }
  if ($l -match $rxSig) { $nSig++ }
  [void]$other.Add($l)
}

# Exact chatter metric: most relay transitions inside any 600 s window.
# Computed here with a two-pointer scan so a small model never has to eyeball
# it, and so the answer stays exact even if the line list below is capped.
$relaySecs = @()
foreach ($l in $relay) {
  $relaySecs += [int]([regex]::Match($l, '\+\s*(\d+)s').Groups[1].Value)
}
$maxWin = 0; $maxAt = -1; $j = 0
for ($i = 0; $i -lt $relaySecs.Count; $i++) {
  if ($j -lt $i) { $j = $i }
  while ($j -lt $relaySecs.Count -and ($relaySecs[$j] - $relaySecs[$i]) -lt 600) { $j++ }
  $cnt = $j - $i
  if ($cnt -gt $maxWin) { $maxWin = $cnt; $maxAt = $relaySecs[$i] }
}

$stamp = Get-Date -Format 'HHmmss'
$rawPath = Join-Path $OutDir ("raw_{0}.log" -f $stamp)
$digPath = Join-Path $OutDir ("digest_{0}.txt" -f $stamp)
[System.IO.File]::WriteAllText($rawPath, ($all -join "`r`n"))

$d = New-Object System.Text.StringBuilder
[void]$d.AppendLine(("=== WATCH {0}, {1} s ===" -f $stamp, [int]$sw.Elapsed.TotalSeconds))
[void]$d.AppendLine(("total={0} relay={1} hb={2} sig={3} http_noise={4}" -f $total, $relay.Count, $nHb, $nSig, $nHttp))
[void]$d.AppendLine(("VERDICT relay_max_per_10min={0} (at {1}) fresh0={2} temp_min={3} temp_max={4}" -f `
  $maxWin, `
  $(if ($maxAt -lt 0) { 'n/a' } else { "+${maxAt}s" }), `
  $nFresh0, `
  $(if ($tMin -eq [double]::PositiveInfinity) { 'n/a' } else { $tMin }), `
  $(if ($tMax -eq [double]::NegativeInfinity) { 'n/a' } else { $tMax })))
$chatter = ($maxWin -gt 4)
[void]$d.AppendLine(("CHATTER={0}   rule: more than 4 relay transitions inside any 600 s window" -f `
  $(if ($chatter) { 'YES' } else { 'no' })))
[void]$d.AppendLine('')

[void]$d.AppendLine(("--- RELAY EVENTS: {0} ---" -f $relay.Count))
if ($relay.Count -eq 0) {
  [void]$d.AppendLine('(none)')
} else {
  $a = [int]([regex]::Match($relay[0], '\+\s*(\d+)s').Groups[1].Value)
  $b = [int]([regex]::Match($relay[$relay.Count - 1], '\+\s*(\d+)s').Groups[1].Value)
  $avg = 0
  if ($relay.Count -ge 2 -and $b -gt $a) { $avg = [math]::Round(($b - $a) / ($relay.Count - 1), 1) }
  [void]$d.AppendLine(("first=[{0}s] last=[{1}s] span={2}s avg_interval={3}s" -f $a, $b, ($b - $a), $avg))
  $relay | Select-Object -First $MaxRelayLines | ForEach-Object { [void]$d.AppendLine($_) }
  if ($relay.Count -gt $MaxRelayLines) {
    [void]$d.AppendLine(("... {0} more (see raw file)" -f ($relay.Count - $MaxRelayLines)))
  }
}
[void]$d.AppendLine('')

[void]$d.AppendLine(("--- HB STATE ({0} lines total, only changes kept) ---" -f $nHb))
if ($hbKept.Count -eq 0) { [void]$d.AppendLine('(no HB lines at all)') }
$hbKept | Select-Object -First 60 | ForEach-Object { [void]$d.AppendLine($_) }
if ($hbKept.Count -gt 60) { [void]$d.AppendLine(("... {0} more" -f ($hbKept.Count - 60))) }
[void]$d.AppendLine('')

[void]$d.AppendLine(("--- SIGNALS AND OTHER ({0} lines) ---" -f $other.Count))
$other | Select-Object -First $MaxOtherLines | ForEach-Object { [void]$d.AppendLine($_) }
if ($other.Count -gt $MaxOtherLines) { [void]$d.AppendLine(("... {0} more" -f ($other.Count - $MaxOtherLines))) }

[System.IO.File]::WriteAllText($digPath, $d.ToString())

Write-Output ("chunk={0}s lines={1} relay={2} hb={3} sig={4} http={5}" -f [int]$sw.Elapsed.TotalSeconds, $total, $relay.Count, $nHb, $nSig, $nHttp)
Write-Output ("digest={0}" -f $digPath)
Write-Output ("raw={0}" -f $rawPath)
