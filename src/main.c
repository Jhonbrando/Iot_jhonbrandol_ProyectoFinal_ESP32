/*
 * Proyecto final: Red de estaciones meteorologicas con LoRa, FreeRTOS y MQTT
 * ESP32 - ESP-IDF 6.1 - componente espressif/mqtt - Wokwi
 *
 * VERSION ESP32 COORDINADOR (con IA en el borde)
 *
 *  Estacion 2 --LoRa--\
 *  Estacion 3 --LoRa---+-- Estacion 1 (COORDINADOR ESP32 + IA) --WiFi/MQTT--> broker --> panel
 *  Estacion 4 --LoRa--/
 *
 * El coordinador pasa cada medicion por un autoencoder (modelo_ia.c) que marca anomalias
 * y mide cuanto tarda la inferencia (se publica en el JSON y en el latido).
 *
 * Cada estacion mide temperatura y humedad del aire (DHT22), temperatura del suelo (DS18B20),
 * luz (LDR), calidad del aire (MQ-2) y lluvia (pluviometro de cubeta). Las remotas transmiten por LoRa; el gateway recibe,
 * valida, detecta tramas perdidas y estaciones caidas, y publica todo en la nube. Desde el
 * panel se cambia el periodo y el umbral de calidad del aire; el gateway lo reenvia por LoRa (bajada).
 *
 * Tareas (prioridad, nucleo). Nucleo 1: adquisicion e IA. Nucleo 0: comunicacion.
 *   pluvio (5, 1)    ISR del pluviometro -> semaforo -> antirrebote -> contador
 *   muestreo (4, 1)  GPTimer -> notificacion -> lee sensores (+ anemometro PCNT) -> cola
 *   rx_lora (4, 1)   [coord] recibe tramas, valida CRC, responde con la configuracion
 *   ia (3, 1)        [coord] saca de la cola, corre el autoencoder -> cola_nube
 *   nube (3, 0)      [coord] publica por MQTT; sin red, a la microSD; latido (R9)
 *   sd (2, 0)        [coord] duena de la microSD: registro CSV y reenvio de pendientes
 *   indicador (1, 0) [coord] LED de estado (R10); los datos se ven en el celular (tablero web)
 *   radio (3, 1)     [remotas] saca de la cola, transmite por LoRa y escucha la bajada
 *   mqtt_task, Tmr Svc, WiFi, lwIP, httpd: las crean ESP-IDF y FreeRTOS
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/timers.h"
#include "driver/gptimer.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "config.h"
#include "modelo_ia.h"
#include "sensores.h"
#include "trama.h"
#include "radio.h"
#include "nube.h"
#include "web.h"
#include "anemometro.h"
#include "almacen.h"
#include "indicador.h"
#include "monitor.h"
#include "reentreno.h"

/* ===================== Configuracion compartida (mutex) ===================== */
typedef struct {
    uint8_t  version;
    uint32_t periodo_ms;
    uint8_t  umbral_aire;      /* % del MQ-2 desde el cual hay alarma de aire */
} cfg_t;

static cfg_t cfg = { .version = 0, .periodo_ms = PERIODO_INICIAL_MS, .umbral_aire = 60 };
static SemaphoreHandle_t mutex_cfg;

static cfg_t cfg_leer(void)
{
    xSemaphoreTake(mutex_cfg, portMAX_DELAY);
    cfg_t c = cfg;
    xSemaphoreGive(mutex_cfg);
    return c;
}

/* ===================== Muestreo con temporizador de hardware ===================== */
static TaskHandle_t h_muestreo;
static gptimer_handle_t temporizador;
static uint16_t secuencia;
static uint32_t perdidas_cola;        /* muestras descartadas por cola llena */

static bool IRAM_ATTR al_alarma(gptimer_handle_t t, const gptimer_alarm_event_data_t *e, void *ctx)
{
    BaseType_t despertar = pdFALSE;
    vTaskNotifyGiveFromISR(h_muestreo, &despertar);
    return despertar == pdTRUE;
}

