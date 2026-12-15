#include <stdio.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "driver/gpio.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_timer.h"
#include "esp_rom_sys.h"
#include "config.h"
#include "sensores.h"

#define CANAL_LDR  ADC_CHANNEL_6     /* GPIO34 */
#define CANAL_MQ2  ADC_CHANNEL_7     /* GPIO35 */

static adc_oneshot_unit_handle_t adc;
static portMUX_TYPE mux_tiempo = portMUX_INITIALIZER_UNLOCKED;   /* DHT22 y 1-Wire */
static portMUX_TYPE mux_lluvia = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t sem_pluvio;
static uint32_t volteos;             /* lo escribe tarea_pluvio, lo lee tarea_muestreo */

/* ===================== ADC: LDR y MQ-2 ===================== */
static int leer_mv(adc_channel_t canal)
{
    int suma = 0, cruda;
    for (int i = 0; i < 8; i++) {        /* promedio de 8 lecturas para bajar el ruido */
        adc_oneshot_read(adc, canal, &cruda);
        suma += cruda;
    }
    return (suma / 8) * 3300 / 4095;     /* aproximacion lineal: 12 dB, 0..3,3 V */
}

/* Luz en lux a partir de la tension del modulo fotorresistor */
static uint32_t ldr_lux(int mv)
{
    float v = mv / 1000.0f;
    if (v >= 3.29f) return 0;                              /* oscuridad total */
    float r = 2000.0f * v / (1.0f - v / 3.3f);             /* resistencia del LDR (ohm) */
    if (r < 1.0f) return 100000;
    float lux = powf(LDR_RL10_K * 1e3f * powf(10.0f, LDR_GAMMA) / r, 1.0f / LDR_GAMMA);
    return lux > 100000.0f ? 100000 : (uint32_t)lux;
}

/* ===================== DHT22 (protocolo de un hilo propio) ===================== */
/* Espera a que la linea tome 'nivel'; devuelve los us que tardo o -1 si se agota */
static int esperar_nivel(gpio_num_t pin, int nivel, int max_us)
{
    int64_t t0 = esp_timer_get_time();
    while (gpio_get_level(pin) != nivel) {
        if (esp_timer_get_time() - t0 > max_us) return -1;
    }
    return (int)(esp_timer_get_time() - t0);
}

static bool dht22_leer(float *temperatura, float *humedad)
{
    uint8_t d[5] = { 0 };
    bool ok = true;

    gpio_set_level(PIN_DHT22, 0);        /* senal de inicio: >= 1 ms en bajo */
    esp_rom_delay_us(1500);
    gpio_set_level(PIN_DHT22, 1);        /* libera la linea (drenador abierto + pull-up) */

    /* Los 40 bits duran ~5 ms y se distinguen por el ancho del pulso alto
       (26 us = 0, 70 us = 1): no se puede ceder el procesador en medio. */
    portENTER_CRITICAL(&mux_tiempo);
    if (esperar_nivel(PIN_DHT22, 0, 200) < 0 || esperar_nivel(PIN_DHT22, 1, 100) < 0 ||
        esperar_nivel(PIN_DHT22, 0, 100) < 0) {
        ok = false;                      /* el sensor no respondio */
    }
    for (int i = 0; ok && i < 40; i++) {
        if (esperar_nivel(PIN_DHT22, 1, 80) < 0) { ok = false; break; }
        int alto = esperar_nivel(PIN_DHT22, 0, 100);
        if (alto < 0) { ok = false; break; }
        d[i / 8] = (uint8_t)(d[i / 8] << 1) | (alto > 40 ? 1 : 0);
    }
    portEXIT_CRITICAL(&mux_tiempo);

    if (!ok || (uint8_t)(d[0] + d[1] + d[2] + d[3]) != d[4]) {
        return false;                    /* sin respuesta o suma de verificacion mala */
    }
    *humedad = ((d[0] << 8) | d[1]) / 10.0f;
    float t = (((d[2] & 0x7F) << 8) | d[3]) / 10.0f;
    *temperatura = (d[2] & 0x80) ? -t : t;
    return true;
}

