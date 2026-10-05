# Проверка потоковых ответов: полнота, валидность JSON и побайтовое
# совпадение файлов с исходниками. Именно эта проверка ловит обрыв
# потока на середине — внешне он выглядит как HTTP 200.
param(
  [string]$Ip = '192.0.2.114',
  [int]$WaitMs = 15000
)

$ErrorActionPreference = 'Continue'
$pass = 0; $fail = 0

function Get-Raw([string]$path, [bool]$gzip) {
  $c = New-Object System.Net.Sockets.TcpClient
  $c.Connect($script:Ip, 80)
  $s = $c.GetStream(); $s.ReadTimeout = 2000
  $enc = if ($gzip) { "`r`nAccept-Encoding: gzip" } else { "" }
  $req = "GET $path HTTP/1.1`r`nHost: $script:Ip$enc`r`nConnection: close`r`n`r`n"
  $r = [Text.Encoding]::ASCII.GetBytes($req)
  $s.Write($r, 0, $r.Length)
  $ms = New-Object System.IO.MemoryStream
  $b = New-Object byte[] 8192
  $deadline = (Get-Date).AddMilliseconds($script:WaitMs)
  while ((Get-Date) -lt $deadline) {
    try { $n = $s.Read($b, 0, $b.Length); if ($n -le 0) { break }; $ms.Write($b, 0, $n) } catch { break }
  }
  $c.Close()
  $raw = $ms.ToArray()
  $i = -1
  # Разделитель заголовков и тела — CRLFCRLF, то есть 13,10,13,10.
  for ($k = 3; $k -lt $raw.Length; $k++) {
    if ($raw[$k] -eq 10 -and $raw[$k-1] -eq 13 -and $raw[$k-2] -eq 10 -and $raw[$k-3] -eq 13) { $i = $k + 1; break }
  }
  $head = if ($i -lt 0) { [Text.Encoding]::ASCII.GetString($raw) } else { [Text.Encoding]::ASCII.GetString($raw, 0, $i) }
  $body = if ($i -lt 0) { @() } else { $raw[$i..($raw.Length - 1)] }
  # Response framing: either chunked (Transfer-Encoding) or a fixed body size
  # (Content-Length). Both are valid; what is NOT valid is neither one, and
  # that is exactly what a browser hangs on while curl reads it happily.
  $chunked = ($head -match 'Transfer-Encoding:\s*chunked')
  $payload = if ($chunked) { Decode-Chunked $body } else { $body }
  # Deterministic truncation check. Without it a short body is only noticed by
  # a timing accident: the read loop below dies on the first gap longer than
  # ReadTimeout, and the reported byte count then depends on where it stopped.
  # Seen 05.10.2026 on a 157115-byte app.js: reported 51904 bytes. Comparing
  # against the declared length makes the verdict independent of timing.
  $declared = if ($head -match 'Content-Length:\s*(\d+)') { [int]$Matches[1] } else { $null }
  $short = $false
  if (-not $chunked -and $null -ne $declared -and $body.Count -ne $declared) { $short = $true }
  [pscustomobject]@{ Head = $head; Body = $body; Payload = $payload; Chunked = $chunked; Declared = $declared; Short = $short }
}

# Разбор chunked-потока в байты. Возвращает $null, если поток оборван
# (завершающего кадра нет или обещанных байт больше, чем пришло).
function Decode-Chunked([byte[]]$body) {
  $out = New-Object System.IO.MemoryStream
  $pos = 0
  while ($pos -lt $body.Length) {
    $eol = -1
    for ($k = $pos; $k -lt $body.Length; $k++) { if ($body[$k] -eq 10) { $eol = $k; break } }
    if ($eol -lt 0) { return $null }   # нет LF после размера = поток оборван
    $line = [Text.Encoding]::ASCII.GetString($body, $pos, $eol - $pos).Trim()
    $hex = ($line -split ';')[0]
    $len = 0
    if (-not [int]::TryParse($hex, [Globalization.NumberStyles]::HexNumber, $null, [ref]$len)) { return $null }
    $pos = $eol + 1
    if ($len -eq 0) { return $out.ToArray() }   # завершающий кадр
    if ($pos + $len -gt $body.Length) { return $null }   # обещан больше, чем есть
    $out.Write($body, $pos, $len)
    $pos += $len + 2
  }
  return $null   # завершающего кадра не было
}

