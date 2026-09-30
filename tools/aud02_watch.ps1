# Прогон проверки AUD-02 на стенде. Следит за состоянием и разбирает журнал
# устройства, чтобы ответ на «снялась ли защёлка» был из данных, а не на глаз.
param(
  [string]$Ip = '192.0.2.114',
  [int]$Seconds = 240
)
$logFile = "$env:TEMP\aud02.log"
if (Test-Path $logFile) { Remove-Item $logFile -Force }
$capSeconds = $Seconds + 60
$job = Start-Job -ScriptBlock {
  param($f, $sec)
  powershell -ExecutionPolicy Bypass -File E:\GitProjects\ESP-Thermostat\tools\serial_read.ps1 -Seconds $sec -Out $f
} -ArgumentList $logFile, $capSeconds
Start-Sleep -Seconds 4

"=== состояние устройства (раз в 5 с) ==="
$sw = [Diagnostics.Stopwatch]::StartNew()
$prevMode = ''
$prevLatch = $null
while ($sw.Elapsed.TotalSeconds -lt $Seconds) {
  try {
    $s = Invoke-RestMethod -Uri "http://$Ip/api/status" -TimeoutSec 4
    $line = ("t={0,4:N0}s mode={1,-13} online={2} relay={3,-5} forcedOff={4,-5} latchNoData={5,-5} phase={6}" -f `
      $sw.Elapsed.TotalSeconds, $s.mode, $s.sensors.onlineCount, $s.relay,
      $s.relayForcedOff, $s.relayLatchedNoData, $s.backup.phase)
    if ($line -match "mode=$prevMode" -and $s.relayLatchedNoData -eq $prevLatch) { }
    else { $line }
    $prevMode = $s.mode
    $prevLatch = $s.relayLatchedNoData
  } catch { ("t={0,4:N0}s  (устройство не отвечает)" -f $sw.Elapsed.TotalSeconds) }
  Start-Sleep -Seconds 5
}

Wait-Job $job -Timeout 120 | Out-Null
$log = (Receive-Job $job) -join "`n"
Remove-Job $job -Force
[System.IO.File]::WriteAllText($logFile, $log)

""
"=== ключевые строки журнала ==="
foreach ($pat in @('TEST: feed', 'relay lock set', 're-armed', 'SENSOR_BACKUP', 'recovery', 'Mode: SAFE', 'S-OK', 'wdt reset')) {
  $hits = $log -split "`n" | Where-Object { $_ -match [regex]::Escape($pat) }
  if ($hits) { "--- $pat ---"; $hits | Select-Object -First 4 } else { "--- $pat : нет ---" }
}