static void temporizador_periodo(uint32_t periodo_ms)    /* 1 MHz: 1 cuenta = 1 us */
{
    gptimer_alarm_config_t al = {
        .alarm_count = (uint64_t)periodo_ms * 1000, .reload_count = 0,
        .flags.auto_reload_on_alarm = true,
    };
    gptimer_set_raw_count(temporizador, 0);
    gptimer_set_alarm_action(temporizador, &al);
}

static void temporizador_iniciar(uint32_t periodo_ms)
{
    gptimer_config_t tc = { .clk_src = GPTIMER_CLK_SRC_DEFAULT, .direction = GPTIMER_COUNT_UP,
                            .resolution_hz = 1000000 };
    ESP_ERROR_CHECK(gptimer_new_timer(&tc, &temporizador));
    gptimer_event_callbacks_t cbs = { .on_alarm = al_alarma };
    ESP_ERROR_CHECK(gptimer_register_event_callbacks(temporizador, &cbs, NULL));
    temporizador_periodo(periodo_ms);
    ESP_ERROR_CHECK(gptimer_enable(temporizador));
    ESP_ERROR_CHECK(gptimer_start(temporizador));
}

static void cfg_aplicar(const cfg_t *nueva)
{
    xSemaphoreTake(mutex_cfg, portMAX_DELAY);
    bool cambia_periodo = (nueva->periodo_ms != cfg.periodo_ms);
    cfg = *nueva;                                   /* copia completa dentro del mutex */
    xSemaphoreGive(mutex_cfg);
    if (cambia_periodo) {
        temporizador_periodo(nueva->periodo_ms);
    }
#if ES_GATEWAY
    web_config(nueva->periodo_ms, nueva->umbral_aire);
#endif
    printf("config v%u -> periodo %lu ms, umbral de aire %u %%\n", nueva->version,
           (unsigned long)nueva->periodo_ms, nueva->umbral_aire);
}

static void armar_trama(trama_datos_t *t, const lecturas_t *l)
{
    memset(t, 0, sizeof(*t));
    t->tipo = TRAMA_DATOS;
    t->estacion = ESTACION_ID;
    t->secuencia = ++secuencia;
    t->flags = l->dht_ok ? FLAG_DHT_OK : 0;
    t->cfg_version = cfg_leer().version;
    t->temp_x10 = (int16_t)(l->temperatura_c * 10.0f + (l->temperatura_c >= 0 ? 0.5f : -0.5f));
    t->hum_x10 = (uint16_t)(l->humedad_pct * 10.0f + 0.5f);
    if (l->ds_ok) t->flags |= FLAG_DS_OK;
    t->temp_suelo_x10 = (int16_t)(l->temp_suelo_c * 10.0f + (l->temp_suelo_c >= 0 ? 0.5f : -0.5f));
    t->luz_lux = l->luz_lux;
    t->aire_pct = (uint8_t)l->aire_pct;
    t->lluvia_volteos = l->lluvia_volteos;
    trama_sellar(t, sizeof(*t));
}

static QueueHandle_t cola;            /* remotas: trama_datos_t | gateway: paquete_t */

#if ES_GATEWAY
/* =====================================================================
 *                              GATEWAY
 * ===================================================================== */
typedef struct {
    trama_datos_t t;
    int  rssi;
    bool local;                       /* true: medida del propio gateway */
    int64_t t_rx_us;                  /* cuando llego (o se midio): para la latencia hasta la nube */
    float viento_kmh;                 /* solo la estacion 1 (anemometro); < 0 = sin dato */
    ia_resultado_t ia;                /* lo llena tarea_ia */
} paquete_t;

/* Metricas del coordinador (se publican en el latido) */
static struct {
    uint32_t n_ia, n_anomalias, ia_us_max, lat_us_max, n_pub;
    uint64_t ia_us_suma, lat_us_suma;
    uint32_t perdidas_ia;             /* cola_nube llena: la IA no pudo entregar */
    uint32_t sin_red;                 /* mensajes sin red y sin microSD: perdidos */
    uint32_t diferidos;               /* mensajes guardados en la microSD por falta de red */
} met;

