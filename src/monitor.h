/* Salud del sistema para el latido (R9) y la medicion de los dos nucleos:
 *   - carga de cada nucleo: 100 % - tiempo de su tarea IDLE en el intervalo,
 *   - pila minima (stack high water mark, en bytes) de cada tarea,
 *   - % de CPU de cada tarea desde el arranque.
 * Usa las estadisticas de FreeRTOS (CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS, reloj esp_timer). */
#pragma once
#include <stddef.h>

#define MONITOR_NUCLEOS_MAX 2

typedef struct {
    int   nucleos;                         /* 2 normalmente, 1 con la traza de SystemView */
    float carga[MONITOR_NUCLEOS_MAX];      /* % ocupado de cada nucleo desde la llamada anterior */
    int   tareas;
} monitor_t;

/* Llena m y escribe en json: "pilas":{...},"cpu_tareas":{...} (sin llaves externas).
 * Devuelve los caracteres escritos. Llamar siempre desde la misma tarea (tarea_nube). */
int monitor_medir(monitor_t *m, char *json, size_t largo);
