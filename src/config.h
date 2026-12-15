/*
 * Proyecto final: Red de estaciones meteorologicas con LoRa, FreeRTOS y MQTT
 * ESP32 - ESP-IDF 6.1 - componente espressif/mqtt - Wokwi
 *
 * VERSION ESP32 COORDINADOR. Cuatro estaciones con el mismo firmware; ESTACION_ID se define
 * en platformio.ini. La ESP32 de la estacion 1 es el COORDINADOR (gateway): mide, recibe por
 * LoRa a las demas, detecta anomalias con un modelo de IA (modelo_ia.c), publica todo en la
 * nube por MQTT, reparte la configuracion y sirve el tablero.
 * (La version con la Raspberry Pi 5 como coordinador esta en el proyecto Iot_jhonbrandol_Proyecto_final.)
 *
 * GATEWAY_ID = 1 -> la ESP32 de la estacion 1 es el coordinador (esta version).
 * GATEWAY_ID = 0 -> ninguna ESP32 es coordinador (coordinador externo).
 */
#pragma once
#include "sdkconfig.h"

/* ===================== Identidad ===================== */
#ifndef ESTACION_ID
#define ESTACION_ID 1                    /* 1 a NUM_ESTACIONES */
#endif
#ifndef GATEWAY_ID
#define GATEWAY_ID       1               /* la ESP32 de la estacion 1 coordina */
#endif
#define ES_GATEWAY       (GATEWAY_ID != 0 && ESTACION_ID == GATEWAY_ID)
#define NUM_ESTACIONES   4               /* coordinador + 3 remotas */
#if ESTACION_ID < 1 || ESTACION_ID > NUM_ESTACIONES
#error "ESTACION_ID fuera de rango"
#endif

/* ===================== Radio =====================
 * RADIO_SX1276 = 1 -> modulo LoRa real (SX1276 / RFM95W) por SPI.
 * RADIO_SX1276 = 0 -> LoRa SIMULADO para Wokwi (Wokwi no tiene modulos LoRa):
 *                     la trama binaria viaja en hexadecimal por el tema TEMA_AIRE,
 *                     que hace de "aire" entre las estaciones.
 */
#ifndef RADIO_SX1276
#define RADIO_SX1276 0
#endif

#define LORA_FRECUENCIA_HZ  915000000UL  /* banda ISM de Colombia / America (915 MHz) */
#define LORA_SF             7            /* factor de dispersion (7..12) */
#define LORA_SYNC_WORD      0x12         /* red privada */
#define LORA_POTENCIA_DBM   17           /* 2..17 dBm por PA_BOOST */

/* Pines del SX1276 / RFM95W (ESP32 DevKit) */
#define PIN_LORA_SCK   18
#define PIN_LORA_MISO  19
#define PIN_LORA_MOSI  23
#define PIN_LORA_NSS   5
#define PIN_LORA_RST   14
#define PIN_LORA_DIO0  26

/* ===================== Nube (MQTT) ===================== */
#define ID_EQUIPO   "jhonbrandol"
#define BROKER      "mqtt://204.168.182.121"     /* broker del curso, puerto 1883 */
/* WiFi: en Wokwi la red abierta Wokwi-GUEST. Con la placa fisica (entorno estacion1_fisico)
 * el nombre y la clave de su red van en src/wifi_local.h (copie wifi_local.ejemplo.h);
 * ese archivo no se comparte. */
#if defined(USAR_WIFI_LOCAL) && USAR_WIFI_LOCAL
#include "wifi_local.h"
#else
#define WIFI_SSID   "Wokwi-GUEST"
#define WIFI_CLAVE  ""                           /* Wokwi-GUEST es abierta */
#endif

#define TEMA_TELEMETRIA  "lab/" ID_EQUIPO "/telemetria"   /* datos de las 3 estaciones */
#define TEMA_ESTADO      "lab/" ID_EQUIPO "/estado"       /* estado del gateway (ultima voluntad) */
#define TEMA_CONFIG      "lab/" ID_EQUIPO "/config"       /* configuracion desde el panel */
#define TEMA_AIRE        "lab/" ID_EQUIPO "/lora_sim"     /* solo con LoRa simulado */

/* ===================== Sensores ===================== */
#define PIN_DHT22       4        /* DHT22: temperatura y humedad del aire */
#define PIN_DS18B20     13       /* DS18B20: temperatura del suelo (1-Wire, pull-up 4,7 k) */
#define PIN_LDR         34       /* modulo fotorresistor (AO)  -> ADC1 canal 6 */
#define PIN_MQ2         35       /* MQ-2 calidad del aire (AO) -> ADC1 canal 7 */
#define PIN_PLUVIOMETRO 27       /* pluviometro de cubeta: interruptor reed a GND */

/* Fotorresistor (modelo del modulo de Wokwi): R = 2 k * V / (1 - V / Vcc) */
#define LDR_GAMMA   0.7f
#define LDR_RL10_K  50.0f        /* resistencia del LDR a 10 lux, en kOhm */

/* Pluviometro de cubeta basculante: mm de lluvia por cada volteo */
#define MM_POR_VOLTEO  0.2794f
#define ANTIRREBOTE_PLUVIO_MS 30