static TaskHandle_t h_nube;
static QueueHandle_t cola_nube;       /* tarea_ia -> tarea_nube (paquete_t con la IA hecha) */

/* --- Configuracion desde el panel (corre en mqtt_task: no bloquear) --- */
static bool leer_entero(const char *json, const char *clave, int *valor)
{
    char patron[24];
    snprintf(patron, sizeof(patron), "\"%s\":", clave);
    const char *p = strstr(json, patron);
    if (!p) return false;
    *valor = atoi(p + strlen(patron));
    return true;
}

static int limitar(int v, int minimo, int maximo)
{
    return v < minimo ? minimo : (v > maximo ? maximo : v);
}

static void config_recibida(const char *datos, int largo)
{
    char json[200];
    if (largo <= 0 || largo >= (int)sizeof(json)) {
        printf("config: vacia o demasiado larga, se ignora\n");
        return;
    }
    memcpy(json, datos, largo);
    json[largo] = '\0';                              /* MQTT no termina en '\0' */
    int version, periodo, umbral;
    if (!leer_entero(json, "version", &version) || !leer_entero(json, "periodo_ms", &periodo)) {
        printf("config: ilegible, se ignora\n");
        return;
    }
    cfg_t nueva = cfg_leer();
    nueva.version = (uint8_t)version;
    nueva.periodo_ms = limitar(periodo, PERIODO_MIN_MS, PERIODO_MAX_MS);   /* validar siempre */
    if (leer_entero(json, "umbral", &umbral)) {
        nueva.umbral_aire = limitar(umbral, 0, 100);
    }
    cfg_aplicar(&nueva);                             /* las remotas la reciben por LoRa */
}

/* --- Muestreo propio --- */
static void tarea_muestreo(void *arg)
{
    lecturas_t l;
    while (1) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);     /* bloqueada hasta la alarma del GPTimer */
        sensores_leer(&l);
        paquete_t p = { .rssi = RSSI_DESCONOCIDO, .local = true, .t_rx_us = esp_timer_get_time() };
        p.viento_kmh = anemometro_leer_kmh();        /* PCNT: pulsos contados en el periodo */
        armar_trama(&p.t, &l);
        if (xQueueSend(cola, &p, 0) != pdTRUE) {
            perdidas_cola++;
            printf("muestreo: cola llena, muestra %u perdida\n", p.t.secuencia);
        }
    }
}

/* --- Recepcion LoRa y bajada de configuracion --- */
static void tarea_rx_lora(void *arg)
{
    uint8_t buf[TRAMA_MAX];
    size_t n;
    int rssi;
    while (1) {
        if (!radio_recibir(buf, &n, &rssi, portMAX_DELAY)) continue;
        if (!trama_valida(buf, n, TRAMA_DATOS, sizeof(trama_datos_t))) {
            continue;                                /* ajena, corrupta o de bajada */
        }
        paquete_t p = { .rssi = rssi, .local = false, .t_rx_us = esp_timer_get_time(), .viento_kmh = -1 };
        memcpy(&p.t, buf, sizeof(p.t));
        if (p.t.estacion < 1 || p.t.estacion > NUM_ESTACIONES || p.t.estacion == GATEWAY_ID) {
            continue;
        }
        if (xQueueSend(cola, &p, 0) != pdTRUE) {
            perdidas_cola++;
        }

        /* La estacion escucha VENTANA_RX_MS despues de transmitir: si su configuracion
           esta vieja, se la mandamos en esa ventana. */
        cfg_t c = cfg_leer();
        if (p.t.cfg_version != c.version) {
            trama_config_t b = {
                .tipo = TRAMA_CONFIG, .destino = p.t.estacion, .cfg_version = c.version,
                .umbral_aire = c.umbral_aire, .periodo_ms = c.periodo_ms,
            };
            trama_sellar(&b, sizeof(b));
            vTaskDelay(pdMS_TO_TICKS(100));          /* deja que la estacion pase a recepcion */
            bool ok = radio_enviar((const uint8_t *)&b, sizeof(b));
            printf("lora: config v%u -> estacion %u %s\n", c.version, p.t.estacion,
                   ok ? "enviada" : "ERROR");
        }
    }
}

