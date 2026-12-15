/* Re-entrenamiento del autoencoder DENTRO del coordinador ESP32.
 *
 * Por que: un modelo entrenado en un sitio no sirve en otro (el de Cali daba 42 % de falsas
 * alarmas en Tumaco). El coordinador ajusta el modelo con SUS PROPIAS mediciones.
 *
 * Como (tarea "reentreno", nucleo 1, prioridad 1 = la mas baja: no frena muestreo ni IA):
 *  1. Lee /sd/datos.csv (lo escribe almacen.c) y toma hasta REENTRENO_MAX_MUESTRAS mediciones
 *     al azar (muestreo de reservorio). Si no hay microSD, usa las ultimas guardadas en RAM.
 *     NO aprende de filas marcadas como anomalia ni con sensores sin dato.
 *  2. Aparta el 20 % para validar. Ajusta el modelo activo con Adam (REENTRENO_EPOCAS epocas),
 *     con la misma normalizacion del modelo de fabrica.
 *  3. Umbral nuevo = percentil 99,5 del error en entrenamiento (entre 0,5x y 2x el de fabrica).
 *  4. Lo ADOPTA solo si en la validacion no da mas falsas alarmas que el actual y sigue
 *     detectando >= 95 % de fallas inyectadas (sensor al sol, humedad 10 %, suelo 60 C).
 *     Si lo adopta, lo guarda en /sd/modelo_ia.bin (con CRC) y lo carga al arrancar.
 *     Para volver al de fabrica basta borrar ese archivo.
 *  5. Mide el tiempo de lectura y de entrenamiento y publica el resultado ("tipo":"reentreno").
 *
 * La parte de calculo (reentreno_procesar) no usa FreeRTOS: se prueba en el PC con gcc
 * (-DPRUEBA_PC, ver pruebas/prueba_reentreno.c). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "modelo_ia.h"
#include "reentreno.h"

#ifndef PRUEBA_PC
#include "config.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "esp_rom_crc.h"
#include "almacen.h"
#include "nube.h"
#if CONFIG_ESP_TRACE_ENABLE
#include "SEGGER_SYSVIEW.h"
#endif
#define AZAR()     esp_random()
#define AHORA_US() esp_timer_get_time()
#define CEDER()    vTaskDelay(1)        /* entre epocas: deja correr la tarea idle (watchdog) */
#else
#include <time.h>
#define AZAR()     ((uint32_t)rand() << 16 ^ (uint32_t)rand())
#define AHORA_US() ((int64_t)clock() * 1000000 / CLOCKS_PER_SEC)
#define CEDER()
#endif

#define LOTE   32
#define LR     1e-3f

/* ===================== Calculo (portable) ===================== */
static void barajar(float (*X)[IA_ENTRADAS], int n)
{
    for (int i = n - 1; i > 0; i--) {
        int j = AZAR() % (i + 1);
        float t[IA_ENTRADAS];
        memcpy(t, X[i], sizeof(t));
        memcpy(X[i], X[j], sizeof(t));
        memcpy(X[j], t, sizeof(t));
    }
}

static int comparar(const void *a, const void *b)
{
    float x = *(const float *)a, y = *(const float *)b;
    return (x > y) - (x < y);
}

static float fraccion_alarmas(const ia_modelo_t *m, const float (*X)[IA_ENTRADAS], int n)
{
    int k = 0;
    for (int i = 0; i < n; i++) k += ia_puntaje(m, X[i]) > m->umbral;
    return n ? (float)k / n : 0;
}

/* Fallas tipicas sobre mediciones reales: cuantas detecta el modelo */
static float fraccion_detectadas(const ia_modelo_t *m, const float (*X)[IA_ENTRADAS], int n)
{
    int k = 0;
    for (int i = 0; i < n; i++) {
        float a[IA_ENTRADAS];
        memcpy(a, X[i], sizeof(a)); a[0] += 14.0f;  k += ia_puntaje(m, a) > m->umbral;  /* al sol */
        memcpy(a, X[i], sizeof(a)); a[1] = 10.0f;   k += ia_puntaje(m, a) > m->umbral;  /* humedad */
        memcpy(a, X[i], sizeof(a)); a[2] = 60.0f;   k += ia_puntaje(m, a) > m->umbral;  /* suelo */
    }
    return n ? (float)k / (3 * n) : 0;
}

