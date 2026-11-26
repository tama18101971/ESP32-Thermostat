# Synthetic API fixtures

Все данные синтетические и предназначены для локального прототипа. Ни одна запись не получена от физического термостата. MAC/ROM, SSID, IP, имена устройств и пароль точки доступа вымышлены; `SYNTHETIC-REDACTED` — демонстрационная строка, не учётные данные устройства. Токены в fixtures отсутствуют.

## Сценарии

| Scenario / files | HTTP route and expected UI behavior |
|---|---|
| `status-boot.json` | `/api/status` при инициализации; показывать загрузку, не normal. |
| `status-normal-heating.json`, `ws-normal.json` | NORMAL и relay ON; live температурные значения и нагрев. |
| `status-idle.json` | NORMAL и relay OFF при валидных показаниях; это штатное ожидание. |
| `status-backup.json`, `ws-backup.json` | SENSOR BACKUP; показывать резервную фазу, оценку и age последнего измерения; температура не live. |
| `status-safe.json` | SAFE MODE, no data latch, relay off; critical alert имеет приоритет. |
| `status-no-data.json` | Канал виден, но текущий read invalid, второй канал отсутствует; не подставлять ноль. |
| `status-ota-locked.json` | OTA lock и relay forced off; действия отопления не имитировать. |
| `settings.json`, `sensors.json`, `ble.json`, `schedule.json`, `history.json` | REST read snapshots для страниц climate/sensors/schedule/history. |
| `graph.json`, `graph-history.json` | `/api/graph` (centi°C и uptime) и `/api/graph/history` (hour buckets; последняя точка без данных). |
| `wifi.json`, `mqtt.json`, `ping.json`, `export.json` | Системная панель, ping и attachment body. |
| `wifi-scan-started.json` → `wifi-scan-done.json` | Два ответа `/api/wifi/scan`: HTTP 202 then HTTP 200. Массив пустых результатов отличается от `error-scan-failed.json`. |
| `ws-refresh.json` → `ws-normal.json` | Handshake refresh hint затем регулярный text data frame. REST `/api/status` обновить на hint. |
| `write-*-accepted.json` | Реальные response bodies после команд. Ответ accepted отображается как pending; затем GET readback. Для reboot/factory reset HTTP 202; settings/schedule/MQTT/BLE и AP в своих handler status как указано в `02_HTTP_API.md`. |
| `error-*.json` | Ответные тела для auth, origin, busy queue/stream, validation lookup, body size, OTA state и scan failure. HTTP код сопоставлен ниже. |

## HTTP status mapping для fixtures

| Fixture | HTTP |
|---|---:|
| `error-unauthorized.json` | 401 |
| `error-forbidden-origin.json` | 403 |
| `error-bad-source.json` | 400 |
| `error-unknown-mac.json` | 404 |
| `error-update-in-progress.json` | 409 |
| `error-body-too-large.json` | 413 |
| `error-queue-busy.json`, `error-stream-busy.json` | 503 |
| `error-scan-failed.json` | 200 (scan error payload) |

Детали rejected bodies и route-specific errors находятся в `02_HTTP_API.md` и `openapi.yaml`.

## Мультиклиентный и reconnect demo

1. Оба клиента открывают одинаковый REST snapshot, затем WS.
2. Клиент A отправляет допустимый PUT и получает `accepted:true`.
3. Mock state применяет изменение с небольшой задержкой; клиент B видит его при периодическом GET, A делает readback.
4. При потере WS mock перестаёт выдавать frames; UI помечает последний кадр stale, переходит к polling и ограничивает повторные запросы.
5. На повторном handshake приходит `ws-refresh.json`, после чего клиент перечитывает status и синхронизируется.

В фактическом API нет автора write, revision, ACK или persistent event log. Mock не добавляет такие поля к API bodies. Для полной спецификации используйте [`../12_MOCK_API_SPECIFICATION.md`](../12_MOCK_API_SPECIFICATION.md).
