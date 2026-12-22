#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

#include "mb7851.h"

// esp_sleep_enable_timer_wakeup() recibe microsegundos. El tiempo empieza
// cuando termina el ciclo activo, no al comienzo de la medición.
#define SLEEP_INTERVAL_US (1ULL * 60ULL * 1000000ULL)

// El callback de Wi-Fi comunica a app_main si obtuvo IP o agotó reintentos.
#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAILED_BIT BIT1
#define WIFI_STOPPING_BIT BIT2
#define WIFI_MAX_RETRIES 3

static const char *TAG = "tank_sensor";
// Estado compartido entre el callback del event loop y la tarea app_main.
static EventGroupHandle_t s_wifi_events;
static int s_wifi_retries;
static bool s_wifi_started;
// La memoria RTC conserva este contador durante deep sleep. Un corte de
// alimentación lo reinicia; no se usa como identificador persistente.
RTC_DATA_ATTR static uint32_t s_boot_count;

// ESP-IDF llama este callback al iniciar/desconectar Wi-Fi y al obtener IP.
// No se realizan operaciones HTTP aquí: el callback solo inicia/reintenta la
// conexión y señala a app_main cuándo puede continuar o debe desistir.
static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id,
                               void *event_data)
{
    // La firma del callback exige estos argumentos; este flujo no los necesita.
    (void)arg;
    (void)event_data;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        // esp_wifi_start() solo pone en marcha el driver. La asociación con
        // el punto de acceso se solicita al recibir STA_START.
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        // esp_wifi_stop() también emite este evento. Durante el apagado
        // intencional no corresponde reintentar la conexión.
        if (xEventGroupGetBits(s_wifi_events) & WIFI_STOPPING_BIT) return;
        // Un fallo de asociación o una desconexión dispara el mismo evento.
        // Se limita la cantidad de reintentos para no quedar despiertos.
        if (s_wifi_retries < WIFI_MAX_RETRIES) {
            ++s_wifi_retries;
            ESP_LOGW(TAG, "Wi-Fi disconnected; retry %d/%d", s_wifi_retries,
                     WIFI_MAX_RETRIES);
            esp_wifi_connect();
        } else {
            xEventGroupSetBits(s_wifi_events, WIFI_FAILED_BIT);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        // Tener IP por DHCP es la condición para intentar el POST.
        s_wifi_retries = 0;
        xEventGroupSetBits(s_wifi_events, WIFI_CONNECTED_BIT);
    }
}

// Inicializa la pila de red y espera eventos hasta obtener IP, agotar los
// reintentos o alcanzar el límite absoluto de 20 segundos.
static esp_err_t wifi_connect(void)
{
    // Los arrays del driver tienen tamaños fijos. Detectamos parámetros
    // ausentes o demasiado largos antes de copiar para evitar truncamientos.
    if (CONFIG_TANK_WIFI_SSID[0] == '\0' ||
        strlen(CONFIG_TANK_WIFI_SSID) >= sizeof(((wifi_config_t *)0)->sta.ssid) ||
        strlen(CONFIG_TANK_WIFI_PASSWORD) >= sizeof(((wifi_config_t *)0)->sta.password)) {
        ESP_LOGE(TAG, "Configure a valid Wi-Fi SSID/password in menuconfig");
        return ESP_ERR_INVALID_ARG;
    }

    // El driver Wi-Fi usa NVS para su estado interno. Si la partición quedó
    // incompatible tras un cambio de configuración, se reinicializa.
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    if (err != ESP_OK) return err;
    // esp_netif crea la interfaz TCP/IP; el event loop distribuye WIFI_EVENT
    // e IP_EVENT al callback anterior.
    if ((err = esp_netif_init()) != ESP_OK) return err;
    if ((err = esp_event_loop_create_default()) != ESP_OK) return err;
    if (esp_netif_create_default_wifi_sta() == NULL) return ESP_FAIL;

    wifi_init_config_t init_config = WIFI_INIT_CONFIG_DEFAULT();
    if ((err = esp_wifi_init(&init_config)) != ESP_OK) return err;
    if ((err = esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                          wifi_event_handler, NULL)) != ESP_OK) return err;
    if ((err = esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                          wifi_event_handler, NULL)) != ESP_OK) return err;

    s_wifi_events = xEventGroupCreate();
    if (s_wifi_events == NULL) return ESP_ERR_NO_MEM;
    s_wifi_retries = 0;

    // Las credenciales vienen de menuconfig (sdkconfig local, ignorado por
    // Git). WIFI_AUTH_OPEN como umbral no desactiva la seguridad del AP:
    // permite asociarse tanto a redes abiertas como a redes protegidas.
    wifi_config_t config = {0};
    snprintf((char *)config.sta.ssid, sizeof(config.sta.ssid), "%s", CONFIG_TANK_WIFI_SSID);
    snprintf((char *)config.sta.password, sizeof(config.sta.password), "%s",
             CONFIG_TANK_WIFI_PASSWORD);
    config.sta.threshold.authmode = WIFI_AUTH_OPEN;

    if ((err = esp_wifi_set_mode(WIFI_MODE_STA)) != ESP_OK) return err;
    if ((err = esp_wifi_set_config(WIFI_IF_STA, &config)) != ESP_OK) return err;
    if ((err = esp_wifi_start()) != ESP_OK) return err;
    s_wifi_started = true;

    // La tarea queda bloqueada en FreeRTOS mientras el callback recibe los
    // eventos. El timeout protege el consumo si el AP o DHCP no responde.
    EventBits_t bits = xEventGroupWaitBits(s_wifi_events,
                                           WIFI_CONNECTED_BIT | WIFI_FAILED_BIT,
                                           pdFALSE, pdFALSE,
                                           pdMS_TO_TICKS(20000));
    if (bits & WIFI_CONNECTED_BIT) return ESP_OK;
    ESP_LOGE(TAG, "Wi-Fi failed or timed out");
    return ESP_ERR_TIMEOUT;
}

