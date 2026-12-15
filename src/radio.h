/* Capa de radio LoRa. Dos implementaciones con la misma interfaz:
 *   radio_sx1276.c  -> modulo real SX1276 / RFM95W por SPI  (RADIO_SX1276 = 1)
 *   radio_sim.c     -> LoRa simulado sobre MQTT para Wokwi  (RADIO_SX1276 = 0)
 * El resto del programa no sabe cual de las dos esta usando.
 */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "freertos/FreeRTOS.h"

#define RSSI_DESCONOCIDO  (-999)

bool radio_iniciar(void);
bool radio_listo(void);                                  /* hay enlace para transmitir */
bool radio_enviar(const uint8_t *d, size_t n);           /* bloquea hasta terminar el envio */
bool radio_recibir(uint8_t *d, size_t *n, int *rssi, TickType_t espera);

/* Solo LoRa simulado: nube.c la llama cuando llega un mensaje en TEMA_AIRE */
void radio_sim_entregar(const char *hex, int largo);
