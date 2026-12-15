/* Driver minimo del SX1276 / RFM95W en modo LoRa (registros segun la hoja de datos de Semtech).
 * Paquete explicito, CRC por hardware, BW 125 kHz, CR 4/5. DIO0 avisa TxDone / RxDone por
 * interrupcion y la ISR solo entrega un semaforo (procesamiento diferido).
 * Lo usa una sola tarea por estacion, asi que el bus SPI no necesita mutex. */
#include "config.h"
#if RADIO_SX1276

#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "radio.h"
#include "trama.h"

/* Registros */
#define REG_FIFO            0x00
#define REG_OP_MODE         0x01
#define REG_FRF_MSB         0x06
#define REG_FRF_MID         0x07
#define REG_FRF_LSB         0x08
#define REG_PA_CONFIG       0x09
#define REG_OCP             0x0B
#define REG_LNA             0x0C
#define REG_FIFO_ADDR_PTR   0x0D
#define REG_FIFO_TX_BASE    0x0E
#define REG_FIFO_RX_BASE    0x0F
#define REG_FIFO_RX_CURRENT 0x10
#define REG_IRQ_FLAGS       0x12
#define REG_RX_NB_BYTES     0x13
#define REG_PKT_RSSI        0x1A
#define REG_MODEM_CONFIG1   0x1D
#define REG_MODEM_CONFIG2   0x1E
#define REG_PREAMBLE_MSB    0x20
#define REG_PREAMBLE_LSB    0x21
#define REG_PAYLOAD_LENGTH  0x22
#define REG_MODEM_CONFIG3   0x26
#define REG_SYNC_WORD       0x39
#define REG_DIO_MAPPING1    0x40
#define REG_VERSION         0x42
#define REG_PA_DAC          0x4D

/* Modos (bit 7 = LoRa) */
#define MODO_SLEEP    0x80
#define MODO_STDBY    0x81
#define MODO_TX       0x83
#define MODO_RX_CONT  0x85

#define IRQ_TX_DONE   0x08
#define IRQ_CRC_ERROR 0x20
#define IRQ_RX_DONE   0x40

static spi_device_handle_t spi;
static SemaphoreHandle_t sem_dio0;
static bool listo = false;
static bool en_rx = false;

static void escribir(uint8_t reg, uint8_t valor)
{
    uint8_t tx[2] = { reg | 0x80, valor };
    spi_transaction_t t = { .length = 16, .tx_buffer = tx };
    spi_device_polling_transmit(spi, &t);
}

static uint8_t leer(uint8_t reg)
{
    uint8_t tx[2] = { reg & 0x7F, 0 }, rx[2] = { 0 };
    spi_transaction_t t = { .length = 16, .tx_buffer = tx, .rx_buffer = rx };
    spi_device_polling_transmit(spi, &t);
    return rx[1];
}

static void escribir_fifo(const uint8_t *d, size_t n)
{
    uint8_t tx[1 + 64];
    tx[0] = REG_FIFO | 0x80;
    memcpy(tx + 1, d, n);
    spi_transaction_t t = { .length = 8 * (n + 1), .tx_buffer = tx };
    spi_device_polling_transmit(spi, &t);
}

static void leer_fifo(uint8_t *d, size_t n)
{
    uint8_t tx[1 + 64] = { REG_FIFO & 0x7F }, rx[1 + 64];
    spi_transaction_t t = { .length = 8 * (n + 1), .tx_buffer = tx, .rx_buffer = rx };
    spi_device_polling_transmit(spi, &t);
    memcpy(d, rx + 1, n);
}

static void IRAM_ATTR isr_dio0(void *arg)
{
    BaseType_t despertar = pdFALSE;
    xSemaphoreGiveFromISR(sem_dio0, &despertar);
    portYIELD_FROM_ISR(despertar);
}

