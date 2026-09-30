# Сколько байт РЕАЛЬНО уходит по проводу при запросе с Accept-Encoding: gzip.
#
# 6d94f6c починил «интерфейс грузится с 20-го рефреша» в первую очередь
# сжатием: app.js 97 КБ -> 29 КБ. Если Content-Encoding потерялся, браузер
# получает 97 КБ по слабому каналу — и симптом возвращается, хотя весь
# остальной код отдачи в порядке. Проверяем размер на проводе, а не размер
# файла на диске: --compressed искажает size_download.
param(
  [string]$Ip = '192.0.2.114',
  [string]$Path = '/app.js'
)
$curl = "$env:SystemRoot\System32\curl.exe"
$tmp = "$env:TEMP\gz_probe.bin"

function Probe([bool]$askGzip, [string]$path) {
  if (Test-Path $tmp) { Remove-Item $tmp -Force }
  $a = @('-sS', '-o', $tmp, '--max-time', '60', '-D', '-',
         '-w', "WIRE=%{size_download} TIME=%{time_total} SPEED=%{speed_download}`n")
  if ($askGzip) { $a += @('-H', 'Accept-Encoding: gzip') }
  $a += "http://$Ip$path"
  $out = & $curl @a 2>&1 | Out-String
  $wire = if ($out -match 'WIRE=(\d+)') { [int]$Matches[1] } else { -1 }
  $enc  = if ($out -match '(?im)^Content-Encoding:\s*(\S+)') { $Matches[1] } else { '-' }
  $cc   = if ($out -match '(?im)^Cache-Control:\s*(.+?)\r?$') { $Matches[1].Trim() } else { '-' }
  $tag  = if ($askGzip) { 'gzip asked' } else { 'no gzip   ' }
  "{0,-12} {1,-11} wire={2,7} B  Content-Encoding={3,-5} Cache-Control={4}" -f $path, $tag, $wire, $enc, $cc
}

Write-Output "--- what the browser actually asks for (app.js?v=... has the ?v= query) ---"
Probe $true  '/app.js'
Probe $false '/app.js'
Write-Output ""
Write-Output "--- versioned URL, as index.html references it ---"
Probe $true  '/app.js?v=1.0.7'
Probe $false '/app.js?v=1.0.7'
Write-Output ""
Write-Output "--- other UI files ---"
Probe $true '/style.css?v=1.0.5'
Probe $true '/'
$sz = (Get-Item "$env:TEMP\gz_probe.bin" -ErrorAction SilentlyContinue).Length
Write-Output ""
Write-Output ("plain size on disk: app.js = {0} B" -f (Get-Item 'data\app.js').Length)
