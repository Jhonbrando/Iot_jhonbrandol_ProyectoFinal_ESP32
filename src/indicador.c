#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "config.h"
#include "nube.h"
#include "indicador.h"

#define CICLO_MS 250                      /* parpadeo de 2 Hz sin red */

/* El estado de la red se lee del grupo de eventos (BIT_CONECTADO), sin preguntar al broker */
static void tarea_indicador(void *arg)
{
    int led = 0;
    TickType_t ultimo = xTaskGetTickCount();
    while (1) {
        vTaskDelayUntil(&ultimo, pdMS_TO_TICKS(CICLO_MS));
        led = nube_conectada() ? 1 : !led;            /* fijo con sesion, parpadea sin red */
        gpio_set_level(PIN_LED_ESTADO, led);
    }
}

void indicador_iniciar(void)
{
    gpio_reset_pin(PIN_LED_ESTADO);
    gpio_set_direction(PIN_LED_ESTADO, GPIO_MODE_OUTPUT);
    gpio_set_level(PIN_LED_ESTADO, 0);
    xTaskCreatePinnedToCore(tarea_indicador, "indicador", 2048, NULL, 1, NULL, NUCLEO_RED);
}
