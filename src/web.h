/* Pagina web del gateway: tablero con graficas de las cuatro estaciones.
 *   GET /           -> pagina HTML (graficas con Chart.js)
 *   GET /api/datos  -> JSON con el historial de cada estacion (con la anomalia y el sensor
 *                      sospechoso de cada punto) y el diagnostico por estacion
 *   GET /api/reentreno[?ya=1] -> estado del re-entrenamiento de la IA (y pedir uno ya)
 * Wokwi para VS Code:  http://localhost:8180  (reenvio de puerto en wokwi.toml)
 * Hardware real:       http://<IP del gateway>
 */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "trama.h"
#include "modelo_ia.h"

void web_iniciar(void);
void web_registrar(const trama_datos_t *t, int rssi, bool local, const ia_resultado_t *ia);   /* tarea_nube */
void web_config(uint32_t periodo_ms, uint8_t umbral_aire);         /* al aplicar config */
