# Tank sensor · ESP32-C3 Super Mini

Proyecto en C compilado con ESP-IDF 6.1.1. Cada arranque (incluido el despertar por temporizador) dispara lecturas del MaxBotix MB7851, recibe el resultado por UART, envía la última mediante HTTP POST y entra en **deep sleep** durante 30 minutos. La lectura y la conexión Wi-Fi usan eventos de los drivers, con tiempos máximos para no quedar despierto indefinidamente.

## Pinout de la ESP32-C3 Super Mini

Vista de la **cara de componentes**, con el conector **USB-C arriba**. Cada fila representa dos pads enfrentados; la posición 1 es la más cercana al USB. Esta distribución corresponde a la Super Mini de 16 pads del [esquema de referencia](https://www.th3dstudio.com/wp-content/uploads/2024/05/ESP32-C3-SuperMini-datasheet.pdf#page=2); comprobá las etiquetas impresas en tu placa antes de cablear, porque hay variantes.

| Posición desde el USB | Lado izquierdo | Lado derecho |
| ---: | --- | --- |
| 1 | `5V` (VBUS del USB) | **`GPIO5`** — RX de `UART1` para el TX del MB7851 |
| 2 | **`GND`** — masa común | `GPIO6` |
| 3 | **`3V3`** — alimentación del MB7851 | `GPIO7` |
| 4 | **`GPIO4`** — trigger del MB7851 | `GPIO8` — pin de arranque y LED en muchas variantes |
| 5 | `GPIO3` | `GPIO9` — pin de arranque y botón BOOT en muchas variantes |
| 6 | `GPIO2` — pin de arranque (*strapping*) | `GPIO10` |
| 7 | `GPIO1` | `GPIO20` — UART0 RX habitual |
| 8 | `GPIO0` | `GPIO21` — UART0 TX habitual |

Aunque el esquema rotule `RX` en `GPIO20`, la matriz de GPIO del ESP32-C3 permite asignar `GPIO5` como RX de `UART1`, como hace este firmware. `GPIO18` y `GPIO19` están conectados al USB nativo y no aparecen en estas dos hileras. La lógica de los GPIO es de **3,3 V**; el pad `5V` no es una entrada serie de 5 V.

## Cableado

| MB7851 | ESP32-C3 Super Mini | Función |
| --- | --- | --- |
| Pin 4 `FREERUN/TRIGGER` (verde) | GPIO4 | Pulso alto de 1 ms; bajo en reposo |
| Pin 5 `TX` (azul) | GPIO5 (`UART1 RX`) | Datos serie TTL 9600 8N1 |
| Pin 6 `V+` (rojo) | 3V3 | Alimentación del sensor |
| Pin 7 `GND` | GND | Masa común |
| Pin 2 `AE` | Sin conectar | Modo serie TTL normal |

Colocá una resistencia **10 kΩ entre el pin 4 del sensor y GND**. Mantiene el trigger bajo mientras el ESP está en reset o deep sleep y evita lecturas continuas. Colocá **10 µF y 100 nF en paralelo entre V+ y GND**, cerca del sensor. Confirmá que el regulador de 3,3 V de tu placa soporte el pico de 27 mA del sensor además de los picos de la ESP32-C3. No conectes una salida serie de 5 V directamente al GPIO de la ESP. Si alimentás el sensor con 5 V, usá un adaptador de nivel en su TX.

Los GPIO4/5 pueden estar compartidos con JTAG en el chip; este firmware los usa como GPIO/UART después del arranque. El sensor permanece alimentado durante el sueño (~1,6 mA a 3,3 V); para reducir también ese consumo haría falta un interruptor de alimentación externo y ajustar el tiempo de arranque.

## Configuración

Desde una terminal con ESP-IDF exportado:

```powershell
idf.py set-target esp32c3
idf.py menuconfig
```

En **Tank sensor** configurá SSID, contraseña, URL completa del endpoint REST y, si querés, un identificador de dispositivo. Por defecto se hacen **cinco ciclos disparados** y se informa el último, porque el filtrado interno del MB7851 puede tardar hasta cinco ciclos en estabilizarse después de un cambio brusco; podés ajustar esa cantidad en el mismo menú. Se admiten `http://` y `https://`; para HTTPS se usa el bundle de certificados de ESP-IDF. No cargues secretos en el repositorio: `sdkconfig` está ignorado.

```powershell
idf.py --no-ccache -B build\idf61 build
idf.py --no-ccache -B build\idf61 -p COMx flash monitor
```

El POST envía `Content-Type: application/json`:

```json
{"device_id":"tank-c3","sensor":"MB7851","distance_mm":1234,"teach_confidence":100,"boot_count":1}
```

`distance_mm` es la distancia entre el sensor y la superficie, **no** la altura de agua. `R6500` indica que no se detectó un objetivo y no se publica. El código espera la trama estándar `R#### T###\r`; si el sensor fue configurado para información avanzada habrá que adaptar el parser.

El temporizador de 30 minutos se inicia al terminar cada intento, por lo que el período entre mediciones incluye el tiempo activo. Si no hay lectura válida, Wi-Fi o respuesta HTTP 2xx, se registra el fallo y se vuelve a dormir; el siguiente intento ocurre tras otros 30 minutos. `boot_count` sobrevive a deep sleep, pero no a un corte de alimentación.

## Referencias

- [Datasheet oficial XL-TankSensor-WR](https://maxbotix.com/pages/xl-tanksensor-wr-datasheet) (pinout, tiempos y formato serie).
- [Pinout y esquema de referencia ESP32-C3 Super Mini](https://www.th3dstudio.com/wp-content/uploads/2024/05/ESP32-C3-SuperMini-datasheet.pdf#page=2).
- [Sleep modes, ESP32-C3, ESP-IDF 5.4](https://docs.espressif.com/projects/esp-idf/en/v5.4/esp32c3/api-reference/system/sleep_modes.html).
