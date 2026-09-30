# Нагрузочная проверка потоковой отдачи: много подряд запросов разных видов.
# Смотрим три вещи, которые ломаются по-разному:
#   * freeHeap не падает (утечка на каждый поток, например незакрытый File);
#   * ни один запрос не пропадает (залипший автомат не отпускает handleClient);
#   * /api/status продолжает отвечать (петля жива).
param(
  [string]$Ip = '192.0.2.114',
  [int]$Rounds = 12
)

$curl = "$env:SystemRoot\System32\curl.exe"
$tmp = "$env:TEMP\thermo_stress"
if (-not (Test-Path $tmp)) { New-Item -ItemType Directory -Path $tmp | Out-Null }

function Get-Heap() {
  try { [int](Invoke-RestMethod -Uri "http://$Ip/api/status" -TimeoutSec 8).system.freeHeap } catch { -1 }
}

$heap0 = Get-Heap
Write-Output ("freeHeap start = {0}" -f $heap0)
$bad = 0; $n = 0

for ($r = 1; $r -le $Rounds; $r++) {
  foreach ($p in @('/api/status', '/api/graph', '/api/graph/history', '/api/export', '/app.js', '/style.css', '/')) {
    $out = Join-Path $tmp 'x'
    $n++
    & $curl -sS -o $out --max-time 30 "http://$Ip$p" 2>$null
    $code = $LASTEXITCODE
    $size = if (Test-Path $out) { (Get-Item $out).Length } else { 0 }
    if ($code -ne 0 -or $size -le 0) {
      Write-Output ("  round {0,2} {1,-20} FAIL exit={2} size={3}" -f $r, $p, $code, $size)
      $bad++
    }
  }
  # Петля должна оставаться жива между раундами.
  $h = Get-Heap
  $alive = $h -gt 0
  Write-Output ("round {0,2}: {1} requests, freeHeap = {2}{3}" -f $r, $n, $h, $(if (-not $alive) { '  (device NOT RESPONDING)' }))
  if (-not $alive) { $bad++ }
}

$heap1 = Get-Heap
Write-Output ""
Write-Output ("freeHeap end   = {0}   delta = {1}" -f $heap1, ($heap1 - $heap0))
Write-Output ("requests       = {0}, failures = {1}" -f $n, $bad)
if ($bad -eq 0 -and $heap1 -gt ($heap0 - 2048)) { Write-Output 'PASS no leaks, no stuck stream' }
elseif ($bad -eq 0) { Write-Output ("WARN heap dropped by {0} bytes but no failures" -f ($heap0 - $heap1)) }
else { Write-Output 'FAIL' }
exit ($bad -gt 0)