/* ===================== Datos simulados (Wokwi) =====================
 * DATOS_SIMULADOS=1: temperatura, humedad, suelo, luz y lluvia salen de 14 dias reales de
 * Tumaco (escenario.h), para que las graficas se muevan solas.
 * El boton del pluviometro sigue sumando volteos y el viento sale del generador del anemometro.
 * En la placa fisica con sensores reales: DATOS_SIMULADOS=0 (platformio.ini). */
#ifndef DATOS_SIMULADOS
#define DATOS_SIMULADOS 1
#endif
#define ESCENARIO_HORAS_POR_SEG   1.0f /* 1 s real = 1 h de datos: un dia en 24 s, 14 dias en 5,6 min */
#define ESCENARIO_FALLA_CADA      40   /* una falla a proposito cada 40 muestras (0 = nunca) */

/* ===================== Re-entrenamiento de la IA en el coordinador =====================
 * Simulacion acelerada (1 s = 1 h): el primero a los 3 min y luego cada 10 min.
 * Campo: el primero a las 24 h y luego cada 7 dias. */
#define REENTRENO_MAX_MUESTRAS 2000    /* 2000 x 16 B = 32 KB de RAM, solo mientras entrena */
#define REENTRENO_MIN_MUESTRAS 200
#define REENTRENO_EPOCAS       30
#if DATOS_SIMULADOS
#define REENTRENO_PRIMERO_S    180
#define REENTRENO_PERIODO_S    600
#else
#define REENTRENO_PRIMERO_S    (24 * 3600)
#define REENTRENO_PERIODO_S    (7 * 24 * 3600)
#endif

/* ===================== Solo en el coordinador (estacion 1) ===================== */
/* Anemometro de cazoletas: un pulso por vuelta (interruptor reed a GND), contado por el
 * periferico PCNT (contador de pulsos por hardware, sin interrupciones por pulso). */
#define PIN_ANEMOMETRO    33
#define ANEMO_KMH_POR_HZ  2.4f   /* 1 vuelta por segundo = 2,4 km/h (anemometro tipico de cazoletas) */
/* Wokwi no tiene anemometro: el GPIO 25 genera pulsos de viento simulado y un cable los lleva
 * al GPIO 33. En la placa real se pone ANEMO_SIMULADO=0 (o se une 25 con 33 para probar). */
#ifndef ANEMO_SIMULADO
#define ANEMO_SIMULADO    1
#endif
#define PIN_ANEMO_SIM     25

/* Indicador local (R10): LED de estado. Los datos se ven en el celular (tablero web). */
#define PIN_LED_ESTADO    32

/* Tarjeta microSD por SPI: comparte SCK/MISO/MOSI con el bus del LoRa real, con su propio CS */
#define PIN_SD_CS         17
#define SD_MONTAJE        "/sd"

/* ===================== Nucleos (ESP32: 2) =====================
 * Nucleo 0: comunicacion (WiFi, MQTT, web, nube, microSD, LED).
 * Nucleo 1: adquisicion e IA (muestreo, pluviometro, recepcion LoRa, inferencia).
 * Con la traza de SystemView el firmware corre en un solo nucleo: todo va al 0. */
#define NUCLEO_RED  0
#if CONFIG_FREERTOS_NUMBER_OF_CORES > 1
#define NUCLEO_APP  1
#else
#define NUCLEO_APP  0
#endif

/* ===================== Tiempos ===================== */
#if DATOS_SIMULADOS
#define PERIODO_INICIAL_MS   2000    /* simulacion acelerada: una muestra cada 2 h de datos */
#else
#define PERIODO_INICIAL_MS   10000   /* periodo de muestreo por defecto */
#endif
#define PERIODO_MIN_MS       2000    /* el DHT22 no admite lecturas mas seguidas */
#define PERIODO_MAX_MS       600000
#if DATOS_SIMULADOS
#define VENTANA_RX_MS        1000    /* mas corta: con muestras cada 2 s la radio no debe atrasarse */
#else
#define VENTANA_RX_MS        1500    /* estaciones: escucha tras transmitir (config de bajada) */
#endif
#define LATIDO_MS            30000   /* gateway: latido y revision de estaciones caidas */

/* ===================== Traza SystemView =====================
 * Solo en los entornos *_traza (sdkconfig.traza): estacion1_traza (coordinador) y
 * estacion2_traza (estacion remota). La traza sale por la UART del monitor serie, asi que la
 * consola queda apagada: cada printf se envia como mensaje de texto a SystemView
 * (ventana Terminal / Log). Ver traza.c.
 *
 * Marcas de usuario (ventana "User Events" de SystemView), para medir duraciones:
 *   1 = inferencia de la IA (coordinador)      2 = re-entrenamiento (coordinador)
 *   3 = lectura de sensores (todas)            4 = transmision LoRa (remotas)
 */
#if CONFIG_ESP_TRACE_ENABLE
#include <stdio.h>
#include "SEGGER_SYSVIEW.h"
int traza_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void traza_memoria_iniciar(void);   /* cada 5 s: heap y pila libre de cada tarea, como mensajes */
#define printf(...) traza_printf(__VA_ARGS__)
#define MARCA_INICIO(n) SEGGER_SYSVIEW_OnUserStart(n)
#define MARCA_FIN(n)    SEGGER_SYSVIEW_OnUserStop(n)
#else
#define MARCA_INICIO(n)
#define MARCA_FIN(n)
#endif
#define MARCA_SENSORES 3
#define MARCA_LORA_TX  4