bool radio_iniciar(void)
{
    sem_dio0 = xSemaphoreCreateBinary();

    spi_bus_config_t bus = {
        .mosi_io_num = PIN_LORA_MOSI, .miso_io_num = PIN_LORA_MISO, .sclk_io_num = PIN_LORA_SCK,
        .quadwp_io_num = -1, .quadhd_io_num = -1, .max_transfer_sz = 64 + 1,
    };
    /* DMA: la microSD comparte este bus y transfiere bloques de 512 B.
       INVALID_STATE: el bus ya lo abrio la microSD. */
    esp_err_t rb = spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO);
    if (rb != ESP_OK && rb != ESP_ERR_INVALID_STATE) ESP_ERROR_CHECK(rb);
    spi_device_interface_config_t dev = {
        .clock_speed_hz = 4 * 1000 * 1000, .mode = 0, .spics_io_num = PIN_LORA_NSS, .queue_size = 1,
    };
    ESP_ERROR_CHECK(spi_bus_add_device(SPI2_HOST, &dev, &spi));

    /* Reset por hardware */
    gpio_reset_pin(PIN_LORA_RST);
    gpio_set_direction(PIN_LORA_RST, GPIO_MODE_OUTPUT);
    gpio_set_level(PIN_LORA_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(2));
    gpio_set_level(PIN_LORA_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(10));

    uint8_t version = leer(REG_VERSION);
    if (version != 0x12) {
        printf("lora: SX1276 no encontrado (version 0x%02X)\n", version);
        return false;
    }

    escribir(REG_OP_MODE, MODO_SLEEP);                       /* LoRa solo se activa en sleep */
    uint64_t frf = ((uint64_t)LORA_FRECUENCIA_HZ << 19) / 32000000ULL;
    escribir(REG_FRF_MSB, (uint8_t)(frf >> 16));
    escribir(REG_FRF_MID, (uint8_t)(frf >> 8));
    escribir(REG_FRF_LSB, (uint8_t)frf);
    escribir(REG_FIFO_TX_BASE, 0);
    escribir(REG_FIFO_RX_BASE, 0);
    escribir(REG_LNA, leer(REG_LNA) | 0x03);                 /* refuerzo del LNA */
    escribir(REG_MODEM_CONFIG1, 0x72);                       /* BW 125 kHz, CR 4/5, explicito */
    escribir(REG_MODEM_CONFIG2, (LORA_SF << 4) | 0x04);      /* SF y CRC por hardware */
    escribir(REG_MODEM_CONFIG3, 0x04);                       /* AGC automatico */
    escribir(REG_PREAMBLE_MSB, 0);
    escribir(REG_PREAMBLE_LSB, 8);
    escribir(REG_SYNC_WORD, LORA_SYNC_WORD);
    escribir(REG_OCP, 0x2B);                                 /* limite de corriente 100 mA */
    escribir(REG_PA_DAC, 0x84);
    escribir(REG_PA_CONFIG, 0x80 | (LORA_POTENCIA_DBM - 2)); /* PA_BOOST */
    escribir(REG_OP_MODE, MODO_STDBY);

    gpio_config_t io = {
        .pin_bit_mask = 1ULL << PIN_LORA_DIO0, .mode = GPIO_MODE_INPUT,
        .intr_type = GPIO_INTR_POSEDGE,
    };
    gpio_config(&io);
    gpio_install_isr_service(0);                             /* puede estar ya instalado */
    gpio_isr_handler_add(PIN_LORA_DIO0, isr_dio0, NULL);

    printf("lora: SX1276 listo, %lu Hz, SF%d\n", (unsigned long)LORA_FRECUENCIA_HZ, LORA_SF);
    listo = true;
    return true;
}

bool radio_listo(void)
{
    return listo;
}

bool radio_enviar(const uint8_t *d, size_t n)
{
    if (!listo || n > 64) return false;
    escribir(REG_OP_MODE, MODO_STDBY);
    en_rx = false;
    escribir(REG_DIO_MAPPING1, 0x40);                        /* DIO0 = TxDone */
    escribir(REG_FIFO_ADDR_PTR, 0);
    escribir_fifo(d, n);
    escribir(REG_PAYLOAD_LENGTH, (uint8_t)n);
    xSemaphoreTake(sem_dio0, 0);                             /* descarta avisos viejos */
    escribir(REG_OP_MODE, MODO_TX);
    bool ok = xSemaphoreTake(sem_dio0, pdMS_TO_TICKS(2000)) == pdTRUE &&
              (leer(REG_IRQ_FLAGS) & IRQ_TX_DONE);
    escribir(REG_IRQ_FLAGS, 0xFF);                           /* borra las banderas */
    return ok;                                               /* al terminar queda en standby */
}

bool radio_recibir(uint8_t *d, size_t *n, int *rssi, TickType_t espera)
{
    if (!listo) return false;
    if (!en_rx) {
        escribir(REG_DIO_MAPPING1, 0x00);                    /* DIO0 = RxDone */
        escribir(REG_IRQ_FLAGS, 0xFF);
        xSemaphoreTake(sem_dio0, 0);
        escribir(REG_OP_MODE, MODO_RX_CONT);
        en_rx = true;
    }
    if (xSemaphoreTake(sem_dio0, espera) != pdTRUE) return false;

    uint8_t irq = leer(REG_IRQ_FLAGS);
    escribir(REG_IRQ_FLAGS, 0xFF);
    if (!(irq & IRQ_RX_DONE) || (irq & IRQ_CRC_ERROR)) return false;

    uint8_t largo = leer(REG_RX_NB_BYTES);
    if (largo == 0 || largo > TRAMA_MAX) return false;       /* el buffer de quien llama es TRAMA_MAX */
    escribir(REG_FIFO_ADDR_PTR, leer(REG_FIFO_RX_CURRENT));
    leer_fifo(d, largo);
    *n = largo;
    *rssi = (int)leer(REG_PKT_RSSI) - 157;                   /* banda alta (915 MHz) */
    return true;
}

void radio_sim_entregar(const char *hex, int largo)
{
    (void)hex; (void)largo;                                  /* sin uso con radio real */
}

#endif