function Test-Json([string]$name, [string]$path) {
  $r = Get-Raw $path $false
  $body = $r.Payload
  if ($null -eq $body) { Write-Output ("FAIL {0,-18} chunked stream TRUNCATED" -f $name); $script:fail++; return }
  $txt = [Text.Encoding]::UTF8.GetString($body)
  try { $j = $txt | ConvertFrom-Json } catch { Write-Output ("FAIL {0,-18} invalid JSON: {1}" -f $name, $_.Exception.Message); $script:fail++; return }
  $extra = ""
  if ($j.PSObject.Properties.Name -contains 'count') { $extra = "count=$($j.count)" }
  if ($j.PSObject.Properties.Name -contains 'mode') { $extra = "mode=$($j.mode)" }
  Write-Output ("OK   {0,-18} {1,6} bytes  chunks ok  {2}" -f $name, $body.Length, $extra)
  $script:pass++
}

function Test-File([string]$name, [string]$path, [string]$local) {
  foreach ($gz in @($false, $true)) {
    $r = Get-Raw $path $gz
    $body = $r.Payload
    $tag = if ($gz) { 'gzip' } else { 'plain' }
    if ($null -eq $body) { Write-Output ("FAIL {0,-18} {1} chunked stream TRUNCATED" -f $name, $tag); $script:fail++; continue }
    $encHdr = if ($r.Head -match 'Content-Encoding:\s*(\S+)') { $Matches[1] } else { 'none' }
    $expectGz = $gz
    $haveGz = $encHdr -eq 'gzip'
    if ($haveGz -ne $expectGz) { Write-Output ("FAIL {0,-18} {1} Content-Encoding={2}, expected {3}" -f $name, $tag, $encHdr, $(if($expectGz){'gzip'}else{'none'})); $script:fail++; continue }
    if ($haveGz) {
      # .NET Framework не знает GZipStream.ReadAllBytes — распаковываем циклом.
      $in = [IO.MemoryStream]::new($body)
      $gz = [IO.Compression.GZipStream]::new($in, [IO.Compression.CompressionMode]::Decompress)
      $o = [IO.MemoryStream]::new()
      $tbuf = New-Object byte[] 8192
      while (($got = $gz.Read($tbuf, 0, $tbuf.Length)) -gt 0) { $o.Write($tbuf, 0, $got) }
      $gz.Dispose(); $in.Dispose()
      $body = $o.ToArray()
    }
    $src = [IO.File]::ReadAllBytes((Join-Path (Split-Path -Parent $PSScriptRoot) $local))
    if ($r.Short) {
      Write-Output ("FAIL {0,-18} {1} body truncated: got {2} bytes, Content-Length says {3}" -f $name, $tag, $r.Body.Count, $r.Declared)
      $script:fail++; continue
    }
    $h1 = [BitConverter]::ToString((New-Object Security.Cryptography.SHA256Managed).ComputeHash($body)).Replace('-','')
    $h2 = [BitConverter]::ToString((New-Object Security.Cryptography.SHA256Managed).ComputeHash($src)).Replace('-','')
    if ($h1 -ne $h2) { Write-Output ("FAIL {0,-18} {1} content differs! got {2} bytes sha {3}, expected sha {4}" -f $name, $tag, $body.Length, $h1.Substring(0,12), $h2.Substring(0,12)); $script:fail++ }
    else { Write-Output ("OK   {0,-18} {1} {2,6} bytes  sha {3} matches" -f $name, $tag, $body.Length, $h1.Substring(0,12)); $script:pass++ }
  }
}

Write-Output "=== JSON endpoints (chunked) ==="
Test-Json 'api/status'        '/api/status'
Test-Json 'api/graph'         '/api/graph'
Test-Json 'api/graph/history' '/api/graph/history'
Test-Json 'api/export'        '/api/export'
Write-Output "=== UI files (chunked, byte-exact) ==="
Test-File 'index.html' '/'           'data\index.html'
Test-File 'app.js'     '/app.js'     'data\app.js'
Test-File 'style.css'  '/style.css'  'data\style.css'
Write-Output ""
Write-Output ("passed={0} failed={1}" -f $pass, $fail)

