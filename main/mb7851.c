#include "mb7851.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

// Cableado propuesto: el pin 4 del sensor recibe el pulso de trigger y el
// pin 5 del sensor (TX) alimenta únicamente el RX de UART1 de la ESP.
#define SENSOR_TRIGGER_GPIO GPIO_NUM_4
#define SENSOR_RX_GPIO GPIO_NUM_5
#define SENSOR_UART UART_NUM_1
// El MB7851 tarda ~487 ms en emitir el resultado tras un disparo; se deja
// margen para planificación del RTOS y recepción serie sin esperar sin límite.
#define READ_TIMEOUT_MS 1600

static const char *TAG = "mb7851";
// La configuración de GPIO4 persiste entre las lecturas de un mismo arranque.
// La variable se reinicia al despertar de deep sleep junto con el resto de RAM.
static bool s_trigger_configured;

// Interpreta una trama estándar completa, sin el CR final. No modifica
// reading si no contiene una distancia válida.
static esp_err_t parse_frame(const char *frame, size_t len, mb7851_reading_t *reading)
{
    // R#### representa milímetros y T### la confianza del modo "teach".
    // El sensor usa CR como terminador; la máquina de estados lo quita.
    if (len != 10 || frame[0] != 'R' || frame[5] != ' ' || frame[6] != 'T') {
        return ESP_ERR_INVALID_RESPONSE;
    }
    // Se verifican los siete caracteres numéricos antes de convertirlos.
    // Evita aceptar una línea parcial, dañada o de otro modo de salida.
    const int digit_positions[] = {1, 2, 3, 4, 7, 8, 9};
    for (size_t i = 0; i < sizeof(digit_positions) / sizeof(digit_positions[0]); ++i) {
        char c = frame[digit_positions[i]];
        if (c < '0' || c > '9') {
            return ESP_ERR_INVALID_RESPONSE;
        }
    }
    // Conversión decimal sin sscanf ni memoria dinámica.
    int distance = (frame[1] - '0') * 1000 + (frame[2] - '0') * 100 +
                   (frame[3] - '0') * 10 + (frame[4] - '0');
    // El mínimo informado es 50 mm. R6500 significa "sin objetivo";
    // las lecturas por encima de 5000 mm tampoco están garantizadas.
    if (distance == 6500) return ESP_ERR_NOT_FOUND;
    if (distance < 50 || distance > 5000) return ESP_ERR_INVALID_RESPONSE;
    reading->distance_mm = distance;
    reading->teach_confidence = (frame[7] - '0') * 100 +
                                (frame[8] - '0') * 10 + (frame[9] - '0');
    return ESP_OK;
}