/* ===================== DS18B20 (bus 1-Wire) ===================== */
/* Pulso de reset y deteccion de presencia (~1 ms). Va completo en seccion critica: si una
   tarea o interrupcion se mete durante los 480 us en bajo, el pulso se alarga y el sensor
   puede no contestar. En el gateway (MQTT, web, LoRa) esto pasaba a menudo. */
static bool ow_reset(void)
{
    portENTER_CRITICAL(&mux_tiempo);
    gpio_set_level(PIN_DS18B20, 0);
    esp_rom_delay_us(480);
    gpio_set_level(PIN_DS18B20, 1);
    esp_rom_delay_us(70);
    bool presente = gpio_get_level(PIN_DS18B20) == 0;      /* el sensor responde en bajo */
    esp_rom_delay_us(410);
    portEXIT_CRITICAL(&mux_tiempo);
    return presente;
}

static void ow_escribir_bit(int bit)
{
    portENTER_CRITICAL(&mux_tiempo);
    gpio_set_level(PIN_DS18B20, 0);
    esp_rom_delay_us(bit ? 6 : 60);
    gpio_set_level(PIN_DS18B20, 1);
    esp_rom_delay_us(bit ? 64 : 10);
    portEXIT_CRITICAL(&mux_tiempo);
}

static int ow_leer_bit(void)
{
    portENTER_CRITICAL(&mux_tiempo);
    gpio_set_level(PIN_DS18B20, 0);
    esp_rom_delay_us(3);
    gpio_set_level(PIN_DS18B20, 1);
    esp_rom_delay_us(10);
    int bit = gpio_get_level(PIN_DS18B20);
    portEXIT_CRITICAL(&mux_tiempo);
    esp_rom_delay_us(53);
    return bit;
}

/* Un byte completo (~0,6 ms) sin interrupciones: los ranuras de tiempo quedan parejas */
static void ow_escribir(uint8_t b)
{
    portENTER_CRITICAL(&mux_tiempo);
    for (int i = 0; i < 8; i++) ow_escribir_bit((b >> i) & 1);   /* LSB primero */
    portEXIT_CRITICAL(&mux_tiempo);
}

static uint8_t ow_leer(void)
{
    uint8_t b = 0;
    portENTER_CRITICAL(&mux_tiempo);
    for (int i = 0; i < 8; i++) b |= (uint8_t)(ow_leer_bit() << i);
    portEXIT_CRITICAL(&mux_tiempo);
    return b;
}

static uint8_t crc8_dallas(const uint8_t *d, int n)
{
    uint8_t crc = 0;
    for (int i = 0; i < n; i++) {
        uint8_t b = d[i];
        for (int j = 0; j < 8; j++) {
            uint8_t mezcla = (crc ^ b) & 1;
            crc >>= 1;
            if (mezcla) crc ^= 0x8C;
            b >>= 1;
        }
    }
    return crc;
}

typedef enum { DS_OK, DS_SIN_PRESENCIA, DS_SIN_PRESENCIA_LECTURA, DS_CRC_MALA } ds_resultado_t;

static ds_resultado_t ds18b20_intento(float *temperatura, bool convertir)
{
    if (convertir) {
        if (!ow_reset()) return DS_SIN_PRESENCIA;
        ow_escribir(0xCC);               /* SKIP ROM: un solo sensor en el bus */
        ow_escribir(0x44);               /* CONVERT T */
        vTaskDelay(pdMS_TO_TICKS(750));  /* 12 bits tardan hasta 750 ms: se cede el procesador */
    }
    if (!ow_reset()) return DS_SIN_PRESENCIA_LECTURA;
    ow_escribir(0xCC);
    ow_escribir(0xBE);                   /* READ SCRATCHPAD */
    uint8_t s[9];
    for (int i = 0; i < 9; i++) s[i] = ow_leer();
    if (crc8_dallas(s, 8) != s[8]) return DS_CRC_MALA;
    *temperatura = (int16_t)(s[1] << 8 | s[0]) / 16.0f;
    return DS_OK;
}

