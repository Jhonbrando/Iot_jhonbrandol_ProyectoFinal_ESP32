#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "driver/spi_master.h"
#include "driver/sdspi_host.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include "config.h"
#include "nube.h"
#include "almacen.h"

#define ARCH_DATOS   SD_MONTAJE "/datos.csv"
#define ARCH_PEND    SD_MONTAJE "/pend.txt"
#define LINEA_MAX    480
#define LOTE_REENVIO 10                   /* mensajes por vuelta al reenviar (no saturar MQTT) */

typedef enum { ITEM_DATOS, ITEM_PENDIENTE } tipo_item_t;
typedef struct {
    tipo_item_t tipo;
    char        texto[LINEA_MAX];
} item_t;

static QueueHandle_t cola_sd;
static SemaphoreHandle_t mutex_est;       /* el latido lee el estado desde otra tarea */
static almacen_estado_t est;
static long pos_reenvio;                  /* hasta donde se reenvio pend.txt */

static const char *CABECERA =
    "fecha,uptime_s,est,via,seq,temp,hum,temp_suelo,luz_lux,aire,lluvia_mm,viento_kmh,rssi,"
    "anomalia,ia_puntaje,ia_us,lat_us\n";

static void sumar(uint64_t bytes, bool registro, int pend, bool perdida)
{
    xSemaphoreTake(mutex_est, portMAX_DELAY);
    est.bytes += bytes;
    if (registro) est.registros++;
    est.pendientes += pend;
    if (pend < 0) est.reenviados += -pend;
    if (perdida) est.perdidas++;
    xSemaphoreGive(mutex_est);
}

static bool agregar(const char *ruta, const char *texto, const char *cabecera)
{
    struct stat st;
    bool nuevo = stat(ruta, &st) != 0;
    FILE *f = fopen(ruta, "a");           /* abrir-escribir-cerrar: un corte de energia */
    if (!f) return false;                 /* pierde a lo sumo la linea en curso */
    size_t n = 0;
    if (nuevo && cabecera) n += fwrite(cabecera, 1, strlen(cabecera), f);
    n += fwrite(texto, 1, strlen(texto), f);
    n += fwrite("\n", 1, 1, f);
    bool ok = fclose(f) == 0;
    if (ok) sumar(n, false, 0, false);
    return ok;
}

/* Sube un lote de mensajes guardados; si la red cae a mitad, sigue despues desde ahi */
static void reenviar_lote(char *linea)
{
    FILE *f = fopen(ARCH_PEND, "r");
    if (!f) {
        xSemaphoreTake(mutex_est, portMAX_DELAY);
        est.pendientes = 0;
        xSemaphoreGive(mutex_est);
        return;
    }
    fseek(f, pos_reenvio, SEEK_SET);
    int enviados = 0;
    bool fin = false;
    while (enviados < LOTE_REENVIO) {
        long antes = ftell(f);
        if (!fgets(linea, LINEA_MAX, f)) { fin = true; break; }
        linea[strcspn(linea, "\r\n")] = '\0';
        if (linea[0] && !nube_publicar(TEMA_TELEMETRIA, linea, 0, 0)) {
            pos_reenvio = antes;          /* se cayo la red: este mensaje queda pendiente */
            break;
        }
        pos_reenvio = ftell(f);
        enviados++;
    }
    fclose(f);
    if (enviados) sumar(0, false, -enviados, false);
    if (fin) {
        remove(ARCH_PEND);
        pos_reenvio = 0;
        xSemaphoreTake(mutex_est, portMAX_DELAY);
        est.pendientes = 0;
        xSemaphoreGive(mutex_est);
        printf("sd: pendientes reenviados, pend.txt borrado\n");
    }
}

