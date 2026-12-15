/* Re-entrenamiento del autoencoder DENTRO del coordinador ESP32 (nucleo 1, prioridad baja).
 * Ver reentreno.c. Solo existe en el coordinador (estacion 1). */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "modelo_ia.h"

typedef struct {
    uint32_t intentos, adoptados;
    /* ultimo intento */
    bool     hecho, adoptado;
    char     fuente[8];              /* "sd" o "ram" */
    uint32_t muestras, validacion;   /* de entrenamiento y apartadas para validar */
    uint32_t descartadas;            /* filas con anomalia o sensor sin dato: no se aprende de ellas */
    uint32_t epocas;
    uint32_t lectura_ms, entreno_ms; /* leer la microSD / entrenar (tiempo medido) */
    float    us_por_muestra;         /* entrenamiento: microsegundos por muestra y epoca */
    float    error_ini, error_fin;   /* error de reconstruccion medio, antes y despues */
    float    falsas_antes, falsas_despues;   /* falsas alarmas en validacion (fraccion) */
    float    deteccion;              /* fallas inyectadas detectadas por el modelo nuevo */
    float    umbral_antes, umbral_despues;
    uint32_t version;                /* version del modelo activo */
} reentreno_estado_t;

void reentreno_iniciar(void);                         /* despues de almacen_iniciar e ia_iniciar */
void reentreno_agregar(const float x[IA_ENTRADAS]);   /* medicion normal (si no hay microSD) */
void reentreno_solicitar(void);                       /* re-entrenar ya (boton del tablero) */
void reentreno_estado(reentreno_estado_t *e);

/* El calculo (sin FreeRTOS, se prueba en el PC): baraja X, entrena 'nuevo' a partir de 'actual',
 * valida y llena r. Devuelve true si el modelo nuevo conviene. */
bool reentreno_procesar(float (*X)[IA_ENTRADAS], int n, const ia_modelo_t *actual,
                        ia_modelo_t *nuevo, reentreno_estado_t *r);
