#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_timer.h"
#include "monitor.h"

#define MAX_TAREAS 32                       /* si hay mas tareas, uxTaskGetSystemState devuelve 0 */

static TaskStatus_t tareas[MAX_TAREAS];     /* estatico: no gasta pila de la tarea que llama */
static uint64_t idle_prev[MONITOR_NUCLEOS_MAX];
static int64_t  t_prev;

int monitor_medir(monitor_t *m, char *json, size_t largo)
{
    configRUN_TIME_COUNTER_TYPE total;
    UBaseType_t n = uxTaskGetSystemState(tareas, MAX_TAREAS, &total);
    int64_t ahora = esp_timer_get_time();
    int64_t dt = ahora - t_prev;              /* primera vez: desde el arranque */

    m->nucleos = configNUMBER_OF_CORES;
    m->tareas = (int)n;
    for (int c = 0; c < configNUMBER_OF_CORES && c < MONITOR_NUCLEOS_MAX; c++) {
        TaskHandle_t idle = xTaskGetIdleTaskHandleForCore(c);
        uint64_t t_idle = 0;
        for (UBaseType_t i = 0; i < n; i++) {
            if (tareas[i].xHandle == idle) t_idle = tareas[i].ulRunTimeCounter;
        }
        float libre = dt > 0 ? 100.0f * (float)(t_idle - idle_prev[c]) / (float)dt : 100.0f;
        m->carga[c] = libre > 100.0f ? 0.0f : 100.0f - libre;
        idle_prev[c] = t_idle;
    }
    t_prev = ahora;

    /* Pila minima de cada tarea (bytes que nunca se han usado) */
    int k = snprintf(json, largo, "\"pilas\":{");
    for (UBaseType_t i = 0; i < n && k < (int)largo; i++) {
        k += snprintf(json + k, largo - k, "%s\"%s\":%u", i ? "," : "", tareas[i].pcTaskName,
                      (unsigned)tareas[i].usStackHighWaterMark);
    }
    /* CPU de cada tarea desde el arranque, en % de un nucleo */
    k += snprintf(json + k, largo > (size_t)k ? largo - k : 0, "},\"cpu_tareas\":{");
    for (UBaseType_t i = 0; i < n && k < (int)largo; i++) {
        float pct = ahora > 0 ? 100.0f * (float)tareas[i].ulRunTimeCounter / (float)ahora : 0;
        k += snprintf(json + k, largo - k, "%s\"%s\":%.2f", i ? "," : "", tareas[i].pcTaskName, pct);
    }
    k += snprintf(json + k, largo > (size_t)k ? largo - k : 0, "}");
    return k < (int)largo ? k : (int)largo - 1;
}
