#pragma once

#include "esp_err.h"

typedef struct {
    // Distancia desde el transductor hasta el objetivo, en milímetros.
    int distance_mm;
    // Indicador T### de confianza del modo de salida serie estándar.
    int teach_confidence;
} mb7851_reading_t;

// Configura GPIO y UART, solicita un ciclo de medición y espera su trama.
// Devuelve ESP_OK con distancia válida, ESP_ERR_NOT_FOUND para R6500,
// ESP_ERR_INVALID_RESPONSE para una trama inválida o fuera de rango, y
// ESP_ERR_TIMEOUT si vence la espera sin una trama completa.
// El pin de trigger queda en bajo al salir.
esp_err_t mb7851_read_once(mb7851_reading_t *reading);