/* X: n mediciones normales. actual: modelo en uso. nuevo: salida. Devuelve si conviene adoptarlo */
bool reentreno_procesar(float (*X)[IA_ENTRADAS], int n, const ia_modelo_t *actual,
                        ia_modelo_t *nuevo, reentreno_estado_t *r)
{
    static ia_adam_t opt;
    ia_modelo_t fabrica;
    ia_modelo_fabrica(&fabrica);

    barajar(X, n);
    int nval = n / 5, nent = n - nval;
    float (*val)[IA_ENTRADAS] = X, (*ent)[IA_ENTRADAS] = X + nval;
    r->muestras = nent;
    r->validacion = nval;
    r->epocas = REENTRENO_EPOCAS;
    r->umbral_antes = actual->umbral;

    *nuevo = *actual;                         /* se parte del modelo actual (ajuste fino) */
    memset(&opt, 0, sizeof(opt));
    double e0 = 0;
    for (int i = 0; i < nent; i++) e0 += ia_puntaje(actual, ent[i]);
    r->error_ini = (float)(e0 / nent);

    int64_t t0 = AHORA_US();
    float err = 0;
    for (int ep = 0; ep < REENTRENO_EPOCAS; ep++) {
        barajar(ent, nent);
        err = ia_entrenar_epoca(nuevo, &opt, (const float (*)[IA_ENTRADAS])ent, nent, LOTE, LR);
        CEDER();
    }
    int64_t dt = AHORA_US() - t0;
    r->entreno_ms = (uint32_t)(dt / 1000);
    r->us_por_muestra = (float)dt / ((float)nent * REENTRENO_EPOCAS);
    r->error_fin = err;

    /* umbral: percentil 99,5 del error en entrenamiento, acotado alrededor del de fabrica */
    float *p = malloc(nent * sizeof(float));
    if (p) {
        for (int i = 0; i < nent; i++) p[i] = ia_puntaje(nuevo, ent[i]);
        qsort(p, nent, sizeof(float), comparar);
        float u = p[(int)(0.995f * (nent - 1))];
        free(p);
        if (u < 0.5f * fabrica.umbral) u = 0.5f * fabrica.umbral;
        if (u > 2.0f * fabrica.umbral) u = 2.0f * fabrica.umbral;
        nuevo->umbral = u;
    }
    r->umbral_despues = nuevo->umbral;

    r->falsas_antes = fraccion_alarmas(actual, (const float (*)[IA_ENTRADAS])val, nval);
    r->falsas_despues = fraccion_alarmas(nuevo, (const float (*)[IA_ENTRADAS])val, nval);
    r->deteccion = fraccion_detectadas(nuevo, (const float (*)[IA_ENTRADAS])val, nval);
    nuevo->version = actual->version + 1;
    return r->deteccion >= 0.95f && r->falsas_despues <= r->falsas_antes + 0.002f;
}

#ifndef PRUEBA_PC
/* ===================== Tarea en el ESP32 ===================== */
#define ARCH_DATOS  SD_MONTAJE "/datos.csv"
#define ARCH_MODELO SD_MONTAJE "/modelo_ia.bin"
#define MAGIA       0x31414949u            /* "IIA1" */
#define RAM_MAX     600                    /* respaldo si no hay microSD: 600 x 16 B = 9,6 KB */

typedef struct {
    uint32_t    magia;
    ia_modelo_t m;
    uint32_t    crc;
} archivo_modelo_t;

static float ram[RAM_MAX][IA_ENTRADAS];
static uint32_t ram_n;                     /* total agregadas (el anillo guarda las ultimas) */
static portMUX_TYPE mux_ram = portMUX_INITIALIZER_UNLOCKED;
static portMUX_TYPE mux_est = portMUX_INITIALIZER_UNLOCKED;
static reentreno_estado_t estado;
static TaskHandle_t h_tarea;

void reentreno_agregar(const float x[IA_ENTRADAS])
{
    portENTER_CRITICAL(&mux_ram);
    memcpy(ram[ram_n % RAM_MAX], x, sizeof(ram[0]));
    ram_n++;
    portEXIT_CRITICAL(&mux_ram);
}

void reentreno_solicitar(void)
{
    if (h_tarea) xTaskNotifyGive(h_tarea);
}

void reentreno_estado(reentreno_estado_t *e)
{
    portENTER_CRITICAL(&mux_est);
    *e = estado;
    portEXIT_CRITICAL(&mux_est);
}

