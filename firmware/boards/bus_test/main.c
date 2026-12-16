#include "bitling_bus.h"

#include <stdint.h>

#define BUS_TEST_RESULT_ADDRESS UINT32_C(0x20000100)
#define OLED_FRAME_BYTES UINT32_C(1024)

struct BusTestResults {
    volatile uint32_t uart_rx_count;
    volatile uint32_t uart_last;
    volatile uint32_t spi1_sent;
    volatile uint32_t parallel_sent;
    volatile uint32_t i2c_oled_sent;
    volatile uint32_t chrono_bytes_received;
    volatile uint32_t chrono_bytes[4];
};

static volatile struct BusTestResults *const results =
    (volatile struct BusTestResults *)BUS_TEST_RESULT_ADDRESS;

static void poll_uart(void) {
    if ((BITLING_REG32(BITLING_UART0_STATUS) &
         BITLING_UART_STATUS_RX_AVAILABLE) != 0) {
        results->uart_last = BITLING_REG32(BITLING_UART0_RX) & UINT32_C(0xff);
        ++results->uart_rx_count;
    }
}

static void send_spi1_frame(void) {
    bitling_spi_begin(BITLING_SPI1_BASE);
    for (uint32_t i = 0; i < OLED_FRAME_BYTES; ++i) {
        bitling_spi_write(BITLING_SPI1_BASE,
                          (i & 1U) == 0 ? UINT8_C(0x55) : UINT8_C(0xaa));
        poll_uart();
    }
    bitling_spi_end(BITLING_SPI1_BASE);
    results->spi1_sent = 1;
}

static void send_i2c_oled_frame(void) {
    bitling_i2c_start(BITLING_I2C_OLED_ADDRESS, false);
    bitling_i2c_write(UINT8_C(0x40));
    for (uint32_t i = 0; i < OLED_FRAME_BYTES; ++i) {
        bitling_i2c_write((i & 1U) == 0 ? UINT8_C(0x55) : UINT8_C(0xaa));
        poll_uart();
    }
    bitling_i2c_stop();
    results->i2c_oled_sent = 1;
}

static void send_parallel_frame(void) {
    bitling_parallel_init();
    bitling_parallel_begin();
    bitling_parallel_write_byte(UINT8_C(0xf8), true);
    bitling_parallel_write_byte(UINT8_C(0x00), true);
    bitling_parallel_write_byte(UINT8_C(0x07), true);
    bitling_parallel_write_byte(UINT8_C(0xe0), true);
    bitling_parallel_end();
    results->parallel_sent = 1;
}

static void read_chrono(void) {
    bitling_i2c_start(BITLING_I2C_CHRONO_ADDRESS, false);
    bitling_i2c_write(BITLING_I2C_CHRONO_REG_UNIX_SECONDS_LOW);
    bitling_i2c_start(BITLING_I2C_CHRONO_ADDRESS, true);
    for (uint32_t i = 0; i < 4; ++i) {
        bitling_i2c_read(i != 3);
        while ((BITLING_REG32(BITLING_I2C0_STATUS) &
                BITLING_I2C_STATUS_RX_AVAILABLE) == 0) {
            poll_uart();
        }
        results->chrono_bytes[i] =
            BITLING_REG32(BITLING_I2C0_DATA) & UINT32_C(0xff);
        ++results->chrono_bytes_received;
    }
    bitling_i2c_stop();
}

int main(void) {
    BITLING_REG32(BITLING_UART0_BAUD) = BITLING_UART_SIDEBAND_MIN_BAUD;
    while ((BITLING_REG32(BITLING_UART0_STATUS) &
            BITLING_UART_STATUS_TX_READY) == 0) {
        poll_uart();
    }
    const uint32_t roleBit = UINT32_C(1) << 7;
    const uint32_t input = BITLING_REG32(BITLING_GPIO_INPUT);
    BITLING_REG32(BITLING_UART0_TX) =
        (input & roleBit) != 0 ? UINT32_C(0x3c) : UINT32_C(0xa5);

    send_spi1_frame();
    send_parallel_frame();
    send_i2c_oled_frame();
    read_chrono();

    for (;;) {
        poll_uart();
    }
}