// Construye el cuerpo JSON y publica una medición ya validada. El endpoint
// debe responder HTTP 2xx; un 4xx/5xx se considera fallo del ciclo.
static esp_err_t post_reading(const mb7851_reading_t *reading)
{
    const char *url = CONFIG_TANK_ENDPOINT_URL;
    bool https = strncmp(url, "https://", 8) == 0;
    // Exigir el esquema evita que el cliente interprete una URL incompleta.
    if (!https && strncmp(url, "http://", 7) != 0) {
        ESP_LOGE(TAG, "Configure a full http:// or https:// endpoint URL");
        return ESP_ERR_INVALID_ARG;
    }

    // cJSON escapa correctamente device_id si contiene comillas u otros
    // caracteres especiales. No se calcula nivel de agua: se envía distancia.
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) return ESP_ERR_NO_MEM;
    cJSON_AddStringToObject(root, "device_id", CONFIG_TANK_DEVICE_ID);
    cJSON_AddStringToObject(root, "sensor", "MB7851");
    cJSON_AddNumberToObject(root, "distance_mm", reading->distance_mm);
    cJSON_AddNumberToObject(root, "teach_confidence", reading->teach_confidence);
    cJSON_AddNumberToObject(root, "boot_count", s_boot_count);
    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (body == NULL) return ESP_ERR_NO_MEM;

    // El bundle de CA de ESP-IDF verifica el certificado del servidor HTTPS.
    // En HTTP no hay TLS. El cliente limita sus esperas de red a 10 s.
    esp_http_client_config_t config = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 10000,
        .crt_bundle_attach = https ? esp_crt_bundle_attach : NULL,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == NULL) {
        cJSON_free(body);
        return ESP_ERR_NO_MEM;
    }
    esp_http_client_set_header(client, "Content-Type", "application/json");
    // El cliente utiliza body durante perform(); se libera recién después
    // de cerrar el cliente para conservar válido el buffer del POST.
    esp_http_client_set_post_field(client, body, strlen(body));
    esp_err_t err = esp_http_client_perform(client);
    if (err == ESP_OK) {
        int status = esp_http_client_get_status_code(client);
        ESP_LOGI(TAG, "POST response: HTTP %d", status);
        if (status < 200 || status >= 300) err = ESP_FAIL;
    } else {
        ESP_LOGE(TAG, "POST failed: %s", esp_err_to_name(err));
    }
    esp_http_client_cleanup(client);
    cJSON_free(body);
    return err;
}

// Se ejecuta tanto tras un POST exitoso como ante cualquier fallo. Deep sleep
// reinicia CPU y periféricos; al despertar vuelve a ejecutarse app_main().
static void sleep_now(void)
{
    // El driver Wi-Fi debe detenerse antes de pedir el modo de bajo consumo.
    if (s_wifi_started) {
        xEventGroupSetBits(s_wifi_events, WIFI_STOPPING_BIT);
        esp_wifi_stop();
    }
    esp_err_t err = esp_sleep_enable_timer_wakeup(SLEEP_INTERVAL_US);
    if (err != ESP_OK) {
        // Sin temporizador no habría próximo intento. Reiniciar es preferible
        // a quedarse activo indefinidamente con el Wi-Fi apagado.
        ESP_LOGE(TAG, "Cannot configure sleep timer: %s", esp_err_to_name(err));
        esp_restart();
    }
    ESP_LOGI(TAG, "Deep sleep for 1 minute");
    esp_deep_sleep_start();
}

// Cada despertar de deep sleep es un nuevo arranque. La secuencia es:
// medición -> Wi-Fi/IP -> POST -> deep sleep. Los errores de lectura permiten
// completar los ciclos configurados; solo se publica si el último es válido.
void app_main(void)
{
    ++s_boot_count;
    ESP_LOGI(TAG, "Boot #%" PRIu32 " (wakeup cause %d)", s_boot_count,
             esp_sleep_get_wakeup_cause());

    mb7851_reading_t reading;
    esp_err_t err = ESP_ERR_TIMEOUT;
    // El MB7851 filtra entre ciclos; cinco disparos permiten que la salida
    // siga un cambio brusco de superficie. Solo se publica el último ciclo.
    // Un ciclo sin objetivo o con una trama inválida no impide intentar los
    // ciclos restantes. Solo el resultado final puede publicarse.
    for (int i = 0; i < CONFIG_TANK_RANGE_CYCLES; ++i) {
        err = mb7851_read_once(&reading);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Range cycle %d/%d: %s", i + 1,
                     CONFIG_TANK_RANGE_CYCLES, esp_err_to_name(err));
            // Un fallo de configuración o del driver no mejora reintentando.
            if (err != ESP_ERR_NOT_FOUND && err != ESP_ERR_INVALID_RESPONSE &&
                err != ESP_ERR_TIMEOUT) break;
        }
    }
    if (err == ESP_OK) {
        err = wifi_connect();
        if (err == ESP_OK) {
            err = post_reading(&reading);
        }
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Cycle finished without a report: %s", esp_err_to_name(err));
    }
    sleep_now();
}
