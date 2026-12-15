#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "nvs_flash.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_wifi.h"
#include "mqtt_client.h"
#include "esp_netif_sntp.h"
#include <stdlib.h>
#include <time.h>
#include "config.h"
#include "nube.h"
#include "radio.h"

#define TXT(x)  #x
#define STR(x)  TXT(x)

#define BIT_CONECTADO BIT0          /* hay sesion MQTT con el broker */

static EventGroupHandle_t eventos;
static esp_mqtt_client_handle_t mqtt;
static nube_cb_config_t cb_config;

static bool tema_es(esp_mqtt_event_handle_t e, const char *tema)
{
    /* el tema que entrega MQTT no termina en '\0' */
    return e->topic_len == (int)strlen(tema) && memcmp(e->topic, tema, e->topic_len) == 0;
}

/* Corre en mqtt_task: no se bloquea, solo reparte */
static void mqtt_evento(void *arg, esp_event_base_t base, int32_t id, void *datos)
{
    esp_mqtt_event_handle_t e = datos;
    if (id == MQTT_EVENT_CONNECTED) {
        printf("mqtt: conectado al broker\n");
        if (ES_GATEWAY) {
            esp_mqtt_client_publish(mqtt, TEMA_ESTADO, "conectado", 0, 1, 1);
            esp_mqtt_client_subscribe(mqtt, TEMA_CONFIG, 1);
        }
#if !RADIO_SX1276
        esp_mqtt_client_subscribe(mqtt, TEMA_AIRE, 0);    /* el "aire" del LoRa simulado */
#endif
        xEventGroupSetBits(eventos, BIT_CONECTADO);
    } else if (id == MQTT_EVENT_DISCONNECTED) {
        printf("mqtt: desconectado, el cliente reintenta solo\n");
        xEventGroupClearBits(eventos, BIT_CONECTADO);
    } else if (id == MQTT_EVENT_DATA) {
        if (tema_es(e, TEMA_AIRE)) {
            radio_sim_entregar(e->data, e->data_len);
        } else if (tema_es(e, TEMA_CONFIG) && cb_config) {
            printf("mqtt: config = %.*s\n", e->data_len, e->data);
            cb_config(e->data, e->data_len);
        }
    }
}

static void wifi_evento(void *arg, esp_event_base_t base, int32_t id, void *datos)
{
    static bool mqtt_arrancado = false;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *d = datos;
        printf("wifi: desconectado (motivo %d), reintentando\n", d->reason);
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ip = datos;
        printf("wifi: IP " IPSTR "\n", IP2STR(&ip->ip_info.ip));
        if (!mqtt_arrancado) {                            /* la primera vez arranca MQTT */
            esp_mqtt_client_start(mqtt);
            mqtt_arrancado = true;
            if (ES_GATEWAY) {                             /* hora de internet para la microSD */
                setenv("TZ", "<-05>5", 1);                /* Colombia, UTC-5 */
                tzset();
                esp_sntp_config_t sc = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
                sc.wait_for_sync = false;
                esp_netif_sntp_init(&sc);
            }
        }
    }
}

void nube_iniciar(nube_cb_config_t al_llegar_config)
{
    cb_config = al_llegar_config;
    eventos = xEventGroupCreate();

    esp_mqtt_client_config_t cfg = {
        .broker.address.uri = BROKER,
        .credentials.client_id = "est" STR(ESTACION_ID) "_" ID_EQUIPO,   /* unico por estacion */
        .session.keepalive = 15,
        .buffer.out_size = 2048,                          /* el latido trae pila y CPU de cada tarea */
    };
    if (ES_GATEWAY) {                                     /* si el gateway cae, el broker avisa */
        cfg.session.last_will.topic = TEMA_ESTADO;
        cfg.session.last_will.msg = "desconectado";
        cfg.session.last_will.qos = 1;
        cfg.session.last_will.retain = 1;
    }
    mqtt = esp_mqtt_client_init(&cfg);
    esp_mqtt_client_register_event(mqtt, ESP_EVENT_ANY_ID, mqtt_evento, NULL);

    esp_err_t r = nvs_flash_init();
    if (r == ESP_ERR_NVS_NO_FREE_PAGES || r == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        r = nvs_flash_init();
    }
    ESP_ERROR_CHECK(r);
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t wcfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wcfg));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_evento, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_evento, NULL));

    wifi_config_t wc = { 0 };
    strncpy((char *)wc.sta.ssid, WIFI_SSID, sizeof(wc.sta.ssid) - 1);
    strncpy((char *)wc.sta.password, WIFI_CLAVE, sizeof(wc.sta.password) - 1);
    wc.sta.threshold.authmode = (strlen(WIFI_CLAVE) == 0) ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wc));
    ESP_ERROR_CHECK(esp_wifi_start());
}

bool nube_conectada(void)
{
    return eventos && (xEventGroupGetBits(eventos) & BIT_CONECTADO);
}

bool nube_esperar(TickType_t espera)
{
    return xEventGroupWaitBits(eventos, BIT_CONECTADO, pdFALSE, pdFALSE, espera) & BIT_CONECTADO;
}

bool nube_publicar(const char *tema, const char *texto, int qos, int retener)
{
    if (!nube_conectada()) return false;
    return esp_mqtt_client_publish(mqtt, tema, texto, 0, qos, retener) >= 0;
}
