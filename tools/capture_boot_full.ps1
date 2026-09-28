# Захват загрузочного лога ESP8266 с COM-порта.
#
# ПОРЯДОК ДЕЙСТВИЙ (критичен, иначе лог теряется):
#   1. Открыть порт и сразу отпустить линии DTR/RTS. Если этого не
#      сделать, цепь auto-reset держит ESP в состоянии сброса.
#   2. Подождать, пока CP210x поднимет UART, и очистить буфер.
#   3. Подать импульс по RTS = вывод EN = перезагрузка чипа.
#   4. Теперь читаем: видно ВСЁ, что печатает setup() с начала.
#
# ПОЧЕМУ НЕЛЬЗЯ ОТКРЫВАТЬ ПОРТ ПОСЛЕ ПРОШИВКИ:
# ESP к этому моменту уже отработал setup() (а он печатает баннер, NVS,
# датчики). Открытие порта позже даёт пустой лог и ложное впечатление,
# что прошивка молчит или зависла.
param(
  [string]$Port = 'COM7',
  [int]$Baud = 115200,
  [int]$Seconds = 12,
  [int]$SettleMs = 500
)

$sp = New-Object System.IO.Ports.SerialPort $Port, $Baud, None, 8, one
$sp.ReadTimeout = 150
$sp.WriteTimeout = 500
$sp.ReadBufferSize = 131072
# Линии ОТПУЩЕНЫ: DTR=GPIO0 вверх (нормальный режим), RTS=EN отпущен.
$sp.DtrEnable = $false
$sp.RtsEnable = $false
$sp.Open()

# Даём UART подняться, затем чистим накопившийся мусор.
Start-Sleep -Milliseconds 250
try { $sp.DiscardInBuffer() } catch { }
Start-Sleep -Milliseconds $SettleMs

# Импульс сброса по линии EN. CP210x + NodeMCU: RTS проходит через
# инвертор, поэтому asserted = RTS=true.
$sp.RtsEnable = $true
Start-Sleep -Milliseconds 100
$sp.RtsEnable = $false

$ms = New-Object System.IO.MemoryStream
$buf = New-Object byte[] 4096
$deadline = (Get-Date).AddSeconds($Seconds)
while ((Get-Date) -lt $deadline) {
  try {
    $n = $sp.Read($buf, 0, $buf.Length)
    if ($n -gt 0) { $ms.Write($buf, 0, $n) }
  } catch { }
  Start-Sleep -Milliseconds 20
}
$sp.Close()

$data = $ms.ToArray()
$text = [System.Text.Encoding]::ASCII.GetString($data)

Write-Output "----- device output -----"
Write-Output ($text -replace '[^\x20-\x7E\r\n]', '.')
Write-Output "----- markers -----"
foreach ($k in @('THERMOSTAT START','Firmware:','Safety:','NVS:','Settings:','Cycle history',
                 'DS18B20','Mode:','WebSocket','STEP:','S-OK','Exception','wdt reset',
                 'rst cause','Guru','Error')) {
  Write-Output ("{0,-18} {1}" -f $k, $(if ($text.Contains($k)) { 'YES' } else { '-' }))
}
Write-Output ("bytes: {0}" -f $data.Length)