static void tarea_sd(void *arg)
{
    static item_t it;                     /* 480 B fuera de la pila */
    static char linea[LINEA_MAX];
    while (1) {
        if (xQueueReceive(cola_sd, &it, pdMS_TO_TICKS(500)) == pdTRUE) {
            bool ok = (it.tipo == ITEM_DATOS) ? agregar(ARCH_DATOS, it.texto, CABECERA)
                                              : agregar(ARCH_PEND, it.texto, NULL);
            if (!ok) {
                sumar(0, false, 0, true);
                printf("sd: error al escribir\n");
            } else if (it.tipo == ITEM_DATOS) {
                sumar(0, true, 0, false);
            } else {
                sumar(0, false, 1, false);
            }
        }
        /* con la cola vacia y la red de vuelta, se suben los pendientes */
        if (uxQueueMessagesWaiting(cola_sd) == 0 && est.pendientes > 0 && nube_conectada()) {
            reenviar_lote(linea);
        }
    }
}

static void encolar(tipo_item_t tipo, const char *texto)
{
    if (!est.ok) return;
    static item_t it;                     /* solo la llama tarea_nube */
    it.tipo = tipo;
    strncpy(it.texto, texto, LINEA_MAX - 1);
    it.texto[LINEA_MAX - 1] = '\0';
    if (xQueueSend(cola_sd, &it, 0) != pdTRUE) sumar(0, false, 0, true);   /* sin espera */
}

void almacen_registrar(const char *linea_csv) { encolar(ITEM_DATOS, linea_csv); }
void almacen_pendiente(const char *json) { encolar(ITEM_PENDIENTE, json); }

void almacen_estado(almacen_estado_t *e)
{
    if (!mutex_est) { memset(e, 0, sizeof(*e)); return; }
    xSemaphoreTake(mutex_est, portMAX_DELAY);
    *e = est;
    xSemaphoreGive(mutex_est);
    if (e->ok) esp_vfs_fat_info(SD_MONTAJE, &e->total, &e->libre);
}

bool almacen_iniciar(void)
{
    mutex_est = xSemaphoreCreateMutex();
    spi_bus_config_t bus = {
        .mosi_io_num = PIN_LORA_MOSI, .miso_io_num = PIN_LORA_MISO, .sclk_io_num = PIN_LORA_SCK,
        .quadwp_io_num = -1, .quadhd_io_num = -1, .max_transfer_sz = 4000,
    };
    esp_err_t r = spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO);
    if (r != ESP_OK && r != ESP_ERR_INVALID_STATE) {   /* INVALID_STATE: ya lo abrio la radio */
        printf("sd: no se pudo iniciar el bus SPI (%s)\n", esp_err_to_name(r));
        return false;
    }
    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = SPI2_HOST;
    sdspi_device_config_t slot = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot.gpio_cs = PIN_SD_CS;
    slot.host_id = SPI2_HOST;
    esp_vfs_fat_sdmmc_mount_config_t montaje = {
        .format_if_mount_failed = false, .max_files = 3, .allocation_unit_size = 16 * 1024,
    };
    sdmmc_card_t *tarjeta;
    r = esp_vfs_fat_sdspi_mount(SD_MONTAJE, &host, &slot, &montaje, &tarjeta);
    if (r != ESP_OK) {
        printf("sd: sin tarjeta microSD (%s); se sigue sin almacenamiento local\n", esp_err_to_name(r));
        return false;
    }
    est.ok = true;
    /* si quedaron pendientes de un corte anterior, se cuentan para reenviarlos */
    FILE *f = fopen(ARCH_PEND, "r");
    if (f) {
        int c;
        while ((c = fgetc(f)) != EOF) if (c == '\n') est.pendientes++;
        fclose(f);
    }
    uint64_t total = 0, libre = 0;
    esp_vfs_fat_info(SD_MONTAJE, &total, &libre);
    printf("sd: microSD montada en %s, %llu MB libres de %llu MB, %lu pendientes\n", SD_MONTAJE,
           libre >> 20, total >> 20, (unsigned long)est.pendientes);
    cola_sd = xQueueCreate(6, sizeof(item_t));
    xTaskCreatePinnedToCore(tarea_sd, "sd", 4096, NULL, 2, NULL, NUCLEO_RED);
    return true;
}
