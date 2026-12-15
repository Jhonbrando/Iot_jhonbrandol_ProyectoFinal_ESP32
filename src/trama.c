#include "trama.h"

/* CRC-16/CCITT-FALSE: polinomio 0x1021, valor inicial 0xFFFF */
uint16_t trama_crc16(const uint8_t *d, size_t n)
{
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < n; i++) {
        crc ^= (uint16_t)d[i] << 8;
        for (int b = 0; b < 8; b++) {
            crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
        }
    }
    return crc;
}

/* El CRC ocupa siempre los dos ultimos bytes de la trama */
void trama_sellar(void *trama, size_t n)
{
    uint8_t *d = trama;
    d[0] = TRAMA_MAGIA;
    d[1] = TRAMA_VERSION;
    uint16_t crc = trama_crc16(d, n - 2);
    d[n - 2] = crc & 0xFF;
    d[n - 1] = crc >> 8;
}

bool trama_valida(const uint8_t *d, size_t n, uint8_t tipo, size_t esperado)
{
    if (n != esperado || d[0] != TRAMA_MAGIA || d[1] != TRAMA_VERSION || d[2] != tipo) {
        return false;
    }
    uint16_t crc = d[n - 2] | (uint16_t)d[n - 1] << 8;
    return crc == trama_crc16(d, n - 2);
}

size_t trama_a_hex(const uint8_t *d, size_t n, char *hex, size_t max)
{
    static const char dig[] = "0123456789ABCDEF";
    if (max < 2 * n + 1) return 0;
    for (size_t i = 0; i < n; i++) {
        hex[2 * i]     = dig[d[i] >> 4];
        hex[2 * i + 1] = dig[d[i] & 0x0F];
    }
    hex[2 * n] = '\0';
    return 2 * n;
}

static int valor_hex(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

size_t hex_a_trama(const char *hex, size_t largo, uint8_t *d, size_t max)
{
    if (largo % 2 != 0 || largo / 2 > max) return 0;
    for (size_t i = 0; i < largo / 2; i++) {
        int a = valor_hex(hex[2 * i]), b = valor_hex(hex[2 * i + 1]);
        if (a < 0 || b < 0) return 0;
        d[i] = (uint8_t)(a << 4 | b);
    }
    return largo / 2;
}
