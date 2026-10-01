# Parallel fetch test: reproduce what the browser does on page load.
#
# init() in app.js fires /api/status and /api/graph in Promise.all, i.e. two
# concurrent connections. The device serves /api/graph as a STREAM and
# web.cpp skips handleClient() while a stream is active ("server serves one
# connection"). With other clients already connected this is where a fresh
# client can fail - and loadGraph()/refreshAll() swallow the failure, so the
# UI shows "accumulating data" instead of an error.
#
# Reports per connection: HTTP status, body length, whether the body parsed
# as JSON, and whether the terminating chunk arrived.
param(
  [string]$Ip = '192.0.2.114',
  [int]$Port = 80,
  [int]$Clients = 4,
  [string]$Path1 = '/api/status',
  [string]$Path2 = '/api/graph'
)

function Fetch-Once {
  param($Ip, $Port, $Path, [int]$Idx)
  $sw = [System.Diagnostics.Stopwatch]::StartNew()
  try {
    $c = New-Object System.Net.Sockets.TcpClient
    $c.ReceiveTimeout = 8000
    $c.SendTimeout = 8000
    $c.Connect($Ip, $Port)
    $s = $c.GetStream()
    $req = "GET $Path HTTP/1.1`r`nHost: $Ip`r`nConnection: close`r`n`r`n"
    $b = [Text.Encoding]::ASCII.GetBytes($req)
    $s.Write($b, 0, $b.Length)
    $ms = New-Object System.IO.MemoryStream
    $buf = New-Object byte[] 8192
    $total = 0
    while ($true) {
      $n = $s.Read($buf, 0, $buf.Length)
      if ($n -le 0) { break }
      $ms.Write($buf, 0, $n)
      $total += $n
      if ($sw.Elapsed.TotalSeconds -gt 15) { break }
    }
    $c.Close()
    $text = [System.Text.Encoding]::ASCII.GetString($ms.ToArray())
    $split = $text -split "`r`n`r`n", 2
    $head = if ($split.Count -ge 2) { $split[0] } else { $text }
    $body = if ($split.Count -ge 2) { $split[1] } else { '' }
    $status = 'NO-STATUS'
    if ($head -match 'HTTP/1\.1 (\d{3})') { $status = $Matches[1] }
    $chunked = ($head -match 'Transfer-Encoding:\s*chunked')
    # A complete chunked body ends with the terminating zero-length chunk.
    $terminated = (-not $chunked) -or ($body -match '(^|\r\n)0\r?\n?\s*$')
    $jsonOk = $false
    $jlen = 0
    try {
      $json = $body | ConvertFrom-Json
      $jsonOk = $true
      if ($Path -like '*graph*' -and $null -ne $json.points) { $jlen = @($json.points).Count }
      elseif ($null -ne $json.mode) { $jlen = 1 }
    } catch { $jsonOk = $false }
    return ("c{0} {1,-14} {2,-9} {3,6}B {4,5}ms chunked={5} end={6} json={7} pts={8}" -f `
      $Idx, $Path, $status, $total, [int]$sw.Elapsed.TotalMilliseconds, $chunked, $terminated, $jsonOk, $jlen)
  } catch {
    return ("c{0} {1,-14} FAILED: {2}" -f $Idx, $Path, $_.Exception.Message)
  }
}

Write-Output ("--- {0} simultaneous connections, {1} / {2} ---" -f $Clients, $Path1, $Path2)

# Open all sockets first, THEN send: that is what a browser does with
# parallel fetches, and it is the case that overloads a single-slot server.
$conns = @()
for ($i = 0; $i -lt $Clients; $i++) {
  try {
    $c = New-Object System.Net.Sockets.TcpClient
    $c.ReceiveTimeout = 8000
    $c.SendTimeout = 8000
    $c.Connect($Ip, $Port)
    $conns += $c
  } catch {
    Write-Output ("c{0} CONNECT FAILED: {1}" -f $i, $_.Exception.Message)
  }
}
Write-Output ("opened {0} sockets" -f $conns.Count)

$paths = @()
for ($i = 0; $i -lt $conns.Count; $i++) {
  $paths += $(if ($i % 2 -eq 0) { $Path1 } else { $Path2 })
}

foreach ($i in 0..($conns.Count - 1)) {
  $req = "GET $($paths[$i]) HTTP/1.1`r`nHost: $Ip`r`nConnection: close`r`n`r`n"
  $b = [Text.Encoding]::ASCII.GetBytes($req)
  try { $conns[$i].GetStream().Write($b, 0, $b.Length) } catch { Write-Output ("c{0} WRITE FAILED: {1}" -f $i, $_.Exception.Message) }
}

$swAll = [System.Diagnostics.Stopwatch]::StartNew()
foreach ($i in 0..($conns.Count - 1)) {
  $s = $conns[$i].GetStream()
  $ms = New-Object System.IO.MemoryStream
  $buf = New-Object byte[] 8192
  $total = 0
  try {
    while ($true) {
      $n = $s.Read($buf, 0, $buf.Length)
      if ($n -le 0) { break }
      $ms.Write($buf, 0, $n)
      $total += $n
      if ($swAll.Elapsed.TotalSeconds -gt 20) { break }
    }
  } catch {
    Write-Output ("c{0} READ FAILED: {1}" -f $i, $_.Exception.Message)
  }
  $text = [System.Text.Encoding]::ASCII.GetString($ms.ToArray())
  $split = $text -split "`r`n`r`n", 2
  $head = if ($split.Count -ge 2) { $split[0] } else { $text }
  $body = if ($split.Count -ge 2) { $split[1] } else { '' }
  $status = 'NO-STATUS'
  if ($head -match 'HTTP/1\.1 (\d{3})') { $status = $Matches[1] }
  $chunked = ($head -match 'Transfer-Encoding:\s*chunked')
  $terminated = (-not $chunked) -or ($body -match '(^|\r\n)0\r?\n?\s*$')
  $jsonOk = $false
  $pts = 'n/a'
  try {
    $json = $body | ConvertFrom-Json
    $jsonOk = $true
    if ($null -ne $json.points) { $pts = @($json.points).Count }
  } catch { $jsonOk = $false }
  Write-Output ("c{0} {1,-14} {2,-9} {3,6}B chunked={4} end={5} json={6} pts={7}" -f `
    $i, $paths[$i], $status, $total, $chunked, $terminated, $jsonOk, $pts)
  $conns[$i].Close()
}
Write-Output ("total {0} ms" -f [int]$swAll.Elapsed.TotalMilliseconds)
