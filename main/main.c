#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>

#include "esp_wifi.h"
#include "esp_system.h"
#include "nvs_flash.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "protocol_examples_common.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"

#include "esp_log.h"
#include "mqtt_client.h"
#include "driver/temperature_sensor.h"
#include "driver/gpio.h"

static const char *TAG = "MQTT_INTEGRADO_RTOS";

// ============================================================================
// Configuración de Credenciales de ThingSpeak
// ============================================================================
#define TS_BROKER_URI       "mqtt://mqtt3.thingspeak.com:1883"
#define TS_CLIENT_ID        "IDYwGSMkOzIgERQMCzIMBCM"
#define TS_USERNAME         "IDYwGSMkOzIgERQMCzIMBCM"
#define TS_PASSWORD         "TPMPe1DxTYbncbV/0dAkO7gE"
#define TS_CHANNEL_ID       "3607059"

// Pin GPIO digital controlado remotamente (ej. LED externo en GPIO4)
#define CONTROL_GPIO_PIN    GPIO_NUM_4

// Intervalo de publicación en field1 (>= 15 s para cuenta gratuita de ThingSpeak)
#define PUBLISH_INTERVAL_MS 20000

#define MQTT_CONNECTED_BIT  BIT0
#define MAX_PAYLOAD_LEN     512

typedef struct {
    char payload[MAX_PAYLOAD_LEN];
} mqtt_rx_msg_t;

static esp_mqtt_client_handle_t client = NULL;
static temperature_sensor_handle_t temp_sensor = NULL;
static EventGroupHandle_t mqtt_event_group = NULL;
static QueueHandle_t rx_queue = NULL;

static void inicializar_perifericos(void)
{
    // 1. Sensor interno de temperatura del silicio del chip ESP32-C6 (-10 a 80 °C, precisión ±1 °C, sin sensor externo)
    temperature_sensor_config_t temp_cfg = TEMPERATURE_SENSOR_CONFIG_DEFAULT(-10, 80);
    ESP_ERROR_CHECK(temperature_sensor_install(&temp_cfg, &temp_sensor));
    ESP_ERROR_CHECK(temperature_sensor_enable(temp_sensor));

    // 2. Pin GPIO de salida digital para actuador/LED
    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << CONTROL_GPIO_PIN),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&io_conf));
    ESP_ERROR_CHECK(gpio_set_level(CONTROL_GPIO_PIN, 0));

    ESP_LOGI(TAG, "Periféricos listos: Sensor Temperatura interno + Salida GPIO %d", CONTROL_GPIO_PIN);
}

static int parsear_comando_field(const char *payload, const char *nombre_campo)
{
    char patron_json_str[32];
    char patron_json_num[32];
    char patron_url[32];

    snprintf(patron_json_str, sizeof(patron_json_str), "\"%s\":\"", nombre_campo);
    const char *pos = strstr(payload, patron_json_str);
    if (pos != NULL) {
        pos += strlen(patron_json_str);
        if (*pos == '1') return 1;
        if (*pos == '0') return 0;
    }

    snprintf(patron_json_num, sizeof(patron_json_num), "\"%s\":", nombre_campo);
    pos = strstr(payload, patron_json_num);
    if (pos != NULL) {
        pos += strlen(patron_json_num);
        while (*pos == ' ' || *pos == '\"') pos++;
        if (*pos == '1') return 1;
        if (*pos == '0') return 0;
    }

    snprintf(patron_url, sizeof(patron_url), "%s=", nombre_campo);
    pos = strstr(payload, patron_url);
    if (pos != NULL) {
        pos += strlen(patron_url);
        if (*pos == '1') return 1;
        if (*pos == '0') return 0;
    }

    return -1;
}

/**
 * Tarea FreeRTOS 1 (Publicador):
 * Espera a que el cliente MQTT esté conectado y publica la temperatura del ESP32-C6
 * en el campo 1 (field1) del canal cada 20 segundos.
 */
static void tarea_publicador_freertos(void *pvParameters)
{
    (void)pvParameters;
    char topic[64];
    char payload[96];
    snprintf(topic, sizeof(topic), "channels/%s/publish", TS_CHANNEL_ID);

    while (1) {
        // Esperar hasta estar conectado al broker sin consumir CPU (bloqueo eficiente)
        xEventGroupWaitBits(mqtt_event_group, MQTT_CONNECTED_BIT, pdFALSE, pdTRUE, portMAX_DELAY);

        float temp_c = 0.0f;
        ESP_ERROR_CHECK(temperature_sensor_get_celsius(temp_sensor, &temp_c));

        snprintf(payload, sizeof(payload), "field1=%.2f&status=ChipTemp_ESP32C6_RTOS", temp_c);
        int msg_id = esp_mqtt_client_publish(client, topic, payload, 0, 0, 0);
        ESP_LOGI(TAG, "[PUB Task] Temperatura interna chip C6=%.2f °C publicada en %s (msg_id=%d)", temp_c, topic, msg_id);

        vTaskDelay(pdMS_TO_TICKS(PUBLISH_INTERVAL_MS));
    }
}