static bool ds18b20_leer(float *temperatura)
{
    static ds_resultado_t anterior = DS_OK;
    static const char *const texto[] = {
        "responde de nuevo", "no hay pulso de presencia (revise cable DQ y pull-up 4,7 k)",
        "no hay presencia al leer", "CRC mala en el scratchpad (ruido o tiempos)",
    };
    /* Si la conversion salio bien pero fallo la lectura, se reintenta solo la lectura:
       el resultado sigue en el scratchpad y no hay que esperar otros 750 ms. */
    ds_resultado_t r = ds18b20_intento(temperatura, true);
    for (int i = 0; i < 2 && (r == DS_SIN_PRESENCIA_LECTURA || r == DS_CRC_MALA); i++) {
        r = ds18b20_intento(temperatura, false);
    }
    if (r != anterior) {                 /* informa solo cuando cambia, no en cada muestra */
        printf("ds18b20: %s\n", texto[r]);
        anterior = r;
    }
    return r == DS_OK;
}

/* ===================== Pluviometro: ISR + semaforo + antirrebote ===================== */
static void IRAM_ATTR isr_pluvio(void *arg)
{
    BaseType_t despertar = pdFALSE;
    xSemaphoreGiveFromISR(sem_pluvio, &despertar);
    portYIELD_FROM_ISR(despertar);
}

static void tarea_pluvio(void *arg)
{
    while (1) {
        xSemaphoreTake(sem_pluvio, portMAX_DELAY);       /* bloqueada hasta un volteo */
        vTaskDelay(pdMS_TO_TICKS(ANTIRREBOTE_PLUVIO_MS)); /* el reed rebota al cerrar */
        if (gpio_get_level(PIN_PLUVIOMETRO) != 0) {
            continue;                                    /* fue un rebote */
        }
        portENTER_CRITICAL(&mux_lluvia);
        uint32_t n = ++volteos;
        portEXIT_CRITICAL(&mux_lluvia);
        printf("pluvio: volteo %lu (%.2f mm acumulados)\n", (unsigned long)n, n * MM_POR_VOLTEO);
        xSemaphoreTake(sem_pluvio, 0);                   /* descarta flancos del mismo volteo */
    }
}

#if DATOS_SIMULADOS
/* ===================== Escenario: clima real acelerado =====================
 * En Wokwi los sensores tienen valores fijos (se mueven solo a mano). Con DATOS_SIMULADOS=1
 * se reproducen 14 dias reales de Tumaco (enero de 2024, escenario.h): temperatura, humedad,
 * suelo, luz y lluvia.
 * Reloj acelerado: 1 segundo real = ESCENARIO_HORAS_POR_SEG horas de datos (1 -> un dia en
 * 24 s). Se usa la hora de internet (SNTP): todas las estaciones muestran la misma hora.
 * Los sensores SE SIGUEN LEYENDO (mismos tiempos, misma traza, y si se desconecta uno en
 * Wokwi sigue saliendo null): solo se reemplaza el valor de los que respondieron.
 * Cada ESCENARIO_FALLA_CADA muestras se mete una falla a proposito para ver actuar a la IA. */
#include <sys/time.h>
#include "esp_random.h"
#include "escenario.h"

static uint32_t n_escenario;
static int64_t  ult_hora = -1;          /* ultima hora simulada ya sumada al pluviometro */
static float    lluvia_sim_mm;          /* lluvia simulada acumulada */

/* Horas simuladas desde 1970 (con SNTP) o desde el arranque (si aun no hay hora) */
static double horas_simuladas(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    double s = (tv.tv_sec > 1700000000) ? tv.tv_sec + tv.tv_usec / 1e6 : esp_timer_get_time() / 1e6;
    return s * ESCENARIO_HORAS_POR_SEG;
}