esp_err_t mb7851_read_once(mb7851_reading_t *reading)
{
    // La API no puede escribir el resultado si el llamador no pasó buffer.
    if (reading == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    // Pin 4 bajo = sensor detenido. Este firmware no habilita retención del
    // GPIO4 durante deep sleep; en ese estado y durante el arranque el pin
    // puede quedar en alta impedancia. La resistencia externa de 10 kΩ a GND
    // fija el nivel bajo incluso antes de que empiece a ejecutarse el código.
    esp_err_t err;
    if (!s_trigger_configured) {
        gpio_config_t trigger_config = {
            .pin_bit_mask = 1ULL << SENSOR_TRIGGER_GPIO,
            .mode = GPIO_MODE_OUTPUT,
            .pull_up_en = GPIO_PULLUP_DISABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        err = gpio_config(&trigger_config);
        if (err != ESP_OK) return err;
        s_trigger_configured = true;
    }
    err = gpio_set_level(SENSOR_TRIGGER_GPIO, 0);
    if (err != ESP_OK) return err;

    // El MB7851 usa 9600 baudios, 8 bits, sin paridad ni control de flujo.
    // El pin 2 del sensor debe quedar sin conectar para salida TTL normal.
    const uart_config_t uart_config = {
        .baud_rate = 9600,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    err = uart_param_config(SENSOR_UART, &uart_config);
    if (err != ESP_OK) return err;
    // Solo se asigna RX: el comando de medición es un pulso GPIO, no un
    // mensaje UART. TX/RTS/CTS permanecen sin asignar.
    err = uart_set_pin(SENSOR_UART, UART_PIN_NO_CHANGE, SENSOR_RX_GPIO,
                       UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    if (err != ESP_OK) return err;

    // El driver guarda bytes en su buffer y publica UART_DATA en esta cola.
    // app_main espera eventos; no consulta el puerto en un bucle ocupado.
    QueueHandle_t uart_events = NULL;
    err = uart_driver_install(SENSOR_UART, 256, 0, 10, &uart_events, 0);
    if (err != ESP_OK) return err;

    // Puede quedar un ciclo iniciado antes de que el ESP tomara el GPIO
    // (sobre todo al alimentar ambos dispositivos juntos). Se espera más
    // que un período de ~512 ms y se descartan sus bytes/eventos para no
    // atribuir una medición anterior al pulso que sigue.
    vTaskDelay(pdMS_TO_TICKS(600));
    uart_flush_input(SENSOR_UART);
    xQueueReset(uart_events);

    // Alto durante 1 ms: supera el mínimo de 20 µs del datasheet. Volver a
    // bajo evita que el sensor pase a modo de lectura continua.
    gpio_set_level(SENSOR_TRIGGER_GPIO, 1);
    esp_rom_delay_us(1000);
    gpio_set_level(SENSOR_TRIGGER_GPIO, 0);

    // Acumulamos caracteres desde 'R' hasta CR. El plazo absoluto impide
    // que ruido serie o un sensor desconectado mantengan despierta la placa.
    char frame[32];
    size_t used = 0;
    size_t received_bytes = 0;
    uint8_t first_bytes[16];
    size_t first_bytes_len = 0;
    int64_t deadline = esp_timer_get_time() + READ_TIMEOUT_MS * 1000LL;
    err = ESP_ERR_TIMEOUT;

    while (esp_timer_get_time() < deadline) {
        // xQueueReceive bloquea la tarea hasta un evento o el plazo. Se
        // redondea hacia arriba para no usar cero ticks cerca del vencimiento.
        int64_t remaining_us = deadline - esp_timer_get_time();
        TickType_t wait_ticks = pdMS_TO_TICKS((remaining_us + 999) / 1000);
        if (wait_ticks == 0) wait_ticks = 1;
        uart_event_t event;
        if (xQueueReceive(uart_events, &event, wait_ticks) != pdTRUE) break;

        // Tras perder bytes no se puede confiar en una trama parcial.
        if (event.type == UART_FIFO_OVF || event.type == UART_BUFFER_FULL) {
            uart_flush_input(SENSOR_UART);
            xQueueReset(uart_events);
            err = ESP_ERR_INVALID_RESPONSE;
            goto done;
        }
        if (event.type != UART_DATA) continue;

        // Un evento puede cubrir más bytes que el array temporal: se intenta
        // consumir lo anunciado por el driver en bloques de hasta 64 bytes.
        size_t pending = event.size;
        uint8_t data[64];
        while (pending > 0) {
            int n = uart_read_bytes(SENSOR_UART, data,
                                    pending < sizeof(data) ? pending : sizeof(data), 0);
            if (n <= 0) {
                err = ESP_ERR_INVALID_RESPONSE;
                goto done;
            }
            pending -= (size_t)n;
            for (int i = 0; i < n; ++i) {
                ++received_bytes;
                if (first_bytes_len < sizeof(first_bytes)) {
                    first_bytes[first_bytes_len++] = data[i];
                }
                char c = (char)data[i];
                // 'R' resincroniza aunque haya basura antes de la trama.
                // CR cierra la trama; cualquier otro carácter se acumula
                // mientras no exceda la capacidad del buffer local.
                if (c == 'R') {
                    used = 0;
                    frame[used++] = c;
                } else if (c == '\r') {
                    // Una trama completa termina este intento, incluso cuando
                    // el sensor informa que no encontró un objetivo.
                    if (used > 0) {
                        err = parse_frame(frame, used, reading);
                        goto done;
                    }
                } else if (used > 0 && used < sizeof(frame)) {
                    frame[used++] = c;
                } else if (used > 0) {
                    err = ESP_ERR_INVALID_RESPONSE;
                    goto done;
                }
            }
        }
    }

done:
    // La limpieza es común a todos los resultados. El GPIO se deja bajo para
    // que el MB7851 no inicie otro ciclo mientras conectamos Wi-Fi o dormimos.
    gpio_set_level(SENSOR_TRIGGER_GPIO, 0);
    uart_driver_delete(SENSOR_UART);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "distance=%d mm confidence=%d", reading->distance_mm,
                 reading->teach_confidence);
    } else {
        ESP_LOGW(TAG, "range reading: %s (%u UART bytes)",
                 esp_err_to_name(err), (unsigned)received_bytes);
        if (first_bytes_len > 0) {
            char hex[sizeof(first_bytes) * 3];
            size_t offset = 0;
            for (size_t i = 0; i < first_bytes_len; ++i) {
                offset += (size_t)snprintf(hex + offset, sizeof(hex) - offset,
                                           "%02X%s", first_bytes[i],
                                           i + 1 < first_bytes_len ? " " : "");
            }
            ESP_LOGW(TAG, "first UART bytes (hex): %s", hex);
        }
    }
    return err;
}
