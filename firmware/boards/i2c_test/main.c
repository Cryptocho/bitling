#include "bitling_bus.h"

#include <stdint.h>

#define I2C_TEST_RESULT_ADDRESS UINT32_C(0x20000100)
#define OLED_FRAME_BYTES UINT32_C(1024)

struct I2cTestResults {
    volatile uint32_t oled_sent;
    volatile uint32_t chrono_bytes_received;
    volatile uint32_t chrono_bytes[4];
};

static volatile struct I2cTestResults *const results =
    (volatile struct I2cTestResults *)I2C_TEST_RESULT_ADDRESS;

static void send_oled_frame(void) {
    bitling_i2c_start(BITLING_I2C_OLED_ADDRESS, false);
    bitling_i2c_write(UINT8_C(0x40));
    for (uint32_t i = 0; i < OLED_FRAME_BYTES; ++i) {
        bitling_i2c_write((i & 1U) == 0 ? UINT8_C(0x55) : UINT8_C(0xaa));
    }
    bitling_i2c_stop();
    results->oled_sent = 1;
}

static void read_chrono(void) {
    bitling_i2c_start(BITLING_I2C_CHRONO_ADDRESS, false);
    bitling_i2c_write(BITLING_I2C_CHRONO_REG_UNIX_SECONDS_LOW);
    bitling_i2c_start(BITLING_I2C_CHRONO_ADDRESS, true);
    for (uint32_t i = 0; i < 4; ++i) {
        bitling_i2c_read(i != 3);
        while ((BITLING_REG32(BITLING_I2C0_STATUS) &
                BITLING_I2C_STATUS_RX_AVAILABLE) == 0) {
        }
        results->chrono_bytes[i] =
            BITLING_REG32(BITLING_I2C0_DATA) & UINT32_C(0xff);
        ++results->chrono_bytes_received;
    }
    bitling_i2c_stop();
}

int main(void) {
    send_oled_frame();
    read_chrono();
    for (;;) {
    }
}