static float ruido(float amplitud)              /* uniforme en [-amplitud, +amplitud] */
{
    return ((int)(esp_random() % 2001) - 1000) / 1000.0f * amplitud;
}

static float interpolar(uint32_t h, float f, int col)
{
    uint32_t h2 = (h + 1) % ESCENARIO_HORAS;
    return ESCENARIO[h][col] + f * (ESCENARIO[h2][col] - ESCENARIO[h][col]);
}

static void escenario_aplicar(lecturas_t *l)
{
    /* todas las estaciones en la misma hora; cada una con su microclima (sitio distinto) */
    /* E4: bajo la sombra del cacao, un poco mas fresca y humeda */
    static const float DT[NUM_ESTACIONES + 1] = { 0, 0, 0.5f, -1.5f, -0.7f };
    static const float DH[NUM_ESTACIONES + 1] = { 0, 0, -2.0f, 4.0f, 2.0f };
    static const float LLUVIA[NUM_ESTACIONES + 1] = { 0, 1.0f, 0.8f, 1.2f, 1.1f };   /* cada una llueve distinto */
    uint32_t n = n_escenario++;
    double horas = horas_simuladas();
    int64_t hora_abs = (int64_t)horas;
    uint32_t h = (uint32_t)(hora_abs % ESCENARIO_HORAS);       /* fila 0 = 1 de julio, 0 h */
    float f = (float)(horas - hora_abs);
    float hora_dia = (float)(h % 24) + f;

    /* Lluvia: se suman las horas simuladas que pasaron desde la muestra anterior */
    if (ult_hora < 0 || hora_abs - ult_hora > 48) ult_hora = hora_abs;   /* arranque o salto de reloj */
    for (int64_t k = ult_hora + 1; k <= hora_abs; k++) {
        lluvia_sim_mm += ESCENARIO[k % ESCENARIO_HORAS][4] / 100.0f * LLUVIA[ESTACION_ID];
    }
    ult_hora = hora_abs;

    float temp = interpolar(h, f, 0) / 10.0f + DT[ESTACION_ID] + ruido(0.15f);
    float hum = interpolar(h, f, 1) / 10.0f + DH[ESTACION_ID] + ruido(0.8f);
    float suelo = interpolar(h, f, 2) / 10.0f + DT[ESTACION_ID] * 0.6f + ruido(0.05f);
    float lux = interpolar(h, f, 3) * 10.0f * (1.0f + ruido(0.03f));
    /* gases (MQ-2): fondo con picos en las horas de trafico, 7 y 18 h */
    float aire = 12.0f + 18.0f * expf(-(hora_dia - 7) * (hora_dia - 7) / 3.0f)
                 + 14.0f * expf(-(hora_dia - 18) * (hora_dia - 18) / 3.0f) + ruido(2.0f);

    const char *falla = NULL;
    if (ESCENARIO_FALLA_CADA && n > 0 && (n + 10 * ESTACION_ID) % ESCENARIO_FALLA_CADA == 0) {
        switch ((n / ESCENARIO_FALLA_CADA) % 3) {
        case 0:  temp += 14.0f; falla = "sensor de aire al sol (+14 C)"; break;
        case 1:  hum = 10.0f;   falla = "humedad imposible para Tumaco (10 %)"; break;
        default: suelo = 60.0f; falla = "suelo a 60 C"; break;
        }
        printf("escenario: FALLA SIMULADA en E%d: %s (la IA deberia marcar anomalia)\n", ESTACION_ID, falla);
    }

    if (l->dht_ok) {
        l->temperatura_c = temp;
        l->humedad_pct = hum < 0 ? 0 : (hum > 100 ? 100 : hum);
    }
    if (l->ds_ok) l->temp_suelo_c = suelo;
    l->luz_lux = lux < 0 ? 0 : (uint32_t)lux;
    l->aire_pct = aire < 0 ? 0 : (aire > 100 ? 100 : (int)aire);
    /* volteos del pluviometro = los del boton (ISR real) + los de la lluvia simulada */
    l->lluvia_volteos += (uint32_t)(lluvia_sim_mm / MM_POR_VOLTEO);
}
#endif

