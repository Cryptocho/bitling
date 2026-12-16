#include <stdint.h>

#include "bitling_mmio.h"

#define OLED_WIDTH UINT32_C(128)
#define TRACE_BOTTOM UINT32_C(52)
#define INITIAL_FRAME_SAMPLES UINT32_C(128)
#define FRAME_REFRESH_SAMPLES UINT32_C(3202)
#define FRAME_BYTES UINT32_C(1024)

static uint8_t samples[OLED_WIDTH];
static uint8_t framebuffer[FRAME_BYTES];
static uint32_t sample_x;
static uint32_t samples_since_frame;
static uint32_t has_displayed_frame;
static uint32_t held_state;

static void set_pixel(uint32_t x, uint32_t y)
{
    uint32_t index = ((y >> 3) << 7) + x;
    framebuffer[index] |= (uint8_t)(UINT32_C(1) << (y & 7));
}

static void draw_frame(void)
{
    for (uint32_t i = 0; i < FRAME_BYTES; ++i) {
        framebuffer[i] = 0;
    }

    for (uint32_t x = 0; x < OLED_WIDTH; ++x) {
        uint32_t current = samples[(sample_x + x) & (OLED_WIDTH - 1)];
        uint32_t y = current;
        if (x == 0) {
            set_pixel(x, y);
            continue;
        }

        uint32_t previous = samples[(sample_x + x - 1) & (OLED_WIDTH - 1)];
        uint32_t low = current < previous ? current : previous;
        uint32_t high = current > previous ? current : previous;

        for (uint32_t row = low; row <= high; ++row) {
            set_pixel(x, row);
        }
    }
}

static void send_frame(void)
{
    BITLING_REG32(BITLING_SPI0_CS) = BITLING_SPI_CS_ACTIVE;
    for (uint32_t i = 0; i < FRAME_BYTES; ++i) {
        while ((BITLING_REG32(BITLING_SPI0_STATUS) &
                BITLING_SPI_STATUS_READY) == 0) {
        }
        BITLING_REG32(BITLING_SPI0_TX) = framebuffer[i];
    }
    BITLING_REG32(BITLING_SPI0_CS) = BITLING_SPI_CS_INACTIVE;
}

static uint32_t button_held(void)
{
    return (BITLING_REG32(BITLING_GPIO_INPUT) & BITLING_GPIO1_BIT) == 0;
}

static void update_run_led(uint32_t held)
{
    if (held == held_state) {
        return;
    }

    if (held != 0) {
        BITLING_REG32(BITLING_GPIO_OUTPUT) &= ~BITLING_GPIO0_BIT;
    } else {
        BITLING_REG32(BITLING_GPIO_OUTPUT) |= BITLING_GPIO0_BIT;
    }
    held_state = held;
}

static void update_display(uint32_t held)
{
    if (has_displayed_frame == 0) {
        if (samples_since_frame < INITIAL_FRAME_SAMPLES) {
            return;
        }
        has_displayed_frame = 1;
    } else if (samples_since_frame < FRAME_REFRESH_SAMPLES) {
        return;
    }

    if (held != 0) {
        samples_since_frame = FRAME_REFRESH_SAMPLES;
        return;
    }

    draw_frame();
    send_frame();
    samples_since_frame = 0;
}

int main(void)
{
    BITLING_REG32(BITLING_GPIO_DIRECTION) |= BITLING_GPIO0_BIT;
    BITLING_REG32(BITLING_GPIO_DIRECTION) &= ~BITLING_GPIO1_BIT;
    BITLING_REG32(BITLING_GPIO_OUTPUT) |= BITLING_GPIO0_BIT;

    for (;;) {
        uint32_t held = button_held();
        update_run_led(held);

        while (BITLING_REG32(BITLING_ADC_FIFO_COUNT) != 0) {
            uint32_t sample = BITLING_REG32(BITLING_ADC_FIFO_POP) &
                              UINT32_C(0x0fff);
            uint32_t raw = sample >> 6;
            uint32_t scaled = ((raw << 5) + (raw << 3) + (raw << 1)) >> 6;
            uint32_t y = TRACE_BOTTOM - scaled;

            samples[sample_x] = (uint8_t)y;
            sample_x = (sample_x + 1) & (OLED_WIDTH - 1);
            if (samples_since_frame < FRAME_REFRESH_SAMPLES) {
                ++samples_since_frame;
            }

            held = button_held();
            update_run_led(held);
            update_display(held);
        }

        held = button_held();
        update_run_led(held);
        update_display(held);
    }
}