/* campo k (desde 0) de una linea CSV; los campos vacios cuentan */
static const char *campo(const char *s, int k)
{
    while (k-- > 0) {
        s = strchr(s, ',');
        if (!s) return NULL;
        s++;
    }
    return s;
}

static bool num(const char *s, float *v)
{
    if (!s || *s == ',' || *s == '\0' || *s == '\n') return false;
    char *fin;
    *v = strtof(s, &fin);
    return fin != s;
}

/* Muestreo de reservorio sobre datos.csv: hasta 'cap' mediciones normales, al azar */
static int leer_sd(float (*X)[IA_ENTRADAS], int cap, uint32_t *descartadas)
{
    static char linea[256];
    FILE *f = fopen(ARCH_DATOS, "r");
    if (!f) return 0;
    uint32_t vistas = 0;
    *descartadas = 0;
    fgets(linea, sizeof(linea), f);                       /* cabecera */
    /* columnas: 5 temp, 6 hum, 7 temp_suelo, 8 luz_lux, 13 anomalia */
    while (fgets(linea, sizeof(linea), f)) {
        float x[IA_ENTRADAS];
        const char *an = campo(linea, 13);
        if (!num(campo(linea, 5), &x[0]) || !num(campo(linea, 6), &x[1]) ||
            !num(campo(linea, 7), &x[2]) || !num(campo(linea, 8), &x[3]) || !an || *an != '0') {
            (*descartadas)++;
            continue;
        }
        if (vistas < (uint32_t)cap) {
            memcpy(X[vistas], x, sizeof(x));
        } else {
            uint32_t j = esp_random() % (vistas + 1);
            if (j < (uint32_t)cap) memcpy(X[j], x, sizeof(x));
        }
        vistas++;
        if ((vistas & 255) == 0) vTaskDelay(1);
    }
    fclose(f);
    return vistas < (uint32_t)cap ? (int)vistas : cap;
}

static void guardar_modelo(const ia_modelo_t *m)
{
    static archivo_modelo_t a;
    a.magia = MAGIA;
    a.m = *m;
    a.crc = esp_rom_crc32_le(0, (const uint8_t *)&a.m, sizeof(a.m));
    FILE *f = fopen(ARCH_MODELO, "wb");
    if (!f) return;
    fwrite(&a, sizeof(a), 1, f);
    fclose(f);
}

static void cargar_modelo(void)
{
    static archivo_modelo_t a;
    FILE *f = fopen(ARCH_MODELO, "rb");
    if (!f) return;
    bool ok = fread(&a, sizeof(a), 1, f) == 1;
    fclose(f);
    if (ok && a.magia == MAGIA && a.crc == esp_rom_crc32_le(0, (const uint8_t *)&a.m, sizeof(a.m))) {
        ia_modelo_adoptar(&a.m);
        printf("reentreno: cargado el modelo v%lu de la microSD (umbral %.4f)\n",
               (unsigned long)a.m.version, a.m.umbral);
    } else {
        printf("reentreno: %s invalido, se usa el de fabrica\n", ARCH_MODELO);
    }
}

static void publicar(const reentreno_estado_t *r)
{
    static char json[600];
    snprintf(json, sizeof(json),
             "{\"tipo\":\"reentreno\",\"coord\":\"esp32\",\"fuente\":\"%s\",\"muestras\":%lu,"
             "\"validacion\":%lu,\"descartadas\":%lu,\"epocas\":%lu,\"lectura_ms\":%lu,\"entreno_ms\":%lu,"
             "\"us_por_muestra\":%.1f,\"error_ini\":%.4f,\"error_fin\":%.4f,\"falsas_antes\":%.4f,"
             "\"falsas_despues\":%.4f,\"deteccion\":%.4f,\"umbral_antes\":%.4f,\"umbral_despues\":%.4f,"
             "\"adoptado\":%s,\"version\":%lu,\"intentos\":%lu,\"adoptados\":%lu}",
             r->fuente, (unsigned long)r->muestras, (unsigned long)r->validacion,
             (unsigned long)r->descartadas, (unsigned long)r->epocas, (unsigned long)r->lectura_ms,
             (unsigned long)r->entreno_ms, r->us_por_muestra, r->error_ini, r->error_fin,
             r->falsas_antes, r->falsas_despues, r->deteccion, r->umbral_antes, r->umbral_despues,
             r->adoptado ? "true" : "false", (unsigned long)r->version, (unsigned long)r->intentos,
             (unsigned long)r->adoptados);
    bool ok = nube_publicar(TEMA_TELEMETRIA, json, 0, 0);
    printf("reentreno: %s%s\n", json, ok ? "" : " (sin red, no se publico)");
}