/* --- Estado de cada estacion, lo lleva solo tarea_nube --- */
typedef struct {
    bool       visto, en_linea;
    uint16_t   ult_seq;
    uint32_t   perdidas;              /* tramas perdidas (huecos en la secuencia) */
    uint32_t   ult_volteos;
    TickType_t ult_tick;
} estacion_t;

static estacion_t est[NUM_ESTACIONES + 1];

static void publicar_estado_estacion(int id, const char *estado)
{
    char json[80];
    snprintf(json, sizeof(json), "{\"tipo\":\"estacion\",\"est\":%d,\"estado\":\"%s\"}", id, estado);
    nube_publicar(TEMA_TELEMETRIA, json, 1, 0);
    printf("nube: estacion %d %s\n", id, estado);
}

/* --- IA en el borde, en el nucleo 1: no compite con WiFi/MQTT por la CPU --- */
static void tarea_ia(void *arg)
{
    paquete_t p;
    while (1) {
        xQueueReceive(cola, &p, portMAX_DELAY);
        const trama_datos_t *t = &p.t;
        ia_evaluar(t->temp_x10 / 10.0f, t->hum_x10 / 10.0f, t->temp_suelo_x10 / 10.0f, (float)t->luz_lux,
                   t->flags & FLAG_DHT_OK, t->flags & FLAG_DS_OK, &p.ia);
        if (!p.ia.anomalia) {                        /* respaldo del re-entreno si no hay microSD */
            const float x[IA_ENTRADAS] = { t->temp_x10 / 10.0f, t->hum_x10 / 10.0f,
                                           t->temp_suelo_x10 / 10.0f, (float)t->luz_lux };
            reentreno_agregar(x);
        }
        if (xQueueSend(cola_nube, &p, 0) != pdTRUE) met.perdidas_ia++;   /* sin espera */
    }
}

/* Fecha local para el CSV (hora de internet por SNTP; si aun no hay, queda vacia) */
static void fecha(char *s, size_t n)
{
    time_t ahora = time(NULL);
    struct tm h;
    if (ahora < 1700000000) { s[0] = '\0'; return; }
    localtime_r(&ahora, &h);
    strftime(s, n, "%Y-%m-%d %H:%M:%S", &h);
}

