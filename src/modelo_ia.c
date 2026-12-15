/* Inferencia y entrenamiento del autoencoder en C puro (sin TensorFlow Lite: el modelo tiene
 * 118 pesos). Misma matematica que ia/entrenar.py (numpy) en el PC.
 *
 * El modelo ACTIVO vive en RAM, protegido por un mutex: la tarea "ia" lo usa en cada medicion y
 * la tarea "reentreno" lo cambia cuando adopta uno nuevo (R5: recurso compartido).
 *
 * Con la traza de SystemView, cada inferencia es el evento de usuario 1.
 * Compilado con -DPRUEBA_PC (gcc en el PC) se prueba el entrenamiento sin FreeRTOS. */
#include <math.h>
#include <string.h>
#include "modelo_ia.h"
#include "modelo_ia_pesos.h"

#ifndef PRUEBA_PC
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_timer.h"
#include "sdkconfig.h"
#if CONFIG_ESP_TRACE_ENABLE
#include "SEGGER_SYSVIEW.h"
#endif
static SemaphoreHandle_t mutex_modelo;
#define TOMAR()  xSemaphoreTake(mutex_modelo, portMAX_DELAY)
#define SOLTAR() xSemaphoreGive(mutex_modelo)
#define AHORA_US() esp_timer_get_time()
#else
#define TOMAR()
#define SOLTAR()
#define AHORA_US() 0
#endif

#define IA_MAX_ANCHO 8

static ia_modelo_t activo;

_Static_assert(IA_N_ENTRADAS == IA_ENTRADAS, "el modelo generado no tiene 4 entradas");

/* posicion de W y b de la capa k dentro de p[] */
static int ofs_w(int k)
{
    int o = 0;
    for (int i = 0; i < k; i++) o += IA_TAM[i] * IA_TAM[i + 1] + IA_TAM[i + 1];
    return o;
}

int ia_parametros(void) { return ofs_w(IA_N_CAPAS); }

void ia_modelo_fabrica(ia_modelo_t *m)
{
    memset(m, 0, sizeof(*m));
    memcpy(m->media, IA_MEDIA, sizeof(m->media));
    memcpy(m->desv, IA_DESV, sizeof(m->desv));
    for (int k = 0; k < IA_N_CAPAS; k++) {
        int n = IA_TAM[k] * IA_TAM[k + 1], o = ofs_w(k);
        memcpy(&m->p[o], IA_W[k], n * sizeof(float));
        memcpy(&m->p[o + n], IA_B[k], IA_TAM[k + 1] * sizeof(float));
    }
    m->umbral = IA_UMBRAL;
    m->version = 0;
}

/* Propagacion hacia adelante: guarda las activaciones de todas las capas (para el gradiente) */
static void adelante(const ia_modelo_t *m, const float xn[IA_ENTRADAS],
                     float act[IA_N_CAPAS + 1][IA_MAX_ANCHO])
{
    memcpy(act[0], xn, IA_ENTRADAS * sizeof(float));
    for (int k = 0; k < IA_N_CAPAS; k++) {
        const int n = IA_TAM[k], s = IA_TAM[k + 1], o = ofs_w(k);
        const float *W = &m->p[o], *b = &m->p[o + n * s];
        for (int j = 0; j < s; j++) {
            float z = b[j];
            for (int i = 0; i < n; i++) z += act[k][i] * W[i * s + j];
            act[k + 1][j] = (k == IA_N_CAPAS - 1) ? z : tanhf(z);   /* tanh oculta, salida lineal */
        }
    }
}

static void normalizar(const ia_modelo_t *m, const float x[IA_ENTRADAS], float xn[IA_ENTRADAS])
{
    for (int i = 0; i < IA_ENTRADAS; i++) xn[i] = (x[i] - m->media[i]) / m->desv[i];
}

float ia_puntaje_detalle(const ia_modelo_t *m, const float x[IA_ENTRADAS], float errores[IA_ENTRADAS])
{
    float xn[IA_ENTRADAS], act[IA_N_CAPAS + 1][IA_MAX_ANCHO];
    normalizar(m, x, xn);
    adelante(m, xn, act);
    float err = 0;
    for (int i = 0; i < IA_ENTRADAS; i++) {
        float d = act[IA_N_CAPAS][i] - xn[i];
        if (errores) errores[i] = d * d;
        err += d * d;
    }
    return err / IA_ENTRADAS;
}

float ia_puntaje(const ia_modelo_t *m, const float x[IA_ENTRADAS])
{
    return ia_puntaje_detalle(m, x, NULL);
}

