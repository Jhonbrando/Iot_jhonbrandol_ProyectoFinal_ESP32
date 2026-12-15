/* Mensajes de texto hacia SEGGER SystemView.
 * Con la traza activa (entornos estacion1_traza y estacion2_traza) la UART del monitor serie
 * transporta la traza binaria y la consola esta apagada. config.h redirige printf() a
 * traza_printf(), que envia el texto como evento de SystemView (se ve en la ventana Terminal / Log).
 *
 * traza_memoria_iniciar() publica cada TRAZA_MEMORIA_MS mensajes cortos con la memoria:
 *   "mem: heap=.. min=.. total=.."              heap libre, minimo historico y total (bytes)
 *   "pila: muestreo=.. ia=.. ..."               pila que NUNCA se ha usado de cada tarea (bytes)
 * SystemView corta cada texto a 128 caracteres, por eso las pilas van en varias lineas.
 * No incluye config.h a proposito: aqui printf no debe estar redirigido.
 */
#include "sdkconfig.h"

#if CONFIG_ESP_TRACE_ENABLE
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_system.h"
#include "SEGGER_SYSVIEW.h"

#define TRAZA_MEMORIA_MS 5000
#define MAX_TAREAS 32

int traza_printf(const char *fmt, ...)
{
    char txt[128];                       /* SystemView recorta los textos largos */
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(txt, sizeof(txt), fmt, args);
    va_end(args);
    size_t largo = strlen(txt);
    while (largo > 0 && (txt[largo - 1] == '\n' || txt[largo - 1] == '\r')) {
        txt[--largo] = '\0';
    }
    SEGGER_SYSVIEW_Print(txt);
    return n;
}

static TaskStatus_t tareas[MAX_TAREAS];  /* estatico: no gasta pila de la tarea esp_timer */

static void memoria(void *arg)
{
    char txt[120];
    snprintf(txt, sizeof(txt), "mem: heap=%lu min=%lu total=%lu",
             (unsigned long)esp_get_free_heap_size(), (unsigned long)esp_get_minimum_free_heap_size(),
             (unsigned long)heap_caps_get_total_size(MALLOC_CAP_DEFAULT));
    SEGGER_SYSVIEW_Print(txt);

    UBaseType_t n = uxTaskGetSystemState(tareas, MAX_TAREAS, NULL);
    int k = snprintf(txt, sizeof(txt), "pila:");
    for (UBaseType_t i = 0; i < n; i++) {
        char una[40];
        int m = snprintf(una, sizeof(una), " %s=%u", tareas[i].pcTaskName,
                         (unsigned)tareas[i].usStackHighWaterMark);
        if (m >= (int)sizeof(una)) m = sizeof(una) - 1;
        if (k + m >= (int)sizeof(txt)) {              /* linea llena: se envia y se sigue */
            SEGGER_SYSVIEW_Print(txt);
            k = snprintf(txt, sizeof(txt), "pila:");
        }
        memcpy(txt + k, una, m + 1);
        k += m;
    }
    SEGGER_SYSVIEW_Print(txt);
}

void traza_memoria_iniciar(void)
{
    const esp_timer_create_args_t a = { .callback = memoria, .name = "traza_mem" };
    esp_timer_handle_t t;
    if (esp_timer_create(&a, &t) == ESP_OK) {
        esp_timer_start_periodic(t, (uint64_t)TRAZA_MEMORIA_MS * 1000);
    }
}
#endif
