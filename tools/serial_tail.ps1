# Захват журнала ESP с ДОПИСЫВАНИЕМ в файл по мере поступления.
#
# serial_read.ps1 отдаёт файл только по завершении захвата, поэтому в нём
# нельзя посмотреть «что было 10 секунд назад», не дожидаясь конца. Для
# прогона AUD-02 это неприемлемо: событие снятия защёлки нужно увидеть сразу
# после того, как петля ожила, а ждать ещё минуту нельзя — устройство уже
# вернётся в NORMAL.
param(
  [string]$Serial = 'COM7',
  [int]$Seconds = 600,
  [string]$Out = "$env:TEMP\kilo\serial_tail.log",
  [int]$Baud = 115200
)
if (Test-Path $Out) { Remove-Item $Out -Force }
$sp = New-Object System.IO.Ports.SerialPort $Serial, $Baud, None, 8, one
$sp.ReadTimeout = 200
$sp.DtrEnable = $false
$sp.RtsEnable = $false
$sp.Open()
$fs = [System.IO.File]::Open($Out, [System.IO.FileMode]::Create,
                             [System.IO.FileAccess]::Write, [System.IO.FileShare]::ReadWrite)
$sw = [System.Diagnostics.Stopwatch]::StartNew()
$buf = New-Object byte[] 4096
while ($sw.Elapsed.TotalSeconds -lt $Seconds) {
  try {
    $n = $sp.Read($buf, 0, $buf.Length)
    if ($n -gt 0) { $fs.Write($buf, 0, $n); $fs.Flush() }
  } catch { }
  Start-Sleep -Milliseconds 40
}
$sp.Close()
$fs.Close()
Write-Output ("capture finished, {0} bytes -> {1}" -f (Get-Item $Out).Length, $Out)
