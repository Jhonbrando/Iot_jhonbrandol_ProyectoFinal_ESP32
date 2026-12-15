#include "config.h"
#if ES_GATEWAY

#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_http_server.h"
#include "web.h"
#include "radio.h"
#include "modelo_ia.h"
#include "reentreno.h"

#define PUNTOS 60                      /* historial por estacion */
#define SIN_DATO INT16_MIN

typedef struct {
    uint32_t t_ms;                     /* llegada al gateway, ms desde el arranque */
    int16_t  temp_x10, hum_x10, temp_suelo_x10;
    uint32_t luz_lux;
    uint8_t  aire_pct;
    uint32_t lluvia_volteos;
    bool     anomalia;                 /* veredicto de la IA */
    int8_t   causa;                    /* sensor sospechoso (ia_causa_t) */
    uint16_t puntaje_x1000;            /* error de reconstruccion x1000 (0xFFFF = sin modelo) */
} punto_t;

typedef struct {
    bool     visto, local;
    int      rssi;
    uint16_t seq;
    uint32_t ult_ms;
    int      n, cabeza;                /* anillo: n puntos validos, cabeza = siguiente */
    punto_t  p[PUNTOS];
    /* diagnostico de sensores: ultima anomalia y conteo total */
    uint32_t n_anom, n_total, ult_anom_ms;
    int8_t   ult_causa;
    uint8_t  ult_aporte[4];
    float    ult_puntaje;
} historial_t;

/* Lo escribe tarea_nube y lo lee la tarea del servidor HTTP: mutex */
static historial_t hist[NUM_ESTACIONES + 1];
static uint32_t periodo_ms = PERIODO_INICIAL_MS;
static uint8_t umbral_aire = 60;
static SemaphoreHandle_t mutex_web;

extern const char pagina_inicio[] asm("_binary_index_html_start");

static uint32_t ahora_ms(void)
{
    return (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
}

void web_registrar(const trama_datos_t *t, int rssi, bool local, const ia_resultado_t *ia)
{
    if (t->estacion < 1 || t->estacion > NUM_ESTACIONES) return;
    float pj = ia->puntaje * 1000.0f;
    punto_t p = {
        .t_ms = ahora_ms(),
        .temp_x10 = (t->flags & FLAG_DHT_OK) ? t->temp_x10 : SIN_DATO,
        .hum_x10 = (t->flags & FLAG_DHT_OK) ? (int16_t)t->hum_x10 : SIN_DATO,
        .temp_suelo_x10 = (t->flags & FLAG_DS_OK) ? t->temp_suelo_x10 : SIN_DATO,
        .luz_lux = t->luz_lux, .aire_pct = t->aire_pct, .lluvia_volteos = t->lluvia_volteos,
        .anomalia = ia->anomalia, .causa = ia->causa,
        .puntaje_x1000 = ia->faltante ? 0xFFFF : (pj > 65000 ? 65000 : (uint16_t)pj),
    };
    xSemaphoreTake(mutex_web, portMAX_DELAY);
    historial_t *h = &hist[t->estacion];
    h->visto = true;
    h->local = local;
    h->rssi = rssi;
    h->seq = t->secuencia;
    h->ult_ms = p.t_ms;
    h->n_total++;
    if (ia->anomalia) {
        h->n_anom++;
        h->ult_anom_ms = p.t_ms;
        h->ult_causa = ia->causa;
        memcpy(h->ult_aporte, ia->aporte, sizeof(h->ult_aporte));
        h->ult_puntaje = ia->puntaje;
    }
    h->p[h->cabeza] = p;
    h->cabeza = (h->cabeza + 1) % PUNTOS;
    if (h->n < PUNTOS) h->n++;
    xSemaphoreGive(mutex_web);
}

void web_config(uint32_t periodo, uint8_t umbral)
{
    if (!mutex_web) return;
    xSemaphoreTake(mutex_web, portMAX_DELAY);
    periodo_ms = periodo;
    umbral_aire = umbral;
    xSemaphoreGive(mutex_web);
}

static void dato(char *dst, size_t max, int16_t v)
{
    if (v == SIN_DATO) snprintf(dst, max, "null");
    else snprintf(dst, max, "%.1f", v / 10.0f);
}

static esp_err_t get_inicio(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, pagina_inicio, HTTPD_RESP_USE_STRLEN);
}