/* Retropropagacion + Adam, igual que entrenar() de ia/entrenar.py */
float ia_entrenar_epoca(ia_modelo_t *m, ia_adam_t *opt, const float (*X)[IA_ENTRADAS], int n,
                        int lote, float lr)
{
    static float g[IA_MAX_PARAM];
    const int np = ia_parametros();
    const float b1 = 0.9f, b2 = 0.999f, eps = 1e-8f;
    float xn[IA_ENTRADAS], act[IA_N_CAPAS + 1][IA_MAX_ANCHO];
    float delta[IA_MAX_ANCHO], prev[IA_MAX_ANCHO];
    double err_total = 0;

    for (int ini = 0; ini < n; ini += lote) {
        int fin = ini + lote < n ? ini + lote : n, cuantos = fin - ini;
        memset(g, 0, np * sizeof(float));
        for (int s = ini; s < fin; s++) {
            normalizar(m, X[s], xn);
            adelante(m, xn, act);
            for (int i = 0; i < IA_ENTRADAS; i++) {           /* derivada del MSE del lote */
                float d = act[IA_N_CAPAS][i] - xn[i];
                err_total += d * d / IA_ENTRADAS;
                delta[i] = 2.0f * d / (IA_ENTRADAS * cuantos);
            }
            for (int k = IA_N_CAPAS - 1; k >= 0; k--) {
                const int ne = IA_TAM[k], ns = IA_TAM[k + 1], o = ofs_w(k);
                const float *W = &m->p[o];
                for (int i = 0; i < ne; i++) {
                    float a = act[k][i], acc = 0;
                    for (int j = 0; j < ns; j++) {
                        g[o + i * ns + j] += a * delta[j];
                        acc += delta[j] * W[i * ns + j];
                    }
                    prev[i] = acc * (1.0f - a * a);           /* tanh' (la entrada no la usa) */
                }
                for (int j = 0; j < ns; j++) g[o + ne * ns + j] += delta[j];
                memcpy(delta, prev, ne * sizeof(float));
            }
        }
        opt->t++;
        const float c1 = 1.0f - powf(b1, (float)opt->t), c2 = 1.0f - powf(b2, (float)opt->t);
        for (int q = 0; q < np; q++) {
            opt->m[q] = b1 * opt->m[q] + (1 - b1) * g[q];
            opt->v[q] = b2 * opt->v[q] + (1 - b2) * g[q] * g[q];
            m->p[q] -= lr * (opt->m[q] / c1) / (sqrtf(opt->v[q] / c2) + eps);
        }
    }
    return (float)(err_total / n);
}

/* ===================== modelo activo ===================== */
void ia_modelo_copiar(ia_modelo_t *m)
{
    TOMAR();
    *m = activo;
    SOLTAR();
}

void ia_modelo_adoptar(const ia_modelo_t *m)
{
    TOMAR();
    activo = *m;
    SOLTAR();
}

float ia_umbral(void) { return activo.umbral; }
uint32_t ia_version(void) { return activo.version; }

#ifndef PRUEBA_PC
void ia_iniciar(void)
{
    mutex_modelo = xSemaphoreCreateMutex();
    ia_modelo_fabrica(&activo);
}

void ia_evaluar(float temp, float hum, float temp_suelo, float luz_lux,
                bool dht_ok, bool ds_ok, ia_resultado_t *r)
{
    r->faltante = !dht_ok || !ds_ok;
    memset(r->aporte, 0, sizeof(r->aporte));
    if (r->faltante) {                                      /* sin dato no hay que reconstruir */
        r->anomalia = true;
        r->puntaje = -1;
        r->us = 0;
        r->causa = (!dht_ok && !ds_ok) ? CAUSA_AMBOS_SIN_RESPUESTA
                 : !dht_ok ? CAUSA_DHT_SIN_RESPUESTA : CAUSA_DS_SIN_RESPUESTA;
        return;
    }
    const float x[IA_ENTRADAS] = { temp, hum, temp_suelo, luz_lux };
    float e[IA_ENTRADAS];
#if CONFIG_ESP_TRACE_ENABLE
    SEGGER_SYSVIEW_OnUserStart(1);
#endif
    TOMAR();                                                /* el re-entreno puede cambiarlo */
    int64_t t0 = AHORA_US();
    r->puntaje = ia_puntaje_detalle(&activo, x, e);
    r->us = (uint32_t)(AHORA_US() - t0);
    r->anomalia = r->puntaje > activo.umbral;
    SOLTAR();
#if CONFIG_ESP_TRACE_ENABLE
    SEGGER_SYSVIEW_OnUserStop(1);
#endif
    /* Diagnostico: la variable que el modelo peor reconstruye es el sensor sospechoso */
    float total = e[0] + e[1] + e[2] + e[3];
    int peor = 0;
    for (int i = 0; i < IA_ENTRADAS; i++) {
        r->aporte[i] = total > 0 ? (uint8_t)(100.0f * e[i] / total + 0.5f) : 0;
        if (e[i] > e[peor]) peor = i;
    }
    r->causa = r->anomalia ? peor : CAUSA_NINGUNA;
}
#else
void ia_iniciar(void) { ia_modelo_fabrica(&activo); }
#endif
