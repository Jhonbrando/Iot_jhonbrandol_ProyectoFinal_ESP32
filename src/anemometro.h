/* Anemometro de cazoletas contado con el PCNT (contador de pulsos por hardware).
 * El periferico cuenta cada vuelta sin interrumpir a la CPU; la tarea de muestreo lee
 * el contador una vez por periodo y calcula la velocidad media del viento. */
#pragma once
#include <stdbool.h>

bool  anemometro_iniciar(void);      /* PCNT en PIN_ANEMOMETRO (+ simulador si ANEMO_SIMULADO) */
float anemometro_leer_kmh(void);     /* velocidad media desde la lectura anterior; -1 si no hay PCNT */