static void publicar_medida(const paquete_t *p)
{
    const trama_datos_t *t = &p->t;
    estacion_t *e = &est[t->estacion];
    cfg_t c = cfg_leer();

    /* Tramas perdidas: huecos en la secuencia (si salta mucho, la estacion se reinicio) */
    if (e->visto) {
        uint16_t hueco = (uint16_t)(t->secuencia - e->ult_seq - 1);
        if (hueco > 0 && hueco < 1000) e->perdidas += hueco;
    }
    /* Lluvia del intervalo a partir del acumulado (no se pierde aunque falte una trama) */
    uint32_t volteos_int = (e->visto && t->lluvia_volteos >= e->ult_volteos)
                           ? t->lluvia_volteos - e->ult_volteos : 0;
    if (!e->en_linea) publicar_estado_estacion(t->estacion, "en_linea");
    e->visto = e->en_linea = true;
    e->ult_seq = t->secuencia;
    e->ult_volteos = t->lluvia_volteos;
    e->ult_tick = xTaskGetTickCount();

    /* Un sensor que no respondio se publica como null, no como 0 */
    char temp[12] = "null", hum[12] = "null", tsuelo[12] = "null", rssi[8] = "null";
    if (t->flags & FLAG_DHT_OK) {
        snprintf(temp, sizeof(temp), "%.1f", t->temp_x10 / 10.0f);
        snprintf(hum, sizeof(hum), "%.1f", t->hum_x10 / 10.0f);
    }
    if (t->flags & FLAG_DS_OK) {
        snprintf(tsuelo, sizeof(tsuelo), "%.1f", t->temp_suelo_x10 / 10.0f);
    }
    if (p->rssi != RSSI_DESCONOCIDO) snprintf(rssi, sizeof(rssi), "%d", p->rssi);

    /* IA en el borde (ya la corrio tarea_ia en el nucleo 1) */
    const ia_resultado_t *ia = &p->ia;
    char puntaje[12] = "null";
    if (!ia->faltante) {
        snprintf(puntaje, sizeof(puntaje), "%.4f", ia->puntaje);
        met.n_ia++;
        met.ia_us_suma += ia->us;
        if (ia->us > met.ia_us_max) met.ia_us_max = ia->us;
    }
    if (ia->anomalia) met.n_anomalias++;
    char viento[12] = "null";
    if (p->viento_kmh >= 0) snprintf(viento, sizeof(viento), "%.1f", p->viento_kmh);

    static char json[480];                           /* solo la usa tarea_nube */
    int n = snprintf(json, sizeof(json),
             "{\"tipo\":\"meteo\",\"est\":%u,\"via\":\"%s\",\"seq\":%u,\"temp\":%s,\"hum\":%s,"
             "\"temp_suelo\":%s,\"luz_lux\":%lu,\"aire\":%u,\"lluvia_mm\":%.2f,"
             "\"lluvia_int_mm\":%.2f,\"viento_kmh\":%s,\"alarma_aire\":%s,\"rssi\":%s,"
             "\"anomalia\":%s,\"ia_puntaje\":%s,\"ia_us\":%lu,\"ia_causa\":%d,\"coord\":\"esp32\"",
             t->estacion, p->local ? "local" : "lora", t->secuencia, temp, hum, tsuelo,
             (unsigned long)t->luz_lux, t->aire_pct, t->lluvia_volteos * MM_POR_VOLTEO,
             volteos_int * MM_POR_VOLTEO, viento, t->aire_pct >= c.umbral_aire ? "true" : "false", rssi,
             ia->anomalia ? "true" : "false", puntaje, (unsigned long)ia->us, ia->causa);
    /* latencia: desde que llego la trama (o se midio) hasta ahora: cola + IA + armar el JSON */
    uint32_t lat_us = (uint32_t)(esp_timer_get_time() - p->t_rx_us);
    snprintf(json + n, sizeof(json) - n, ",\"lat_us\":%lu}", (unsigned long)lat_us);
    met.n_pub++;
    met.lat_us_suma += lat_us;
    if (lat_us > met.lat_us_max) met.lat_us_max = lat_us;

    /* Registro en la microSD: TODAS las mediciones, haya red o no */
    static char csv[200], f[24];
    fecha(f, sizeof(f));
    snprintf(csv, sizeof(csv), "%s,%lu,%u,%s,%u,%s,%s,%s,%lu,%u,%.2f,%s,%s,%d,%s,%lu,%lu",
             f, (unsigned long)(esp_timer_get_time() / 1000000), t->estacion, p->local ? "local" : "lora",
             t->secuencia, strcmp(temp, "null") ? temp : "", strcmp(hum, "null") ? hum : "",
             strcmp(tsuelo, "null") ? tsuelo : "", (unsigned long)t->luz_lux, t->aire_pct,
             t->lluvia_volteos * MM_POR_VOLTEO, p->viento_kmh >= 0 ? viento : "",
             strcmp(rssi, "null") ? rssi : "", ia->anomalia, strcmp(puntaje, "null") ? puntaje : "",
             (unsigned long)ia->us, (unsigned long)lat_us);
    almacen_registrar(csv);

    /* Nube: con red se publica; sin red, se guarda en la microSD para subirlo despues */
    if (nube_publicar(TEMA_TELEMETRIA, json, 0, 0)) {
        printf("nube: -> %s\n", json);
        return;
    }
    almacen_estado_t sd;
    almacen_estado(&sd);
    if (sd.ok) {
        json[strlen(json) - 1] = '\0';                /* marca de diferido antes de la '}' */
        strncat(json, ",\"diferido\":true}", sizeof(json) - strlen(json) - 1);
        almacen_pendiente(json);
        met.diferidos++;
        printf("nube: sin red, medicion %u de E%u guardada en la microSD\n", t->secuencia, t->estacion);
    } else {
        met.sin_red++;
        printf("nube: sin red y sin microSD, medicion %u de E%u perdida\n", t->secuencia, t->estacion);
    }
}

