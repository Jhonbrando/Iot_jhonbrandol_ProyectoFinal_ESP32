/* IA en el borde: autoencoder que detecta anomalias en las mediciones (ver ia/entrenar.py
 * del proyecto Raspberry). Los pesos de fabrica estan en modelo_ia_pesos.h (generado, entrenado
 * en el PC con Tumaco 2022-2023). En el coordinador el modelo se RE-ENTRENA solo con los datos
 * de la microSD (reentreno.c): por eso los pesos activos viven en RAM y se pueden cambiar. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define IA_ENTRADAS   4
#define IA_MAX_PARAM  160          /* el modelo actual tiene 118 */

/* Sensor sospechoso de una anomalia (para el panel: que revisar) */
typedef enum {
    CAUSA_NINGUNA = -1,
    CAUSA_TEMP = 0, CAUSA_HUM = 1, CAUSA_SUELO = 2, CAUSA_LUZ = 3,   /* la variable peor reconstruida */
    CAUSA_DHT_SIN_RESPUESTA = 4, CAUSA_DS_SIN_RESPUESTA = 5, CAUSA_AMBOS_SIN_RESPUESTA = 6,
} ia_causa_t;

typedef struct {
    bool     anomalia;        /* puntaje > umbral, o un sensor sin respuesta */
    bool     faltante;        /* un sensor no respondio: anomalia por regla, sin modelo */
    float    puntaje;         /* error de reconstruccion (mas alto = mas raro) */
    uint32_t us;              /* duracion de la inferencia en microsegundos */
    int8_t   causa;           /* ia_causa_t: sensor sospechoso si hay anomalia */
    uint8_t  aporte[4];       /* % del error que aporta cada variable (temp, hum, suelo, luz) */
} ia_resultado_t;

/* Un modelo completo: normalizacion, pesos (capa por capa: W fila-mayor y luego b) y umbral */
typedef struct {
    float    media[IA_ENTRADAS], desv[IA_ENTRADAS];
    float    p[IA_MAX_PARAM];
    float    umbral;
    uint32_t version;         /* 0 = el de fabrica; +1 en cada re-entrenamiento adoptado */
} ia_modelo_t;

/* Estado del optimizador Adam (lo usa solo el re-entrenamiento) */
typedef struct {
    float    m[IA_MAX_PARAM], v[IA_MAX_PARAM];
    uint32_t t;
} ia_adam_t;

/* --- uso normal (inferencia) --- */
void  ia_iniciar(void);       /* modelo de fabrica, o el ultimo re-entrenado guardado en la microSD */
void  ia_evaluar(float temp, float hum, float temp_suelo, float luz_lux,
                 bool dht_ok, bool ds_ok, ia_resultado_t *r);
float ia_umbral(void);
int   ia_parametros(void);
uint32_t ia_version(void);

/* --- re-entrenamiento --- */
void  ia_modelo_fabrica(ia_modelo_t *m);
void  ia_modelo_copiar(ia_modelo_t *m);                    /* copia del modelo activo */
void  ia_modelo_adoptar(const ia_modelo_t *m);             /* lo vuelve el activo */
float ia_puntaje(const ia_modelo_t *m, const float x[IA_ENTRADAS]);
/* Igual, y ademas el error de cada variable (errores[i]); el puntaje es su promedio */
float ia_puntaje_detalle(const ia_modelo_t *m, const float x[IA_ENTRADAS], float errores[IA_ENTRADAS]);
/* Una epoca de Adam sobre X (n muestras sin normalizar, ya barajadas); devuelve el error medio */
float ia_entrenar_epoca(ia_modelo_t *m, ia_adam_t *opt, const float (*X)[IA_ENTRADAS], int n,
                        int lote, float lr);
