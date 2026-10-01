# Browser-like fetch test.
#
# The device receives and serves the phone's /api/graph requests every 30 s
# (confirmed in the serial log, client 192.168.1.20), yet the phone UI shows
# "accumulating data", which app.js draws only when state.graph has < 2 points
# - i.e. getJSON('/api/graph') threw. So the request arrives and the response
# fails on the client. This sends the headers a real browser sends, to see
# whether they steer the device into a different response path (gzip, no
# chunked, no terminating chunk).
param(
  [string]$Ip = '192.0.2.114',
  [int]$Port = 80,
  [string]$Path = '/api/graph'
)

function Probe {
  param($Ip, $Port, $Path, $Label, [string[]]$Extra)
  $c = New-Object System.Net.Sockets.TcpClient
  $c.ReceiveTimeout = 10000
  $c.SendTimeout = 10000
  $c.Connect($Ip, $Port)
  $s = $c.GetStream()
  $req = "GET $Path HTTP/1.1`r`nHost: $Ip`r`n"
  foreach ($h in $Extra) { $req += "$h`r`n" }
  $req += "`r`n"
  $b = [Text.Encoding]::ASCII.GetBytes($req)
  $s.Write($b, 0, $b.Length)
  $sw = [System.Diagnostics.Stopwatch]::StartNew()
  $ms = New-Object System.IO.MemoryStream
  $buf = New-Object byte[] 8192
  $eof = $false
  try {
    while ($true) {
      $n = $s.Read($buf, 0, $buf.Length)
      if ($n -le 0) { $eof = $true; break }
      $ms.Write($buf, 0, $n)
      if ($sw.Elapsed.TotalSeconds -gt 12) { break }
    }
  } catch { }
  $c.Close()
  $raw = [System.Text.Encoding]::ASCII.GetString($ms.ToArray())
  $parts = $raw -split "`r`n`r`n", 2
  $head = if ($parts.Count -ge 2) { $parts[0] } else { $raw }
  $body = if ($parts.Count -ge 2) { $parts[1] } else { '' }

  Write-Output ("=== $Label ===")
  Write-Output ("bytes={0} elapsed={1}ms eof={2}" -f $raw.Length, [int]$sw.Elapsed.TotalMilliseconds, $eof)
  Write-Output $head
  # Decode chunked framing properly and count the chunks.
  $decoded = ''
  $chunkCount = 0
  $pos = 0
  while ($pos -lt $body.Length) {
    $nl = $body.IndexOf("`r`n", $pos)
    if ($nl -lt 0) { break }
    $sizeHex = $body.Substring($pos, $nl - $pos).Trim()
    if ($sizeHex -eq '') { break }
    try { $size = [Convert]::ToInt32($sizeHex, 16) } catch { break }
    $chunkCount++
    if ($size -eq 0) { break }
    $decoded += $body.Substring($nl + 2, [Math]::Min($size, $body.Length - $nl - 2))
    $pos = $nl + 2 + $size + 2
  }
  Write-Output ("chunks={0} decoded_len={1}" -f $chunkCount, $decoded.Length)
  try {
    $j = $decoded | ConvertFrom-Json
    $pts = 0
    if ($null -ne $j.points) { $pts = @($j.points).Count }
    Write-Output ("JSON OK, points={0}" -f $pts)
  } catch {
    Write-Output ("JSON FAILED: {0}" -f $_.Exception.Message)
    Write-Output ("tail: {0}" -f $decoded.Substring([Math]::Max(0, $decoded.Length - 80)))
  }
  Write-Output ''
}

$browser = @(
  'User-Agent: Mozilla/5.0 (iPhone; CPU iPhone OS 17_0 like Mac OS X) AppleWebKit/605.1.15 Mobile/15E148 Safari/604.1',
  'Accept: */*',
  'Accept-Language: ru-RU,ru;q=0.9',
  'Accept-Encoding: gzip, deflate',
  'Origin: http://192.0.2.114',
  'Referer: http://192.0.2.114/',
  'Connection: keep-alive',
  'Cache-Control: no-cache'
)
$plain = @('Connection: close')

Probe -Ip $Ip -Port $Port -Path $Path -Label 'browser headers (gzip offered, keep-alive)' -Extra $browser
Probe -Ip $Ip -Port $Port -Path $Path -Label 'plain, close' -Extra $plain
