# Имитация слабого клиента С НАСТОЯЩИМ TCP-ПРОТИВОДАВЛЕНИЕМ.
#
# Предыдущий test_slow_client.ps1 читал медленно, но сокет на той же
# локальной сети: маршрутизатор подтверждает пакеты сразу, поэтому буфер
# отправки ESP НИКОГДА не заполнялся и write() не блокировался. Тест
# проходил при любом таймауте записи и ничего не доказывал.
#
# Здесь окно приёмника урезается до 1 КБ (ReceiveBufferSize) и клиент
# читает редко. Тогда окно TCP закрывается, давление доходит до ESP,
# его буфер отправки заполняется, и write() реально блокируется — ровно
# как у телефона на 2.4 ГГц в power-save.
#
# Печатает, сколько байт дошло и были ли обрывы.
param(
  [string]$Ip = '192.0.2.114',
  [string]$Path = '/app.js',
  [int]$RcvBuf = 1024,
  [int]$Slice = 128,
  [int]$SliceMs = 300,
  [int]$WaitSec = 120
)

$c = New-Object System.Net.Sockets.TcpClient
$c.NoDelay = $true
$c.ReceiveBufferSize = $RcvBuf
$c.Connect($Ip, 80)
Write-Output ("client receive buffer = {0} B, reading {1} B every {2} ms" -f $RcvBuf, $Slice, $SliceMs)
$s = $c.GetStream()
$s.ReadTimeout = 3000

$req = "GET $Path HTTP/1.1`r`nHost: $Ip`r`nAccept-Encoding: gzip`r`nConnection: close`r`n`r`n"
$r = [Text.Encoding]::ASCII.GetBytes($req)
$s.Write($r, 0, $r.Length)

$ms = New-Object System.IO.MemoryStream
$buf = New-Object byte[] $Slice
$sw = [Diagnostics.Stopwatch]::StartNew()
$lastData = Get-Date
$stalls = 0
while ($sw.Elapsed.TotalSeconds -lt $WaitSec) {
  try {
    $n = $s.Read($buf, 0, $buf.Length)
    if ($n -le 0) { break }
    $ms.Write($buf, 0, $n)
    $lastData = Get-Date
  } catch {
    $stalls++
    if (((Get-Date) - $lastData).TotalSeconds -gt 8) { break }
  }
  Start-Sleep -Milliseconds $SliceMs
}
$sw.Stop()
$c.Close()

$data = $ms.ToArray()
$i = -1
for ($k = 3; $k -lt $data.Length; $k++) {
  if ($data[$k] -eq 10 -and $data[$k-1] -eq 13 -and $data[$k-2] -eq 10 -and $data[$k-3] -eq 13) { $i = $k + 1; break }
}
$head = if ($i -lt 0) { '' } else { [Text.Encoding]::ASCII.GetString($data, 0, $i) }
$bodyLen = if ($i -lt 0) { 0 } else { $data.Length - $i }
$terminated = $false
if ($i -ge 0) {
  $tail = [Text.Encoding]::ASCII.GetString($data, [Math]::Max($i, $data.Length - 8), [Math]::Min(8, $data.Length - $i))
  $terminated = $tail -match "0`r`n`r`n$"
}
$rate = if ($sw.Elapsed.TotalSeconds -gt 0) { [int]($bodyLen / $sw.Elapsed.TotalSeconds) } else { 0 }
"received {0} body bytes in {1:N1}s ({2} B/s), read timeouts: {3}" -f $bodyLen, $sw.Elapsed.TotalSeconds, $rate, $stalls
"terminating chunk present: {0}" -f $terminated
if ($terminated) { "RESULT: PASS - transfer completed"; exit 0 }
"RESULT: FAIL - stream truncated (no terminating chunk)"
exit 1
