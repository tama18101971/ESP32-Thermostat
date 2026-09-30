# Проверка [AUD-04]: настройки, ждущие debounce, должны пережить перезагрузку.
#
# Раньше POST /api/reboot отвечал HTTP 200 «сохранено», но записывал только
# состояние реле: настройки в debounce и история молча пропадали. Пользователь
# нажимал «Перезагрузить» именно затем, чтобы ничего не потерять, и получал
# обратное. Ровно это и проверяем: меняем уставку, перезагружаемся, сверяем.
param(
  [string]$Ip = '192.0.2.114',
  [string]$Token,
  [double]$SetTo,
  [double]$Restore
)

function Set-Setpoint([double]$v) {
  $body = '{"setpoint":' + $v.ToString('0.00', [Globalization.CultureInfo]::InvariantCulture) + '}'
  $h = @{ 'X-Auth-Token' = $Token; 'Content-Type' = 'application/json' }
  Invoke-RestMethod -Method Put -Uri "http://$Ip/api/settings" -Headers $h -Body $body -TimeoutSec 10
}

function Get-Setpoint() {
  (Invoke-RestMethod -Uri "http://$Ip/api/status" -TimeoutSec 10).setpoint
}

$before = Get-Setpoint
Write-Output ("before      setpoint = {0}" -f $before)

$r = Set-Setpoint $SetTo
Write-Output ("PUT {0}     -> {1}" -f $SetTo, ($r | ConvertTo-Json -Compress))
Start-Sleep -Milliseconds 500
$justAfter = Get-Setpoint
Write-Output ("in RAM      setpoint = {0}" -f $justAfter)

# Reboot и немедленная запись: важно успеть раньше, чем пройдёт debounce.
$h = @{ 'X-Auth-Token' = $Token }
$sw = [Diagnostics.Stopwatch]::StartNew()
Invoke-RestMethod -Method Post -Uri "http://$Ip/api/reboot" -Headers $h -TimeoutSec 5 | Out-Null
$sw.Stop()
Write-Output ("reboot request took {0} ms (device is gone from now on)" -f $sw.ElapsedMilliseconds)

# Ждём новую загрузку.
$deadline = (Get-Date).AddSeconds(150)
$up = -1
while ((Get-Date) -lt $deadline) {
  Start-Sleep -Seconds 3
  try {
    $p = Invoke-RestMethod -Uri "http://$Ip/api/ping" -TimeoutSec 4
    if ($p.uptime -lt 120) { $up = $p.uptime; break }
  } catch { }
}
if ($up -lt 0) { Write-Output 'device did not come back'; exit 1 }
Write-Output ("back after reboot, uptime = {0}s" -f $up)
Start-Sleep -Seconds 5

$after = Get-Setpoint
Write-Output ("after boot  setpoint = {0}" -f $after)
if ([Math]::Abs($after - $SetTo) -lt 0.01) {
  Write-Output ("PASS [AUD-04] setpoint {0} survived the reboot" -f $SetTo)
} else {
  Write-Output ("FAIL [AUD-04] setpoint was {0}, expected {1} - LOST" -f $after, $SetTo)
}

if ($Restore -gt 0 -and [Math]::Abs($after - $Restore) -gt 0.01) {
  $r = Set-Setpoint $Restore
  Start-Sleep -Seconds 7
  Write-Output ("restored    setpoint = {0}" -f (Get-Setpoint))
}
