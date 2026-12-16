#include <stdint.h>

#include "bitling_mmio.h"

#define TOGGLE_TICKS UINT32_C(960)

int main(void)
{
    BITLING_REG32(BITLING_GPIO_DIRECTION) |= BITLING_GPIO0_BIT;
    BITLING_REG32(BITLING_GPIO_OUTPUT) &= ~BITLING_GPIO0_BIT;

    uint32_t last_toggle = BITLING_REG32(BITLING_SYS_ELAPSED_TICKS);
    for (;;) {
        uint32_t now = BITLING_REG32(BITLING_SYS_ELAPSED_TICKS);
        if (now - last_toggle >= TOGGLE_TICKS) {
            last_toggle += TOGGLE_TICKS;
            BITLING_REG32(BITLING_GPIO_OUTPUT) ^= BITLING_GPIO0_BIT;
        }
    }
}
