# Точный дамп ТЕЛА ответа с экранированием CR/LF.
# Нужен, чтобы увидеть кадры chunked-кодирования байт в байт: любая
# скрытая точка с запятой или лишний нулевой чанк сразу видны.
param(
  [Parameter(Mandatory = $true)][string]$Path,
  [string]$Ip = '192.0.2.114',
  [int]$Port = 80,
  [int]$WaitMs = 5000
)

$c = New-Object System.Net.Sockets.TcpClient
$c.Connect($Ip, $Port)
$s = $c.GetStream()
$s.ReadTimeout = 1500

$req = "GET $Path HTTP/1.1`r`nHost: $Ip`r`nConnection: close`r`n`r`n"
$r = [Text.Encoding]::ASCII.GetBytes($req)
$s.Write($r, 0, $r.Length)

$ms = New-Object System.IO.MemoryStream
$b = New-Object byte[] 4096
$deadline = (Get-Date).AddMilliseconds($WaitMs)
while ((Get-Date) -lt $deadline) {
  try { $n = $s.Read($b, 0, $b.Length); if ($n -le 0) { break }; $ms.Write($b, 0, $n) }
  catch { break }
}
$c.Close()

$data = $ms.ToArray()
$t = [Text.Encoding]::ASCII.GetString($data)
$i = $t.IndexOf("`r`n`r`n")
$bodyStart = if ($i -lt 0) { 0 } else { $i + 4 }
$body = $t.Substring($bodyStart)

Write-Output ("=== {0}: total {1} bytes, body {2} bytes ===" -f $Path, $data.Length, $body.Length)
Write-Output ("BODY: " + ($body -replace "`r", '<CR>' -replace "`n", '<LF>'))
Write-Output "--- chunk framing parsed ---"
# Разбираем chunked-поток вручную: размер, полезная нагрузка, порядок.
$pos = 0
$idx = 0
while ($pos -lt $body.Length -and $idx -lt 30) {
  $eol = $body.IndexOf("`n", $pos)
  if ($eol -lt 0) { Write-Output "  [trailing $($body.Length - $pos) bytes: $body]"; break }
  $sizeLine = $body.Substring($pos, $eol - $pos).Trim()
  $pos = $eol + 1
  $hex = $sizeLine -split ';' | Select-Object -First 1
  $len = 0
  $parsed = [int]::TryParse($hex, [Globalization.NumberStyles]::HexNumber, $null, [ref]$len)
  if (-not $parsed) { Write-Output "  [bad size line: '$sizeLine' at $pos]"; break }
  if ($len -eq 0) { Write-Output "  chunk #$idx : TERMINATOR (len=0)"; break }
  $payload = $body.Substring($pos, [Math]::Min($len, $body.Length - $pos))
  $show = if ($payload.Length -gt 70) { $payload.Substring(0, 70) + '...' } else { $payload }
  Write-Output ("  chunk #{0} : len={1} '{2}'" -f $idx, $len, $show)
  $pos += $len + 2
  $idx++
}

