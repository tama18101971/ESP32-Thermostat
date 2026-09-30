param(
  [string]$Ip = '192.0.2.114',
  [string]$Serial = "COM7",
  [int]$Seconds = 40,
  [string]$Out = "$env:TEMP\kilo\serial.log"
)
$sp = New-Object System.IO.Ports.SerialPort $Serial, 115200, None, 8, one
$sp.ReadTimeout = 200
$sp.DtrEnable = $false
$sp.RtsEnable = $false
$sp.Open()
$ms = New-Object System.IO.MemoryStream
$buf = New-Object byte[] 4096
$deadline = (Get-Date).AddSeconds($Seconds)
while ((Get-Date) -lt $deadline) {
  try { $n = $sp.Read($buf, 0, $buf.Length); if ($n -gt 0) { $ms.Write($buf, 0, $n) } } catch { }
  Start-Sleep -Milliseconds 50
}
$sp.Close()
[System.IO.File]::WriteAllBytes($Out, $ms.ToArray())
$text = [System.Text.Encoding]::ASCII.GetString($ms.ToArray())
Write-Output ("captured {0} bytes" -f $ms.Length)
Write-Output ($text -replace '[^\x20-\x7E\r\n]', '.')