static void reentrenar(void)
{
    reentreno_estado_t r;
    reentreno_estado(&r);
    r.intentos++;
    r.adoptado = false;

    float (*X)[IA_ENTRADAS] = malloc(REENTRENO_MAX_MUESTRAS * sizeof(*X));
    if (!X) {
        printf("reentreno: sin memoria para %d muestras\n", REENTRENO_MAX_MUESTRAS);
        return;
    }
    almacen_estado_t sd;
    almacen_estado(&sd);
    int n = 0;
    r.descartadas = 0;
    int64_t t0 = esp_timer_get_time();
    if (sd.ok) {
        strcpy(r.fuente, "sd");
        n = leer_sd(X, REENTRENO_MAX_MUESTRAS, &r.descartadas);
    } else {
        strcpy(r.fuente, "ram");
        portENTER_CRITICAL(&mux_ram);
        n = ram_n < RAM_MAX ? (int)ram_n : RAM_MAX;
        memcpy(X, ram, n * sizeof(ram[0]));
        portEXIT_CRITICAL(&mux_ram);
    }
    r.lectura_ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);

    if (n < REENTRENO_MIN_MUESTRAS) {
        printf("reentreno: solo %d mediciones normales (min %d); se intenta despues\n",
               n, REENTRENO_MIN_MUESTRAS);
        free(X);
        r.intentos--;
        return;
    }
    printf("reentreno: %d mediciones (%s, %lu descartadas, lectura %lu ms); entrenando %d epocas...\n",
           n, r.fuente, (unsigned long)r.descartadas, (unsigned long)r.lectura_ms, REENTRENO_EPOCAS);

    static ia_modelo_t actual, nuevo;
    ia_modelo_copiar(&actual);
#if CONFIG_ESP_TRACE_ENABLE
    SEGGER_SYSVIEW_OnUserStart(2);                       /* marca 2 en SystemView: entrenamiento */
#endif
    bool adoptar = reentreno_procesar(X, n, &actual, &nuevo, &r);
#if CONFIG_ESP_TRACE_ENABLE
    SEGGER_SYSVIEW_OnUserStop(2);
#endif
    free(X);

    r.hecho = true;
    r.adoptado = adoptar;
    if (adoptar) {
        ia_modelo_adoptar(&nuevo);
        if (sd.ok) guardar_modelo(&nuevo);
        r.adoptados++;
    }
    r.version = ia_version();
    portENTER_CRITICAL(&mux_est);
    estado = r;
    portEXIT_CRITICAL(&mux_est);
    printf("reentreno: %lu ms, falsas alarmas %.2f%% -> %.2f%%, deteccion %.1f%%: %s (modelo v%lu)\n",
           (unsigned long)r.entreno_ms, 100 * r.falsas_antes, 100 * r.falsas_despues, 100 * r.deteccion,
           adoptar ? "ADOPTADO" : "se conserva el actual", (unsigned long)r.version);
    publicar(&r);
}

static void tarea_reentreno(void *arg)
{
    int64_t proximo = esp_timer_get_time() + (int64_t)REENTRENO_PRIMERO_S * 1000000;
    while (1) {
        /* espera hasta la hora programada o hasta que lo pidan desde el tablero */
        bool pedido = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(10000)) > 0;
        if (!pedido && esp_timer_get_time() < proximo) continue;
        reentrenar();
        proximo = esp_timer_get_time() + (int64_t)REENTRENO_PERIODO_S * 1000000;
    }
}

void reentreno_iniciar(void)
{
    almacen_estado_t sd;
    almacen_estado(&sd);
    if (sd.ok) cargar_modelo();
    estado.version = ia_version();
    strcpy(estado.fuente, sd.ok ? "sd" : "ram");
    xTaskCreatePinnedToCore(tarea_reentreno, "reentreno", 4096, NULL, 1, &h_tarea, NUCLEO_APP);
    printf("reentreno: primero en %d s y luego cada %d s (modelo v%lu)\n",
           REENTRENO_PRIMERO_S, REENTRENO_PERIODO_S, (unsigned long)estado.version);
}
#endif
