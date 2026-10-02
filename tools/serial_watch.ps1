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
#   4. TEMPERATURE IS A TIME SERIES, AND THE DIGEST IS NOT. The HB-line
#      signature deliberately ignores temp/filtered, so the digest keeps one
#      HB line per state change, not one per minute. A rate of change cannot
#      be recovered from the digest at all, so it is computed here from every
#      sample before filtering (see RATE below).
#
# CHUNKING. This script runs ONE chunk and exits by itself. The agent calls
# it repeatedly (for example 12 x 30 min = 6 hours). A chunk boundary can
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
  [int]$MaxOtherLines = 400,
  # [BUG-047] How many seconds of silence count as a lost port. The device
  # prints one [HB] line per 60 s, so 180 s of quiet is not a calm interval.
  [int]$StallSec = 180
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
  'Heating cycle', 'reject', 'Mode:', 'SETPOINT', 'Firmware:', 'Device:',
  # [BUG-046/048] Sentinels of a broken HTTP stream. Counted separately below
  # and printed as SENTINEL= in the digest header, so the agent cannot miss
  # them by not grepping the right section. The path in the message tells which
  # endpoint: "graph" is /api/graph (24 h), "graph-hist" is /api/graph/history.
  'document terminator was never written', 'final chunk not sent'
)
$rxSig = ($sigPatterns | ForEach-Object { [regex]::Escape($_) }) -join '|'