static void publicar_latido(void)
{
    cfg_t c = cfg_leer();
    TickType_t ahora = xTaskGetTickCount();
    TickType_t limite = pdMS_TO_TICKS(3 * c.periodo_ms + 10000);   /* 3 periodos sin noticias */
    for (int id = 1; id <= NUM_ESTACIONES; id++) {
        if (est[id].en_linea && ahora - est[id].ult_tick > limite) {
            est[id].en_linea = false;
            publicar_estado_estacion(id, "sin_senal");
        }
    }
    /* Salud (R9): memoria, pila minima de CADA tarea, perdidas, carga de cada nucleo,
       microSD y metricas de la IA. */
    monitor_t mon;
    static char tareas[1200];
    monitor_medir(&mon, tareas, sizeof(tareas));
    almacen_estado_t sd;
    almacen_estado(&sd);
    uint32_t up = (uint32_t)(esp_timer_get_time() / 1000000);
    /* cuanto se guarda por dia y para cuantos dias alcanza la tarjeta, al ritmo actual */
    double bytes_dia = up ? (double)sd.bytes * 86400.0 / up : 0;
    double dias = bytes_dia > 0 ? (double)sd.libre / bytes_dia : 0;
    uint32_t heap = esp_get_free_heap_size();
    reentreno_estado_t re;
    reentreno_estado(&re);

    static char json[2100];                          /* solo la usa tarea_nube */
    int n = snprintf(json, sizeof(json),
             "{\"tipo\":\"latido\",\"coord\":\"esp32\",\"ia_ver\":%lu,\"ia_umbral\":%.4f,"
             "\"reent_n\":%lu,\"reent_adopt\":%lu,\"reent_ms\":%lu,",
             (unsigned long)ia_version(), ia_umbral(), (unsigned long)re.intentos,
             (unsigned long)re.adoptados, (unsigned long)re.entreno_ms);
    snprintf(json + n, sizeof(json) - n,
             "\"heap\":%lu,\"heap_min\":%lu,\"heap_total\":%lu,"
             "\"perdidas_cola\":%lu,\"perdidas_ia\":%lu,\"perdidas_e2\":%lu,\"perdidas_e3\":%lu,"
             "\"perdidas_e4\":%lu,\"sin_red\":%lu,\"diferidos\":%lu,\"cfg\":%u,"
             "\"ia_param\":%d,\"ia_n\":%lu,\"ia_us_prom\":%.1f,\"ia_us_max\":%lu,\"anomalias\":%lu,"
             "\"lat_us_prom\":%.0f,\"lat_us_max\":%lu,\"cpu_mhz\":%d,\"nucleos\":%d,"
             "\"carga_n0\":%.1f,\"carga_n1\":%.1f,"
             "\"sd\":%s,\"sd_reg\":%lu,\"sd_bytes\":%llu,\"sd_pend\":%lu,\"sd_reenv\":%lu,\"sd_perdidas\":%lu,"
             "\"sd_libre_mb\":%llu,\"sd_bytes_dia\":%.0f,\"sd_dias\":%.0f,\"uptime_s\":%lu,%s}",
             (unsigned long)heap, (unsigned long)esp_get_minimum_free_heap_size(),
             (unsigned long)heap_caps_get_total_size(MALLOC_CAP_DEFAULT),
             (unsigned long)perdidas_cola, (unsigned long)met.perdidas_ia, (unsigned long)est[2].perdidas,
             (unsigned long)est[3].perdidas, (unsigned long)est[4].perdidas, (unsigned long)met.sin_red, (unsigned long)met.diferidos,
             c.version, ia_parametros(), (unsigned long)met.n_ia,
             met.n_ia ? (double)met.ia_us_suma / met.n_ia : 0.0, (unsigned long)met.ia_us_max,
             (unsigned long)met.n_anomalias,
             met.n_pub ? (double)met.lat_us_suma / met.n_pub : 0.0,
             (unsigned long)met.lat_us_max, CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ, mon.nucleos,
             mon.carga[0], mon.nucleos > 1 ? mon.carga[1] : 0.0f,
             sd.ok ? "true" : "false", (unsigned long)sd.registros, (unsigned long long)sd.bytes,
             (unsigned long)sd.pendientes, (unsigned long)sd.reenviados, (unsigned long)sd.perdidas,
             (unsigned long long)(sd.libre >> 20), bytes_dia, dias, (unsigned long)up, tareas);
    bool ok = nube_publicar(TEMA_TELEMETRIA, json, 0, 0);
    printf("nube: latido%s %s\n", ok ? "" : " (sin red, no se publico)", json);
}

