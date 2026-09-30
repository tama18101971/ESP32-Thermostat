# Сырой HTTP-запрос с дампом байтов: видно кадры chunked-кодирования
# и то, чем на самом деле заканчивается ответ.
param(
  [string]$Path = '/api/graph',
  [string]$Ip = '192.0.2.114',
  [int]$Port = 80,
  [int]$WaitMs = 4000
)

$client = New-Object System.Net.Sockets.TcpClient
$client.Connect($Ip, $Port)
$stream = $client.GetStream()
$stream.ReadTimeout = 1500

$req = "GET $Path HTTP/1.1`r`nHost: $Ip`r`nConnection: close`r`n`r`n"
$bytes = [Text.Encoding]::ASCII.GetBytes($req)
$stream.Write($bytes, 0, $bytes.Length)

$ms = New-Object System.IO.MemoryStream
$buf = New-Object byte[] 4096
$deadline = (Get-Date).AddMilliseconds($WaitMs)
while ((Get-Date) -lt $deadline) {
  try {
    $n = $stream.Read($buf, 0, $buf.Length)
    if ($n -le 0) { break }
    $ms.Write($buf, 0, $n)
  } catch { break }
}
$client.Close()

$data = $ms.ToArray()
Write-Output ("=== {0} : {1} bytes ===" -f $Path, $data.Length)
$text = [Text.Encoding]::ASCII.GetString($data)
# Показываем начало и конец, среднюю часть обрезаем.
if ($text.Length -le 1400) {
  Write-Output $text
} else {
  Write-Output $text.Substring(0, 700)
  Write-Output ("... [{0} bytes omitted] ..." -f ($text.Length - 1400))
  Write-Output $text.Substring($text.Length - 700)
}
Write-Output "=== markers ==="
foreach ($k in @('Transfer-Encoding: chunked', 'Content-Length', '0\r', ']}', 'THERMOSTAT',
                 'HTTP/1.1 200', 'HTTP/1.1 4', 'HTTP/1.1 5', 'chunked')) {
  Write-Output ("{0,-28} {1}" -f $k, $(if ($text.Contains($k)) { 'YES' } else { '-' }))
}