function Get-StampedLines {
  param($sp, $sw, [ref]$remain, [ref]$stalled, [ref]$stallMsg)
  $out = New-Object System.Collections.ArrayList
  $buf = New-Object byte[] 4096

  # [BUG-047] The loop polls BytesToRead instead of calling the blocking Read().
  #
  # Observed 01-02.10.2026: two runs in a row lost an interval while the script
  # printed NOTHING at all. The earlier guard on Open() did not help, because the
  # port opened fine and it was the READ LOOP that hung: ReadTimeout=250 is not
  # always honoured by this USB serial driver, and Read() may never return. The
  # process then sat there until an external timeout killed it, and a killed
  # process prints neither a result nor a reason.
  #
  # BytesToRead is a non-blocking query, so the loop always regains control and
  # can decide on its own that the port went quiet. That is the only way to turn
  # a hang into a diagnosable partial capture.
  $lastDataMs = [Environment]::TickCount
  while ($sw.Elapsed.TotalSeconds -lt $Seconds) {
    $avail = 0
    try { $avail = $sp.BytesToRead } catch { break }

    if ($avail -gt 0) {
      $want = [int][Math]::Min($buf.Length, $avail)
      $n = 0
      try { $n = $sp.Read($buf, 0, $want) } catch { $n = 0 }
      if ($n -gt 0) {
        $remain.Value += [System.Text.Encoding]::ASCII.GetString($buf, 0, $n)
        $lastDataMs = [Environment]::TickCount
      }
    } else {
      # The device prints [HB] every 60 s plus HTTP lines, so silence longer
      # than StallSec is a lost port, not a quiet interval.
      if (([Environment]::TickCount - $lastDataMs) / 1000 -gt $StallSec) {
        $stalled.Value = $true
        # The message is returned through [ref] rather than printed here:
        # assigning a function call captures its output, so Write-Output inside
        # the function would land in the LIST OF CAPTURED LINES and then in
        # the raw log. The message has to reach stdout.
        $stallMsg.Value = ("STALL: no data from {0} for more than {1} s at +{2}s - keeping what was collected" -f `
          $Port, $StallSec, [int]$sw.Elapsed.TotalSeconds)
        break
      }
      Start-Sleep -Milliseconds 50
    }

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

# Port lifetime. Every step is guarded, because $ErrorActionPreference is 'Stop'
# and an unguarded throw kills the script BEFORE any file is written. That is
# what a night watch must never do: a capture that fails has to SAY so.
#
# Observed on 01.10.2026: five consecutive 30-min captures produced no digest,
# no raw file and no output at all, while the device kept running normally. A
# silent death is indistinguishable from "port busy, do not retry" for the agent
# driving the watch, so it stopped and the 6-hour run became 3.5 hours. The
# usual cause is the port being held by another process; the message now says so.
$sp = $null
$sw = [System.Diagnostics.Stopwatch]::StartNew()
$remain = ''
$all = @()
$stalled = $false
$stallMsg = ''
try {
  $sp = New-Object System.IO.Ports.SerialPort $Port, $Baud, None, 8, one
  $sp.ReadTimeout = 250
  $sp.DtrEnable = $false
  $sp.RtsEnable = $false
  $sp.Open()
  $all = Get-StampedLines -sp $sp -sw $sw -remain ([ref]$remain) `
                            -stalled ([ref]$stalled) -stallMsg ([ref]$stallMsg)
} catch {
  Write-Output ("FAIL: cannot capture {0}: {1}" -f $Port, $_.Exception.Message)
  Write-Output ("HINT: if the message mentions access denied or 'in use', another process holds {0}." -f $Port)
  Write-Output ("HINT: close it (stale powershell, IDE serial monitor) and rerun this chunk.")
  if ($null -ne $sp) { try { $sp.Close() } catch { } }
  exit 1
}
try { $sp.Close() } catch {
  Write-Output ("WARN: port close failed: {0} - data below is still valid" -f $_.Exception.Message)
}
# [BUG-047] The stall message is printed HERE, not inside the read function:
# assigning a function call captures its output, so the message would have ended
# up in the list of captured lines.
if ($stallMsg) { Write-Output $stallMsg }

$total = $all.Count
$relay = New-Object System.Collections.ArrayList
$hbKept = New-Object System.Collections.ArrayList
$other = New-Object System.Collections.ArrayList
$hbSamples = New-Object System.Collections.ArrayList
$nHttp = 0; $nHb = 0; $nSig = 0; $nFresh0 = 0
# [BUG-046/048] Broken-stream counters. A number in the digest header cannot be
# overlooked the way a buried log line can.
$nTrunc = 0; $nChunk = 0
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
    # Rate samples: taken from EVERY HB line, before the change filter below.
    # The filter throws the temperature away by design, so this is the only
    # place where the series still exists.
    # [regex]::Match does not touch $Matches, so the order below is safe.
    $hSec = [int]([regex]::Match($l, '\+\s*(\d+)s').Groups[1].Value)
    $hOn = ($l -match 'relay=ON')
    if ($l -match 'filtered=(-?[0-9.]+)') {
      [void]$hbSamples.Add(@($hSec, [double]$Matches[1], $hOn))
    }
    # Keep a line when the mode/relay/fresh part changed, or on a problem.
    $sig = ($l -replace '^\[\+\s*\d+s\]\s*', '') -replace 'temp=[-\d.]+ filtered=[-\d.]+ cycle=\S+ heap=\d+', ''
    if ($problem -or $sig -ne $prevSig) { [void]$hbKept.Add($l) }
    $prevSig = $sig
    continue
  }
  if ($l -match 'document terminator was never written') { $nTrunc++ }
  if ($l -match 'final chunk not sent') { $nChunk++ }
  if ($l -match $rxSig) { $nSig++ }
  [void]$other.Add($l)
}

# Temperature rate of change, C/h, split by relay state.
#
# Two decisions that a reader would get wrong, so they are fixed here rather
# than left to the model:
#
#   * FILTERED, not raw temp. The raw DS18B20 value jitters by tenths of a
#     degree between two consecutive reads, so a 60 s difference of raw values
#     is noise: it yields rates of several C/h in both directions with no
#     heating involved at all. filtered is the Kalman output, and it is what
#     the thermostat itself regulates on.
#
#   * ONLY SAME-STATE PAIRS. An interval whose relay state differs at its ends
#     straddles a switch. Attributing it to a phase would invent a thermal rate
#     out of a setpoint crossing, and switch rates must never be mixed with
#     thermal rates - that is how a relay that toggles every second would
#     masquerade as a fast-heating room.
#
# Averaged as total delta over total covered time, not as a mean of per-sample
# rates: one 120 s interval must not weigh the same as one 60 s interval, or a
# single dropped heartbeat line skews the answer.
$heatSum = 0.0; $heatSec = 0; $heatN = 0
$coolSum = 0.0; $coolSec = 0; $coolN = 0
for ($i = 1; $i -lt $hbSamples.Count; $i++) {
  $p = $hbSamples[$i - 1]
  $c = $hbSamples[$i]
  if ($p[2] -ne $c[2]) { continue }
  $dt = $c[0] - $p[0]
  if ($dt -le 0) { continue }
  $dv = $c[1] - $p[1]
  if ($c[2]) { $heatSum += $dv; $heatSec += $dt; $heatN++ }
  else       { $coolSum += $dv; $coolSec += $dt; $coolN++ }
}
$heatRate = $null
$coolRate = $null
if ($heatSec -gt 0) { $heatRate = $heatSum / ($heatSec / 3600.0) }
if ($coolSec -gt 0) { $coolRate = $coolSum / ($coolSec / 3600.0) }

function Fmt-Rate {
  param($v, $sec, $n)
  if ($null -eq $v) { return 'n/a (relay state had no steady interval)' }
  # The sign is emitted from a string literal on purpose. A '+' inside the
  # format string is a literal in .NET Framework (Windows PowerShell 5.1) but a
  # format specifier in .NET 7+, so the same script printed "+0.30" under 5.1 and
  # "0.42" under pwsh 7. A number whose printed form depends on the host shell
  # is a number a model will eventually mis-parse.
  $sgn = if ($v -ge 0) { '+' } else { '-' }
  return ('{0}{1:0.00} C/h over {2}s in {3} intervals' -f $sgn, [math]::Abs($v), $sec, $n)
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
if ($stalled) {
  # [BUG-047] A partial capture must LOOK partial, otherwise the agent counts it
  # as a full interval and draws conclusions from data that was never received.
  [void]$d.AppendLine('STALLED=yes   port went silent mid-capture, the interval is INCOMPLETE')
}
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
[void]$d.AppendLine(('RATE heat={0} | cool={1}' -f `
  (Fmt-Rate $heatRate $heatSec $heatN), `
  (Fmt-Rate $coolRate $coolSec $coolN)))
# [BUG-046/048] Both numbers MUST stay at 0 for the whole run. Any non-zero
# value means a streamed response was delivered broken.
[void]$d.AppendLine(('SENTINEL trunc={0} chunk={1}   both must stay 0: trunc=document terminator never written (body truncated), chunk=final chunk not sent (connection aborted)' -f `
  $nTrunc, $nChunk))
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