static void tarea_nube(void *arg)
{
    paquete_t p;
    while (1) {
        /* Ya no se bloquea esperando la red: sin conexion, las mediciones van a la microSD
           y la cola nunca se llena por culpa de un corte (antes: perdidas_cola). */
        if (xQueueReceive(cola_nube, &p, pdMS_TO_TICKS(1000)) == pdTRUE) {
            web_registrar(&p.t, p.rssi, p.local, &p.ia);    /* el tablero local no depende del broker */
            publicar_medida(&p);
        }
        if (ulTaskNotifyTake(pdTRUE, 0)) publicar_latido();
    }
}

static void al_vencer_latido(TimerHandle_t t)        /* corre en Tmr Svc: no bloquear */
{
    xTaskNotifyGive(h_nube);
}

static void iniciar_rol(void)
{
    cola = xQueueCreate(12, sizeof(paquete_t));      /* muestreo y rx_lora -> ia */
    cola_nube = xQueueCreate(12, sizeof(paquete_t)); /* ia -> nube */
    indicador_iniciar();                             /* LED de estado: primero, para ver el arranque */
    anemometro_iniciar();
    almacen_iniciar();                               /* microSD (si no hay, se sigue sin ella) */
    ia_iniciar();                                    /* modelo de fabrica en RAM (antes de tarea_ia) */
    nube_iniciar(config_recibida);
    web_iniciar();                                   /* tablero: http://localhost:8180 en Wokwi */
    xTaskCreatePinnedToCore(tarea_nube, "nube", 4096, NULL, 3, &h_nube, NUCLEO_RED);
    xTaskCreatePinnedToCore(tarea_ia, "ia", 3072, NULL, 3, NULL, NUCLEO_APP);
    xTaskCreatePinnedToCore(tarea_rx_lora, "rx_lora", 3072, NULL, 4, NULL, NUCLEO_APP);
    reentreno_iniciar();                             /* re-entreno de la IA: nucleo 1, prioridad 1 */
    xTimerStart(xTimerCreate("latido", pdMS_TO_TICKS(LATIDO_MS), pdTRUE, NULL, al_vencer_latido), 0);
}

#else
/* =====================================================================
 *                        ESTACION REMOTA (2, 3 y 4)
 * ===================================================================== */
static uint32_t fallos_tx;

static void tarea_muestreo(void *arg)
{
    lecturas_t l;
    trama_datos_t t;
    while (1) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);     /* bloqueada hasta la alarma del GPTimer */
        sensores_leer(&l);
        armar_trama(&t, &l);
        printf("muestreo: #%u aire %.1f C %.1f %% | suelo %.1f C | luz %lu lx | gases %d %% | "
               "lluvia %.2f mm%s%s\n",
               t.secuencia, l.temperatura_c, l.humedad_pct, l.temp_suelo_c,
               (unsigned long)l.luz_lux, l.aire_pct, l.lluvia_volteos * MM_POR_VOLTEO,
               l.dht_ok ? "" : " (DHT22 sin respuesta)", l.ds_ok ? "" : " (DS18B20 sin respuesta)");
        if (xQueueSend(cola, &t, 0) != pdTRUE) {     /* no espera: el muestreo nunca se frena */
            perdidas_cola++;
            printf("muestreo: cola llena, muestra %u perdida\n", t.secuencia);
        }
    }
}

