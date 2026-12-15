/* Formato de las tramas LoRa (binario, compacto: LoRa transmite pocos bytes) */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#define TRAMA_MAGIA    0xA5
#define TRAMA_VERSION  1

typedef enum {
    TRAMA_DATOS  = 1,    /* subida: estacion -> gateway */
    TRAMA_CONFIG = 2,    /* bajada: gateway -> estacion */
} tipo_trama_t;

#define FLAG_DHT_OK  0x01
#define FLAG_DS_OK   0x02

/* Subida: 25 bytes */
typedef struct __attribute__((packed)) {
    uint8_t  magia;
    uint8_t  version;
    uint8_t  tipo;            /* TRAMA_DATOS */
    uint8_t  estacion;        /* 1..3 */
    uint16_t secuencia;       /* para detectar tramas perdidas */
    uint8_t  flags;           /* FLAG_DHT_OK | FLAG_DS_OK */
    uint8_t  cfg_version;     /* version de configuracion que tiene la estacion */
    int16_t  temp_x10;        /* aire, 0,1 C (DHT22) */
    uint16_t hum_x10;         /* aire, 0,1 % (DHT22) */
    int16_t  temp_suelo_x10;  /* suelo, 0,1 C (DS18B20) */
    uint32_t luz_lux;         /* luz (LDR) */
    uint8_t  aire_pct;        /* indice de gases (MQ-2), 0..100 % */
    uint32_t lluvia_volteos;  /* acumulado desde el arranque: tolera tramas perdidas */
    uint16_t crc;
} trama_datos_t;

/* Bajada: 12 bytes */
typedef struct __attribute__((packed)) {
    uint8_t  magia;
    uint8_t  version;
    uint8_t  tipo;            /* TRAMA_CONFIG */
    uint8_t  destino;         /* estacion destino */
    uint8_t  cfg_version;
    uint8_t  umbral_aire;     /* % del MQ-2 para alarma de calidad del aire */
    uint32_t periodo_ms;
    uint16_t crc;
} trama_config_t;

#define TRAMA_MAX 32

uint16_t trama_crc16(const uint8_t *d, size_t n);
void     trama_sellar(void *trama, size_t n);              /* pone magia/version y CRC */
bool     trama_valida(const uint8_t *d, size_t n, uint8_t tipo, size_t esperado);

/* Hexadecimal (solo para el LoRa simulado sobre MQTT) */
size_t   trama_a_hex(const uint8_t *d, size_t n, char *hex, size_t max);
size_t   hex_a_trama(const char *hex, size_t largo, uint8_t *d, size_t max);
