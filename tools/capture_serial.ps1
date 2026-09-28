# Захват сырых байт с COM-порта в файл.
# Нужен для диагностики цикла перезагрузки: читаем ВСЕ байты без
# фильтрации, чтобы потом определить реальную скорость и текст.
# Использование:  powershell -File tools/capture_serial.ps1 -Port COM7 -Seconds 20 -Out log.bin
param(
  [string]$Port = 'COM7',
  [int]$Baud = 115200,
  [int]$Seconds = 20,
  [string]$Out = 'log.bin'
)

$sp = New-Object System.IO.Ports.SerialPort $Port, $Baud, None, 8, one
$sp.ReadTimeout = 200
$sp.DtrEnable = $false
$sp.RtsEnable = $false
$sp.Open()

# Открытие порта дёргает DTR и может сбросить ESP через цепь auto-reset.
# Даём чипу стартовать и НЕ трогаем линии, чтобы поймать весь вывод.
$sw = [System.Diagnostics.Stopwatch]::StartNew()
$ms = New-Object System.IO.MemoryStream
$buf = New-Object byte[] 4096
while ($sw.Elapsed.TotalSeconds -lt $Seconds) {
  try {
    $n = $sp.Read($buf, 0, $buf.Length)
    if ($n -gt 0) { $ms.Write($buf, 0, $n) }
  } catch { }
  Start-Sleep -Milliseconds 50
}
$sp.Close()
$ms.Position = 0
[System.IO.File]::WriteAllBytes($Out, $ms.ToArray())
Write-Output ("captured {0} bytes -> {1}" -f $ms.Length, $Out)