/* Transmite y luego abre una ventana de recepcion para la configuracion (como LoRaWAN clase A) */
static void tarea_radio(void *arg)
{
    trama_datos_t t;
    uint8_t buf[TRAMA_MAX];
    size_t n;
    int rssi;
    while (1) {
        xQueueReceive(cola, &t, portMAX_DELAY);
        vTaskDelay(pdMS_TO_TICKS(esp_random() % 500));   /* desfase aleatorio: menos choques */
        while (radio_recibir(buf, &n, &rssi, 0)) {
            /* descarta lo que se oyo fuera de la ventana (tramas de otras estaciones) */
        }
        MARCA_INICIO(MARCA_LORA_TX);                     /* SystemView: duracion de la transmision */
        bool ok = radio_enviar((const uint8_t *)&t, sizeof(t));
        MARCA_FIN(MARCA_LORA_TX);
        if (!ok) fallos_tx++;
        printf("lora: trama %u (%u bytes) %s | fallos %lu\n", t.secuencia, (unsigned)sizeof(t),
               ok ? "enviada" : "NO enviada", (unsigned long)fallos_tx);
        if (!ok) continue;

        TickType_t fin = xTaskGetTickCount() + pdMS_TO_TICKS(VENTANA_RX_MS);
        TickType_t ahora;
        while ((ahora = xTaskGetTickCount()) < fin) {
            if (!radio_recibir(buf, &n, &rssi, fin - ahora)) continue;
            if (!trama_valida(buf, n, TRAMA_CONFIG, sizeof(trama_config_t))) continue;
            trama_config_t b;
            memcpy(&b, buf, sizeof(b));
            if (b.destino != ESTACION_ID) continue;
            cfg_t nueva = {
                .version = b.cfg_version,
                .periodo_ms = (b.periodo_ms < PERIODO_MIN_MS) ? PERIODO_MIN_MS :
                              (b.periodo_ms > PERIODO_MAX_MS) ? PERIODO_MAX_MS : b.periodo_ms,
                .umbral_aire = b.umbral_aire,
            };
            printf("lora: llego configuracion del coordinador\n");
            cfg_aplicar(&nueva);
            break;
        }
    }
}

static void iniciar_rol(void)
{
    cola = xQueueCreate(6, sizeof(trama_datos_t));
#if !RADIO_SX1276
    nube_iniciar(NULL);              /* solo para llegar al "aire" del LoRa simulado */
#endif
    xTaskCreatePinnedToCore(tarea_radio, "radio", 3072, NULL, 3, NULL, NUCLEO_APP);
}
#endif

/* ===================================================================== */
void app_main(void)
{
    printf("Estacion meteorologica %d (%s), LoRa %s, equipo %s\n", ESTACION_ID,
           ES_GATEWAY ? "GATEWAY" : "remota", RADIO_SX1276 ? "SX1276" : "simulado", ID_EQUIPO);

    mutex_cfg = xSemaphoreCreateMutex();
    sensores_iniciar();
    if (!radio_iniciar()) {
        printf("lora: la radio no arranco; se sigue midiendo sin enlace\n");
    }
    iniciar_rol();

    xTaskCreatePinnedToCore(tarea_muestreo, "muestreo", 4096, NULL, 4, &h_muestreo, NUCLEO_APP);
    temporizador_iniciar(PERIODO_INICIAL_MS);       /* despues de crear la tarea: la ISR la usa */
    xTaskNotifyGive(h_muestreo);                    /* primera muestra de inmediato */
#if CONFIG_ESP_TRACE_ENABLE
    traza_memoria_iniciar();                        /* memoria como mensajes en SystemView */
#endif
}
