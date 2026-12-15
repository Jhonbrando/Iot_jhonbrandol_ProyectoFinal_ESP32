/* Almacenamiento en la microSD (FAT por SPI). Una sola tarea ("sd") es duena de la tarjeta;
 * las demas le mandan lineas de texto por una cola (envio sin espera: nunca se frenan).
 *
 *   /sd/datos.csv  -> registro de TODAS las mediciones (para saber cuanto se guarda por dia)
 *   /sd/pend.txt   -> mensajes JSON que no se pudieron subir porque no habia red.
 *                     Al volver la conexion, la tarea sd los reenvia y borra el archivo.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    bool     ok;               /* tarjeta montada */
    uint32_t registros;        /* lineas escritas en datos.csv en esta sesion */
    uint64_t bytes;            /* bytes escritos en esta sesion (datos.csv + pend.txt) */
    uint32_t pendientes;       /* mensajes esperando red */
    uint32_t reenviados;       /* mensajes subidos despues de un corte */
    uint32_t perdidas;         /* lineas descartadas: cola llena o error de escritura */
    uint64_t total, libre;     /* capacidad de la tarjeta, bytes */
} almacen_estado_t;

bool almacen_iniciar(void);                       /* monta la tarjeta y crea la tarea sd */
void almacen_registrar(const char *linea_csv);    /* agrega a datos.csv */
void almacen_pendiente(const char *json);         /* guarda para subir cuando vuelva la red */
void almacen_estado(almacen_estado_t *e);
