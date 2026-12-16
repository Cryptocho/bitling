#include <stdint.h>

#include "bitling_mmio.h"

#define TOGGLE_TICKS UINT32_C(960)
#define HEARTBEAT_TICKS UINT32_C(24000)
#define REPEAT_TICKS UINT32_C(320)

int main(void)
{
    static const uint8_t message[] = {'H', 'I', '\n'};

    BITLING_REG32(BITLING_GPIO_DIRECTION) |= BITLING_GPIO0_BIT;
    BITLING_REG32(BITLING_GPIO_DIRECTION) &= ~BITLING_GPIO1_BIT;
    BITLING_REG32(BITLING_GPIO_OUTPUT) &= ~BITLING_GPIO0_BIT;
    BITLING_REG32(BITLING_UART0_BAUD) = UINT32_C(9600);

    uint32_t last_toggle = BITLING_REG32(BITLING_SYS_ELAPSED_TICKS);
    uint32_t repeat_at = 0;
    uint32_t next_byte = 0;
    uint32_t message_waiting = 0;

    for (;;) {
        uint32_t now = BITLING_REG32(BITLING_SYS_ELAPSED_TICKS);
        if (now - last_toggle >= HEARTBEAT_TICKS) {
            last_toggle += HEARTBEAT_TICKS;
            BITLING_REG32(BITLING_GPIO_OUTPUT) ^= BITLING_GPIO0_BIT;
        }

        uint32_t held =
            (BITLING_REG32(BITLING_GPIO_INPUT) & BITLING_GPIO1_BIT) == 0;
        if (held == 0 && next_byte < sizeof(message) &&
            (BITLING_REG32(BITLING_UART0_STATUS) &
             BITLING_UART_STATUS_TX_READY) != 0) {
            BITLING_REG32(BITLING_UART0_TX) = message[next_byte];
            ++next_byte;
            if (next_byte == sizeof(message)) {
                repeat_at = now + REPEAT_TICKS;
                message_waiting = 1;
            }
        } else if (message_waiting != 0 &&
                   (int32_t)(now - repeat_at) >= 0) {
            next_byte = 0;
            message_waiting = 0;
        }
    }
}
