# Полный дамп ответа вместе с заголовками: нужно, когда клиент жалуется на
# «соединение разорвано», а тело на самом деле пришло целиком.
param(
  [Parameter(Mandatory = $true)][string]$Path,
  [string]$Ip = '192.0.2.114',
  [int]$WaitMs = 4000
)
$c = New-Object System.Net.Sockets.TcpClient
$c.Connect($Ip, 80)
$s = $c.GetStream()
$s.ReadTimeout = 1500
$r = [Text.Encoding]::ASCII.GetBytes("GET $Path HTTP/1.1`r`nHost: $Ip`r`nConnection: close`r`n`r`n")
$s.Write($r, 0, $r.Length)
$ms = New-Object System.IO.MemoryStream
$b = New-Object byte[] 4096
$d = (Get-Date).AddMilliseconds($WaitMs)
$reason = 'eof'
while ((Get-Date) -lt $d) {
  try { $n = $s.Read($b, 0, $b.Length); if ($n -le 0) { $reason = 'eof'; break }; $ms.Write($b, 0, $n) }
  catch { $reason = $_.Exception.GetType().Name; break }
}
$c.Close()
Write-Output ("--- {0} : {1} bytes, read stopped by {2} ---" -f $Path, $ms.Length, $reason)
Write-Output ([Text.Encoding]::ASCII.GetString($ms.ToArray()) -replace "`r", '<CR>' -replace "`n", '<LF>')