/**
 * Tarea FreeRTOS 2 (Suscriptor / Control GPIO):
 * Recibe los mensajes entrantes desde la cola de FreeRTOS, parsea field2 (comando remoto
 * dedicado al GPIO) o field1, y controla el pin digital en paralelo al publicador.
 */
static void tarea_suscriptor_gpio_freertos(void *pvParameters)
{
    (void)pvParameters;
    mqtt_rx_msg_t msg;

    while (1) {
        if (xQueueReceive(rx_queue, &msg, portMAX_DELAY) == pdTRUE) {
            ESP_LOGI(TAG, "[SUB Task] Procesando payload: %s", msg.payload);

            // Priorizamos field2 para comandos de actuador (así field1 queda libre para temperatura),
            // pero si no viene field2 también aceptamos field1=1 / field1=0.
            int cmd = parsear_comando_field(msg.payload, "field2");
            const char *origen = "field2";
            if (cmd == -1) {
                cmd = parsear_comando_field(msg.payload, "field1");
                origen = "field1";
            }

            if (cmd == 1) {
                gpio_set_level(CONTROL_GPIO_PIN, 1);
                ESP_LOGI(TAG, "[SUB Task] %s=1 -> GPIO %d ENCENDIDO", origen, CONTROL_GPIO_PIN);
            } else if (cmd == 0) {
                gpio_set_level(CONTROL_GPIO_PIN, 0);
                ESP_LOGI(TAG, "[SUB Task] %s=0 -> GPIO %d APAGADO", origen, CONTROL_GPIO_PIN);
            } else {
                ESP_LOGI(TAG, "[SUB Task] Actualización de telemetría recibida (sin cambio de GPIO).");
            }
        }
    }
}

static void mqtt_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data)
{
    (void)handler_args;
    (void)base;
    esp_mqtt_event_handle_t event = event_data;

    switch ((esp_mqtt_event_id_t)event_id) {
        case MQTT_EVENT_CONNECTED: {
            ESP_LOGI(TAG, "Conectado al Broker de ThingSpeak (modo Pub/Sub simultáneo).");
            xEventGroupSetBits(mqtt_event_group, MQTT_CONNECTED_BIT);

            char sub_topic[128];
            snprintf(sub_topic, sizeof(sub_topic), "channels/%s/subscribe", TS_CHANNEL_ID);
            int msg_id = esp_mqtt_client_subscribe(client, sub_topic, 0);
            ESP_LOGI(TAG, "Suscrito a [%s] con QoS=0 (msg_id=%d)", sub_topic, msg_id);
            break;
        }

        case MQTT_EVENT_SUBSCRIBED:
            ESP_LOGI(TAG, "Suscripción confirmada por el Broker.");
            break;

        case MQTT_EVENT_DATA: {
            mqtt_rx_msg_t rx_item;
            size_t len = (size_t)event->data_len < (sizeof(rx_item.payload) - 1)
                             ? (size_t)event->data_len
                             : (sizeof(rx_item.payload) - 1);
            memcpy(rx_item.payload, event->data, len);
            rx_item.payload[len] = '\0';

            if (xQueueSend(rx_queue, &rx_item, 0) != pdTRUE) {
                ESP_LOGW(TAG, "Cola de recepción llena, mensaje descartado.");
            }
            break;
        }

        case MQTT_EVENT_DISCONNECTED:
            xEventGroupClearBits(mqtt_event_group, MQTT_CONNECTED_BIT);
            ESP_LOGW(TAG, "Desconectado del Broker. Esperando reconexión...");
            break;

        case MQTT_EVENT_ERROR:
            ESP_LOGE(TAG, "Error en el cliente MQTT");
            break;

        default:
            break;
    }
}

void app_main(void)
{
    ESP_LOGI(TAG, "Iniciando aplicación integrada Publicador + Suscriptor con FreeRTOS...");

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    inicializar_perifericos();

    mqtt_event_group = xEventGroupCreate();
    rx_queue = xQueueCreate(8, sizeof(mqtt_rx_msg_t));

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    ESP_ERROR_CHECK(example_connect());

    esp_mqtt_client_config_t mqtt_cfg = {
        .broker.address.uri = TS_BROKER_URI,
        .credentials.client_id = TS_CLIENT_ID,
        .credentials.username = TS_USERNAME,
        .credentials.authentication.password = TS_PASSWORD,
    };

    client = esp_mqtt_client_init(&mqtt_cfg);
    esp_mqtt_client_register_event(client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    esp_mqtt_client_start(client);

    // Lanzamos ambas tareas en paralelo con FreeRTOS
    xTaskCreate(tarea_publicador_freertos, "mqtt_pub_task", 4096, NULL, 5, NULL);
    xTaskCreate(tarea_suscriptor_gpio_freertos, "mqtt_sub_gpio_task", 4096, NULL, 6, NULL);
}
