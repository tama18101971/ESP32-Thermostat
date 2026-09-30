# Проверка [AUD-03] + 6d94f6c на одном стенде, без самообмана.
#
# Первая версия этой проверки спрашивала /api/ping во время передачи и
# concludesилась, что петля жива. Это была самообманка: пока идёт поток,
# web::loop() НЕ вызывает g_server.handleClient() (см. ниже), поэтому любой
# HTTP-запрос — и /api/ping в том числе — физически не может быть обслужен.
# Пинги отвечали только после того, как передача закончилась, и измеряли
# совсем не то.
#
# Как надо: живость петли измеряется по ЖУРНАЛУ УСТРОЙСТВА, где петля сама
# пишет о разрыве прохода ([BUG-026], порог TH_LOOP_GAP_REPORT_MS = 3 с) и о
# блокировке реле (Safety: relay lock). Ни того, ни другого быть не должно.
#
# Честно про цену: во время потока HTTP не обслуживается, то есть запросы
# стоят в очереди. Это не регрессия плана (6d94f6c был последовательным по
# построению), и на практике незаметно: 29 КБ gzip на 2.4 ГГц уходят за единицы
# секунд. Но назвать это «петля жива, потому что отвечает /api/ping» нельзя.
#
# Сценарий клиента максимально враждебный: окно приёмника 1 КБ и чтение
# 128 байт раз в 300 мс — настоящее TCP-противодавление, а не «медленно
# читаем сокет в той же сети» (такой тест давления не создаёт и проходит при
# любом таймауте; именно он скрыл дефект с TH_HTTP_STREAM_WRITE_MS = 500).
param(
  [string]$Ip = '192.0.2.114',
  [string]$Path = '/app.js',
  [int]$RcvBuf = 1024,
  [int]$Slice = 128,
  [int]$SliceMs = 300,
  [int]$WaitSec = 150
)

# --- Запись журнала в файл, параллельно с передачей ---
$logFile = "$env:TEMP\weak_link.log"
if (Test-Path $logFile) { Remove-Item $logFile -Force }
$job = Start-Job -ScriptBlock {
  param($f)
  powershell -ExecutionPolicy Bypass -File E:\GitProjects\ESP-Thermostat\tools\serial_read.ps1 -Seconds 200 -Out $f
} -ArgumentList $logFile
Start-Sleep -Seconds 4

# --- Медленная передача ---
$c = New-Object System.Net.Sockets.TcpClient
$c.NoDelay = $true
$c.ReceiveBufferSize = $RcvBuf
$c.Connect($Ip, 80)
$s = $c.GetStream()
$s.ReadTimeout = 2000
$req = "GET $Path HTTP/1.1`r`nHost: $Ip`r`nAccept-Encoding: gzip`r`nConnection: close`r`n`r`n"
$r = [Text.Encoding]::ASCII.GetBytes($req)
$s.Write($r, 0, $r.Length)

$ms = New-Object System.IO.MemoryStream
$buf = New-Object byte[] $Slice
$sw = [Diagnostics.Stopwatch]::StartNew()
while ($sw.Elapsed.TotalSeconds -lt $WaitSec) {
  try { $n = $s.Read($buf, 0, $buf.Length); if ($n -le 0) { break }; $ms.Write($buf, 0, $n) } catch { }
  Start-Sleep -Milliseconds $SliceMs
}
$sw.Stop()
$c.Close()

$data = $ms.ToArray()
$i = -1
for ($k = 3; $k -lt $data.Length; $k++) {
  if ($data[$k] -eq 10 -and $data[$k-1] -eq 13 -and $data[$k-2] -eq 10 -and $data[$k-3] -eq 13) { $i = $k + 1; break }
}
$tail = if ($i -ge 0) { [Text.Encoding]::ASCII.GetString($data, [Math]::Max($i, $data.Length - 8), [Math]::Min(8, $data.Length - $i)) } else { '' }
$complete = ($tail -match "0`r`n`r`n$")
$bodyLen = if ($i -lt 0) { 0 } else { $data.Length - $i }
$rate = if ($sw.Elapsed.TotalSeconds -gt 0) { [int]($bodyLen / $sw.Elapsed.TotalSeconds) } else { 0 }

# --- Журнал устройства ---
Wait-Job $job -Timeout 220 | Out-Null
$log = (Receive-Job $job) -join "`n"
Remove-Job $job -Force

$gaps   = ([regex]::Matches($log, 'loop gap|loop stalled')).Count
$locks  = ([regex]::Matches($log, 'relay lock|relay forced OFF')).Count
$aborts = ([regex]::Matches($log, 'aborted|not reading|stopped reading')).Count

""
"=== результат ==="
"client          : window {0} B, {1} B / {2} ms" -f $RcvBuf, $Slice, $SliceMs
"transfer        : {0} body bytes in {1:N1}s = {2} B/s" -f $bodyLen, $sw.Elapsed.TotalSeconds, $rate
"complete        : {0}" -f $complete
"loop gap in log : {0}  (должно быть 0)" -f $gaps
"relay lock      : {0}  (должно быть 0)" -f $locks
"stream aborts   : {0}  (должно быть 0)" -f $aborts
""
$bad = 0
if (-not $complete) { "FAIL передача оборвана"; $bad++ }
if ($gaps   -gt 0)   { "FAIL петля простаивала дольше 3 с"; $bad++ }
if ($locks  -gt 0)   { "FAIL реле было заблокировано watchdog'ом"; $bad++ }
if ($aborts -gt 0)   { "FAIL поток обрывался"; $bad++ }
if ($bad -eq 0) { "PASS: и петля жива, и файл доставлен целиком" }
exit $bad
