/* LoRa SIMULADO para Wokwi: Wokwi no tiene modulos LoRa, asi que el "aire" es el tema
 * MQTT TEMA_AIRE. Cada trama binaria se publica en hexadecimal (QoS 0, como LoRa: sin
 * confirmacion) y todas las estaciones la reciben; cada una se queda con lo que le toca. */
#include "config.h"
#if !RADIO_SX1276

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "radio.h"
#include "trama.h"
#include "nube.h"

typedef struct {
    uint8_t d[TRAMA_MAX];
    uint8_t n;
} paquete_t;

static QueueHandle_t cola_rx;

bool radio_iniciar(void)
{
    cola_rx = xQueueCreate(8, sizeof(paquete_t));
    return cola_rx != NULL;
}

bool radio_listo(void)
{
    return nube_conectada();
}

bool radio_enviar(const uint8_t *d, size_t n)
{
    char hex[2 * TRAMA_MAX + 1];
    if (!nube_conectada() || trama_a_hex(d, n, hex, sizeof(hex)) == 0) {
        return false;                       /* sin "aire": la trama se pierde, como en LoRa */
    }
    return nube_publicar(TEMA_AIRE, hex, 0, 0);
}

/* Corre en mqtt_task: no se bloquea (espera 0) */
void radio_sim_entregar(const char *hex, int largo)
{
    paquete_t p;
    size_t n = hex_a_trama(hex, (size_t)largo, p.d, sizeof(p.d));
    if (n == 0 || cola_rx == NULL) return;
    p.n = (uint8_t)n;
    xQueueSend(cola_rx, &p, 0);
}

bool radio_recibir(uint8_t *d, size_t *n, int *rssi, TickType_t espera)
{
    paquete_t p;
    if (xQueueReceive(cola_rx, &p, espera) != pdTRUE) return false;
    memcpy(d, p.d, p.n);
    *n = p.n;
    *rssi = RSSI_DESCONOCIDO;               /* no hay radio real que medir */
    return true;
}

#endif
