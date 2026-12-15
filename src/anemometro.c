#include <stdio.h>
#include "driver/pulse_cnt.h"
#include "driver/gpio.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "config.h"
#include "anemometro.h"

static pcnt_unit_handle_t unidad;
static int64_t t_lectura;

#if ANEMO_SIMULADO
/* ---- Viento simulado (solo para Wokwi): no es parte de la medicion ----
 * Un esp_timer conmuta PIN_ANEMO_SIM (un cable lo une a PIN_ANEMOMETRO). Cada 5 s otro
 * temporizador cambia la velocidad: paseo aleatorio entre 2 y 30 km/h, con rafagas. */
static esp_timer_handle_t t_pulso, t_cambio;
static float viento_sim = 10.0f;
static int nivel;

static void al_pulso(void *arg)
{
    nivel = !nivel;
    gpio_set_level(PIN_ANEMO_SIM, nivel);
}

static uint64_t medio_periodo_us(float kmh)        /* dos conmutaciones por vuelta */
{
    float hz = kmh / ANEMO_KMH_POR_HZ;
    return (uint64_t)(500000.0f / hz);
}

static void al_cambio(void *arg)
{
    viento_sim += ((int)(esp_random() % 9) - 4) * 0.8f;      /* -3,2 .. +3,2 km/h */
    if (esp_random() % 12 == 0) viento_sim += 10.0f;          /* rafaga ocasional */
    if (viento_sim < 2.0f) viento_sim = 2.0f;
    if (viento_sim > 30.0f) viento_sim = 30.0f;
    esp_timer_restart(t_pulso, medio_periodo_us(viento_sim));
}

static void simulador_iniciar(void)
{
    gpio_reset_pin(PIN_ANEMO_SIM);
    gpio_set_direction(PIN_ANEMO_SIM, GPIO_MODE_OUTPUT);
    gpio_set_level(PIN_ANEMO_SIM, 1);
    const esp_timer_create_args_t a = { .callback = al_pulso, .name = "viento_sim" };
    const esp_timer_create_args_t b = { .callback = al_cambio, .name = "viento_cambio" };
    esp_timer_create(&a, &t_pulso);
    esp_timer_create(&b, &t_cambio);
    esp_timer_start_periodic(t_pulso, medio_periodo_us(viento_sim));
    esp_timer_start_periodic(t_cambio, 5000000);
    printf("anemometro: viento SIMULADO en GPIO %d -> GPIO %d\n", PIN_ANEMO_SIM, PIN_ANEMOMETRO);
}
#endif

bool anemometro_iniciar(void)
{
    pcnt_unit_config_t uc = { .low_limit = -100, .high_limit = 30000 };
    pcnt_chan_config_t cc = { .edge_gpio_num = PIN_ANEMOMETRO, .level_gpio_num = -1 };
    pcnt_channel_handle_t canal;
    pcnt_glitch_filter_config_t filtro = { .max_glitch_ns = 10000 };   /* ignora pulsos < 10 us */
    if (pcnt_new_unit(&uc, &unidad) != ESP_OK ||
        pcnt_unit_set_glitch_filter(unidad, &filtro) != ESP_OK ||
        pcnt_new_channel(unidad, &cc, &canal) != ESP_OK) {
        printf("anemometro: no se pudo configurar el PCNT\n");
        unidad = NULL;
        return false;
    }
    /* el reed cierra a GND: cuenta los flancos de bajada (una vuelta = un pulso) */
    pcnt_channel_set_edge_action(canal, PCNT_CHANNEL_EDGE_ACTION_HOLD, PCNT_CHANNEL_EDGE_ACTION_INCREASE);
    gpio_set_pull_mode(PIN_ANEMOMETRO, GPIO_PULLUP_ONLY);
    pcnt_unit_enable(unidad);
    pcnt_unit_clear_count(unidad);
    pcnt_unit_start(unidad);
    t_lectura = esp_timer_get_time();
#if ANEMO_SIMULADO
    simulador_iniciar();
#endif
    printf("anemometro: PCNT en GPIO %d (%.1f km/h por pulso/s)\n", PIN_ANEMOMETRO, ANEMO_KMH_POR_HZ);
    return true;
}

float anemometro_leer_kmh(void)
{
    if (!unidad) return -1.0f;
    int pulsos = 0;
    pcnt_unit_get_count(unidad, &pulsos);
    pcnt_unit_clear_count(unidad);
    int64_t ahora = esp_timer_get_time();
    float s = (ahora - t_lectura) / 1e6f;
    t_lectura = ahora;
    return s > 0 ? pulsos / s * ANEMO_KMH_POR_HZ : 0.0f;
}
