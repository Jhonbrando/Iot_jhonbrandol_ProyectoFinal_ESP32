/* Sensores de la estacion: DHT22, DS18B20, LDR, MQ-2 y pluviometro */
#pragma once
#include <stdint.h>
#include <stdbool.h>

typedef struct {
    bool     dht_ok;
    float    temperatura_c;      /* aire (DHT22) */
    float    humedad_pct;        /* aire (DHT22) */
    bool     ds_ok;
    float    temp_suelo_c;       /* suelo (DS18B20) */
    uint32_t luz_lux;            /* LDR */
    int      aire_pct;           /* MQ-2: indice 0..100 % */
    uint32_t lluvia_volteos;     /* acumulado desde el arranque */
} lecturas_t;

void sensores_iniciar(void);     /* ADC, DHT22, DS18B20 y pluviometro (crea tarea_pluvio) */
void sensores_leer(lecturas_t *l);   /* tarda ~0,8 s: la conversion del DS18B20 */