/* ===================== API ===================== */
void sensores_iniciar(void)
{
#if DATOS_SIMULADOS
    printf("sensores: DATOS SIMULADOS: clima real de %s desde %s, 1 s real = %.0f h\n",
           ESCENARIO_SITIO, ESCENARIO_FECHA, (double)ESCENARIO_HORAS_POR_SEG);
#endif
    /* ADC1: LDR (GPIO34) y MQ-2 (GPIO35). ADC2 no se usa: lo ocupa el WiFi. */
    adc_oneshot_unit_init_cfg_t ucfg = { .unit_id = ADC_UNIT_1 };
    ESP_ERROR_CHECK(adc_oneshot_new_unit(&ucfg, &adc));
    adc_oneshot_chan_cfg_t ccfg = { .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_12 };
    ESP_ERROR_CHECK(adc_oneshot_config_channel(adc, CANAL_LDR, &ccfg));
    ESP_ERROR_CHECK(adc_oneshot_config_channel(adc, CANAL_MQ2, &ccfg));

    /* DHT22 y DS18B20: drenador abierto con pull-up, en reposo alto */
    gpio_config_t bus = {
        .pin_bit_mask = (1ULL << PIN_DHT22) | (1ULL << PIN_DS18B20),
        .mode = GPIO_MODE_INPUT_OUTPUT_OD,
        .pull_up_en = GPIO_PULLUP_ENABLE, .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&bus);
    gpio_set_level(PIN_DHT22, 1);
    gpio_set_level(PIN_DS18B20, 1);

    /* Pluviometro: interruptor a GND, interrupcion en flanco de bajada */
    sem_pluvio = xSemaphoreCreateBinary();
    gpio_config_t pl = {
        .pin_bit_mask = 1ULL << PIN_PLUVIOMETRO, .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE, .intr_type = GPIO_INTR_NEGEDGE,
    };
    gpio_config(&pl);
    gpio_install_isr_service(0);
    gpio_isr_handler_add(PIN_PLUVIOMETRO, isr_pluvio, NULL);
    /* nucleo 1 (adquisicion); la ISR queda en el nucleo 0, donde se instalo el servicio */
    xTaskCreatePinnedToCore(tarea_pluvio, "pluvio", 2560, NULL, 5, NULL, NUCLEO_APP);   /* el semaforo ya existe */
}

void sensores_leer(lecturas_t *l)
{
    MARCA_INICIO(MARCA_SENSORES);        /* SystemView: duracion de la lectura (DHT22 + 750 ms DS18B20) */
    l->dht_ok = false;
    for (int intento = 0; intento < 2 && !l->dht_ok; intento++) {
        if (intento) vTaskDelay(pdMS_TO_TICKS(50));
        l->dht_ok = dht22_leer(&l->temperatura_c, &l->humedad_pct);
    }
    if (!l->dht_ok) {
        l->temperatura_c = 0;
        l->humedad_pct = 0;
    }

    l->ds_ok = ds18b20_leer(&l->temp_suelo_c);
    if (!l->ds_ok) l->temp_suelo_c = 0;

    l->luz_lux = ldr_lux(leer_mv(CANAL_LDR));
    l->aire_pct = leer_mv(CANAL_MQ2) * 100 / 3300;
    if (l->aire_pct > 100) l->aire_pct = 100;

    portENTER_CRITICAL(&mux_lluvia);
    l->lluvia_volteos = volteos;
    portEXIT_CRITICAL(&mux_lluvia);
#if DATOS_SIMULADOS
    escenario_aplicar(l);                /* la lluvia sigue siendo el boton (ISR real) */
#endif
    MARCA_FIN(MARCA_SENSORES);
}