/* JSON por trozos: no hace falta un buffer grande para todo el historial */
static esp_err_t get_datos(httpd_req_t *req)
{
    static historial_t copia;          /* solo la usa la tarea del servidor (una a la vez) */
    char buf[200];

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    xSemaphoreTake(mutex_web, portMAX_DELAY);
    uint32_t periodo = periodo_ms;
    uint8_t umbral = umbral_aire;
    xSemaphoreGive(mutex_web);
    snprintf(buf, sizeof(buf), "{\"ahora_ms\":%lu,\"periodo_ms\":%lu,\"umbral_aire\":%u,"
             "\"ia\":{\"umbral\":%.4f,\"version\":%lu},\"estaciones\":[", (unsigned long)ahora_ms(),
             (unsigned long)periodo, umbral, ia_umbral(), (unsigned long)ia_version());
    httpd_resp_sendstr_chunk(req, buf);

    for (int id = 1; id <= NUM_ESTACIONES; id++) {
        xSemaphoreTake(mutex_web, portMAX_DELAY);
        copia = hist[id];              /* copia rapida y se suelta el mutex */
        xSemaphoreGive(mutex_web);

        char rssi[8] = "null";
        if (copia.visto && copia.rssi != RSSI_DESCONOCIDO) snprintf(rssi, sizeof(rssi), "%d", copia.rssi);
        snprintf(buf, sizeof(buf),
                 "%s{\"id\":%d,\"gateway\":%s,\"visto\":%s,\"via\":\"%s\",\"rssi\":%s,\"seq\":%u,"
                 "\"ult_ms\":%lu,",
                 id > 1 ? "," : "", id, id == GATEWAY_ID ? "true" : "false",
                 copia.visto ? "true" : "false", copia.local ? "local" : "lora", rssi, copia.seq,
                 (unsigned long)copia.ult_ms);
        httpd_resp_sendstr_chunk(req, buf);
        /* diagnostico: ultima anomalia, sensor sospechoso y aporte de cada variable al error */
        snprintf(buf, sizeof(buf),
                 "\"diag\":{\"n_anom\":%lu,\"n_total\":%lu,\"ult_ms\":%lu,\"causa\":%d,"
                 "\"aporte\":[%u,%u,%u,%u],\"puntaje\":%.3f},\"hist\":[",
                 (unsigned long)copia.n_anom, (unsigned long)copia.n_total,
                 (unsigned long)copia.ult_anom_ms, copia.n_anom ? copia.ult_causa : -1,
                 copia.ult_aporte[0], copia.ult_aporte[1], copia.ult_aporte[2], copia.ult_aporte[3],
                 copia.ult_puntaje);
        httpd_resp_sendstr_chunk(req, buf);

        int inicio = (copia.cabeza - copia.n + PUNTOS) % PUNTOS;    /* del mas viejo al nuevo */
        for (int k = 0; k < copia.n; k++) {
            const punto_t *p = &copia.p[(inicio + k) % PUNTOS];
            char t[12], h[12], ts[12];
            dato(t, sizeof(t), p->temp_x10);
            dato(h, sizeof(h), p->hum_x10);
            dato(ts, sizeof(ts), p->temp_suelo_x10);
            char pj[12] = "null";
            if (p->puntaje_x1000 != 0xFFFF) snprintf(pj, sizeof(pj), "%.3f", p->puntaje_x1000 / 1000.0f);
            /* [t_ms, temp, hum, temp_suelo, luz, aire, lluvia_mm, anomalia, causa, puntaje] */
            snprintf(buf, sizeof(buf), "%s[%lu,%s,%s,%s,%lu,%u,%.2f,%d,%d,%s]", k ? "," : "",
                     (unsigned long)p->t_ms, t, h, ts, (unsigned long)p->luz_lux, p->aire_pct,
                     p->lluvia_volteos * MM_POR_VOLTEO, p->anomalia, p->causa, pj);
            httpd_resp_sendstr_chunk(req, buf);
        }
        httpd_resp_sendstr_chunk(req, "]}");
    }
    httpd_resp_sendstr_chunk(req, "]}");
    return httpd_resp_sendstr_chunk(req, NULL);         /* fin de la respuesta */
}

/* /api/reentreno: estado del ultimo re-entrenamiento. Con ?ya=1 pide uno ahora (exposicion). */
static esp_err_t get_reentreno(httpd_req_t *req)
{
    char q[16];
    bool pedir = httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK && strstr(q, "ya=1");
    if (pedir) reentreno_solicitar();
    reentreno_estado_t r;
    reentreno_estado(&r);
    char buf[420];
    snprintf(buf, sizeof(buf),
             "{\"pedido\":%s,\"version\":%lu,\"umbral\":%.4f,\"intentos\":%lu,\"adoptados\":%lu,"
             "\"ultimo\":{\"hecho\":%s,\"adoptado\":%s,\"fuente\":\"%s\",\"muestras\":%lu,"
             "\"lectura_ms\":%lu,\"entreno_ms\":%lu,\"us_por_muestra\":%.1f,\"falsas_antes\":%.4f,"
             "\"falsas_despues\":%.4f,\"deteccion\":%.4f}}",
             pedir ? "true" : "false", (unsigned long)ia_version(), ia_umbral(),
             (unsigned long)r.intentos, (unsigned long)r.adoptados, r.hecho ? "true" : "false",
             r.adoptado ? "true" : "false", r.fuente, (unsigned long)r.muestras,
             (unsigned long)r.lectura_ms, (unsigned long)r.entreno_ms, r.us_por_muestra,
             r.falsas_antes, r.falsas_despues, r.deteccion);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, buf);
}

void web_iniciar(void)
{
    mutex_web = xSemaphoreCreateMutex();
    httpd_config_t c = HTTPD_DEFAULT_CONFIG();
    c.stack_size = 6144;
    httpd_handle_t srv = NULL;
    if (httpd_start(&srv, &c) != ESP_OK) {
        printf("web: no se pudo iniciar el servidor\n");
        return;
    }
    httpd_uri_t inicio = { .uri = "/", .method = HTTP_GET, .handler = get_inicio };
    httpd_uri_t datos = { .uri = "/api/datos", .method = HTTP_GET, .handler = get_datos };
    httpd_register_uri_handler(srv, &inicio);
    httpd_register_uri_handler(srv, &datos);
    httpd_uri_t reent = { .uri = "/api/reentreno", .method = HTTP_GET, .handler = get_reentreno };
    httpd_register_uri_handler(srv, &reent);
    printf("web: tablero en el puerto 80 (Wokwi: http://localhost:8180)\n");
}

#endif
