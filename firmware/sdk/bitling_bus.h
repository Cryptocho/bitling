#ifndef BITLING_BUS_H
#define BITLING_BUS_H

#include <stdbool.h>

#include "bitling_mmio.h"

/* SPI1 shares SPI0's byte-oriented register contract. */
#define BITLING_SPI1_BASE (BITLING_SYS_BASE + UINT32_C(0x5000))
#define BITLING_SPI1_CS (BITLING_SPI1_BASE + UINT32_C(0x00))
#define BITLING_SPI1_TX (BITLING_SPI1_BASE + UINT32_C(0x04))
#define BITLING_SPI1_STATUS (BITLING_SPI1_BASE + UINT32_C(0x08))

/* I2C0 command/data window. Transfers are wire-checked at quantum boundaries. */
#define BITLING_I2C0_BASE (BITLING_SYS_BASE + UINT32_C(0x6000))
#define BITLING_I2C0_CONTROL (BITLING_I2C0_BASE + UINT32_C(0x00))
#define BITLING_I2C0_ADDRESS (BITLING_I2C0_BASE + UINT32_C(0x04))
#define BITLING_I2C0_DATA (BITLING_I2C0_BASE + UINT32_C(0x08))
#define BITLING_I2C0_STATUS (BITLING_I2C0_BASE + UINT32_C(0x0c))
#define BITLING_I2C_CONTROL_START (UINT32_C(1) << 0)
#define BITLING_I2C_CONTROL_STOP (UINT32_C(1) << 1)
#define BITLING_I2C_CONTROL_WRITE (UINT32_C(1) << 2)
#define BITLING_I2C_CONTROL_READ (UINT32_C(1) << 3)
#define BITLING_I2C_CONTROL_ACK (UINT32_C(1) << 4)
#define BITLING_I2C_STATUS_READY (UINT32_C(1) << 0)
#define BITLING_I2C_STATUS_RX_AVAILABLE (UINT32_C(1) << 1)
#define BITLING_I2C_STATUS_ACK (UINT32_C(1) << 2)
#define BITLING_I2C_STATUS_BUSY (UINT32_C(1) << 3)

/* I2C device addresses and register indices are Bitling protocol, not vendor ABI. */
#define BITLING_I2C_OLED_ADDRESS UINT8_C(0x3c)
#define BITLING_I2C_CHRONO_ADDRESS UINT8_C(0x68)
#define BITLING_I2C_CHRONO_REG_ELAPSED_SECONDS_LOW UINT8_C(0)
#define BITLING_I2C_CHRONO_REG_ELAPSED_SECONDS_HIGH UINT8_C(1)
#define BITLING_I2C_CHRONO_REG_UNIX_SECONDS_LOW UINT8_C(2)
#define BITLING_I2C_CHRONO_REG_UNIX_SECONDS_HIGH UINT8_C(3)

/* >=38,400-baud UART may use the byte sideband; pins still expose activity. */
#define BITLING_UART_SIDEBAND_MIN_BAUD UINT32_C(38400)

/* Optional console 4-bit GPIO parallel wiring (not a separate MMIO block).
   D0..D3 use GPIO0..3; SCK/WR, DC, CS use GPIO4..6. */
#define BITLING_PARALLEL_DATA_GPIO_BASE UINT32_C(0)
#define BITLING_PARALLEL_WR_GPIO UINT32_C(4)
#define BITLING_PARALLEL_DC_GPIO UINT32_C(5)
#define BITLING_PARALLEL_CS_GPIO UINT32_C(6)
#define BITLING_PARALLEL_DATA_MASK \
    (UINT32_C(0x0f) << BITLING_PARALLEL_DATA_GPIO_BASE)
#define BITLING_PARALLEL_WR_MASK (UINT32_C(1) << BITLING_PARALLEL_WR_GPIO)
#define BITLING_PARALLEL_DC_MASK (UINT32_C(1) << BITLING_PARALLEL_DC_GPIO)
#define BITLING_PARALLEL_CS_MASK (UINT32_C(1) << BITLING_PARALLEL_CS_GPIO)
#define BITLING_PARALLEL_GPIO_MASK \
    (BITLING_PARALLEL_DATA_MASK | BITLING_PARALLEL_WR_MASK | \
     BITLING_PARALLEL_DC_MASK | BITLING_PARALLEL_CS_MASK)

