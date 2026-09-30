# Клиент исчезает ПОСЕРЕДИНЕ передачи, оставляя сокет в состоянии
# «подключён, но не читает» (окно закрыто, ничего не забирает).
#
# Пока идёт поток, HTTP не обслуживается: web::loop() не вызывает
# g_server.handleClient(). Значит застрявший поток — это недоступность всего
# остального интерфейса на все время, пока он жив.
#
# Проверяем, что устройство освобождает сокет быстро, и заодно снимаем
# нагрузку с TCP-стека: сокет закрывается РЕЗКО (RST, SetLinger 0), после
# чего доступForWrite() на некоторое время возвращает false, но connected()
# ещё какое-то время может оставаться истинным.
param(
  [string]$Ip = '192.0.2.114',
  [string]$Path = '/app.js',
  [int]$RcvBuf = 1024
)

function Wait-Http {
  param($Ip, [int]$Ms = 40000)
  $c = New-Object System.Net.Sockets.TcpClient
  $c.ReceiveBufferSize = 256
  $c.Connect($Ip, 80)
  $s = $c.GetStream()
  $s.ReadTimeout = 3000
  $r = [Text.Encoding]::ASCII.GetBytes("GET /api/ping HTTP/1.1`r`nHost: $Ip`r`nConnection: close`r`n`r`n")
  $s.Write($r, 0, $r.Length)
  $b = New-Object byte[] 64
  $deadline = (Get-Date).AddMilliseconds($Ms)
  while ((Get-Date) -lt $deadline) {
    try { if ($s.Read($b, 0, $b.Length) -gt 0) { $c.Close(); return $true } } catch { }
    Start-Sleep -Milliseconds 100
  }
  $c.Close()
  return $false
}

# --- Клиент открывает запрос, почти ничего не читает, потом исчезает ---
$c = New-Object System.Net.Sockets.TcpClient
$c.NoDelay = $true
$c.ReceiveBufferSize = $RcvBuf
$c.Connect($Ip, 80)
$s = $c.GetStream()
$s.ReadTimeout = 1000
$r = [Text.Encoding]::ASCII.GetBytes("GET $Path HTTP/1.1`r`nHost: $Ip`r`nAccept-Encoding: gzip`r`nConnection: close`r`n`r`n")
$s.Write($r, 0, $r.Length)
Start-Sleep -Milliseconds 700          # поток уже начался
try { $null = $s.Read((New-Object byte[] 8), 0, 8) } catch { }
$c.Client.LingerState = New-Object System.Net.Sockets.LingerOption($true, 0)
$c.Close()                             # резкий разрыв
"client closed the connection mid-transfer (RST)"

$t0 = Get-Date
$ok = Wait-Http -Ip $Ip -Ms 40000
$ms = [int]((Get-Date) - $t0).TotalMilliseconds

if (-not $ok) {
  "RESULT: FAIL - HTTP not served within 40 s after the client vanished"
  exit 1
}
"socket released after {0} ms" -f $ms
""
$bad = 0
if ($ms -lt 2000) { "PASS: HTTP free at once, the stream noticed the disconnect" }
elseif ($ms -lt 8000) { "WARN: HTTP blocked for {0} ms" -f $ms }
else { "FAIL: HTTP blocked for {0} ms - a vanished client can stall the UI" -f $ms; $bad = 1 }
exit $bad
