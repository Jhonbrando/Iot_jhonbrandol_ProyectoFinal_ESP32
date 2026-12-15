/* WiFi (estacion por eventos) + cliente MQTT. Lo usa el gateway para subir los datos
 * a la nube y, solo con LoRa simulado, las estaciones remotas para llegar al "aire". */
#pragma once
#include <stdbool.h>
#include "freertos/FreeRTOS.h"

typedef void (*nube_cb_config_t)(const char *json, int largo);

void nube_iniciar(nube_cb_config_t al_llegar_config);   /* NULL si no recibe configuracion */
bool nube_conectada(void);
bool nube_esperar(TickType_t espera);                   /* espera BIT_CONECTADO */
bool nube_publicar(const char *tema, const char *texto, int qos, int retener);