/* Guest-only register helpers for the byte-oriented bus controllers. */
static inline void bitling_spi_begin(uint32_t base) {
    BITLING_REG32(base + UINT32_C(0x00)) = BITLING_SPI_CS_ACTIVE;
}

static inline void bitling_spi_write(uint32_t base, uint8_t byte) {
    BITLING_REG32(base + UINT32_C(0x04)) = byte;
}

static inline void bitling_spi_end(uint32_t base) {
    BITLING_REG32(base + UINT32_C(0x00)) = BITLING_SPI_CS_INACTIVE;
}

static inline void bitling_i2c_start(uint8_t address, bool read) {
    BITLING_REG32(BITLING_I2C0_ADDRESS) = (uint32_t)(address & UINT8_C(0x7f));
    BITLING_REG32(BITLING_I2C0_CONTROL) =
        BITLING_I2C_CONTROL_START |
        (read ? BITLING_I2C_CONTROL_READ : BITLING_I2C_CONTROL_WRITE);
}

static inline void bitling_i2c_write(uint8_t byte) {
    BITLING_REG32(BITLING_I2C0_DATA) = byte;
    BITLING_REG32(BITLING_I2C0_CONTROL) = BITLING_I2C_CONTROL_WRITE;
}

static inline void bitling_i2c_read(bool acknowledge) {
    BITLING_REG32(BITLING_I2C0_CONTROL) =
        BITLING_I2C_CONTROL_READ |
        (acknowledge ? BITLING_I2C_CONTROL_ACK : UINT32_C(0));
}

static inline void bitling_i2c_stop(void) {
    BITLING_REG32(BITLING_I2C0_CONTROL) = BITLING_I2C_CONTROL_STOP;
}

static inline void bitling_parallel_init(void) {
    BITLING_REG32(BITLING_GPIO_DIRECTION) |= BITLING_PARALLEL_GPIO_MASK;
    BITLING_REG32(BITLING_GPIO_OUTPUT) =
        (BITLING_REG32(BITLING_GPIO_OUTPUT) & ~BITLING_PARALLEL_GPIO_MASK) |
        BITLING_PARALLEL_WR_MASK | BITLING_PARALLEL_CS_MASK;
}

static inline void bitling_parallel_begin(void) {
    BITLING_REG32(BITLING_GPIO_OUTPUT) &=
        ~BITLING_PARALLEL_CS_MASK;
}

static inline void bitling_parallel_end(void) {
    BITLING_REG32(BITLING_GPIO_OUTPUT) |= BITLING_PARALLEL_CS_MASK;
}

static inline void bitling_parallel_wait_sample(void) {
    const uint32_t sample = BITLING_REG32(BITLING_SYS_ELAPSED_TICKS);
    while (BITLING_REG32(BITLING_SYS_ELAPSED_TICKS) == sample) {
    }
}

static inline void bitling_parallel_write_nibble(uint8_t nibble, bool data) {
    uint32_t output = BITLING_REG32(BITLING_GPIO_OUTPUT);
    output &= ~(BITLING_PARALLEL_DATA_MASK | BITLING_PARALLEL_WR_MASK |
                BITLING_PARALLEL_DC_MASK | BITLING_PARALLEL_CS_MASK);
    output |= (uint32_t)nibble & BITLING_PARALLEL_DATA_MASK;
    output |= data ? BITLING_PARALLEL_DC_MASK : UINT32_C(0);
    BITLING_REG32(BITLING_GPIO_OUTPUT) = output;
    bitling_parallel_wait_sample();
    BITLING_REG32(BITLING_GPIO_OUTPUT) = output | BITLING_PARALLEL_WR_MASK;
    bitling_parallel_wait_sample();
}

static inline void bitling_parallel_write_byte(uint8_t byte, bool data) {
    bitling_parallel_write_nibble((uint8_t)(byte >> 4), data);
    bitling_parallel_write_nibble((uint8_t)(byte & UINT8_C(0x0f)), data);
}

#endif
