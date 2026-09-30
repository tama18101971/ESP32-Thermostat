# Проверка [AUD-03]: клиент, который читает МЕДЛЕННО, не должен держать
# петлю дольше порога. До правки отдача шла целиком внутри обработчика,
# writeChunked() ждал готовности сокета на КАЖДУЮ порцию, и суммарно проход
# loop() растягивался далеко за TH_SAFETY_LOOP_TIMEOUT_MS = 15 с: watchdog
# гасил реле, то есть медленный клиент из сети выключал отопление.
#
# Сценарий: открываем сокет, читаем по одному фрагменту с паузой, имитируя
# канал 1-2 КБ/с. Параллельно опрашиваем /api/ping и замеряем, сколько
# ответов пришло и за какое время. Отдельная проверка — состояние реле и
# защёлки: relayForcedOff обязан остаться false.
param(
  [string]$Ip = '192.0.2.114',
  [int]$Path = 0,            # 0 = все по очереди
  [int]$SliceMs = 250,       # пауза между чтениями
  [int]$Slice = 200          # сколько байт брать за раз
)

$paths = if ($Path -eq 0) { @('/api/graph', '/api/graph/history', '/api/export', '/app.js') } else { @($paths[$Path]) }
if ($Path -ne 0) { $paths = $args[0] }

foreach ($p in $paths) {
  # --- 1. Медленно читаем поток ---
  $c = New-Object System.Net.Sockets.TcpClient
  $c.Connect($Ip, 80)
  $s = $c.GetStream()
  $s.ReadTimeout = 1000
  $req = "GET $p HTTP/1.1`r`nHost: $Ip`r`nAccept-Encoding: gzip`r`nConnection: close`r`n`r`n"
  $r = [Text.Encoding]::ASCII.GetBytes($req)
  $s.Write($r, 0, $r.Length)

  $sw = [Diagnostics.Stopwatch]::StartNew()
  $total = 0
  $buf = New-Object byte[] $Slice
  $polls = 0; $maxGapMs = 0
  $last = Get-Date
  while ($sw.Elapsed.TotalSeconds -lt 90) {
    # Параллельный опрос: если петля занята отдачей, /api/ping не ответит.
    try {
      $ping = Invoke-RestMethod -Uri "http://$Ip/api/ping" -TimeoutSec 2
      $now = Get-Date
      $gap = [int]($now - $last).TotalMilliseconds
      if ($gap -gt $maxGapMs) { $maxGapMs = $gap }
      $last = $now
      $polls++
    } catch { }
    try { $n = $s.Read($buf, 0, $buf.Length); if ($n -le 0) { break }; $total += $n }
    catch { }
    Start-Sleep -Milliseconds $SliceMs
  }
  $sw.Stop()
  $c.Close()

  # --- 2. Состояние безопасности после потока ---
  $forced = 'n/a'
  try {
    $s2 = Invoke-RestMethod -Uri "http://$Ip/api/status" -TimeoutSec 5
    $forced = "relayForcedOff=$($s2.relayForcedOff) latchNoData=$($s2.relayLatchedNoData) mode=$($s2.mode)"
  } catch { $forced = "status unreachable: $_" }

  $rate = if ($sw.Elapsed.TotalSeconds -gt 0) { [int]($total / $sw.Elapsed.TotalSeconds) } else { 0 }
  "{0,-20} {1,7} bytes in {2,6:N1}s ({3,6} B/s)  /api/ping answered {4,3}x  max gap {5,5} ms  {6}" -f `
    $p, $total, $sw.Elapsed.TotalSeconds, $rate, $polls, $maxGapMs, $forced
  if ($maxGapMs -gt 3000) { Write-Output "   !! loop gap > 3000 ms - watchdog could have tripped" }
  if ($polls -lt 3) { Write-Output "   !! /api/ping answered fewer than 3 times - loop was blocked" }
}
