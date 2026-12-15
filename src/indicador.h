/* Indicador local del coordinador (R10): LED de estado, en la tarea "indicador"
 * (prioridad 1, nucleo 0).
 *   LED fijo      = hay sesion MQTT con el broker.
 *   LED parpadea  = sin red: las mediciones se guardan en la microSD.
 * Los datos se ven en el celular (tablero web del coordinador). */
#pragma once

void indicador_iniciar(void);
