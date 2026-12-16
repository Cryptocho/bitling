#include <stdint.h>

#include "bitling_mmio.h"

#define LINE_CAPACITY UINT32_C(32)

/* `ping` replies exactly `pong`; `status` exposes persistent and chrono words. */
static uint8_t line[LINE_CAPACITY];
static uint32_t line_length;

static void uart_putc(uint8_t value)
{
    while ((BITLING_REG32(BITLING_UART0_STATUS) &
            BITLING_UART_STATUS_TX_READY) == 0) {
    }
    BITLING_REG32(BITLING_UART0_TX) = value;
}

static void uart_write(const char *text)
{
    while (*text != '\0') {
        uart_putc((uint8_t)*text);
        ++text;
    }
}

static uint8_t hex_digit(uint32_t value)
{
    value &= UINT32_C(0x0f);
    return (uint8_t)(value < 10 ? '0' + value : 'a' + value - 10);
}

static void uart_hex32(uint32_t value)
{
    for (uint32_t shift = 28; ; shift -= 4) {
        uart_putc(hex_digit(value >> shift));
        if (shift == 0) {
            break;
        }
    }
}

static void read_seconds(uint32_t low_address, uint32_t high_address,
                         uint32_t *low, uint32_t *high)
{
    uint32_t high_before;
    uint32_t high_after;
    do {
        high_before = BITLING_REG32(high_address);
        *low = BITLING_REG32(low_address);
        high_after = BITLING_REG32(high_address);
    } while (high_before != high_after);
    *high = high_after;
}

static uint32_t line_is(const char *text, uint32_t length)
{
    for (uint32_t i = 0; i < length; ++i) {
        if (line[i] != (uint8_t)text[i]) {
            return 0;
        }
    }
    return text[length] == '\0';
}

static void report_status(void)
{
    uint32_t elapsed_low;
    uint32_t elapsed_high;
    uint32_t unix_low;
    uint32_t unix_high;

    read_seconds(BITLING_EXT_BUS_CHRONO_OFFLINE_SECONDS_LOW,
                 BITLING_EXT_BUS_CHRONO_OFFLINE_SECONDS_HIGH,
                 &elapsed_low, &elapsed_high);
    read_seconds(BITLING_EXT_BUS_CHRONO_UNIX_SECONDS_LOW,
                 BITLING_EXT_BUS_CHRONO_UNIX_SECONDS_HIGH,
                 &unix_low, &unix_high);

    uart_write("counter=");
    uart_hex32(BITLING_REG32(BITLING_SYS_PERSISTENT_WORD));
    uart_write(" elapsed=");
    uart_hex32(elapsed_high);
    uart_hex32(elapsed_low);
    uart_write(" unix=");
    uart_hex32(unix_high);
    uart_hex32(unix_low);
    uart_putc('\n');
}

static void process_line(void)
{
    if (line_length == 4 && line_is("ping", 4)) {
        uart_write("pong\n");
    } else if (line_length == 6 && line_is("status", 6)) {
        report_status();
    }
    line_length = 0;
}

int main(void)
{
    BITLING_REG32(BITLING_UART0_BAUD) = UINT32_C(9600);

    /* Count boots, not polling iterations, to avoid needless flash writes. */
    uint32_t boot_count = BITLING_REG32(BITLING_SYS_PERSISTENT_WORD);
    BITLING_REG32(BITLING_SYS_PERSISTENT_WORD) = boot_count + 1;
    boot_count = BITLING_REG32(BITLING_SYS_PERSISTENT_WORD);
    (void)boot_count;

    for (;;) {
        if ((BITLING_REG32(BITLING_UART0_STATUS) &
             BITLING_UART_STATUS_RX_AVAILABLE) == 0) {
            continue;
        }

        uint8_t value = (uint8_t)BITLING_REG32(BITLING_UART0_RX);
        if (value == '\r') {
            continue;
        }
        if (value == '\n') {
            process_line();
        } else if (line_length < LINE_CAPACITY - 1) {
            line[line_length] = value;
            ++line_length;
        } else {
            line_length = 0;
        }
    }
}
