# Проверка потоковых ответов настоящим HTTP-клиентом (curl).
# Именно curl ловит обрыв передачи: он, в отличие от «сырого» чтения сокета,
# считает неполный файл ошибкой (код 18) и проверяет, что завершающий кадр
# chunked-потока дошёл. Прошлые версии этого скрипта читали сокет напрямую
# и были слишком снисходительны: видели полный документ там, где curl видел
# обрыв.
param(
  [string]$Ip = '192.0.2.114',
  [switch]$Gzip,
  [switch]$Quiet
)

$curl = "$env:SystemRoot\System32\curl.exe"
$tmp = "$env:TEMP\thermo_dl"
if (-not (Test-Path $tmp)) { New-Item -ItemType Directory -Path $tmp | Out-Null }

$targets = @(
  @{ name = '/api/status';         file = 'status.json'; json = $true },
  @{ name = '/api/graph';          file = 'graph.json';  json = $true },
  @{ name = '/api/graph/history';  file = 'ghist.json';  json = $true },
  @{ name = '/api/export';         file = 'export.json'; json = $true },
  @{ name = '/';                   file = 'index.html';  json = $false },
  @{ name = '/app.js';             file = 'app.js';      json = $false },
  @{ name = '/style.css';          file = 'style.css';   json = $false }
)

$pass = 0; $fail = 0
foreach ($t in $targets) {
  $out = Join-Path $tmp $t.file
  if (Test-Path $out) { Remove-Item $out -Force }
  $args = @('-sS', '-o', $out, '--max-time', '40',
            '-w', 'HTTP=%{http_code} BYTES=%{size_download} TIME=%{time_total} ENC=%{content_type}')
  if ($Gzip) { $args += @('-H', 'Accept-Encoding: gzip', '--compressed') }
  $args += "http://$Ip$($t.name)"
  $res = & $curl @args 2>&1
  $code = $LASTEXITCODE
  $size = if (Test-Path $out) { (Get-Item $out).Length } else { 0 }
  $note = ''
  $ok = $false

  if ($code -ne 0) { $note = "curl exit=$code" }
  elseif ($size -le 0) { $note = 'empty body' }
  elseif ($t.json) {
    try { $j = Get-Content $out -Raw | ConvertFrom-Json; $ok = $true
          $note = if ($j.PSObject.Properties.Name -contains 'count') { "valid JSON count=$($j.count)" } else { 'valid JSON' } }
    catch { $note = "invalid JSON: $($_.Exception.Message)" }
  } else {
    $ok = $true
    $note = 'body received'
  }

  if ($ok) { $pass++ } else { $fail++ }
  if (-not $Quiet) {
    "{0,-20} exit={1,-3} {2,7} bytes  {3}  {4}" -f $t.name, $code, $size, $res, $note
  } else {
    "{0,-20} exit={1,-3} {2,7} bytes  {3}" -f $t.name, $code, $size, $note
  }
}
if (-not $Quiet) { "" }
"passed=$pass failed=$fail"
exit ($fail -gt 0)
