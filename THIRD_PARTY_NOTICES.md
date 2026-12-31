# Сторонние компоненты / Third-party notices

[PolyForm Noncommercial](LICENSE) применяется только к авторской части программы.
Условия ниже сохраняются независимо от способа получения проекта. Отдельное
разрешение на коммерческое использование авторского кода не заменяет эти лицензии.

## Исходники в дереве

* **GyverFilters и GyverRelay.** Copyright (c) 2018 AlexGyver.
  [Исходный набор](https://github.com/AlexGyver/GyverLibs/tree/46f2f7783d14561a7d30e65b59420c02dbaf91ce)
  и [MIT](LICENSES/GyverLibs.txt). Относится к файлам kalman.h, median3.h,
  GyverRelay.cpp и GyverRelay.h в test/test_algorithm_equivalence/ref/ и к
  перенесённым фрагментам в src/filters/filters.h и src/thermostat/thermostat.h.
  В тестовом заголовке тип dT изменён с int16_t на uint16_t. Также сохранены
  MIT-уведомления отдельных проектов [GyverRelay 2.1](LICENSES/GyverRelay.txt)
  и [GyverFilters 3.2](LICENSES/GyverFilters.txt), Copyright (c) 2021 Alex.
* **ESP8266WebServer** из Arduino ESP8266 3.1.2, включая локальное ограничение
  размера запроса. [Описание изменения](src/port/vendor/ESP8266WebServer/README.local.md),
  [LGPL-2.1-or-later](src/port/vendor/ESP8266WebServer/LICENSE). Имена авторов
  и дополнительные условия отдельных файлов сохранены в заголовках.
* **ld/eagle.flash.4m.ld** меняет границу файловой системы в
  [скрипте для ESP8266](https://github.com/esp8266/Arduino/blob/3.1.2/tools/sdk/ld/eagle.flash.4m3m.ld).
  Сохранены [условия SDK](LICENSES/ESP8266-SDK.txt) и
  [лицензия ядра](LICENSES/LGPL-2.1.txt). Используйте скрипт только для ESP8266.
* Если в копии присутствуют служебные материалы .agents/skills, для материалов
  Matt Pocock действует [MIT](LICENSES/Matt-Pocock.txt), для исходного шаблона
  show-me от HumanLayer — [MIT](LICENSES/HumanLayer.txt). Для frontend-design
  и webapp-testing сохранены собственные LICENSE и LICENSE.txt (Apache-2.0).
  Эти материалы не нужны для сборки.

## Библиотеки, подключаемые при сборке

Тексты в [LICENSES](LICENSES) следует передавать вместе с применимыми
уведомлениями. Для LGPL важны также условия пересборки. Состав по платформам
и ограничения для бинарных поставок приведены в [отчёте](docs/LICENSE_AUDIT_RU.md).

| Компонент | Условия и уведомления |
| --- | --- |
| Arduino ESP8266, Arduino ESP32, DallasTemperature | [LGPL 2.1](LICENSES/LGPL-2.1.txt), с учётом заголовков отдельных файлов |
| OneWire | [Jim Studt, Dallas Semiconductor и другие участники](LICENSES/OneWire.txt) |
| ESPAsyncWebServer, AsyncTCP | [LGPL 3](LICENSES/LGPL-3.0.txt) и [GPL 3](LICENSES/GPL-3.0.txt). Copyright 2016–2026 Hristo Gochkov, Mathieu Carbou, Emil Muratov, Will Miles. BackPort_SHA1Builder — Apache-2.0, Copyright (C) 2006-2015 ARM Limited, Copyright 2024 Espressif Systems (Shanghai) PTE LTD |
| MQTT и встроенный lwmqtt | Joël Gähwiler, [MIT 2015](LICENSES/MQTT.txt) и [MIT 2017](LICENSES/lwmqtt.txt) |
| NimBLE-Arduino и Apache Mynewt | [Apache 2.0](LICENSES/NimBLE-Arduino.txt), [NOTICE библиотеки](LICENSES/NimBLE-NOTICE.txt), [условия Mynewt](LICENSES/Mynewt.txt), [NOTICE Mynewt](LICENSES/Mynewt-NOTICE.txt) |
| Части NimBLE | [TinyCrypt и micro-ecc](LICENSES/TinyCrypt.txt), [queue.h](LICENSES/queue.h.txt), [os_mbuf.c](LICENSES/os_mbuf.c.txt), CRC32 Gary S. Brown. В файлах ble_aes_ccm, ble_ead и отдельных заголовках ble_esp указано Unlicense OR CC0-1.0 |
| Компоненты ESP-IDF | [FreeRTOS](LICENSES/freertos.txt), [lwIP](LICENSES/esp-lwip.txt), [protobuf-c](LICENSES/protobuf-c.txt), [Mbed TLS](LICENSES/mbedtls.txt), [wpa_supplicant](LICENSES/wpa.txt) |
| GCC runtime | [GPL 3](LICENSES/GPL-3.0.txt) с [GCC Runtime Library Exception 3.1](LICENSES/GCC-exception.txt) для применимых файлов |
| Unity (только тесты) | [MIT](LICENSES/Unity.txt) |
